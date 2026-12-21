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

extern "C"
{
	// Direct C-ABI HLE entry points called straight from recompiled PPU code
	// without @__hle_call_fnid, OPD checks, cache lookups, or ppu_intrp_func_t
	// trampolines. In a single statically linked per-title binary with ThinLTO,
	// LLVM can inline these directly into the guest callers.

	RPCS3_DIRECT_EXPORT u64 rpcs3_direct_hle_sys_lwmutex_lock(ppu_thread* ppu, u32 lwmutex, u64 timeout)
	{
		return static_cast<u32>(sys_lwmutex_lock(*ppu, vm::ptr<sys_lwmutex_t>::make(lwmutex), timeout));
	}

	RPCS3_DIRECT_EXPORT u64 rpcs3_direct_hle_sys_lwmutex_unlock(ppu_thread* ppu, u32 lwmutex)
	{
		return static_cast<u32>(sys_lwmutex_unlock(*ppu, vm::ptr<sys_lwmutex_t>::make(lwmutex)));
	}

	RPCS3_DIRECT_EXPORT u64 rpcs3_direct_hle_sys_lwmutex_trylock(ppu_thread* ppu, u32 lwmutex)
	{
		return static_cast<u32>(sys_lwmutex_trylock(*ppu, vm::ptr<sys_lwmutex_t>::make(lwmutex)));
	}

	RPCS3_DIRECT_EXPORT u64 rpcs3_direct_hle_sys_lwmutex_create(ppu_thread* ppu, u32 lwmutex, u32 attr)
	{
		return static_cast<u32>(sys_lwmutex_create(
			*ppu,
			vm::ptr<sys_lwmutex_t>::make(lwmutex),
			vm::ptr<sys_lwmutex_attribute_t>::make(attr)));
	}

	RPCS3_DIRECT_EXPORT u64 rpcs3_direct_hle_sys_lwmutex_destroy(ppu_thread* ppu, u32 lwmutex)
	{
		return static_cast<u32>(sys_lwmutex_destroy(*ppu, vm::ptr<sys_lwmutex_t>::make(lwmutex)));
	}

	RPCS3_DIRECT_EXPORT u64 rpcs3_direct_hle_sys_time_get_system_time()
	{
		return sys_time_get_system_time();
	}

	RPCS3_DIRECT_EXPORT u64 rpcs3_direct_hle_sys_ppu_thread_get_id(ppu_thread* ppu, u32 id_ptr)
	{
		return static_cast<u32>(sys_ppu_thread_get_id(*ppu, vm::ptr<u64>::make(id_ptr)));
	}
}
