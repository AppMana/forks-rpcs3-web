#include "stdafx.h"
#include "Utilities/JIT.h"
#include "Utilities/StrUtil.h"
#include "util/serialization.hpp"
#include "Crypto/sha1.h"
#include "Crypto/unself.h"
#include "Loader/ELF.h"
#include "Loader/mself.hpp"
#include "Emu/localized_string.h"
#include "Emu/perf_meter.hpp"
#include "Emu/Memory/vm_reservation.h"
#include "Emu/Memory/vm_locking.h"
#include "Emu/RSX/Core/RSXReservationLock.hpp"
#include "Emu/VFS.h"
#include "Emu/system_progress.hpp"
#include "Emu/system_utils.hpp"
#include "Emu/System.h"
#include "Utilities/PPUCodegenPolicy.h"
#include "PPUThread.h"
#include "PPUWasmDispatch.h"
#include "PPUInterpreter.h"
#include "PPUAnalyser.h"
#include "PPUFirmwareScope.h"
#include "SPUDescriptorProbe.h"
#include "Modules/FiberContext.h"
#include "Utilities/FiberFirmwareAbi.h"
#include "PPUModule.h"
#include "PPUDisAsm.h"
#include "SPURecompiler.h"
#include "timers.hpp"
#include "lv2/sys_sync.h"
#include "lv2/sys_prx.h"
#include "lv2/sys_overlay.h"
#include "lv2/sys_process.h"
#include "lv2/sys_spu.h"

#ifdef LLVM_AVAILABLE
#ifdef _MSC_VER
#pragma warning(push, 0)
#else
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wmissing-noreturn"
#pragma GCC diagnostic ignored "-Wstrict-aliasing"
#endif
#include <llvm/IR/Verifier.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>
#include <llvm/Analysis/CGSCCPassManager.h>
#ifdef _MSC_VER
#pragma warning(pop)
#else
#pragma GCC diagnostic pop
#endif

#include "PPUTranslator.h"
#include "Utilities/LLVMOptimization.h"
#endif

#include <cfenv>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <optional>
#include <charconv>
#include <unordered_map>
#include <thread>
#ifndef RPCS3_WEB
#include "Utilities/FrameTiming.h"
#endif
#ifdef RPCS3_WEB
#include <emscripten/emscripten.h>
#endif

#include "util/asm.hpp"
#include "util/vm.hpp"
#include "util/v128.hpp"
#include "util/simd.hpp"
#include "util/sysinfo.hpp"
#include "util/fnv_hash.hpp"

#include "Utilities/sema.h"

#ifdef __APPLE__
#include <libkern/OSCacheControl.h>
#endif

extern atomic_t<u64> g_watchdog_hold_ctr;

// Should be of the same type
using spu_rdata_t = decltype(ppu_thread::rdata);

extern void mov_rdata(spu_rdata_t& _dst, const spu_rdata_t& _src);
extern void mov_rdata_nt(spu_rdata_t& _dst, const spu_rdata_t& _src);
extern bool cmp_rdata(const spu_rdata_t& _lhs, const spu_rdata_t& _rhs);

// Verify AVX availability for TSX transactions
static const bool s_tsx_avx = utils::has_avx();

template <>
void fmt_class_string<ppu_join_status>::format(std::string& out, u64 arg)
{
	format_enum(out, arg, [](ppu_join_status js)
	{
		switch (js)
		{
		case ppu_join_status::joinable: return "none";
		case ppu_join_status::detached: return "detached";
		case ppu_join_status::zombie: return "zombie";
		case ppu_join_status::exited: return "exited";
		case ppu_join_status::max: break;
		}

		return unknown;
	});
}

template <>
void fmt_class_string<ppu_thread_status>::format(std::string& out, u64 arg)
{
	format_enum(out, arg, [](ppu_thread_status s)
	{
		switch (s)
		{
		case PPU_THREAD_STATUS_IDLE: return "IDLE";
		case PPU_THREAD_STATUS_RUNNABLE: return "RUN";
		case PPU_THREAD_STATUS_ONPROC: return "ONPROC";
		case PPU_THREAD_STATUS_SLEEP: return "SLEEP";
		case PPU_THREAD_STATUS_STOP: return "STOP";
		case PPU_THREAD_STATUS_ZOMBIE: return "Zombie";
		case PPU_THREAD_STATUS_DELETED: return "Deleted";
		case PPU_THREAD_STATUS_UNKNOWN: break;
		}

		return unknown;
	});
}

template <>
void fmt_class_string<typename ppu_thread::call_history_t>::format(std::string& out, u64 arg)
{
	const auto& history = get_object(arg);

	PPUDisAsm dis_asm(cpu_disasm_mode::normal, vm::g_sudo_addr);

	for (u64 count = 0, idx = history.index - 1; idx != umax && count < history.data.size(); count++, idx--)
	{
		const u32 pc = history.data[idx % history.data.size()];
		dis_asm.disasm(pc);
		fmt::append(out, "\n(%u) 0x%08x: %s", count, pc, dis_asm.last_opcode);
	}
}

template <>
void fmt_class_string<typename ppu_thread::syscall_history_t>::format(std::string& out, u64 arg)
{
	const auto& history = get_object(arg);

	for (u64 count = 0, idx = history.index - 1; idx != umax && count < history.data.size(); count++, idx--)
	{
		const auto& entry = history.data[idx % history.data.size()];
		fmt::append(out, "\n(%u) 0x%08x: %s, 0x%x, r3=0x%x, r4=0x%x, r5=0x%x, r6=0x%x", count, entry.cia, entry.func_name, entry.error, entry.args[0], entry.args[1], entry.args[2], entry.args[3]);
	}
}

extern const ppu_decoder<ppu_itype> g_ppu_itype{};
extern const ppu_decoder<ppu_iname> g_ppu_iname{};

#ifdef RPCS3_WEB
// Low-frequency progress telemetry for the browser host.  This is deliberately
// batched in the interpreter loop so acceptance diagnostics do not put an
// atomic operation on every guest instruction.
atomic_t<u64> g_ppu_web_instruction_count{0};
extern "C" int rpcs3_web_ppu_aot_worker_ready();
extern "C" u32 rpcs3_web_ppu_hot_sync();
extern "C" u32 rpcs3_web_ppu_hot_count();
extern "C" u32 rpcs3_web_ppu_hot_ensure(u32 target_index, u32* out_span);
extern u32 web_hot_table_base();
atomic_t<u32> g_ppu_web_last_pc{0};
atomic_t<u32> g_ppu_web_trace_pc{0};
atomic_t<u32> g_ppu_web_trace_extra_pcs[7]{};
atomic_t<u32> g_ppu_web_trace_extra_count{0};
atomic_t<u32> g_ppu_web_trace_hits{0};
atomic_t<u32> g_ppu_web_trace_delay_pc{0};
atomic_t<u32> g_ppu_web_trace_delay_hits{0};
atomic_t<u32> g_ppu_web_trace_delay_ms{0};
atomic_t<u32> g_ppu_web_watch_address{0};
atomic_t<u64> g_ppu_web_watch_access_sequence{0};
static atomic_t<u32> g_ppu_web_descriptor_publish_pc{0};
static atomic_t<u32> g_ppu_web_descriptor_publish_register{0};
static atomic_t<u32> g_ppu_web_descriptor_publish_offset{0};
static atomic_t<u32> g_ppu_web_descriptor_source_stack_offset{umax};

void spu_web_record_descriptor_publish(u32 address, u32 pc, u32 thread_id, u32 source_pointer_slot, u32 source_offset);

extern "C" EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_ppu_descriptor_publish_source_stack(u32 offset)
{
	g_ppu_web_descriptor_source_stack_offset = offset;
}

extern "C" EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_ppu_descriptor_publish_watch(u32 pc, u32 reg, u32 offset)
{
	g_ppu_web_descriptor_publish_register = reg & 31;
	g_ppu_web_descriptor_publish_offset = offset;
	g_ppu_web_descriptor_publish_pc = pc;
}
#endif

template <>
bool serialize<ppu_thread::cr_bits>(utils::serial& ar, typename ppu_thread::cr_bits& o)
{
	if (ar.is_writing())
	{
		ar(o.pack());
	}
	else
	{
		o.unpack(ar.pop<u32>());
	}

	return true;
}

extern void ppu_initialize();
#if defined(RPCS3_WEB_INTERPRETER_ONLY)
extern void ppu_web_jit_register_module(const ppu_module<lv2_obj>& info);
extern void ppu_web_recomp_module_sync(const ppu_module<lv2_obj>& info);
extern bool ppu_web_jit_compile_sync(u32 addr);
extern u32 ppu_web_codegen_fail_closed();
extern atomic_t<bool> g_web_strict_aot;
extern std::optional<u32> ppu_web_find_forced_import_hle(u32 faddr, u32 fnid, u32 export_opd, bool& fixed, bool& allow_transfer, bool& uses_spurs);
extern u32 ppu_web_find_import_export(u32 faddr, u32 fnid);
extern void sys_initialize_tls(ppu_thread&, u64, u32, u32, u32);
extern std::string ppu_web_describe_import(u32 stub, u32 descriptor);
extern u32 ppu_web_auto_recomp_enabled();
namespace vm { void web_set_thread_rsrv_page(u32 new_raddr) noexcept; }
#endif
extern void ppu_finalize(const ppu_module<lv2_obj>& info, bool force_mem_release = false);
extern bool ppu_initialize(const ppu_module<lv2_obj>& info, bool check_only = false, u64 file_size = 0);
static void ppu_initialize2(class jit_compiler& jit, const ppu_module<lv2_obj>& module_part, const std::string& cache_path, const std::string& obj_name);
extern bool ppu_load_exec(const ppu_exec_object&, bool virtual_load, const std::string&, utils::serial* = nullptr);
extern std::pair<shared_ptr<lv2_overlay>, CellError> ppu_load_overlay(const ppu_exec_object&, bool virtual_load, const std::string& path, s64 file_offset, utils::serial* = nullptr);
extern void ppu_unload_prx(const lv2_prx&);
extern shared_ptr<lv2_prx> ppu_load_prx(const ppu_prx_object&, bool virtual_load, const std::string&, s64 file_offset, utils::serial* = nullptr);
extern void ppu_execute_syscall(ppu_thread& ppu, u64 code);
static void ppu_break(ppu_thread&, ppu_opcode_t, be_t<u32>*, ppu_intrp_func*);

extern void do_cell_atomic_128_store(u32 addr, const void* to_write);

#if !defined(RPCS3_WEB_INTERPRETER_ONLY)
const auto ppu_gateway = build_function_asm<void(*)(ppu_thread*)>("ppu_gateway", [](native_asm& c, auto& args)
{
	// Gateway for PPU, converts from native to GHC calling convention, also saves RSP value for escape
	using namespace asmjit;

#if defined(ARCH_X64)
#ifdef _WIN32
	c.push(x86::r15);
	c.push(x86::r14);
	c.push(x86::r13);
	c.push(x86::r12);
	c.push(x86::rsi);
	c.push(x86::rdi);
	c.push(x86::rbp);
	c.push(x86::rbx);
	c.sub(x86::rsp, 0xc8);
	c.movaps(x86::oword_ptr(x86::rsp, 0xb0), x86::xmm15);
	c.movaps(x86::oword_ptr(x86::rsp, 0xa0), x86::xmm14);
	c.movaps(x86::oword_ptr(x86::rsp, 0x90), x86::xmm13);
	c.movaps(x86::oword_ptr(x86::rsp, 0x80), x86::xmm12);
	c.movaps(x86::oword_ptr(x86::rsp, 0x70), x86::xmm11);
	c.movaps(x86::oword_ptr(x86::rsp, 0x60), x86::xmm10);
	c.movaps(x86::oword_ptr(x86::rsp, 0x50), x86::xmm9);
	c.movaps(x86::oword_ptr(x86::rsp, 0x40), x86::xmm8);
	c.movaps(x86::oword_ptr(x86::rsp, 0x30), x86::xmm7);
	c.movaps(x86::oword_ptr(x86::rsp, 0x20), x86::xmm6);
#else
	c.push(x86::rbp);
	c.push(x86::r15);
	c.push(x86::r14);
	c.push(x86::r13);
	c.push(x86::r12);
	c.push(x86::rbx);
	c.push(x86::rax);
#endif

	// Save native stack pointer for longjmp emulation
	c.mov(x86::qword_ptr(args[0], ::offset32(&ppu_thread::hv_ctx, &rpcs3::hypervisor_context_t::regs)), x86::rsp);

	// Initialize args
	c.movabs(x86::r13, reinterpret_cast<u64>(&vm::g_exec_addr));
	c.mov(x86::r13, x86::qword_ptr(x86::r13));
	c.mov(x86::rbp, args[0]);
	c.mov(x86::edx, x86::dword_ptr(x86::rbp, ::offset32(&ppu_thread::cia))); // Load PC

	c.mov(x86::rax, x86::qword_ptr(x86::r13, x86::rdx, 1, 0)); // Load call target
	c.movabs(x86::r12, vm::g_exec_addr_seg_offset);
	c.add(x86::r12, x86::r13);
	c.shr(x86::edx, 1);
	c.mov(x86::edx, x86::word_ptr(x86::r12, x86::edx)); // Load relocation base
	c.shl(x86::edx, 13);
	c.mov(x86::r12d, x86::edx); // Set relocation base

	c.movabs(x86::rbx, reinterpret_cast<u64>(&vm::g_base_addr));
	c.mov(x86::rbx, x86::qword_ptr(x86::rbx));
	c.mov(x86::r14, x86::qword_ptr(x86::rbp, ::offset32(&ppu_thread::gpr, 0))); // Load some registers
	c.mov(x86::rsi, x86::qword_ptr(x86::rbp, ::offset32(&ppu_thread::gpr, 1)));
	c.mov(x86::rdi, x86::qword_ptr(x86::rbp, ::offset32(&ppu_thread::gpr, 2)));

	if (utils::has_avx())
	{
		c.vzeroupper();
	}

	c.call(x86::rax);

	if (utils::has_avx())
	{
		c.vzeroupper();
	}

#ifdef _WIN32
	c.movaps(x86::xmm6, x86::oword_ptr(x86::rsp, 0x20));
	c.movaps(x86::xmm7, x86::oword_ptr(x86::rsp, 0x30));
	c.movaps(x86::xmm8, x86::oword_ptr(x86::rsp, 0x40));
	c.movaps(x86::xmm9, x86::oword_ptr(x86::rsp, 0x50));
	c.movaps(x86::xmm10, x86::oword_ptr(x86::rsp, 0x60));
	c.movaps(x86::xmm11, x86::oword_ptr(x86::rsp, 0x70));
	c.movaps(x86::xmm12, x86::oword_ptr(x86::rsp, 0x80));
	c.movaps(x86::xmm13, x86::oword_ptr(x86::rsp, 0x90));
	c.movaps(x86::xmm14, x86::oword_ptr(x86::rsp, 0xa0));
	c.movaps(x86::xmm15, x86::oword_ptr(x86::rsp, 0xb0));
	c.add(x86::rsp, 0xc8);
	c.pop(x86::rbx);
	c.pop(x86::rbp);
	c.pop(x86::rdi);
	c.pop(x86::rsi);
	c.pop(x86::r12);
	c.pop(x86::r13);
	c.pop(x86::r14);
	c.pop(x86::r15);
#else
	c.add(x86::rsp, +8);
	c.pop(x86::rbx);
	c.pop(x86::r12);
	c.pop(x86::r13);
	c.pop(x86::r14);
	c.pop(x86::r15);
	c.pop(x86::rbp);
#endif

	c.ret();
#else
	// See https://github.com/ghc/ghc/blob/master/rts/include/stg/MachRegs.h
	// for GHC calling convention definitions on Aarch64
	// and https://developer.arm.com/documentation/den0024/a/The-ABI-for-ARM-64-bit-Architecture/Register-use-in-the-AArch64-Procedure-Call-Standard/Parameters-in-general-purpose-registers
	// for AArch64 calling convention

	// PPU function argument layout:
	// x19 = m_exec
	// x20 = m_thread,
	// x21 = seg0
	// x22 = m_base
	// x23 - x25 = gpr[0] - gpr[3]

	// Push callee saved registers to the hv context
	// Assume our LLVM compiled code is unsafe and can clobber our stack. GHC on aarch64 treats stack as scratch.
	// We also want to store the register context at a fixed place so we can read the hypervisor state from any lcoation.
	// We need to save x18-x30 = 13 x 8B each + 8 bytes for 16B alignment = 112B

	// Pre-context save
	// Layout:
	// pc, sp
	// x18, x19...x30
	// NOTE: Do not touch x19..x30 before saving the registers!
	const u64 hv_register_array_offset = ::offset32(&ppu_thread::hv_ctx, &rpcs3::hypervisor_context_t::regs);
	Label hv_ctx_pc = c.newLabel(); // Used to hold the far jump return address

	// Sanity
	ensure(hv_register_array_offset < 4096); // Imm10

	c.mov(a64::x15, args[0]);
	c.add(a64::x14, a64::x15, Imm(hv_register_array_offset));  // Per-thread context save

	c.adr(a64::x15, hv_ctx_pc); // x15 = pc
	c.mov(a64::x13, a64::sp);   // x16 = sp

	c.stp(a64::x15, a64::x13, arm::Mem(a64::x14));
	c.stp(a64::x18, a64::x19, arm::Mem(a64::x14, 16));
	c.stp(a64::x20, a64::x21, arm::Mem(a64::x14, 32));
	c.stp(a64::x22, a64::x23, arm::Mem(a64::x14, 48));
	c.stp(a64::x24, a64::x25, arm::Mem(a64::x14, 64));
	c.stp(a64::x26, a64::x27, arm::Mem(a64::x14, 80));
	c.stp(a64::x28, a64::x29, arm::Mem(a64::x14, 96));
	c.str(a64::x30, arm::Mem(a64::x14, 112));

	// Load REG_Base - use absolute jump target to bypass rel jmp range limits
	c.mov(a64::x19, Imm(reinterpret_cast<u64>(&vm::g_exec_addr)));
	c.ldr(a64::x19, arm::Mem(a64::x19));
	// Load PPUThread struct base -> REG_Sp
	const arm::GpX ppu_t_base = a64::x20;
	c.mov(ppu_t_base, args[0]);
	// Load PC
	const arm::GpX pc = a64::x15;
	const arm::GpX cia_addr_reg = a64::x11;
	// Load offset value
	c.mov(cia_addr_reg, Imm(static_cast<u64>(::offset32(&ppu_thread::cia))));
	// Load cia
	c.ldr(pc.w(), arm::Mem(ppu_t_base, cia_addr_reg));

	// Multiply by 2 to index into ptr table
	c.add(pc, pc, pc);

	// Load call target
	const arm::GpX call_target = a64::x13;
	c.ldr(call_target, arm::Mem(a64::x19, pc));
	// Compute REG_Hp
	const arm::GpX reg_hp = a64::x21;
	c.mov(reg_hp, Imm(vm::g_exec_addr_seg_offset));
	c.add(reg_hp, reg_hp, pc, arm::Shift(arm::ShiftOp::kLSR, 2));
	c.ldrh(reg_hp.w(), arm::Mem(a64::x19, reg_hp));
	c.lsl(reg_hp.w(), reg_hp.w(), 13);

	// Load registers
	c.mov(a64::x22, Imm(reinterpret_cast<u64>(&vm::g_base_addr)));
	c.ldr(a64::x22, arm::Mem(a64::x22));

	const arm::GpX gpr_addr_reg = a64::x9;
	c.mov(gpr_addr_reg, Imm(static_cast<u64>(::offset32(&ppu_thread::gpr))));
	c.add(gpr_addr_reg, gpr_addr_reg, ppu_t_base);
	c.ldr(a64::x23, arm::Mem(gpr_addr_reg));
	c.ldr(a64::x24, arm::Mem(gpr_addr_reg, 8));
	c.ldr(a64::x25, arm::Mem(gpr_addr_reg, 16));

	// Thread context save. This is needed for PPU because different functions can switch between x19 and x20 for the base register.
	// We need a different solution to ensure that no matter which version, we get the right vaue on far return.
	c.mov(a64::x26, ppu_t_base);

	// Save thread pointer to stack. SP is the only register preserved across GHC calls.
	c.sub(a64::sp, a64::sp, Imm(16));
	c.str(a64::x20, arm::Mem(a64::sp));

	// GHC scratchpad mem. If managed correctly (i.e no returns ever), GHC functions should never require a stack frame.
	// We allocate a slab to use for all functions as they tail-call into each other.
	c.sub(a64::sp, a64::sp, Imm(8192));

	// Execute LLE call
	c.blr(call_target);

	// Return address after far jump. Reset sp and start unwinding...
	c.bind(hv_ctx_pc);

	// Clear scratchpad allocation
	c.add(a64::sp, a64::sp, Imm(8192));

	c.ldr(a64::x20, arm::Mem(a64::sp));
	c.add(a64::sp, a64::sp, Imm(16));

	// We either got here through normal "ret" which keeps our x20 intact, or we jumped here and the escape reset our x20 reg
	// Either way, x26 contains our thread base and we forcefully reset the stack pointer
	c.add(a64::x14, a64::x20, Imm(hv_register_array_offset));  // Per-thread context save

	c.ldr(a64::x15, arm::Mem(a64::x14, 8));
	c.ldp(a64::x18, a64::x19, arm::Mem(a64::x14, 16));
	c.ldp(a64::x20, a64::x21, arm::Mem(a64::x14, 32));
	c.ldp(a64::x22, a64::x23, arm::Mem(a64::x14, 48));
	c.ldp(a64::x24, a64::x25, arm::Mem(a64::x14, 64));
	c.ldp(a64::x26, a64::x27, arm::Mem(a64::x14, 80));
	c.ldp(a64::x28, a64::x29, arm::Mem(a64::x14, 96));
	c.ldr(a64::x30, arm::Mem(a64::x14, 112));

	// Return
	c.mov(a64::sp, a64::x15);
	c.ret(a64::x30);
#endif
});

const extern auto ppu_escape = build_function_asm<void(*)(ppu_thread*)>("ppu_escape", [](native_asm& c, auto& args)
{
	using namespace asmjit;

#if defined(ARCH_X64)
	// Restore native stack pointer (longjmp emulation)
	c.mov(x86::rsp, x86::qword_ptr(args[0], ::offset32(&ppu_thread::hv_ctx, &rpcs3::hypervisor_context_t::regs)));

	// Return to the return location
	c.sub(x86::rsp, 8);
	c.ret();
#else
	// We really shouldn't be using this, but an implementation shoudln't hurt
	// Far jump return. Only clobbers x30.
	const arm::GpX ppu_t_base = a64::x20;
	const u64 hv_register_array_offset = ::offset32(&ppu_thread::hv_ctx, &rpcs3::hypervisor_context_t::regs);
	c.mov(ppu_t_base, args[0]);
	c.mov(a64::x30, Imm(hv_register_array_offset));
	c.ldr(a64::x30, arm::Mem(ppu_t_base, a64::x30));
	c.ret(a64::x30);
#endif
});

void ppu_recompiler_fallback(ppu_thread& ppu);

#if defined(ARCH_X64)
const auto ppu_recompiler_fallback_ghc = build_function_asm<void(*)(ppu_thread& ppu)>("", [](native_asm& c, auto& args)
{
	using namespace asmjit;

	c.mov(args[0], x86::rbp);
	c.jmp(ppu_recompiler_fallback);
});
#elif defined(ARCH_ARM64)
const auto ppu_recompiler_fallback_ghc = build_function_asm<void(*)(ppu_thread& ppu)>("", [](native_asm& c, auto& args)
{
	using namespace asmjit;

	Label fallback_fn = c.newLabel();
	Label escape_fn = c.newLabel();

	// This is called as GHC so the first arg is in x20.
	// Fix up the arg registers and call the real function.
	c.mov(args[0], a64::x20);
	c.ldr(a64::x13, arm::ptr(fallback_fn));
	c.blr(a64::x13);

	// There is no call-stack to return to in arm64 GHC. Escape to host.
	c.mov(a64::x0, a64::x20);
	c.ldr(a64::x13, arm::ptr(escape_fn));
	c.br(a64::x13);

	c.bind(fallback_fn);
	c.embedUInt64(reinterpret_cast<u64>(ppu_recompiler_fallback));
	c.bind(escape_fn);
	c.embedUInt64(reinterpret_cast<u64>(ppu_escape));
});
#endif
#else
namespace
{
	[[noreturn]] void ppu_web_gateway(ppu_thread*)
	{
		utils::trap();
	}

	[[noreturn]] void ppu_web_escape(ppu_thread*)
	{
		utils::trap();
	}
}

const auto ppu_gateway = &ppu_web_gateway;
void (*const ppu_escape)(ppu_thread*) = &ppu_web_escape;
void ppu_recompiler_fallback(ppu_thread& ppu);
const auto ppu_recompiler_fallback_ghc = static_cast<void(*)(ppu_thread&)>(nullptr);
#endif

// Get pointer to executable cache
#if !defined(RPCS3_WEB_INTERPRETER_ONLY)
static inline u8* ppu_ptr(u32 addr)
{
	return vm::g_exec_addr + u64{addr} * 2;
}

static inline u8* ppu_seg_ptr(u32 addr)
{
	return vm::g_exec_addr + vm::g_exec_addr_seg_offset + (addr >> 1);
}
#endif

static ppu_intrp_func_t ppu_cache(u32 addr);

#if defined(RPCS3_WEB_INTERPRETER_ONLY)
namespace
{
	struct ppu_web_dispatch_page
	{
		// Wasm function table index of the compiled block that starts at each guest word (0 = none).
		// First member: compiled blocks resolve cross-module targets by reading it at offset 0 of the page.
		// Only an ahead-of-time bundle is published here. A bundle built before the runtime tier existed
		// reads this word and calls whatever it finds, so nothing that is not a table index may reach it.
		std::atomic<u32> aot[0x10000 / sizeof(u32)]{};
		// The runtime tier's state for the same guest word: a table index, or the count of interpreter
		// entries it has seen before compiling one. Blocks the tier's own compiler builds read it at a
		// fixed offset from the page (PPUTranslator::WasmCallThroughTable); an older block does not know
		// it exists and reaches a tier block through the interpreter instead.
		std::atomic<u32> jit[0x10000 / sizeof(u32)]{};
		std::atomic<ppu_intrp_func_t> hooks[0x10000 / sizeof(u32)]{};
		std::atomic<u64> decoded[0x10000 / sizeof(u32)]{};

		ppu_intrp_func_t hook_raw(u32 slot) const noexcept { return *reinterpret_cast<const ppu_intrp_func_t*>(&hooks[slot]); }
		u32 aot_raw(u32 slot) const noexcept { return *reinterpret_cast<const u32*>(&aot[slot]); }
		u32 jit_raw(u32 slot) const noexcept { return *reinterpret_cast<const u32*>(&jit[slot]); }
	};

	static_assert(offsetof(ppu_web_dispatch_page, jit) == 0x10000, "compiled blocks read the tier's slots at this offset from the page");

	struct ppu_web_dispatch_directory
	{
		std::array<std::atomic<ppu_web_dispatch_page*>, 0x10000> pages{};
		// Runtime seg0 base address (0 for fixed EBOOT/ELF, prx.segs[0].addr for relocatable shared .wasm .sprx)
		// per 64 KiB guest page; compiled blocks load next_seg0 at m_exec + 0x40000 + ((pc >> 16) * 4).
		std::array<std::atomic<u32>, 0x10000> page_seg0{};
	};
#ifdef __wasm32__
	static_assert(offsetof(ppu_web_dispatch_directory, page_seg0) == 0x40000, "compiled blocks read page_seg0 at +0x40000 from m_exec");
#elif defined(__wasm64__)
	static_assert(offsetof(ppu_web_dispatch_directory, page_seg0) == 0x80000, "compiled blocks read page_seg0 at +0x80000 from m_exec on wasm64");
#endif

	ppu_web_dispatch_directory s_ppu_web_dispatch_dir{};
	std::mutex s_ppu_web_dispatch_mutex;

	inline ppu_web_dispatch_page* ppu_web_dispatch_page_fast(u32 page_idx) noexcept
	{
		return *reinterpret_cast<ppu_web_dispatch_page* const*>(&s_ppu_web_dispatch_dir.pages[page_idx]);
	}

	inline u32 ppu_web_dispatch_seg0_fast(u32 page_idx) noexcept
	{
		return *reinterpret_cast<const u32*>(&s_ppu_web_dispatch_dir.page_seg0[page_idx]);
	}

	ppu_web_dispatch_page* ppu_web_dispatch_page_for(u32 addr, bool create)
	{
		auto& page_slot = s_ppu_web_dispatch_dir.pages[addr >> 16];
		auto page = *reinterpret_cast<ppu_web_dispatch_page* const*>(&page_slot);
		if (!page && create)
		{
			std::lock_guard lock(s_ppu_web_dispatch_mutex);
			page = page_slot.load(std::memory_order_relaxed);
			if (!page)
			{
				page = new ppu_web_dispatch_page;
				page_slot.store(page, std::memory_order_release);
			}
		}
		return page;
	}
}

static inline ppu_intrp_func_t ppu_read(u32 addr, u32 opcode)
{
	const u32 index = (addr & 0xffff) / sizeof(u32);
	auto page = ppu_web_dispatch_page_for(addr, true);
	if (const auto function = page->hooks[index].load(std::memory_order_acquire))
	{
		return function;
	}

	const u64 cached = page->decoded[index].load(std::memory_order_acquire);
	if (static_cast<u32>(cached >> 32) == opcode && static_cast<u32>(cached))
	{
		return reinterpret_cast<ppu_intrp_func_t>(static_cast<uptr>(static_cast<u32>(cached)));
	}

	const auto function = g_fxo->get<ppu_interpreter_rt>().decode(opcode);
#ifdef __wasm32__
	static_assert(sizeof(function) <= sizeof(u32));
	page->decoded[index].store(u64{opcode} << 32 | static_cast<u32>(reinterpret_cast<uptr>(function)), std::memory_order_release);
#else
	const uptr fn_bits = reinterpret_cast<uptr>(function);
	if (fn_bits <= u32{umax})
	{
		page->decoded[index].store(u64{opcode} << 32 | static_cast<u32>(fn_bits), std::memory_order_release);
	}
#endif
	return function;
}

static inline ppu_intrp_func_t ppu_read(u32 addr)
{
	return ppu_read(addr, vm::read32(addr));
}

static inline void ppu_write(u32 addr, ppu_intrp_func_t function)
{
	auto page = ppu_web_dispatch_page_for(addr, function != nullptr);
	if (page)
	{
		const u32 index = (addr & 0xffff) / sizeof(u32);
		page->decoded[index].store(0, std::memory_order_release);
		if (function)
		{
			// An explicit hook takes the address away from compiled code
			page->aot[index].store(0, std::memory_order_release);
			page->jit[index].store(0, std::memory_order_release);
		}
		page->hooks[index].store(function, std::memory_order_release);
	}
}

// Compiled PPU blocks in the browser's wasm function table (same 7-argument signature as the LLVM translator's functions)
using ppu_web_aot_func_t = void (*)(void* exec, ppu_thread* thread, u64 seg0, void* base, u64 r0, u64 r1, u64 r2);

atomic_t<u64> g_ppu_web_aot_dispatch_count{0};
atomic_t<u64> g_ppu_web_hle_hook_count{0};
struct alignas(64) ppu_web_hle_call_counter
{
	std::atomic<u64> value{0};
};
static std::array<ppu_web_hle_call_counter, 64> g_ppu_web_direct_hle_calls{};

u64 ppu_web_direct_hle_call_count()
{
	u64 total = 0;
	for (const auto& counter : g_ppu_web_direct_hle_calls)
		total += counter.value.load(std::memory_order_relaxed);
	return total;
}
std::atomic<u64> g_ppu_web_unregistered_hle_calls{0};
std::atomic<u64> g_ppu_web_firmware_hle_call_count{0};

// Diagnostic only. Count the actual post-resolution route, including cache
// hits. A NID can be shared by several modules, so keep the selected route.
namespace
{
	struct import_sample
	{
		std::atomic<u64> key{0};
		std::atomic<u64> hle{0}, guest{0}, transfers{0};
	};

	std::array<import_sample, 2048> import_samples{};
	std::atomic<bool> profile_imports{false};
	std::atomic<u64> dropped_imports{0};

	import_sample* sample_import(u32 nid, u32 route = 0)
	{
		const u64 sample_key = (u64{route} << 32) | nid;
		for (u32 probe = 0; probe < import_samples.size(); ++probe)
		{
			auto& slot = import_samples[(nid + (route >> 2) + probe) % import_samples.size()];
			u64 key = slot.key.load(std::memory_order_relaxed);
			if ((!key && slot.key.compare_exchange_strong(key, sample_key, std::memory_order_relaxed)) || key == sample_key)
				return &slot;
		}
		dropped_imports.fetch_add(1, std::memory_order_relaxed);
		return nullptr;
	}
}

void ppu_web_profile_imports_enable()
{
	profile_imports.store(true, std::memory_order_relaxed);
}

void ppu_web_append_import_profile(std::string& report)
{
	struct provider_info
	{
		const ppu_static_module* module = nullptr;
		u32 nid = 0;
	};

	std::vector<provider_info> providers(ppu_function_manager::get().size());
	for (const auto& [name, module] : ppu_module_manager::get())
	{
		if (!module)
			continue;
		for (const auto& [nid, function] : module->functions)
		{
			if (function.index < providers.size())
				providers[function.index] = {module, nid};
		}
	}

	fmt::append(report, R"(,"importProfile":{"dropped":%u,"calls":[)", dropped_imports.load());
	bool first = true;
	for (const auto& slot : import_samples)
	{
		if (const u64 key = slot.key.load(std::memory_order_relaxed))
		{
			const u32 route = static_cast<u32>(key >> 32);
			fmt::append(report, R"(%s{"fnid":%u,"hle":%u,"guest":%u,"transfers":%u)",
				first ? "" : ",", static_cast<u32>(key), slot.hle.load(), slot.guest.load(), slot.transfers.load());
			if (route & 0x80000000u)
			{
				const u32 index = route & 0x7fffffffu;
				if (index < providers.size() && providers[index].module)
				{
					const auto& provider = providers[index];
					fmt::append(report, R"(,"provider":{"module":"%s","fnid":%u})", provider.module->name, provider.nid);
				}
			}
			else if (route)
			{
				fmt::append(report, R"(,"guestTarget":%u)", route << 2);
			}
			report += '}';
			first = false;
		}
	}
	report += "]}";
}
static atomic_t<bool> g_ppu_web_batched_diagnostics{true};
static atomic_t<bool> g_ppu_web_boundary_history{false};
static std::mutex g_ppu_web_instance_spans_mutex;
static atomic_t<u32> g_ppu_web_instance_spans_generation{0};
static std::vector<ppu_wasm_dispatch_context> g_ppu_web_instance_spans;

enum class ppu_web_boundary_kind : u8
{
	compiled,
	hook_enter,
	hook_return,
	direct_enter,
	direct_return,
	fast_call,
	fast_return,
};

struct ppu_web_boundary_entry
{
	u64 sequence = 0;
	u32 kind = 0;
	u32 id = 0;
	u32 pc = 0;
	u32 aot_index = 0;
	u32 target = 0;
	u32 fnid = 0;
	u32 cia = 0;
	u32 lr = 0;
	u32 r1 = 0;
	u32 r29 = 0;
	u32 ctr = 0;
	u32 r0 = 0;
	u32 r2 = 0;
	u32 r3 = 0;
	u32 r4 = 0;
	u32 r5 = 0;
	u32 r11 = 0;
	u32 r12 = 0;
	u32 expected = 0;
	u32 actual = 0;
	u32 state = 0;
};

thread_local std::array<ppu_web_boundary_entry, 32> tl_ppu_web_boundaries{};
thread_local u64 tl_ppu_web_boundary_sequence = 0;
thread_local u32 tl_ppu_web_watch_value = 0;
thread_local bool tl_ppu_web_watch_initialized = false;

struct ppu_web_direct_hle_trace_t
{
	u32 target = 0;
	u32 fnid = 0;
	u32 lr = 0;
	u32 cia = 0;
	u64 frame_lr = 0;
	u64 r2_before = 0;
	u64 r1_before = 0;
	u64 r3_before = 0;
	u64 r4_before = 0;
	u64 r29_before = 0;
	u64 r30_before = 0;
	u64 r31_before = 0;
	u64 toc_slot_before = 0;
	u64 r2_after = 0;
	u64 r1_after = 0;
	u64 r29_after = 0;
	u64 r30_after = 0;
	u64 r31_after = 0;
	u64 toc_slot_after = 0;
};

thread_local ppu_web_direct_hle_trace_t tl_ppu_web_direct_hle_trace{};

