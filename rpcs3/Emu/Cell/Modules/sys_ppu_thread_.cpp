#include "stdafx.h"
#include "Emu/Cell/PPUModule.h"
#include "Emu/Cell/timers.hpp"
#include "Emu/Cell/lv2/sys_ppu_thread.h"
#include "Emu/Cell/lv2/sys_interrupt.h"
#include "Emu/Cell/lv2/sys_lwmutex.h"
#include "Emu/Cell/lv2/sys_mutex.h"
#include "util/vm.hpp"
#include "sysPrxForUser.h"

LOG_CHANNEL(sysPrxForUser);

vm::gvar<sys_lwmutex_t> g_ppu_atexit_lwm;
vm::gvar<vm::ptr<void()>[8]> g_ppu_atexit;
vm::gvar<u32> g_ppu_exit_mutex; // sys_process_exit2 mutex
vm::gvar<u32> g_ppu_once_mutex;
vm::gvar<sys_lwmutex_t> g_ppu_prx_lwm;

struct ppu_tls_allocator
{
	static constexpr u32 header_size = 0x30;
	static constexpr u32 pool_size = 0x40000;
	static constexpr u32 thread_pointer_offset = 0x7000 + header_size;

	u32 image_addr = 0;
	u32 image_size = 0;
	u32 slot_size = 0;
	u32 pool = 0;
	std::unique_ptr<atomic_t<bool>[]> used;

	u32 capacity() const
	{
		return pool && slot_size ? (pool_size - header_size) / slot_size : 0;
	}

	u32 slot_index(u32 addr) const
	{
		if (!pool || !slot_size || addr < pool + header_size)
			return umax;
		const u32 offset = addr - pool - header_size;
		const u32 index = offset / slot_size;
		return index < capacity() && offset % slot_size == 0 ? index : umax;
	}

	void set_pool(u32 base)
	{
		pool = base;
		used = std::make_unique<atomic_t<bool>[]>(capacity());
	}

	void set_image(u32 addr, u32 file_size, u32 memory_size)
	{
		ensure(file_size <= memory_size && memory_size <= u32{umax} - header_size);
		image_addr = addr;
		image_size = file_size;
		slot_size = memory_size + header_size;
	}
};

void serialize_ppu_tls(utils::serial& ar)
{
	if (!ar.is_writing())
		g_fxo->need<ppu_tls_allocator>();

	auto& tls = g_fxo->get<ppu_tls_allocator>();
	ar(tls.image_addr, tls.image_size, tls.slot_size, tls.pool);
	if (!ar.is_writing())
	{
		ensure(!tls.slot_size || (tls.slot_size >= tls.header_size && tls.image_size <= tls.slot_size - tls.header_size));
		tls.set_pool(tls.pool);
	}
	for (u32 i = 0; i < tls.capacity(); ++i)
	{
		bool used = ar.is_writing() && tls.used[i].load();
		ar(used);
		if (!ar.is_writing())
			tls.used[i] = used;
	}
}

void restore_legacy_ppu_tls(u32 image_addr, u32 image_size, u32 memory_size)
{
	auto& tls = g_fxo->get<ppu_tls_allocator>();
	// The HLE TLS initializer creates the private process-exit mutex. Games
	// that initialized TLS in guest firmware use their own allocator instead.
	if (tls.slot_size || !g_ppu_exit_mutex || !*g_ppu_exit_mutex)
		return;

	tls.set_image(image_addr, image_size, memory_size);
	std::vector<u32> live_slots;
	idm::select<named_thread<ppu_thread>>([&](u32, ppu_thread& ppu)
	{
		const auto joiner = ppu.joiner.load();
		if (joiner != ppu_join_status::zombie && joiner != ppu_join_status::exited &&
			ppu.gpr[13] >= tls.thread_pointer_offset && ppu.gpr[13] <= u32{umax})
			live_slots.push_back(static_cast<u32>(ppu.gpr[13]) - tls.thread_pointer_offset);
	});

	const auto memory = vm::get(vm::main);
	for (const u32 slot : live_slots)
	{
		const auto [base, allocation] = memory->peek(slot, tls.slot_size);
		if (!allocation || allocation->size() != tls.pool_size || slot < base + tls.header_size ||
			(slot - base - tls.header_size) % tls.slot_size)
			continue;

		// Standalone allocations begin at their mapping base. Only the shared
		// pool reserves a prefix before its first aligned TLS slot.
		if (!tls.pool)
			tls.set_pool(base);
		ensure(tls.pool == base);
		if (const u32 index = tls.slot_index(slot); index != umax)
			tls.used[index] = true;
	}
}

