#include <bit>
#include <cmath>
#ifdef RPCS3_WEB_MALLOC_MIMALLOC
#include <emscripten/heap.h>
#endif
#include "Utilities/FrameTiming.h"
#include <cstring>
#include "Emu/System.h"
#include "Emu/IdManager.h"
#include "Emu/VFS.h"
#include "Emu/Cell/PPUFunction.h"
#include "Emu/Cell/PPUDisAsm.h"
#include "Emu/Cell/PPUThread.h"
#include "Emu/Cell/PPUModule.h"
#include "Emu/Cell/SPUThread.h"
#include "Emu/Cell/SPUWasmAbi.h"
#include "Emu/Cell/lv2/sys_rsx.h"
#include "Emu/Cell/lv2/sys_sync.h"
#include "Emu/Cell/timers.hpp"
#include "Emu/RSX/GSFrameBase.h"
#include "Emu/RSX/Null/NullGSRender.h"
#include "Emu/RSX/RSXOffload.h"
#include "Emu/RSX/WG/WebGPUGSRender.h"
#include "Emu/RSX/WG/WebGPUDirectGSRender.h"

extern volatile u32 g_rpcs3_web_spawn_pending[3];
void initialize_timebased_time(u64 timebased_init, bool reset = false);
#include "Emu/RSX/WG/WebGPUHost.h"
#include "Emu/Memory/vm.h"
#include "Utilities/PPUCodegenPolicy.h"
#include "Emu/Memory/vm_locking.h"
#include "Emu/Audio/Null/NullAudioBackend.h"
#include "Emu/Audio/Null/null_enumerator.h"
#include "Emu/Audio/WebAudio/WebAudioBackend.h"
#include "Emu/Host/HostPlatform.h"
#include "Emu/Io/Null/null_camera_handler.h"
#include "Emu/Io/Null/NullKeyboardHandler.h"
#include "Emu/Io/Null/NullMouseHandler.h"
#include "Emu/Io/Null/null_music_handler.h"
#include "Emu/Io/pad_config.h"
#include "Input/pad_thread.h"
#include "Emu/Cell/Modules/cellMsgDialog.h"
#include "Emu/Cell/Modules/cellOskDialog.h"
#include "Emu/Cell/Modules/cellSaveData.h"
#include "Emu/Cell/Modules/sceNp.h"
#include "Emu/Cell/Modules/sceNpTrophy.h"
#include "Emu/system_config.h"
#include "Emu/vfs_config.h"
#include "Crypto/key_vault.h"
#include "Crypto/unself.h"
#include "Loader/PUP.h"
#include "Loader/TAR.h"
#include "Utilities/Thread.h"
#include "util/serialization.hpp"
#include "util/logs.hpp"
#include "util/video_source.h"

LOG_CHANNEL(vm_log, "VM");

#include <emscripten.h>
#include <emscripten/threading.h>
#include <emscripten/wasmfs.h>
#include <malloc.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <mutex>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef RPCS3_WEB
extern atomic_t<u64> g_ppu_web_instruction_count;
extern atomic_t<u32> g_ppu_web_last_pc;
extern atomic_t<u32> g_ppu_web_trace_pc;
extern atomic_t<u32> g_ppu_web_trace_extra_pcs[7];
extern atomic_t<u32> g_ppu_web_trace_extra_count;
extern atomic_t<u32> g_ppu_web_trace_hits;
extern atomic_t<u32> g_ppu_web_trace_delay_pc;
extern atomic_t<u32> g_ppu_web_trace_delay_hits;
extern atomic_t<u32> g_ppu_web_trace_delay_ms;
extern atomic_t<u32> g_ppu_web_watch_address;
extern atomic_t<u64> g_ppu_web_watch_access_sequence;
extern atomic_t<u32> g_spu_web_watch_ls_address;
extern atomic_t<u32> g_spu_web_watch_dma_size;
extern void spu_web_set_dma_capture(u32 opcode, u32 mode);
extern u32 spu_web_dma_capture_address();
extern u32 spu_web_dma_capture_gpr_address();
extern std::vector<std::string> g_ppu_function_names;
extern atomic_t<u64> g_spu_web_instruction_count;
extern atomic_t<u32> g_spu_web_last_pc[6];
extern atomic_t<u64> g_spu_web_ls_boundary_count;
extern atomic_t<u64> g_spu_web_ls_boundary_last;
extern atomic_t<u64> g_spu_web_page_split_dma_count;
extern atomic_t<u32> g_spu_web_aot_hold;
extern atomic_t<u32> g_spu_web_aot_ready_mask;
extern atomic_t<u32> g_spu_web_fallback_histogram;
extern std::string spu_web_aot_fallback_report(u32 top);
extern u32 spu_web_miss_count();
extern std::string spu_web_wasm_selftest(const u8* cache, u32 size);
extern std::string spu_web_hot_report();
extern void spu_web_set_hot_table_base(u32 base);
extern u32 spu_web_hot_table_base();
extern u32 spu_web_hot_count();
extern u32 spu_web_hot_index(u32 i);
extern const u8* spu_web_hot_bytes(u32 i);
extern u32 spu_web_hot_size(u32 i);
extern u64 ppu_web_blocks_used();
extern void ppu_web_profile_blocks(bool enabled);
extern u32 ppu_web_copy_used(u32* out, u32 max);
extern void ppu_web_set_block_base(u32 base);
extern atomic_t<u32> g_spu_web_hot_threshold;
extern atomic_t<bool> g_web_strict_aot;
extern atomic_t<bool> g_spu_web_allow_interp_fallback;
extern void spu_web_hot_info(u32 i, u32* out);
extern void spu_web_llvm_set_enabled(bool enabled);
extern s32 spu_web_llvm_poll();
extern const u8* spu_web_llvm_slot_ls(u32 i);
extern u32 spu_web_llvm_slot_pc(u32 i);
extern void spu_web_llvm_slot_finish(u32 i, u8* bytes, u32 size, u32 memory_size, u32 memory_align, u32 table_size, u32 imports_table);
extern std::pair<const u8*, u32> spu_web_miss_data();
extern atomic_t<spu_thread*> g_spu_web_aot_context[6];
extern atomic_t<u32> g_spu_web_aot_step_request[6];
extern atomic_t<u32> g_spu_web_aot_step_complete[6];
extern atomic_t<u32> g_spu_web_aot_step_result[6];
extern u32 ppu_web_interpreter_step(ppu_thread& ppu);
// Set by web/host/rpcs3_web_pre.js once this worker's function table holds the compiled PPU blocks
// JS impls live in web/host/rpcs3_web_lib.js (a --js-library entry) — see PPUWebRecompiler.cpp for
// why they are not EM_JS macros (thin-LTO strips the em_js section/import chain).
extern "C" int rpcs3_web_ppu_aot_worker_ready();
extern "C" int rpcs3_web_spu_aot_worker_ready();

extern u32 g_rpcs3_web_clocks_scale;
extern spu_decoder_type g_rpcs3_web_spu_decoder;
extern spu_block_size_type g_rpcs3_web_spu_block_size;
extern bool g_rpcs3_web_spu_accurate_dma;
extern void spu_web_aot_register(const u32* pairs, u32 count);
extern bool spu_web_aot_register_overlay(const u32* words, u32 count);
extern u32 spu_web_aot_overlays_linked();
#ifdef RPCS3_WEB_JSPI
extern void spu_web_wgsl_register(const u32* pairs, u32 count);
extern u32 spu_web_wgsl_dispatch_count();
extern u32 spu_web_wgsl_region_count();
extern u64 spu_web_wgsl_instruction_count();
#endif
extern bool spu_web_register_chain_span(u32 begin, u32 end, u32 runner);
extern bool spu_web_register_chain_span_v3(u32 begin, u32 end, u32 runner, u32 profile_runner, const u32* region_runners);
extern bool spu_web_register_chain_span_v5(u32 begin, u32 end, u32 runner, u32 profile_runner, const u32* region_runners);
extern bool spu_web_register_chain_span_wgsl(u32 begin, u32 end, u32 runner, u32 profile_runner, const u32* region_runners, bool region_handoff, u32 wgsl_runner);
extern bool spu_web_register_chain_span_v2(u32 begin, u32 end, u32 runner, u32 profile_runner);
extern std::string spu_web_chain_edge_report();
extern u32 g_spu_web_trace_lo;
extern u32 g_spu_web_trace_hi;
extern u64 spu_web_aot_dispatch_count();
extern void spu_web_dispatch_profile_enable();
extern void spu_web_dispatch_cache_enable(bool enabled);
extern void spu_web_execution_slices_enable(bool enabled);
extern void ppu_web_batched_diagnostics_enable(bool enabled);
extern void ppu_web_boundary_history_enable(bool enabled);
extern void ppu_web_register_instance_span(u32 begin, u32 end);
extern std::string spu_web_dispatch_profile_report();
extern u64 spu_web_aot_fallback_count();
[[noreturn]] extern void spu_web_escape_now(spu_thread* spu);

extern void ppu_web_aot_register(const u32* pairs, u32 count);
#ifdef RPCS3_STATIC_TITLE_LINK
extern "C" u32 rpcs3_web_register_static_title_blocks();
#endif
#ifdef RPCS3_STATIC_SPU_LINK
extern "C" u32 rpcs3_web_register_static_spu_blocks();
extern "C" void spu_web_register_mlaa_aot_hooks();
extern "C" void rpcs3_spu_run_chain(u32 thread, u32 ls, u64 context);
extern "C" void rpcs3_spu_run_chain_wgsl(u32 thread, u32 ls, u64 context);
extern bool spu_web_register_chain_span_wgsl(u32 begin, u32 end, u32 runner, u32 profile_runner, const u32* region_runners, bool region_handoff, u32 wgsl_runner);
#endif
// PPU runtime tier (rpcs3/Emu/Cell/PPUWebRecompiler.cpp)
extern void web_hot_table_set_base(u32 base);
extern u32 web_hot_table_limit();
extern u32 web_hot_table_base();
extern void ppu_web_jit_set_enabled(bool enabled);
extern void ppu_web_codegen_configure(bool aot, bool fail_closed);
extern u32 ppu_web_codegen_backend();
extern u32 ppu_web_codegen_fail_closed();
extern u32 ppu_web_codegen_semantics_version();
extern void ppu_web_jit_set_threshold(u32 misses);
extern void ppu_web_jit_set_capacity(u32 entries);
extern s32 ppu_web_jit_poll();
extern u32 ppu_web_jit_slot_addr(u32 i);
extern u32 ppu_web_jit_slot_size(u32 i);
extern const u8* ppu_web_jit_slot_code(u32 i);
extern u32 ppu_web_jit_slot_attr(u32 i);
extern void ppu_web_jit_slot_finish(u32 i, u8* bytes, u32 size, u32 memory_size, u32 memory_align, u32 table_size, u32 imports_table);
extern u32 ppu_web_jit_count();
extern void ppu_web_jit_info(u32 i, u64* out);
extern std::string ppu_web_jit_report();
extern u32 ppu_web_jit_find_entry(u32 target_index, u64* out);
extern void ppu_web_auto_recomp_set_enabled(bool enabled);
extern u32 ppu_web_auto_recomp_enabled();
extern s32 ppu_web_recomp_poll();
extern const u8* ppu_web_recomp_slot_data();
extern u32 ppu_web_recomp_slot_size();
extern const char* ppu_web_recomp_slot_name();
extern const char* ppu_web_recomp_slot_sha1();
extern u32 ppu_web_recomp_slot_seg0();
extern u32 ppu_web_recomp_slot_is_firmware();
extern u32 ppu_web_recomp_register_shard(const u8* wasm_bytes, u32 wasm_size, u32 memory_size, u32 memory_align, u32 table_size, u32 imports_table, const u32* guest_rel_pairs, u32 pair_count, u32 shard_seg0);
extern void ppu_web_recomp_slot_finish(u32 ok);
extern u32 ppu_web_recomp_slot_stage_spurs_init(u32 size, u32 system_segment, u32 system_offset,
	u32 kernel1_segment, u32 kernel1_offset, u32 kernel2_segment, u32 kernel2_offset,
	u32 handler_segment, u32 handler_offset, u32 helper_segment, u32 helper_offset,
	u32 default_segment, u32 default_offset, u32 system_id_segment, u32 system_id_offset, u32 stop_segment, u32 stop_offset);
extern u32 ppu_web_recomp_slot_finish_spurs(u32 size, u32 policy_segment, u32 policy_offset,
	u32 class_segment, u32 class_offset, u32 shutdown_segment, u32 shutdown_offset, u32 exception_segment, u32 exception_offset,
	u32 exit_code_size, u32 exit_code_segment, u32 exit_code_offset,
	u32 job_size, u32 job_segment, u32 job_offset, u32 job_class_segment, u32 job_class_offset,
	u32 job_exception_segment, u32 job_exception_offset);
extern atomic_t<u64> g_ppu_web_hle_hook_count;
extern u64 ppu_web_direct_hle_call_count();
extern std::atomic<u64> g_ppu_web_unregistered_hle_calls;
extern std::atomic<u64> g_ppu_web_firmware_hle_call_count;
extern std::atomic<u32> g_spurs_taskset_hle_creations;
extern std::atomic<u32> g_spurs_taskset_attribute_hle_creations;
extern std::atomic<u32> g_spurs_job_chain_hle_creations;
extern std::atomic<u32> g_spurs_hle_initializations;
extern std::atomic<u32> g_spurs_hle_finalizations;
extern void* ppu_web_aot_exec_base();
extern u32 ppu_web_aot_registered(u32 addr);
extern u32 ppu_web_direct_hle_bridge(ppu_thread& ppu, const void* base_ptr);
extern u32 ppu_web_direct_hle_fnid(ppu_thread& ppu, u32 faddr, u32 fnid, u32 return_pc);
extern atomic_t<u64> g_ppu_web_aot_dispatch_count;
extern u32 ppu_lwarx(ppu_thread& ppu, u32 addr);
	extern u32 ppu_lwarx_at(ppu_thread& ppu, u32 addr, u32 source_pc);
extern u64 ppu_ldarx(ppu_thread& ppu, u32 addr);
	extern u64 ppu_ldarx_at(ppu_thread& ppu, u32 addr, u32 source_pc);
extern bool ppu_stwcx(ppu_thread& ppu, u32 addr, u32 reg_value);
extern bool ppu_stdcx(ppu_thread& ppu, u32 addr, u64 reg_value);
extern void ppu_execute_syscall(ppu_thread& ppu, u64 code);
extern void ppu_trap(ppu_thread& ppu, u64 addr);
extern atomic_t<u32> g_ppu_web_aot_hold_entry;
extern atomic_t<u32> g_ppu_web_aot_entry_ready;
extern atomic_t<u32> g_ppu_web_aot_step_request;
extern atomic_t<u32> g_ppu_web_aot_step_complete;
extern atomic_t<u32> g_ppu_web_aot_step_result;
extern u32 ppu_lwarx(ppu_thread& ppu, u32 addr);
extern u64 ppu_ldarx(ppu_thread& ppu, u32 addr);
extern bool ppu_stwcx(ppu_thread& ppu, u32 addr, u32 reg_value);
extern bool ppu_stdcx(ppu_thread& ppu, u32 addr, u64 reg_value);
#endif