void ppu_web_record_boundary(const ppu_thread& ppu, ppu_web_boundary_kind kind, u32 pc, u32 aot_index = 0,
	u32 target = 0, u32 fnid = 0, u32 expected = 0, u32 actual = 0)
{
	const u64 sequence = ++tl_ppu_web_boundary_sequence;
	if (const u32 publish_pc = g_ppu_web_descriptor_publish_pc.load(); publish_pc && publish_pc == pc) [[unlikely]]
	{
		const u32 reg = g_ppu_web_descriptor_publish_register.load();
		const u32 offset = g_ppu_web_descriptor_publish_offset.load();
		const u32 source_stack_offset = g_ppu_web_descriptor_source_stack_offset.load();
		const u32 source_slot = source_stack_offset == umax ? 0 : static_cast<u32>(ppu.gpr[1]) + source_stack_offset;
		spu_web_record_descriptor_publish(static_cast<u32>(ppu.gpr[reg]) + offset, pc, ppu.id, source_slot, offset);
	}
	if (const u32 watch = g_ppu_web_watch_address; watch && vm::check_addr<4>(watch))
	{
		const u32 value = vm::read32(watch);
		if (!tl_ppu_web_watch_initialized || value != tl_ppu_web_watch_value)
		{
			std::fprintf(stderr,
				"RPCS3 Web PPU boundary watch: seq=%llu address=0x%08x old=%s0x%08x value=0x%08x kind=%u pc=0x%08x aot=%u target=0x%08x fnid=0x%08x id=0x%x lr=0x%08x r3=0x%08x r11=0x%08x r12=0x%08x\n",
				static_cast<unsigned long long>(sequence), watch,
				tl_ppu_web_watch_initialized ? "" : "uninitialized:", tl_ppu_web_watch_value, value,
				static_cast<u32>(kind), pc, aot_index, target, fnid, ppu.id, static_cast<u32>(ppu.lr),
				static_cast<u32>(ppu.gpr[3]), static_cast<u32>(ppu.gpr[11]), static_cast<u32>(ppu.gpr[12]));
			tl_ppu_web_watch_value = value;
			tl_ppu_web_watch_initialized = true;
		}
	}
	auto& entry = tl_ppu_web_boundaries[sequence & 31u];
	entry = {
		.sequence = sequence,
		.kind = static_cast<u32>(kind),
		.id = ppu.id,
		.pc = pc,
		.aot_index = aot_index,
		.target = target,
		.fnid = fnid,
		.cia = ppu.cia,
		.lr = static_cast<u32>(ppu.lr),
		.r1 = static_cast<u32>(ppu.gpr[1]),
		.r29 = static_cast<u32>(ppu.gpr[29]),
		.ctr = static_cast<u32>(ppu.ctr),
		.r0 = static_cast<u32>(ppu.gpr[0]),
		.r2 = static_cast<u32>(ppu.gpr[2]),
		.r3 = static_cast<u32>(ppu.gpr[3]),
		.r4 = static_cast<u32>(ppu.gpr[4]),
		.r5 = static_cast<u32>(ppu.gpr[5]),
		.r11 = static_cast<u32>(ppu.gpr[11]),
		.r12 = static_cast<u32>(ppu.gpr[12]),
		.expected = expected,
		.actual = actual,
		.state = static_cast<u32>(ppu.state.load()),
	};
}

static void ppu_web_record_dispatch_state(ppu_thread& ppu, u32 kind, u32 source, u32 target, u32 index)
{
	ppu.web_dispatch_prev_source = ppu.web_dispatch_source;
	ppu.web_dispatch_prev_target = ppu.web_dispatch_target;
	ppu.web_dispatch_prev_index = ppu.web_dispatch_index;
	ppu.web_dispatch_prev_r0 = ppu.web_dispatch_r0;
	ppu.web_dispatch_prev_r1 = ppu.web_dispatch_r1;
	ppu.web_dispatch_prev_r2 = ppu.web_dispatch_r2;
	ppu.web_dispatch_prev_lr = ppu.web_dispatch_lr;
	ppu.web_dispatch_prev_kind = ppu.web_dispatch_kind;
	ppu.web_dispatch_prev_r3 = ppu.web_dispatch_r3;
	ppu.web_dispatch_prev_r4 = ppu.web_dispatch_r4;
	ppu.web_dispatch_prev_r11 = ppu.web_dispatch_r11;
	ppu.web_dispatch_prev_r12 = ppu.web_dispatch_r12;
	ppu.web_dispatch_prev_r2_full = ppu.web_dispatch_r2_full;
	ppu.web_dispatch_source = source;
	ppu.web_dispatch_target = target;
	ppu.web_dispatch_index = index;
	ppu.web_dispatch_r0 = static_cast<u32>(ppu.gpr[0]);
	ppu.web_dispatch_r1 = static_cast<u32>(ppu.gpr[1]);
	ppu.web_dispatch_r2 = static_cast<u32>(ppu.gpr[2]);
	ppu.web_dispatch_lr = static_cast<u32>(ppu.lr);
	ppu.web_dispatch_kind = kind;
	ppu.web_dispatch_r3 = static_cast<u32>(ppu.gpr[3]);
	ppu.web_dispatch_r4 = static_cast<u32>(ppu.gpr[4]);
	ppu.web_dispatch_r11 = static_cast<u32>(ppu.gpr[11]);
	ppu.web_dispatch_r12 = static_cast<u32>(ppu.gpr[12]);
	ppu.web_dispatch_r2_full = ppu.gpr[2];
}

void ppu_web_register_instance_span(u32 begin, u32 end)
{
	ensure(begin < end);
	std::lock_guard lock(g_ppu_web_instance_spans_mutex);
	const auto pos = std::lower_bound(g_ppu_web_instance_spans.begin(), g_ppu_web_instance_spans.end(), begin,
		[](const ppu_wasm_dispatch_context& span, u32 b) { return span.table_begin < b; });
	g_ppu_web_instance_spans.insert(pos, {begin, end});
	g_ppu_web_instance_spans_generation++;
}

static ppu_wasm_dispatch_context ppu_web_instance_span(u32 index)
{
	struct cached_span
	{
		u32 first = 1;
		u32 last = 0;
		ppu_wasm_dispatch_context context{};
	};
	thread_local std::array<cached_span, 4> recent{};
	thread_local u32 next = 0;
	thread_local u32 generation = umax;

	const u32 current_generation = g_ppu_web_instance_spans_generation.load();
	if (generation != current_generation) [[unlikely]]
	{
		recent = {};
		next = 0;
		generation = current_generation;
	}
	for (const auto& cached : recent)
	{
		if (index >= cached.first && index <= cached.last)
			return cached.context;
	}

	std::lock_guard lock(g_ppu_web_instance_spans_mutex);
	const auto found = std::upper_bound(g_ppu_web_instance_spans.begin(), g_ppu_web_instance_spans.end(), index,
		[](u32 slot, const ppu_wasm_dispatch_context& span) { return slot < span.table_begin; });
	const u32 last = found == g_ppu_web_instance_spans.end() ? static_cast<u32>(umax) : found->table_begin - 1;
	auto& cached = recent[next++ % recent.size()];
	if (found != g_ppu_web_instance_spans.begin())
	{
		const auto& span = *std::prev(found);
		if (span.contains(index))
		{
			cached = {span.table_begin, std::min(last, span.table_end - 1), span};
			return span;
		}
		cached = {span.table_end, last, {}};
	}
	else
	{
		cached = {0, last, {}};
	}
	return {};
}


void ppu_web_batched_diagnostics_enable(bool enabled)
{
	g_ppu_web_batched_diagnostics = enabled;
}

void ppu_web_boundary_history_enable(bool enabled)
{
	g_ppu_web_boundary_history = enabled;
}

// Execution-local diagnostics: shared counters describe progress, never drive execution.
// Publish at most once per 256 dispatcher entries and flush on normal or exceptional exit.
class ppu_web_execution_counters;
static thread_local ppu_web_execution_counters* tl_ppu_web_counters = nullptr;

class ppu_web_execution_counters
{
	const bool batched = g_ppu_web_batched_diagnostics.load();
	const u32 thread_id;
	ppu_web_execution_counters* const previous = tl_ppu_web_counters;
	u32 entries = 0;
	u32 interpreted = 0;
	u32 compiled = 0;
	u32 hle = 0;
	u32 direct_hle = 0;
	u32 firmware_hle = 0;
	u32 last_pc = 0;

public:
	explicit ppu_web_execution_counters(u32 id) : thread_id(id)
	{
		tl_ppu_web_counters = batched ? this : nullptr;
	}

	~ppu_web_execution_counters()
	{
		flush();
		tl_ppu_web_counters = previous;
	}

	void flush()
	{
		if (interpreted) g_ppu_web_instruction_count += std::exchange(interpreted, 0);
		if (compiled) g_ppu_web_aot_dispatch_count += std::exchange(compiled, 0);
		if (hle) g_ppu_web_hle_hook_count += std::exchange(hle, 0);
		if (direct_hle) flush_direct_hle();
		if (firmware_hle) g_ppu_web_firmware_hle_call_count.fetch_add(std::exchange(firmware_hle, 0), std::memory_order_relaxed);
		if (entries) g_ppu_web_last_pc = last_pc;
		entries = 0;
	}

	void enter(u32 pc)
	{
		if (entries == 256) flush();
		last_pc = pc;
		++entries;
		if (!batched) g_ppu_web_last_pc = pc;
	}

	void compiled_entry()
	{
		if (batched) ++compiled;
		else g_ppu_web_aot_dispatch_count++;
	}

	void hle_entry()
	{
		if (batched) ++hle;
		else g_ppu_web_hle_hook_count++;
	}

	void interpreted_entry() { ++interpreted; }

	bool firmware_hle_entry()
	{
		if (!batched) return false;
		++firmware_hle;
		return true;
	}

	bool direct_hle_entry(u32 id)
	{
		if (id != thread_id) return false;
		if (++direct_hle == 256) flush_direct_hle();
		return true;
	}

private:
	void flush_direct_hle()
	{
		g_ppu_web_direct_hle_calls[thread_id % g_ppu_web_direct_hle_calls.size()].value.fetch_add(
			std::exchange(direct_hle, 0), std::memory_order_relaxed);
	}
};


// Diagnostic: which compiled blocks a run actually enters. A title's bundle holds every block the
// analyser found, and every worker running a PPU thread has to hold all of them in its function
// table, so knowing how many are ever entered says what a bundle built from a profile would cost.
static std::array<atomic_t<u64>, (1u << 20) / 64> g_ppu_web_block_used{};
static atomic_t<u64> g_ppu_web_block_used_count{0};
static atomic_t<u32> g_ppu_web_block_base{0};
static atomic_t<bool> g_ppu_web_profile_blocks{false};

extern void ppu_web_profile_blocks(bool enabled)
{
	g_ppu_web_profile_blocks = enabled;
}

extern void ppu_web_set_block_base(u32 base)
{
	g_ppu_web_block_base = base;
}

extern u64 ppu_web_blocks_used()
{
	return g_ppu_web_block_used_count.load();
}

// Guest addresses entered, one bit per instruction slot over the first 32 MB, which covers a
// title's code segments. Reported by rpcs3_web_ppu_used_blocks so a bundle can be built from a
// profile instead of from everything the analyser found.
static constexpr u32 ppu_web_used_span = 32u << 20;
static std::array<atomic_t<u64>, ppu_web_used_span / 4 / 64> g_ppu_web_address_used{};

// The entered addresses themselves, which are a small fraction of the span the bitmap covers
extern u32 ppu_web_copy_used(u32* out, u32 max)
{
	u32 count = 0;

	for (u32 word = 0; word < g_ppu_web_address_used.size(); word++)
	{
		u64 bits = g_ppu_web_address_used[word].load();

		while (bits)
		{
			const u32 bit = std::countr_zero(bits);
			bits &= bits - 1;

			if (count < max) out[count] = ((word * 64) + bit) * 4;
			count++;
		}
	}

	return count;
}

static inline void ppu_web_note_block(u32 index, u32 address)
{
	const u32 slot = index - g_ppu_web_block_base.raw();

	if (slot < (1u << 20))
	{
		auto& word = g_ppu_web_block_used[slot / 64];
		const u64 bit = 1ull << (slot % 64);
		if (word.raw() & bit) [[likely]]
		{
			return;
		}
		if (!(word.fetch_or(bit) & bit))
		{
			g_ppu_web_block_used_count++;
		}
	}

	if (address < ppu_web_used_span)
	{
		auto& word = g_ppu_web_address_used[(address / 4) / 64];
		const u64 bit = 1ull << ((address / 4) % 64);
		if (!(word.raw() & bit)) word |= bit;
	}
}

static inline u32 ppu_web_aot_lookup(u32 addr)
{
	const auto page = ppu_web_dispatch_page_for(addr, false);
	if (!page)
	{
		return 0;
	}

	const u32 index = (addr & 0xffff) / sizeof(u32);
	if (page->hooks[index].load(std::memory_order_acquire))
	{
		return 0;
	}

	return page->aot[index].load(std::memory_order_acquire);
}

// A tier slot with this bit set is not a table index: it counts the times the interpreter entered a
// block the analyser found and the tier has not compiled yet, and carries the queued marker once the
// tier has taken it. Table indices are far below the bit, so one slot carries both.
static constexpr u32 ppu_web_jit_tag = 0x8000'0000;
static constexpr u32 ppu_web_jit_queued = 0x4000'0000;

u32 g_ppu_web_jit_threshold = 1;

// A block this worker's table does not hold yet stays on the interpreter, which is silent otherwise
atomic_t<u32> g_ppu_web_jit_unplaced{0};
atomic_t<u32> g_ppu_web_jit_syncs{0};

extern bool ppu_web_jit_enqueue(u32 addr);
extern u32 ppu_web_jit_enabled();

// The block starts the analyser found, marked so the interpreter can count its entries
extern void ppu_web_jit_mark_entry(u32 addr)
{
	const auto page = ppu_web_dispatch_page_for(addr, true);
	const u32 index = (addr & 0xffff) / sizeof(u32);

	if (page->hooks[index].load(std::memory_order_acquire) || page->aot[index].load(std::memory_order_acquire))
	{
		// A hook owns the address, or a bundle already carries the block
		return;
	}

	u32 expected = 0;
	page->jit[index].compare_exchange_strong(expected, ppu_web_jit_tag, std::memory_order_release, std::memory_order_relaxed);
}

// The tier's answer for a block; a hooked address, and one a bundle already carries, keep theirs
extern void ppu_web_jit_publish(u32 addr, u32 table_index)
{
	const auto page = ppu_web_dispatch_page_for(addr, true);
	const u32 index = (addr & 0xffff) / sizeof(u32);

	if (page->hooks[index].load(std::memory_order_acquire) || page->aot[index].load(std::memory_order_acquire))
	{
		return;
	}

	page->jit[index].store(table_index, std::memory_order_release);
}

// Interpreter: an uncompiled block start was entered
static NEVER_INLINE void ppu_web_jit_note(ppu_web_dispatch_page* page, u32 index, u32 addr, u32 slot)
{
	if (slot == (ppu_web_jit_tag | ppu_web_jit_queued))
	{
		return;
	}

	const u32 count = (slot & ~(ppu_web_jit_tag | ppu_web_jit_queued)) + 1;

	if (count >= g_ppu_web_jit_threshold)
	{
		u32 expected = slot;
		if (page->jit[index].compare_exchange_strong(expected, ppu_web_jit_tag | ppu_web_jit_queued, std::memory_order_release, std::memory_order_relaxed))
		{
			// A refused block starts its count again rather than resting one short of the threshold:
			// it stays eligible while it is hot, without offering itself on every entry to a queue
			// that is full.
			if (!ppu_web_jit_enqueue(addr))
			{
				page->jit[index].store(ppu_web_jit_tag, std::memory_order_relaxed);
			}
		}

		return;
	}

	page->jit[index].store(ppu_web_jit_tag | count, std::memory_order_relaxed);
}

static atomic_t<u32> g_ppu_web_aot_registered_count{0};

extern u32 ppu_web_aot_blocks()
{
	return g_ppu_web_aot_registered_count.load();
}

#ifdef RPCS3_STATIC_TITLE_LINK
extern "C" u32 rpcs3_web_lookup_static_title_fn(u32 addr);
#endif
// (guest address, table index) pairs; hooked addresses stay with the hook
extern void ppu_web_aot_register(const u32* pairs, u32 count)
{
	g_ppu_web_aot_registered_count += count;
	for (u32 i = 0; i < count; i++)
	{
		const u32 addr = pairs[i * 2];
		const u32 table_index = pairs[i * 2 + 1];
		const auto page = ppu_web_dispatch_page_for(addr, true);
		const u32 index = (addr & 0xffff) / sizeof(u32);
		if (page->hooks[index].load(std::memory_order_acquire))
		{
			continue;
		}

		page->aot[index].store(table_index, std::memory_order_release);
	}
}

extern void* ppu_web_aot_exec_base()
{
	return s_ppu_web_dispatch_dir.pages.data();
}

extern void ppu_web_set_page_seg0(u32 page_idx, u32 seg0)
{
	if (page_idx < 0x10000u)
	{
		s_ppu_web_dispatch_dir.page_seg0[page_idx].store(seg0, std::memory_order_release);
	}
}

extern void ppu_web_clear_prx_range(u32 addr, u32 size)
{
	if (!size)
	{
		return;
	}
	const u32 end = addr + size;
	for (u32 p = (addr >> 16), last_p = ((end - 1) >> 16); p <= last_p && p < 0x10000u; ++p)
	{
		s_ppu_web_dispatch_dir.page_seg0[p].store(0, std::memory_order_release);
		if (auto* page = s_ppu_web_dispatch_dir.pages[p].load(std::memory_order_acquire))
		{
			const u32 page_start = std::max<u32>(addr, p << 16);
			const u32 page_end = std::min<u32>(end, (p + 1u) << 16);
			for (u32 a = page_start; a < page_end; a += 4)
			{
				const u32 slot = (a & 0xffffu) >> 2;
				page->aot[slot].store(0, std::memory_order_release);
				page->jit[slot].store(0, std::memory_order_release);
				page->decoded[slot].store(0, std::memory_order_release);
			}
		}
	}
}

extern u32 ppu_web_aot_registered(u32 addr)
{
	return ppu_web_aot_lookup(addr);
}
#else
static inline ppu_intrp_func_t ppu_read(u32 addr)
{
	return read_from_ptr_unsafe<ppu_intrp_func_t>(ppu_ptr(addr));
}

static inline void ppu_write(u32 addr, ppu_intrp_func_t function)
{
	write_to_ptr_unsafe<ppu_intrp_func_t>(ppu_ptr(addr), function);
}
#endif

// Get interpreter cache value
static ppu_intrp_func_t ppu_cache(u32 addr)
{
	if (g_cfg.core.ppu_decoder != ppu_decoder_type::_static)
	{
		fmt::throw_exception("Invalid PPU decoder");
	}

	return g_fxo->get<ppu_interpreter_rt>().decode(vm::read32(addr));
}

static ppu_intrp_func ppu_ret = {[](ppu_thread& ppu, ppu_opcode_t, be_t<u32>* this_op, ppu_intrp_func*)
{
	// Fix PC and return (step execution)
	ppu.cia = vm::get_addr(this_op);
	return;
}};

#ifdef RPCS3_WEB
u32 ppu_web_interpreter_step(ppu_thread& ppu)
{
	if (!vm::check_addr<4>(ppu.cia, vm::page_executable))
	{
		return ppu.cia;
	}

	const u32 pc = ppu.cia;
	const auto op = vm::_ptr<u32>(pc);
	const u32 opcode = *op;
	ppu_read(pc, opcode)(ppu, {opcode}, op, &ppu_ret);
	return ppu.cia;
}

extern u32 ppu_web_direct_hle_bridge(ppu_thread& ppu, const void* base_ptr)
{
	static thread_local u32 tl_bridge_calls = 0;
	static thread_local u32 tl_bridge_interpreted = 0;
	static thread_local u32 tl_bridge_compiled = 0;
	static thread_local u32 tl_bridge_hle = 0;

	const u32 calls = ++tl_bridge_calls;
	if ((calls & 255u) == 0) [[unlikely]]
	{
		if (tl_bridge_interpreted) g_ppu_web_instruction_count += std::exchange(tl_bridge_interpreted, 0);
		if (tl_bridge_compiled) g_ppu_web_aot_dispatch_count += std::exchange(tl_bridge_compiled, 0);
		if (tl_bridge_hle) g_ppu_web_hle_hook_count += std::exchange(tl_bridge_hle, 0);
		g_ppu_web_last_pc = ppu.cia;
	}

	if (ppu.state.load() || !base_ptr || ((calls & 1023u) == 0)) [[unlikely]]
	{
		return 0;
	}

	const auto* web_context = static_cast<const ppu_wasm_dispatch_context*>(base_ptr);
	u32 cached_page_idx = 0xffff'ffffu;
	ppu_web_dispatch_page* cached_page = nullptr;

	for (u32 step = 0; step < 64; ++step)
	{
		const u32 pc = ppu.cia;
		if (!pc) [[unlikely]]
		{
			return 0;
		}

		const u32 page_idx = pc >> 16;
		if (page_idx != cached_page_idx || !cached_page)
		{
			cached_page_idx = page_idx;
			cached_page = ppu_web_dispatch_page_for(pc, false);
			if (!cached_page) [[unlikely]]
			{
				return 0;
			}
		}

		const u32 slot = (pc & 0xffff) / sizeof(u32);
		if (const auto hook = cached_page->hooks[slot].load(std::memory_order_acquire))
		{
			const auto op = vm::_ptr<u32>(pc);
			const u32 opcode = *op;
			ppu_web_record_dispatch_state(ppu, 5, pc, pc, 0);
			ppu_web_record_boundary(ppu, ppu_web_boundary_kind::hook_enter, pc);
			hook(ppu, {opcode}, op, &ppu_ret);
			ppu_web_record_boundary(ppu, ppu_web_boundary_kind::hook_return, pc, 0, 0, 0, pc, ppu.cia);
			++tl_bridge_hle;
			if (ppu.state.load()) [[unlikely]]
			{
				return 0;
			}
			continue;
		}

		u32 aot_index = cached_page->aot[slot].load(std::memory_order_acquire);
		if (!aot_index)
		{
			const u32 jit_val = cached_page->jit[slot].load(std::memory_order_acquire);
			if (jit_val && !(jit_val & ppu_web_jit_tag))
			{
				aot_index = jit_val;
			}
		}
		if (aot_index)
		{
			if (web_context->contains(aot_index))
			{
				++tl_bridge_compiled;
				return aot_index;
			}
			return 0;
		}

		if (!vm::check_addr<4>(pc, vm::page_executable)) [[unlikely]]
		{
			return 0;
		}

		if (ppu_web_codegen_fail_closed())
		{
			fmt::throw_exception("PPU AOT fail-closed: no compiled bridge target for guest PC 0x%08x", pc);
		}

		const auto op = vm::_ptr<u32>(pc);
		const u32 opcode = *op;
		const auto fn = ppu_read(pc, opcode);
		fn(ppu, {opcode}, op, &ppu_ret);
		++tl_bridge_interpreted;
		if (ppu.state.load()) [[unlikely]]
		{
			return 0;
		}
	}

	return 0;
}
#endif

static void ppu_fallback(ppu_thread& ppu, ppu_opcode_t op, be_t<u32>* this_op, ppu_intrp_func* next_fn)
{
	const auto _pc = vm::get_addr(this_op);
	const auto _fn = ppu_cache(_pc);
	ppu_write(_pc, _fn);
	return _fn(ppu, op, this_op, next_fn);
}

// TODO: Make this a dispatch call
void ppu_recompiler_fallback(ppu_thread& ppu)
{
	perf_meter<"PPUFALL1"_u64> perf0;

	const ppu_codegen_policy policy = make_ppu_codegen_policy(ppu_backend_kind::jit, ppu_target_kind::native);
	if (policy.fail_closed)
	{
		fmt::throw_exception("PPU AOT fail-closed: unregistered native PPU target at 0x%08x (LR=0x%08x)", ppu.cia, static_cast<u32>(ppu.lr));
	}

	if (g_cfg.core.ppu_debug)
	{
		ppu_log.error("Unregistered PPU Function (LR=0x%x)", ppu.lr);
	}

	const auto& table = g_fxo->get<ppu_interpreter_rt>();

	while (true)
	{
		if (uptr func = uptr(ppu_read(ppu.cia)); func != reinterpret_cast<uptr>(ppu_recompiler_fallback_ghc))
		{
			// We found a recompiler function at cia, return
			break;
		}

		// Run one instruction in interpreter (TODO)
		const u32 op = vm::read32(ppu.cia);
		table.decode(op)(ppu, {op}, vm::_ptr<u32>(ppu.cia), &ppu_ret);

		if (ppu.test_stopped())
		{
			break;
		}
	}
}

void ppu_reservation_fallback(ppu_thread& ppu)
{
	perf_meter<"PPUFALL2"_u64> perf0;

	const auto& table = g_fxo->get<ppu_interpreter_rt>();

	while (true)
	{
		// Run one instruction in interpreter (TODO)
		const u32 op = vm::read32(ppu.cia);
		table.decode(op)(ppu, {op}, vm::_ptr<u32>(ppu.cia), &ppu_ret);

		if (!ppu.raddr || !ppu.use_full_rdata)
		{
			// We've escaped from reservation, return.
			return;
		}

		if (ppu.test_stopped())
		{
			return;
		}
	}
}

u32 ppu_read_mmio_aware_u32(u8* vm_base, u32 eal)
{
	if (eal >= RAW_SPU_BASE_ADDR)
	{
		// RawSPU MMIO
		auto thread = idm::get_unlocked<named_thread<spu_thread>>(spu_thread::find_raw_spu((eal - RAW_SPU_BASE_ADDR) / RAW_SPU_OFFSET));

		if (!thread)
		{
			// Access Violation
		}
		else if ((eal - RAW_SPU_BASE_ADDR) % RAW_SPU_OFFSET + sizeof(u32) - 1 < SPU_LS_SIZE) // LS access
		{
		}
		else if (u32 value{}; thread->read_reg(eal, value))
		{
			return std::bit_cast<be_t<u32>>(value);
		}
		else
		{
			fmt::throw_exception("Invalid RawSPU MMIO offset (addr=0x%x)", eal);
		}
	}

	// Value is assumed to be swapped
	return read_from_ptr_unsafe<u32>(vm_base, eal);
}

void ppu_write_mmio_aware_u32(u8* vm_base, u32 eal, u32 value)
{
	if (eal >= RAW_SPU_BASE_ADDR)
	{
		// RawSPU MMIO
		auto thread = idm::get_unlocked<named_thread<spu_thread>>(spu_thread::find_raw_spu((eal - RAW_SPU_BASE_ADDR) / RAW_SPU_OFFSET));

		if (!thread)
		{
			// Access Violation
		}
		else if ((eal - RAW_SPU_BASE_ADDR) % RAW_SPU_OFFSET + sizeof(u32) - 1 < SPU_LS_SIZE) // LS access
		{
		}
		else if (thread->write_reg(eal, std::bit_cast<be_t<u32>>(value)))
		{
			return;
		}
		else
		{
			fmt::throw_exception("Invalid RawSPU MMIO offset (addr=0x%x)", eal);
		}
	}

	// Value is assumed swapped
	write_to_ptr_unsafe<u32>(vm_base + eal, value);
}

extern bool ppu_test_address_may_be_mmio(std::span<const be_t<u32>> insts)
{
	std::set<u32> reg_offsets;
	bool found_raw_spu_base = false;
	bool found_spu_area_offset_element = false;

	for (u32 inst : insts)
	{
		// Common around MMIO (orders IO)
		if (inst == ppu_instructions::EIEIO())
		{
			return true;
		}

		const u32 op_imm16 = (inst & 0xfc00ffff);

		// RawSPU MMIO base
		// 0xe00000000 is a common constant so try to find an ORIS 0x10 or ADDIS 0x10 nearby (for multiplying SPU ID by it)
		if (op_imm16 == ppu_instructions::ADDIS({}, {}, -0x2000) || op_imm16 == ppu_instructions::ORIS({}, {}, 0xe000)  || op_imm16 == ppu_instructions::XORIS({}, {}, 0xe000))
		{
			found_raw_spu_base = true;

			if (found_spu_area_offset_element)
			{
				// Found both
				return true;
			}
		}
		else if (op_imm16 == ppu_instructions::ORIS({}, {}, 0x10) || op_imm16 == ppu_instructions::ADDIS({}, {}, 0x10))
		{
			found_spu_area_offset_element = true;

			if (found_raw_spu_base)
			{
				// Found both
				return true;
			}
		}
		// RawSPU MMIO base + problem state offset
		else if (op_imm16 == ppu_instructions::ADDIS({}, {}, -0x1ffc))
		{
			return true;
		}
		else if (op_imm16 == ppu_instructions::ORIS({}, {}, 0xe004))
		{
			return true;
		}
		else if (op_imm16 == ppu_instructions::XORIS({}, {}, 0xe004))
		{
			return true;
		}
		// RawSPU MMIO base + problem state offset + 64k of SNR1 offset
		else if (op_imm16 == ppu_instructions::ADDIS({}, {}, -0x1ffb))
		{
			return true;
		}
		else if (op_imm16 == ppu_instructions::ORIS({}, {}, 0xe005))
		{
			return true;
		}
		else if (op_imm16 == ppu_instructions::XORIS({}, {}, 0xe005))
		{
			return true;
		}
		// RawSPU MMIO base + problem state offset + 264k of SNR2 offset (STW allows 32K+- offset so in order to access SNR2 it needs to first add another 64k)
		// SNR2 is the only register currently implemented that has its 0x80000 bit is set so its the only one its hardcoded access is done this way
		else if (op_imm16 == ppu_instructions::ADDIS({}, {}, -0x1ffa))
		{
			return true;
		}
		else if (op_imm16 == ppu_instructions::ORIS({}, {}, 0xe006))
		{
			return true;
		}
		else if (op_imm16 == ppu_instructions::XORIS({}, {}, 0xe006))
		{
			return true;
		}
		// Try to detect a function that receives RawSPU problem state base pointer as an argument
		else if ((op_imm16 & ~0xffff) == ppu_instructions::LWZ({}, {}, 0) ||
			(op_imm16 & ~0xffff) == ppu_instructions::STW({}, {}, 0) ||
			(op_imm16 & ~0xffff) == ppu_instructions::ADDI({}, {}, 0))
		{
			const bool is_load = (op_imm16 & ~0xffff) == ppu_instructions::LWZ({}, {}, 0);
			const bool is_store = (op_imm16 & ~0xffff) == ppu_instructions::STW({}, {}, 0);
			const bool is_neither = !is_store && !is_load;
			const bool is_snr = (is_store || is_neither) && ((op_imm16 & 0xffff) == (SPU_RdSigNotify2_offs & 0xffff) || (op_imm16 & 0xffff) == (SPU_RdSigNotify1_offs & 0xffff));

			if (is_snr || spu_thread::test_is_problem_state_register_offset(op_imm16 & 0xffff, is_load || is_neither, is_store || is_neither))
			{
				reg_offsets.insert(op_imm16 & 0xffff);

				if (reg_offsets.size() >= 2)
				{
					// Assume high MMIO likelyhood if more than one offset appears in nearby code
					// Such as common IN_MBOX + OUT_MBOX
					return true;
				}
			}
		}
	}

	return false;
}

struct ppu_toc_manager
{
	std::unordered_map<u32, u32> toc_map;

	shared_mutex mutex;
};

static void ppu_check_toc(ppu_thread& ppu, ppu_opcode_t op, be_t<u32>* this_op, ppu_intrp_func* next_fn)
{
	ppu.cia = vm::get_addr(this_op);

	{
		auto& toc_manager = g_fxo->get<ppu_toc_manager>();

		reader_lock lock(toc_manager.mutex);

		auto& ppu_toc = toc_manager.toc_map;

		const auto found = ppu_toc.find(ppu.cia);

		if (found != ppu_toc.end())
		{
			const u32 toc = atomic_storage<u32>::load(found->second);

			// Compare TOC with expected value
			if (toc != umax && ppu.gpr[2] != toc)
			{
				ppu_log.error("Unexpected TOC (0x%x, expected 0x%x)", ppu.gpr[2], toc);
				atomic_storage<u32>::exchange(found->second, u32{umax});
			}
		}
	}

	// Fallback to the interpreter function
	return ppu_cache(ppu.cia)(ppu, op, this_op, next_fn);
}

extern void ppu_register_range(u32 addr, u32 size)
{
	if (!size)
	{
		ppu_log.error("ppu_register_range(0x%x): empty range", addr);
		return;
	}

	size = utils::align(size + addr % 0x10000, 0x10000);
	addr &= -0x10000;

#if defined(RPCS3_WEB_INTERPRETER_ONLY)
	// Browser dispatch decodes directly from guest memory. There is no 8-GiB
	// host function-pointer alias and no relocation-segment mirror to commit.
	ensure(vm::page_protect(addr, size, 0, vm::page_executable));
	return;
#else
	// Register executable range at
	utils::memory_commit(ppu_ptr(addr), u64{size} * 2, utils::protection::rw);
	ensure(vm::page_protect(addr, size, 0, vm::page_executable));

	// Segment data
	utils::memory_commit(ppu_seg_ptr(addr), size >> 1, utils::protection::rw);

	if (g_cfg.core.ppu_debug)
	{
		utils::memory_commit(vm::g_stat_addr + addr, size);
	}

	const u64 seg_base = addr;

	while (size)
	{
		if (g_cfg.core.ppu_decoder == ppu_decoder_type::llvm)
		{
			// Assume addr is the start of first segment of PRX
			write_to_ptr_unsafe<uptr>(ppu_ptr(addr), std::bit_cast<uptr>(ppu_recompiler_fallback_ghc));
			write_to_ptr_unsafe<u16>(ppu_seg_ptr(addr), static_cast<u16>(seg_base >> 13));
		}
		else
		{
			write_to_ptr_unsafe<ppu_intrp_func_t>(ppu_ptr(addr), ppu_fallback);
			write_to_ptr_unsafe<u16>(ppu_seg_ptr(addr), 0);
		}

		addr += 4;
		size -= 4;
	}
#endif
}

static void ppu_far_jump(ppu_thread&, ppu_opcode_t, be_t<u32>*, ppu_intrp_func*);

extern void ppu_register_function_at(u32 addr, u32 size, ppu_intrp_func_t ptr = nullptr)
{
	// Initialize specific function
	if (ptr)
	{
		ppu_write(addr, ptr);
		return;
	}

	if (!size)
	{
		if (g_cfg.core.ppu_debug)
		{
			ppu_log.error("ppu_register_function_at(0x%x): empty range", addr);
		}

		return;
	}

	if (g_cfg.core.ppu_decoder == ppu_decoder_type::llvm)
	{
		return;
	}

#if defined(RPCS3_WEB_INTERPRETER_ONLY)
	// Ordinary browser dispatch uses an opcode-validated cache. Preserve only
	// explicit function hooks here; guest writes invalidate cached decoding by
	// changing the opcode observed on the next dispatch.
	return;
#else
	size = utils::align<u32>(size + addr % 4, 4);
	addr &= -4;

	// Initialize interpreter cache
	while (size)
	{
		if (auto old = ppu_read(addr); old != ppu_break && old != ppu_far_jump)
		{
			ppu_write(addr, ppu_cache(addr));
		}

		addr += 4;
		size -= 4;
	}
#endif
}

extern void ppu_register_function_at(u32 addr, u32 size, u64 ptr)
{
	return ppu_register_function_at(addr, size, reinterpret_cast<ppu_intrp_func_t>(ptr));
}

u32 ppu_get_exported_func_addr(u32 fnid, const std::string& module_name);

void ppu_return_from_far_jump(ppu_thread& ppu, ppu_opcode_t, be_t<u32>*, ppu_intrp_func*)
{
	auto& calls_info = ppu.hle_func_calls_with_toc_info;
	ensure(!calls_info.empty());

	// Branch to next instruction after far jump call entry with restored R2 and LR
	const auto restore_info = &calls_info.back();
	ppu.cia = restore_info->cia + 4;
	ppu.lr = restore_info->saved_lr;
	ppu.gpr[2] = restore_info->saved_r2;

	calls_info.pop_back();
}

static const bool s_init_return_far_jump_func = []
{
	REG_HIDDEN_FUNC_PURE(ppu_return_from_far_jump);
	return true;
}();

atomic_t<u32> g_ppu_far_jump_generation{1};

struct ppu_far_jumps_t
{
	struct all_info_t
	{
		u32 target;
		bool link;
		bool with_toc;
		std::string module_name;
		ppu_intrp_func_t func;

		u32 get_target(u32 pc, ppu_thread* ppu = nullptr) const
		{
			u32 direct_target = this->target;

			bool to_link = this->link;
			bool from_opd = this->with_toc;

			if (!this->module_name.empty())
			{
				direct_target = ppu_get_exported_func_addr(direct_target, this->module_name);
			}

			if (from_opd && !vm::check_addr<sizeof(ppu_func_opd_t)>(direct_target))
			{
				// Avoid reading unmapped memory under mutex
				from_opd = false;
			}

			if (from_opd)
			{
				auto& opd = vm::_ref<ppu_func_opd_t>(direct_target);
				direct_target = opd.addr;

				// We modify LR to custom values here
				to_link = false;

				if (ppu)
				{
					auto& calls_info = ppu->hle_func_calls_with_toc_info;

					// Save LR and R2
					// Set LR to the this ppu_return_from_far_jump branch for restoration of registers
					// NOTE: In order to clean up this information all calls must return in order
					auto& saved_info = calls_info.emplace_back();
					saved_info.cia = pc;
					saved_info.saved_lr = std::exchange(ppu->lr, g_fxo->get<ppu_function_manager>().func_addr(FIND_FUNC(ppu_return_from_far_jump), true));
					saved_info.saved_r2 = std::exchange(ppu->gpr[2], opd.rtoc);
				}
			}

			if (to_link && ppu)
			{
				ppu->lr = pc + 4;
			}

			return direct_target;
		}
	};

	ppu_far_jumps_t(int) noexcept {}

	std::map<u32, all_info_t> vals;
	std::pair<u32, u32> vals_range{0, 0};
#if !defined(RPCS3_WEB_INTERPRETER_ONLY)
	::jit_runtime rt;
#endif

	mutable shared_mutex mutex;

	void add_value(u32 addr, all_info_t info)
	{
		vals.insert_or_assign(addr, std::move(info));
		g_ppu_far_jump_generation.fetch_add(1);

		if (vals.size() == 1)
		{
			vals_range.first = addr;
			vals_range.second = addr;
		}
		else
		{
			vals_range.first = std::min<u32>(vals_range.first, addr);
			vals_range.second = std::max<u32>(vals_range.second, addr);
		}
	}