static u32 ppu_alloc_tls()
{
	auto& tls = g_fxo->get<ppu_tls_allocator>();
	if (!tls.slot_size)
		return 0;

	u32 addr = 0;

	for (u32 i = 0; i < tls.capacity(); i++)
	{
		if (!tls.used[i] && tls.used[i].exchange(true) == false)
		{
			// Default (small) TLS allocation
			addr = tls.pool + tls.header_size + i * tls.slot_size;
			break;
		}
	}

	if (!addr)
	{
		// Alternative (big) TLS allocation
		addr = vm::alloc(tls.slot_size, vm::main);
		if (!addr)
			return 0;
	}

	std::memset(vm::base(addr), 0, tls.header_size);
	if (tls.image_size)
		std::memcpy(vm::base(addr + tls.header_size), vm::base(tls.image_addr), tls.image_size);
	std::memset(vm::base(addr + tls.header_size + tls.image_size), 0, tls.slot_size - tls.header_size - tls.image_size);
	return addr;
}

static void ppu_free_tls(u32 addr)
{
	auto& tls = g_fxo->get<ppu_tls_allocator>();
	const u32 i = tls.slot_index(addr);

	if (i == umax)
	{
		// Alternative TLS allocation detected
		ensure(vm::dealloc(addr, vm::main));
		return;
	}

	if (tls.used[i].exchange(false) == false)
	{
		sysPrxForUser.error("ppu_free_tls(0x%x): deallocation failed", addr);
		return;
	}
}

void sys_initialize_tls(ppu_thread& ppu, u64 main_thread_id, u32 tls_seg_addr, u32 tls_seg_size, u32 tls_mem_size)
{
	sysPrxForUser.notice("sys_initialize_tls(thread_id=0x%llx, addr=*0x%x, size=0x%x, mem_size=0x%x)", main_thread_id, tls_seg_addr, tls_seg_size, tls_mem_size);

	// Uninitialized TLS expected.
	if (ppu.gpr[13] != 0) return;

	ppu.state += cpu_flag::wait;

	// Initialize TLS memory
	auto& tls = g_fxo->get<ppu_tls_allocator>();
	tls.set_image(tls_seg_addr, tls_seg_size, tls_mem_size);
	tls.set_pool(ensure(vm::alloc(tls.pool_size, vm::main)));

	// Allocate TLS for main thread
	ppu.gpr[13] = ensure(ppu_alloc_tls()) + tls.thread_pointer_offset;

	sysPrxForUser.notice("TLS initialized (addr=0x%x, size=0x%x, max=0x%x)", tls.pool, tls.slot_size, tls.capacity());

	// TODO
	g_spu_printf_agcb = vm::null;
	g_spu_printf_dgcb = vm::null;
	g_spu_printf_atcb = vm::null;
	g_spu_printf_dtcb = vm::null;

	vm::var<sys_lwmutex_attribute_t> lwa;
	lwa->protocol   = SYS_SYNC_PRIORITY;
	lwa->recursive  = SYS_SYNC_RECURSIVE;
	lwa->name_u64   = "atexit!\0"_u64;
	sys_lwmutex_create(ppu, g_ppu_atexit_lwm, lwa);

	vm::var<sys_mutex_attribute_t> attr;
	attr->protocol  = SYS_SYNC_PRIORITY;
	attr->recursive = SYS_SYNC_NOT_RECURSIVE;
	attr->pshared   = SYS_SYNC_NOT_PROCESS_SHARED;
	attr->adaptive  = SYS_SYNC_NOT_ADAPTIVE;
	attr->ipc_key   = 0;
	attr->flags     = 0;
	attr->name_u64  = "_lv2ppu\0"_u64;
	sys_mutex_create(ppu, g_ppu_once_mutex, attr);

	attr->recursive = SYS_SYNC_RECURSIVE;
	attr->name_u64  = "_lv2tls\0"_u64;
	sys_mutex_create(ppu, g_ppu_exit_mutex, attr);

	lwa->protocol   = SYS_SYNC_PRIORITY;
	lwa->recursive  = SYS_SYNC_RECURSIVE;
	lwa->name_u64   = "_lv2prx\0"_u64;
	sys_lwmutex_create(ppu, g_ppu_prx_lwm, lwa);
	// TODO: missing prx initialization
#ifdef RPCS3_WEB
	extern error_code sysmoduleInitializeWeb(ppu_thread& ppu);
	if (const error_code result = sysmoduleInitializeWeb(ppu); result != CELL_OK)
	{
		sysPrxForUser.error("Failed to initialize browser HLE sysmodule mutex: 0x%x", result + 0u);
	}
#endif
}