#if defined(RPCS3_WEB) && defined(__wasm32__)
#define RPCS3_SPU_WASM_ABI_ASSERT(name, offset) static_assert(__builtin_offsetof(spu_thread, name) == offset);
RPCS3_SPU_WASM_ABI_FIELDS(RPCS3_SPU_WASM_ABI_ASSERT)
#undef RPCS3_SPU_WASM_ABI_ASSERT
#elif defined(RPCS3_WEB) && defined(__wasm64__)
#define RPCS3_SPU_WASM_ABI_ASSERT(name, offset) static_assert(__builtin_offsetof(spu_thread, name) == offset);
RPCS3_SPU_WASM64_ABI_FIELDS(RPCS3_SPU_WASM_ABI_ASSERT)
#undef RPCS3_SPU_WASM_ABI_ASSERT
#endif

// The desktop frontend owns these input-profile globals. The browser host is
// the frontend for this target, so it owns the same state here.
cfg_input_configurations g_cfg_input_configs;
std::string g_input_config_override;

namespace
{
	using web_v128 = u8 __attribute__((vector_size(16)));

	// PPU AOT memory accesses: an access inside one mapped page is a direct (unaligned) wasm
	// load or store; only page-crossing or unmapped accesses take the out-of-line slow path so
	// the hot caller never spills a local buffer to the Wasm linear-memory shadow stack.
	[[gnu::noinline]] u64 read_guest_raw_slow(u32 addr, u32 size) noexcept
	{
		u64 value = 0;
		if ((addr & 0xfff) + size <= 0x1000)
		{
			std::memcpy(&value, vm::web_ptr(addr), size);
			return value;
		}
		vm::web_copy_range(addr, &value, size, false);
		return value;
	}

	template <typename T>
	[[gnu::always_inline]] inline T read_guest_raw(u32 addr) noexcept
	{
		if constexpr (sizeof(T) == 1)
		{
			if (const u8* page = vm::g_web_pages[addr >> 12]) [[likely]]
			{
				return *reinterpret_cast<const T*>(page + (addr & 0xfff));
			}
			return static_cast<T>(read_guest_raw_slow(addr, 1));
		}
		else if constexpr (sizeof(T) <= 8)
		{
			if ((addr & 0xfff) <= 0x1000 - sizeof(T)) [[likely]]
			{
				if (const u8* page = vm::g_web_pages[addr >> 12]) [[likely]]
				{
					T value;
					std::memcpy(&value, page + (addr & 0xfff), sizeof(T));
					return value;
				}
			}
			return static_cast<T>(read_guest_raw_slow(addr, sizeof(T)));
		}
		else
		{
			T value{};
			if ((addr & 0xfff) <= 0x1000 - sizeof(T)) [[likely]]
			{
				if (const u8* page = vm::g_web_pages[addr >> 12]) [[likely]]
				{
					std::memcpy(&value, page + (addr & 0xfff), sizeof(T));
					return value;
				}
				std::memcpy(&value, vm::web_ptr(addr), sizeof(T));
				return value;
			}
			vm::web_copy_range(addr, &value, sizeof(value), false);
			return value;
		}
	}

	[[gnu::noinline]] void write_guest_raw_slow(u32 addr, u64 value, u32 size) noexcept
	{
		if ((addr & 0xfff) + size <= 0x1000)
		{
			std::memcpy(vm::web_ptr(addr), &value, size);
			vm::web_note_write(addr, size);
			return;
		}
		vm::web_copy_range(addr, &value, size, true);
	}

	std::atomic<u32> s_ppu_web_watch_write_hits{0};
	atomic_t<u32> s_ppu_web_watch_toc_thread{0};

	[[gnu::noinline]] void trace_guest_watch_write(u32 addr, u64 value, u32 size, u32 instruction_pc = 0) noexcept
	{
		u32 watch = g_ppu_web_watch_address;
		const u32 watch_toc_thread = s_ppu_web_watch_toc_thread;
		const ppu_thread* ppu = nullptr;
		if (watch_toc_thread && size == sizeof(u64))
		{
			ppu = get_current_cpu_thread<ppu_thread>();
			if (ppu && ppu->id == watch_toc_thread && ppu->gpr[1] + 40 == addr)
			{
				watch = addr;
			}
		}
		if (!watch || addr >= watch + 4u || addr + size <= watch)
		{
			return;
		}

		u64 old_raw = 0;
		if (size <= sizeof(old_raw) && vm::try_access(addr, &old_raw, size, false) && old_raw == value)
		{
			return;
		}

		const u32 hit = s_ppu_web_watch_write_hits.fetch_add(1, std::memory_order_relaxed);
		if (hit >= (watch_toc_thread ? 256u : 1024u))
		{
			return;
		}

		const u32 old_value = vm::check_addr<4>(watch) ? static_cast<u32>(vm::read32(watch)) : 0;
		if (!ppu) ppu = get_current_cpu_thread<ppu_thread>();
		std::fprintf(stderr,
			"RPCS3 Web PPU memory watch write: access=%llu hit=%u address=0x%08x old=0x%08x thread=0x%x pc=0x%08x instruction=0x%08x lr=0x%08x r1=0x%08x r2=0x%08x stack=0x%08x+0x%x write_addr=0x%08x size=%u value=0x%llx\n",
			static_cast<unsigned long long>(g_ppu_web_watch_access_sequence.fetch_add(1)),
			hit, watch, old_value, ppu ? ppu->id : 0, ppu ? ppu->cia : g_ppu_web_last_pc.load(),
			instruction_pc, ppu ? static_cast<u32>(ppu->lr) : 0, ppu ? static_cast<u32>(ppu->gpr[1]) : 0,
			ppu ? static_cast<u32>(ppu->gpr[2]) : 0, ppu ? ppu->stack_addr : 0, ppu ? ppu->stack_size : 0,
			addr, size, static_cast<unsigned long long>(value));
	}

	template <typename T>
	[[gnu::always_inline]] inline void write_guest_raw(u32 addr, T value, u32 instruction_pc = 0) noexcept
	{
		if (g_ppu_web_watch_address.load() ||
			(sizeof(T) == sizeof(u64) && s_ppu_web_watch_toc_thread.load())) [[unlikely]]
		{
			if constexpr (sizeof(T) <= sizeof(u64))
				trace_guest_watch_write(addr, static_cast<u64>(value), sizeof(T), instruction_pc);
			else
				trace_guest_watch_write(addr, 0, sizeof(T), instruction_pc);
		}

		if constexpr (sizeof(T) <= sizeof(u64))
		{
			// A reservation line cannot cross a page. One check keeps both
			// the store and its write notification on their single-line paths.
			if ((addr & 127) <= 128 - sizeof(T)) [[likely]]
			{
				const u32 page_idx = addr >> 12;
				if (u8* page = vm::g_web_pages[page_idx]) [[likely]]
				{
					std::memcpy(page + (addr & 0xfff), &value, sizeof(T));
					vm::web_note_write_addr(addr, sizeof(T));
					if (g_ppu_web_watch_address.load() == 0) [[likely]]
						vm::web_refresh_write_page(page_idx);
					return;
				}
			}
			write_guest_raw_slow(addr, static_cast<u64>(value), sizeof(T));
		}
		else
		{
			if ((addr & 0xfff) <= 0x1000 - sizeof(T)) [[likely]]
			{
				const u32 page_idx = addr >> 12;
				if (u8* page = vm::g_web_pages[page_idx]) [[likely]]
				{
					std::memcpy(page + (addr & 0xfff), &value, sizeof(T));
					vm::web_note_write(addr, sizeof(T));
					return;
				}
				std::memcpy(vm::web_ptr(addr), &value, sizeof(T));
				vm::web_note_write(addr, sizeof(T));
				return;
			}
			vm::web_copy_range(addr, &value, sizeof(value), true);
		}
	}

	std::atomic<bool> s_initialized{false};
	std::atomic<bool> s_null_renderer{false};
	std::atomic<bool> s_direct_renderer{false};
	std::mutex s_host_task_mutex;
	std::deque<std::function<void()>> s_host_tasks;

	std::atomic<s32> s_storage_state{0};
	std::atomic<u32> s_firmware_result{0};
	std::atomic<u32> s_firmware_progress{0};
	std::atomic<u32> s_firmware_total{0};
	std::atomic<u32> s_last_boot_result{static_cast<u32>(game_boot_result::nothing_to_boot)};
	std::unique_ptr<logs::listener> s_log_listener;
	thread_local bool s_atomic_notify_reentry_observed = false;
	std::atomic<bool> s_atomic_notify_watchdog_fired{false};
	stx::shared_ptr<named_thread<ppu_thread>> s_aot_context_thread;
	atomic_t<u32> s_aot_slice_active{0};
	atomic_t<u32> s_aot_slice_ready{0};
	atomic_t<u32> s_aot_slice_release{0};
	atomic_t<u32> s_aot_slice_complete{0};

	ppu_thread* aot_context(u32 context)
	{
		const auto expected = s_aot_context_thread
			? static_cast<ppu_thread*>(s_aot_context_thread.get()) : nullptr;
		return expected && reinterpret_cast<uptr>(expected) == context ? expected : nullptr;
	}

	u32 acquire_main_ppu()
	{
		if (!s_aot_context_thread)
		{
			auto selected = idm::select<named_thread<ppu_thread>>([](u32, named_thread<ppu_thread>& ppu)
			{
				const auto name = ppu.ppu_tname.load();
				return name && *name == "main_thread";
			});
			if (!selected.ptr)
			{
				return 0;
			}
			s_aot_context_thread = std::move(selected.ptr);
		}

		return static_cast<u32>(reinterpret_cast<uptr>(static_cast<ppu_thread*>(s_aot_context_thread.get())));
	}

	EM_JS(void, notify_host_event, (const char* event, u32 value), {
		const message = { type: UTF8ToString(Number(event)), value };
		if (typeof postMessage === 'function') {
			postMessage(message);
		} else if (typeof globalThis.dispatchEvent === 'function') {
			globalThis.dispatchEvent(new CustomEvent(message.type, { detail: message }));
		}
	});

	bool initialize_storage()
	{
		if (s_storage_state.load() == 1)
		{
			return true;
		}

		backend_t opfs = wasmfs_create_opfs_backend();
		if (!opfs || wasmfs_create_directory("/opfs", 0777, opfs) != 0)
		{
			s_storage_state = -1;
			notify_host_event("rpcs3-storage-failed", static_cast<u32>(errno));
			return false;
		}

		// All firmware, caches, saves, and configuration live outside the Wasm
		// heap. The JavaScript importer writes to the same origin-private root,
		// so large games never need to fit in linear memory.
		::setenv("XDG_CONFIG_HOME", "/opfs", 1);
		::setenv("XDG_CACHE_HOME", "/opfs/cache", 1);
		::mkdir("/opfs/cache", 0777);
		::mkdir("/opfs/cache/rpcs3", 0777);
		::mkdir("/opfs/games", 0777);
		::mkdir("/opfs/rpcs3", 0777);

		s_storage_state = 1;
		notify_host_event("rpcs3-storage-ready", 1);
		return true;
	}

	u32 install_firmware(const char* path)
	{
		s_firmware_progress = 0;
		s_firmware_total = 0;
		s_firmware_result = 1;
		if (!path || !*path || !s_initialized)
		{
			return 1;
		}

		{
			fs::file pup_file(path);
			if (!pup_file)
			{
				return s_firmware_result = 2;
			}

			pup_object pup(std::move(pup_file));
			if (pup.operator pup_error() != pup_error::ok)
			{
				return s_firmware_result = 3;
			}

			fs::file update_file = pup.get_file(0x300);
			if (!update_file || !update_file.size())
			{
				return s_firmware_result = 4;
			}

			tar_object update_files(update_file);
			auto filenames = update_files.get_filenames();
			filenames.erase(std::remove_if(filenames.begin(), filenames.end(), [](const std::string& name)
			{
				return name.find("dev_flash_") == std::string::npos;
			}), filenames.end());
			if (filenames.empty())
			{
				return s_firmware_result = 5;
			}

			if (!vfs::mount("/dev_flash", g_cfg_vfs.get_dev_flash()))
			{
				return s_firmware_result = 6;
			}
			std::printf("RPCS3 Web firmware target: %s\n", g_cfg_vfs.get_dev_flash().c_str());

			s_firmware_total = static_cast<u32>(filenames.size());
			notify_host_event("rpcs3-firmware-started", s_firmware_total);
			for (const std::string& filename : filenames)
			{
				auto stream = update_files.get_file(filename);
				if (!stream)
				{
					return s_firmware_result = 7;
				}
				if (stream->m_file_handler &&
					!stream->m_file_handler->handle_file_op(*stream, 0, stream->get_size(umax), nullptr))
				{
					return s_firmware_result = 7;
				}

				fs::file package = fs::make_stream(std::move(stream->data));
				SCEDecrypter decrypter(package);
				if (!decrypter.LoadHeaders() || !decrypter.LoadMetadata(SCEPKG_ERK, SCEPKG_RIV) || !decrypter.DecryptData())
				{
					return s_firmware_result = 8;
				}

				auto files = decrypter.MakeFile();
				if (files.size() < 3 || files[2].size() < 3)
				{
					return s_firmware_result = 9;
				}
				tar_object archive(files[2]);
				const auto entries = archive.get_filenames();
				std::printf("RPCS3 Web firmware package: %s (%u entries)\n", filename.c_str(), static_cast<u32>(entries.size()));
				if (entries.empty() || !archive.extract())
				{
					return s_firmware_result = 9;
				}

				const u32 progress = ++s_firmware_progress;
				notify_host_event("rpcs3-firmware-progress", progress);
			}

			update_file.close();
			if (!fs::is_file(g_cfg_vfs.get_dev_flash() + "sys/external/liblv2.sprx"))
			{
				return s_firmware_result = 11;
			}
			s_firmware_result = 0;
			notify_host_event("rpcs3-firmware-installed", s_firmware_progress);
			return 0;
		}
	}

	class web_gs_frame final : public GSFrameBase
	{
	public:
		void close() override {}
		void reset() override {}
		bool shown() override { return true; }
		void hide() override {}
		void show() override {}
		void toggle_fullscreen() override {}
		void delete_context(draw_context_t) override {}
		draw_context_t make_context() override { return nullptr; }
		void set_current(draw_context_t) override {}
		void flip(draw_context_t, bool skip_frame = false) override
		{
			if (s_null_renderer && !skip_frame)
			{
				rsx::webgpu::host_command_queue().note_flip();
			}
			notify_host_event("rpcs3-frame", skip_frame ? 1u : 0u);
		}
		int client_width() override { return 1280; }
		int client_height() override { return 720; }
		f64 client_display_rate() override { return 60.; }
		bool has_alpha() override { return false; }
		display_handle_t handle() const override { return nullptr; }
		bool can_consume_frame() const override { return false; }
		void present_frame(std::vector<u8>&&, u32, u32, u32, bool) const override {}
		void take_screenshot(std::vector<u8>&&, u32, u32, bool) override {}
		void update_title(double) override {}
	};