	bool resolve_entry(u32 pc, u32& out_target, bool& out_link, bool& out_from_opd) const
	{
		if (vals_range.first > pc || vals_range.second < pc)
		{
			return false;
		}

		reader_lock lock(mutex);

		const auto it = vals.find(pc);
		if (it == vals.end())
		{
			return false;
		}

		const all_info_t& info = it->second;
		u32 direct_target = info.target;
		if (!info.module_name.empty())
		{
			direct_target = ppu_get_exported_func_addr(direct_target, info.module_name);
		}
		out_target = direct_target;
		out_link = info.link;
		out_from_opd = info.with_toc;
		return true;
	}

	// Get target address, 'ppu' is used in ppu_far_jump in order to modify registers
	u32 get_target(u32 pc, ppu_thread* ppu = nullptr)
	{
		if (vals_range.first > pc)
		{
			return 0;
		}

		if (vals_range.second < pc)
		{
			return 0;
		}

		reader_lock lock(mutex);

		if (auto it = vals.find(pc); it != vals.end())
		{
			all_info_t& all_info = it->second;
			return all_info.get_target(pc, ppu);
		}

		return 0;
	}

	// Get function patches in range (entry -> target)
	std::vector<std::pair<u32, u32>> get_targets(u32 pc, u32 size)
	{
		std::vector<std::pair<u32, u32>> targets;

		if (vals_range.first >= pc + size)
		{
			return targets;
		}

		if (vals_range.second < pc)
		{
			return targets;
		}

		reader_lock lock(mutex);

		auto it = vals.lower_bound(pc);

		if (it == vals.end())
		{
			return targets;
		}

		if (it->first >= pc + size)
		{
			return targets;
		}

		for (auto end = vals.lower_bound(pc + size); it != end; it++)
		{
			all_info_t& all_info = it->second;

			if (u32 target = all_info.get_target(it->first))
			{
				targets.emplace_back(it->first, target);
			}
		}

		return targets;
	}

	// Generate a mini-function which updates PC (for LLVM) and jumps to ppu_far_jump to handle redirections
	template <bool Locked = true>
	ppu_intrp_func_t gen_jump(u32 pc)
	{
		[[maybe_unused]] std::conditional_t<Locked, std::lock_guard<shared_mutex>, const shared_mutex&> lock(mutex);

		auto it = vals.find(pc);

		if (it == vals.end())
		{
			return nullptr;
		}

#if defined(RPCS3_WEB_INTERPRETER_ONLY)
		it->second.func = &ppu_far_jump;
#else
		if (!it->second.func)
		{
			it->second.func = build_function_asm<ppu_intrp_func_t>("", [&](native_asm& c, auto& args)
			{
				using namespace asmjit;

#ifdef ARCH_X64
				c.mov(args[0], x86::rbp);
				c.mov(args[2], vm::g_base_addr + pc);
				c.jmp(ppu_far_jump);
#else
				Label jmp_address = c.newLabel();
				Label this_op_address = c.newLabel();

				c.ldr(args[2], arm::ptr(this_op_address));
				c.ldr(args[1], arm::ptr(jmp_address));
				c.br(args[1]);

				c.align(AlignMode::kCode, 16);
				c.bind(jmp_address);
				c.embedUInt64(reinterpret_cast<u64>(ppu_far_jump));
				c.bind(this_op_address);
				c.embedUInt64(reinterpret_cast<u64>(vm::g_base_addr) + pc);
#endif
			}, &rt);
		}
#endif

		return it->second.func;
	}
};

u32 ppu_get_far_jump(u32 pc)
{
	if (!g_fxo->is_init<ppu_far_jumps_t>())
	{
		return 0;
	}

	return g_fxo->get<ppu_far_jumps_t>().get_target(pc);
}

#if defined(RPCS3_WEB_INTERPRETER_ONLY)
namespace
{
	struct ppu_far_jump_cache_entry_t
	{
		u32 pc = umax;
		u32 generation = 0;
		u32 target = 0;
		bool link = false;
		bool from_opd = false;
		u32 return_from_far_jump_addr = 0;
	};

	thread_local std::array<ppu_far_jump_cache_entry_t, 1024> tl_ppu_far_jump_cache{};

	struct ppu_hle_target_cache_entry_t
	{
		u32 target_pc = umax;
		u32 fnid = 0;
		u32 opd_addr = 0;
		u32 generation = 0;
		u32 exec_pc = 0;
		u32 lle_r2 = 0;
		u32 opcode = 0;
		u64 logged_state_abort_key = ~0ull;
		be_t<u32>* op = nullptr;
		ppu_intrp_func_t hle_hook = nullptr;
		bool forced_hle = false;
		bool allow_transfer = false;
		bool uses_spurs = false;
		bool writes_thread_pointer = false;
		bool logged_unresolved = false;
		bool logged_return_mismatch = false;
		bool logged_continuation_mismatch = false;
	};

	thread_local std::array<ppu_hle_target_cache_entry_t, 2048> tl_ppu_hle_target_cache{};
}
#endif

static void ppu_far_jump(ppu_thread& ppu, ppu_opcode_t, be_t<u32>* this_op, ppu_intrp_func*)
{
#if defined(RPCS3_WEB_INTERPRETER_ONLY)
	const u32 pc = vm::get_addr(this_op);
	const u32 gen = g_ppu_far_jump_generation.load();
	auto& entry = tl_ppu_far_jump_cache[(pc >> 2) & 1023];
	if (entry.pc != pc || entry.generation != gen) [[unlikely]]
	{
		u32 resolved_target = 0;
		bool resolved_link = false;
		bool resolved_from_opd = false;
		if (!g_fxo->get<ppu_far_jumps_t>().resolve_entry(pc, resolved_target, resolved_link, resolved_from_opd))
		{
			fmt::throw_exception("PPU far jump failed! (unregistered pc = 0x%08x)", pc);
		}
		entry.pc = pc;
		entry.generation = gen;
		entry.target = resolved_target;
		entry.link = resolved_link;
		entry.from_opd = resolved_from_opd;
		entry.return_from_far_jump_addr = resolved_from_opd
			? g_fxo->get<ppu_function_manager>().func_addr(FIND_FUNC(ppu_return_from_far_jump), true)
			: 0;
	}

	u32 cia = entry.target;
	bool to_link = entry.link;
	if (entry.from_opd && vm::check_addr<sizeof(ppu_func_opd_t)>(cia)) [[likely]]
	{
		const auto& opd = vm::_ref<ppu_func_opd_t>(cia);
		const u32 opd_addr = opd.addr;
		const u32 opd_rtoc = opd.rtoc;
		cia = opd_addr;
		to_link = false;

		auto& saved_info = ppu.hle_func_calls_with_toc_info.emplace_back();
		saved_info.cia = pc;
		saved_info.saved_lr = std::exchange(ppu.lr, entry.return_from_far_jump_addr);
		saved_info.saved_r2 = std::exchange(ppu.gpr[2], opd_rtoc);
	}

	if (to_link)
	{
		ppu.lr = pc + 4;
	}
#else
	const u32 cia = g_fxo->get<ppu_far_jumps_t>().get_target(vm::get_addr(this_op), &ppu);
#endif

	if (!vm::check_addr(cia, vm::page_executable))
	{
		fmt::throw_exception("PPU far jump failed! (returned cia = 0x%08x)", cia);
	}

	ppu.cia = cia;
}

#ifdef RPCS3_WEB
namespace
{
	struct ppu_web_hle_transfer_scope;
	atomic_t<bool> fiber_context_hle{true};
	thread_local ppu_web_hle_transfer_scope* current_hle_transfer = nullptr;

	struct ppu_web_hle_transfer_scope
	{
		ppu_thread* const thread;
		ppu_web_hle_transfer_scope* const previous;
		u32 continuation = 0;

		explicit ppu_web_hle_transfer_scope(ppu_thread* ppu)
			: thread(ppu), previous(current_hle_transfer)
		{
			if (thread || previous)
				current_hle_transfer = thread ? this : nullptr;
		}

		~ppu_web_hle_transfer_scope()
		{
			if (thread || previous)
				current_hle_transfer = previous;
		}
	};
}

extern "C" EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_fiber_context_hle(u32 enabled)
{
	fiber_context_hle.release(enabled != 0);
}

extern "C" EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_fiber_context_hle_enabled()
{
	return fiber_context_hle.load();
}

bool ppu_web_stage_hle_transfer(ppu_thread& ppu, u32 continuation)
{
	if (!current_hle_transfer || current_hle_transfer->thread != &ppu || !continuation ||
		(continuation & 3) || !vm::check_addr<4>(continuation, vm::page_executable))
		return false;
	current_hle_transfer->continuation = continuation;
	return true;
}

extern u32 ppu_web_direct_hle_fnid(ppu_thread& ppu, u32 target_pc, u32 fnid, u32 return_pc)
{
	using namespace fiber_firmware_abi;
	if (!(target_pc & 0x80000000u) && fnid == call_on_stack_operation) [[unlikely]]
	{
		extern bool ppu_web_fiber_call_on_stack(ppu_thread&, u32);
		if (fiber_context_hle.load() && !ppu.state.load() && ppu_web_fiber_call_on_stack(ppu, target_pc) &&
			profile_imports.load(std::memory_order_relaxed))
			if (auto* sample = sample_import(fnid))
				sample->hle.fetch_add(1, std::memory_order_relaxed);
		return 0;
	}
	if (!(target_pc & 0x80000000u) &&
		(fnid == context_save_operation || fnid == context_restore_operation)) [[unlikely]]
	{
		if (!fiber_context_hle.load() || ppu.state.load())
			return 0;
		const u64 aligned = (ppu.gpr[3] + 15) & ~u64{15};
		saved_context context{};
		if (!aligned || aligned > (1ull << 32) - sizeof(context))
			return 0;
		const auto address = static_cast<u32>(aligned);
		if (fnid == context_save_operation)
		{
			if (!vm::check_addr(address, vm::page_writable, sizeof(context)))
				return 0;
			context.save(ppu);
			// The firmware leaves the reserved slot alone.
			constexpr u32 after_reserved = offsetof(saved_context, gpr);
			if (!vm::try_access(address, &context, offsetof(saved_context, reserved), true) ||
				!vm::try_access(address + after_reserved, reinterpret_cast<u8*>(&context) + after_reserved,
					sizeof(context) - after_reserved, true))
				return 0;
			ppu.gpr[0] = ppu.vrsave;
			for (u32 i = 0; i < 4; ++i)
				ppu.gpr[4 + i] = aligned + 464 + 16 * i;
			ppu.gpr[3] = 0;
		}
		else
		{
			if (!vm::try_access(address, &context, sizeof(context), false))
				return 0;
			const u64 value = ppu.gpr[4];
			context.restore(ppu);
			ppu.gpr[0] = 0 - value;
			for (u32 i = 0; i < 4; ++i)
				ppu.gpr[5 + i] = aligned + 464 + 16 * i;
			ppu.gpr[3] = value ? value : 1;
			ppu.xer.ca = false;
		}
		if (profile_imports.load(std::memory_order_relaxed))
			if (auto* sample = sample_import(fnid))
				sample->hle.fetch_add(1, std::memory_order_relaxed);
		ppu.cia = static_cast<u32>(ppu.lr) & ~3u;
		return ppu.cia;
	}
	auto& entry = tl_ppu_hle_target_cache[((target_pc >> 2) ^ (fnid * 2654435761u)) & 2047];
	const auto state = ppu.state.load();
	if (!target_pc || state) [[unlikely]]
	{
		const u64 key = (u64{target_pc} << 32) | fnid;
		if (entry.logged_state_abort_key != key)
		{
			const u64 saved_r1 = ppu.gpr[1];
			u64 frame_lr = 0;
			u32 stack_lr = 0;
			if (saved_r1 <= u32{umax})
			{
				vm::try_access(static_cast<u32>(saved_r1) + 128, &frame_lr, sizeof(frame_lr), false);
				vm::try_access(static_cast<u32>(saved_r1) + 16, &stack_lr, sizeof(stack_lr), false);
			}
			std::fprintf(stderr,
				"RPCS3 Web PPU direct HLE state abort: target=0x%08x fnid=0x%08x return_pc=0x%08x state=0x%x lr=0x%08x cia=0x%08x r1=0x%08x r2=0x%08x frame_lr=0x%016llx stack_lr=0x%08x\n",
				target_pc, fnid, return_pc, static_cast<u32>(state), static_cast<u32>(ppu.lr), ppu.cia,
				static_cast<u32>(saved_r1), static_cast<u32>(ppu.gpr[2]), static_cast<unsigned long long>(std::byteswap(frame_lr)), stack_lr);
			entry.logged_state_abort_key = key;
		}
		return 0;
	}

	const bool is_faddr = (target_pc & 0x80000000u) != 0;
	const u32 faddr = target_pc & 0x7fffffffu;
	const u32 gen = g_ppu_far_jump_generation.load();
	bool refresh = entry.target_pc != target_pc || entry.fnid != fnid || entry.generation != gen;
	// A forced SDK binding is selected by module and NID. Guest writes to its
	// OPD slot cannot change the provider. Keep checking slots that can bind LLE.
	u32 live_opd = entry.opd_addr;
	if (refresh || !entry.forced_hle)
	{
		live_opd = is_faddr && vm::check_addr(faddr, vm::page_readable) ? static_cast<u32>(vm::read32(faddr)) : 0;
		refresh |= entry.opd_addr != live_opd;
	}
	if (refresh) [[unlikely]]
	{
		const u32 hle_base = g_fxo->is_init<ppu_function_manager>() ? g_fxo->get<ppu_function_manager>().addr : 0;
		const auto& funcs = ppu_function_manager::get();
		ppu_intrp_func_t hle_hook = nullptr;
		be_t<u32>* op = nullptr;
		u32 opcode = 0;
		u32 exec_pc = is_faddr ? 0 : target_pc;
		u32 lle_r2 = 0;
		bool logged_unresolved = false;
		bool logged_return_mismatch = false;
		bool forced_hle = false;
		bool allow_transfer = false;
		bool uses_spurs = false;

		if (is_faddr && live_opd && vm::check_addr(live_opd + 4, vm::page_readable))
		{
			exec_pc = vm::read32(live_opd);
			lle_r2 = vm::read32(live_opd + 4);
		}
		if (hle_base && fnid && is_faddr)
		{
			const auto index = ppu_web_find_forced_import_hle(faddr, fnid, live_opd, forced_hle, allow_transfer, uses_spurs);
			if (index && *index < funcs.size() && funcs[*index])
			{
				exec_pc = hle_base + *index * 8 + 4;
				hle_hook = funcs[*index];
				op = vm::_ptr<u32>(exec_pc);
				opcode = *op;
			}
		}
		if (!hle_hook && hle_base && fnid && is_faddr && (!exec_pc || (exec_pc & 0x80000000)))
		{
			// The import linked before its provider (chained executables
			// link in a different order), so the descriptor chain yields a
			// far-jump encoding instead of a code address. Resolve by NID
			// now that the provider has linked.
			if (const u32 export_addr = ppu_web_find_import_export(faddr, fnid))
			{
				if (export_addr >= hle_base && (export_addr - hle_base) / 8 < funcs.size())
				{
					exec_pc = export_addr + 4;
				}
				else if (vm::check_addr(export_addr + 4, vm::page_readable))
				{
					live_opd = export_addr;
					exec_pc = vm::read32(export_addr);
					lle_r2 = vm::read32(export_addr + 4);
				}
			}
		}

		if (!hle_hook)
		{
			if (hle_base && exec_pc && ((exec_pc - hle_base) >> 3) >= funcs.size())
			{
				if (const auto page = ppu_web_dispatch_page_for(exec_pc, false))
				{
					const auto hook = page->hooks[(exec_pc & 0xffff) / sizeof(u32)].load(std::memory_order_acquire);
					if (hook == &ppu_far_jump && g_fxo->is_init<ppu_far_jumps_t>())
					{
						u32 resolved_target = 0;
						bool resolved_link = false;
						bool resolved_from_opd = false;
						if (g_fxo->get<ppu_far_jumps_t>().resolve_entry(exec_pc, resolved_target, resolved_link, resolved_from_opd) && !resolved_link && !resolved_from_opd)
						{
							exec_pc = resolved_target;
						}
					}
				}
			}
			if (hle_base && exec_pc >= hle_base && (exec_pc & 7) == 4)
			{
				const u32 index = (exec_pc - hle_base) >> 3;
				if (index < funcs.size() && funcs[index])
				{
					hle_hook = funcs[index];
					op = vm::_ptr<u32>(exec_pc);
					opcode = *op;
				}
			}
		}

		entry.target_pc = target_pc;
		entry.fnid = fnid;
		entry.opd_addr = live_opd;
		entry.generation = gen;
		entry.exec_pc = exec_pc;
		entry.lle_r2 = lle_r2;
		entry.opcode = opcode;
		entry.op = op;
		entry.hle_hook = hle_hook;
		entry.forced_hle = forced_hle;
		entry.allow_transfer = allow_transfer;
		entry.uses_spurs = uses_spurs;
		entry.writes_thread_pointer = hle_hook && exec_pc == hle_base + FIND_FUNC(sys_initialize_tls) * 8 + 4;
		entry.logged_unresolved = logged_unresolved;
		entry.logged_return_mismatch = logged_return_mismatch;
		entry.logged_continuation_mismatch = false;
	}

	if (!entry.hle_hook) [[unlikely]]
	{
		if (is_faddr && !entry.opd_addr && !entry.logged_unresolved)
		{
			entry.logged_unresolved = true;
			std::fprintf(stderr, "PPU direct HLE unresolved: target=0x%08x fnid=0x%08x lr=0x%08x\n",
				target_pc, fnid, static_cast<u32>(ppu.lr));
		}
		if (is_faddr && entry.opd_addr && entry.exec_pc)
		{
			if (profile_imports.load(std::memory_order_relaxed) && fnid) [[unlikely]]
				if (auto* sample = sample_import(fnid, entry.exec_pc >> 2))
					sample->guest.fetch_add(1, std::memory_order_relaxed);
			ppu.gpr[12] = entry.opd_addr;
			ppu.gpr[0] = entry.exec_pc;
			ppu.gpr[2] = entry.lle_r2;
			ppu.ctr = entry.exec_pc;
			ppu.cia = entry.exec_pc;
			return !ppu.state.load() ? entry.exec_pc : 0;
		}
		if (is_faddr && g_web_strict_aot)
		{
			fmt::throw_exception("PPU AOT fail-closed: unresolved import %s (faddr=0x%08x, NID=0x%08x)",
				ppu_web_describe_import(0, faddr), faddr, fnid);
		}
		return 0;
	}

	const u32 caller_lr = static_cast<u32>(ppu.lr) & ~3u;
	const u32 compiled_ret = return_pc & ~3u;
	const auto is_guest_continuation = [](u32 pc)
	{
		if (!pc || (pc & 3u) || !vm::check_addr<4>(pc, vm::page_executable)) return false;
		const auto* page = ppu_web_dispatch_page_fast(pc >> 16);
		if (!page) return true;
		return !page->hook_raw((pc & 0xffff) / sizeof(u32));
	};
	// The live LR is the guest continuation for a direct call. Compiled call-site
	// metadata is a fallback when LR is absent or points back into an HLE hook.
	u32 expected_ret = caller_lr ? caller_lr : compiled_ret;
	if (caller_lr && compiled_ret && caller_lr != compiled_ret &&
		!is_guest_continuation(caller_lr) && is_guest_continuation(compiled_ret)) [[unlikely]]
	{
		expected_ret = compiled_ret;
	}
	if (return_pc && caller_lr && (return_pc & ~3u) != expected_ret && !entry.logged_continuation_mismatch) [[unlikely]]
	{
		entry.logged_continuation_mismatch = true;
		std::fprintf(stderr,
			"RPCS3 Web PPU direct HLE continuation mismatch: target=0x%08x fnid=0x%08x compiled=0x%08x caller=0x%08x cia=0x%08x\n",
			target_pc, fnid, return_pc & ~3u, caller_lr, ppu.cia);
	}
	const u32 saved_lr = static_cast<u32>(ppu.lr);
	const u64 saved_r2 = ppu.gpr[2];
	const u64 saved_r1 = ppu.gpr[1];
	const bool trace_details = (__atomic_load_n(&g_ppu_web_trace_pc.raw(), __ATOMIC_RELAXED) | __atomic_load_n(&g_ppu_web_watch_address.raw(), __ATOMIC_RELAXED)) != 0 || !expected_ret;
	const bool trace_stack = trace_details && saved_r1 <= u32{umax} - 128;
	u64 frame_lr = 0;
	u32 stack_lr = 0;
	if (trace_stack) [[unlikely]]
	{
		vm::try_access(static_cast<u32>(saved_r1) + 128, &frame_lr, sizeof(frame_lr), false);
		vm::try_access(static_cast<u32>(saved_r1) + 16, &stack_lr, sizeof(stack_lr), false);
	}
	const bool preserve_nonvolatile = entry.allow_transfer || entry.writes_thread_pointer || trace_details;
	if (preserve_nonvolatile) [[unlikely]]
	{
		ppu.web_hle_target = target_pc;
		ppu.web_hle_fnid = fnid;
		ppu.web_hle_return_pc = return_pc;
		ppu.web_hle_lr_before = saved_lr;
		ppu.web_hle_stack_lr = stack_lr;
		ppu.web_hle_expected = expected_ret;
	}
	if (!expected_ret) [[unlikely]]
	{
		std::fprintf(stderr, "PPU direct HLE missing continuation: target=0x%08x fnid=0x%08x return_pc=0x%08x lr=0x%08x r1=0x%08x stack_lr=0x%08x\n",
			target_pc, fnid, return_pc, static_cast<u32>(ppu.lr), static_cast<u32>(saved_r1), stack_lr);
	}
	std::array<u64, 19> saved_nonvolatile_gprs;
	if (preserve_nonvolatile) [[unlikely]]
	{
		std::memcpy(saved_nonvolatile_gprs.data(), &ppu.gpr[13], sizeof(saved_nonvolatile_gprs));
	}
	const u32 exec_pc = entry.exec_pc;
	// A callback can invoke another HLE import on this thread. Keep the
	// detailed snapshot local until this call returns, and skip it in normal play.
	std::optional<ppu_web_direct_hle_trace_t> trace;
	if (trace_details) [[unlikely]]
	{
		trace.emplace(ppu_web_direct_hle_trace_t{
			.target = target_pc,
			.fnid = fnid,
			.lr = expected_ret,
			.cia = ppu.cia,
			.frame_lr = std::byteswap(frame_lr),
			.r2_before = ppu.gpr[2],
			.r1_before = ppu.gpr[1],
			.r3_before = ppu.gpr[3],
			.r4_before = ppu.gpr[4],
			.r29_before = ppu.gpr[29],
			.r30_before = ppu.gpr[30],
			.r31_before = ppu.gpr[31],
		});
		if (trace_stack)
		{
			be_t<u64> toc_slot{};
			if (vm::try_access(static_cast<u32>(saved_r1) + 40, &toc_slot, sizeof(toc_slot), false))
			{
				trace->toc_slot_before = std::bit_cast<u64>(toc_slot);
			}
		}
		tl_ppu_web_direct_hle_trace = *trace;
		ppu_web_record_boundary(ppu, ppu_web_boundary_kind::direct_enter, target_pc, 0, exec_pc, fnid, expected_ret);
	}
	ppu.cia = exec_pc;
	if (!tl_ppu_web_counters || !tl_ppu_web_counters->direct_hle_entry(ppu.id))
		g_ppu_web_direct_hle_calls[ppu.id % g_ppu_web_direct_hle_calls.size()].value.fetch_add(1, std::memory_order_relaxed);
	if (!is_faddr && fnid)
	{
		if (!tl_ppu_web_counters || !tl_ppu_web_counters->firmware_hle_entry())
			g_ppu_web_firmware_hle_call_count.fetch_add(1, std::memory_order_relaxed);
	}
	ppu_web_hle_transfer_scope transfer(entry.allow_transfer ? &ppu : nullptr);
	ppu_firmware_scope provider(entry.uses_spurs ? entry.opd_addr : 0);
	// TLS initialization returns the guest thread pointer in R13. Other HLE
	// calls keep it callee-saved. Read this before a callback can replace the cache slot.
	const u32 first_restored_gpr = entry.writes_thread_pointer ? 14 : 13;
	import_sample* sample = nullptr;
	if (profile_imports.load(std::memory_order_relaxed) && fnid) [[unlikely]]
	{
		const u32 hle_base = g_fxo->get<ppu_function_manager>().addr;
		sample = sample_import(fnid, 0x80000000u | ((exec_pc - hle_base) >> 3));
		if (sample)
			sample->hle.fetch_add(1, std::memory_order_relaxed);
	}
	entry.hle_hook(ppu, {entry.opcode}, entry.op, &ppu_ret);
	if (sample && transfer.continuation)
		sample->transfers.fetch_add(1, std::memory_order_relaxed);
	if (transfer.continuation)
	{
		// The hook has supplied the destination register state. Returning zero
		// leaves the current Wasm frame and lets the dispatcher enter that state.
		ppu.cia = transfer.continuation;
		ppu.web_hle_actual = ppu.cia;
		ppu.web_hle_after = ppu.cia;
		return 0;
	}
	ppu.gpr[1] = saved_r1;
	ppu.gpr[2] = saved_r2;
	if (preserve_nonvolatile) [[unlikely]]
	{
		const u32 preserved_offset = first_restored_gpr - 13;
		std::memcpy(&ppu.gpr[first_restored_gpr], saved_nonvolatile_gprs.data() + preserved_offset,
			(32 - first_restored_gpr) * sizeof(u64));
	}
	ppu.lr = saved_lr;
	if (trace) [[unlikely]]
	{
		trace->r2_after = ppu.gpr[2];
		trace->r1_after = ppu.gpr[1];
		trace->r29_after = ppu.gpr[29];
		trace->r30_after = ppu.gpr[30];
		trace->r31_after = ppu.gpr[31];
		if (trace_stack)
		{
			be_t<u64> toc_slot{};
			if (vm::try_access(static_cast<u32>(saved_r1) + 40, &toc_slot, sizeof(toc_slot), false))
			{
				trace->toc_slot_after = std::bit_cast<u64>(toc_slot);
			}
		}
		tl_ppu_web_direct_hle_trace = *trace;
		ppu_web_record_boundary(ppu, ppu_web_boundary_kind::direct_return, target_pc, 0, exec_pc, fnid, expected_ret, ppu.cia);
	}
	// A JSPI-capable HLE hook may request a suspension while still returning
	// through this synchronous boundary. Commit the caller continuation before
	// unwinding so resumption cannot dispatch from the HLE trampoline or PC 0.
	const u32 actual_cia = ppu.cia;
	ppu.web_hle_actual = actual_cia;
	const auto state_after_call = ppu.state.load();
	if (state_after_call & cpu_flag::again) [[unlikely]]
	{
		// Keep the binder's post-call CIA convention. fast_call rewinds CIA by
		// one instruction when it snapshots a pending syscall for restore.
		ppu.cia = exec_pc + sizeof(u32);
		ppu.web_hle_after = ppu.cia;
		return 0;
	}
	ppu.cia = expected_ret;
	ppu.web_hle_after = ppu.cia;
	const u32 final_state = static_cast<u32>(+state_after_call);
	const auto should_log_return = [&]
	{
		// A re-entrant callback can replace this slot in the import cache.
		if (entry.target_pc != target_pc || entry.fnid != fnid || entry.generation != gen)
			return true;
		return !std::exchange(entry.logged_return_mismatch, true);
	};
	if (!final_state)
	{
		if (expected_ret && actual_cia != expected_ret) [[unlikely]]
		{
			if (should_log_return())
			{
				std::fprintf(stderr, "PPU direct HLE return mismatch: target=0x%08x fnid=0x%08x exec=0x%08x expected=0x%08x actual=0x%08x\n",
				target_pc, fnid, exec_pc, expected_ret, actual_cia);
			}
			// A synchronous HLE hook may leave cia at its trampoline when it
			// re-enters guest code. The direct-call lowering still continues at
			// the caller's LR; returning zero here would dispatch guest PC 0.
		}

		return expected_ret;
	}
	if (should_log_return())
	{
		std::fprintf(stderr,
			"RPCS3 Web PPU direct HLE unwind: target=0x%08x fnid=0x%08x exec=0x%08x expected=0x%08x actual=0x%08x state=0x%x\n",
			target_pc, fnid, exec_pc, expected_ret, actual_cia, final_state);
	}
	return 0;
}
#endif

bool ppu_form_branch_to_code(u32 entry, u32 target, bool link, bool with_toc, std::string module_name)
{
	// Force align entry and target
	entry &= -4;

	// Exported functions are using target as FNID, must not be changed
	if (module_name.empty())
	{
		target &= -4;

		u32 cia_target = target;

		if (with_toc)
		{
			ppu_func_opd_t opd{};
			if (!vm::try_access(target, &opd, sizeof(opd), false))
			{
				// Cannot access function descriptor
				return false;
			}

			// For now allow situations where OPD is changed later by patches or by the program itself
			//cia_target = opd.addr;

			// So force a valid target (executable, yet not equal to entry)
			cia_target = entry ^ 8;
		}

		// Target CIA must be aligned, executable and not equal with
		if (cia_target % 4 || entry == cia_target || !vm::check_addr(cia_target, vm::page_executable))
		{
			return false;
		}
	}

	// Entry must be executable
	if (!vm::check_addr(entry, vm::page_executable))
	{
		return false;
	}

	g_fxo->init<ppu_far_jumps_t>(0);

	if (!module_name.empty())
	{
		// Always use function descriptor for exported functions
		with_toc = true;
	}

	if (with_toc)
	{
		// Always link for calls with function descriptor
		link = true;
	}

	// Register branch target in host memory, not guest memory
	auto& jumps = g_fxo->get<ppu_far_jumps_t>();

	std::lock_guard lock(jumps.mutex);
	jumps.add_value(entry, ppu_far_jumps_t::all_info_t{target, link, with_toc, std::move(module_name)});
	ppu_register_function_at(entry, 4, g_cfg.core.ppu_decoder == ppu_decoder_type::_static ? &ppu_far_jump : ensure(g_fxo->get<ppu_far_jumps_t>().gen_jump<false>(entry)));

	return true;
}

bool ppu_form_branch_to_code(u32 entry, u32 target, bool link, bool with_toc)
{
	return ppu_form_branch_to_code(entry, target, link, with_toc, std::string{});
}

bool ppu_form_branch_to_code(u32 entry, u32 target, bool link)
{
	return ppu_form_branch_to_code(entry, target, link, false);
}

bool ppu_form_branch_to_code(u32 entry, u32 target)
{
	return ppu_form_branch_to_code(entry, target, false);
}

void ppu_remove_hle_instructions(u32 addr, u32 size)
{
	if (Emu.IsStopped() || !g_fxo->is_init<ppu_far_jumps_t>())
	{
		return;
	}

	auto& jumps = g_fxo->get<ppu_far_jumps_t>();

	std::lock_guard lock(jumps.mutex);

	for (auto it = jumps.vals.begin(); it != jumps.vals.end();)
	{
		if (it->first >= addr && it->first <= addr + size - 1 && size)
		{
			it = jumps.vals.erase(it);
			continue;
		}

		it++;
	}
	g_ppu_far_jump_generation.fetch_add(1);
}

atomic_t<bool> g_debugger_pause_all_threads_on_bp = false;

// Breakpoint entry point
static void ppu_break(ppu_thread& ppu, ppu_opcode_t, be_t<u32>* this_op, ppu_intrp_func* next_fn)
{
	const bool pause_all = g_debugger_pause_all_threads_on_bp;

	const u32 old_cia = vm::get_addr(this_op);
	ppu.cia = old_cia;

	// Pause
	ppu.state.atomic_op([&](bs_t<cpu_flag>& state)
	{
		if (pause_all) state += cpu_flag::dbg_global_pause;
		if (pause_all || !(state & cpu_flag::dbg_step)) state += cpu_flag::dbg_pause;
	});

	if (pause_all)
	{
		// Pause all other threads
		Emu.CallFromMainThread([]() { Emu.Pause(); });
	}

	if (ppu.check_state() || old_cia != atomic_storage<u32>::load(ppu.cia))
	{
		// Do not execute if PC changed
		return;
	}

	// Fallback to the interpreter function
	return ppu_cache(ppu.cia)(ppu, {*this_op}, this_op, ppu.state ? &ppu_ret : next_fn);
}

// Set or remove breakpoint
extern bool ppu_breakpoint(u32 addr, bool is_adding)
{
	if (addr % 4 || !vm::check_addr(addr, vm::page_executable) || g_cfg.core.ppu_decoder == ppu_decoder_type::llvm)
	{
		return false;
	}

	// Remove breakpoint parameters
	ppu_intrp_func_t func_original = 0;
	ppu_intrp_func_t breakpoint = &ppu_break;

	if (u32 hle_addr{}; g_fxo->is_init<ppu_function_manager>() && (hle_addr = g_fxo->get<ppu_function_manager>().addr))
	{
		// HLE function index
		const u32 index = (addr - hle_addr) / 8;

		if (addr % 8 == 4 && index < ppu_function_manager::get().size())
		{
			// HLE function placement
			func_original = ppu_function_manager::get()[index];
		}
	}

	if (!func_original)
	{
		// If not an HLE function use regular instruction function
		func_original = ppu_cache(addr);
	}

	if (is_adding)
	{
		if (ppu_read(addr) == ppu_fallback)
		{
			ppu_log.error("Unregistered instruction replaced with a breakpoint at 0x%08x", addr);
			func_original = ppu_fallback;
		}

		if (ppu_read(addr) != func_original)
		{
			return false;
		}

		ppu_write(addr, breakpoint);
		return true;
	}

	if (ppu_read(addr) != breakpoint)
	{
		return false;
	}

	ppu_write(addr, func_original);
	return true;
}

extern bool ppu_patch(u32 addr, u32 value)
{
	if (addr % 4)
	{
		ppu_log.fatal("Patch failed at 0x%x: unaligned memory address.", addr);
		return false;
	}

	ensure(!cpu_thread::get_current());

	vm::writer_lock rlock;

	if (!vm::check_addr(addr))
	{
		ppu_log.fatal("Patch failed at 0x%x: invalid memory address.", addr);
		return false;
	}

	const bool is_exec = vm::check_addr(addr, vm::page_executable);

	if (is_exec && g_cfg.core.ppu_decoder == ppu_decoder_type::llvm && !Emu.IsReady())
	{
		// TODO: support recompilers
		ppu_log.fatal("Patch failed at 0x%x: LLVM recompiler is used.", addr);
		return false;
	}

	*vm::get_super_ptr<u32>(addr) = value;

	if (is_exec)
	{
		if (auto old = ppu_read(addr); old != ppu_break && old != ppu_fallback)
		{
			ppu_write(addr, ppu_cache(addr));
		}
	}

	return true;
}

std::array<u32, 2> op_branch_targets(u32 pc, ppu_opcode_t op)
{
	std::array<u32, 2> res{pc + 4, umax};

	if (u32 target = g_fxo->is_init<ppu_far_jumps_t>() ? g_fxo->get<ppu_far_jumps_t>().get_target(pc) : 0)
	{
		res[0] = target;
		return res;
	}

	switch (const auto type = g_ppu_itype.decode(op.opcode))
	{
	case ppu_itype::B:
	case ppu_itype::BC:
	{
		res[type == ppu_itype::BC ? 1 : 0] = ((op.aa ? 0 : pc) + (type == ppu_itype::B ? +op.bt24 : +op.bt14));
		break;
	}
	case ppu_itype::BCCTR:
	case ppu_itype::BCLR:
	case ppu_itype::UNK:
	{
		res[0] = umax;
		break;
	}
	default: break;
	}

	return res;
}

