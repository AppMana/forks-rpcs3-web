#include "stdafx.h"
#include "Emu/Cell/PPUThread.h"
#include "Emu/Cell/Modules/sysPrxForUser.h"
#include "Emu/Memory/vm.h"

#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#define RPCS3_DIRECT_EXPORT EMSCRIPTEN_KEEPALIVE
#else
#define RPCS3_DIRECT_EXPORT
#endif

extern error_code sys_ppu_thread_get_id(ppu_thread& ppu, vm::ptr<u64> thread_id);
extern u64 sys_time_get_system_time();
extern void ppu_web_aot_register(const u32* pairs, u32 count);

extern "C"
{
	// Direct C-ABI HLE entry points called straight from recompiled PPU code
	// without @__hle_call_fnid, OPD checks, cache lookups, or ppu_intrp_func_t
	// trampolines. In a single statically linked per-title binary with ThinLTO,
	// LLVM can inline these directly into the guest callers.

	// LV2 helpers invoked by sys_lwmutex_* set cpu_flag::wait on entry and
	// rely on BIND_FUNC's ppu.test_stopped() epilogue to clear it. Because
	// direct C-ABI HLE calls bypass BIND_FUNC, we must clear cpu_flag::wait
	// before returning or emit_direct_call() will unwind to exec_task_slice()
	// on every single lwmutex call.
	static inline void finish_direct_hle(ppu_thread* ppu)
	{
		if (ppu->state) [[unlikely]]
		{
			static_cast<void>(ppu->test_stopped());
		}
		ppu->cia = static_cast<u32>(ppu->lr);
	}

	RPCS3_DIRECT_EXPORT u64 rpcs3_direct_hle_sys_lwmutex_lock(ppu_thread* ppu, u32 lwmutex, u64 timeout)
	{
		const u64 ret = static_cast<u32>(sys_lwmutex_lock(*ppu, vm::ptr<sys_lwmutex_t>::make(lwmutex), timeout));
		finish_direct_hle(ppu);
		return ret;
	}

	RPCS3_DIRECT_EXPORT u64 rpcs3_direct_hle_sys_lwmutex_unlock(ppu_thread* ppu, u32 lwmutex)
	{
		const u64 ret = static_cast<u32>(sys_lwmutex_unlock(*ppu, vm::ptr<sys_lwmutex_t>::make(lwmutex)));
		finish_direct_hle(ppu);
		return ret;
	}

	RPCS3_DIRECT_EXPORT u64 rpcs3_direct_hle_sys_lwmutex_trylock(ppu_thread* ppu, u32 lwmutex)
	{
		const u64 ret = static_cast<u32>(sys_lwmutex_trylock(*ppu, vm::ptr<sys_lwmutex_t>::make(lwmutex)));
		finish_direct_hle(ppu);
		return ret;
	}

	RPCS3_DIRECT_EXPORT u64 rpcs3_direct_hle_sys_lwmutex_create(ppu_thread* ppu, u32 lwmutex, u32 attr)
	{
		const u64 ret = static_cast<u32>(sys_lwmutex_create(
			*ppu,
			vm::ptr<sys_lwmutex_t>::make(lwmutex),
			vm::ptr<sys_lwmutex_attribute_t>::make(attr)));
		finish_direct_hle(ppu);
		return ret;
	}

	RPCS3_DIRECT_EXPORT u64 rpcs3_direct_hle_sys_lwmutex_destroy(ppu_thread* ppu, u32 lwmutex)
	{
		const u64 ret = static_cast<u32>(sys_lwmutex_destroy(*ppu, vm::ptr<sys_lwmutex_t>::make(lwmutex)));
		finish_direct_hle(ppu);
		return ret;
	}

	RPCS3_DIRECT_EXPORT u64 rpcs3_direct_hle_sys_time_get_system_time()
	{
		return sys_time_get_system_time();
	}

	RPCS3_DIRECT_EXPORT u64 rpcs3_direct_hle_sys_ppu_thread_get_id(ppu_thread* ppu, u32 id_ptr)
	{
		const u64 ret = static_cast<u32>(sys_ppu_thread_get_id(*ppu, vm::ptr<u64>::make(id_ptr)));
		finish_direct_hle(ppu);
		return ret;
	}

#ifdef RPCS3_STATIC_TITLE_LINK
	// Direct static-link runtime entry points matching the symbols emitted by
	// ps3recomp --static-lib (zero GOT.mem, zero JS import tables, eligible for ThinLTO).
	extern void rpcs3_web_ppu_direct_check(uintptr_t thread, u64 addr);
	extern void rpcs3_web_ppu_direct_error(uintptr_t thread, u64 addr, u32 op);
	extern void rpcs3_web_ppu_direct_trap(uintptr_t thread, u64 addr);
	extern void rpcs3_web_ppu_direct_syscall(uintptr_t thread, u64 code);
	extern u32 rpcs3_web_ppu_direct_hle_bridge(uintptr_t thread, uintptr_t base);
	extern u32 rpcs3_web_ppu_direct_hle_fnid(uintptr_t thread, u32 faddr, u32 fnid, u32 return_pc);
	extern void rpcs3_web_ppu_direct_lv1call(uintptr_t thread, u64 code);
	extern u64 rpcs3_web_ppu_direct_get_tb();
	extern u32 rpcs3_web_ppu_direct_lwarx(uintptr_t thread, u64 addr);
	extern u32 rpcs3_web_ppu_direct_lwarx_at(uintptr_t thread, u64 addr, u64 source_pc);
	extern u64 rpcs3_web_ppu_direct_ldarx(uintptr_t thread, u64 addr);
	extern u64 rpcs3_web_ppu_direct_ldarx_at(uintptr_t thread, u64 addr, u64 source_pc);
	extern u32 rpcs3_web_ppu_direct_stwcx(uintptr_t thread, u64 addr, u32 value);
	extern u32 rpcs3_web_ppu_direct_stdcx(uintptr_t thread, u64 addr, u64 value);

	void __check(uintptr_t thread, u64 addr) { rpcs3_web_ppu_direct_check(thread, addr); }
	void __error(uintptr_t thread, u64 addr, u32 op) { rpcs3_web_ppu_direct_error(thread, addr, op); }
	void __ppu_trap(uintptr_t thread, u64 addr) { rpcs3_web_ppu_direct_trap(thread, addr); }
	void __syscall(uintptr_t thread, u64 code) { rpcs3_web_ppu_direct_syscall(thread, code); }
	u32 __hle_bridge(uintptr_t thread, uintptr_t base) { return rpcs3_web_ppu_direct_hle_bridge(thread, base); }
	u32 __hle_call_fnid(uintptr_t thread, u32 faddr, u32 fnid, u32 return_pc) { return rpcs3_web_ppu_direct_hle_fnid(thread, faddr, fnid, return_pc); }
	void __lv1call(uintptr_t thread, u64 code) { rpcs3_web_ppu_direct_lv1call(thread, code); }
	u64 __get_tb() { return rpcs3_web_ppu_direct_get_tb(); }
	u32 __lwarx(uintptr_t thread, u64 addr) { return rpcs3_web_ppu_direct_lwarx(thread, addr); }
	u32 __lwarx_at(uintptr_t thread, u64 addr, u64 source_pc) { return rpcs3_web_ppu_direct_lwarx_at(thread, addr, source_pc); }
	u64 __ldarx(uintptr_t thread, u64 addr) { return rpcs3_web_ppu_direct_ldarx(thread, addr); }
	u64 __ldarx_at(uintptr_t thread, u64 addr, u64 source_pc) { return rpcs3_web_ppu_direct_ldarx_at(thread, addr, source_pc); }
	u32 __stwcx(uintptr_t thread, u64 addr, u32 value) { return rpcs3_web_ppu_direct_stwcx(thread, addr, value); }
	u32 __stdcx(uintptr_t thread, u64 addr, u64 value) { return rpcs3_web_ppu_direct_stdcx(thread, addr, value); }

	using ppu_static_fn_t = void(*)(void*, void*, uint64_t, void*, uint64_t, uint64_t, uint64_t);
	extern const u32 g_ppu_static_addrs_EBOOT_BIN[] __attribute__((weak));
	extern const ppu_static_fn_t g_ppu_static_fns_EBOOT_BIN[] __attribute__((weak));
	extern const size_t g_ppu_static_count_EBOOT_BIN __attribute__((weak));

	// IL2CPP-style O(log N) lookup over the sorted parallel .rodata arrays.
	// Uses upper_bound - 1 so interior block resume PCs (folded into their owning
	// function by form_regions()) resolve straight to their owning entry function.
	RPCS3_DIRECT_EXPORT __attribute__((weak)) u32 rpcs3_web_lookup_static_title_fn(u32 addr)
	{
		if (!&g_ppu_static_count_EBOOT_BIN || !g_ppu_static_count_EBOOT_BIN)
			return 0;
		const u32* begin = g_ppu_static_addrs_EBOOT_BIN;
		const u32* end = begin + g_ppu_static_count_EBOOT_BIN;
		if (addr < *begin)
			return 0;
		const u32* it = std::upper_bound(begin, end, addr);
		if (it == begin)
			return 0;
		--it;
		// Sanity-bound interior offset to 256 KiB from the owning function entry.
		if (addr - *it >= 0x40000u)
			return 0;
		return static_cast<u32>(reinterpret_cast<uptr>(g_ppu_static_fns_EBOOT_BIN[it - begin]));
	}

	RPCS3_DIRECT_EXPORT __attribute__((weak)) u32 rpcs3_web_register_static_title_blocks()
	{
		if (!&g_ppu_static_count_EBOOT_BIN || !g_ppu_static_count_EBOOT_BIN)
			return 0;
		const size_t n = g_ppu_static_count_EBOOT_BIN;
		std::vector<u32> pairs;
		pairs.reserve(n * 2);
		for (size_t i = 0; i < n; ++i)
		{
			pairs.push_back(g_ppu_static_addrs_EBOOT_BIN[i]);
			pairs.push_back(static_cast<u32>(reinterpret_cast<uptr>(g_ppu_static_fns_EBOOT_BIN[i])));
		}
		ppu_web_aot_register(pairs.data(), static_cast<u32>(n));
		return static_cast<u32>(n);
	}
#endif

#ifdef RPCS3_STATIC_SPU_LINK
	// Direct static-link SPU runtime entry points matching the symbols emitted by
	// SPU LLVM recompiler (zero GOT.mem, zero JS side-module import tables).
	extern void rpcs3_web_spu_direct_escape(uintptr_t thread);
	extern void rpcs3_web_spu_direct_dispatch(uintptr_t thread, uintptr_t ls, u64 arg2);
	extern uintptr_t rpcs3_web_spu_direct_dispatcher_address();
	extern u32 rpcs3_web_spu_direct_check_state(uintptr_t thread);
	extern void rpcs3_web_spu_direct_mfc_cmd(uintptr_t thread);
	extern void rpcs3_web_spu_direct_mfc_cmd_saveable(uintptr_t thread);
	extern u32 rpcs3_web_spu_direct_read_channel(uintptr_t thread, u32 ch);
	extern u32 rpcs3_web_spu_direct_read_channel_count(uintptr_t thread, u32 ch);
	extern u32 rpcs3_web_spu_direct_read_in_mbox(uintptr_t thread);
	extern u32 rpcs3_web_spu_direct_read_decrementer(uintptr_t thread);
	extern u32 rpcs3_web_spu_direct_read_events(uintptr_t thread);
	extern u32 rpcs3_web_spu_direct_get_events(uintptr_t thread, u32 mask);
	extern void rpcs3_web_spu_direct_write_channel(uintptr_t thread, u32 ch, u32 value);
	extern void rpcs3_web_spu_direct_list_unstall(uintptr_t thread, u32 tag);
	extern u32 rpcs3_web_spu_direct_check_interrupts(uintptr_t thread, u32 addr);
	extern void rpcs3_web_spu_direct_syscall(uintptr_t thread, u32 code);
	extern void rpcs3_web_spu_direct_unknown(uintptr_t thread, u32 op);
	extern void rpcs3_web_spu_direct_fatal(uintptr_t thread, u32 code);
	extern void rpcs3_web_spu_direct_memcpy(uintptr_t dst, uintptr_t src, u32 size);
	extern u32 rpcs3_web_spu_direct_wait_on_channel(uintptr_t thread, uintptr_t channel, u32 is_read);
	extern u32 rpcs3_web_spu_direct_wait_inbox(uintptr_t thread, u32 channel);
	extern u64 rpcs3_web_spu_direct_get_tb();

	void spu_escape(uintptr_t thread) { rpcs3_web_spu_direct_escape(thread); }
	void spu_dispatch(uintptr_t thread, uintptr_t ls, u64 arg2) { rpcs3_web_spu_direct_dispatch(thread, ls, arg2); }
	uintptr_t spu_dispatcher() { return rpcs3_web_spu_direct_dispatcher_address(); }
	u32 spu_exec_check_state(uintptr_t thread) { return rpcs3_web_spu_direct_check_state(thread); }
	void spu_exec_mfc_cmd(uintptr_t thread) { rpcs3_web_spu_direct_mfc_cmd(thread); }
	void spu_exec_mfc_cmd_saveable(uintptr_t thread) { rpcs3_web_spu_direct_mfc_cmd_saveable(thread); }
	u32 spu_read_channel(uintptr_t thread, u32 ch) { return rpcs3_web_spu_direct_read_channel(thread, ch); }
	u32 spu_read_channel_count(uintptr_t thread, u32 ch) { return rpcs3_web_spu_direct_read_channel_count(thread, ch); }
	u32 spu_read_in_mbox(uintptr_t thread) { return rpcs3_web_spu_direct_read_in_mbox(thread); }
	u32 spu_read_decrementer(uintptr_t thread) { return rpcs3_web_spu_direct_read_decrementer(thread); }
	u32 spu_read_events(uintptr_t thread) { return rpcs3_web_spu_direct_read_events(thread); }
	u32 spu_read_events_committed(uintptr_t thread) { return rpcs3_web_spu_direct_read_events(thread); }
	u32 spu_get_events(uintptr_t thread, u32 mask) { return rpcs3_web_spu_direct_get_events(thread, mask); }
	void spu_write_channel(uintptr_t thread, u32 ch, u32 value) { rpcs3_web_spu_direct_write_channel(thread, ch, value); }
	void spu_list_unstall(uintptr_t thread, u32 tag) { rpcs3_web_spu_direct_list_unstall(thread, tag); }
	u32 spu_check_interrupts(uintptr_t thread, u32 addr) { return rpcs3_web_spu_direct_check_interrupts(thread, addr); }
	void spu_syscall(uintptr_t thread, u32 code) { rpcs3_web_spu_direct_syscall(thread, code); }
	void spu_unknown(uintptr_t thread, u32 op) { rpcs3_web_spu_direct_unknown(thread, op); }
	void spu_web_fatal(uintptr_t thread, u32 code) { rpcs3_web_spu_direct_fatal(thread, code); }
	void spu_memcpy(uintptr_t dst, uintptr_t src, u32 size) { rpcs3_web_spu_direct_memcpy(dst, src, size); }
	u32 wait_on_spu_channel(uintptr_t thread, uintptr_t channel, u32 is_read) { return rpcs3_web_spu_direct_wait_on_channel(thread, channel, is_read); }
	u32 wait_spu_inbox(uintptr_t thread, u32 channel) { return rpcs3_web_spu_direct_wait_inbox(thread, channel); }
	u64 get_timebased_time() { return rpcs3_web_spu_direct_get_tb(); }
#endif
	extern u32 rpcs3_web_vm_mmio_read32(uintptr_t base, u32 addr);
	extern void rpcs3_web_vm_mmio_write32(uintptr_t base, u32 addr, u32 value);
	u32 __read_maybe_mmio32(uintptr_t base, u32 addr) { return rpcs3_web_vm_mmio_read32(base, addr); }
	void __write_maybe_mmio32(uintptr_t base, u32 addr, u32 value) { rpcs3_web_vm_mmio_write32(base, addr, value); }
}