error_code sys_ppu_thread_create(ppu_thread& ppu, vm::ptr<u64> thread_id, u32 entry, u64 arg, s32 prio, u32 stacksize, u64 flags, vm::cptr<char> threadname)
{
	ppu.state += cpu_flag::wait;

	sysPrxForUser.warning("sys_ppu_thread_create(thread_id=*0x%x, entry=0x%x, arg=0x%llx, prio=%d, stacksize=0x%x, flags=0x%llx, threadname=%s)",
		thread_id, entry, arg, prio, stacksize, flags, threadname);

	if (!thread_id)
	{
		return CELL_ENOMEM;
	}

	// Allocate TLS
	const u32 tls_addr = ppu_alloc_tls();

	if (!tls_addr)
	{
		return CELL_ENOMEM;
	}

	// Call the syscall
	if (error_code res = _sys_ppu_thread_create(ppu, thread_id, vm::make_var(ppu_thread_param_t{ vm::cast(entry), tls_addr + ppu_tls_allocator::thread_pointer_offset }), arg, 0, prio, stacksize, flags, threadname))
	{
		ppu_free_tls(tls_addr);
		return res;
	}

	if (flags & SYS_PPU_THREAD_CREATE_INTERRUPT)
	{
		return CELL_OK;
	}

	// Run the thread
	if (error_code res = sys_ppu_thread_start(ppu, static_cast<u32>(*thread_id)))
	{
		return res;
	}

	return CELL_OK;
}

error_code sys_ppu_thread_get_id(ppu_thread& ppu, vm::ptr<u64> thread_id)
{
	sysPrxForUser.trace("sys_ppu_thread_get_id(thread_id=*0x%x)", thread_id);

	if (!thread_id) [[unlikely]]
	{
		return CELL_EFAULT;
	}

	*thread_id = ppu.id;

#ifdef RPCS3_WEB
	// Games such as LittleBigPlanet 2 poll async job queues on worker threads via a
	// non-sleeping loop (__0x30bc74 -> __0x30b534(0) -> sys_ppu_thread_get_id) that
	// neither sleeps nor yields when called off the queue-owner thread, burning 100%
	// CPU and starving the 2 LV2 ONPROC PPU slots. Detect rapid back-to-back calls
	// on the same thread and briefly sleep in LV2 so the owner thread can run.
	thread_local u64 tl_last_get_id_time = 0;
	thread_local u32 tl_get_id_streak = 0;
	const u64 now = get_system_time();
	if (now - tl_last_get_id_time < 100)
	{
		if (++tl_get_id_streak >= 4)
		{
			if (!ppu.test_stopped())
			{
				ppu.state += cpu_flag::wait;
				lv2_obj::sleep(ppu, 500);
				lv2_obj::wait_timeout(500, &ppu, true, true);
				static_cast<void>(ppu.test_stopped());
			}
			tl_last_get_id_time = get_system_time();
			return CELL_OK;
		}
	}
	else
	{
		tl_get_id_streak = 1;
	}
	tl_last_get_id_time = now;
#endif

	return CELL_OK;
}

void sys_ppu_thread_exit(ppu_thread& ppu, u64 val)
{
	sysPrxForUser.trace("sys_ppu_thread_exit(val=0x%llx)", val);

	// Call registered atexit functions
	ensure(!sys_lwmutex_lock(ppu, g_ppu_atexit_lwm, 0));

	for (auto ptr : *g_ppu_atexit)
	{
		if (ptr)
		{
			ptr(ppu);
		}
	}

	ensure(!sys_lwmutex_unlock(ppu, g_ppu_atexit_lwm));

	// Deallocate TLS
	ppu_free_tls(vm::cast(ppu.gpr[13]) - ppu_tls_allocator::thread_pointer_offset);

	// Call the syscall
	_sys_ppu_thread_exit(ppu, val);
}