void ppu_thread::dump_regs(std::string& ret, std::any& custom_data) const
{
	const system_state emu_state = Emu.GetStatus(false);
	const bool is_stopped_or_frozen = state & cpu_flag::exit || emu_state == system_state::frozen || emu_state <= system_state::stopping;
	const ppu_debugger_mode mode = debugger_mode.load();

	const bool is_decimal = !is_stopped_or_frozen && mode == ppu_debugger_mode::is_decimal;

	struct dump_registers_data_t
	{
		u32 preferred_cr_field_index = 7;
	};

	dump_registers_data_t* func_data = std::any_cast<dump_registers_data_t>(&custom_data);

	if (!func_data)
	{
		custom_data.reset();
		custom_data = std::make_any<dump_registers_data_t>();
		func_data = ensure(std::any_cast<dump_registers_data_t>(&custom_data));
	}

	PPUDisAsm dis_asm(cpu_disasm_mode::normal, vm::g_sudo_addr);

	for (uint i = 0; i < 32; ++i)
	{
		auto reg = gpr[i];

		// Fixup for syscall arguments
		if (current_function && i >= 3 && i <= 10) reg = syscall_args[i - 3];

		auto [is_const, const_value] = dis_asm.try_get_const_gpr_value(i, cia);

		if (const_value != reg)
		{
			// Expectation of predictable code path has not been met (such as a branch directly to the instruction)
			is_const = false;
		}

		fmt::append(ret, "r%d%s%s ", i, i <= 9 ? " " : "", is_const ? "©" : ":");

		bool printed_error = false;

		if ((reg >> 31) == 0x1'ffff'ffff)
		{
			const usz old_size = ret.size();

			fmt::append(ret, "%s (0x%x)", CellError{static_cast<u32>(reg)}, reg);

			// Test if failed to format (appended " 0x8".. in such case)
			if (ret[old_size] == '0')
			{
				// Failed
				ret.resize(old_size);
			}
			else
			{
				printed_error = true;
			}
		}

		if (!printed_error)
		{
			if (is_decimal)
			{
				fmt::append(ret, "%-11d", reg);
			}
			else
			{
				fmt::append(ret, "0x%-8llx", reg);
			}
		}

		constexpr u32 max_str_len = 32;
		constexpr u32 hex_count = 8;

		if (reg <= u32{umax} && vm::check_addr<max_str_len>(static_cast<u32>(reg)))
		{
			bool is_function = false;
			u32 toc = 0;

			auto is_exec_code = [&](u32 addr)
			{
				return addr % 4 == 0 && vm::check_addr(addr, vm::page_executable) && g_ppu_itype.decode(*vm::get_super_ptr<u32>(addr)) != ppu_itype::UNK;
			};

			if (const u32 reg_ptr = *vm::get_super_ptr<be_t<u32, 1>>(static_cast<u32>(reg));
				vm::check_addr<8>(reg_ptr) && !vm::check_addr(toc, vm::page_executable))
			{
				// Check executability and alignment
				if (reg % 4 == 0 && is_exec_code(reg_ptr))
				{
					toc = *vm::get_super_ptr<u32>(static_cast<u32>(reg + 4));

					if (toc % 4 == 0 && (toc >> 29) == (reg_ptr >> 29) && vm::check_addr(toc) && !vm::check_addr(toc, vm::page_executable))
					{
						is_function = true;
						reg = reg_ptr;
					}
				}
			}
			else if (is_exec_code(static_cast<u32>(reg)))
			{
				is_function = true;
			}

			const auto gpr_buf = vm::get_super_ptr<u8>(static_cast<u32>(reg));

			std::string buf_tmp(gpr_buf, gpr_buf + max_str_len);

			std::string_view sv(buf_tmp.data(), std::min<usz>(buf_tmp.size(), buf_tmp.find_first_of("\0\n"sv)));

			if (is_function)
			{
				if (toc)
				{
					fmt::append(ret, " -> func(at=0x%x, toc=0x%x)", reg, toc);
				}
				else
				{
					dis_asm.disasm(static_cast<u32>(reg));
					fmt::append(ret, " -> %s", dis_asm.last_opcode);
				}
			}
			// NTS: size of 3 and above is required
			// If ends with a newline, only one character is required
			else if ((sv.size() == buf_tmp.size() || (sv.size() >= (buf_tmp[sv.size()] == '\n' ? 1 : 3))) &&
				std::all_of(sv.begin(), sv.end(), [](u8 c){ return std::isprint(c); }))
			{
				fmt::append(ret, " -> \"%s\"", sv);
			}
			else
			{
				fmt::append(ret, " -> ");

				for (u32 j = 0; j < hex_count; ++j)
				{
					fmt::append(ret, "%02x ", buf_tmp[j]);
				}
			}
		}

		fmt::trim_back(ret);
		ret += '\n';
	}

	const u32 current_cia = cia;
	const u32 cr_packed = cr.pack();

	for (u32 addr :
	{
		current_cia,
		current_cia + 4,
		current_cia + 8,
		current_cia - 4,
		current_cia + 12,
	})
	{
		dis_asm.disasm(addr);

		if (dis_asm.last_opcode.size() <= 4)
		{
			continue;
		}

		usz index = dis_asm.last_opcode.rfind(",cr");

		if (index > dis_asm.last_opcode.size() - 4)
		{
			index = dis_asm.last_opcode.rfind(" cr");
		}

		if (index <= dis_asm.last_opcode.size() - 4)
		{
			const char result = dis_asm.last_opcode[index + 3];

			if (result >= '0' && result <= '7')
			{
				func_data->preferred_cr_field_index = result - '0';
				break;
			}
		}

		if (dis_asm.last_opcode.find("stdcx.") != umax || dis_asm.last_opcode.find("stwcx.") != umax)
		{
			// Modifying CR0
			func_data->preferred_cr_field_index = 0;
			break;
		}
	}

	const u32 displayed_cr_field = (cr_packed >> ((7 - func_data->preferred_cr_field_index) * 4)) & 0xf;

	fmt::append(ret, "CR: 0x%08x, CR%d: [LT=%u GT=%u EQ=%u SO=%u]\n", cr_packed, func_data->preferred_cr_field_index, displayed_cr_field >> 3, (displayed_cr_field >> 2) & 1, (displayed_cr_field >> 1) & 1, displayed_cr_field & 1);

	for (uint i = 0; i < 32; ++i)
	{
		const f64 r = fpr[i];

		if (!std::bit_cast<u64>(r))
		{
			fmt::append(ret, "f%d%s: %-12.6G [%-18s] (f32=0x%x)\n", i, i <= 9 ? " " : "", r, "", std::bit_cast<u32>(f32(r)));
			continue;
		}

		fmt::append(ret, "f%d%s: %-12.6G [0x%016x] (f32=0x%x)\n", i, i <= 9 ? " " : "", r, std::bit_cast<u64>(r), std::bit_cast<u32>(f32(r)));
	}

	for (uint i = 0; i < 32; ++i, ret += '\n')
	{
		fmt::append(ret, "v%d%s: ", i, i <= 9 ? " " : "");

		const auto r = vr[i];
		const u32 i3 = r.u32r[0];

		if (v128::from32p(i3) == r)
		{
			// Shortand formatting
			fmt::append(ret, "%08x", i3);
			fmt::append(ret, " [x: %g]", r.fr[0]);
		}
		else
		{
			fmt::append(ret, "%08x %08x %08x %08x", r.u32r[0], r.u32r[1], r.u32r[2], r.u32r[3]);
			fmt::append(ret, " [x: %g y: %g z: %g w: %g]", r.fr[0], r.fr[1], r.fr[2], r.fr[3]);
		}
	}

	fmt::append(ret, "CIA: 0x%x\n", current_cia);
	fmt::append(ret, "LR: 0x%llx\n", lr);
	fmt::append(ret, "CTR: 0x%llx\n", ctr);
	fmt::append(ret, "VRSAVE: 0x%08x\n", vrsave);
	fmt::append(ret, "XER: [CA=%u | OV=%u | SO=%u | CNT=%u]\n", xer.ca, xer.ov, xer.so, xer.cnt);
	fmt::append(ret, "VSCR: [SAT=%u | NJ=%u]\n", sat, nj);
	fmt::append(ret, "FPSCR: [FL=%u | FG=%u | FE=%u | FU=%u]\n", fpscr.fl, fpscr.fg, fpscr.fe, fpscr.fu);

	const u32 addr = raddr;

	if (addr)
		fmt::append(ret, "Reservation Addr: 0x%x", addr);
	else
		fmt::append(ret, "Reservation Addr: none");

	fmt::append(ret, "\nReservation Data (entire cache line):\n");

	be_t<u32> data[32]{};
	std::memcpy(data, rdata, sizeof(rdata)); // Show the data even if the reservation was lost inside the atomic loop

	if (addr && !use_full_rdata)
	{
		const u32 offset = addr & 0x78;

		fmt::append(ret, "[0x%02x] %08x %08x\n", offset, data[offset / sizeof(u32)], data[offset / sizeof(u32) + 1]);

		// Asterisk marks the offset of data that had been given to the guest PPU code
		*(&ret.back() - (addr & 4 ? 9 : 18)) = '*';
	}
	else
	{
		for (usz i = 0; i < std::size(data); i += 4)
		{
			fmt::append(ret, "[0x%02x] %08x %08x %08x %08x\n", i * sizeof(data[0])
				, data[i + 0], data[i + 1], data[i + 2], data[i + 3]);
		}

		if (addr)
		{
			// See the note above
			*(&ret.back() - (4 - (addr % 16 / 4)) * 9 - (8 - (addr % 128 / 16)) * std::size("[0x00]"sv)) = '*';
		}
	}
}

std::string ppu_thread::dump_callstack() const
{
	std::string ret;

	fmt::append(ret, "Call stack:\n=========\n0x%08x (0x0) called\n", cia);

	for (const auto& sp : dump_callstack_list())
	{
		// TODO: function addresses too
		fmt::append(ret, "> from 0x%08x (sp=0x%08x)\n", sp.first, sp.second);
	}

	return ret;
}

std::vector<std::pair<u32, u32>> ppu_thread::dump_callstack_list() const
{
	//std::shared_lock rlock(vm::g_mutex); // Needs optimizations

	// Determine stack range
	const u64 r1 = gpr[1];

	if (r1 > u32{umax} || r1 % 0x10)
	{
		return {};
	}

	const u32 stack_ptr = static_cast<u32>(r1);

	if (!vm::check_addr(stack_ptr, vm::page_writable))
	{
		// Normally impossible unless the code does not follow ABI rules
		return {};
	}

	u32 stack_min = stack_ptr & ~0xfff;
	u32 stack_max = stack_min + 4096;

	while (stack_min && vm::check_addr(stack_min - 4096, vm::page_writable))
	{
		stack_min -= 4096;
	}

	while (stack_max + 4096 && vm::check_addr(stack_max, vm::page_writable))
	{
		stack_max += 4096;
	}

	std::vector<std::pair<u32, u32>> call_stack_list;

	bool is_first = true;
	bool skip_single_frame = false;

	const u64 _lr = this->lr;
	const u32 _cia = this->cia;
	const u64 gpr0 = this->gpr[0];

	for (
		u64 sp = r1;
		sp % 0x10 == 0u && sp >= stack_min && sp <= stack_max - ppu_stack_start_offset;
		is_first = false
		)
	{
		auto is_invalid = [](u64 addr)
		{
			if (addr > u32{umax} || addr % 4 || !vm::check_addr(static_cast<u32>(addr), vm::page_executable))
			{
				return true;
			}

			// Ignore HLE stop address
			return addr == g_fxo->get<ppu_function_manager>().func_addr(1, true);
		};

		if (is_first && !is_invalid(_lr))
		{
			// Detect functions with no stack or before LR has been stored

			// Tracking if instruction has already been passed through
			// Instead of using map or set, use two vectors relative to CIA and resize as needed
			std::vector<be_t<u32>> inst_neg;
			std::vector<be_t<u32>> inst_pos;

			auto get_inst = [&](u32 pos) -> be_t<u32>&
			{
				static be_t<u32> s_inst_empty{};

				if (pos < _cia)
				{
					const u32 neg_dist = (_cia - pos - 4) / 4;

					if (neg_dist >= inst_neg.size())
					{
						const u32 inst_bound = pos & -256;

						const usz old_size = inst_neg.size();
						const usz new_size = neg_dist + (pos - inst_bound) / 4 + 1;

						if (new_size >= 0x8000)
						{
							// Gross lower limit for the function (if it is that size it is unlikely that it is even a leaf function)
							return s_inst_empty;
						}

						inst_neg.resize(new_size);

						if (!vm::try_access(inst_bound, &inst_neg[old_size], ::narrow<u32>((new_size - old_size) * sizeof(be_t<u32>)), false))
						{
							// Failure (this would be detected as failure by zeroes)
						}

						// Reverse the array (because this buffer directs backwards in address)

						for (usz start = old_size, end = new_size - 1; start < end; start++, end--)
						{
							std::swap(inst_neg[start], inst_neg[end]);
						}
					}

					return inst_neg[neg_dist];
				}

				const u32 pos_dist = (pos - _cia) / 4;

				if (pos_dist >= inst_pos.size())
				{
					const u32 inst_bound = utils::align<u32>(pos, 256);

					const usz old_size = inst_pos.size();
					const usz new_size = pos_dist + (inst_bound - pos) / 4 + 1;

					if (new_size >= 0x8000)
					{
						// Gross upper limit for the function (if it is that size it is unlikely that it is even a leaf function)
						return s_inst_empty;
					}

					inst_pos.resize(new_size);

					if (!vm::try_access(pos, &inst_pos[old_size], ::narrow<u32>((new_size - old_size) * sizeof(be_t<u32>)), false))
					{
						// Failure (this would be detected as failure by zeroes)
					}
				}

				return inst_pos[pos_dist];
			};

			bool upper_abort = false;

			struct context_t
			{
				u32 start_point;
				bool maybe_leaf = false; // True if the function is leaf or at the very end/start of non-leaf
				bool non_leaf = false; // Absolutely not a leaf
				bool about_to_push_frame = false; // STDU incoming
				bool about_to_store_lr = false; // Link is about to be stored on stack
				bool about_to_pop_frame = false; // ADDI R1 is about to be issued
				bool about_to_load_link = false; // MTLR is about to be issued
				bool maybe_use_reg0_instead_of_lr = false; // Use R0 at the end of a non-leaf function if ADDI has been issued before MTLR
			};

			// Start with CIA
			std::deque<context_t> workload{context_t{_cia}};

			usz start = 0;

			for (; start < workload.size(); start++)
			{
				for (u32 wa = workload[start].start_point; vm::check_addr(wa, vm::page_executable);)
				{
					be_t<u32>& opcode = get_inst(wa);

					auto& [_, maybe_leaf, non_leaf, about_to_push_frame, about_to_store_lr,
						about_to_pop_frame, about_to_load_link, maybe_use_reg0_instead_of_lr] = workload[start];

					if (!opcode)
					{
						// Already passed or failure of reading
						break;
					}

					const ppu_opcode_t op{opcode};

					// Mark as passed through
					opcode = 0;

					const auto type = g_ppu_itype.decode(op.opcode);

					if (workload.size() == 1 && type == ppu_itype::STDU && op.rs == 1u && op.ra == 1u)
					{
						if (op.simm16 >= 0)
						{
							// Against ABI
							non_leaf = true;
							upper_abort = true;
							break;
						}

						// Saving LR to register: this is indeed a new function (ok because LR has not been saved yet)
						maybe_leaf = true;
						about_to_push_frame = true;
						about_to_pop_frame = false;
						upper_abort = true;
						break;
					}

					if (workload.size() == 1 && type == ppu_itype::STD && op.ra == 1u && op.rs == 0u)
					{
						bool found_matching_stdu = false;

						for (u32 back = 1; back < 20; back++)
						{
							be_t<u32>& opcode = get_inst(utils::sub_saturate<u32>(_cia, back * 4));

							if (!opcode)
							{
								// Already passed or failure of reading
								break;
							}

							const ppu_opcode_t test_op{opcode};

							const auto type = g_ppu_itype.decode(test_op.opcode);

							if (type == ppu_itype::BCLR)
							{
								break;
							}

							if (type == ppu_itype::STDU && test_op.rs == 1u && test_op.ra == 1u)
							{
								if (0 - (test_op.ds << 2) == (op.ds << 2) - 0x10)
								{
									found_matching_stdu = true;
								}

								break;
							}
						}

						if (found_matching_stdu)
						{
							// Saving LR to stack: this is indeed a new function (ok because LR has not been saved yet)
							maybe_leaf = true;
							about_to_store_lr = true;
							about_to_pop_frame = true;
							upper_abort = true;
							break;
						}
					}

					const u32 spr = ((op.spr >> 5) | ((op.spr & 0x1f) << 5));

					// It can be placed before or after STDU, ignore for now
					// if (workload.size() == 1 && type == ppu_itype::MFSPR && op.rs == 0u && spr == 0x8)
					// {
					// 	// Saving LR to register: this is indeed a new function (ok because LR has not been saved yet)
					// 	maybe_leaf = true;
					// 	about_to_store_lr = true;
					// 	about_to_pop_frame = true;
					// }

					if (type == ppu_itype::MTSPR && spr == 0x8 && op.rs == 0u)
					{
						// Test for special case: if ADDI R1 is not found later in code, it means that LR is not restored and R0 should be used instead
						// Can also search for ADDI R1 backwards and pull the value from stack (needs more research if it is more reliable)
						maybe_use_reg0_instead_of_lr = true;
					}

					if (type == ppu_itype::UNK)
					{
						// Ignore for now
						break;
					}

					if ((type & ppu_itype::branch) && op.lk)
					{
						// Gave up on LR before saving
						non_leaf = true;
						about_to_pop_frame = true;
						upper_abort = true;
						break;
					}

					// Even if BCLR is conditional, it still counts because LR value is ready for return
					if (type == ppu_itype::BCLR)
					{
						// Returned
						maybe_leaf = true;
						upper_abort = true;
						break;
					}

					if (type == ppu_itype::ADDI && op.ra == 1u && op.rd == 1u)
					{
						if (op.simm16 < 0)
						{
							// Against ABI
							non_leaf = true;
							upper_abort = true;
							break;
						}
						else if (op.simm16 > 0)
						{
							// Remember that SP is about to be restored
							about_to_pop_frame = true;
							non_leaf = true;
							upper_abort = true;
							break;
						}
					}

					const auto results = op_branch_targets(wa, op);

					bool proceeded = false;

					for (usz res_i = 0; res_i < results.size(); res_i++)
					{
						const u32 route_pc = results[res_i];

						if (route_pc == umax)
						{
							continue;
						}

						if (vm::check_addr(route_pc, vm::page_executable) && get_inst(route_pc))
						{
							if (proceeded)
							{
								// Remember next route start point
								workload.push_back(context_t{route_pc});
							}
							else
							{
								// Next PC
								wa = route_pc;
								proceeded = true;
							}
						}
					}
				}

				if (upper_abort)
				{
					break;
				}
			}

			const context_t& res = workload[std::min<usz>(start, workload.size() - 1)];

			if (res.maybe_leaf && !res.non_leaf)
			{
				const u32 result = res.maybe_use_reg0_instead_of_lr && !is_invalid(static_cast<u32>(gpr0)) ? static_cast<u32>(gpr0) : static_cast<u32>(_lr);

				// Same stack as far as we know
				call_stack_list.emplace_back(result, static_cast<u32>(sp));

				if (res.about_to_store_lr)
				{
					// LR has yet to be stored on stack, ignore the stack value
					skip_single_frame = true;
				}
			}

			if (res.about_to_pop_frame || (res.maybe_leaf && !res.non_leaf))
			{
				const u64 temp_sp = *vm::get_super_ptr<u64>(static_cast<u32>(sp));

				if (temp_sp <= sp)
				{
					// Ensure inequality and that the old stack pointer is higher than current
					break;
				}

				// Read the first stack frame so caller addresses can be obtained
				sp = temp_sp;
				continue;
			}
		}

		u64 addr = *vm::get_super_ptr<u64>(static_cast<u32>(sp + 16));

		if (skip_single_frame)
		{
			skip_single_frame = false;
		}
		else if (!is_invalid(addr))
		{
			// TODO: function addresses too
			call_stack_list.emplace_back(static_cast<u32>(addr), static_cast<u32>(sp));
		}
		else if (!is_first)
		{
			break;
		}

		const u64 temp_sp = *vm::get_super_ptr<u64>(static_cast<u32>(sp));

		if (temp_sp <= sp)
		{
			// Ensure inequality and that the old stack pointer is higher than current
			break;
		}

		sp = temp_sp;

		is_first = false;
	}

	// Experimental: include tail calls in callstack
	// Debuggers are often so naive to calling optimizations 
	// Try to have higher standards
	std::vector<std::pair<u32, u32>> call_stack_list_expanded_with_tail_calls;

	if (!call_stack_list.empty())
	{
		for (usz i = 0; i < call_stack_list.size(); i++)
		{
			const auto [func_call_before, stack_frame_addr_prev] = call_stack_list[i];
			const auto [func_call_next, stack_frame_addr_next] = i == 0 ? std::make_pair(_cia, stack_ptr) : call_stack_list[i - 1];

			ensure(func_call_before > 4);

			be_t<u32> opcode;
			if (!vm::try_access(func_call_before - 4, &opcode, sizeof(opcode), false))
			{
				// Fail
				call_stack_list_expanded_with_tail_calls.emplace_back(call_stack_list[i]);
				continue;
			}

			const ppu_opcode_t op{opcode};

			const auto results = op_branch_targets(func_call_before - 4, op);

			bool proceeded = false;
			u32 func_call_before_target = umax;

			for (usz res_i = 0; res_i < results.size(); res_i++)
			{
				const u32 route_pc = results[res_i];

				if (route_pc == umax || route_pc == func_call_before)
				{
					continue;
				}

				if (vm::check_addr(route_pc, vm::page_executable))
				{
					ensure(!proceeded);

					// Next PC
					func_call_before_target = route_pc;
					proceeded = true;
					break;
				}
			}

			if (!proceeded)
			{
				// Fail
				call_stack_list_expanded_with_tail_calls.emplace_back(call_stack_list[i]);
				continue;
			}

			struct context_t
			{
				u32 start_point;
				bool modified_stack = false;
				bool restored_stack = false;

				bool can_be_tail_call() const
				{
					// Either stack was not touched or was saved and restored
					// Either way, stack address did not change in the end
					return modified_stack == restored_stack;
				}
			};

			std::deque<context_t> workload{context_t{func_call_before_target}};

			std::vector<be_t<u32>> inst_pos;

			auto get_inst = [&](u32 pos, u32 low_bound) -> be_t<u32>&
			{
				static be_t<u32> s_inst_empty{};

				if (pos < low_bound)
				{
					return s_inst_empty;
				}

				const u32 pos_dist = (pos - low_bound) / 4;

				if (pos_dist >= inst_pos.size())
				{
					const u32 inst_bound = utils::align<u32>(pos, 256);

					const usz old_size = inst_pos.size();
					const usz new_size = pos_dist + (inst_bound - pos) / 4 + 1;

					if (new_size >= 0x2000)
					{
						// Let's not analyse a function this far at the moment
						// Functions using tail calls are very short
						return s_inst_empty;
					}

					inst_pos.resize(new_size);

					if (!vm::try_access(pos, &inst_pos[old_size], ::narrow<u32>((new_size - old_size) * sizeof(be_t<u32>)), false))
					{
						// Failure (this would be detected as failure by zeroes)
					}
				}

				return inst_pos[pos_dist];
			};

			// Tail call CIAs
			std::vector<u32> tail_calls_found;

			// Highest target address, but must be lower than func_call_before_target
			// Which would be the only option to be the parent function
			u32 highest_CIA_target_of_tail_call = 0;

			for (usz wi = 0; wi < workload.size(); wi++)
			{
				auto& [work_pc, modified_stack, restored_stack] = workload[wi];

				for (usz inst_pc = work_pc;;)
				{
					be_t<u32>& opcode = get_inst(inst_pc, func_call_before_target);

					if (!opcode)
					{
						// Already passed or failure of reading
						break;
					}

					const ppu_opcode_t op{opcode};

					// Mark as passed through
					opcode = 0;

					const auto type = g_ppu_itype.decode(op.opcode);

					if ((type & ppu_itype::branch) && op.lk)
					{
						if (!modified_stack || restored_stack)
						{
							// Cannot be a valid call, abort
							highest_CIA_target_of_tail_call = 0;
							tail_calls_found.clear();
							break;
						}

						// We do not care about the target here
						inst_pc += 4;
						continue;
					}

					if (type == ppu_itype::B || type == ppu_itype::BC)
					{
						const u32 target = ((op.aa ? 0 : inst_pc) + (type == ppu_itype::B ? +op.bt24 : +op.bt14));

						if (modified_stack == restored_stack)
						{
							// Can be a tail call

							if (target && highest_CIA_target_of_tail_call < target && target < func_call_before_target)
							{
								// All the previous list is discarded as being irrelevant
								tail_calls_found.clear();
								highest_CIA_target_of_tail_call = target;
							}

							if (target && highest_CIA_target_of_tail_call == target)
							{
								tail_calls_found.emplace_back(inst_pc);
							}
						}
					}

					if (type == ppu_itype::STDU && op.rs == 1u && op.ra == 1u)
					{
						if (modified_stack)
						{
							highest_CIA_target_of_tail_call = 0;
							tail_calls_found.clear();
							break;
						}

						modified_stack = true;
					}
					else if (type == ppu_itype::ADDI && op.ra == 1u && op.rd == 1u)
					{
						if (!modified_stack || restored_stack)
						{
							highest_CIA_target_of_tail_call = 0;
							tail_calls_found.clear();
							break;
						}

						restored_stack = true;
					}

					// Even if BCLR is conditional, it still counts because LR value is ready for return
					if (type == ppu_itype::BCLR || type == ppu_itype::BCCTR)
					{
						// This is more complex than that but let's treat it as function return for now
						// Jump table is not to be supported in this short and humble function analyzer
						break;
					}

					const auto results = op_branch_targets(inst_pc, op);

					bool proceeded = false;

					for (usz res_i = 0; res_i < results.size(); res_i++)
					{
						const u32 route_pc = results[res_i];

						if (route_pc == umax)
						{
							continue;
						}

						if (vm::check_addr(route_pc, vm::page_executable) && get_inst(route_pc, func_call_before_target))
						{
							if (proceeded)
							{
								// Remember next route start point
								workload.push_back(context_t{route_pc, modified_stack, restored_stack});
							}
							else
							{
								// Next PC
								inst_pc = route_pc;
								proceeded = true;
							}
						}
					}

					if (!proceeded)
					{
						break;
					}
				}
			}

			if (tail_calls_found.empty() || !highest_CIA_target_of_tail_call)
			{
				// Fail
				call_stack_list_expanded_with_tail_calls.emplace_back(call_stack_list[i]);
				continue;
			}

			if (tail_calls_found.size() >= 2)
			{
				// Ambiguity: it is impossible to handle
				// There is more than one tail call that targets the function
				call_stack_list_expanded_with_tail_calls.emplace_back(call_stack_list[i]);
				continue;
			}

			const u32 tail_call_cia = ::at32(tail_calls_found, 0);

			// Now we check if highest_CIA_target_of_tail_call is actually the function that hosts the program counter

			workload.clear();
			inst_pos.clear();
			workload.push_back(context_t{highest_CIA_target_of_tail_call});

			bool path_to_current_frame_found = false;

			for (usz wi = 0; !path_to_current_frame_found && wi < workload.size(); wi++)
			{
				auto& [work_pc, modified_stack, restored_stack] = workload[wi];

				for (usz inst_pc = work_pc;;)
				{
					if (inst_pc == func_call_next)
					{
						// Match found!
						path_to_current_frame_found = true;
						break;
					}

					be_t<u32>& opcode = get_inst(inst_pc, highest_CIA_target_of_tail_call);

					if (!opcode)
					{
						// Already passed or failure of reading
						break;
					}

					const ppu_opcode_t op{opcode};

					// Mark as passed through
					opcode = 0;

					const auto type = g_ppu_itype.decode(op.opcode);

					if ((type & ppu_itype::branch) && op.lk)
					{
						// We do not care about the target here
						inst_pc += 4;
						continue;
					}

					// Even if BCLR is conditional, it still counts because LR value is ready for return
					if (type == ppu_itype::BCLR || type == ppu_itype::BCCTR)
					{
						// This is more complex than that but let's treat it as function return for now
						// Jump table is not to be supported in this short and humble function analyzer
						break;
					}

					const auto results = op_branch_targets(inst_pc, op);

					bool proceeded = false;

					for (usz res_i = 0; res_i < results.size(); res_i++)
					{
						const u32 route_pc = results[res_i];

						if (route_pc == umax)
						{
							continue;
						}

						if (vm::check_addr(route_pc, vm::page_executable) && get_inst(route_pc, highest_CIA_target_of_tail_call))
						{
							if (proceeded)
							{
								// Remember next route start point
								workload.push_back(context_t{route_pc, modified_stack, restored_stack});
							}
							else
							{
								// Next PC
								inst_pc = route_pc;
								proceeded = true;
							}
						}
					}

					if (!proceeded)
					{
						break;
					}
				}
			}

			if (!path_to_current_frame_found)
			{
				// Fail
				call_stack_list_expanded_with_tail_calls.emplace_back(call_stack_list[i]);
				continue;
			}

			// Tail call found!
			call_stack_list_expanded_with_tail_calls.emplace_back(tail_call_cia, stack_frame_addr_next); // TODO: Check stack frame, maybe it is stack_frame_addr_prev
			call_stack_list_expanded_with_tail_calls.emplace_back(call_stack_list[i]);
		}
	}

	ensure(call_stack_list_expanded_with_tail_calls.size() >= call_stack_list.size());
	return call_stack_list_expanded_with_tail_calls;
}

void ppu_thread::dump_misc(std::string& ret, std::any& custom_data) const
{
	cpu_thread::dump_misc(ret, custom_data);

	if (ack_suspend)
	{
		if (ret.ends_with("\n"))
		{
			ret.pop_back();
		}

		fmt::append(ret, " (LV2 suspended)\n");
	}

	fmt::append(ret, "Priority: %d\n", prio.load().prio);
	fmt::append(ret, "Stack: 0x%x..0x%x\n", stack_addr, stack_addr + stack_size - 1);
	fmt::append(ret, "Joiner: %s\n", joiner.load());

	if (const auto size = cmd_queue.size())
		fmt::append(ret, "Commands: %u\n", size);

	const char* _func = current_function;

	if (_func)
	{
		ret += "In function: ";
		ret += _func;
		ret += '\n';

		for (u32 i = 3; i <= 10; i++)
			if (u64 v = gpr[i]; v != syscall_args[i - 3])
				fmt::append(ret, " ** r%d: 0x%llx\n", i, v);
	}
	else if (is_paused() || is_stopped())
	{
		if (const auto last_func = last_function)
		{
			_func = last_func;
			ret += "Last function: ";
			ret += _func;
			ret += '\n';
		}
	}

	if (const auto _time = start_time)
	{
		fmt::append(ret, "Waiting: %fs\n", (get_guest_system_time() - _time) / 1000000.);
	}
	else
	{
		ret += '\n';
	}

	if (!_func)
	{
		ret += '\n';
	}
}

void ppu_thread::dump_all(std::string& ret) const
{
	cpu_thread::dump_all(ret);

	if (call_history.data.size() > 1)
	{
		ret +=
			"\nCalling History:"
			"\n================";

		fmt::append(ret, "%s", call_history);
	}

	if (syscall_history.data.size() > 1)
	{
		ret +=
			"\nHLE/LV2 History:"
			"\n================";

		fmt::append(ret, "%s", syscall_history);
	}
}

extern thread_local std::string(*g_tls_log_prefix)();

#ifdef RPCS3_WEB
atomic_t<u32> g_ppu_web_aot_hold_entry{0};
atomic_t<u32> g_ppu_web_aot_entry_ready{0};
atomic_t<u32> g_ppu_web_aot_step_request{0};
atomic_t<u32> g_ppu_web_aot_step_complete{0};
atomic_t<u32> g_ppu_web_aot_step_result{0};
#endif

void ppu_thread::cpu_task()
{
	std::fesetround(FE_TONEAREST);

	if (g_cfg.core.set_daz_and_ftz)
	{
		gv_set_zeroing_denormals();
	}
	else
	{
		gv_unset_zeroing_denormals();
	}

	// Execute cmd_queue
	while (cmd64 cmd = cmd_wait())
	{
		const u32 arg = cmd.arg2<u32>(); // 32-bit arg extracted

		switch (auto type = cmd.arg1<ppu_cmd>())
		{
		case ppu_cmd::opcode:
		{
			cmd_pop(), g_fxo->get<ppu_interpreter_rt>().decode(arg)(*this, {arg}, vm::_ptr<u32>(cia - 4), &ppu_ret);
			break;
		}
		case ppu_cmd::set_gpr:
		{
			if (arg >= 32)
			{
				fmt::throw_exception("Invalid ppu_cmd::set_gpr arg (0x%x)", arg);
			}

			gpr[arg % 32] = cmd_get(1).as<u64>();
			cmd_pop(1);
			break;
		}
		case ppu_cmd::set_args:
		{
			if (arg > 8)
			{
				fmt::throw_exception("Unsupported ppu_cmd::set_args size (0x%x)", arg);
			}

			for (u32 i = 0; i < arg; i++)
			{
				gpr[i + 3] = cmd_get(1 + i).as<u64>();
			}

			cmd_pop(arg);
			break;
		}
		case ppu_cmd::lle_call:
		{
			const vm::ptr<u32> opd(arg < 32 ? vm::cast(gpr[arg]) : vm::cast(arg));
			cmd_pop(), fast_call(opd[0], opd[1]);
			break;
		}
		case ppu_cmd::entry_call:
		{
		#ifdef RPCS3_WEB
			const auto thread_name = ppu_tname.load();
			if (g_ppu_web_aot_hold_entry && thread_name && *thread_name == "main_thread")
			{
				cmd_pop();
				interrupt_thread_executing = true;
				cia = entry_func.addr;
				gpr[2] = entry_func.rtoc;
				lr = g_fxo->get<ppu_function_manager>().func_addr(1, true);
				current_function = nullptr;
				stop_flag_removal_protection = true;
				g_ppu_web_aot_entry_ready.release(1);
				g_ppu_web_aot_entry_ready.notify_all();
				while (g_ppu_web_aot_hold_entry && !Emu.IsStopped())
				{
					if (!g_ppu_web_aot_step_request.exchange(0))
					{
						g_ppu_web_aot_step_request.wait(0);
						continue;
					}

					const auto idle_state = state.exchange(cpu_flag::wait + cpu_flag::memory);
					static_cast<void>(check_state());
					g_ppu_web_aot_step_result = ppu_web_interpreter_step(*this);
					vm::temporary_unlock(*this);
					state.store(idle_state - cpu_flag::notify);
					g_ppu_web_aot_step_complete.release(1);
					g_ppu_web_aot_step_complete.notify_one();
				}
				break;
			}
		#endif
			cmd_pop();
#ifdef RPCS3_WEB
			// The preceding PRX start commands can leave CIA at the HLE
			// return hook. The thread entry has no guest caller. As with
			// cia_call, clear CIA so fast_call preserves the live registers
			// on stop and rewinds an interrupted syscall for savestate.
			cia = 0;
#endif
			fast_call(entry_func.addr, entry_func.rtoc, true);
			break;
		}
		case ppu_cmd::hle_call:
		{
			cmd_pop(), ::at32(ppu_function_manager::get(), arg)(*this, {arg}, vm::_ptr<u32>(cia - 4), &ppu_ret);
			break;
		}
		case ppu_cmd::opd_call:
		{
			const ppu_func_opd_t opd = cmd_get(1).as<ppu_func_opd_t>();
			cmd_pop(1), fast_call(opd.addr, opd.rtoc);
			break;
		}
		case ppu_cmd::ptr_call:
		{
			const ppu_intrp_func_t func = cmd_get(1).as<ppu_intrp_func_t>();
			cmd_pop(1), func(*this, {}, vm::_ptr<u32>(cia - 4), &ppu_ret);
			break;
		}
		case ppu_cmd::cia_call:
		{
			loaded_from_savestate = true;
			cmd_pop(), fast_call(std::exchange(cia, 0), gpr[2], true);
			break;
		}
		case ppu_cmd::initialize:
		{
			cmd_pop();

			ppu_initialize();

			if (Emu.IsStopped())
			{
				return;
			}

#if !defined(RPCS3_WEB_INTERPRETER_ONLY) && !(defined(RPCS3_WEB) && defined(RPCS3_PORTABLE_SPU_INTERPRETER))
			spu_cache::initialize();
#endif

#ifdef ARCH_ARM64
			// Flush all cache lines after potentially writing executable code
			asm("ISB");
			asm("DSB ISH");
#endif

			// Wait until the progress dialog is closed.
			// We don't want to open a cell dialog while a native progress dialog is still open.
			while (u32 v = g_progr_ptotal)
			{
				if (Emu.IsStopped())
				{
					return;
				}

				g_progr_ptotal.wait(v);
			}

			g_fxo->get<progress_dialog_workaround>().show_overlay_message_only = true;

			// Sadly we can't postpone initializing guest time because we need to run PPU threads
			// (the farther it's postponed, the less accuracy of guest time has been lost)
			Emu.FixGuestTime();

			// Run SPUs waiting on a syscall (savestates related)
			idm::select<named_thread<spu_thread>>([&](u32, named_thread<spu_thread>& spu)
			{
				if (spu.group && spu.index == spu.group->waiter_spu_index)
				{
					if (std::exchange(spu.stop_flag_removal_protection, false))
					{
						return;
					}

					ensure(spu.state.test_and_reset(cpu_flag::stop));
					spu.state.notify_one();
				}
			});

			// Check if this is the only PPU left to initialize (savestates related)
			if (lv2_obj::is_scheduler_ready())
			{
				if (Emu.IsStarting())
				{
					Emu.FinalizeRunRequest();
				}
			}

			break;
		}
		case ppu_cmd::sleep:
		{
			cmd_pop(), lv2_obj::sleep(*this);
			break;
		}
		case ppu_cmd::reset_stack:
		{
			cmd_pop(), gpr[1] = stack_addr + stack_size - ppu_stack_start_offset;
			break;
		}
		default:
		{
			fmt::throw_exception("Unknown ppu_cmd(0x%x)", static_cast<u32>(type));
		}
		}
	}
}

void ppu_thread::cpu_sleep()
{
	// Clear reservation
	raddr = 0;

	// Setup wait flag and memory flags to relock itself
	state += cpu_flag::wait + cpu_flag::memory;

	if (auto ptr = vm::g_tls_locked)
	{
		ptr->compare_and_swap(this, nullptr);
	}

	lv2_obj::awake(this);
}

void ppu_thread::cpu_on_stop()
{
	if (current_function && is_stopped())
	{
		if (start_time)
		{
			ppu_log.warning("'%s' aborted (%fs)", current_function, (get_guest_system_time() - start_time) / 1000000.);
		}
		else
		{
			ppu_log.warning("'%s' aborted", current_function);
		}
	}

	current_function = {};

	// TODO: More conditions
	if (Emu.IsStopped() && g_cfg.core.ppu_debug)
	{
		std::string ret;
		dump_all(ret);
		ppu_log.notice("thread context: %s", ret);
	}

	if (is_stopped())
	{
		if (last_succ == 0 && last_fail == 0 && exec_bytes == 0)
		{
			perf_log.notice("PPU thread perf stats are not available.");
		}
		else
		{
			perf_log.notice("Perf stats for STCX reload: success %u, failure %u", last_succ, last_fail);
			perf_log.notice("Perf stats for instructions: total %u", exec_bytes / 4);
		}
	}
}