	EmuCallbacks make_web_callbacks()
	{
		EmuCallbacks callbacks{};

		// RPCS3's "main thread" is the Emscripten main runtime thread: the
		// JavaScript worker that owns the module, which drains this queue on
		// its event-loop ticks (rpcs3_web_run_host_tasks). Running the
		// function inline on an emulation thread is wrong in general and
		// deadlocks the stop sequence: Emulator::Kill hands the join thread's
		// last owner to the main thread, and destroying it from the join
		// thread itself joins forever.
		callbacks.call_from_main_thread = [](std::function<void()> fn, atomic_t<u32>* wake_up)
		{
			auto task = [fn = std::move(fn), wake_up]()
			{
				fn();
				if (wake_up)
				{
					*wake_up = 1;
					wake_up->notify_one();
				}
			};

			if (emscripten_is_main_runtime_thread())
			{
				task();
				return;
			}

			std::lock_guard lock(s_host_task_mutex);
			s_host_tasks.emplace_back(std::move(task));
		};
		callbacks.on_run = [](bool) { notify_host_event("rpcs3-running", 0); };
		callbacks.on_pause = [] { notify_host_event("rpcs3-paused", 0); };
		callbacks.on_resume = [] { notify_host_event("rpcs3-running", 0); };
		callbacks.on_stop = [] { notify_host_event("rpcs3-stopped", 0); };
		callbacks.on_ready = [] { notify_host_event("rpcs3-ready", 0); };
		callbacks.on_missing_fw = [] { notify_host_event("rpcs3-missing-firmware", 0); };
		callbacks.on_emulation_stop_no_response = [](std::shared_ptr<atomic_t<bool>> closed, int)
		{
			if (closed)
			{
				*closed = true;
			}
		};
		callbacks.on_save_state_progress = [](std::shared_ptr<atomic_t<bool>>, stx::shared_ptr<utils::serial>,
			stx::atomic_ptr<std::string>*, std::shared_ptr<void>) {};
		callbacks.enable_disc_eject = [](bool) {};
		callbacks.enable_disc_insert = [](bool) {};
		callbacks.try_to_quit = [](bool, std::function<void()> on_exit)
		{
			if (on_exit) on_exit();
			return true;
		};
		callbacks.handle_taskbar_progress = [](s32, s32) {};

		// Browser keyboard and touch state enters through RPCS3's normal pad
		// thread. Pointer devices are not required by the current fixtures.
		callbacks.init_kb_handler = []
		{
			ensure(g_fxo->init<KeyboardHandlerBase, NullKeyboardHandler>(Emu.DeserialManager()));
		};
		callbacks.init_mouse_handler = []
		{
			ensure(g_fxo->init<MouseHandlerBase, NullMouseHandler>(Emu.DeserialManager()));
		};
		callbacks.init_pad_handler = [](std::string_view title_id)
		{
			ensure(g_fxo->init<named_thread<pad_thread>>(nullptr, nullptr, title_id));
		};
		callbacks.update_emu_settings = [] {};
		callbacks.save_emu_settings = [] {};
		callbacks.close_gs_frame = [] {};
		callbacks.get_gs_frame = [] { return std::make_unique<web_gs_frame>(); };
		callbacks.get_camera_handler = [] { return std::make_shared<null_camera_handler>(); };
		callbacks.get_music_handler = [] { return std::make_shared<null_music_handler>(); };
		callbacks.init_gs_render = [](utils::serial* ar)
		{
			if (s_null_renderer)
			{
				g_fxo->init<rsx::thread, named_thread<NullGSRender>>(ar);
			}
			else if (s_direct_renderer)
			{
				g_fxo->init<rsx::thread, named_thread<WebGPUDirectGSRender>>(ar);
			}
			else
			{
				g_fxo->init<rsx::thread, named_thread<WebGPUGSRender>>(ar);
			}
		};
		callbacks.get_audio = []() -> std::shared_ptr<AudioBackend>
		{
			if (g_cfg.audio.renderer == audio_renderer::null)
			{
				return std::make_shared<NullAudioBackend>();
			}
			return std::make_shared<WebAudioBackend>();
		};
		callbacks.get_audio_enumerator = [](u64) { return std::make_shared<null_enumerator>(); };

		struct web_msg_dialog final : MsgDialogBase
		{
			void Create(const std::string& msg, const std::string& /*title*/ = "") override
			{
				const u32 btn = type.button_type;
				std::fprintf(stderr, "RPCS3 Web MsgDialog: btn=%u default=%u msg='%s'\n", btn, +type.default_cursor, msg.c_str());
				if (btn == 2) // CELL_MSGDIALOG_TYPE_BUTTON_TYPE_OK
				{
					if (on_close) on_close(CELL_MSGDIALOG_BUTTON_OK);
				}
				else if (btn == 1) // CELL_MSGDIALOG_TYPE_BUTTON_TYPE_YESNO
				{
					if (on_close) on_close(type.default_cursor == 1 ? CELL_MSGDIALOG_BUTTON_NO : CELL_MSGDIALOG_BUTTON_YES);
				}
			}
			void Close(bool success) override
			{
				if (on_close) on_close(success ? CELL_MSGDIALOG_BUTTON_NONE : CELL_MSGDIALOG_BUTTON_INVALID);
			}
			void SetMsg(const std::string&) override {}
			void ProgressBarSetMsg(u32, const std::string&) override {}
			void ProgressBarReset(u32) override {}
			void ProgressBarInc(u32, u32) override {}
			void ProgressBarSetValue(u32, u32) override {}
			void ProgressBarSetLimit(u32, u32) override {}
		};
		callbacks.get_msg_dialog = []() -> std::shared_ptr<MsgDialogBase> { return std::make_shared<web_msg_dialog>(); };
		callbacks.get_osk_dialog = [] { return std::shared_ptr<OskDialogBase>{}; };
		callbacks.get_save_dialog = [] { return std::unique_ptr<SaveDialogBase>{}; };
		callbacks.get_sendmessage_dialog = [] { return std::shared_ptr<SendMessageDialogBase>{}; };
		callbacks.get_recvmessage_dialog = [] { return std::shared_ptr<RecvMessageDialogBase>{}; };
		callbacks.get_trophy_notification_dialog = [] { return std::unique_ptr<TrophyNotificationBase>{}; };
		callbacks.get_localized_string = [](localized_string_id, const char* fallback)
		{
			return fallback ? std::string{fallback} : std::string{};
		};
		callbacks.get_localized_u32string = [](localized_string_id, const char*) { return std::u32string{}; };
		callbacks.get_localized_setting = [](const cfg::_base*, u32) { return std::string{}; };
		callbacks.get_photo_path = [](std::string_view) { return std::string{}; };
		callbacks.play_sound = [](const std::string&, std::optional<f32>) {};
		callbacks.get_image_info = [](const std::string&, std::string&, s32&, s32&, s32&) { return false; };
		callbacks.get_scaled_image = [](const std::string&, s32, s32, s32&, s32&, u8*, bool) { return false; };
		callbacks.resolve_path = [](std::string_view path) { return std::string{path}; };
		callbacks.resolve_path_may_not_exist = [](std::string_view path) { return std::string{path}; };
		callbacks.get_font_dirs = [] { return std::vector<std::string>{}; };
		callbacks.on_install_pkgs = [](const std::vector<std::string>&) { return false; };
		callbacks.add_breakpoint = [](u32) {};
		callbacks.display_sleep_control_supported = [] { return false; };
		callbacks.enable_display_sleep = [](bool) {};
		callbacks.check_microphone_permissions = [] {};
		callbacks.make_video_source = [] { return std::unique_ptr<video_source>{}; };
		callbacks.enable_gamemode = [](bool) {};
		callbacks.get_database_config = [](const std::string&) { return std::string{}; };

		return callbacks;
	}
}

[[noreturn]] void report_fatal_error(std::string_view text, bool, bool)
{
	std::fprintf(stderr, "RPCS3 fatal error: %.*s\n", static_cast<int>(text.size()), text.data());
	notify_host_event("rpcs3-fatal", 1);
	std::abort();
}

// System.cpp uses this coordination helper while stopping and replacing real
// RPCS3 worker threads.  Qt's implementation additionally pumps GUI events;
// the browser runtime executes in a Worker and therefore needs only the
// original non-GUI wait path.  The interval is supplied by the caller and is
// unrelated to frame presentation.
void qt_events_aware_op(int repeat_duration_ms, std::function<bool()> wrapped_op)
{
	ensure(wrapped_op);

	while (!wrapped_op())
	{
		if (emscripten_is_main_runtime_thread())
		{
			for (;;)
			{
				std::function<void()> task;
				{
					std::lock_guard lock(s_host_task_mutex);
					if (s_host_tasks.empty())
					{
						break;
					}
					task = std::move(s_host_tasks.front());
					s_host_tasks.pop_front();
				}
				task();
			}
		}

		if (repeat_duration_ms == 0)
		{
			std::this_thread::yield();
		}
		else if (thread_ctrl::get_current())
		{
			thread_ctrl::wait_for(repeat_duration_ms * 1000);
		}
		else
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(repeat_duration_ms));
		}
	}
}