error_code sys_ppu_thread_register_atexit(ppu_thread& ppu, vm::ptr<void()> func)
{
	sysPrxForUser.notice("sys_ppu_thread_register_atexit(ptr=*0x%x)", func);

	sys_lwmutex_locker lock(ppu, g_ppu_atexit_lwm);

	for (auto ptr : *g_ppu_atexit)
	{
		if (ptr == func)
		{
			return CELL_EPERM;
		}
	}

	for (auto& pf : *g_ppu_atexit)
	{
		if (!pf)
		{
			pf = func;
			return CELL_OK;
		}
	}

	return CELL_ENOMEM;
}

error_code sys_ppu_thread_unregister_atexit(ppu_thread& ppu, vm::ptr<void()> func)
{
	sysPrxForUser.notice("sys_ppu_thread_unregister_atexit(ptr=*0x%x)", func);

	sys_lwmutex_locker lock(ppu, g_ppu_atexit_lwm);

	for (auto& pp : *g_ppu_atexit)
	{
		if (pp == func)
		{
			pp = vm::null;
			return CELL_OK;
		}
	}

	return CELL_ESRCH;
}

void sys_ppu_thread_once(ppu_thread& ppu, vm::ptr<s32> once_ctrl, vm::ptr<void()> init)
{
	sysPrxForUser.notice("sys_ppu_thread_once(once_ctrl=*0x%x, init=*0x%x)", once_ctrl, init);

	ensure(sys_mutex_lock(ppu, *g_ppu_once_mutex, 0) == CELL_OK);

	if (*once_ctrl == SYS_PPU_THREAD_ONCE_INIT)
	{
		// Call init function using current thread context
		init(ppu);
		*once_ctrl = SYS_PPU_THREAD_DONE_INIT;
	}

	ensure(sys_mutex_unlock(ppu, *g_ppu_once_mutex) == CELL_OK);
}

error_code sys_interrupt_thread_disestablish(ppu_thread& ppu, u32 ih)
{
	sysPrxForUser.trace("sys_interrupt_thread_disestablish(ih=0x%x)", ih);

	// Recovered TLS pointer
	vm::var<u64> r13;

	// Call the syscall
	if (error_code res = _sys_interrupt_thread_disestablish(ppu, ih, r13))
	{
		return res;
	}

	// Deallocate TLS
	ppu_free_tls(vm::cast(*r13) - ppu_tls_allocator::thread_pointer_offset);
	return CELL_OK;
}

void sysPrxForUser_sys_ppu_thread_init()
{
	// Private
	REG_VAR(sysPrxForUser, g_ppu_atexit_lwm).flag(MFF_HIDDEN);
	REG_VAR(sysPrxForUser, g_ppu_once_mutex).flag(MFF_HIDDEN);
	REG_VAR(sysPrxForUser, g_ppu_atexit).flag(MFF_HIDDEN);
	REG_VAR(sysPrxForUser, g_ppu_prx_lwm).flag(MFF_HIDDEN);
	REG_VAR(sysPrxForUser, g_ppu_exit_mutex).flag(MFF_HIDDEN);

	REG_FUNC(sysPrxForUser, sys_initialize_tls).flag(MFF_WEB_AOT_HLE).args = {"main_thread_id", "tls_seg_addr", "tls_seg_size", "tls_mem_size"};
	REG_FUNC(sysPrxForUser, sys_ppu_thread_create).flag(MFF_WEB_AOT_HLE);
#ifdef RPCS3_WEB
	REG_FUNC(sysPrxForUser, sys_ppu_thread_get_id).flag(MFF_FORCED_HLE);
#else
	REG_FUNC(sysPrxForUser, sys_ppu_thread_get_id).flag(MFF_WEB_AOT_HLE);
#endif
	REG_FUNC(sysPrxForUser, sys_ppu_thread_exit).flag(MFF_WEB_AOT_HLE);
	REG_FUNC(sysPrxForUser, sys_ppu_thread_once);
	REG_FUNC(sysPrxForUser, sys_ppu_thread_register_atexit);
	REG_FUNC(sysPrxForUser, sys_ppu_thread_unregister_atexit);
	REG_FUNC(sysPrxForUser, sys_interrupt_thread_disestablish);
}