void ppu_thread::cpu_wait(bs_t<cpu_flag> old)
{
	// Meanwhile while waiting, notify SPU waiters
	if (u32 addr = res_notify)
	{
		res_notify = 0;
		res_notify_postpone_streak = 0;

		if (res_notify_time + 128 == (vm::reservation_acquire(addr) & -128))
		{
			vm::reservation_notifier_notify(addr, res_notify_time);
		}
	}

	if (old != state)
	{
		return;
	}

#ifdef RPCS3_WEB
	// A parked PPU can be scheduled and preempted again before its host
	// worker resumes. Acknowledge the new suspension even when check_state
	// has already called cpu_sleep for the previous one.
	if ((old & cpu_flag::suspend) && ack_suspend.load())
	{
		lv2_obj::awake(this);
		return;
	}
#endif

	state.wait(old);
}

#ifdef RPCS3_WEB
namespace
{
	thread_local std::array<u64, (1u << 21) / 64> tl_ppu_web_hot_placed_bits{};

	inline bool ppu_web_is_hot_placed_here(u32 tier)
	{
		if (tier >= (1u << 21)) return false;
		return (tl_ppu_web_hot_placed_bits[tier >> 6] & (1ull << (tier & 63))) != 0;
	}

	bool ppu_web_ensure_hot_placed_here(u32 tier)
	{
		if (ppu_web_is_hot_placed_here(tier)) return true;
		u32 span[2]{0, 0};
		g_ppu_web_jit_syncs.raw()++;
		if (!rpcs3_web_ppu_hot_ensure(tier, span) || span[0] >= span[1])
		{
			g_ppu_web_jit_unplaced.raw()++;
			return false;
		}
		const u32 begin = std::min<u32>(span[0], (1u << 21));
		const u32 end = std::min<u32>(span[1], (1u << 21));
		for (u32 idx = begin; idx < end;)
		{
			if ((idx & 63) == 0 && idx + 64 <= end)
			{
				tl_ppu_web_hot_placed_bits[idx >> 6] = ~0ull;
				idx += 64;
			}
			else
			{
				tl_ppu_web_hot_placed_bits[idx >> 6] |= (1ull << (idx & 63));
				idx++;
			}
		}
		return ppu_web_is_hot_placed_here(tier);
	}
}

extern void ppu_web_dump_last_blocks(const ppu_thread& ppu)
{
		std::fprintf(stderr, "RPCS3 Web PPU fatal state: id=0x%x cia=0x%08x lr=0x%08llx ctr=0x%08llx r0=0x%08llx r1=0x%08llx r2=0x%08llx r3=0x%08llx r4=0x%08llx r11=0x%08llx r12=0x%08llx r17=0x%08llx r29=0x%08llx r30=0x%08llx r31=0x%08llx\n",
			ppu.id, ppu.cia, ppu.lr, ppu.ctr, ppu.gpr[0], ppu.gpr[1], ppu.gpr[2], ppu.gpr[3], ppu.gpr[4], ppu.gpr[11], ppu.gpr[12], ppu.gpr[17], ppu.gpr[29], ppu.gpr[30], ppu.gpr[31]);
	if (const std::string import = ppu_web_describe_import(ppu.web_dispatch_source, ppu.web_dispatch_r12); !import.empty())
	{
		std::fprintf(stderr, "RPCS3 Web PPU last import stub: pc=0x%08x %s\n", ppu.web_dispatch_source, import.c_str());
	}
		std::fprintf(stderr,
			"RPCS3 Web PPU fatal registers: r5=0x%016llx r6=0x%016llx r7=0x%016llx r8=0x%016llx r9=0x%016llx r10=0x%016llx r13=0x%016llx r14=0x%016llx r15=0x%016llx r16=0x%016llx r18=0x%016llx r19=0x%016llx r20=0x%016llx r21=0x%016llx r22=0x%016llx r23=0x%016llx r24=0x%016llx r25=0x%016llx r26=0x%016llx r27=0x%016llx r28=0x%016llx\n",
			ppu.gpr[5], ppu.gpr[6], ppu.gpr[7], ppu.gpr[8], ppu.gpr[9], ppu.gpr[10], ppu.gpr[13], ppu.gpr[14],
			ppu.gpr[15], ppu.gpr[16], ppu.gpr[18], ppu.gpr[19], ppu.gpr[20], ppu.gpr[21], ppu.gpr[22], ppu.gpr[23],
			ppu.gpr[24], ppu.gpr[25], ppu.gpr[26], ppu.gpr[27], ppu.gpr[28]);
	if (ppu.web_hle_target)
	{
		std::fprintf(stderr, "RPCS3 Web PPU direct HLE state: target=0x%08x fnid=0x%08x expected=0x%08x\n",
			ppu.web_hle_target, ppu.web_hle_fnid, ppu.web_hle_expected);
	}
	const auto& direct_hle = tl_ppu_web_direct_hle_trace;
	if (direct_hle.target)
	{
		std::fprintf(stderr,
			"RPCS3 Web PPU last traced HLE: target=0x%08x fnid=0x%08x lr=0x%08x frame_lr=0x%016llx cia=0x%08x r2=0x%016llx->0x%016llx r1=0x%016llx->0x%016llx r3=0x%016llx r4=0x%016llx r29=0x%016llx->0x%016llx r30=0x%016llx->0x%016llx r31=0x%016llx->0x%016llx toc40=0x%016llx->0x%016llx\n",
			direct_hle.target, direct_hle.fnid, direct_hle.lr, static_cast<unsigned long long>(direct_hle.frame_lr), direct_hle.cia,
			static_cast<unsigned long long>(direct_hle.r2_before), static_cast<unsigned long long>(direct_hle.r2_after),
			static_cast<unsigned long long>(direct_hle.r1_before), static_cast<unsigned long long>(direct_hle.r1_after),
			static_cast<unsigned long long>(direct_hle.r3_before), static_cast<unsigned long long>(direct_hle.r4_before),
			static_cast<unsigned long long>(direct_hle.r29_before), static_cast<unsigned long long>(direct_hle.r29_after),
			static_cast<unsigned long long>(direct_hle.r30_before), static_cast<unsigned long long>(direct_hle.r30_after),
			static_cast<unsigned long long>(direct_hle.r31_before), static_cast<unsigned long long>(direct_hle.r31_after),
			static_cast<unsigned long long>(direct_hle.toc_slot_before), static_cast<unsigned long long>(direct_hle.toc_slot_after));
	}
	if (ppu.web_dispatch_source || ppu.web_dispatch_kind)
	{
		std::fprintf(stderr,
			"RPCS3 Web PPU last AOT dispatch: source=0x%08x target=0x%08x index=%u kind=%u r0=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x r4=0x%08x r11=0x%08x r12=0x%08x lr=0x%08x\n",
			ppu.web_dispatch_source, ppu.web_dispatch_target, ppu.web_dispatch_index, ppu.web_dispatch_kind,
			ppu.web_dispatch_r0, ppu.web_dispatch_r1, ppu.web_dispatch_r2, ppu.web_dispatch_r3, ppu.web_dispatch_r4,
			ppu.web_dispatch_r11, ppu.web_dispatch_r12, ppu.web_dispatch_lr);
		std::fprintf(stderr, "RPCS3 Web PPU last AOT dispatch full r2=0x%016llx\n", static_cast<unsigned long long>(ppu.web_dispatch_r2_full));
		std::fprintf(stderr,
			"RPCS3 Web PPU previous AOT dispatch: source=0x%08x target=0x%08x index=%u kind=%u r0=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x r4=0x%08x r11=0x%08x r12=0x%08x lr=0x%08x\n",
			ppu.web_dispatch_prev_source, ppu.web_dispatch_prev_target, ppu.web_dispatch_prev_index, ppu.web_dispatch_prev_kind,
			ppu.web_dispatch_prev_r0, ppu.web_dispatch_prev_r1, ppu.web_dispatch_prev_r2, ppu.web_dispatch_prev_r3,
			ppu.web_dispatch_prev_r4, ppu.web_dispatch_prev_r11, ppu.web_dispatch_prev_r12, ppu.web_dispatch_prev_lr);
		std::fprintf(stderr, "RPCS3 Web PPU previous AOT dispatch full r2=0x%016llx\n", static_cast<unsigned long long>(ppu.web_dispatch_prev_r2_full));
	}
	static constexpr const char* names[] = {"compiled", "hook-enter", "hook-return", "direct-enter", "direct-return", "fast-call", "fast-return"};
	std::array<const ppu_web_boundary_entry*, 32> ordered{};
	u32 count = 0;
	for (const auto& entry : tl_ppu_web_boundaries)
	{
		if (entry.sequence) ordered[count++] = &entry;
	}
	std::sort(ordered.begin(), ordered.begin() + count, [](const auto* lhs, const auto* rhs)
	{
		return lhs->sequence < rhs->sequence;
	});
	for (u32 i = 0; i < count; ++i)
	{
		const auto& e = *ordered[i];
		{
			const char* name = e.kind < std::size(names) ? names[e.kind] : "unknown";
			std::fprintf(stderr,
				"  [boundary %llu] %s id=0x%x pc=0x%08x aot=%u target=0x%08x fnid=0x%08x cia=0x%08x lr=0x%08x r1=0x%08x r29=0x%08x ctr=0x%08x r2=0x%08x r3=0x%08x r4=0x%08x r5=0x%08x r12=0x%08x expected=0x%08x actual=0x%08x state=0x%x\n",
				e.sequence, name, e.id, e.pc, e.aot_index, e.target, e.fnid, e.cia, e.lr, e.r1, e.r29, e.ctr,
				e.r2, e.r3, e.r4, e.r5, e.r12, e.expected, e.actual, e.state);
		}
	}
	std::fflush(stderr);
}

extern void ppu_web_dump_current_state(const char* reason)
{
	if (auto cpu = get_current_cpu_thread<ppu_thread>())
	{
		std::fprintf(stderr, "RPCS3 Web PPU boundary dump: %s\n", reason);
		ppu_web_dump_last_blocks(static_cast<ppu_thread&>(*cpu));
	}
}

void ppu_thread::exec_task()
{
	// Keep the execution boundary visible after Binaryen optimization. A long-lived
	// caller may stay in baseline code; each slice can enter the optimized callee.
	bool (ppu_thread::*volatile execute_slice)() = &ppu_thread::exec_task_slice;
	while ((this->*execute_slice)()) {}
}

NEVER_INLINE bool ppu_thread::exec_task_slice()
#else
void ppu_thread::exec_task()
#endif
{
#ifdef RPCS3_WEB
	static thread_local u32 tl_ppu_web_hot_count = 0;
	if (const u32 hot_count = rpcs3_web_ppu_hot_count(); hot_count != tl_ppu_web_hot_count) [[unlikely]]
	{
		rpcs3_web_ppu_hot_sync();
		tl_ppu_web_hot_count = hot_count;
	}
#endif
#ifdef __APPLE__
	// Ensure correct state before executing JIT code
	pthread_jit_write_protect_np(true);
#endif

	if (g_cfg.core.ppu_decoder != ppu_decoder_type::_static)
	{
		// HVContext push to allow recursion. This happens with guest callback invocations.
		const auto old_hv_ctx = hv_ctx;

		while (true)
		{
			if (state) [[unlikely]]
			{
				if (check_state())
					break;
			}

			ppu_gateway(this);
		}

		// HVContext pop
		hv_ctx = old_hv_ctx;
#ifdef RPCS3_WEB
		return false;
#else
		return;
#endif
	}

	const auto mem_ = vm::g_base_addr;

#ifdef RPCS3_WEB
	thread_local bool tl_web_aot_ready = false;
	thread_local bool tl_web_aot_checked = false;
	thread_local u32 tl_web_jit_placed = 0;
	thread_local u32 tl_web_aot_warmup = 0;

	ppu_web_execution_counters web_counters(id);
	ppu_wasm_dispatch_context web_context;
	bool web_reported_zero_pc = false;
	const bool web_fail_closed = ppu_web_codegen_fail_closed() != 0;
	const bool web_profile_blocks = g_ppu_web_profile_blocks.load();
	// The first function table index the runtime tier / whole-module recompiler may use; the host
	// installs it before any guest code runs and the registry only grows from there.
	const u32 web_jit_base = (ppu_web_jit_enabled() || ppu_web_auto_recomp_enabled()) ? web_hot_table_base() : 0;
	bool web_aot_checked = tl_web_aot_checked;
	u32 web_jit_placed = tl_web_jit_placed;
	void* const web_exec_base = ppu_web_aot_exec_base();
	const u32 web_delay_pc = g_ppu_web_trace_delay_pc;
	const u32 web_trace_pc = g_ppu_web_trace_pc;
	const u32 web_trace_extra_count = std::min<u32>(g_ppu_web_trace_extra_count, std::size(g_ppu_web_trace_extra_pcs));
	u32 web_trace_extra_pcs[std::size(g_ppu_web_trace_extra_pcs)]{};
	for (u32 i = 0; i < web_trace_extra_count; ++i)
	{
		web_trace_extra_pcs[i] = g_ppu_web_trace_extra_pcs[i];
	}
	const u32 web_trace_match = g_ppu_web_watch_address;
	const auto trace_end = web_trace_extra_pcs + web_trace_extra_count;
	const auto web_is_trace_pc = [&](u32 pc)
	{
		return (web_trace_pc && web_trace_pc == pc) || std::find(web_trace_extra_pcs, trace_end, pc) != trace_end;
	};
	const auto web_trace_read32 = [](u64 addr) -> u32
	{
		return addr <= 0xffff'ffffull && vm::check_addr<4>(static_cast<u32>(addr))
			? static_cast<u32>(vm::read32(static_cast<u32>(addr))) : 0;
	};
	const bool web_has_trace = web_delay_pc || web_trace_pc || web_trace_extra_count;
	const bool web_record_compiled_history = web_has_trace || web_trace_match || g_ppu_web_boundary_history.load();
	const u32 web_descriptor_publish_pc = g_ppu_web_descriptor_publish_pc.load();
	u32 cached_page_idx = 0xffff'ffffu;
	ppu_web_dispatch_page* cached_page = nullptr;
	g_ppu_web_last_pc = cia;
#endif

#ifdef RPCS3_WEB
	thread_local u32 tl_web_slice_count = 0;
	u32 remaining_entries = (tl_web_slice_count < 16) ? (++tl_web_slice_count, 64u) : 65536u;
#endif
	while (true)
	{
#ifdef RPCS3_WEB
		// Return only between guest dispatches, with architectural state committed.
		// This is a host compiler boundary, not a guest scheduler yield.
		if (!remaining_entries--) return true;
#endif
		if (test_stopped()) [[unlikely]]
		{
#ifdef RPCS3_WEB
			return false;
#else
			return;
#endif
		}

		gv_zeroupper();

		// Execute instruction (may be step; execute only one instruction if state).
		// Wasm cannot reserve RPCS3's native 8-GiB address-indexed function table.
		// Decode through the existing interpreter table and return after one
		// instruction, keeping host stack usage bounded and guest addressing u32.
#if defined(RPCS3_WEB_INTERPRETER_ONLY)
		u32 web_instruction_pc = cia;
		web_counters.enter(web_instruction_pc);
		if (web_has_trace) [[unlikely]]
		{
			if (web_delay_pc && web_delay_pc == web_instruction_pc)
			{
				if (g_ppu_web_trace_delay_hits.fetch_add(1) == 0)
				{
					if (const u32 delay_ms = g_ppu_web_trace_delay_ms)
					{
						std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
					}
				}
			}
			if (web_is_trace_pc(web_instruction_pc) && (!web_trace_match || static_cast<u32>(gpr[25]) == web_trace_match || static_cast<u32>(gpr[29]) == web_trace_match))
			{
				const u32 hit = g_ppu_web_trace_hits.fetch_add(1);
				if (hit < 64)
				{
					const auto read32 = [](u64 addr) -> u32
					{
						return addr <= 0xffff'ffffull && vm::check_addr<4>(static_cast<u32>(addr))
							? static_cast<u32>(vm::read32(static_cast<u32>(addr))) : 0;
					};
					std::fprintf(stderr,
						"RPCS3 Web PPU trace: pc=0x%08x id=0x%08x lr=0x%08llx ctr=0x%08llx r0=0x%08llx "
						"r1=0x%08llx r2=0x%08llx r3=0x%08llx r4=0x%08llx r5=0x%08llx "
						"r6=0x%08llx r7=0x%08llx r8=0x%08llx r9=0x%08llx r10=0x%08llx r11=0x%08llx r12=0x%08llx "
						"r22=0x%08llx r23=0x%08llx r24=0x%08llx r25=0x%08llx r26=0x%08llx "
						"r27=0x%08llx r28=0x%08llx r29=0x%08llx r30=0x%08llx r31=0x%08llx stack84=0x%08x "
						"mem29=0x%08x mem3_18=0x%08x mem3_104=0x%08x mem3_108=0x%08x mem3_110=0x%08x "
						"mem24_48=0x%08x mem24_5c=0x%08x mem24_60=0x%08x mem24_64=0x%08x mem25_18=0x%08x mem25_38=0x%08x\n",
						web_instruction_pc, id, lr, ctr, gpr[0], gpr[1], gpr[2], gpr[3], gpr[4], gpr[5],
						gpr[6], gpr[7], gpr[8], gpr[9], gpr[10], gpr[11], gpr[12], gpr[22], gpr[23],
						gpr[24], gpr[25], gpr[26], gpr[27], gpr[28], gpr[29], gpr[30], gpr[31],
						static_cast<u32>(vm::_ref<u32>(static_cast<u32>(gpr[1]) + 0x84)),
						read32(gpr[29]), read32(gpr[3] + 0x18), read32(gpr[3] + 0x104), read32(gpr[3] + 0x108), read32(gpr[3] + 0x110),
						read32(gpr[24] + 0x48), read32(gpr[24] + 0x5c), read32(gpr[24] + 0x60), read32(gpr[24] + 0x64),
						read32(gpr[25] + 0x18), read32(gpr[25] + 0x38));
					if (hit == 0)
					{
						PPUDisAsm disasm(cpu_disasm_mode::normal, vm::g_sudo_addr);
						const u32 begin = web_instruction_pc > 0x20 ? web_instruction_pc - 0x20 : web_instruction_pc;
						std::fprintf(stderr, "RPCS3 Web PPU trace code:");
						for (u32 pc = begin; pc <= web_instruction_pc + 0x20; pc += 4)
						{
							disasm.disasm(pc);
							std::fprintf(stderr, " [0x%08x: %s]", pc, disasm.last_opcode.c_str());
						}
						std::fputc('\n', stderr);
					}
				}
			}
		}
		const u32 page_idx = web_instruction_pc >> 16;
		if (page_idx != cached_page_idx || !cached_page)
		{
			cached_page_idx = page_idx;
			cached_page = ppu_web_dispatch_page_fast(page_idx);
		}
		if (const auto web_page = cached_page)
		{
			const u32 web_slot = (web_instruction_pc & 0xffff) / sizeof(u32);

			if (const auto hook = web_page->hook_raw(web_slot))
			{
				const auto op = vm::_ptr<u32>(web_instruction_pc);
				const u32 opcode = *op;
				if (web_record_compiled_history) [[unlikely]]
				{
					ppu_web_record_dispatch_state(*this, 5, web_instruction_pc, web_instruction_pc, 0);
					ppu_web_record_boundary(*this, ppu_web_boundary_kind::hook_enter, web_instruction_pc);
				}
				hook(*this, {opcode}, op, &ppu_ret);
				if (web_record_compiled_history) [[unlikely]]
				{
					ppu_web_record_boundary(*this, ppu_web_boundary_kind::hook_return, web_instruction_pc, 0, 0, 0, web_instruction_pc, cia);
				}
				if (!web_reported_zero_pc && cia == 0 && web_instruction_pc != 0) [[unlikely]]
				{
					web_reported_zero_pc = true;
					std::fprintf(stderr,
						"RPCS3 Web PPU reached zero: from=0x%08x op=0x%08x lr=0x%08llx ctr=0x%08llx r2=0x%08llx r12=0x%08llx\n",
						web_instruction_pc, opcode, lr, ctr, gpr[2], gpr[12]);
				}
				web_counters.hle_entry();
				continue;
			}
			{
				// The bundle first: its blocks are placed on this worker as a whole, so an index here is
				// always callable. Check aot_index before initializing the worker's 575k-entry AOT table
				// so parked threads at 0x30e18 (which shares 64k page 3 with game code) never instantiate it.
				u32 aot_index = web_page->aot_raw(web_slot);
				if (aot_index && !web_aot_checked) [[unlikely]]
				{
					if (++tl_web_aot_warmup >= 1u)
					{
						web_aot_checked = true;
						tl_web_aot_checked = true;
#ifdef RPCS3_STATIC_TITLE_LINK
						tl_web_aot_ready = true;
#else
						tl_web_aot_ready = rpcs3_web_ppu_aot_worker_ready() != 0;
#endif
					}
				}
				if (!tl_web_aot_ready) aot_index = 0;
				bool placed = aot_index != 0;

				if (!placed && web_jit_base)
				{
					const u32 tier = web_page->jit_raw(web_slot);

					if (tier & ppu_web_jit_tag)
					{
						ppu_web_jit_note(web_page, web_slot, web_instruction_pc, tier);
					}
					else if (tier)
					{
						if (!web_aot_checked) [[unlikely]]
						{
							web_aot_checked = true;
							tl_web_aot_checked = true;
#ifdef RPCS3_STATIC_TITLE_LINK
							tl_web_aot_ready = true;
#else
							tl_web_aot_ready = rpcs3_web_ppu_aot_worker_ready() != 0;
#endif
						}
						aot_index = tier;
						placed = ppu_web_is_hot_placed_here(tier) || ppu_web_ensure_hot_placed_here(tier);
					}
				}

				if (placed)
				{
					// Run the compiled block on this thread; it tail-calls through the table and returns with cia set at a boundary
					while (true)
					{
						web_counters.compiled_entry();
						if (!web_context.contains(aot_index))
						{
							ppu_wasm_dispatch_context next_context = ppu_web_instance_span(aot_index);
							next_context.lr_write_pc = web_context.lr_write_pc;
							next_context.lr_write_value = web_context.lr_write_value;
							next_context.gpr11_write_pc = web_context.gpr11_write_pc;
							next_context.gpr11_write_value = web_context.gpr11_write_value;
							web_context = next_context;
						}
						if (web_profile_blocks) [[unlikely]]
						{
							ppu_web_note_block(aot_index, web_instruction_pc);
						}
						if (web_record_compiled_history) [[unlikely]]
						{
							ppu_web_record_dispatch_state(*this, 4, web_instruction_pc, web_instruction_pc, aot_index);
							ppu_web_record_boundary(*this, ppu_web_boundary_kind::compiled, web_instruction_pc, aot_index, web_dispatch_source);
						}
						else if (web_descriptor_publish_pc && web_descriptor_publish_pc == web_instruction_pc) [[unlikely]]
						{
							ppu_web_record_boundary(*this, ppu_web_boundary_kind::compiled, web_instruction_pc, aot_index, web_dispatch_source);
						}
						const u64 entry_seg0 = ppu_web_dispatch_seg0_fast(web_instruction_pc >> 16);
						if (web_has_trace && web_is_trace_pc(web_instruction_pc)) [[unlikely]]
						{
							const u32 hit = g_ppu_web_trace_hits.fetch_add(1);
							if (hit < 64)
							{
								std::fprintf(stderr,
									"RPCS3 Web PPU compiled trace: pc=0x%08x aot=%u span=%u..%u seg0=0x%08x r1=0x%08llx r2=0x%08llx r3=0x%08llx r4=0x%08llx r5=0x%08llx r7=0x%08llx r9=0x%08llx r10=0x%08llx r11=0x%08llx r12=0x%08llx r17=0x%08llx r29=0x%08llx r30=0x%08llx r31=0x%08llx lr=0x%08llx cia=0x%08x saved_lr=0x%08x lr_writer=0x%08x lr_value=0x%08x mem9=%08x,%08x,%08x,%08x\n",
									web_instruction_pc, aot_index, web_context.table_begin, web_context.table_end, static_cast<u32>(entry_seg0), gpr[1],
									gpr[2], gpr[3], gpr[4], gpr[5], gpr[7], gpr[9], gpr[10], gpr[11], gpr[12], gpr[17], gpr[29], gpr[30], gpr[31], lr, cia,
									web_trace_read32(gpr[1] + 128), web_context.lr_write_pc, web_context.lr_write_value,
									web_trace_read32(gpr[9]), web_trace_read32(gpr[9] + 4), web_trace_read32(gpr[9] + 8), web_trace_read32(gpr[9] + 12));
								if (hit == 0)
								{
									PPUDisAsm disasm(cpu_disasm_mode::normal, vm::g_sudo_addr);
									const u32 begin = web_instruction_pc > 0x20 ? web_instruction_pc - 0x20 : web_instruction_pc;
									std::fprintf(stderr, "RPCS3 Web PPU compiled trace code:");
									for (u32 pc = begin; pc <= web_instruction_pc + 0x20; pc += 4)
									{
										disasm.disasm(pc);
										std::fprintf(stderr, " [0x%08x: %s]", pc, disasm.last_opcode.c_str());
									}
									std::fputc('\n', stderr);
									std::fprintf(stderr, "RPCS3 Web PPU compiled trace stack:");
									for (u32 offset = 0; offset <= 0x180; offset += 4)
									{
										std::fprintf(stderr, " %03x=%08x", offset, web_trace_read32(gpr[1] + offset));
									}
									std::fputc('\n', stderr);
								}
							}
						}
#ifdef RPCS3_STATIC_TITLE_SHADOW_LR
						using ppu_shadow_lr_func_t = u32 (*)(void* exec, ppu_thread* thread, u64 seg0, void* base, u64 r0, u64 r1, u64 r2);
						if (const u32 redirect = reinterpret_cast<ppu_shadow_lr_func_t>(static_cast<uptr>(aot_index))(web_exec_base, this, entry_seg0, &web_context, gpr[0], gpr[1], gpr[2]))
						{
							cia = redirect;
						}
#else
						reinterpret_cast<ppu_web_aot_func_t>(static_cast<uptr>(aot_index))(web_exec_base, this, entry_seg0, &web_context, gpr[0], gpr[1], gpr[2]);
#endif
						if (cia == 0 && web_instruction_pc && !web_reported_zero_pc) [[unlikely]]
						{
							web_reported_zero_pc = true;
							std::fprintf(stderr,
								"RPCS3 Web PPU compiled block reached zero: from=0x%08x source=0x%08x aot=%u lr=0x%08llx lr_writer=0x%08x lr_value=0x%08x gpr11_writer=0x%08x gpr11_value=0x%08x ctr=0x%08llx r0=0x%08llx r2=0x%08llx r3=0x%08llx r4=0x%08llx r5=0x%08llx r6=0x%08llx r7=0x%08llx r8=0x%08llx r9=0x%08llx r10=0x%08llx r11=0x%08llx r12=0x%08llx r13=0x%08llx r17=0x%08llx r29=0x%08llx r30=0x%08llx r31=0x%08llx\n",
								web_instruction_pc, web_dispatch_source, aot_index, lr, web_context.lr_write_pc, web_context.lr_write_value, web_context.gpr11_write_pc, web_context.gpr11_write_value, ctr, gpr[0], gpr[2], gpr[3], gpr[4], gpr[5], gpr[6], gpr[7], gpr[8], gpr[9], gpr[10], gpr[11], gpr[12], gpr[13], gpr[17], gpr[29], gpr[30], gpr[31]);
							PPUDisAsm disasm(cpu_disasm_mode::normal, vm::g_sudo_addr);
							std::fprintf(stderr, "RPCS3 Web PPU compiled block code:");
							const u32 begin = web_instruction_pc > 0x200 ? web_instruction_pc - 0x200 : web_instruction_pc;
							for (u32 pc = begin; pc <= web_instruction_pc + 0x180; pc += 4)
							{
								disasm.disasm(pc);
								std::fprintf(stderr, " [0x%08x: %s]", pc, disasm.last_opcode.c_str());
							}
							std::fputc('\n', stderr);
							if (web_dispatch_source && web_dispatch_source != web_instruction_pc)
							{
								const u32 source_begin = web_dispatch_source > 0x20 ? web_dispatch_source - 0x20 : web_dispatch_source;
								std::fprintf(stderr, "RPCS3 Web PPU compiled zero source code:");
								for (u32 pc = source_begin; pc <= web_dispatch_source + 0x20; pc += 4)
								{
									disasm.disasm(pc);
									std::fprintf(stderr, " [0x%08x: %s]", pc, disasm.last_opcode.c_str());
								}
								std::fputc('\n', stderr);
							}
							std::fprintf(stderr, "RPCS3 Web PPU recent boundaries:");
							for (u32 back = 0; back < 16; ++back)
							{
								const auto& boundary = tl_ppu_web_boundaries[(tl_ppu_web_boundary_sequence - back) & 31u];
								if (!boundary.sequence) continue;
								std::fprintf(stderr,
									" [seq=%llu kind=%u pc=0x%08x aot=%u source=0x%08x fnid=0x%08x cia=0x%08x lr=0x%08x r0=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x r4=0x%08x r11=0x%08x r12=0x%08x state=0x%x]",
									static_cast<unsigned long long>(boundary.sequence), boundary.kind, boundary.pc, boundary.aot_index,
									boundary.target, boundary.fnid, boundary.cia, boundary.lr, boundary.r0, boundary.r1,
									boundary.r2, boundary.r3, boundary.r4, boundary.r11, boundary.r12, boundary.state);
							}
							std::fputc('\n', stderr);
						}
						// Only return to the scheduler after the requested trace point. Breaking on
						// every compiled block while tracing changes dispatch cadence and can expose
						// unrelated failures, making focused traces unreliable.
						if (web_has_trace && web_is_trace_pc(web_instruction_pc)) [[unlikely]]
						{
							if (web_trace_pc && web_trace_pc == web_instruction_pc)
							{
								std::fprintf(stderr,
									"RPCS3 Web PPU compiled return trace: pc=0x%08x aot=%u cia=0x%08x lr=0x%08llx r0=0x%08llx r2=0x%08llx state=0x%x\n",
									web_instruction_pc, aot_index, cia, lr, gpr[0], gpr[2], static_cast<u32>(+state));
							}
							break;
						}
						aot_index = 0;
						while (!aot_index)
						{
							if (!remaining_entries || state.raw() || cia == 0) [[unlikely]]
							{
								break;
							}
							--remaining_entries;
							web_instruction_pc = cia;
							web_counters.enter(web_instruction_pc);
							const u32 next_page_idx = web_instruction_pc >> 16;
							if (next_page_idx != cached_page_idx || !cached_page)
							{
								cached_page_idx = next_page_idx;
								cached_page = ppu_web_dispatch_page_fast(next_page_idx);
								if (!cached_page) break;
							}
							const u32 next_slot = (web_instruction_pc & 0xffff) / sizeof(u32);
							if (const auto next_hook = cached_page->hook_raw(next_slot))
							{
								const auto op = vm::_ptr<u32>(web_instruction_pc);
								const u32 opcode = *op;
								if (web_record_compiled_history) [[unlikely]]
								{
									ppu_web_record_dispatch_state(*this, 5, web_instruction_pc, web_instruction_pc, 0);
									ppu_web_record_boundary(*this, ppu_web_boundary_kind::hook_enter, web_instruction_pc);
								}
								next_hook(*this, {opcode}, op, &ppu_ret);
								if (web_record_compiled_history) [[unlikely]]
								{
									ppu_web_record_boundary(*this, ppu_web_boundary_kind::hook_return, web_instruction_pc, 0, 0, 0, web_instruction_pc, cia);
								}
								web_counters.hle_entry();
								continue;
							}
							aot_index = cached_page->aot_raw(next_slot);
							if (!aot_index && web_jit_base)
							{
								const u32 tier = cached_page->jit_raw(next_slot);
								if (tier && !(tier & ppu_web_jit_tag))
								{
									if (ppu_web_is_hot_placed_here(tier) || ppu_web_ensure_hot_placed_here(tier))
									{
										aot_index = tier;
									}
								}
							}
							if (aot_index) break;
							if (!vm::check_addr<4>(web_instruction_pc, vm::page_executable)) [[unlikely]] break;
							if (web_profile_blocks && web_instruction_pc < ppu_web_used_span)
							{
								auto& word = g_ppu_web_address_used[(web_instruction_pc / 4) / 64];
								const u64 bit = 1ull << ((web_instruction_pc / 4) % 64);
								if (!(word.raw() & bit)) [[unlikely]] word |= bit;
							}
							if (web_jit_base)
							{
								const u32 tier = cached_page->jit[next_slot].load(std::memory_order_acquire);
								if (tier & ppu_web_jit_tag) ppu_web_jit_note(cached_page, next_slot, web_instruction_pc, tier);
							}
							if (web_fail_closed)
							{
								if (ppu_web_jit_compile_sync(web_instruction_pc))
								{
									aot_index = cached_page->jit_raw(next_slot);
									if (aot_index && !(aot_index & ppu_web_jit_tag))
									{
										break;
									}
								}

								ppu_web_dump_last_blocks(*this);
								fmt::throw_exception("PPU AOT fail-closed: no compiled block for guest PC 0x%08x (last=0x%08x LR=0x%08x CTR=0x%08x r2=0x%08x r12=0x%08x)",
									web_instruction_pc, g_ppu_web_last_pc.load(), static_cast<u32>(lr), static_cast<u32>(ctr), static_cast<u32>(gpr[2]), static_cast<u32>(gpr[12]));
							}
							const auto op = vm::_ptr<u32>(web_instruction_pc);
							const u32 opcode = *op;
							const auto fn = ppu_read(web_instruction_pc, opcode);
							fn(*this, {opcode}, op, &ppu_ret);
							web_counters.interpreted_entry();
						}
						if (!aot_index) break;
					}
					continue;
				}
			}
		}
		if (web_profile_blocks && web_instruction_pc < ppu_web_used_span)
		{
			auto& word = g_ppu_web_address_used[(web_instruction_pc / 4) / 64];
			const u64 bit = 1ull << ((web_instruction_pc / 4) % 64);
			if (!(word.raw() & bit)) [[unlikely]] word |= bit;
		}
		if (web_fail_closed)
		{
#ifdef RPCS3_STATIC_TITLE_LINK
			if (const u32 owner_idx = rpcs3_web_lookup_static_title_fn(web_instruction_pc))
			{
				const u32 pair[2]{web_instruction_pc, owner_idx};
				ppu_web_aot_register(pair, 1);
				continue;
			}
#endif
			if (ppu_web_jit_compile_sync(web_instruction_pc))
			{
				continue;
			}

			ppu_web_dump_last_blocks(*this);
			fmt::throw_exception("PPU AOT fail-closed: no compiled block for guest PC 0x%08x (last=0x%08x LR=0x%08x CTR=0x%08x r2=0x%08x r12=0x%08x)",
				web_instruction_pc, g_ppu_web_last_pc.load(), static_cast<u32>(lr), static_cast<u32>(ctr), static_cast<u32>(gpr[2]), static_cast<u32>(gpr[12]));
		}
		const auto op = vm::_ptr<u32>(web_instruction_pc);
		const u32 opcode = *op;
		const auto fn = ppu_read(cia, opcode);
		fn(*this, {opcode}, op, &ppu_ret);
		if (!web_reported_zero_pc && cia == 0 && web_instruction_pc != 0)
		{
			web_reported_zero_pc = true;
			std::fprintf(stderr,
				"RPCS3 Web PPU reached zero: from=0x%08x op=0x%08x lr=0x%08llx ctr=0x%08llx r2=0x%08llx r12=0x%08llx\n",
				web_instruction_pc, static_cast<u32>(*op), lr, ctr, gpr[2], gpr[12]);
		}
		web_counters.interpreted_entry();
#else
		static const u32 native_trace_pc = []
		{
			const char* value = std::getenv("RPCS3_PPU_TRACE_PC");
			return value ? static_cast<u32>(std::strtoul(value, nullptr, 0)) : 0u;
		}();
		static const u32 native_trace_match = []
		{
			const char* value = std::getenv("RPCS3_PPU_TRACE_MATCH");
			return value ? static_cast<u32>(std::strtoul(value, nullptr, 0)) : 0u;
		}();
		static atomic_t<u32> native_trace_hits{0};
		if (native_trace_pc && native_trace_pc == cia && (!native_trace_match || static_cast<u32>(gpr[25]) == native_trace_match || static_cast<u32>(gpr[29]) == native_trace_match) && native_trace_hits.fetch_add(1) < 64)
		{
			const auto read32 = [](u64 addr) -> u32
			{
				return addr <= 0xffff'ffffull && vm::check_addr<4>(static_cast<u32>(addr))
					? static_cast<u32>(vm::read32(static_cast<u32>(addr))) : 0;
			};
			ppu_log.notice(
				"PPU trace: pc=0x%08x id=0x%08x lr=0x%08x ctr=0x%08x r0=0x%08x r1=0x%08x r2=0x%08x "
				"r3=0x%08x r4=0x%08x r5=0x%08x r6=0x%08x r7=0x%08x r8=0x%08x "
				"r9=0x%08x r10=0x%08x r11=0x%08x r12=0x%08x r22=0x%08x r23=0x%08x r24=0x%08x r25=0x%08x "
				"r26=0x%08x r27=0x%08x r28=0x%08x r29=0x%08x r30=0x%08x r31=0x%08x stack84=0x%08x "
				"mem29=0x%08x mem3_18=0x%08x mem3_104=0x%08x mem3_108=0x%08x mem3_110=0x%08x "
				"mem24_48=0x%08x mem24_5c=0x%08x mem24_60=0x%08x mem24_64=0x%08x mem25_18=0x%08x mem25_38=0x%08x",
				cia, id, lr, ctr, gpr[0], gpr[1], gpr[2], gpr[3], gpr[4], gpr[5], gpr[6], gpr[7], gpr[8],
				gpr[9], gpr[10], gpr[11], gpr[12], gpr[22], gpr[23], gpr[24],
				gpr[25], gpr[26], gpr[27], gpr[28], gpr[29], gpr[30], gpr[31],
				static_cast<u32>(vm::_ref<u32>(static_cast<u32>(gpr[1]) + 0x84)),
				read32(gpr[29]), read32(gpr[3] + 0x18), read32(gpr[3] + 0x104), read32(gpr[3] + 0x108), read32(gpr[3] + 0x110),
				read32(gpr[24] + 0x48), read32(gpr[24] + 0x5c), read32(gpr[24] + 0x60), read32(gpr[24] + 0x64),
				read32(gpr[25] + 0x18), read32(gpr[25] + 0x38));
		}
		const auto op = reinterpret_cast<be_t<u32>*>(mem_ + u64{cia});
		const auto cache = vm::g_exec_addr;
		const auto fn = reinterpret_cast<ppu_intrp_func*>(cache + u64{cia} * 2);
		fn->fn(*this, {*op}, op, state || native_trace_pc ? &ppu_ret : fn + 1);
#endif
	}
}