extern "C"
{
	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_init()
	{
		if (s_initialized.load())
		{
			return 1;
		}
		if (!initialize_storage())
		{
			return 0;
		}
		s_initialized = true;
#ifdef RPCS3_STATIC_TITLE_LINK
		if (const u32 count = rpcs3_web_register_static_title_blocks())
		{
			std::fprintf(stderr, "RPCS3 Web: registered %u statically linked PPU blocks (direct C-ABI HLE active)\n", count);
		}
#endif
#ifdef RPCS3_STATIC_SPU_LINK
		if (const u32 count = rpcs3_web_register_static_spu_blocks())
		{
			spu_web_register_mlaa_aot_hooks();
			std::fprintf(stderr, "RPCS3 Web: registered %u statically linked SPU programs\n", count);
			const u32 runner = static_cast<u32>(reinterpret_cast<uptr>(&rpcs3_spu_run_chain));
			const u32 wgsl_runner = static_cast<u32>(reinterpret_cast<uptr>(&rpcs3_spu_run_chain_wgsl));
			const u32 r1 = std::min(runner, wgsl_runner);
			const u32 r2 = std::max(runner, wgsl_runner);
			// Cover the static module table while keeping both runners strictly outside every span.
			constexpr u32 k_max_table_end = 0x100000u;
			u32 spans = 0;
			if (r1 > 1u && spu_web_register_chain_span_wgsl(1u, r1, runner, 0u, nullptr, false, wgsl_runner)) ++spans;
			if (r2 > r1 + 1u && spu_web_register_chain_span_wgsl(r1 + 1u, r2, runner, 0u, nullptr, false, wgsl_runner)) ++spans;
			if (k_max_table_end > r2 + 1u && spu_web_register_chain_span_wgsl(r2 + 1u, k_max_table_end, runner, 0u, nullptr, false, wgsl_runner)) ++spans;
			std::fprintf(stderr, "RPCS3 Web: registered %u static SPU chain runner spans (runner=%u wgsl=%u)\n", spans, runner, wgsl_runner);
		}
#endif

		Emu.SetCallbacks(make_web_callbacks());
		if (!s_log_listener)
		{
			s_log_listener = logs::make_file_listener("/opfs/cache/rpcs3/RPCS3.log", 32 * 1024 * 1024);
		}
		Emu.SetHasGui(false);
		Emu.SetHeadless(false);
		const video_renderer renderer = s_null_renderer ? video_renderer::null : video_renderer::webgpu;
		Emu.SetSupportedRenderers({renderer});
		Emu.SetDefaultRenderer(renderer);
		Emu.SetUsr("00000001");
		Emu.Init();
		notify_host_event("rpcs3-initialized", 0);
		return 1;
	}

	EMSCRIPTEN_KEEPALIVE s32 rpcs3_web_storage_state()
	{
		return s_storage_state;
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_install_firmware(const char* path)
	{
		return install_firmware(path);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_firmware_result()
	{
		return s_firmware_result;
	}

	// Direct backend: the RSX thread calls WebGPU itself (emdawnwebgpu) instead of shipping packets
	EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_direct_renderer(s32 enabled)
	{
		s_direct_renderer = enabled != 0;
	}
	// Direct backend counters as JSON (draws, programs, pipelines, uploads, surface ops, unsupported)
	EMSCRIPTEN_KEEPALIVE const char* rpcs3_web_direct_stats()
	{
		static std::string buffer;
		buffer = "{}";
		if (auto* render = dynamic_cast<WebGPUDirectGSRender*>(g_fxo->try_get<rsx::thread>()))
		{
			const auto& s = render->m_stats;
			buffer = fmt::format("{\"draws\":%llu,\"drawAttempts\":%llu,\"drawsSkipped\":%llu,\"drawsIncompleteTarget\":%llu,\"drawsConditionallyDisabled\":%llu,\"clears\":%llu,\"programs\":%llu,\"pipelines\":%llu,\"textureUploads\":%llu,\"textureInvalidations\":%llu,\"textureHits\":%llu,\"surfaceHits\":%llu,\"surfaceOps\":%llu,\"translationFailures\":%llu,\"unsupported\":%llu,\"unnormalizedTextureSlots\":%u,\"remappedColorPrograms\":%llu,\"bindGroupHits\":%llu,\"bindGroupCreates\":%llu,\"textureBindGroupHits\":%llu,\"textureBindGroupCreates\":%llu,\"preambleStateNs\":%llu,\"preambleHashNs\":%llu,\"preambleKeymapNs\":%llu,\"ringUploadBytes\":%llu,\"streamUploadBytes\":%llu,\"streamReuseHits\":%llu,\"indexUploadBytes\":%llu,\"uniformRingGrows\":%llu}",
				s.draws, s.draw_attempts, s.draws_skipped, s.draws_incomplete_target, s.draws_conditionally_disabled, s.clears, s.programs, s.pipelines, s.texture_uploads, s.texture_invalidations, s.texture_hits, s.surface_hits, s.surface_ops, s.translation_failures, s.unsupported, s.unnormalized_texture_slots, s.remapped_color_programs, s.bind_group_hits, s.bind_group_creates, s.texture_bind_group_hits, s.texture_bind_group_creates, s.preamble_state_ns, s.preamble_hash_ns, s.preamble_keymap_ns, s.ring_upload_bytes, s.stream_upload_bytes, s.stream_reuse_hits, s.index_upload_bytes, s.uniform_ring_grows);
		}
		return buffer.c_str();
	}
	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_rsx_spawn_flag_address()
	{
		return static_cast<u32>(reinterpret_cast<uptr>(&g_rpcs3_web_spawn_pending[0]));
	}
	EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_null_renderer(s32 enabled)
	{
		if (!s_initialized)
		{
			s_null_renderer = enabled != 0;
		}
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_firmware_progress()
	{
		return s_firmware_progress;
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_firmware_total()
	{
		return s_firmware_total;
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_has_firmware()
	{
		return s_initialized && fs::is_file(g_cfg_vfs.get_dev_flash() + "sys/external/liblv2.sprx");
	}

	EMSCRIPTEN_KEEPALIVE const char* rpcs3_web_dev_flash_path()
	{
		static std::string path;
		path = s_initialized ? g_cfg_vfs.get_dev_flash() : "";
		return path.c_str();
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_boot(const char* path)
	{
		if (!path || !*path || !s_initialized)
		{
			return static_cast<u32>(game_boot_result::invalid_file_or_folder);
		}

		Emu.SetForceBoot(true);
		if (!injected_pad::replaying())
		{
			injected_pad::reset_frame();
		}
		const std::string_view target(path);
		const bool rsx_capture = target.ends_with(".rrc") || target.ends_with(".rrc.gz") || target.ends_with(".rrc.zst");
		const game_boot_result result = rsx_capture
			? (Emu.BootRsxCapture(path) ? game_boot_result::no_errors : game_boot_result::invalid_file_or_folder)
			: Emu.BootGame(path, {}, true, cfg_mode::default_config);
		s_last_boot_result = static_cast<u32>(result);
		notify_host_event("rpcs3-boot-result", static_cast<u32>(result));
		return static_cast<u32>(result);
	}

	// Booting reads the disc image and waits on the threads it starts. Both of those need the
	// module thread's event loop -- one to resume a suspended read, the other to service the
	// thread creation Emscripten proxies there -- so booting on that thread deadlocks against
	// itself. On its own thread the event loop stays free and the host polls for the result.
	enum class boot_state : u32 { idle = 0, running = 1, finished = 2 };
	static atomic_t<u32> s_boot_state{static_cast<u32>(boot_state::idle)};

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_boot_begin(const char* path)
	{
		if (!path || !*path || !s_initialized)
		{
			return static_cast<u32>(game_boot_result::invalid_file_or_folder);
		}
		if (s_boot_state.load() == static_cast<u32>(boot_state::running))
		{
			return static_cast<u32>(game_boot_result::still_running);
		}

		s_boot_state = static_cast<u32>(boot_state::running);
		std::thread([boot_path = std::string(path)]()
		{
			// Keep asynchronous and synchronous boot format selection identical.
			rpcs3_web_boot(boot_path.c_str());
			s_boot_state = static_cast<u32>(boot_state::finished);
		}).detach();

		return static_cast<u32>(game_boot_result::no_errors);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_boot_finished()
	{
		return s_boot_state.load() == static_cast<u32>(boot_state::finished);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_boot_result()
	{
		return s_last_boot_result;
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_hold_ppu_at_entry(s32 enabled)
	{
		Emu.SetHoldAtEntry(enabled != 0);
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_ppu_aot_handoff(s32 enabled)
	{
		g_ppu_web_aot_entry_ready = 0;
		g_ppu_web_aot_step_request = 0;
		g_ppu_web_aot_step_complete = 0;
		g_ppu_web_aot_hold_entry = enabled != 0;
		g_ppu_web_aot_step_request.notify_all();
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_aot_entry_ready()
	{
		return g_ppu_web_aot_entry_ready;
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_aot_entry_ready_address()
	{
		return static_cast<u32>(reinterpret_cast<uptr>(&g_ppu_web_aot_entry_ready));
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_status()
	{
		return static_cast<u32>(Emu.GetStatus(false));
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_atomic_notify_reentry_probe()
	{
		atomic_t<u32> value{0};
		s_atomic_notify_watchdog_fired = false;
		s_atomic_notify_reentry_observed = false;
		atomic_wait_engine::set_wait_callback([](const void* data, u64 attempts, u64)
		{
			if (attempts == 1)
			{
				s_atomic_notify_reentry_observed = !s_atomic_notify_watchdog_fired.load(std::memory_order_acquire);
				atomic_wait_engine::notify_all(data);
				return false;
			}

			return true;
		});

		std::thread notifier([&value]
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
			s_atomic_notify_watchdog_fired.store(true, std::memory_order_release);
			value = 1;
			value.notify_all();
		});
		value.wait(0);
		notifier.join();
		atomic_wait_engine::set_wait_callback(nullptr);
		return s_atomic_notify_reentry_observed;
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_sparse_vm_probe()
	{
		constexpr u32 base = 0x60000000;
		constexpr u32 page_size = 0x1000;
		constexpr u32 transfer_address = base + page_size - 0x100;
		constexpr u32 transfer_size = 0x400;
		if (vm::web_base(base) || vm::web_base(base + page_size))
		{
			return 0;
		}

		u8* first = static_cast<u8*>(std::aligned_alloc(page_size, page_size));
		u8* second = static_cast<u8*>(std::aligned_alloc(page_size, page_size));
		if (!first || !second)
		{
			std::free(first);
			std::free(second);
			return 0;
		}

		u8* const higher = reinterpret_cast<uptr>(first) > reinterpret_cast<uptr>(second) ? first : second;
		u8* const lower = higher == first ? second : first;
		vm::web_map(base, page_size, higher);
		vm::web_map(base + page_size, page_size, lower);
		const u64 first_version = vm::web_page_version_sum(base, page_size);
		const u64 second_version = vm::web_page_version_sum(base + page_size, page_size);

		std::array<u8, transfer_size> input{};
		std::array<u8, transfer_size> output{};
		for (u32 index = 0; index < transfer_size; ++index)
		{
			input[index] = static_cast<u8>((index * 37 + 11) & 0xff);
		}

		const bool fragmented = !vm::web_is_contiguous(transfer_address, transfer_size);
		const bool wrote = vm::web_copy_range(transfer_address, input.data(), transfer_size, true);
		if (fragmented && wrote)
		{
			rsx::dma_manager{}.copy_from_guest(output.data(), transfer_address, transfer_size);
		}
		const u32 result = fragmented && wrote &&
			vm::web_page_version_sum(base, page_size) == first_version + 1 &&
			vm::web_page_version_sum(base + page_size, page_size) == second_version + 1 &&
			input == output;
		vm::web_unmap(base, page_size * 2);
		std::free(first);
		std::free(second);
		return result;
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_vm_page_table_address()
	{
		return static_cast<u32>(reinterpret_cast<uptr>(vm::g_web_pages.data()));
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_vm_write_page_table_address()
	{
		return static_cast<u32>(reinterpret_cast<uptr>(vm::g_web_write_pages.data()));
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_versions_address()
	{
		return static_cast<u32>(reinterpret_cast<uptr>(vm::g_web_page_versions.data()));
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_vm_store_metadata_address()
	{
		static_assert(sizeof(vm::g_pages[0]) == 1 && sizeof(vm::g_web_spu_waiter_addr[0]) == 4);
		static const ppu_wasm_store_metadata data{
			static_cast<u32>(reinterpret_cast<uptr>(vm::g_pages.data())),
			static_cast<u32>(reinterpret_cast<uptr>(vm::g_web_spu_waiter_addr.data())),
			static_cast<u32>(reinterpret_cast<uptr>(&vm::g_web_rsx_wait_raddr)),
			static_cast<u32>(reinterpret_cast<uptr>(&g_ppu_web_watch_address)),
			static_cast<u32>(reinterpret_cast<uptr>(&s_ppu_web_watch_toc_thread)),
		};
		return static_cast<u32>(reinterpret_cast<uptr>(&data));
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_vm_commit_executable_store(u32 addr, u32 size)
	{
		vm::web_note_write_addr(addr, size);
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_vm_notify_store_line(u32 line)
	{
		vm::web_notify_spu_waiter(line);
	}



	EMSCRIPTEN_KEEPALIVE u8 rpcs3_web_vm_read8_raw(u32 addr)
	{
		return read_guest_raw<u8>(addr);
	}

	EMSCRIPTEN_KEEPALIVE u16 rpcs3_web_vm_read16_raw(u32 addr)
	{
		return read_guest_raw<u16>(addr);
	}

	// Raw SPU problem state is MMIO, not memory: the guest PPU enqueues MFC
	// proxy commands and polls status through these registers, which the
	// desktop routes through spu_thread::read_reg/write_reg (see
	// ppu_read_mmio_aware_u32). The problem-state pages are never backed in
	// the web page table, so guest accesses land in this fallback; the LS
	// range below them stays on the normal mapped path. Values cross the
	// boundary in the same byte order read_guest_raw returns for mapped
	// memory, so register values are byte-swapped in each direction.
	bool read_raw_spu_problem_state(u32 addr, u32& value)
	{
		if (addr < RAW_SPU_BASE_ADDR ||
			(addr - RAW_SPU_BASE_ADDR) % RAW_SPU_OFFSET < RAW_SPU_PROB_OFFSET)
			return false;
		const auto thread = idm::get_unlocked<named_thread<spu_thread>>(
			spu_thread::find_raw_spu((addr - RAW_SPU_BASE_ADDR) / RAW_SPU_OFFSET));
		if (!thread)
			return false;
		u32 reg = 0;
		if (!thread->read_reg(addr, reg))
			return false;
		value = std::byteswap(reg);
		return true;
	}

	bool write_raw_spu_problem_state(u32 addr, u32 value)
	{
		if (addr < RAW_SPU_BASE_ADDR ||
			(addr - RAW_SPU_BASE_ADDR) % RAW_SPU_OFFSET < RAW_SPU_PROB_OFFSET)
			return false;
		const auto thread = idm::get_unlocked<named_thread<spu_thread>>(
			spu_thread::find_raw_spu((addr - RAW_SPU_BASE_ADDR) / RAW_SPU_OFFSET));
		if (!thread)
			return false;
		return thread->write_reg(addr, std::byteswap(value));
	}

	// MMIO entry points for AOT functions the translator flagged as potential
	// raw SPU problem-state accesses (desktop: ppu_read/write_mmio_aware_u32).
	// Same byte-order convention as the raw helpers below.
	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_vm_mmio_read32(uptr /*base*/, u32 addr)
	{
		if (u32 value; read_raw_spu_problem_state(addr, value))
			return value;
		return read_guest_raw<u32>(addr);
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_vm_mmio_write32(uptr /*base*/, u32 addr, u32 value)
	{
		if (write_raw_spu_problem_state(addr, value))
			return;
		write_guest_raw(addr, value);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_vm_read32_raw(u32 addr)
	{
		if (u32 value; read_raw_spu_problem_state(addr, value))
			return value;
		return read_guest_raw<u32>(addr);
	}

	EMSCRIPTEN_KEEPALIVE u64 rpcs3_web_vm_read64_raw(u32 addr)
	{
		return read_guest_raw<u64>(addr);
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_vm_read128_raw(u32 addr, web_v128* output)
	{
		if (output)
		{
			*output = read_guest_raw<web_v128>(addr);
		}
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_vm_write8_raw(u32 addr, u8 value)
	{
		write_guest_raw(addr, value);
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_vm_write16_raw(u32 addr, u16 value)
	{
		write_guest_raw(addr, value);
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_vm_write32_raw(u32 addr, u32 value)
	{
		if (write_raw_spu_problem_state(addr, value))
			return;
		write_guest_raw(addr, value);
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_vm_write64_raw(u32 addr, u64 value)
	{
		write_guest_raw(addr, value);
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_vm_write64_with_pc(u32 addr, u64 value, u32 instruction_pc)
	{
		write_guest_raw(addr, value, instruction_pc);
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_vm_write128_parts(u32 addr, u64 first, u64 second)
	{
		if ((addr & 127) <= 112 && !g_ppu_web_watch_address.load() && !s_ppu_web_watch_toc_thread.load()) [[likely]]
		{
			if (u8* page = vm::g_web_pages[addr >> 12]) [[likely]]
			{
				const std::array words{first, second};
				std::memcpy(page + (addr & 0xfff), words.data(), sizeof(words));
				vm::web_note_write_addr(addr, sizeof(words));
				return;
			}
		}
		// Keep each original write visible to diagnostics, and retain the
		// split-store behavior for accesses across reservation lines.
		write_guest_raw(addr, first);
		write_guest_raw(addr + 8, second);
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_vm_write128_raw(u32 addr, const web_v128* value)
	{
		if (value)
		{
			write_guest_raw(addr, *value);
		}
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_vm_zero_cache_line(u32 addr)
	{
		constexpr u32 line_size = 128;
		addr &= -line_size;
		if (!g_ppu_web_watch_address.load() && !s_ppu_web_watch_toc_thread.load()) [[likely]]
		{
			if (u8* page = vm::g_web_pages[addr >> 12]) [[likely]]
			{
				std::memset(page + (addr & 0xfff), 0, line_size);
				vm::web_note_write_addr(addr, line_size);
				return;
			}
		}

		for (u32 offset = 0; offset < line_size; offset += sizeof(u64))
		{
			write_guest_raw(addr + offset, u64{0});
		}
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_aot_create_context(u32 entry, u32 rtoc, u32 tls)
	{
		if (s_aot_context_thread)
		{
			return acquire_main_ppu();
		}

		const u32 context = acquire_main_ppu();
		if (!context) return 0;
		auto expected = static_cast<ppu_thread*>(s_aot_context_thread.get());
		atomic_t<u32> complete{0};
		(*s_aot_context_thread)([expected, entry, rtoc, tls, &complete]
		{
			expected->cia = entry;
			expected->gpr[2] = rtoc;
			expected->gpr[13] = tls;
			expected->stop_flag_removal_protection = true;
			expected->state -= cpu_flag::notify;
			complete.release(1);
			complete.notify_one();
		});
		expected->state += cpu_flag::notify;
		expected->notify();
		while (!complete)
		{
			complete.wait(0);
		}
		return context;
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_aot_acquire_main()
	{
		const u32 context = acquire_main_ppu();
		if (!context) return 0;
		if (g_ppu_web_aot_entry_ready)
		{
			return context;
		}

		auto expected = static_cast<ppu_thread*>(s_aot_context_thread.get());
		atomic_t<u32> complete{0};
		(*s_aot_context_thread)([expected, &complete]
		{
			expected->stop_flag_removal_protection = true;
			expected->state -= cpu_flag::notify;
			complete.release(1);
			complete.notify_one();
		});
		expected->state += cpu_flag::notify;
		expected->notify();
		while (!complete)
		{
			complete.wait(0);
		}
		return context;
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_aot_release(u32 context)
	{
		if (!aot_context(context) || s_aot_slice_active)
		{
			return 0;
		}
		s_aot_context_thread.reset();
		return 1;
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_aot_pc(u32 context)
	{
		const auto expected = aot_context(context);
		return expected ? expected->cia : 0;
	}

	EMSCRIPTEN_KEEPALIVE u64 rpcs3_web_ppu_aot_gpr(u32 context, u32 index)
	{
		const auto expected = aot_context(context);
		return expected && index < std::size(expected->gpr) ? expected->gpr[index] : 0;
	}

	EMSCRIPTEN_KEEPALIVE u64 rpcs3_web_ppu_aot_lr(u32 context)
	{
		const auto expected = aot_context(context);
		return expected ? expected->lr : 0;
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_aot_state(u32 context)
	{
		const auto expected = aot_context(context);
		return expected ? static_cast<u32>(+expected->state) : umax;
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_aot_terminal(u32 context)
	{
		const auto expected = aot_context(context);
		return !expected || is_stopped(expected->state);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_aot_set_pc(u32 context, u32 pc)
	{
		const auto expected = aot_context(context);
		if (!expected || !s_aot_slice_active) return 0;
		expected->cia = pc;
		return 1;
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_aot_check(u32 context, u32 pc)
	{
		const auto expected = aot_context(context);
		if (!expected || !s_aot_slice_active) return 1;
		expected->cia = pc;
		return is_stopped(expected->state);
	}

	// Direct dispatch: compiled blocks registered in the wasm function table run on the owning PPU pthread.
	// These are the imports the compiled modules bind to; they mirror the native link table entries.
	EMSCRIPTEN_KEEPALIVE void rpcs3_web_ppu_aot_register_many(u32 pairs, u32 count)
	{
		ppu_web_aot_register(reinterpret_cast<const u32*>(static_cast<uptr>(pairs)), count);
	}

	// How many distinct compiled blocks this run has entered (diagnostic)
	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_blocks_used()
	{
		return static_cast<u32>(ppu_web_blocks_used());
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_ppu_profile_blocks(u32 enabled)
	{
		ppu_web_profile_blocks(enabled != 0);
	}

	// The guest addresses this run entered, as a bitmap over 4-byte slots (build-ppu-aot-profile.mjs)
	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_used_blocks(u32* out, u32 max)
	{
		return ppu_web_copy_used(out, max);
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_ppu_set_block_base(u32 base)
	{
		ppu_web_set_block_base(base);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_aot_exec_base()
	{
		return static_cast<u32>(reinterpret_cast<uptr>(ppu_web_aot_exec_base()));
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_aot_registered(u32 addr)
	{
		return ppu_web_aot_registered(addr);
	}

	EMSCRIPTEN_KEEPALIVE u64 rpcs3_web_ppu_aot_dispatches()
	{
		return g_ppu_web_aot_dispatch_count.load();
	}

	// __check: ppu_check
	EMSCRIPTEN_KEEPALIVE void rpcs3_web_ppu_direct_check(uintptr_t thread, u64 addr)
	{
		auto& ppu = *reinterpret_cast<ppu_thread*>(thread);
		ppu.cia = ::narrow<u32>(addr);
		static_cast<void>(ppu.test_stopped());
	}

	// __error: ppu_error sets cia and falls back to the interpreter, which the thread loop does on return
	EMSCRIPTEN_KEEPALIVE void rpcs3_web_ppu_direct_error(uintptr_t thread, u64 addr, u32 /*op*/)
	{
		auto& ppu = *reinterpret_cast<ppu_thread*>(thread);
		ppu.cia = ::narrow<u32>(addr);
	}

	// __ppu_trap: ppu_trap (renamed from __trap to avoid colliding with compiler-rt's __trap())
	EMSCRIPTEN_KEEPALIVE void rpcs3_web_ppu_direct_trap(uintptr_t thread, u64 addr)
	{
		ppu_trap(*reinterpret_cast<ppu_thread*>(thread), addr);
	}

	// __syscall: ppu_execute_syscall (cia already stored by the compiled block)
	EMSCRIPTEN_KEEPALIVE void rpcs3_web_ppu_direct_syscall(uintptr_t thread, u64 code)
	{
		ppu_execute_syscall(*reinterpret_cast<ppu_thread*>(thread), code);
	}

	// __hle_bridge: executes hook/HLE/PRX step(s) at ppu.cia and returns the next AOT table index in-instance (or 0 to unwind)
	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_direct_hle_bridge(uintptr_t thread, uintptr_t base)
	{
		return ppu_web_direct_hle_bridge(
			*reinterpret_cast<ppu_thread*>(thread),
			reinterpret_cast<const void*>(base));
	}

	// __hle_call_fnid: executes a .sceStub.text import call directly by .lib.stub faddr and returns 0 when continuing at return_pc
	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_direct_hle_fnid(uintptr_t thread, u32 faddr, u32 fnid, u32 return_pc)
	{
		return ppu_web_direct_hle_fnid(
			*reinterpret_cast<ppu_thread*>(thread),
			faddr,
			fnid,
			return_pc);
	}

	// __lv1call has no native binding; the interpreter executes the SC instruction at the stored cia
	EMSCRIPTEN_KEEPALIVE void rpcs3_web_ppu_direct_lv1call(uintptr_t /*thread*/, u64 /*code*/)
	{
	}

	EMSCRIPTEN_KEEPALIVE u64 rpcs3_web_ppu_direct_get_tb()
	{
		return get_timebased_time();
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_direct_lwarx(uintptr_t thread, u64 addr)
	{
		return ppu_lwarx(*reinterpret_cast<ppu_thread*>(thread), static_cast<u32>(addr));
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_direct_lwarx_at(uintptr_t thread, u64 addr, u64 source_pc)
	{
		return ppu_lwarx_at(*reinterpret_cast<ppu_thread*>(thread), static_cast<u32>(addr), static_cast<u32>(source_pc));
	}

	EMSCRIPTEN_KEEPALIVE u64 rpcs3_web_ppu_direct_ldarx(uintptr_t thread, u64 addr)
	{
		return ppu_ldarx(*reinterpret_cast<ppu_thread*>(thread), static_cast<u32>(addr));
	}

	EMSCRIPTEN_KEEPALIVE u64 rpcs3_web_ppu_direct_ldarx_at(uintptr_t thread, u64 addr, u64 source_pc)
	{
		return ppu_ldarx_at(*reinterpret_cast<ppu_thread*>(thread), static_cast<u32>(addr), static_cast<u32>(source_pc));
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_direct_stwcx(uintptr_t thread, u64 addr, u32 value)
	{
		return ppu_stwcx(*reinterpret_cast<ppu_thread*>(thread), static_cast<u32>(addr), value);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_direct_stdcx(uintptr_t thread, u64 addr, u64 value)
	{
		return ppu_stdcx(*reinterpret_cast<ppu_thread*>(thread), static_cast<u32>(addr), value);
	}

	// Direct SPU dispatch: the imports of compiled SPU blocks, mirroring the helpers the native
	// LLVM recompiler binds (SPULLVMRecompiler.cpp exec_*), running on the owning SPU pthread.
	EMSCRIPTEN_KEEPALIVE void rpcs3_web_spu_aot_register_many(u32 pairs, u32 count)
	{
		spu_web_aot_register(reinterpret_cast<const u32*>(static_cast<uptr>(pairs)), count);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_aot_register_overlay(u32 words, u32 count)
	{
		return spu_web_aot_register_overlay(reinterpret_cast<const u32*>(static_cast<uptr>(words)), count);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_aot_overlays_linked()
	{
		return spu_web_aot_overlays_linked();
	}

#ifdef RPCS3_WEB_JSPI
	EMSCRIPTEN_KEEPALIVE void rpcs3_web_spu_wgsl_register(u32 pairs, u32 count)
	{
		spu_web_wgsl_register(reinterpret_cast<const u32*>(static_cast<uptr>(pairs)), count);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_wgsl_dispatches()
	{
		return spu_web_wgsl_dispatch_count();
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_wgsl_regions()
	{
		return spu_web_wgsl_region_count();
	}

	EMSCRIPTEN_KEEPALIVE u64 rpcs3_web_spu_wgsl_instructions()
	{
		return spu_web_wgsl_instruction_count();
	}
#endif

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_register_chain_span(u32 begin, u32 end, u32 runner)
	{
		return spu_web_register_chain_span(begin, end, runner);
	}

	// ABI 1 promises that dispatch/patchpoint bindings only return and the
	// dispatcher-address binding returns zero. AOT can erase those markers.
	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_dispatch_marker_abi()
	{
		return 1;
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_register_chain_span_v3(u32 begin, u32 end, u32 runner, u32 profile_runner, const u32* region_runners)
	{
		return spu_web_register_chain_span_v3(begin, end, runner, profile_runner, region_runners);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_register_chain_span_v4(u32 begin, u32 end, u32 runner, u32 profile_runner, const u32* region_runners)
	{
		return spu_web_register_chain_span_v3(begin, end, runner, profile_runner, region_runners);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_register_chain_span_v5(u32 begin, u32 end, u32 runner, u32 profile_runner, const u32* region_runners)
	{
		return spu_web_register_chain_span_v5(begin, end, runner, profile_runner, region_runners);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_register_chain_span_wgsl(u32 begin, u32 end, u32 runner, u32 profile_runner, const u32* region_runners, u32 region_handoff, u32 wgsl_runner)
	{
		return spu_web_register_chain_span_wgsl(begin, end, runner, profile_runner, region_runners, region_handoff != 0, wgsl_runner);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_register_chain_span_v2(u32 begin, u32 end, u32 runner, u32 profile_runner)
	{
		return spu_web_register_chain_span_v2(begin, end, runner, profile_runner);
	}

	EMSCRIPTEN_KEEPALIVE const char* rpcs3_web_spu_chain_edge_report()
	{
		static std::string report;
		report = spu_web_chain_edge_report();
		return report.c_str();
	}

	EMSCRIPTEN_KEEPALIVE const char* rpcs3_web_ppu_hle_catalog()
	{
		static const std::string catalog = []
		{
			ppu_module_manager::initialize_modules();
			return ppu_module_manager::aot_hle_catalog();
		}();
		return catalog.c_str();
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_ppu_register_instance_span(u32 begin, u32 end)
	{
		ppu_web_register_instance_span(begin, end);
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_ppu_batched_diagnostics_enable(u32 enabled)
	{
		ppu_web_batched_diagnostics_enable(enabled != 0);
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_ppu_boundary_history_enable(u32 enabled)
	{
		ppu_web_boundary_history_enable(enabled != 0);
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_spu_dispatch_cache_enable(u32 enabled)
	{
		spu_web_dispatch_cache_enable(enabled != 0);
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_spu_execution_slices_enable(u32 enabled)
	{
		spu_web_execution_slices_enable(enabled != 0);
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_spu_dispatch_profile_enable()
	{
		spu_web_dispatch_profile_enable();
	}

	EMSCRIPTEN_KEEPALIVE const char* rpcs3_web_spu_dispatch_profile_report()
	{
		static std::string report;
		report = spu_web_dispatch_profile_report();
		return report.c_str();
	}

	EMSCRIPTEN_KEEPALIVE u64 rpcs3_web_spu_aot_dispatches()
	{
		return spu_web_aot_dispatch_count();
	}

	// SPU wasm recompiler self-test over an SPU cache image (see spu_web_wasm_selftest)
	EMSCRIPTEN_KEEPALIVE const char* rpcs3_web_spu_wasm_selftest(const u8* cache, u32 size)
	{
		static std::string report;
		report = spu_web_wasm_selftest(cache, size);
		return report.c_str();
	}

	EMSCRIPTEN_KEEPALIVE const char* rpcs3_web_spu_hot_report()
	{
		static std::string report;
		report = spu_web_hot_report();
		return report.c_str();
	}

	// Misses at an unlisted block start before the recompilers compile it (default 256)
	EMSCRIPTEN_KEEPALIVE void rpcs3_web_spu_set_hot_threshold(u32 misses)
	{
		g_spu_web_hot_threshold = misses ? misses : 256;
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_strict_aot(s32 enabled)
	{
		g_web_strict_aot = enabled != 0;
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_spu_interp_fallback(s32 enabled)
	{
		g_spu_web_allow_interp_fallback = enabled != 0;
	}

	// Hot module registry (rpcs3_web_spu_hot_sync places entries [placed, count) in a worker's table)
	EMSCRIPTEN_KEEPALIVE void rpcs3_web_spu_set_hot_table_base(u32 base)
	{
		spu_web_set_hot_table_base(base);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_hot_table_base()
	{
		return spu_web_hot_table_base();
	}

	// The function table region both runtime tiers allocate their indices from
	EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_hot_table_base(u32 base)
	{
		web_hot_table_set_base(base);
		if (!spu_web_hot_table_base())
		{
			spu_web_set_hot_table_base(base);
		}
	}

	// One past the last index the runtime tiers may use; a worker reserves this whole span before it
	// runs a PPU thread, because compiled blocks reach each other through the table
	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_hot_table_limit()
	{
		return web_hot_table_limit();
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_hot_table_base()
	{
		return web_hot_table_base();
	}

	// Placed in every reserved slot no compiled block occupies: the caller stored the target address
	// in cia, so returning hands the block back to the dispatcher (PPUTranslator::WasmCallThroughTable)
	// after committing the incoming r0..r2 arguments to the PPU thread state.
	EMSCRIPTEN_KEEPALIVE void rpcs3_web_ppu_direct_unplaced(void*, void* thread_ptr, u64, void*, u64 r0, u64 r1, u64 r2)
	{
		if (auto* ppu = static_cast<ppu_thread*>(thread_ptr))
		{
			ppu->gpr[0] = r0;
			ppu->gpr[1] = r1;
			ppu->gpr[2] = r2;
		}
	}

	// Library calls the WebAssembly backend emits for intrinsics it cannot lower to an instruction.
	// The offline bundles link Emscripten's own archives for these; a side module built in the browser
	// imports them instead, so it shares the runtime's copy rather than carrying one per block.
	EMSCRIPTEN_KEEPALIVE double rpcs3_web_libcall_fma(double a, double b, double c)
	{
		return std::fma(a, b, c);
	}

	EMSCRIPTEN_KEEPALIVE float rpcs3_web_libcall_fmaf(float a, float b, float c)
	{
		return std::fmaf(a, b, c);
	}

	EMSCRIPTEN_KEEPALIVE double rpcs3_web_libcall_fmod(double a, double b)
	{
		return std::fmod(a, b);
	}

	EMSCRIPTEN_KEEPALIVE float rpcs3_web_libcall_fmodf(float a, float b)
	{
		return std::fmodf(a, b);
	}

	EMSCRIPTEN_KEEPALIVE void* rpcs3_web_libcall_memcpy(void* dst, const void* src, usz size)
	{
		return std::memcpy(dst, src, size);
	}

	EMSCRIPTEN_KEEPALIVE void* rpcs3_web_libcall_memmove(void* dst, const void* src, usz size)
	{
		return std::memmove(dst, src, size);
	}

	EMSCRIPTEN_KEEPALIVE void* rpcs3_web_libcall_memset(void* dst, int value, usz size)
	{
		return std::memset(dst, value, size);
	}

	EMSCRIPTEN_KEEPALIVE int rpcs3_web_libcall_memcmp(const void* a, const void* b, usz size)
	{
		return std::memcmp(a, b, size);
	}

	// PPU runtime tier: RPCS3's PPUTranslator running in the compiler workers
	// (web/host/rpcs3_ppu_llvm_main.cpp, driven by web/public/rpcs3-spu-llvm.mjs)
	EMSCRIPTEN_KEEPALIVE void rpcs3_web_ppu_llvm_set_enabled(s32 enabled)
	{
		ppu_web_jit_set_enabled(enabled != 0);
	}

	// Select the production PPU backend. AOT is fail-closed: an uncovered block
	// suspends for compilation and aborts if it cannot be registered.
	EMSCRIPTEN_KEEPALIVE void rpcs3_web_ppu_set_backend(s32 aot, s32 fail_closed)
	{
		ppu_web_codegen_configure(aot != 0, fail_closed != 0);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_codegen_backend()
	{
		return ppu_web_codegen_backend();
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_codegen_fail_closed()
	{
		return ppu_web_codegen_fail_closed();
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_codegen_semantics_version()
	{
		return ppu_web_codegen_semantics_version();
	}

	// Interpreter entries into an uncompiled block before the tier is asked for it (default 64)
	EMSCRIPTEN_KEEPALIVE void rpcs3_web_ppu_llvm_set_threshold(u32 misses)
	{
		ppu_web_jit_set_threshold(misses);
	}

	// Function table entries the tier may claim above the bundles. Every worker running a PPU thread
	// reserves the whole span, so it is a per-worker cost; a run that fills it leaves the rest
	// interpreted. Applied before boot.
	EMSCRIPTEN_KEEPALIVE void rpcs3_web_ppu_llvm_set_capacity(u32 entries)
	{
		ppu_web_jit_set_capacity(entries);
	}

	// JS declares which exec module the startup AOT bundle placed, so a later
	// exec load can be told apart from the placed module's blocks.
	EMSCRIPTEN_KEEPALIVE void rpcs3_web_ppu_aot_declare_exec_module(const char* sha1_hex)
	{
		extern void ppu_web_recomp_declare_placed_exec(const char* sha1_hex);
		ppu_web_recomp_declare_placed_exec(sha1_hex);
	}

	EMSCRIPTEN_KEEPALIVE s32 rpcs3_web_ppu_llvm_poll()
	{
		return ppu_web_jit_poll();
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_llvm_slot_addr(u32 i)
	{
		return ppu_web_jit_slot_addr(i);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_llvm_slot_size(u32 i)
	{
		return ppu_web_jit_slot_size(i);
	}

	EMSCRIPTEN_KEEPALIVE const u8* rpcs3_web_ppu_llvm_slot_code(u32 i)
	{
		return ppu_web_jit_slot_code(i);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_llvm_slot_attr(u32 i)
	{
		return ppu_web_jit_slot_attr(i);
	}

	// The compiler worker's answer: side module bytes from malloc (the waiting PPU JIT thread
	// registers and frees them), or null with size 0 on failure
	EMSCRIPTEN_KEEPALIVE void rpcs3_web_ppu_llvm_slot_finish(u32 i, u8* bytes, u32 size, u32 memory_size, u32 memory_align, u32 table_size, u32 imports_table)
	{
		ppu_web_jit_slot_finish(i, bytes, size, memory_size, memory_align, table_size, imports_table);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_hot_count()
	{
		return ppu_web_jit_count();
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_ppu_hot_info(u32 i, u64* out)
	{
		ppu_web_jit_info(i, out);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_hot_find_entry(u32 target_index, u64* out)
	{
		return ppu_web_jit_find_entry(target_index, out);
	}

	EMSCRIPTEN_KEEPALIVE const char* rpcs3_web_ppu_jit_report()
	{
		static std::string report;
		report = ppu_web_jit_report();
		return report.c_str();
	}

	EMSCRIPTEN_KEEPALIVE u64 rpcs3_web_ppu_hle_hooks()
	{
		return g_ppu_web_hle_hook_count.load();
	}

	EMSCRIPTEN_KEEPALIVE u64 rpcs3_web_ppu_direct_hle_calls()
	{
		return ppu_web_direct_hle_call_count();
	}

	EMSCRIPTEN_KEEPALIVE u64 rpcs3_web_ppu_unregistered_hle_calls()
	{
		return g_ppu_web_unregistered_hle_calls.load(std::memory_order_relaxed);
	}

	EMSCRIPTEN_KEEPALIVE u64 rpcs3_web_ppu_firmware_hle_calls()
	{
		return g_ppu_web_firmware_hle_call_count.load(std::memory_order_relaxed);
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_recomp_set_enabled(s32 enabled)
	{
		ppu_web_auto_recomp_set_enabled(enabled != 0);
	}

	EMSCRIPTEN_KEEPALIVE s32 rpcs3_web_recomp_poll()
	{
		return ppu_web_recomp_poll();
	}

	EMSCRIPTEN_KEEPALIVE const u8* rpcs3_web_recomp_slot_data()
	{
		return ppu_web_recomp_slot_data();
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_recomp_slot_size()
	{
		return ppu_web_recomp_slot_size();
	}

	EMSCRIPTEN_KEEPALIVE const char* rpcs3_web_recomp_slot_name()
	{
		return ppu_web_recomp_slot_name();
	}

	EMSCRIPTEN_KEEPALIVE const char* rpcs3_web_recomp_slot_sha1()
	{
		return ppu_web_recomp_slot_sha1();
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_recomp_slot_seg0()
	{
		return ppu_web_recomp_slot_seg0();
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_recomp_slot_is_firmware()
	{
		return ppu_web_recomp_slot_is_firmware();
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spurs_taskset_hle_creations(u32 with_attribute)
	{
		return (with_attribute ? g_spurs_taskset_attribute_hle_creations : g_spurs_taskset_hle_creations).load(std::memory_order_relaxed);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spurs_job_chain_hle_creations()
	{
		return g_spurs_job_chain_hle_creations.load(std::memory_order_relaxed);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spurs_hle_initializations()
	{
		return g_spurs_hle_initializations.load(std::memory_order_relaxed);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spurs_hle_finalizations()
	{
		return g_spurs_hle_finalizations.load(std::memory_order_relaxed);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_recomp_slot_stage_spurs_init(u32 size, u32 system_segment, u32 system_offset,
		u32 kernel1_segment, u32 kernel1_offset, u32 kernel2_segment, u32 kernel2_offset,
		u32 handler_segment, u32 handler_offset, u32 helper_segment, u32 helper_offset,
		u32 default_segment, u32 default_offset, u32 system_id_segment, u32 system_id_offset, u32 stop_segment, u32 stop_offset)
	{
		return ppu_web_recomp_slot_stage_spurs_init(size, system_segment, system_offset,
			kernel1_segment, kernel1_offset, kernel2_segment, kernel2_offset, handler_segment, handler_offset,
			helper_segment, helper_offset, default_segment, default_offset, system_id_segment, system_id_offset, stop_segment, stop_offset);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_recomp_slot_finish_spurs(u32 size, u32 policy_segment, u32 policy_offset,
		u32 class_segment, u32 class_offset, u32 shutdown_segment, u32 shutdown_offset, u32 exception_segment, u32 exception_offset,
		u32 exit_code_size, u32 exit_code_segment, u32 exit_code_offset,
		u32 job_size, u32 job_segment, u32 job_offset, u32 job_class_segment, u32 job_class_offset,
		u32 job_exception_segment, u32 job_exception_offset)
	{
		return ppu_web_recomp_slot_finish_spurs(size, policy_segment, policy_offset, class_segment, class_offset,
			shutdown_segment, shutdown_offset, exception_segment, exception_offset, exit_code_size, exit_code_segment,
			exit_code_offset, job_size, job_segment, job_offset, job_class_segment, job_class_offset,
			job_exception_segment, job_exception_offset);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_recomp_slot_finish_spurs_taskset(u32 size, u32 policy_segment, u32 policy_offset,
		u32 class_segment, u32 class_offset, u32 shutdown_segment, u32 shutdown_offset, u32 exception_segment, u32 exception_offset,
		u32 exit_code_size, u32 exit_code_segment, u32 exit_code_offset)
	{
		return ppu_web_recomp_slot_finish_spurs(size, policy_segment, policy_offset, class_segment, class_offset,
			shutdown_segment, shutdown_offset, exception_segment, exception_offset, exit_code_size, exit_code_segment,
			exit_code_offset, 0, 0, 0, 0, 0, 0, 0);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_recomp_register_shard(
		const u8* wasm_bytes,
		u32 wasm_size,
		u32 memory_size,
		u32 memory_align,
		u32 table_size,
		u32 imports_table,
		const u32* guest_rel_pairs,
		u32 pair_count,
		u32 shard_seg0)
	{
		return ppu_web_recomp_register_shard(
			wasm_bytes, wasm_size, memory_size, memory_align, table_size, imports_table, guest_rel_pairs, pair_count, shard_seg0);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_audio_ring_address()
	{
		return static_cast<u32>(reinterpret_cast<uptr>(&emu::host::services().audio_ring()));
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_audio_pull_f32(f32* dst, u32 frames, u32 channels)
	{
		return emu::host::services().pull_audio_frames(dst, frames, channels);
	}

	EMSCRIPTEN_KEEPALIVE u64 rpcs3_web_resc_flips()
	{
		return emu::host::services().display_upscale().resc_flips.load(std::memory_order_relaxed);
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_recomp_slot_finish(u32 ok)
	{
		ppu_web_recomp_slot_finish(ok);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_hot_count()
	{
		return spu_web_hot_count();
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_hot_index(u32 i)
	{
		return spu_web_hot_index(i);
	}

	EMSCRIPTEN_KEEPALIVE const u8* rpcs3_web_spu_hot_bytes(u32 i)
	{
		return spu_web_hot_bytes(i);
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_spu_hot_info(u32 i, u32* out)
	{
		spu_web_hot_info(i, out);
	}

	// LLVM tier (web/public/rpcs3-spu-llvm.mjs drives the compiler workers from the module thread)
	EMSCRIPTEN_KEEPALIVE void rpcs3_web_spu_llvm_set_enabled(s32 enabled)
	{
		spu_web_llvm_set_enabled(enabled != 0);
	}

	EMSCRIPTEN_KEEPALIVE s32 rpcs3_web_spu_llvm_poll()
	{
		return spu_web_llvm_poll();
	}

	EMSCRIPTEN_KEEPALIVE const u8* rpcs3_web_spu_llvm_slot_ls(u32 i)
	{
		return spu_web_llvm_slot_ls(i);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_llvm_slot_pc(u32 i)
	{
		return spu_web_llvm_slot_pc(i);
	}

	// The compiler worker's answer: side module bytes from malloc (the waiting SPU LLVM worker thread
	// registers and frees them), or null with size 0 on failure
	EMSCRIPTEN_KEEPALIVE void rpcs3_web_spu_llvm_slot_finish(u32 i, u8* bytes, u32 size, u32 memory_size, u32 memory_align, u32 table_size, u32 imports_table)
	{
		spu_web_llvm_slot_finish(i, bytes, size, memory_size, memory_align, table_size, imports_table);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_hot_size(u32 i)
	{
		return spu_web_hot_size(i);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_miss_count()
	{
		return spu_web_miss_count();
	}

	// Pointer to the recorded SPU programs (SPU cache format); size through rpcs3_web_spu_miss_size
	EMSCRIPTEN_KEEPALIVE const u8* rpcs3_web_spu_miss_data()
	{
		return spu_web_miss_data().first;
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_miss_size()
	{
		return spu_web_miss_data().second;
	}

	EMSCRIPTEN_KEEPALIVE u64 rpcs3_web_spu_aot_fallbacks()
	{
		return spu_web_aot_fallback_count();
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_spu_fallback_histogram(s32 enabled)
	{
		g_spu_web_fallback_histogram = enabled != 0;
	}

	EMSCRIPTEN_KEEPALIVE const char* rpcs3_web_spu_aot_fallback_report(u32 top)
	{
		static std::string report;
		report = spu_web_aot_fallback_report(top);
		return report.c_str();
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_is_memory64()
	{
#ifdef RPCS3_WEB_MEMORY64
		return 1;
#else
		return 0;
#endif
	}

	EMSCRIPTEN_KEEPALIVE uintptr_t rpcs3_web_guest_flat_base_address()
	{
#ifdef RPCS3_WEB_MEMORY64
		return reinterpret_cast<uintptr_t>(&vm::g_web_flat_guest_base);
#else
		return 0;
#endif
	}

	EMSCRIPTEN_KEEPALIVE uintptr_t rpcs3_web_flat_fast_write_4k_address()
	{
#ifdef RPCS3_WEB_MEMORY64
		return reinterpret_cast<uintptr_t>(vm::g_web_flat_fast_write_4k.data());
#else
		return 0;
#endif
	}

	static spu_thread& spu_direct(uintptr_t thread)
	{
		return *reinterpret_cast<spu_thread*>(thread);
	}

	// spu_escape: unwind to the SPU thread's interpreter loop (never returns)
	[[noreturn]] EMSCRIPTEN_KEEPALIVE void rpcs3_web_spu_direct_escape(uintptr_t thread)
	{
		spu_web_escape_now(&spu_direct(thread));
	}

	// spu_dispatch / spu_dispatcher: the block could not continue (verification or an unresolved
	// target); pc is already stored, the thread loop re-dispatches
	EMSCRIPTEN_KEEPALIVE void rpcs3_web_spu_direct_dispatch(uintptr_t /*thread*/, uintptr_t /*ls*/, u64 /*arg2*/)
	{
	}

	// spu_dispatcher is declared as a pointer-returning function by the translator (the address of the
	// native ubertrampoline); nothing on the table path calls through it
	EMSCRIPTEN_KEEPALIVE uintptr_t rpcs3_web_spu_direct_dispatcher_address()
	{
		return 0;
	}

	// branch patchpoints: same contract, pc already stored
	EMSCRIPTEN_KEEPALIVE void rpcs3_web_spu_direct_patchpoint(uintptr_t /*thread*/, uintptr_t /*ls*/, u32 /*base_pc*/)
	{
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_direct_check_state(uintptr_t thread)
	{
		return spu_direct(thread).check_state();
	}

	extern bool spu_web_fast_mfc_cmd(spu_thread& spu) noexcept;

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_spu_direct_mfc_cmd(uintptr_t thread)
	{
		auto& spu = spu_direct(thread);
		if (spu_web_fast_mfc_cmd(spu)) [[likely]]
		{
			return;
		}
		spu.unsavable = true;

		if (!spu.process_mfc_cmd() || spu.state & cpu_flag::again)
		{
			fmt::throw_exception("exec_mfc_cmd(): Should not abort!");
		}

		static_cast<void>(spu.test_stopped());
		spu.unsavable = false;
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_spu_direct_mfc_cmd_saveable(uintptr_t thread)
	{
		auto& spu = spu_direct(thread);

		if (!spu.process_mfc_cmd() || spu.state & cpu_flag::again)
		{
			fmt::throw_exception("exec_mfc_cmd(): Should not abort!");
		}

		static_cast<void>(spu.test_stopped());
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_direct_read_channel(uintptr_t thread, u32 ch)
	{
		auto& spu = spu_direct(thread);
		const s64 result = spu.get_ch_value(ch);

		if (result < 0 || spu.state & cpu_flag::again)
		{
			spu_web_escape_now(&spu);
		}

		static_cast<void>(spu.test_stopped());
		return static_cast<u32>(result & 0xffffffff);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_direct_read_channel_count(uintptr_t thread, u32 ch)
	{
		return spu_direct(thread).get_ch_count(ch);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_direct_read_in_mbox(uintptr_t thread)
	{
		return rpcs3_web_spu_direct_read_channel(thread, SPU_RdInMbox);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_direct_read_decrementer(uintptr_t thread)
	{
		auto& spu = spu_direct(thread);
		const u32 res = spu.read_dec().first;

		if (res > 1500 && g_cfg.core.spu_loop_detection)
		{
			spu.state += cpu_flag::wait;
			std::this_thread::yield();
			static_cast<void>(spu.test_stopped());
		}

		return res;
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_direct_read_events(uintptr_t thread)
	{
		return rpcs3_web_spu_direct_read_channel(thread, SPU_RdEventStat);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_direct_get_events(uintptr_t thread, u32 mask)
	{
		return spu_direct(thread).get_events(mask).count;
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_spu_direct_write_channel(uintptr_t thread, u32 ch, u32 value)
	{
		auto& spu = spu_direct(thread);

		if (!spu.set_ch_value(ch, value) || spu.state & cpu_flag::again)
		{
			spu_web_escape_now(&spu);
		}

		static_cast<void>(spu.test_stopped());
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_spu_direct_list_unstall(uintptr_t thread, u32 tag)
	{
		auto& spu = spu_direct(thread);

		for (u32 i = 0; i < spu.mfc_size; i++)
		{
			if (spu.mfc_queue[i].tag == (tag | 0x80))
			{
				spu.mfc_queue[i].tag &= 0x7f;
			}
		}

		spu.do_mfc();
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_direct_check_interrupts(uintptr_t thread, u32 addr)
	{
		auto& spu = spu_direct(thread);
		spu.set_interrupt_status(true);

		if (spu.ch_events.load().count)
		{
			spu.interrupts_enabled = false;
			spu.srr0 = addr;

			// Test for BR/BRA instructions (they are equivalent at zero pc)
			const u32 br = spu._ref<const u32>(0);

			if ((br & 0xfd80007f) == 0x30000000)
			{
				return (br >> 5) & 0x3fffc;
			}

			return 0;
		}

		return addr;
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_spu_direct_syscall(uintptr_t thread, u32 code)
	{
		auto& spu = spu_direct(thread);

		if (!spu.stop_and_signal(code) || spu.state & cpu_flag::again)
		{
			spu_web_escape_now(&spu);
		}

		if (spu.test_stopped())
		{
			spu.pc += 4;
			spu_web_escape_now(&spu);
		}
	}

	[[noreturn]] EMSCRIPTEN_KEEPALIVE void rpcs3_web_spu_direct_unknown(uintptr_t /*thread*/, u32 op)
	{
		fmt::throw_exception("Unknown/Illegal instruction (0x%08x)", op);
	}

	[[noreturn]] EMSCRIPTEN_KEEPALIVE void rpcs3_web_spu_direct_fatal(uintptr_t /*thread*/, u32 code)
	{
		fmt::throw_exception("SPU compiled block raised fatal signal '%s'", std::string_view(reinterpret_cast<const char*>(&code), 4));
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_spu_direct_memcpy(uintptr_t dst, uintptr_t src, u32 size)
	{
		std::memcpy(reinterpret_cast<void*>(dst), reinterpret_cast<const void*>(src), size);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_direct_wait_on_channel(uintptr_t thread, uintptr_t channel, u32 is_read)
	{
		auto& spu = spu_direct(thread);
		const auto ch = reinterpret_cast<spu_channel*>(channel);

		if (is_read)
		{
			ch->pop_wait(spu, false);
		}
		else
		{
			ch->push_wait(spu, 0, false);
		}

		return ch->get_count();
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_direct_wait_inbox(uintptr_t thread, u32 channel)
	{
		auto& spu = spu_direct(thread);
		const auto ch = reinterpret_cast<spu_channel_4_t*>(static_cast<uptr>(channel));
		ch->pop_wait(spu, false);
		return ch->get_count();
	}

	EMSCRIPTEN_KEEPALIVE u64 rpcs3_web_spu_direct_get_tb()
	{
		return get_timebased_time();
	}

	EMSCRIPTEN_KEEPALIVE u64 rpcs3_web_ppu_aot_timebase()
	{
		return get_timebased_time();
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_aot_lwarx(u32 context, u64 address)
	{
		const auto expected = aot_context(context);
		return expected && s_aot_slice_active ? ppu_lwarx(*expected, static_cast<u32>(address)) : 0;
	}

	EMSCRIPTEN_KEEPALIVE u64 rpcs3_web_ppu_aot_ldarx(u32 context, u64 address)
	{
		const auto expected = aot_context(context);
		return expected && s_aot_slice_active ? ppu_ldarx(*expected, static_cast<u32>(address)) : 0;
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_aot_stwcx(u32 context, u64 address, u32 value)
	{
		const auto expected = aot_context(context);
		return expected && s_aot_slice_active && ppu_stwcx(*expected, static_cast<u32>(address), value);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_aot_stdcx(u32 context, u64 address, u64 value)
	{
		const auto expected = aot_context(context);
		return expected && s_aot_slice_active && ppu_stdcx(*expected, static_cast<u32>(address), value);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_aot_begin(u32 context)
	{
		const auto expected = aot_context(context);
		if (!expected || !s_aot_slice_active.compare_and_swap_test(0, 1))
		{
			return 0;
		}
		if (g_ppu_web_aot_entry_ready)
		{
			return 1;
		}

		s_aot_slice_ready = 0;
		s_aot_slice_release = 0;
		s_aot_slice_complete = 0;
		(*s_aot_context_thread)([expected]
		{
			const auto idle_state = expected->state.exchange({});
			s_aot_slice_ready.release(1);
			s_aot_slice_ready.notify_one();
			while (!s_aot_slice_release)
			{
				s_aot_slice_release.wait(0);
			}
			expected->state.store(idle_state - cpu_flag::notify);
			s_aot_slice_complete.release(1);
			s_aot_slice_complete.notify_one();
		});
		expected->state += cpu_flag::notify;
		expected->notify();
		while (!s_aot_slice_ready)
		{
			s_aot_slice_ready.wait(0);
		}
		return 1;
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_aot_end(u32 context)
	{
		const auto expected = aot_context(context);
		if (!expected || !s_aot_slice_active)
		{
			return 0;
		}
		if (g_ppu_web_aot_entry_ready)
		{
			s_aot_slice_active = 0;
			return 1;
		}

		s_aot_slice_release.release(1);
		s_aot_slice_release.notify_one();
		while (!s_aot_slice_complete)
		{
			s_aot_slice_complete.wait(0);
		}
		s_aot_slice_active = 0;
		return 1;
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_aot_interpreter_step(u32 context)
	{
		const auto expected = aot_context(context);
		if (!expected)
		{
			return 0;
		}
		if (g_ppu_web_aot_entry_ready)
		{
			g_ppu_web_aot_step_complete = 0;
			g_ppu_web_aot_step_request.release(1);
			g_ppu_web_aot_step_request.notify_one();
			while (!g_ppu_web_aot_step_complete)
			{
				g_ppu_web_aot_step_complete.wait(0);
			}
			return g_ppu_web_aot_step_result;
		}

		atomic_t<u32> next{0};
		atomic_t<u32> complete{0};
		(*s_aot_context_thread)([expected, &next, &complete]
		{
			const auto idle_state = expected->state.exchange(cpu_flag::wait + cpu_flag::memory);
			static_cast<void>(expected->check_state());
			next = ppu_web_interpreter_step(*expected);
			vm::temporary_unlock(*expected);
			expected->state.store(idle_state - cpu_flag::notify);
			complete.release(1);
			complete.notify_one();
		});
		expected->state += cpu_flag::notify;
		expected->notify();
		while (!complete)
		{
			complete.wait(0);
		}
		return next;
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_sync_logs()
	{
		logs::listener::sync_all();
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_last_boot_result()
	{
		return s_last_boot_result;
	}

	EMSCRIPTEN_KEEPALIVE u64 rpcs3_web_ppu_instruction_count()
	{
		return g_ppu_web_instruction_count;
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_ppu_last_pc()
	{
		return g_ppu_web_last_pc;
	}

	EMSCRIPTEN_KEEPALIVE u64 rpcs3_web_spu_instruction_count()
	{
		return g_spu_web_instruction_count;
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_last_pc(u32 index)
	{
		return index < std::size(g_spu_web_last_pc) ? g_spu_web_last_pc[index].load() : 0;
	}

	EMSCRIPTEN_KEEPALIVE u64 rpcs3_web_spu_ls_boundary_count()
	{
		return g_spu_web_ls_boundary_count;
	}

	EMSCRIPTEN_KEEPALIVE u64 rpcs3_web_spu_ls_boundary_last()
	{
		return g_spu_web_ls_boundary_last;
	}

	EMSCRIPTEN_KEEPALIVE u64 rpcs3_web_spu_page_split_dma_count()
	{
		return g_spu_web_page_split_dma_count;
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_spu_aot_handoff(s32 enabled)
	{
		if (!enabled)
		{
			g_spu_web_aot_hold = 0;
			for (auto& request : g_spu_web_aot_step_request)
			{
				request.notify_all();
			}
			return;
		}

		g_spu_web_aot_ready_mask = 0;
		for (u32 index = 0; index < std::size(g_spu_web_aot_context); index++)
		{
			g_spu_web_aot_context[index] = nullptr;
			g_spu_web_aot_step_request[index] = 0;
			g_spu_web_aot_step_complete[index] = 0;
		}
		g_spu_web_aot_hold = (1u << std::size(g_spu_web_aot_context)) - 1;
		for (auto& request : g_spu_web_aot_step_request)
		{
			request.notify_all();
		}
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_aot_ready_mask()
	{
		return g_spu_web_aot_ready_mask;
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_aot_context(u32 index)
	{
		return index < std::size(g_spu_web_aot_context)
			? static_cast<u32>(reinterpret_cast<uptr>(g_spu_web_aot_context[index].load())) : 0;
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_aot_ls(u32 context)
	{
		const auto expected = reinterpret_cast<spu_thread*>(static_cast<uptr>(context));
		for (const auto& candidate : g_spu_web_aot_context)
		{
			if (candidate.load() == expected)
			{
				return static_cast<u32>(reinterpret_cast<uptr>(expected->_ptr<u8>(0)));
			}
		}
		return 0;
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_aot_pc(u32 context)
	{
		const auto expected = reinterpret_cast<spu_thread*>(static_cast<uptr>(context));
		for (const auto& candidate : g_spu_web_aot_context)
		{
			if (candidate.load() == expected)
				return expected->pc;
		}
		return 0;
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_aot_step(u32 index)
	{
		if (index >= std::size(g_spu_web_aot_context) || !g_spu_web_aot_context[index])
			return 0;

		g_spu_web_aot_step_complete[index] = 0;
		g_spu_web_aot_step_request[index].release(1);
		g_spu_web_aot_step_request[index].notify_one();
		while (!g_spu_web_aot_step_complete[index])
		{
			g_spu_web_aot_step_complete[index].wait(0);
		}
		return g_spu_web_aot_step_result[index];
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_aot_terminal(u32 context)
	{
		const auto expected = reinterpret_cast<spu_thread*>(static_cast<uptr>(context));
		for (const auto& candidate : g_spu_web_aot_context)
		{
			if (candidate.load() == expected)
				return is_stopped(expected->state);
		}
		return 1;
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_aot_release(u32 index)
	{
		if (index >= std::size(g_spu_web_aot_context))
			return 0;
		g_spu_web_aot_hold.fetch_and(~(1u << index));
		g_spu_web_aot_step_request[index].notify_all();
		return 1;
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_aot_abi(u32 field)
	{
		switch (field)
		{
		case 0: return sizeof(spu_thread);
		case 1: return ::offset32(&spu_thread::state);
		case 2: return ::offset32(&spu_thread::pc);
		case 3: return ::offset32(&spu_thread::gpr);
		case 4: return ::offset32(&spu_thread::block_hash);
		case 5: return ::offset32(&spu_thread::block_counter);
		case 6: return ::offset32(&spu_thread::block_failure);
		default: return umax;
		}
	}

	EMSCRIPTEN_KEEPALIVE u64 rpcs3_web_vm_range_lock_bits(u32 exclusive)
	{
		return vm::g_range_lock_bits[exclusive != 0].load();
	}

	EMSCRIPTEN_KEEPALIVE u64 rpcs3_web_vm_range_lock(u32 index)
	{
		return index < std::size(vm::g_range_lock_set) ? vm::g_range_lock_set[index].load() : 0;
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_vm_ppu_lock_count()
	{
		return vm::web_ppu_lock_count();
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_vm_ppu_lock_id(u32 index)
	{
		return vm::web_ppu_lock_id(index);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_vm_ppu_lock_state(u32 index)
	{
		return vm::web_ppu_lock_state(index);
	}

	// Diagnosis: log SPU channel traffic for pcs in [lo, hi)
	EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_spu_trace_range(u32 lo, u32 hi)
	{
		g_spu_web_trace_lo = lo;
		g_spu_web_trace_hi = hi;
	}

	// RPCS3's own resolution scaling (rsx::surface_scaling_config_t from g_cfg.video): the surface
	// store creates images at this scale, the way the Vulkan backend does. Applied at boot.
	EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_resolution_scale(u32 percent)
	{
		g_cfg.video.resolution_scale_percent.set(std::clamp(percent, 50u, 800u));
	}
	EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_clock_scale(u32 percent)
	{
		const u64 current_tb = s_initialized ? get_timebased_time() : 0;
		g_rpcs3_web_clocks_scale = std::clamp(percent, 10u, 3000u);
		g_cfg.core.clocks_scale.set(g_rpcs3_web_clocks_scale);
		if (s_initialized)
		{
			initialize_timebased_time(current_tb, false);
		}
	}

	// RPCS3's SPU decoder choice (system_config.h): 0 static interpreter, 1 asmjit (the SPU->wasm
	// recompiler as the fast tier), 2 llvm (adds the SPU LLVM thread, compiling in the browser's
	// compiler workers). Applied before boot.
	EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_spu_decoder(u32 decoder)
	{
		// Emulator::Init() resets the config on Load and reapplies this global (System.cpp)
		g_rpcs3_web_spu_decoder = decoder == 2 ? spu_decoder_type::llvm : decoder == 1 ? spu_decoder_type::asmjit : spu_decoder_type::_static;
		g_cfg.core.spu_decoder.set(g_rpcs3_web_spu_decoder);
	}

	// How much code the analyser may take into one SPU program: 0 safe, 1 mega, 2 giga. Bigger
	// programs mean fewer dispatches out of the SPU thread loop.
	EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_spu_block_size(u32 size)
	{
		g_rpcs3_web_spu_block_size = size == 2 ? spu_block_size_type::giga : size == 1 ? spu_block_size_type::mega : spu_block_size_type::safe;
		g_cfg.core.spu_block_size.set(g_rpcs3_web_spu_block_size);
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_webgpu_set_texture_hash_per_draw(s32 enabled)
	{
		rsx_webgpu_set_texture_hash_per_draw(enabled != 0);
	}

	// The renderer never received this texture's payload: drop it from the builder's residency
	EMSCRIPTEN_KEEPALIVE void rpcs3_webgpu_texture_forget(u32 address, u32 format, u32 width, u32 height, u32 depth, u32 pitch,
		u32 mip_count, u32 dimension, u32 content_hash, u32 remap, u32 address_modes, u32 filter_modes)
	{
		if (auto* render = dynamic_cast<WebGPUGSRender*>(g_fxo->try_get<rsx::thread>()))
		{
			rsx::webgpu::texture_packet_record key{};
			key.address = address; key.format = format; key.width = width; key.height = height; key.depth = depth; key.pitch = pitch;
			key.mip_count = mip_count; key.dimension = dimension; key.content_hash = content_hash; key.remap = remap;
			key.address_modes = address_modes; key.filter_modes = filter_modes;
			render->forget_texture(key);
		}
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_accurate_spu_dma(s32 enabled)
	{
		g_rpcs3_web_spu_accurate_dma = enabled != 0;
		g_cfg.core.spu_accurate_dma.set(g_rpcs3_web_spu_accurate_dma);
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_trace_pc(u32 pc)
	{
		g_ppu_web_trace_hits = 0;
		g_ppu_web_trace_extra_count = 0;
		for (auto& trace_pc : g_ppu_web_trace_extra_pcs)
		{
			trace_pc = 0;
		}
		g_ppu_web_trace_pc = pc;
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_add_trace_pc(u32 pc)
	{
		if (!pc)
		{
			return;
		}

		const u32 count = std::min<u32>(g_ppu_web_trace_extra_count, std::size(g_ppu_web_trace_extra_pcs));
		if (count < std::size(g_ppu_web_trace_extra_pcs))
		{
			g_ppu_web_trace_extra_pcs[count] = pc;
			g_ppu_web_trace_extra_count = count + 1;
		}
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_trace_delay(u32 pc, u32 delay_ms)
	{
		g_ppu_web_trace_delay_hits = 0;
		g_ppu_web_trace_delay_pc = pc;
		g_ppu_web_trace_delay_ms = std::min(delay_ms, 10'000u);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_trace_hits()
	{
		return g_ppu_web_trace_hits;
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_watch_address(u32 address)
	{
		g_ppu_web_watch_address = address;
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_watch_toc_thread(u32 thread_id)
	{
		s_ppu_web_watch_toc_thread = thread_id;
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_watch_spu_ls(u32 address, u32 dma_size)
	{
		g_spu_web_watch_dma_size = dma_size;
		g_spu_web_watch_ls_address = address;
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_spu_dma_capture(u32 opcode, u32 mode)
	{
		spu_web_set_dma_capture(opcode, mode);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_dma_capture_address()
	{
		return spu_web_dma_capture_address();
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_dma_capture_gpr_address()
	{
		return spu_web_dma_capture_gpr_address();
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_debug_read32(u32 addr)
	{
		return vm::check_addr<4>(addr) ? static_cast<u32>(vm::read32(addr)) : 0u;
	}

	// Host pointer (Wasm heap offset) of a mapped guest address, or 0. Lets the
	// harness slice exact guest memory out of the heap at a fault instead of
	// reconstructing state from logs.
	EMSCRIPTEN_KEEPALIVE uptr rpcs3_web_debug_guest_ptr(u32 addr)
	{
		return vm::check_addr(addr) ? reinterpret_cast<uptr>(vm::base(addr)) : 0u;
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_pad(u32 digital1, u32 digital2, u32 left_x, u32 left_y, u32 right_x, u32 right_y)
	{
		injected_pad::set_state(digital1, digital2, left_x, left_y, right_x, right_y);
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_frame_timing_start()
	{
		utils::frame_timing::start();
	}

	EMSCRIPTEN_KEEPALIVE const char* rpcs3_web_frame_timing_drain()
	{
		const auto batch = utils::frame_timing::drain();
		static thread_local std::string result;
		result = "{\"frames\":[";
		bool comma = false;
		for (const auto& sample : batch.frames)
		{
			if (comma) result += ',';
			comma = true;
			result += fmt::format("{\"emuFlipId\":%u,\"timeUs\":%.3f,\"vblankCount\":%u,\"phasesUs\":{",
				sample.frame, sample.time_us, sample.vblank_count);
			for (usz i = 0; i < sample.phases_us.size(); ++i)
			{
				if (i) result += ',';
				result += fmt::format("\"%s\":%.3f", utils::frame_timing::phase_names[i], sample.phases_us[i]);
			}
			result += '}';
			if (sample.longest_semaphore.duration_us > 0)
				fmt::append(result, ",\"longestSemaphore\":{\"address\":%u,\"durationUs\":%.3f,\"startedUs\":%.3f}",
					sample.longest_semaphore.address, sample.longest_semaphore.duration_us, sample.longest_semaphore.started_us);
			result += '}';
		}
		result += fmt::format("],\"dropped\":%u,\"nowUs\":%.3f}", batch.dropped, utils::frame_timing::now_us());
		return result.c_str();
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_pad_schedule_clear()
	{
		injected_pad::clear_schedule();
	}

	// Entries must be added in non-decreasing frame order.
	EMSCRIPTEN_KEEPALIVE void rpcs3_web_pad_schedule_add(u32 frame, u32 digital1, u32 digital2, u32 left_x, u32 left_y, u32 right_x, u32 right_y)
	{
		injected_pad::add_schedule({frame, digital1, digital2, left_x, left_y, right_x, right_y});
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_pad_schedule_applied()
	{
		return injected_pad::applied();
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_pad_schedule_frame()
	{
		return injected_pad::frame();
	}

	EMSCRIPTEN_KEEPALIVE const char* rpcs3_web_ppu_last_function()
	{
		const u32 pc = g_ppu_web_last_pc;
		if (!g_fxo || !g_fxo->is_init<ppu_function_manager>())
		{
			return "";
		}

		const u32 base = g_fxo->get<ppu_function_manager>().addr;
		if (!base || pc < base || pc % 8 != 4)
		{
			return "";
		}

		const u32 index = (pc - base) / 8;
		return index < g_ppu_function_names.size() ? g_ppu_function_names[index].c_str() : "";
	}

	// Working-set telemetry consumed by the browser worker's progress reports.
	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_live_thread_count()
	{
		return thread_ctrl::web_live_threads();
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_peak_thread_count()
	{
		return thread_ctrl::web_peak_threads();
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_started_thread_count()
	{
		return thread_ctrl::web_started_threads();
	}

	EMSCRIPTEN_KEEPALIVE u64 rpcs3_web_stack_max_used()
	{
		return thread_ctrl::web_stack_max_used();
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_stack_paint(s32 enabled)
	{
		thread_ctrl::web_set_stack_paint(enabled != 0);
	}

	// name<TAB>max used bytes<TAB>stack size, one thread name per line
	EMSCRIPTEN_KEEPALIVE const char* rpcs3_web_stack_report()
	{
		static std::string report;
		report = thread_ctrl::web_stack_report();
		return report.c_str();
	}

	// Names of RPCS3 threads currently running, one per line.
	EMSCRIPTEN_KEEPALIVE const char* rpcs3_web_live_thread_names()
	{
		static std::string names;
		names = thread_ctrl::web_live_thread_names();
		return names.c_str();
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_vm_mapped_pages()
	{
		return vm::web_mapped_pages();
	}

	EMSCRIPTEN_KEEPALIVE u64 rpcs3_web_vm_backing_bytes()
	{
		return utils::web_backing_bytes();
	}

	EMSCRIPTEN_KEEPALIVE u64 rpcs3_web_malloc_bytes()
	{
#ifdef RPCS3_WEB_MALLOC_MIMALLOC
		return 0;
#else
		const struct mallinfo info = mallinfo();
		return static_cast<u64>(static_cast<unsigned>(info.uordblks));
#endif
	}

	EMSCRIPTEN_KEEPALIVE u64 rpcs3_web_malloc_arena_bytes()
	{
#ifdef RPCS3_WEB_MALLOC_MIMALLOC
		return static_cast<u64>(emscripten_get_heap_size());
#else
		const struct mallinfo info = mallinfo();
		return static_cast<u64>(static_cast<unsigned>(info.arena));
#endif
	}

	EMSCRIPTEN_KEEPALIVE const char* rpcs3_web_thread_snapshot()
	{
		static std::string snapshot;
		snapshot.clear();
		if (Emu.IsStopped())
			return "";
		lv2_obj::append_web_scheduler_snapshot(snapshot);
		if (const auto render = rsx::get_current_renderer())
		{
			const u64 get_put = render->new_get_put;
			const bool initialized = render->is_initialized.load();
			const auto* dma = initialized ? render->ctrl : nullptr;
			fmt::append(snapshot,
				"RSX running=%u initialized=%u state=0x%x pause-lock=%u pause-ack=%u interrupts=0x%x new-get=0x%08x new-put=0x%08x fifo=%u dma-get=0x%08x dma-put=0x%08x wait-line=0x%08x\n",
				static_cast<u32>(render->rsx_thread_running.load()), initialized,
				static_cast<u32>(+render->state), render->external_interrupt_lock.load(),
				static_cast<u32>(render->external_interrupt_ack.load()),
				static_cast<u32>(render->m_eng_interrupt_mask.load()), static_cast<u32>(get_put),
				static_cast<u32>(get_put >> 32), static_cast<u32>(render->fifo_ctrl != nullptr),
				dma ? static_cast<u32>(dma->get.load()) : umax, dma ? static_cast<u32>(dma->put.load()) : umax,
				vm::g_web_rsx_wait_raddr.load(std::memory_order_relaxed));
		}
		idm::select<named_thread<ppu_thread>>([&](u32 id, ppu_thread& ppu)
		{
			const auto name = ppu.ppu_tname.load();
			fmt::append(snapshot, "PPU id=0x%08x name=%s pc=0x%08x lr=0x%llx ctr=0x%llx state=0x%x current=%s last=%s args=[0x%llx,0x%llx,0x%llx,0x%llx] hle=[target=0x%08x fnid=0x%08x return=0x%08x lr=0x%08x stack_lr=0x%08x expected=0x%08x actual=0x%08x after=0x%08x] dispatch=[source=0x%08x target=0x%08x index=%u kind=%u prev_source=0x%08x prev_target=0x%08x prev_kind=%u]\n",
				id, name ? name->c_str() : "", ppu.cia, ppu.lr, ppu.ctr, static_cast<u32>(+ppu.state),
				ppu.current_function ? ppu.current_function : "", ppu.last_function ? ppu.last_function : "",
				ppu.gpr[3], ppu.gpr[4], ppu.gpr[5], ppu.gpr[6],
				ppu.web_hle_target, ppu.web_hle_fnid, ppu.web_hle_return_pc, ppu.web_hle_lr_before,
				ppu.web_hle_stack_lr, ppu.web_hle_expected, ppu.web_hle_actual, ppu.web_hle_after,
				ppu.web_dispatch_source, ppu.web_dispatch_target, ppu.web_dispatch_index, ppu.web_dispatch_kind,
				ppu.web_dispatch_prev_source, ppu.web_dispatch_prev_target, ppu.web_dispatch_prev_kind);
			if (ppu.web_dispatch_kind == 4 && ppu.web_dispatch_prev_kind == 4 &&
				ppu.web_dispatch_source == ppu.web_dispatch_target &&
				ppu.web_dispatch_prev_source == ppu.web_dispatch_prev_target &&
				ppu.web_dispatch_source == ppu.web_dispatch_prev_source)
			{
				PPUDisAsm disasm(cpu_disasm_mode::normal, vm::g_sudo_addr);
				const u32 begin = ppu.web_dispatch_source > 0x10 ? ppu.web_dispatch_source - 0x10 : ppu.web_dispatch_source;
				fmt::append(snapshot, "  repeated compiled PC 0x%08x code:", ppu.web_dispatch_source);
				for (u32 pc = begin; pc <= ppu.web_dispatch_source + 0x10; pc += 4)
				{
					disasm.disasm(pc);
					fmt::append(snapshot, " [0x%08x: %s]", pc, disasm.last_opcode);
				}
				snapshot += '\n';
			}
		});
		if (const u32 trace_pc = g_ppu_web_trace_pc; trace_pc && g_ppu_web_trace_hits)
		{
			PPUDisAsm disasm(cpu_disasm_mode::normal, vm::g_sudo_addr);
			const u32 begin = trace_pc > 0x20 ? trace_pc - 0x20 : trace_pc;
			fmt::append(snapshot, "trace PC 0x%08x code:", trace_pc);
			for (u32 pc = begin; pc <= trace_pc + 0x20; pc += 4)
			{
				disasm.disasm(pc);
				fmt::append(snapshot, " [0x%08x: %s]", pc, disasm.last_opcode);
			}
			snapshot += '\n';
		}
		idm::select<named_thread<spu_thread>>([&](u32, spu_thread& spu)
		{
			const auto name = spu.spu_tname.load();
			const auto events = spu.ch_events.load();
			fmt::append(snapshot, "SPU id=0x%08x name=%s pc=0x%05x state=0x%x current=%s reservation=0x%08x event-mask=0x%x pending-events=0x%x\n",
				spu.lv2_id, name ? name->c_str() : "", spu.pc, static_cast<u32>(+spu.state),
				spu.current_func ? spu.current_func : "", spu.raddr, events.mask, events.events);
		});
		return snapshot.c_str();
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_stop()
	{
		g_ppu_web_aot_hold_entry = 0;
		g_ppu_web_aot_step_request.notify_all();
		if (s_aot_slice_active)
		{
			s_aot_slice_release.release(1);
			s_aot_slice_release.notify_one();
			while (!s_aot_slice_complete)
			{
				s_aot_slice_complete.wait(0);
			}
			s_aot_slice_active = 0;
		}
		s_aot_context_thread.reset();
		if (s_initialized && !Emu.IsStopped())
		{
			// Kill is asynchronous: the join thread stops the emulation threads
			// and they record their stack high-water marks as they exit. The
			// browser polls rpcs3_web_is_stopped instead of blocking this
			// (event-loop) thread, which Emscripten proxies thread cleanup through.
			Emu.Kill(false);
		}
	}

	EMSCRIPTEN_KEEPALIVE void rpcs3_web_save_state()
	{
		g_ppu_web_aot_hold_entry = 0;
		g_ppu_web_aot_step_request.notify_all();
		if (s_aot_slice_active)
		{
			s_aot_slice_release.release(1);
			s_aot_slice_release.notify_one();
			while (!s_aot_slice_complete)
			{
				s_aot_slice_complete.wait(0);
			}
			s_aot_slice_active = 0;
		}
		s_aot_context_thread.reset();
		if (s_initialized && !Emu.IsStopped())
		{
			g_cfg.savestate.compatible_mode.set(true);
			g_cfg.savestate.suspend_emu.set(false);
			g_cfg.savestate.start_paused.set(false);
			Emu.Kill(false, true);
		}
	}

	EMSCRIPTEN_KEEPALIVE const char* rpcs3_web_last_savestate_path()
	{
		static std::string path;
		path = s_initialized ? Emu.GetBoot() : "";
		return path.c_str();
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_savestate_size(const char* path)
	{
		if (!path || !*path)
		{
			return 0;
		}
		fs::stat_t st{};
		if (!fs::get_stat(path, st) || st.is_directory)
		{
			return 0;
		}
		return static_cast<u32>(st.size);
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_move_savestate(const char* dst_path)
	{
		if (!s_initialized || !dst_path || !*dst_path)
		{
			return 0;
		}
		const std::string src = Emu.GetBoot();
		const std::string dst = dst_path;
		if (src.empty() || !fs::is_file(src))
		{
			return 0;
		}
		if (src != dst)
		{
			fs::create_path(fs::get_parent_dir(dst));
			fs::remove_file(dst);
			if (!fs::rename(src, dst, true))
			{
				if (!fs::copy_file(src, dst, true))
				{
					return 0;
				}
			}
		}
		return rpcs3_web_savestate_size(dst.c_str());
	}

	// Run functions RPCS3 queued for its main thread. Called by the worker
	// on every event-loop tick it owns (progress, frame waits, shutdown).
	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_run_host_tasks()
	{
		u32 executed = 0;
		for (;;)
		{
			std::function<void()> task;
			{
				std::lock_guard lock(s_host_task_mutex);
				if (s_host_tasks.empty())
				{
					break;
				}
				task = std::move(s_host_tasks.front());
				s_host_tasks.pop_front();
			}
			task();
			executed++;
		}
		return executed;
	}

	EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_is_stopped()
	{
		return !s_initialized || Emu.IsStopped(true) ? 1u : 0u;
	}
}

int main()
{
	return 0;
}
