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
	extern void rpcs3_web_ppu_direct_check(u32 thread, u64 addr);
	extern void rpcs3_web_ppu_direct_error(u32 thread, u64 addr, u32 op);
	extern void rpcs3_web_ppu_direct_trap(u32 thread, u64 addr);
	extern void rpcs3_web_ppu_direct_syscall(u32 thread, u64 code);
	extern u32 rpcs3_web_ppu_direct_hle_bridge(u32 thread, u32 base);
	extern u32 rpcs3_web_ppu_direct_hle_fnid(u32 thread, u32 faddr, u32 fnid, u32 return_pc);
	extern void rpcs3_web_ppu_direct_lv1call(u32 thread, u64 code);
	extern u64 rpcs3_web_ppu_direct_get_tb();
	extern u32 rpcs3_web_ppu_direct_lwarx(u32 thread, u64 addr);
	extern u32 rpcs3_web_ppu_direct_lwarx_at(u32 thread, u64 addr, u64 source_pc);
	extern u64 rpcs3_web_ppu_direct_ldarx(u32 thread, u64 addr);
	extern u64 rpcs3_web_ppu_direct_ldarx_at(u32 thread, u64 addr, u64 source_pc);
	extern u32 rpcs3_web_ppu_direct_stwcx(u32 thread, u64 addr, u32 value);
	extern u32 rpcs3_web_ppu_direct_stdcx(u32 thread, u64 addr, u64 value);

	void __check(u32 thread, u64 addr) { rpcs3_web_ppu_direct_check(thread, addr); }
	void __error(u32 thread, u64 addr, u32 op) { rpcs3_web_ppu_direct_error(thread, addr, op); }
	void __ppu_trap(u32 thread, u64 addr) { rpcs3_web_ppu_direct_trap(thread, addr); }
	void __syscall(u32 thread, u64 code) { rpcs3_web_ppu_direct_syscall(thread, code); }
	u32 __hle_bridge(u32 thread, u32 base) { return rpcs3_web_ppu_direct_hle_bridge(thread, base); }
	u32 __hle_call_fnid(u32 thread, u32 faddr, u32 fnid, u32 return_pc) { return rpcs3_web_ppu_direct_hle_fnid(thread, faddr, fnid, return_pc); }
	void __lv1call(u32 thread, u64 code) { rpcs3_web_ppu_direct_lv1call(thread, code); }
	u64 __get_tb() { return rpcs3_web_ppu_direct_get_tb(); }
	u32 __lwarx(u32 thread, u64 addr) { return rpcs3_web_ppu_direct_lwarx(thread, addr); }
	u32 __lwarx_at(u32 thread, u64 addr, u64 source_pc) { return rpcs3_web_ppu_direct_lwarx_at(thread, addr, source_pc); }
	u64 __ldarx(u32 thread, u64 addr) { return rpcs3_web_ppu_direct_ldarx(thread, addr); }
	u64 __ldarx_at(u32 thread, u64 addr, u64 source_pc) { return rpcs3_web_ppu_direct_ldarx_at(thread, addr, source_pc); }
	u32 __stwcx(u32 thread, u64 addr, u32 value) { return rpcs3_web_ppu_direct_stwcx(thread, addr, value); }
	u32 __stdcx(u32 thread, u64 addr, u64 value) { return rpcs3_web_ppu_direct_stdcx(thread, addr, value); }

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
}