ppu_thread::~ppu_thread()
{
#ifdef RPCS3_WEB
	if (libnet_resolver_result)
		vm::dealloc(libnet_resolver_result, vm::main);
#endif
}

ppu_thread::ppu_thread(const ppu_thread_params& param, std::string_view name, u32 _prio, int detached)
	: cpu_thread(idm::last_id<ppu_thread>())
	, stack_size(param.stack_size)
	, stack_addr(param.stack_addr)
	, joiner(detached != 0 ? ppu_join_status::detached : ppu_join_status::joinable)
	, entry_func(param.entry)
	, start_time(get_guest_system_time())
	, is_interrupt_thread(detached < 0)
	, ppu_tname(make_single<std::string>(name))
{
	prio.raw().prio = _prio;

	memset(&hv_ctx, 0, sizeof(hv_ctx));

	gpr[1] = stack_addr + stack_size - ppu_stack_start_offset;

	gpr[13] = param.tls_addr;

	if (detached >= 0)
	{
		// Initialize thread args
		gpr[3] = param.arg0;
		gpr[4] = param.arg1;
	}

	optional_savestate_state = std::make_shared<utils::serial>();

	// Trigger the scheduler
	state += cpu_flag::suspend;

	// Acquire memory passive lock
	state += cpu_flag::memory;

	call_history.data.resize(g_cfg.core.ppu_call_history ? call_history_max_size : 1);
	syscall_history.data.resize(g_cfg.core.ppu_call_history ? syscall_history_max_size : 1);
	syscall_history.count_debug_arguments = static_cast<u32>(g_cfg.core.ppu_call_history ? std::size(syscall_history.data[0].args) : 0);

#ifdef ARCH_ARM64
	// Flush all cache lines after potentially writing executable code
	asm("ISB");
	asm("DSB ISH");
#endif
}

struct disable_precomp_t
{
	atomic_t<bool> disable = false;
};

void vdecEntry(ppu_thread& ppu, u32 vid);

bool ppu_thread::savable() const
{
	if (joiner == ppu_join_status::exited)
	{
		return false;
	}

	if (cia == g_fxo->get<ppu_function_manager>().func_addr(FIND_FUNC(vdecEntry)))
	{
		// Do not attempt to save the state of HLE VDEC threads
		return false;
	}

	return true;
}

void ppu_thread::serialize_common(utils::serial& ar)
{
	[[maybe_unused]] const s32 version = GET_OR_USE_SERIALIZATION_VERSION(ar.is_writing(), ppu);

	ar(gpr, fpr, cr, fpscr.bits, lr, ctr, vrsave, cia, xer, sat, nj, prio.raw().all);

	if (cia % 4 || (cia >> 28) >= 0xCu)
	{
		fmt::throw_exception("Failed to serialize PPU thread ID=0x%x (cia=0x%x, ar=%s)", this->id, cia, ar);
	}

	ar(optional_savestate_state, vr);

	if (!ar.is_writing())
	{
		if (optional_savestate_state->data.empty())
		{
			optional_savestate_state->clear();
		}

		optional_savestate_state->set_reading_state();
	}
}

struct save_lv2_tag
{
	atomic_t<bool> saved = false;
	atomic_t<bool> loaded = false;
};

ppu_thread::ppu_thread(utils::serial& ar)
	: cpu_thread(idm::last_id<ppu_thread>()) // last_id<>() is shown to constructor on serialization
	, stack_size(ar)
	, stack_addr(ar)
	, joiner(ar.pop<ppu_join_status>())
	, entry_func(std::bit_cast<ppu_func_opd_t>(ar.pop<u64>()))
	, is_interrupt_thread(ar)
{
	[[maybe_unused]] const s32 version = GET_SERIALIZATION_VERSION(ppu);

	struct init_pushed
	{
		bool pushed = false;
		atomic_t<u32> inited = false;
	};

	call_history.data.resize(g_cfg.core.ppu_call_history ? call_history_max_size : 1);
	syscall_history.data.resize(g_cfg.core.ppu_call_history ? syscall_history_max_size : 1);
	syscall_history.count_debug_arguments = static_cast<u32>(g_cfg.core.ppu_call_history ? std::size(syscall_history.data[0].args) : 0);

	if (version >= 2 && !g_fxo->get<save_lv2_tag>().loaded.exchange(true))
	{
		ar(lv2_obj::g_priority_order_tag);
	}

	if (version >= 3)
	{
		// Function and module for HLE function relocation
		// TODO: Use it
		ar.pop<std::string>();
		ar.pop<std::string>();
	}

	serialize_common(ar);

#ifdef RPCS3_WEB
	// The HLE return hook advances CIA before setting the return state, which
	// is transient and is not serialized. Re-enter the hook if a checkpoint
	// captured that boundary before fast_call consumed the return state.
	const u32 return_hook = g_fxo->get<ppu_function_manager>().func_addr(1, true);
	if (return_hook && cia == return_hook + sizeof(u32) && lr == return_hook)
	{
		cia = return_hook;
	}
#endif

	// Restore jm_mask
	jm_mask = nj ? 0x7F800000 : 0x7fff'ffff;

	auto queue_intr_entry = [&]()
	{
		if (is_interrupt_thread)
		{
			void ppu_interrupt_thread_entry(ppu_thread&, ppu_opcode_t, be_t<u32>*, struct ppu_intrp_func*);

			cmd_list
			({
				{ ppu_cmd::ptr_call, 0 },
				&ppu_interrupt_thread_entry
			});
		}
	};

	const u32 status = ar.pop<u32>();

	switch (status)
	{
	case PPU_THREAD_STATUS_IDLE:
	{
		stop_flag_removal_protection = true;
		break;
	}
	case PPU_THREAD_STATUS_RUNNABLE:
	case PPU_THREAD_STATUS_ONPROC:
	{
		if (version >= 2)
		{
			const u32 order = ar.pop<u32>();

			struct awake_pushed
			{
				bool pushed = false;
				shared_mutex dummy;
				std::map<u32, ppu_thread*> awake_ppus;
			};

			g_fxo->get<awake_pushed>().awake_ppus[order] = this;

			if (!std::exchange(g_fxo->get<awake_pushed>().pushed, true))
			{
				Emu.PostponeInitCode([this]()
				{
					u32 prev = umax;

					for (auto ppu : g_fxo->get<awake_pushed>().awake_ppus)
					{
						ensure(prev + 1 == ppu.first);
						prev = ppu.first;
						lv2_obj::awake(ppu.second);
					}

					g_fxo->get<awake_pushed>().awake_ppus.clear();
				});
			}
		}
		else
		{
			lv2_obj::awake(this);
		}

		[[fallthrough]];
	}
	case PPU_THREAD_STATUS_SLEEP:
	{
		if (std::exchange(g_fxo->get<init_pushed>().pushed, true))
		{
			cmd_list
			({
				{ppu_cmd::ptr_call, 0}, +[](ppu_thread&, ppu_opcode_t, be_t<u32>*, ppu_intrp_func*)
				{
					while (!Emu.IsStopped() && !g_fxo->get<init_pushed>().inited)
					{
						thread_ctrl::wait_on(g_fxo->get<init_pushed>().inited, 0);
					}
				}
			});
		}
		else
		{
			g_fxo->init<disable_precomp_t>();
			g_fxo->get<disable_precomp_t>().disable = true;

			cmd_push({ppu_cmd::initialize, 0});
			cmd_list
			({
				{ppu_cmd::ptr_call, 0}, +[](ppu_thread&, ppu_opcode_t, be_t<u32>*, ppu_intrp_func*)
				{
					auto& inited = g_fxo->get<init_pushed>().inited;
					inited = 1;
					inited.notify_all();
				}
			});
		}

		if (status == PPU_THREAD_STATUS_SLEEP)
		{
			cmd_list
			({
				{ppu_cmd::ptr_call, 0},

				+[](ppu_thread& ppu, ppu_opcode_t, be_t<u32>*, ppu_intrp_func*)
				{
#ifdef RPCS3_WEB
					// The subsequent fast_call owns the return hook. Running it here
					// advances CIA into the descriptor after the hook.
					if (ppu.cia == g_fxo->get<ppu_function_manager>().func_addr(1, true)) return;
#endif
					const auto instruction = vm::_ptr<u32>(ppu.cia);
					const u32 op = *instruction;
					ppu.loaded_from_savestate = true;
					ppu.prio.raw().preserve_bit = 1;
#ifdef RPCS3_WEB
					const auto* page = ppu_web_dispatch_page_fast(ppu.cia >> 16);
					if (const auto hook = page ? page->hook_raw((ppu.cia & 0xffff) / sizeof(u32)) : nullptr)
					{
						hook(ppu, {op}, instruction, &ppu_ret);
					}
					else if (op == ppu_instructions::SC(0))
					{
						ppu_execute_syscall(ppu, ppu.gpr[11]);
					}
					else if (g_web_strict_aot)
					{
						fmt::throw_exception("PPU AOT fail-closed: no restore hook at guest PC 0x%08x", ppu.cia);
					}
					else
#endif
					{
						g_fxo->get<ppu_interpreter_rt>().decode(op)(ppu, {op}, instruction, &ppu_ret);
					}
					ppu.prio.raw().preserve_bit = 0;

					ppu.optional_savestate_state->clear(); // Reset to writing state
					ppu.loaded_from_savestate = false;
				}
			});

			lv2_obj::set_future_sleep(this);
		}

		queue_intr_entry();
#ifdef RPCS3_WEB
		// An idle interrupt thread has already returned from its callback.
		// Its next command comes from the RSX or interrupt service. Replaying
		// the return hook as a thread entry puts it back to sleep on wakeup.
		if (is_interrupt_thread && return_hook && cia == return_hook && lr == return_hook)
		{
			break;
		}
#endif
		cmd_push({ppu_cmd::cia_call, 0});
		break;
	}
	case PPU_THREAD_STATUS_ZOMBIE:
	{
		state += cpu_flag::exit;
		break;
	}
	case PPU_THREAD_STATUS_STOP:
	{
		queue_intr_entry();
		break;
	}
	}

	// Trigger the scheduler
	state += cpu_flag::suspend;
	state += cpu_flag::memory;

	ppu_tname = make_single<std::string>(ar.pop<std::string>());

	ppu_log.notice("Loading PPU Thread [0x%x: %s]: cia=0x%x, state=%s, status=%s", id, *ppu_tname.load(), cia, +state, ppu_thread_status{status});
}

void ppu_thread::save(utils::serial& ar)
{
	// For debugging purposes, load this as soon as this function enters
	const bs_t<cpu_flag> state_flags = state;

	USING_SERIALIZATION_VERSION(ppu);

	const u64 entry = std::bit_cast<u64>(entry_func);

	ppu_join_status _joiner = joiner;
	if (_joiner >= ppu_join_status::max)
	{
		// Joining thread should recover this member properly
		_joiner = ppu_join_status::joinable;
	}

	ar(stack_size, stack_addr, _joiner, entry, is_interrupt_thread);

	const bool is_null = ar.m_file_handler && ar.m_file_handler->is_null();

	if (!is_null && !g_fxo->get<save_lv2_tag>().saved.exchange(true))
	{
		ar(lv2_obj::g_priority_order_tag);
	}

	if (current_module && current_module[0])
	{
		ar(std::string{current_module});
		ar(std::string{last_function});
	}
	else
	{
		ar(std::string{});
		ar(std::string{});
	}

	serialize_common(ar);

	auto [status, order] = lv2_obj::ppu_state(this, false);

	if (status == PPU_THREAD_STATUS_SLEEP && cpu_flag::again - state)
	{
		// Hack for sys_fs
		status = PPU_THREAD_STATUS_RUNNABLE;
	}

	ar(status);

	if (status == PPU_THREAD_STATUS_RUNNABLE || status == PPU_THREAD_STATUS_ONPROC)
	{
		ar(order);
	}

	ar(*ppu_tname.load());

	if (current_module && current_module[0])
	{
		ppu_log.notice("Saving PPU Thread [0x%x: %s]: cia=0x%x, state=%s, statu=%s (at function: %s)", id, *ppu_tname.load(), cia, state_flags, ppu_thread_status{status}, last_function);
	}
	else
	{
		ppu_log.notice("Saving PPU Thread [0x%x: %s]: cia=0x%x, state=%s, statu=%s", id, *ppu_tname.load(), cia, state_flags, ppu_thread_status{status});
	}
}

ppu_thread::thread_name_t::operator std::string() const
{
	std::string thread_name = fmt::format("PPU[0x%x]", _this->id);

	if (const std::string name = *_this->ppu_tname.load(); !name.empty())
	{
		fmt::append(thread_name, " %s", name);
	}

	return thread_name;
}

void ppu_thread::cmd_push(cmd64 cmd)
{
	// Reserve queue space
	const u32 pos = cmd_queue.push_begin();

	// Write single command
	cmd_queue[pos] = cmd;
}

void ppu_thread::cmd_list(std::initializer_list<cmd64> list)
{
	// Reserve queue space
	const u32 pos = cmd_queue.push_begin(static_cast<u32>(list.size()));

	// Write command tail in relaxed manner
	for (u32 i = 1; i < list.size(); i++)
	{
		cmd_queue[pos + i].raw() = list.begin()[i];
	}

	// Write command head after all
	cmd_queue[pos] = *list.begin();
}

void ppu_thread::cmd_pop(u32 count)
{
	// Get current position
	const u32 pos = cmd_queue.peek();

	// Clean command buffer for command tail
	for (u32 i = 1; i <= count; i++)
	{
		cmd_queue[pos + i].raw() = cmd64{};
	}

	// Free
	cmd_queue.pop_end(count + 1);
}

cmd64 ppu_thread::cmd_wait()
{
	while (true)
	{
		if (cmd64 result = cmd_queue[cmd_queue.peek()].exchange(cmd64{}))
		{
			return result;
		}

		if (is_stopped())
		{
			return {};
		}

		thread_ctrl::wait_on(cmd_notify, 0);
		cmd_notify = 0;
	}
}

be_t<u64>* ppu_thread::get_stack_arg(s32 i, u64 align)
{
	if (align != 1 && align != 2 && align != 4 && align != 8 && align != 16) fmt::throw_exception("Unsupported alignment: 0x%llx", align);
	return vm::_ptr<u64>(vm::cast((gpr[1] + 0x30 + 0x8 * (i - 1)) & (0 - align)));
}

void ppu_thread::fast_call(u32 addr, u64 rtoc, bool is_thread_entry)
{
	const auto old_cia = cia;
	const auto old_rtoc = gpr[2];
	const auto old_lr = lr;
	const auto old_func = current_function;
	const auto old_fmt = g_tls_log_prefix;
#ifdef RPCS3_WEB
	ppu_web_record_boundary(*this, ppu_web_boundary_kind::fast_call, old_cia, 0, addr, 0, 0, 0);
#endif

	interrupt_thread_executing = true;
	cia = addr;
	gpr[2] = rtoc;
	lr = g_fxo->get<ppu_function_manager>().func_addr(1, true); // HLE stop address
	current_function = nullptr;

	if (std::exchange(loaded_from_savestate, false))
	{
		lr = old_lr;
	}

	g_tls_log_prefix = []
	{
		const auto _this = static_cast<ppu_thread*>(get_current_cpu_thread());

		static thread_local shared_ptr<std::string> name_cache;

		if (!_this->ppu_tname.is_equal(name_cache)) [[unlikely]]
		{
			_this->ppu_tname.peek_op([&](const shared_ptr<std::string>& ptr)
			{
				if (ptr != name_cache)
				{
					name_cache = ptr;
				}
			});
		}

		const auto cia = _this->cia;

		if (_this->current_function && g_fxo->get<ppu_function_manager>().is_func(cia))
		{
			return fmt::format("PPU[0x%x] Thread (%s) [HLE:0x%08x, LR:0x%08x]", _this->id, *name_cache.get(), cia, _this->lr);
		}

		extern const char* get_prx_name_by_cia(u32 addr);

		if (auto name = get_prx_name_by_cia(cia))
		{
			return fmt::format("PPU[0x%x] Thread (%s) [%s: 0x%08x]", _this->id, *name_cache.get(), name, cia);
		}

		return fmt::format("PPU[0x%x] Thread (%s) [0x%08x]", _this->id, *name_cache.get(), cia);
	};

	auto at_ret = [&]()
	{
#ifdef RPCS3_WEB
		ppu_web_record_boundary(*this, ppu_web_boundary_kind::fast_return, old_cia, 0, addr, 0, old_cia, cia);
#endif
		if (old_cia)
		{
			if (state & cpu_flag::again)
			{
				ppu_log.error("HLE callstack savestate is not implemented!");
			}

			cia = old_cia;
			gpr[2] = old_rtoc;
			lr = old_lr;
		}
		else if (state & cpu_flag::ret && cia == g_fxo->get<ppu_function_manager>().func_addr(1, true) + 4 && is_thread_entry)
		{
			std::string ret;
			dump_all(ret);

			ppu_log.error("Returning from the thread entry function! (func=0x%x)", entry_func.addr);
			ppu_log.notice("Thread context: %s", ret);

			lv2_obj::sleep(*this);

			// For savestates
			state += cpu_flag::again;
			std::memcpy(syscall_args, &gpr[3], sizeof(syscall_args));
		}

		if (!old_cia && state & cpu_flag::again)
		{
			// Fixup argument registers and CIA for reloading
			std::memcpy(&gpr[3], syscall_args, sizeof(syscall_args));
			cia -= 4;
		}

		current_function = old_func;
		g_tls_log_prefix = old_fmt;
		state -= cpu_flag::ret;
	};

	exec_task();
	at_ret();
}

std::pair<vm::addr_t, u32> ppu_thread::stack_push(u32 size, u32 align_v)
{
	if (auto cpu = get_current_cpu_thread<ppu_thread>())
	{
		ppu_thread& context = static_cast<ppu_thread&>(*cpu);

		const u32 old_pos = vm::cast(context.gpr[1]);
		context.gpr[1] -= size; // room minimal possible size
		context.gpr[1] &= ~(u64{align_v} - 1); // fix stack alignment

		auto is_stack = [&](u64 addr)
		{
			return addr >= context.stack_addr && addr < context.stack_addr + context.stack_size;
		};

		// TODO: This check does not care about custom stack memory
		if (is_stack(old_pos) != is_stack(context.gpr[1]))
		{
			fmt::throw_exception("Stack overflow (size=0x%x, align=0x%x, SP=0x%llx, stack=*0x%x)", size, align_v, old_pos, context.stack_addr);
		}
		else
		{
			const u32 addr = static_cast<u32>(context.gpr[1]);
			std::memset(vm::base(addr), 0, size);
			return {vm::cast(addr), old_pos - addr};
		}
	}

	fmt::throw_exception("Invalid thread");
}

void ppu_thread::stack_pop_verbose(u32 addr, u32 size) noexcept
{
	if (auto cpu = get_current_cpu_thread<ppu_thread>())
	{
		ppu_thread& context = static_cast<ppu_thread&>(*cpu);

		if (context.gpr[1] != addr)
		{
			ppu_log.error("Stack inconsistency (addr=0x%x, SP=0x%llx, size=0x%x)", addr, context.gpr[1], size);
			return;
		}

		context.gpr[1] += size;
		return;
	}

	ppu_log.error("Invalid thread");
}

extern ppu_intrp_func_t ppu_get_syscall(u64 code);

void ppu_trap(ppu_thread& ppu, u64 addr)
{
	ensure((addr & (~u64{0xffff'ffff} | 0x3)) == 0);
	ppu.cia = static_cast<u32>(addr);

	u32 add = static_cast<u32>(g_cfg.core.stub_ppu_traps) * 4;

	// If stubbing is enabled, check current instruction and the following
	if (!add || !vm::check_addr(ppu.cia, vm::page_executable) || !vm::check_addr(ppu.cia + add, vm::page_executable))
	{
		fmt::throw_exception("PPU Trap! Sometimes tweaking the setting \"Stub PPU Traps\" can be a workaround to this crash.\nBest values depend on game code, if unsure try 1.");
	}

	ppu_log.error("PPU Trap: Stubbing %d instructions %s.", std::abs(static_cast<s32>(add) / 4), add >> 31 ? "backwards" : "forwards");
	ppu.cia += add; // Skip instructions, hope for valid code (interprter may be invoked temporarily)
}

static void ppu_error(ppu_thread& ppu, u64 addr, u32 /*op*/)
{
	ppu.cia = ::narrow<u32>(addr);
	ppu_recompiler_fallback(ppu);
}

static void ppu_check(ppu_thread& ppu, u64 addr)
{
	ppu.cia = ::narrow<u32>(addr);

	if (ppu.test_stopped())
	{
		return;
	}
}

static void ppu_trace(u64 addr)
{
	ppu_log.notice("Trace: 0x%llx", addr);
}

#if defined(LLVM_AVAILABLE) && !defined(RPCS3_WEB)
static const auto& ppu_native_publish_probe_settings()
{
	static const auto settings = []
	{
		struct probe_settings
		{
			u32 pc = 0;
			u32 reg = 0;
			u32 offset = 0;
			u32 ea = 0;
			u32 first_flip = 0;
		} result;
		if (const char* setting = std::getenv("RPCS3_NATIVE_PPU_PUBLISH_PROBE"))
		{
			unsigned pc = 0, reg = 0, offset = 0, ea = 0;
			char extra;
			if (std::sscanf(setting, "%x:%u:%x:%x%c", &pc, &reg, &offset, &ea, &extra) == 4 &&
				pc && ea && reg < 32 && (pc | offset | ea) % 4 == 0)
				result = {pc, reg, offset, ea, 0};
		}
		if (const char* setting = std::getenv("RPCS3_NATIVE_SPU_DMA_PROBE_START_FLIP"))
		{
			unsigned flip = 0;
			char extra;
			if (std::sscanf(setting, "%u%c", &flip, &extra) == 1)
				result.first_flip = flip;
		}
		return result;
	}();
	return settings;
}

u32 ppu_native_publish_probe_pc(u32& reg)
{
	const auto& probe = ppu_native_publish_probe_settings();
	reg = probe.reg;
	return probe.pc;
}

static void ppu_native_publish_probe(u32 base)
{
	const auto& probe = ppu_native_publish_probe_settings();
	const u32 address = base + probe.offset;
	if (address != probe.ea || (probe.first_flip && utils::frame_timing::position() < probe.first_flip))
		return;
	const auto observed_at = utils::frame_timing::now_us();
	spu_descriptor_sample sample;
	if (!spu_sample_descriptor(address, sample))
		return;
	static atomic_t<u32> samples{0};
	if (samples.fetch_add(1) < 1024)
	{
		const auto span = sample.fingerprint ? spu_descriptor_span_hex(sample.span) : std::string{};
		std::fprintf(stderr, "RPCS3 native PPU publish probe: pc=0x%08x ea=0x%08x monotonicUs=%.3f word=0x%08x fingerprint=%016llx span=%s\n",
			probe.pc, address, observed_at, sample.word, static_cast<unsigned long long>(sample.fingerprint), span.c_str());
	}
}
#endif

template <typename T>
static T ppu_load_acquire_reservation(ppu_thread& ppu, u32 addr, u32 source_pc = 0)
{
	perf_meter<"LARX"_u32> perf0;

	// Do not allow stores accessed from the same cache line to past reservation load
	atomic_fence_seq_cst();

	if (addr % sizeof(T))
	{
#ifdef RPCS3_WEB
		ppu_web_dump_last_blocks(ppu);
		PPUDisAsm disasm(cpu_disasm_mode::normal, vm::g_sudo_addr);
		for (const u32 center : {source_pc, static_cast<u32>(ppu.cia)})
		{
			const u32 begin = center > 0x20 ? center - 0x20 : center;
			std::fprintf(stderr, "RPCS3 Web PPU acquire code:");
			for (u32 pc = begin; pc <= center + 0x20; pc += 4)
			{
				if (vm::check_addr<4>(pc))
				{
					disasm.disasm(pc);
					std::fprintf(stderr, " [0x%08x: %s]", pc, disasm.last_opcode.c_str());
				}
			}
			std::fputc('\n', stderr);
		}
#endif
		fmt::throw_exception("PPU %s: Unaligned address: 0x%08x source=0x%08x cia=0x%08x lr=0x%08x ctr=0x%08x",
			sizeof(T) == 4 ? "LWARX" : "LDARX", addr, source_pc, ppu.cia, static_cast<u32>(ppu.lr), static_cast<u32>(ppu.ctr));
	}

	// Always load aligned 64-bit value
#ifdef RPCS3_WEB
	vm::web_set_thread_rsrv_page(addr);
#endif
	auto& data = vm::_ref<const atomic_be_t<u64>>(addr & -8);
	const u64 size_off = (sizeof(T) * 8) & 63;
	const u64 data_off = (addr & 7) * 8;

	ppu.raddr = addr;

	u32 addr_mask = -1;

#ifdef RPCS3_WEB
	// In Web PPU AOT blocks, ppu.cia is not updated before direct lwarx/ldarx calls, so scanning from
	// ppu.cia reads the block entry instead of the larx site and falsely triggers 128-byte writer_lock.
	ppu.use_full_rdata = false;
#else
	if (const s32 max = g_cfg.core.ppu_128_reservations_loop_max_length)
	{
		// If we use it in HLE it means we want the accurate version
		ppu.use_full_rdata = max < 0 || ppu.current_function || [&]()
		{
			const u32 cia = ppu.cia;

			if ((cia & 0xffff) >= 0x10000u - max * 4)
			{
				// Do not cross 64k boundary
				return false;
			}

			const auto inst = vm::_ptr<const nse_t<u32>>(cia);

			// Search for STWCX or STDCX nearby (LDARX-STWCX and LWARX-STDCX loops will use accurate 128-byte reservations)
			constexpr u32 store_cond = stx::se_storage<u32>::swap(sizeof(T) == 8 ? 0x7C00012D : 0x7C0001AD);
			constexpr u32 mask = stx::se_storage<u32>::swap(0xFC0007FF);

			const auto store_vec = v128::from32p(store_cond);
			const auto mask_vec = v128::from32p(mask);

			s32 i = 2;

			for (const s32 _max = max - 3; i < _max; i += 4)
			{
				const auto _inst = v128::loadu(inst + i) & mask_vec;

				if (!gv_testz(gv_eq32(_inst, store_vec)))
				{
					return false;
				}
			}

			for (; i < max; i++)
			{
				const u32 val = inst[i] & mask;

				if (val == store_cond)
				{
					return false;
				}
			}

			return true;
		}();

		if (ppu.use_full_rdata)
		{
			addr_mask = -128;
		}
	}
	else
	{
		ppu.use_full_rdata = false;
	}
#endif

#ifndef __EMSCRIPTEN__
	if (ppu_log.trace && (addr & addr_mask) == (ppu.last_faddr & addr_mask))
	{
		ppu_log.trace(u8"LARX after fail: addr=0x%x, faddr=0x%x, time=%u c", addr, ppu.last_faddr, (perf0.get() - ppu.last_ftsc));
	}

	if ((addr & addr_mask) == (ppu.last_faddr & addr_mask) && (perf0.get() - ppu.last_ftsc) < 600 && (vm::reservation_acquire(addr) & -128) == ppu.last_ftime)
#else
	if ((addr & addr_mask) == (ppu.last_faddr & addr_mask) && (vm::reservation_acquire(addr) & -128) == ppu.last_ftime)
#endif
	{
		be_t<u64> rdata;
		std::memcpy(&rdata, &ppu.rdata[addr & 0x78], 8);

		if (rdata == data.load())
		{
			ppu.rtime = ppu.last_ftime;
			ppu.raddr = ppu.last_faddr;
			ppu.last_ftime = 0;
			return static_cast<T>(rdata << data_off >> size_off);
		}

		ppu.last_fail++;
		ppu.last_faddr = 0;
	}
	else
	{
		// Silent failure
		ppu.last_faddr = 0;
	}

	const u32 res_cached = ppu.res_cached;

	if ((addr & -128) == (res_cached & -128))
	{
		// Reload "cached" reservation of previous succeeded conditional store
		// This seems like a hardware feature according to cellSpursAddUrgentCommand function
	}
	else
	{
		ppu.rtime = vm::reservation_acquire(addr) & -128;
	}

	be_t<u64> rdata;

	if (!ppu.use_full_rdata)
	{
		rdata = data.load();

		// Store only 64 bits of reservation data
		std::memcpy(&ppu.rdata[addr & 0x78], &rdata, 8);
	}
	else
	{
		mov_rdata(ppu.rdata, vm::_ref<spu_rdata_t>(addr & -128));
		atomic_fence_acquire();

		// Load relevant 64 bits of reservation data
		std::memcpy(&rdata, &ppu.rdata[addr & 0x78], 8);
	}

	return static_cast<T>(rdata << data_off >> size_off);
}

extern u32 ppu_lwarx(ppu_thread& ppu, u32 addr)
{
	return ppu_load_acquire_reservation<u32>(ppu, addr);
}

extern u64 ppu_ldarx(ppu_thread& ppu, u32 addr)
{
	return ppu_load_acquire_reservation<u64>(ppu, addr);
}

extern u32 ppu_lwarx_at(ppu_thread& ppu, u32 addr, u32 source_pc)
{
	return ppu_load_acquire_reservation<u32>(ppu, addr, source_pc);
}

extern u64 ppu_ldarx_at(ppu_thread& ppu, u32 addr, u32 source_pc)
{
	return ppu_load_acquire_reservation<u64>(ppu, addr, source_pc);
}

template <typename T>
static bool ppu_store_reservation(ppu_thread& ppu, u32 addr, u64 reg_value)
{
	perf_meter<"STCX"_u32> perf0;
#ifndef RPCS3_WEB
	struct note_store_t { u32 addr; ~note_store_t() { vm::note_write(addr, sizeof(T)); } } note_store{ addr };
#endif

	if (addr % sizeof(T))
	{
		fmt::throw_exception("PPU %s: Unaligned address: 0x%08x", sizeof(T) == 4 ? "STWCX" : "STDCX", addr);
	}

	// Notify breakpoint handler
	vm::write<void>(addr, T{0}, &ppu);

	auto& data = const_cast<atomic_be_t<u64>&>(vm::_ref<atomic_be_t<u64>>(addr & -8));
	auto& res = vm::reservation_acquire(addr);
	const u64 rtime = ppu.rtime;

	be_t<u64> old_data = 0;
	std::memcpy(&old_data, &ppu.rdata[addr & 0x78], sizeof(old_data));
	be_t<u64> new_data = old_data;

	if constexpr (sizeof(T) == sizeof(u32))
	{
		// Rebuild reg_value to be 32-bits of new data and 32-bits of old data
		const be_t<u32> reg32 = static_cast<u32>(reg_value);
		std::memcpy(reinterpret_cast<char*>(&new_data) + (addr & 4), &reg32, sizeof(u32));
	}
	else
	{
		new_data = reg_value;
	}

	// Test if store address is on the same aligned 8-bytes memory as load
	if (const u32 raddr = ppu.raddr; raddr / 8 != addr / 8)
	{
		// If not and it is on the same aligned 128-byte memory, proceed only if 128-byte reservations are enabled
		// In realhw the store address can be at any address of the 128-byte cache line
		if (raddr / 128 != addr / 128 || !ppu.use_full_rdata)
		{
			// Even when the reservation address does not match the target address must be valid
			if (!vm::check_addr(addr, vm::page_writable))
			{
				// Access violate
				data += 0;
			}

			ppu.raddr = 0;
			ppu.res_cached = 0;
			return false;
		}
	}

	if (old_data != data || rtime != (res & -128))
	{
		ppu.raddr = 0;
		ppu.res_cached = 0;
		return false;
	}

	if ([&]()
	{
		if (ppu.use_full_rdata) [[unlikely]]
		{
			auto [_oldd, _ok] = res.fetch_op([&](u64& r)
			{
				if ((r & -128) != rtime || (r & 127))
				{
					return false;
				}

				r += vm::rsrv_unique_lock;
				return true;
			});

			if (!_ok)
			{
				// Already locked or updated: give up
				return false;
			}

			// Align address: we do not need the lower 7 bits anymore
			addr &= -128;

			// Cache line data
			//auto& cline_data = vm::_ref<spu_rdata_t>(addr);

			data += 0;
			auto range_lock = vm::alloc_range_lock();
			bool success = false;
			{
				ppu.state += cpu_flag::wait; // for vm::writer_lock
				rsx::reservation_lock rsx_lock(addr, 128);

				auto& super_data = *vm::get_super_ptr<spu_rdata_t>(addr);
				success = [&]()
				{
					// Full lock (heavyweight)
					// TODO: vm::check_addr
					vm::writer_lock lock(addr, range_lock);

					if (cmp_rdata(ppu.rdata, super_data))
					{
						data.release(new_data);
						res += 64;
						return true;
					}

					res -= 64;
					return false;
				}();
			}
			vm::free_range_lock(range_lock);

			static_cast<void>(ppu.test_stopped());
			return success;
		}

		if (new_data == old_data)
		{
			ppu.last_faddr = 0;
			return res.compare_and_swap_test(rtime, rtime + 128);
		}

		// Aligned 8-byte reservations will be used here
		addr &= -8;

		const u64 lock_bits = vm::rsrv_unique_lock;

		auto [_oldd, _ok] = res.fetch_op([&](u64& r)
		{
			if ((r & -128) != rtime || (r & 127))
			{
				return false;
			}

			r += lock_bits;
			return true;
		});

		// Give up if reservation has been locked or updated
		if (!_ok)
		{
			ppu.last_faddr = 0;
			return false;
		}

		// Store previous value in old_data on failure
		if (data.compare_exchange(old_data, new_data))
		{
			res += 128 - lock_bits;
			return true;
		}

		const u64 old_rtime = res.fetch_sub(lock_bits);

		// TODO: disabled with this setting on, since it's dangerous to mix
		if (!g_cfg.core.ppu_128_reservations_loop_max_length)
		{
			// Store old_data on failure
			if (ppu.last_faddr == addr)
			{
				ppu.last_fail++;
			}

			ppu.last_faddr = addr;
			ppu.last_ftime = old_rtime & -128;
#ifndef __EMSCRIPTEN__
			ppu.last_ftsc = utils::get_tsc();
#endif
			std::memcpy(&ppu.rdata[addr & 0x78], &old_data, 8);
		}

		return false;
	}())
	{
#ifdef RPCS3_WEB
		vm::web_note_write_page(addr >> 12);
		if (vm::g_web_rsx_wait_raddr.load(std::memory_order_relaxed) == (addr & -128u)) [[unlikely]]
		{
			vm::web_notify_rsx_waiter();
		}
#endif
		extern atomic_t<u32> liblv2_begin, liblv2_end;
		const bool is_liblv2_or_null = (ppu.cia >= liblv2_begin && ppu.cia < liblv2_end);

		u32 notify = ppu.res_notify;

		if (!is_liblv2_or_null)
		{
			// Try to postpone notification to when PPU is asleep or join notifications on the same address
			// This also optimizes a mutex - won't notify after lock is aqcuired (prolonging the critical section duration), only notifies on unlock
			const u32 count = vm::reservation_notifier_count(addr, rtime);

			switch (count)
			{
			case 0:
			{
				// Nothing to do
				break;
			}
			case 1:
			{
				// Postpone notifications if there is no pending one OR if there is likely a complex operation on reservation going on
				// Which consists of multiple used addresses
				if (ppu.res_notify_postpone_streak <= 4)
				{
					if (!notify || ((notify & -128) == (addr & -128) && new_data != old_data))
					{
						ppu.res_notify = addr;
						ppu.res_notify_time = rtime;
						ppu.res_notify_postpone_streak++;
						notify = 0;
						break;
					}
				}

				// Notify both
				[[fallthrough]];
			}
			default:
			{
				if (cpu_flag::wait - ppu.state)
				{
					ppu.state += cpu_flag::wait;
				}

				vm::reservation_notifier_notify(addr, rtime);
				break;
			}
			}
		}

		if (notify)
		{
			if (auto waiter = vm::reservation_notifier_notify(notify, ppu.res_notify_time, true))
			{
				ppu.state += cpu_flag::wait;
				waiter->notify_all();
			}

			ppu.res_notify = 0;
			ppu.res_notify_postpone_streak = 0;
		}

		static_cast<void>(ppu.test_stopped());

		if (addr == ppu.last_faddr)
		{
			ppu.last_succ++;
		}

		ppu.last_faddr = 0;
		ppu.res_cached = ppu.raddr;
		ppu.raddr = 0;
		return true;
	}

	const u32 notify = ppu.res_notify;

	// Do not risk postponing too much (because this is probably an indefinite loop)
	// And on failure it has some time to do something else
	if (notify && ((addr ^ notify) & -128))
	{
		if (auto waiter = vm::reservation_notifier_notify(notify, ppu.res_notify_time, true))
		{
			ppu.state += cpu_flag::wait;
			waiter->notify_all();
			static_cast<void>(ppu.test_stopped());
		}

		ppu.res_notify = 0;
		ppu.res_notify_postpone_streak = 0;
	}

	ppu.raddr = 0;
	ppu.res_cached = 0;
	return false;
}

extern bool ppu_stwcx(ppu_thread& ppu, u32 addr, u32 reg_value)
{
	return ppu_store_reservation<u32>(ppu, addr, reg_value);
}

extern bool ppu_stdcx(ppu_thread& ppu, u32 addr, u64 reg_value)
{
	return ppu_store_reservation<u64>(ppu, addr, reg_value);
}

struct jit_core_allocator
{
	const s16 thread_count = g_cfg.core.llvm_threads ? std::min<s32>(g_cfg.core.llvm_threads, limit()) : limit();

	// Initialize global semaphore with the max number of threads
	::semaphore<0x7fff> sem{std::max<s16>(thread_count, 1)};

	static s16 limit()
	{
		return static_cast<s16>(std::min<s32>(0x7fff, utils::get_thread_count()));
	}
};

#ifdef LLVM_AVAILABLE
namespace
{
	// Compiled PPU module info
	struct jit_module
	{
		std::vector<void(*)(u8*, u64)> symbol_resolvers;
		std::vector<std::shared_ptr<jit_compiler>> pjit;
		bool init = false;
	};

	struct jit_module_manager
	{
		struct bucket_t
		{
			shared_mutex mutex;
			std::unordered_map<std::string, jit_module> map;
		};

		std::array<bucket_t, 256> buckets;

		bucket_t& get_bucket(std::string_view sv)
		{
			const std::string& cache_path = fs::get_cache_dir();
	
			if (sv.starts_with(cache_path))
			{
				sv = sv.substr(cache_path.size());
			}

			const usz hash = rpcs3::hash_array(sv.data(), sv.size());

			usz final_index = 0;

			for  (usz i = 0; i < sizeof(hash); i++)
			{
				final_index ^= (hash >> (i * 8)) % 256;
			}

			final_index ^= sv.size();
			return buckets[final_index % std::size(buckets)];
		}

		jit_module& get(const std::string& name)
		{
			bucket_t& bucket = get_bucket(name);
			std::lock_guard lock(bucket.mutex);
			return bucket.map.emplace(name, jit_module{}).first->second;
		}

		void remove(const std::string& name) noexcept
		{
			bucket_t& bucket = get_bucket(name);

			jit_module to_destroy{};

			std::lock_guard lock(bucket.mutex);
			const auto found = bucket.map.find(name);

			if (found == bucket.map.end()) [[unlikely]]
			{
				ppu_log.error("Failed to remove module %s", name);

				for (auto& buck : buckets)
				{
					for (auto& mod : buck.map)
					{
						ppu_log.notice("But there is module %s", mod.first);
					}
				}

				return;
			}

			to_destroy.pjit = std::move(found->second.pjit);
			to_destroy.symbol_resolvers = std::move(found->second.symbol_resolvers);

			bucket.map.erase(found);
		}

		jit_module_manager& operator=(thread_state s) noexcept
		{
			if (s == thread_state::destroying_context)
			{
				for (auto& buck : buckets)
				{
					for (auto& mod : buck.map)
					{
						for (auto& jit : mod.second.pjit)
						{
							*jit = s;
						}
					}
				}
			}

			return *this;
		}
	};
}
#endif

namespace
{
	// Read-only file view starting with specified offset (for MSELF)
	struct file_view : fs::file_base
	{
		const fs::file m_storage;
		const fs::file& m_file;
		const u64 m_off;
		const u64 m_max_size;
		u64 m_pos;

		explicit file_view(const fs::file& _file, u64 offset, u64 max_size) noexcept
			: m_storage(fs::file())
			, m_file(_file)
			, m_off(offset)
			, m_max_size(max_size)
			, m_pos(0)
		{
		}

		explicit file_view(fs::file&& _file, u64 offset, u64 max_size) noexcept
			: m_storage(std::move(_file))
			, m_file(m_storage)
			, m_off(offset)
			, m_max_size(max_size)
			, m_pos(0)
		{
		}

		~file_view() override
		{
		}

		fs::stat_t get_stat() override
		{
			fs::stat_t stat = m_file.get_stat();
			stat.size = std::min<u64>(utils::sub_saturate<u64>(stat.size, m_off), m_max_size);
			stat.is_writable = false;
			return stat;
		}

		bool trunc(u64) override
		{
			return false;
		}

		u64 read(void* buffer, u64 size) override
		{
			const u64 result = file_view::read_at(m_pos, buffer, size);
			m_pos += result;
			return result;
		}

		u64 read_at(u64 offset, void* buffer, u64 size) override
		{
			return m_file.read_at(offset + m_off, buffer, std::min<u64>(size, utils::sub_saturate<u64>(m_max_size, offset)));
		}

		u64 write(const void*, u64) override
		{
			return 0;
		}

		u64 seek(s64 offset, fs::seek_mode whence) override
		{
			const s64 new_pos =
				whence == fs::seek_set ? offset :
				whence == fs::seek_cur ? offset + m_pos :
				whence == fs::seek_end ? offset + size() : -1;

			if (new_pos < 0)
			{
				fs::g_tls_error = fs::error::inval;
				return -1;
			}

			m_pos = new_pos;
			return m_pos;
		}

		u64 size() override
		{
			return std::min<u64>(utils::sub_saturate<u64>(m_file.size(), m_off), m_max_size);
		}
	};
}

extern fs::file make_file_view(const fs::file& _file, u64 offset, u64 max_size = umax)
{
	fs::file file;
	file.reset(std::make_unique<file_view>(_file, offset, max_size));
	return file;
}

extern fs::file make_file_view(fs::file&& _file, u64 offset, u64 max_size = umax)
{
	fs::file file;
	file.reset(std::make_unique<file_view>(std::move(_file), offset, max_size));
	return file;
}

extern void ppu_finalize(const ppu_module<lv2_obj>& info, bool force_mem_release)
{
	if (info.segs.empty())
	{
		// HLEd modules
		return;
	}

	if (!force_mem_release && info.name.empty())
	{
		// Don't remove main module from memory
		return;
	}

	if (!force_mem_release && Emu.GetCat() == "1P")
	{
		return;
	}

	const bool may_be_elf = fmt::to_lower(info.path.substr(std::max<usz>(info.path.size(), 3) - 3)) != "prx";

	const std::string dev_flash = vfs::get("/dev_flash/");

	if (!may_be_elf)
	{
		if (!force_mem_release && info.path.starts_with(dev_flash + "sys/external/"))
		{
			// Don't remove dev_flash prx from memory
			return;
		}
	}

	if (g_cfg.core.ppu_decoder != ppu_decoder_type::llvm)
	{
		return;
	}

	// Get cache path for this executable
	std::string cache_path = rpcs3::utils::get_cache_dir(info.path);

	// Add PPU hash and filename
	fmt::append(cache_path, "ppu-%s-%s/", fmt::base57(info.sha1), info.path.substr(info.path.find_last_of('/') + 1));

#ifdef LLVM_AVAILABLE
	g_fxo->get<jit_module_manager>().remove(cache_path + "_" + std::to_string(std::bit_cast<usz>(info.segs[0].ptr)));
#endif
}

extern void ppu_precompile(std::vector<std::string>& dir_queue, std::vector<ppu_module<lv2_obj>*>* loaded_modules, bool is_fast_compilation)
{
	if (g_cfg.core.ppu_decoder != ppu_decoder_type::llvm)
	{
		return;
	}

	if (auto dis = g_fxo->try_get<disable_precomp_t>(); dis && dis->disable)
	{
		return;
	}

	std::optional<scoped_progress_dialog> progress_dialog(std::in_place, get_localized_string(localized_string_id::PROGRESS_DIALOG_SCANNING_PPU_EXECUTABLE));

	// Make sure we only have one '/' at the end and remove duplicates.
	for (std::string& dir : dir_queue)
	{
		while (dir.back() == '/' || dir.back() == '\\')
			dir.pop_back();
		dir += '/';
	}

	std::sort(dir_queue.begin(), dir_queue.end());
	dir_queue.erase(std::unique(dir_queue.begin(), dir_queue.end()), dir_queue.end());

	const std::string firmware_sprx_path = vfs::get("/dev_flash/sys/external/");

	struct file_info
	{
		std::string path;
		u64 offset;
		u64 file_size;

		file_info() noexcept = default;

		file_info(std::string _path, u64 offs, u64 size) noexcept
			: path(std::move(_path))
			, offset(offs)
			, file_size(size)
		{
		}
	};

	std::vector<file_info> file_queue;
	file_queue.reserve(2000);

	// Find all .sprx files recursively
	for (usz i = 0; i < dir_queue.size(); i++)
	{
		if (Emu.IsStopped())
		{
			file_queue.clear();
			break;
		}

		ppu_log.notice("Scanning directory: %s", dir_queue[i]);

		for (auto&& entry : fs::dir(dir_queue[i]))
		{
			if (Emu.IsStopped())
			{
				file_queue.clear();
				break;
			}

			if (entry.is_directory)
			{
				if (entry.name != "." && entry.name != "..")
				{
					dir_queue.emplace_back(dir_queue[i] + entry.name + '/');
				}

				continue;
			}

			// SCE header size
			if (entry.size <= 0x20)
			{
				continue;
			}

			std::string upper = fmt::to_upper(entry.name);

			// Skip already loaded modules or HLEd ones
			auto is_ignored = [&](s64 /*offset*/) -> bool
			{
				if (dir_queue[i] != firmware_sprx_path)
				{
					return false;
				}

				if (loaded_modules)
				{
					if (std::any_of(loaded_modules->begin(), loaded_modules->end(), [&](ppu_module<lv2_obj>* obj)
					{
						return obj->name == entry.name;
					}))
					{
						return true;
					}
				}

				if (g_cfg.core.libraries_control.get_set().count(entry.name + ":lle"))
				{
					// Force LLE
					return false;
				}
				else if (g_cfg.core.libraries_control.get_set().count(entry.name + ":hle"))
				{
					// Force HLE
					return true;
				}

				extern const std::map<std::string_view, int> g_prx_list;

				// Use list
				return g_prx_list.count(entry.name) && ::at32(g_prx_list, entry.name) != 0;
			};

			// Check PRX filename
			if (upper.ends_with(".PRX") || (upper.ends_with(".SPRX") && entry.name != "libfs_utility_init.sprx"sv))
			{
				if (is_ignored(0))
				{
					continue;
				}

				// Get full path
				file_queue.emplace_back(dir_queue[i] + entry.name, 0, entry.size);
				continue;
			}

			// Check ELF filename
			if ((upper.ends_with(".ELF") || upper.ends_with(".SELF")) && Emu.GetBoot() != dir_queue[i] + entry.name)
			{
				// Get full path
				file_queue.emplace_back(dir_queue[i] + entry.name, 0, entry.size);
				continue;
			}

			// Check .mself filename
			if (upper.ends_with(".MSELF"))
			{
				if (fs::file mself{dir_queue[i] + entry.name})
				{
					mself_header hdr{};

					if (mself.read(hdr) && hdr.get_count(mself.size()))
					{
						std::set<u64> offs;

						for (u32 j = 0; j < hdr.count; j++)
						{
							mself_record rec{};

							if (mself.read(rec) && rec.get_pos(mself.size()))
							{
								if (rec.size <= 0x20)
								{
									continue;
								}

								if (!offs.emplace(rec.off).second)
								{
									// Duplicate
									continue;
								}

								// Read characters safely
								std::string name(sizeof(rec.name), '\0');

								std::memcpy(name.data(), rec.name, name.size());
								name = std::string(name.c_str());

								upper = fmt::to_upper(name);

								if (upper.find(".SPRX") != umax || upper.find(".PRX") != umax)
								{
									// .sprx inside .mself found
									file_queue.emplace_back(dir_queue[i] + entry.name, rec.off, rec.size);
									continue;
								}

								if (upper.find(".SELF") != umax || upper.find(".ELF") != umax)
								{
									// .self inside .mself found
									file_queue.emplace_back(dir_queue[i] + entry.name, rec.off, rec.size);
									continue;
								}
							}
							else
							{
								ppu_log.error("MSELF file is possibly truncated");
								break;
							}
						}
					}
				}
			}
		}
	}

	g_progr_ftotal += ::size32(file_queue);

	u64 total_files_size = 0;

	for (const file_info& info : file_queue)
	{
		total_files_size += info.file_size;
	}

	g_progr_ftotal_bits += total_files_size;

	*progress_dialog = get_localized_string(localized_string_id::PROGRESS_DIALOG_COMPILING_PPU_MODULES);

	atomic_t<usz> fnext = 0;

	lf_queue<file_info> possible_exec_file_paths;

	// Allow to allocate 2000 times the size of each file for the use of LLVM
	// This works very nicely with Metal Gear Solid 4 for example:
	// 2 7MB overlay files -> 14GB
	// The growth in memory requirements of LLVM is not linear with file size of course
	// But these estimates should hopefully protect RPCS3 in the coming years
	// Especially when thread count is on the rise with each CPU generation
	atomic_t<u32> file_size_limit = static_cast<u32>(std::clamp<u64>(utils::aligned_div<u64>(utils::get_total_memory(), 2000), 65536, u32{umax}));

	const u32 software_thread_limit = std::min<u32>(g_cfg.core.llvm_threads ? g_cfg.core.llvm_threads : u32{umax}, ::size32(file_queue));
	const u32 cpu_thread_limit = utils::get_thread_count() > 8u ? std::max<u32>(utils::get_thread_count(), 2) - 1 : utils::get_thread_count(); // One LLVM thread less

	std::vector<u128> decrypt_klics;

	if (loaded_modules)
	{
		for (auto mod : *loaded_modules)
		{
			for (const auto& [stub, data_vec] : mod->stub_addr_to_constant_state_of_registers)
			{
				if (decrypt_klics.size() >= 4u)
				{
					break;
				}

				for (const auto& [reg_mask, constant_value] : data_vec)
				{
					if (decrypt_klics.size() >= 4u)
					{
						break;
					}

					if (constant_value > u32{umax})
					{
						continue;
					}

					// R3 - first argument
					if (reg_mask.mask & (1u << 3))
					{
						// Sizeof KLIC
						if (auto klic_ptr = mod->get_ptr<const u8>(static_cast<u32>(constant_value), 16))
						{
							// Try to read from that address
							if (const u128 klic_value = read_from_ptr_unsafe<u128>(klic_ptr))
							{
								if (!std::count_if(decrypt_klics.begin(), decrypt_klics.end(), FN(std::memcmp(&x, &klic_value, 16) == 0)))
								{
									decrypt_klics.emplace_back(klic_value);
								}
							}
						}
					}
				}
			}
		}
	}

	named_thread_group workers("SPRX Worker ", std::min<u32>(software_thread_limit, cpu_thread_limit), [&]
	{
		jit_write_guard jit_guard;

		// Set low priority
		thread_ctrl::scoped_priority low_prio(-1);
		u32 inc_fdone = 1;
		u32 restore_mem = 0;

		for (usz func_i = fnext++; func_i < file_queue.size(); func_i = fnext++, g_progr_fdone += std::exchange(inc_fdone, 1))
		{
			if (Emu.IsStopped())
			{
				continue;
			}

			if (restore_mem)
			{
				if (!file_size_limit.fetch_add(restore_mem))
				{
					file_size_limit.notify_all();
				}

				restore_mem = 0;
			}

			auto& [path, offset, file_size] = file_queue[func_i];

			ppu_log.notice("Trying to load: %s", path);

			// Load MSELF, SPRX or SELF
			fs::file src{path};

			if (!src)
			{
				ppu_log.error("Failed to open '%s' (%s)", path, fs::g_tls_error);
				continue;
			}

			if (u64 off = offset)
			{
				// Adjust offset for MSELF
				src = make_file_view(std::move(src), offset, file_size);

				// Adjust path for MSELF too
				fmt::append(path, "_x%x", off);
			}

			for (usz i = 0;; i++)
			{
				if (i > decrypt_klics.size())
				{
					src.close();
					break;
				}

				// Some files may fail to decrypt due to the lack of klic
				u128 key = i == decrypt_klics.size() ? u128{} : decrypt_klics[i];

				if (auto result = decrypt_self(src, i == decrypt_klics.size() ? nullptr : reinterpret_cast<const u8*>(&key)))
				{
					src = std::move(result);
					break;
				}
			}

			if (!src && !Emu.klic.empty() && src.open(path))
			{
				src = decrypt_self(src, reinterpret_cast<u8*>(&Emu.klic[0]));

				if (src)
				{
					ppu_log.error("Possible missed KLIC for precompilation of '%s', please report to developers.", path);

					// Ignore executables larger than 500KB to prevent a long pause on exitspawn
					if (src.size() >= 500000)
					{
						g_progr_ftotal_bits -= file_size;

						continue;
					}
				}
			}

			if (!src)
			{
				ppu_log.notice("Failed to decrypt '%s'", path);

				g_progr_ftotal_bits -= file_size;

				continue;
			}

			auto wait_for_memory = [&]() -> bool
			{
				// Try not to process too many files at once because it seems to reduce performance and cause RAM shortages
				// Concurrently compiling more OVL or huge PRX files does not have much theoretical benefit
				while (!file_size_limit.fetch_op([&](u32& value)
				{
					if (value)
					{
						// Allow at least one file, make 0 the "memory unavailable" sign value for atomic waiting efficiency
						const u32 new_val = static_cast<u32>(utils::sub_saturate<u64>(value, file_size));
						restore_mem = value - new_val;
						value = new_val;
						return true;
					}

					// Resort to waiting
					restore_mem = 0;
					return false;
				}).second)
				{
					// Wait until not 0
					file_size_limit.wait(0);
				}

				if (Emu.IsStopped())
				{
					return false;
				}

				return true;
			};

			elf_error prx_err{}, ovl_err{};

			if (ppu_prx_object obj = src; (prx_err = obj, obj == elf_error::ok))
			{
				if (!wait_for_memory())
				{
					// Emulation stopped
					continue;
				}

				if (auto prx = ppu_load_prx(obj, true, path, offset))
				{
					obj.clear(), src.close(); // Clear decrypted file and elf object memory
					ppu_initialize(*prx, false, file_size);
					ppu_finalize(*prx, true);
					continue;
				}

				// Log error
				prx_err = elf_error::header_type;
			}

			if (ppu_exec_object obj = src; (ovl_err = obj, obj == elf_error::ok))
			{
				while (ovl_err == elf_error::ok)
				{
					if (Emu.IsStopped())
					{
						break;
					}

					const auto [ovlm, error] = ppu_load_overlay(obj, true, path, offset);

					if (error)
					{
						if (error == CELL_CANCEL + 0u)
						{
							// Emulation stopped
							break;
						}

						// Abort
						ovl_err = elf_error::header_type;
						break;
					}

					if (is_fast_compilation)
					{
						// Skip overlays in fast mode
						break;
					}

					if (!wait_for_memory())
					{
						// Emulation stopped
						break;
					}

					// Participate in thread execution limitation (takes a long time)
					if (std::lock_guard lock(g_fxo->get<jit_core_allocator>().sem); !ovlm->analyse(0, ovlm->entry, ovlm->seg0_code_end, ovlm->applied_patches, std::vector<u32>{}, []()
					{
						return Emu.IsStopped();
					}))
					{
						// Emulation stopped
						break;
					}

					obj.clear(), src.close(); // Clear decrypted file and elf object memory
					ppu_initialize(*ovlm, false, file_size);
					ppu_finalize(*ovlm, true);
					break;
				}

				if (ovl_err == elf_error::ok)
				{
					continue;
				}
			}

			ppu_log.notice("Failed to precompile '%s' (prx: %s, ovl: %s): Attempting compilation as executable file", path, prx_err, ovl_err);
			possible_exec_file_paths.push(path, offset, file_size);
			inc_fdone = 0;
		}

		if (restore_mem)
		{
			if (!file_size_limit.fetch_add(restore_mem))
			{
				file_size_limit.notify_all();
			}
		}
	});

	// Join every thread
	workers.join();

	named_thread exec_worker("PPU Exec Worker", [&]
	{
		if (!possible_exec_file_paths)
		{
			return;
		}

		// Set low priority
		thread_ctrl::scoped_priority low_prio(-1);

		auto slice = possible_exec_file_paths.pop_all();

		auto main_module = std::move(g_fxo->get<main_ppu_module<lv2_obj>>());

		for (; slice; slice.pop_front(), g_progr_fdone++)
		{
			if (Emu.IsStopped())
			{
				continue;
			}

			const auto& [path, _, file_size] = *slice;

			ppu_log.notice("Trying to load as executable: %s", path);

			// Load SELF
			fs::file src{path};

			if (!src)
			{
				ppu_log.error("Failed to open '%s' (%s)", path, fs::g_tls_error);
				continue;
			}

			for (usz i = 0;; i++)
			{
				if (i > decrypt_klics.size())
				{
					src.close();
					break;
				}

				// Some files may fail to decrypt due to the lack of klic
				u128 key = i == decrypt_klics.size() ? u128{} : decrypt_klics[i];

				if (auto result = decrypt_self(src, i == decrypt_klics.size() ? nullptr : reinterpret_cast<const u8*>(&key)))
				{
					src = std::move(result);
					break;
				}
			}

			if (!src && !Emu.klic.empty() && src.open(path))
			{
				src = decrypt_self(src, reinterpret_cast<u8*>(&Emu.klic[0]));

				if (src)
				{
					ppu_log.error("Possible missed KLIC for precompilation of '%s', please report to developers.", path);
				}
			}

			if (!src)
			{
				ppu_log.notice("Failed to decrypt '%s'", path);

				g_progr_ftotal_bits -= file_size;

				continue;
			}

			elf_error exec_err{};

			if (ppu_exec_object obj = src; (exec_err = obj, obj == elf_error::ok))
			{
				while (exec_err == elf_error::ok)
				{
					main_ppu_module<lv2_obj>& _main = g_fxo->get<main_ppu_module<lv2_obj>>();
					_main = {};

					auto current_cache = std::move(g_fxo->get<spu_cache>());

					if (!ppu_load_exec(obj, true, path))
					{
						// Abort
						exec_err = elf_error::header_type;
						break;
					}

					if (std::memcmp(main_module.sha1, _main.sha1, sizeof(_main.sha1)) == 0)
					{
						g_fxo->get<spu_cache>() = std::move(current_cache);
						break;
					}

					if (!_main.analyse(0, _main.elf_entry, _main.seg0_code_end, _main.applied_patches, std::vector<u32>{}, [](){ return Emu.IsStopped(); }))
					{
						g_fxo->get<spu_cache>() = std::move(current_cache);
						break;
					}

					obj.clear(), src.close(); // Clear decrypted file and elf object memory

					_main.name = ' '; // Make ppu_finalize work
					Emu.ConfigurePPUCache();
					ppu_initialize(_main, false, file_size);
#if !defined(RPCS3_WEB_INTERPRETER_ONLY) && !(defined(RPCS3_WEB) && defined(RPCS3_PORTABLE_SPU_INTERPRETER))
					spu_cache::initialize(false);
#endif
					ppu_finalize(_main, true);
					_main = {};
					g_fxo->get<spu_cache>() = std::move(current_cache);
					break;
				}

				if (exec_err == elf_error::ok)
				{
					continue;
				}
			}

			ppu_log.notice("Failed to precompile '%s' as executable (%s)", path, exec_err);
		}

		g_fxo->get<main_ppu_module<lv2_obj>>() = std::move(main_module);
		g_fxo->get<spu_cache>().collect_funcs_to_precompile = true;
		Emu.ConfigurePPUCache();
	});

	exec_worker();
}

extern void ppu_initialize()
{
	if (!g_fxo->is_init<main_ppu_module<lv2_obj>>())
	{
		return;
	}

	if (Emu.IsStopped())
	{
		return;
	}

	auto& _main = g_fxo->get<main_ppu_module<lv2_obj>>();

	std::optional<scoped_progress_dialog> progress_dialog(std::in_place, get_localized_string(localized_string_id::PROGRESS_DIALOG_ANALYZING_PPU_EXECUTABLE));

	// Analyse executable. The analyser remains the semantic source for both
	// whole-module AOT bundles and the fail-closed synchronous fallback, so a
	// precompiled bundle must not suppress this pass.
#if defined(RPCS3_WEB_INTERPRETER_ONLY)
	if (!_main.analyse(0, _main.elf_entry, _main.seg0_code_end, _main.applied_patches, std::vector<u32>{}, [](){ return Emu.IsStopped(); }))
	{
		return;
	}

	// Validate analyser results (not required)
	_main.validate(0);
#else
	if (!_main.analyse(0, _main.elf_entry, _main.seg0_code_end, _main.applied_patches, std::vector<u32>{}, [](){ return Emu.IsStopped(); }))
	{
		return;
	}

	// Validate analyser results (not required)
	_main.validate(0);
#endif

	*progress_dialog = get_localized_string(localized_string_id::PROGRESS_DIALOG_SCANNING_PPU_MODULES);

	bool compile_main = false;

	// Check main module cache
	if (!_main.segs.empty())
	{
		compile_main = ppu_initialize(_main, true);
	}

	std::vector<ppu_module<lv2_obj>*> module_list;
	module_list.emplace_back(&g_fxo->get<main_ppu_module<lv2_obj>>());

	const std::string firmware_sprx_path = vfs::get("/dev_flash/sys/external/");

	// If empty we have no indication for firmware cache state, check everything
	bool compile_fw = !Emu.IsVsh();

	idm::select<lv2_obj, lv2_prx>([&](u32, lv2_prx& _module)
	{
#if defined(RPCS3_WEB_INTERPRETER_ONLY)
		if (_module.get_funcs().empty() && !(ppu_web_auto_recomp_enabled() && !_module.segs.empty()))
#else
		if (_module.get_funcs().empty())
#endif
		{
			return;
		}

		if (_module.path.starts_with(firmware_sprx_path))
		{
			// Postpone testing
			compile_fw = false;
		}

		module_list.emplace_back(&_module);
	});

	idm::select<lv2_obj, lv2_overlay>([&](u32, lv2_overlay& _module)
	{
		module_list.emplace_back(&_module);
	});

	// Check preloaded libraries cache
	if (!compile_fw)
	{
		for (auto ptr : module_list)
		{
			if (ptr->path.starts_with(firmware_sprx_path))
			{
				compile_fw |= ppu_initialize(*ptr, true);

				// Fixup for compatibility with old savestates
				if (Emu.DeserialManager() && ptr->name == "liblv2.sprx")
				{
					static_cast<lv2_prx*>(ptr)->state = PRX_STATE_STARTED;
					static_cast<lv2_prx*>(ptr)->load_exports();
				}
			}
		}
	}

	std::vector<std::string> dir_queue;

	const std::string mount_point = vfs::get("/dev_flash/");

	bool dev_flash_located = !Emu.GetCat().ends_with('P') && Emu.IsPathInsideDir(Emu.GetBoot(), mount_point) && g_cfg.core.llvm_precompilation;

	if (compile_fw || dev_flash_located)
	{
		if (dev_flash_located)
		{
			const std::string eseibrd = mount_point + "/vsh/module/eseibrd.sprx";

			if (auto prx = ppu_load_prx(ppu_prx_object{decrypt_self(fs::file{eseibrd})}, true, eseibrd, 0))
			{
				// Check if cache exists for this infinitesimally small prx
				dev_flash_located = ppu_initialize(*prx, true);
			}
		}

		const std::string firmware_sprx_path = vfs::get(dev_flash_located ? "/dev_flash/"sv : "/dev_flash/sys/external/"sv);
		dir_queue.emplace_back(firmware_sprx_path);
	}

	// Avoid compilation if main's cache exists or it is a standalone SELF with no PARAM.SFO
	if (compile_main && g_cfg.core.llvm_precompilation && !Emu.GetTitleID().empty() && !Emu.IsChildProcess())
	{
		// Try to add all related directories
		const std::set<std::string> dirs = Emu.GetGameDirs();
		dir_queue.insert(std::end(dir_queue), std::begin(dirs), std::end(dirs));
	}

	progress_dialog.reset();

	ppu_precompile(dir_queue, &module_list, false);

	if (Emu.IsStopped())
	{
		return;
	}

	// Initialize main module cache
	if (!_main.segs.empty())
	{
		ppu_initialize(_main);
	}

	// Initialize preloaded libraries
	for (auto ptr : module_list)
	{
		if (Emu.IsStopped())
		{
			return;
		}

		ppu_initialize(*ptr);
	}
}

bool ppu_initialize(const ppu_module<lv2_obj>& info, bool check_only, u64 file_size)
{
	ppu_log.notice("Entering ppu_initialize(const ppu_module&..)");
	const ppu_codegen_policy codegen_policy = make_ppu_codegen_policy(ppu_backend_kind::jit, ppu_target_kind::native);

	// The AOT backend is backed by the native LLVM object cache. Select that
	// compiler even when the saved configuration still names the interpreter:
	// the backend choice itself is what guarantees that guest instructions are
	// never executed by the interpreter.
	if (codegen_policy.backend == ppu_backend_kind::aot && g_cfg.core.ppu_decoder != ppu_decoder_type::llvm)
	{
		g_cfg.core.ppu_decoder.set(ppu_decoder_type::llvm);
	}

	struct log_guard
	{
		~log_guard() noexcept
		{
			ppu_log.notice("Leaving ppu_initialize(const ppu_module&..)");
		}
	} _log_guard;

	if (g_cfg.core.ppu_decoder != ppu_decoder_type::llvm)
	{
		if (check_only || vm::base(info.segs[0].addr) != info.segs[0].ptr)
		{
			return false;
		}

		{
			auto& toc_manager = g_fxo->get<ppu_toc_manager>();
			std::lock_guard lock(toc_manager.mutex);
			auto& ppu_toc = toc_manager.toc_map;

			for (const auto& func : info.get_funcs())
			{
				if (func.size && func.blocks.empty())
				{
					ppu_register_function_at(func.addr, func.size);
				}

				for (auto& block : func.blocks)
				{
					if (!block.second)
					{
						continue;
					}

					if (g_fxo->is_init<ppu_far_jumps_t>() && !g_fxo->get<ppu_far_jumps_t>().get_targets(block.first, block.second).empty())
					{
						// Replace the block with ppu_far_jump
						continue;
					}

					ppu_register_function_at(block.first, block.second);
				}

				if (g_cfg.core.ppu_debug && func.size && func.toc != umax && !ppu_get_far_jump(func.addr))
				{
					ppu_toc[func.addr] = func.toc;
					ppu_write(func.addr, &ppu_check_toc);
				}
			}
		}

#if defined(RPCS3_WEB_INTERPRETER_ONLY)
		// Whole-module static recompilation (when enabled) + dynamic block-JIT registration
		ppu_web_recomp_module_sync(info);
		ppu_web_jit_register_module(info);
#endif

		return false;
	}

	// Link table
	static const std::unordered_map<std::string, u64> s_link_table = []()
	{
		std::unordered_map<std::string, u64> link_table
		{
			{ "sys_game_set_system_sw_version", reinterpret_cast<u64>(ppu_execute_syscall) },
			{ "__trap", reinterpret_cast<u64>(&ppu_trap) },
			{ "__error", reinterpret_cast<u64>(&ppu_error) },
			{ "__check", reinterpret_cast<u64>(&ppu_check) },
			{ "__trace", reinterpret_cast<u64>(&ppu_trace) },
#if defined(LLVM_AVAILABLE) && !defined(RPCS3_WEB)
			{ "__native_publish_probe", reinterpret_cast<u64>(&ppu_native_publish_probe) },
#endif
			{ "__syscall", reinterpret_cast<u64>(ppu_execute_syscall) },
			{ "__get_tb", reinterpret_cast<u64>(get_timebased_time) },
			{ "__lwarx", reinterpret_cast<u64>(ppu_lwarx) },
			{ "__ldarx", reinterpret_cast<u64>(ppu_ldarx) },
			{ "__lwarx_at", reinterpret_cast<u64>(ppu_lwarx_at) },
			{ "__ldarx_at", reinterpret_cast<u64>(ppu_ldarx_at) },
			{ "__stwcx", reinterpret_cast<u64>(ppu_stwcx) },
			{ "__stdcx", reinterpret_cast<u64>(ppu_stdcx) },
			{ "__dcbz", reinterpret_cast<u64>(+[](u32 addr){ alignas(64) static constexpr u8 z[128]{}; do_cell_atomic_128_store(addr, z); }) },
			{ "__resupdate", reinterpret_cast<u64>(vm::reservation_update) },
			{ "__resinterp", reinterpret_cast<u64>(ppu_reservation_fallback) },
			{ "__escape", reinterpret_cast<u64>(+ppu_escape) },
			{ "__read_maybe_mmio32", reinterpret_cast<u64>(+ppu_read_mmio_aware_u32) },
			{ "__write_maybe_mmio32", reinterpret_cast<u64>(+ppu_write_mmio_aware_u32) },
		};

		for (u64 index = 0; index < 1024; index++)
		{
			if (ppu_get_syscall(index))
			{
				link_table.emplace(fmt::format("%s", ppu_syscall_code(index)), reinterpret_cast<u64>(ppu_execute_syscall));
				link_table.emplace(fmt::format("syscall_%u", index), reinterpret_cast<u64>(ppu_execute_syscall));
			}
		}

		return link_table;
	}();

	// Get cache path for this executable
	std::string cache_path;

	if (!info.cache.empty())
	{
		cache_path = info.cache;
	}
	else
	{
		// New PPU cache location
		cache_path = rpcs3::utils::get_cache_dir(info.path);

		// Add PPU hash and filename
		fmt::append(cache_path, "ppu-%s-%s/", fmt::base57(info.sha1), info.path.substr(info.path.find_last_of('/') + 1));

		if (!fs::create_path(cache_path))
		{
			fmt::throw_exception("Failed to create cache directory: %s (%s)", cache_path, fs::g_tls_error);
		}
	}

#ifdef LLVM_AVAILABLE
	std::optional<scoped_progress_dialog> progress_dialog;

	if (!check_only)
	{
		// Initialize progress dialog
		progress_dialog.emplace(get_localized_string(localized_string_id::PROGRESS_DIALOG_LOADING_PPU_MODULES));
	}

	jit_write_guard jit_guard;

	// Permanently loaded compiled PPU modules (name -> data)
	jit_module& jit_mod = g_fxo->get<jit_module_manager>().get(cache_path + "_" + std::to_string(std::bit_cast<usz>(info.segs[0].ptr)));

	// Compiler instance (deferred initialization)
	std::vector<std::shared_ptr<jit_compiler>>& jits = jit_mod.pjit;

	// Split module into fragments <= 1 MiB
	usz fpos = 0;

	// Modules counted so far
	usz module_counter = 0;

	// Difference between function name and current location
	const u32 reloc = info.is_relocatable ? ::at32(info.segs, 0).addr : 0;

	// Info sent to threads
	std::vector<std::pair<std::string, ppu_module<lv2_obj>>> workload;

	// Info to load to main JIT instance (true - compiled)
	std::vector<std::pair<std::string, bool>> link_workload;

	bool compiled_new = false;

	bool has_mfvscr = false;
	const bool wasm_aot = !check_only && std::getenv("RPCS3_PPU_WASM_AOT_IR");
	const auto flattened_functions = info.get_funcs();
	const std::span<const ppu_function> function_source = wasm_aot && !info.functions.empty()
		? std::span<const ppu_function>(info.functions)
		: flattened_functions;

	const bool is_being_used_in_emulation = vm::base(info.segs[0].addr) == info.segs[0].ptr;

	const cpu_thread* cpu = cpu_thread::get_current();

	for (const auto& func : function_source)
	{
		if (func.size == 0)
		{
			continue;
		}

		for (const auto [addr, size] : func)
		{
			if (size == 0)
			{
				continue;
			}

			auto i_ptr = ensure(info.get_ptr<u32>(addr));

			for (u32 i = addr; i < addr + size; i += 4, i_ptr++)
			{
				if (g_ppu_itype.decode(*i_ptr) == ppu_itype::MFVSCR)
				{
					ppu_log.warning("MFVSCR found");
					has_mfvscr = true;
					break;
				}
			}

			if (has_mfvscr)
			{
				break;
			}
		}

		if (has_mfvscr)
		{
			break;
		}
	}

	// Limit how many modules are per JIt instance
	// Advantage to lower the limit:
	// 1. Lowering contoniues memory requirements for allocations
	// Its disadvantage:
	// 1. B instruction can wander up to 16MB relatively to its range,
	// each additional split of JIT instance results in a downgraded version of around (100% / N-1th) - (100% / Nth) percent of instructions
	// where N is the total amount of JIT instances
	// Subject to change
	constexpr u32 c_modules_per_jit = 100;

	std::shared_ptr<std::pair<u32, u32>> local_jit_bounds = std::make_shared<std::pair<u32, u32>>(u32{umax}, 0);

	const auto shared_runtime = make_shared<jit_runtime>();
	const auto shared_map = make_shared<std::unordered_map<u32, u64>>();
	const auto full_sample = make_shared<u64>(0);
	const auto shared_mtx = make_shared<shared_mutex>();

	auto symbols_cement = [runtime = shared_runtime, reloc, seg0 = info.segs[0].addr, bound = info.segs[0].addr + info.segs[0].size - reloc, func_map = shared_map, shared_mtx, full_sample](const std::string& name) -> u64
	{
		u32 func_addr = umax;

		if (name.starts_with("__0x"))
		{
			u32 addr = umax;
			auto res = std::from_chars(name.c_str() + 4, name.c_str() + name.size(), addr, 16);

			if (res.ec == std::errc() && res.ptr == name.c_str() + name.size() && addr < bound)
			{
				func_addr = addr + reloc;
			}
		}

		if (func_addr == umax)
		{
			return {};
		}

		reader_lock rlock(*shared_mtx);

		if (auto it = func_map->find(func_addr); it != func_map->end())
		{
			return it->second;
		}

		rlock.upgrade();

		u64& code_ptr = (*func_map)[func_addr];

		if (code_ptr)
		{
			return +code_ptr;
		}

		[[maybe_unused]] constexpr auto abs_diff = [](u64 a, u64 b) { return a <= b ? b - a : a - b; };

		[[maybe_unused]] auto write_le = [](u8*& code, auto value)
		{
			write_to_ptr_unsafe<le_t<std::remove_cvref_t<decltype(value)>>>(code, value);
			code += sizeof(value);
		};

#if defined(ARCH_X64)
		// Try to make the code fit in 16 bytes, may fail and fallback
		if (*full_sample && (*full_sample <= s32{smax} || abs_diff(*full_sample, reinterpret_cast<u64>(jit_runtime::peek(true))) <= s32{smax}))
		{
			u8* code = jit_runtime::alloc(16, 8, true);
			code_ptr = reinterpret_cast<u64>(code);

			// mov edx, func_addr
			*code++ = 0xba;
			write_le(code, func_addr - seg0);

			const u64 diff_for_jump = abs_diff(reinterpret_cast<u64>(code + 5), *full_sample);

			if (diff_for_jump <= s32{smax})
			{
				// jmp (rel32) full_sample
				*code++ = 0xe9;

				write_le(code, static_cast<s32>(*full_sample - reinterpret_cast<u64>(code + 4)));
				return code_ptr;
			}
			else if (*full_sample <= s32{smax})
			{
				// mov eax, full_sample
				*code++ = 0xb8;

				write_le(code, static_cast<s32>(*full_sample));

				// jmp rax
				*code++ = 0xff;
				*code++ = 0xea;
				return code_ptr;
			}
			else // fallback (requiring more than 16 bytes)
			{
				// movabs rax, full_sample
				// *code++ = 0x48;
				// *code++ = 0xb8;

				// write_le(code, *full_sample);

				// // jmp rax
				// *code++ = 0xff;
				// *code++ = 0xea;
				// return code_ptr;
				ppu_log.error("JIT symbol trampoline failed.");
			}
		}
#elif 0
		// Try to make the code fit in 16 bytes, may fail and fallback
		if (*full_sample && abs_diff(*full_sample, reinterpret_cast<u64>(jit_runtime::peek(true) + 3 * 4)) < (128u << 20))
		{
			u8* code = jit_runtime::alloc(12, 4, true);
			code_ptr = reinterpret_cast<u64>(code);

			union arm_op
			{
				u32 op;
				bf_t<u32, 0, 26> b_target;
				bf_t<u32, 5, 16> mov_imm16;
			};

			const u64 diff_for_jump = abs_diff(reinterpret_cast<u64>(code + 3 * 4), *full_sample);

			if (diff_for_jump < (128u << 20))
			{
				// MOVZ w15, func_addr
				arm_op mov_pcl{0x5280000F};
				mov_pcl.mov_imm16 = func_addr & 0xffff;

				write_le(code, mov_pcl.op);

				// MOVK w15, func_addr >> 16, LSL #16
				arm_op mov_pch{0x72A0000F};
				mov_pch.mov_imm16 = func_addr >> 16;

				write_le(code, mov_pch.op);

				const s64 branch_offset = (*full_sample - reinterpret_cast<u64>(code + 4));

				// B full_sample
				arm_op b_sample{0x14000000};
				b_sample.b_target = static_cast<s32>(branch_offset / 4);

				write_le(code, b_sample.op);
				return code_ptr;
			}
			else // fallback
			{
				ppu_log.error("JIT symbol trampoline failed.");
			}
		}
#endif

		using namespace asmjit;

		usz code_size_until_jump = umax;

		auto func = build_function_asm<u8*(*)(ppu_thread&, u64, u8*, u64, u64, u64)>(name, [&](native_asm& c, auto& /*args*/)
		{
#if defined(ARCH_X64)
			c.mov(x86::edx, func_addr - seg0); // Load PC

			const auto buf_start = reinterpret_cast<const u8*>(c.bufferData());
			const auto buf_end = reinterpret_cast<const u8*>(c.bufferPtr());

			code_size_until_jump = buf_end - buf_start;

			c.add(x86::edx, seg0);
			c.movabs(x86::rax, reinterpret_cast<u64>(&vm::g_exec_addr));
			c.mov(x86::rax, x86::qword_ptr(x86::rax));
			c.mov(x86::dword_ptr(x86::rbp, ::offset32(&ppu_thread::cia)), x86::edx);

			c.mov(x86::rcx, x86::qword_ptr(x86::rax, x86::rdx, 1, 0)); // Load call target
			c.movabs(x86::r12, vm::g_exec_addr_seg_offset);
			c.add(x86::rax, x86::r12);
			c.shr(x86::edx, 1);
			c.mov(x86::edx, x86::word_ptr(x86::rax, x86::edx)); // Load relocation base
			c.shl(x86::edx, 13);
			c.mov(x86::r12d, x86::edx); // Set relocation base
			c.jmp(x86::rcx);
#else
			// Load REG_Base - use absolute jump target to bypass rel jmp range limits
			// X19 contains vm::g_exec_addr
			const arm::GpX exec_addr = a64::x19;

			// X20 contains ppu_thread*
			const arm::GpX ppu_t_base = a64::x20;

			// Load PC
			const arm::GpX pc = a64::x15;
			const arm::GpX cia_addr_reg = a64::x11;

			// Load CIA
			c.mov(pc.w(), func_addr);

			const auto buf_start = reinterpret_cast<const u8*>(c.bufferData());
			const auto buf_end = reinterpret_cast<const u8*>(c.bufferPtr());

			code_size_until_jump = buf_end - buf_start;

			// Load offset value
			c.mov(cia_addr_reg, static_cast<u64>(::offset32(&ppu_thread::cia)));

			// Update CIA
			c.str(pc.w(), arm::Mem(ppu_t_base, cia_addr_reg));

			// Multiply by 2 to index into ptr table
			c.add(pc, pc, pc);

			// Load call target
			const arm::GpX call_target = a64::x13;
			c.ldr(call_target, arm::Mem(exec_addr, pc));

			// Compute REG_Hp
			const arm::GpX reg_hp = a64::x21;
			c.mov(reg_hp, Imm(vm::g_exec_addr_seg_offset));
			c.add(reg_hp, reg_hp, pc, arm::Shift(arm::ShiftOp::kLSR, 2));
			c.ldrh(reg_hp.w(), arm::Mem(exec_addr, reg_hp));
			c.lsl(reg_hp.w(), reg_hp.w(), 13);

			// Execute LLE call
			c.br(call_target);
#endif
		}, runtime.get(), true);

#ifdef __APPLE__
		// Restore write-protection state (modified by build_function_asm)
		pthread_jit_write_protect_np(false);
#endif

		// Full sample may exist already, but is very far away
		// So in this case, a new sample is written
		ensure(code_size_until_jump != umax);
		*full_sample = reinterpret_cast<u64>(func) + code_size_until_jump;

		code_ptr = reinterpret_cast<u64>(func);
		return code_ptr;
	};

	if (has_mfvscr && g_cfg.core.ppu_set_sat_bit)
	{
		info.attr += ppu_attr::has_mfvscr;
	}

	while (!jit_mod.init && fpos < function_source.size())
	{
		// Copy module information
		ppu_module<lv2_obj> part;
		part.copy_part(info);
		std::vector<ppu_function> selected_functions;

		// Overall block size in bytes
		usz bsize = 0;
		usz bcount = 0;

		while (fpos < function_source.size())
		{
			const auto& func = function_source[fpos];

			if (!func.size)
			{
				fpos++;
				continue;
			}

			if (bsize + func.size > 100 * 1024 && bsize)
			{
				if (bcount >= 1000)
				{
					break;
				}
			}

			if (g_fxo->is_init<ppu_far_jumps_t>())
			{
				auto targets = g_fxo->get<ppu_far_jumps_t>().get_targets(func.addr, func.size);

				for (auto [source, target] : targets)
				{
					auto far_jump = ensure(g_fxo->get<ppu_far_jumps_t>().gen_jump(source));

					if (source == func.addr)
					{
						(*shared_map)[func.addr] = reinterpret_cast<u64>(far_jump);
					}

					ppu_register_function_at(source, 4, far_jump);
				}

				if (!targets.empty())
				{
					// Replace the function with ppu_far_jump
					fpos++;
					part.excluded_funcs.emplace_back(func.addr);
					continue;
				}
			}

			local_jit_bounds->first = std::min<u32>(local_jit_bounds->first, func.addr);
			local_jit_bounds->second = std::max<u32>(local_jit_bounds->second, func.addr + func.size);

			part.local_bounds.first = std::min<u32>(part.local_bounds.first, func.addr);
			part.local_bounds.second = std::max<u32>(part.local_bounds.second, func.addr + func.size);

			if (wasm_aot)
			{
				selected_functions.push_back(func);
			}

			bsize += func.size;

			fpos++;
			bcount++;
		}

		if (wasm_aot)
		{
			part.parent = nullptr;
			part.funcs = std::move(selected_functions);
		}

		// Compute module hash to generate (hopefully) unique object name
		std::string obj_name;
		{
			sha1_context ctx;
			u8 output[20];
			sha1_starts(&ctx);

			int has_dcbz = !!g_cfg.core.accurate_cache_line_stores;

			for (const auto& func : part.get_funcs())
			{
				if (func.size == 0)
				{
					continue;
				}

				if (std::count(part.excluded_funcs.begin(), part.excluded_funcs.end(), func.addr))
				{
					continue;
				}

				const be_t<u32> addr = func.addr - reloc;
				const be_t<u32> size = func.size;
				sha1_update(&ctx, reinterpret_cast<const u8*>(&addr), sizeof(addr));
				sha1_update(&ctx, reinterpret_cast<const u8*>(&size), sizeof(size));

				for (const auto block : func)
				{
					if (block.second == 0 || reloc)
					{
						continue;
					}

					// Find relevant relocations
					auto low = std::lower_bound(part.relocs.cbegin(), part.relocs.cend(), block.first);
					auto high = std::lower_bound(low, part.relocs.cend(), block.first + block.second);
					auto addr = block.first;

					for (; low != high; ++low)
					{
						// Aligned relocation address
						const u32 roff = low->addr & ~3;

						if (roff > addr)
						{
							// Hash from addr to the beginning of the relocation
							sha1_update(&ctx, ensure(info.get_ptr<const u8>(addr)), roff - addr);
						}

						// Hash relocation type instead
						const be_t<u32> type = low->type;
						sha1_update(&ctx, reinterpret_cast<const u8*>(&type), sizeof(type));

						// Set the next addr
						addr = roff + 4;
					}

					if (has_dcbz == 1)
					{
						auto i_ptr = ensure(info.get_ptr<u32>(addr));

						for (u32 i = addr, end = block.second + block.first - 1; i <= end; i += 4, i_ptr++)
						{
							if (g_ppu_itype.decode(*i_ptr) == ppu_itype::DCBZ)
							{
								has_dcbz = 2;
								break;
							}
						}
					}

					// Hash from addr to the end of the block
					sha1_update(&ctx, ensure(info.get_ptr<const u8>(addr)), block.second - (addr - block.first));
				}

				if (reloc)
				{
					continue;
				}

				if (has_dcbz == 1)
				{
					auto i_ptr = ensure(info.get_ptr<u32>(func.addr));

					for (u32 i = func.addr, end = func.addr + func.size - 1; i <= end; i += 4, i_ptr++)
					{
						if (g_ppu_itype.decode(*i_ptr) == ppu_itype::DCBZ)
						{
							has_dcbz = 2;
							break;
						}
					}
				}

				sha1_update(&ctx, ensure(info.get_ptr<const u8>(func.addr)), func.size);
			}

			if (fpos >= function_source.size() || (module_counter % c_modules_per_jit) == (c_modules_per_jit - 1))
			{
				// Hash the entire function grouped addresses for the integrity of the symbol resolver function
				// Potentially occuring during patches
				// Avoid doing it for files with a single module such as most PRX

				std::vector<be_t<u32>> addrs;

				constexpr auto compare = [](const ppu_function& a, u32 addr) { return a.addr < addr; };

				const auto start = std::lower_bound(function_source.begin(), function_source.end(), local_jit_bounds->first, compare);

				std::span<const ppu_function> span_range{ start, std::lower_bound(start, function_source.end(), local_jit_bounds->second, compare) };

				for (const ppu_function& func : span_range)
				{
					if (func.size == 0)
					{
						continue;
					}

					if (g_fxo->is_init<ppu_far_jumps_t>() && !g_fxo->get<ppu_far_jumps_t>().get_targets(func.addr, func.size).empty())
					{
						// Filter out functions with patches
						part.excluded_funcs.emplace_back(func.addr);
						continue;
					}

					addrs.emplace_back(func.addr - reloc);
				}

				// Hash its size too
				addrs.emplace_back(::size32(addrs));

				if (module_counter != 0)
				{
					sha1_update(&ctx, reinterpret_cast<const u8*>(addrs.data()), addrs.size() * sizeof(be_t<u32>));
				}

				part.jit_bounds = std::move(local_jit_bounds);
				local_jit_bounds = std::make_shared<std::pair<u32, u32>>(u32{umax}, 0);
			}

			if (false)
			{
				const be_t<u64> forced_upd = 3;
				sha1_update(&ctx, reinterpret_cast<const u8*>(&forced_upd), sizeof(forced_upd));
			}

			sha1_finish(&ctx, output);

			// Settings: should be populated by settings which affect codegen (TODO)
			enum class ppu_settings : u32
			{
				platform_bit,
				accurate_dfma,
				fixup_vnan,
				_reserved_for_backwards_compatibility,
				accurate_cache_line_stores,
				reservations_128_byte,
				_reserved_for_backwards_compatibility_2,
				accurate_sat,
				accurate_fpcc,
				accurate_vnan,
				accurate_nj_mode,
				contains_symbol_resolver,
				daz_and_ftz,

				__bitset_enum_max
			};

			be_t<bs_t<ppu_settings>> settings{};

			settings += ppu_settings::_reserved_for_backwards_compatibility;
#if !defined(_WIN32) && !defined(__APPLE__)
			settings += ppu_settings::platform_bit;
#endif
			if (g_cfg.core.use_accurate_dfma)
				settings += ppu_settings::accurate_dfma;
			if (g_cfg.core.ppu_fix_vnan)
				settings += ppu_settings::fixup_vnan;
			if (has_dcbz == 2)
				settings += ppu_settings::accurate_cache_line_stores;
			if (g_cfg.core.ppu_128_reservations_loop_max_length)
				settings += ppu_settings::reservations_128_byte;
			if (has_mfvscr && g_cfg.core.ppu_set_sat_bit)
				settings += ppu_settings::accurate_sat;
			if (g_cfg.core.ppu_set_fpcc)
				settings += ppu_settings::accurate_fpcc, fmt::throw_exception("FPCC Not implemented");
			if (g_cfg.core.ppu_set_vnan)
				settings += ppu_settings::accurate_vnan, settings -= ppu_settings::fixup_vnan, fmt::throw_exception("VNAN Not implemented");
			if (g_cfg.core.ppu_use_nj_bit)
				settings += ppu_settings::accurate_nj_mode, fmt::throw_exception("NJ Not implemented");
			if (fpos >= info.get_funcs().size() || (module_counter % c_modules_per_jit) == (c_modules_per_jit - 1))
				settings += ppu_settings::contains_symbol_resolver; // Avoid invalidating all modules for this purpose
			if (g_cfg.core.set_daz_and_ftz)
				settings += ppu_settings::daz_and_ftz;

			// Write the codegen policy, guest hash, CPU, and settings. The semantics
			// version and optimization level are part of the object identity because
			// either can change the generated machine code without changing guest bytes.
			fmt::append(obj_name, "v9-kusa-%s-%s-%s-%s-%s-v%u.obj",
				ppu_codegen_policy::cache_schema,
				fmt::base57(output, 16),
				fmt::base57(settings),
				jit_compiler::cpu(g_cfg.core.llvm_cpu.to_string()),
				codegen_policy.cache_tag(),
				ppu_codegen_policy::semantics_version);
#ifndef RPCS3_WEB
			u32 probe_reg = 0;
			if (const u32 probe_pc = ppu_native_publish_probe_pc(probe_reg); probe_pc &&
				std::ranges::any_of(part.get_funcs(), [probe_pc](const auto& fn) { return probe_pc - fn.addr < fn.size; }))
				fmt::append(obj_name, "-publish-%x-%u.obj", probe_pc, probe_reg);
#endif
		}

		if (cpu ? cpu->state.all_of(cpu_flag::exit) : Emu.IsStopped())
		{
			break;
		}

		module_counter++;

		if (!check_only)
		{
			link_workload.emplace_back(obj_name, false);
		}

		// Check object file
		if (!wasm_aot && jit_compiler::check(cache_path + obj_name))
		{
			if (!is_being_used_in_emulation && !check_only)
			{
				ppu_log.success("LLVM: Module exists: %s", obj_name);
				link_workload.pop_back();
			}

			continue;
		}

		if (check_only)
		{
			return true;
		}

		// Remember, used in ppu_initialize(void)
		compiled_new = true;

		// Adjust information (is_compiled)
		link_workload.back().second = true;

		// Fill workload list for compilation
		workload.emplace_back(std::move(obj_name), std::move(part));
	}

	if (check_only)
	{
		return false;
	}

	if (g_progr_ftotal_bits && file_size)
	{
		g_progr_fknown_bits += file_size;
	}

	// Create worker threads for compilation
	if (!workload.empty())
	{
		// Sync variable to acquire workloads
		atomic_t<u64> work_cv = 0;
		atomic_t<u64> work_done = 0;

		// Update progress dialog
		g_progr_ptotal += ::size32(workload);

		*progress_dialog = get_localized_string(localized_string_id::PROGRESS_DIALOG_COMPILING_PPU_MODULES);

		const u32 thread_count = std::max<u32>(std::min<u32>(::size32(workload), rpcs3::utils::get_max_threads()), 1) - 1;

		struct thread_index_allocator
		{
			atomic_t<u64> index = 0;
		};

		struct thread_op
		{
			const std::add_pointer_t<atomic_t<u64>> work_cv;
			const std::add_pointer_t<atomic_t<u64>> work_done;
			std::vector<std::pair<std::string, ppu_module<lv2_obj>>>& workload;
			const ppu_module<lv2_obj>& main_module;
			const std::string& cache_path;
			const cpu_thread* cpu;

			std::unique_lock<decltype(jit_core_allocator::sem)> core_lock;

			thread_op(atomic_t<u64>* _work_cv, atomic_t<u64>* _work_done, std::vector<std::pair<std::string, ppu_module<lv2_obj>>>& workload
				, const cpu_thread* cpu, const ppu_module<lv2_obj>& main_module, const std::string& cache_path, decltype(jit_core_allocator::sem)& sem) noexcept

				: work_cv(_work_cv)
				, work_done(_work_done)
				, workload(workload)
				, main_module(main_module)
				, cache_path(cache_path)
				, cpu(cpu)
			{
				// Save mutex
				core_lock = std::unique_lock{sem, std::defer_lock};
			}

			thread_op(const thread_op& other) noexcept
				: work_cv(other.work_cv)
				, work_done(other.work_done)
				, workload(other.workload)
				, main_module(other.main_module)
				, cache_path(other.cache_path)
				, cpu(other.cpu)
			{
				if (auto mtx = other.core_lock.mutex())
				{
					// Save mutex
					core_lock = std::unique_lock{*mtx, std::defer_lock};
				}
			}

			thread_op(thread_op&& other) noexcept = default;

			void operator()()
			{
				// Set low priority
				thread_ctrl::scoped_priority low_prio(-1);

#ifdef __APPLE__
				pthread_jit_write_protect_np(false);
#endif
				for (usz i = (*work_cv)++; i < workload.size(); i = (*work_cv)++, (*work_done)++, g_progr_pdone++)
				{
					if (cpu ? cpu->state.all_of(cpu_flag::exit) : Emu.IsStopped())
					{
						continue;
					}

					// Keep allocating workload
					const auto& [obj_name, part] = std::as_const(workload)[i];

					ppu_log.warning("LLVM: Compiling module %s%s", cache_path, obj_name);

					{
						// Use another JIT instance
						jit_compiler jit2({}, g_cfg.core.llvm_cpu.to_string(), 0x1);
						ppu_initialize2(jit2, part, cache_path, obj_name);
					}

					ppu_log.success("LLVM: Compiled module %s", obj_name);
				}

				core_lock.unlock();
			}
		};

		// Prevent watchdog thread from terminating
		g_watchdog_hold_ctr++;

		const std::string worker_group_name = fmt::format("PPUW.%u.", ++g_fxo->get<thread_index_allocator>().index);
		const auto try_lock_thread = [&](u32 thread_index, thread_op& op)
		{
			const bool to_lock = (thread_index + *op.work_done) < workload.size() && (cpu ? !cpu->state.all_of(cpu_flag::exit) : !Emu.IsStopped());

			if (!to_lock)
			{
				return false;
			}

			// Allocate "core"
			op.core_lock.lock();

			// Second check before creating another thread
			const bool to_unlock = !((thread_index + *op.work_done) < workload.size() && (cpu ? !cpu->state.all_of(cpu_flag::exit) : !Emu.IsStopped()));

			if (to_unlock)
			{
				op.core_lock.unlock();
				return false;
			}

			return true;
		};

		named_thread_group threads(worker_group_name, thread_count
			, thread_op(&work_cv, &work_done, workload, cpu, info, cache_path, g_fxo->get<jit_core_allocator>().sem)
			, try_lock_thread);

		const auto old_name = thread_ctrl::get_name();
		thread_ctrl::set_name(worker_group_name + std::to_string(thread_count + 1));

		thread_op cur_op(&work_cv, &work_done, workload, cpu, info, cache_path, g_fxo->get<jit_core_allocator>().sem);

		if (try_lock_thread(thread_count, cur_op))
		{
			// Recycle current thread: reduce overall thrread count
			cur_op();
		}

		threads.join();
		
		thread_ctrl::set_name(old_name);
		g_watchdog_hold_ctr--;
	}

	if (wasm_aot)
	{
		return true;
	}

	// Initialize compiler instance
	while (jits.size() < utils::aligned_div<u64>(module_counter, c_modules_per_jit) && is_being_used_in_emulation)
	{
		jits.emplace_back(std::make_shared<jit_compiler>(s_link_table, g_cfg.core.llvm_cpu.to_string(), 0, symbols_cement));

		for (const auto& [addr, func] : *shared_map)
		{
			jits.back()->update_global_mapping(fmt::format("__0x%x", addr - reloc), func);
		}
	}

	if (jit_mod.symbol_resolvers.empty() && is_being_used_in_emulation)
	{
		jit_mod.symbol_resolvers.resize(jits.size());
	}

	bool failed_to_load = false;
	{
		if (!is_being_used_in_emulation || (cpu ? cpu->state.all_of(cpu_flag::exit) : Emu.IsStopped()))
		{
			return compiled_new;
		}

		*progress_dialog = get_localized_string(localized_string_id::PROGRESS_DIALOG_LINKING_PPU_MODULES);

		// Because linking is faster than compiling, consider each module linkages as a single module compilation in time
		const bool divide_by_twenty = !workload.empty();
		const usz increment_link_count_at = (divide_by_twenty ? 20 : 1);

		g_progr_ptotal += static_cast<u32>(utils::aligned_div<u64>(link_workload.size(), increment_link_count_at));

		usz mod_index = umax;

		ppu_log.notice("Loading %u modules", link_workload.size());

		for (const auto& [obj_name, is_compiled] : link_workload)
		{
			mod_index++;

			if (cpu ? cpu->state.all_of(cpu_flag::exit) : Emu.IsStopped())
			{
				break;
			}

			if (!failed_to_load && !jits[mod_index / c_modules_per_jit]->add(cache_path + obj_name))
			{
				ppu_log.error("LLVM: Failed to load module %s", obj_name);
				failed_to_load = true;
			}

			if (mod_index % increment_link_count_at == (link_workload.size() - 1) % increment_link_count_at)
			{
				// Incremenet 'pdone' Nth times where N is link workload size ceil-divided by increment_link_count_at
				g_progr_pdone++;
			}

			if (failed_to_load)
			{
				continue;
			}

			if (!is_compiled)
			{
				ppu_log.success("LLVM: Loaded module #%u %s", mod_index, obj_name);
			}
		}
	}

	if (failed_to_load || !is_being_used_in_emulation || (cpu ? cpu->state.all_of(cpu_flag::exit) : Emu.IsStopped()))
	{
		return compiled_new;
	}

	// Jit can be null if the loop doesn't ever enter.
#ifdef __APPLE__
	pthread_jit_write_protect_np(false);
#endif
	// Try to patch all single and unregistered BLRs with the same function (TODO: Maybe generalize it into PIC code detection and patching)
	ppu_intrp_func_t BLR_func = nullptr;

	const bool showing_only_apply_stage = !g_progr_text.operator bool() && !g_progr_ptotal && !g_progr_ftotal && g_progr_ptotal.compare_and_swap_test(0, 1);

	progress_dialog = get_localized_string(localized_string_id::PROGRESS_DIALOG_APPLYING_PPU_CODE);

	if (jits.empty())
	{
		// No functions - nothing to do
		ensure(info.get_funcs().empty());
		return compiled_new;
	}

	const bool is_first = !jit_mod.init;

	if (is_first)
	{
		for (auto& jit : jits)
		{
			jit->fin();
		}
	}

	{
		usz index = umax;

#ifdef __APPLE__
		named_thread sym_worker("PPU Symbol Resolver", [&]()
		{
			// jit_compiler::get() may write to executable memory (relocations)
			pthread_jit_write_protect_np(false);
#else
		{
#endif
			if (is_first)
			{
				ppu_log.notice("Resolving %u symbol resolver functions", jit_mod.symbol_resolvers.size());

				for (auto& sim : jit_mod.symbol_resolvers)
				{
					index++;

					ensure(!sim);
					sim = ensure(reinterpret_cast<void(*)(u8*, u64)>(jits[index]->get("__resolve_symbols")));

					ppu_log.notice("Resolved symbol resolver function #%u", index);
				}
			}

			ppu_log.notice("Executing %u symbol resolvers", jit_mod.symbol_resolvers.size());

#ifdef __APPLE__
			// Virtual memory mapped by MAP_JIT cannot be executed until pthread_jit_write_protect_np(true)
			pthread_jit_write_protect_np(true);
#endif

			index = umax;

			for (auto& sim : jit_mod.symbol_resolvers)
			{
				index++;

				ensure(sim);
				sim(vm::g_exec_addr, info.segs[0].addr);

				ppu_log.notice("Executed symbol resolver #%u", index);
			}

#ifndef __APPLE__
		}
#else
		});

		sym_worker();
#endif
	}

	// Find a BLR-only function in order to copy it to all BLRs (some games need it)
	for (const auto& func : info.get_funcs())
	{
		if (func.size == 4 && *info.get_ptr<u32>(func.addr) == ppu_instructions::BLR())
		{
			BLR_func = ppu_read(func.addr);
			break;
		}
	}

	if (is_first)
	{
		jit_mod.init = true;
	}

	if (BLR_func)
	{
		auto inst_ptr = info.get_ptr<u32>(info.segs[0].addr);

		for (u32 addr = info.segs[0].addr; addr < info.segs[0].addr + info.segs[0].size; addr += 4, inst_ptr++)
		{
			if (*inst_ptr == ppu_instructions::BLR() && reinterpret_cast<uptr>(ppu_read(addr)) == reinterpret_cast<uptr>(ppu_recompiler_fallback_ghc))
			{
				ppu_write(addr, BLR_func);
			}
		}
	}

	if (showing_only_apply_stage)
	{
		// Done
		g_progr_pdone++;
	}

	return compiled_new;
#else
	fmt::throw_exception("LLVM is not available in this build.");
#endif
}

static void ppu_initialize2(jit_compiler& jit, const ppu_module<lv2_obj>& module_part, const std::string& cache_path, const std::string& obj_name)
{
#ifdef LLVM_AVAILABLE
	using namespace llvm;
	const bool wasm_aot = std::getenv("RPCS3_PPU_WASM_AOT_IR");
	const ppu_codegen_policy codegen_policy = make_ppu_codegen_policy(ppu_backend_kind::jit, ppu_target_kind::native);

	// Create LLVM module
	std::unique_ptr<Module> _module = std::make_unique<Module>(obj_name, jit.get_context());

	// Initialize target
	_module->setTargetTriple(Triple(wasm_aot ? "wasm32-unknown-unknown" : jit_compiler::triple1()));
	_module->setDataLayout(wasm_aot
		? DataLayout("e-m:e-p:32:32-p10:8:8-p20:8:8-i64:64-i128:128-n32:64-S128")
		: jit.get_engine().getTargetMachine()->createDataLayout());

	// Initialize translator
	const auto branch_mode = std::getenv("RPCS3_PPU_WASM_RETURN_DISPATCH")
		? ppu_wasm_branch_mode::return_to_dispatcher : ppu_wasm_branch_mode::tail_call;
	PPUTranslator translator(jit.get_context(), _module.get(), module_part, jit.get_engine(), wasm_aot, branch_mode);

	// Define some types
	const auto _func = FunctionType::get(translator.get_type<void>(), {
		translator.get_type<u8*>(), // Exec base
		translator.get_type<u8*>(), // PPU context
		translator.get_type<u64>(), // Segment address (for PRX)
		translator.get_type<u8*>(), // Memory base
		translator.get_type<u64>(), // r0
		translator.get_type<u64>(), // r1
		translator.get_type<u64>(), // r2
		}, false);

	// Difference between function name and current location
	const u32 reloc = module_part.is_relocatable ? ::at32(module_part.segs, 0).addr : 0;

	// Initialize function list
	for (const auto& func : module_part.get_funcs())
	{
		if (func.size)
		{
			if (std::count(module_part.excluded_funcs.begin(), module_part.excluded_funcs.end(), func.addr))
			{
				continue;
			}

			const auto f = cast<Function>(_module->getOrInsertFunction(fmt::format("__0x%x", func.addr - reloc), _func).getCallee());
			f->setCallingConv(wasm_aot ? CallingConv::C : CallingConv::GHC);
			f->addParamAttr(1, llvm::Attribute::NoAlias);
			f->addFnAttr(Attribute::NoUnwind);

			if (wasm_aot)
			{
				// Blocks reach the browser through the module's block table, not as named exports
				// (V8 allows 100,000 exports per module; a title has hundreds of thousands of blocks)
				f->setVisibility(GlobalValue::HiddenVisibility);
			}
		}
	}

	{
		if (g_cfg.core.ppu_debug)
		{
			translator.build_interpreter();
		}

		u32 guest_code_size = 0;
		u32 min_addr = umax;
		u32 max_addr = 0;
		u32 num_func = 0;

		// Translate functions
		// Start with the lowest bound of the module, function list is sorted
		for (const auto& mod_func : module_part.get_funcs())
		{
			if (Emu.IsStopped())
			{
				ppu_log.success("LLVM: Translation cancelled");
				return;
			}

			if (mod_func.size)
			{
				if (std::count(module_part.excluded_funcs.begin(), module_part.excluded_funcs.end(), mod_func.addr))
				{
					continue;
				}

				num_func++;
				guest_code_size += mod_func.size;
				max_addr = std::max<u32>(max_addr, mod_func.addr + mod_func.size);
				min_addr = std::min<u32>(min_addr, mod_func.addr);

				// Translate
				if (!translator.Translate(mod_func))
				{
					Emu.Pause();
					return;
				}
			}
		}

		// Run this only in one module for all functions compiled
		if (module_part.jit_bounds && !wasm_aot)
		{
			if (!translator.GetSymbolResolver(module_part))
			{
				Emu.Pause();
				return;
			}
		}

		// Match the AOT frontend's optimization policy. The old native path ran
		// only EarlyCSE per function, leaving the JIT substantially below the
		// quality of both the Wasm compiler and RPCS3's LLVM backend.
		if (!wasm_aot)
		{
			llvm_opt::optimize_module(*_module, jit.get_engine().getTargetMachine(), codegen_policy.optimization);
		}

		//legacy::PassManager mpm;

		// Remove unused functions, structs, global variables, etc
		//mpm.add(createStripDeadPrototypesPass());
		//mpm.add(createFunctionInliningPass());
		//mpm.add(createDeadInstEliminationPass());
		//mpm.run(*module);

		std::string result;
		raw_string_ostream out(result);

		if (g_cfg.core.llvm_logs)
		{
			out << *_module; // print IR
			fs::write_file(cache_path + obj_name + ".log", fs::rewrite, out.str());
			result.clear();
		}

		if (verifyModule(*_module, &out))
		{
			out.flush();
			ppu_log.error("LLVM: Verification failed for %s:\n%s", obj_name, result);
			Emu.CallFromMainThread([]{ Emu.GracefulShutdown(false, true); });
			return;
		}

		ppu_log.notice("LLVM: %zu functions generated (code_size=0x%x, num_func=%d, max_addr(-)min_addr=0x%x)", _module->getFunctionList().size(), guest_code_size, num_func, max_addr - min_addr);
	}

	if (wasm_aot)
	{
		// Block table: { u32 count, [count x u32 guest_addr] } plus i32 __ppu_block_index_*(i32 i) returning
		// block i's function table index. Materializing the address in code needs no data relocation, so a
		// title with hundreds of thousands of blocks links without one giant relocation function.
		{
			std::map<u32, Function*> blocks;

			for (const auto& func : module_part.get_funcs())
			{
				if (!func.size || std::count(module_part.excluded_funcs.begin(), module_part.excluded_funcs.end(), func.addr))
				{
					continue;
				}

				if (const auto f = _module->getFunction(fmt::format("__0x%x", func.addr - reloc)); f && !f->isDeclaration())
				{
					blocks.emplace(static_cast<u32>(func.addr - reloc), f);

					for (const auto& [block_addr, block_size] : func.blocks)
					{
						if (block_size)
						{
							blocks.emplace(static_cast<u32>(block_addr - reloc), f);
						}
					}
				}
			}

			std::string suffix = obj_name;
			for (auto& c : suffix)
			{
				if (!std::isalnum(static_cast<u8>(c)))
				{
					c = '_';
				}
			}

			std::vector<Constant*> addrs;
			for (const auto& [addr, f] : blocks)
			{
				addrs.emplace_back(ConstantInt::get(translator.get_type<u32>(), addr));
			}

			const auto array_type = ArrayType::get(translator.get_type<u32>(), addrs.size());
			const auto table_type = StructType::get(jit.get_context(), {translator.get_type<u32>(), array_type});
			const auto init = ConstantStruct::get(table_type, {ConstantInt::get(translator.get_type<u32>(), addrs.size()), ConstantArray::get(array_type, addrs)});
			const auto table = new GlobalVariable(*_module, table_type, true, GlobalValue::ExternalLinkage, init, "__ppu_blocks_" + suffix);
			table->setAlignment(llvm::Align(4));

			const auto index_type = FunctionType::get(translator.get_type<u32>(), {translator.get_type<u32>()}, false);
			const auto index_fn = cast<Function>(_module->getOrInsertFunction("__ppu_block_index_" + suffix, index_type).getCallee());
			index_fn->setCallingConv(CallingConv::C);
			IRBuilder<> irb(BasicBlock::Create(jit.get_context(), "entry", index_fn));
			const auto exit = BasicBlock::Create(jit.get_context(), "none", index_fn);
			const auto sw = irb.CreateSwitch(index_fn->getArg(0), exit, ::size32(blocks));

			u32 i = 0;
			for (const auto& [_, f] : blocks)
			{
				const auto bb = BasicBlock::Create(jit.get_context(), "", index_fn);
				sw->addCase(irb.getInt32(i), bb);
				irb.SetInsertPoint(bb);
				irb.CreateRet(irb.CreatePtrToInt(f, translator.get_type<u32>()));
				++i;
			}

			irb.SetInsertPoint(exit);
			irb.CreateRet(ConstantInt::get(translator.get_type<u32>(), 0));
		}

		std::string result;
		raw_string_ostream out(result);
		out << *_module;
		std::string output_path = cache_path + obj_name + ".wasm.ll";
		if (const char* output_dir = std::getenv("RPCS3_PPU_WASM_AOT_DIR"))
		{
			std::string directory = output_dir;
			if (!directory.empty())
			{
				if (!directory.ends_with('/'))
				{
					directory += '/';
				}
				if (!fs::create_path(directory) && !fs::is_dir(directory))
				{
					ppu_log.error("LLVM: Failed to create Wasm AOT output directory %s", directory);
					return;
				}
				const std::string filename = module_part.path.substr(module_part.path.find_last_of('/') + 1);
				output_path = directory + filename + "-" + obj_name + ".wasm.ll";
			}
		}
		fs::write_file(output_path, fs::rewrite, out.str());
		return;
	}

	// Load or compile module
	jit.add(std::move(_module), cache_path);
#endif // LLVM_AVAILABLE
}
