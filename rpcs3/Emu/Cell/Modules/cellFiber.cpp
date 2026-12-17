#include "stdafx.h"
#include "Emu/Cell/PPUModule.h"
#include "Emu/Cell/lv2/sys_semaphore.h"
#include "Emu/Cell/lv2/sys_time.h"
#include "Emu/Memory/vm_reservation.h"
#include "Utilities/FiberFirmwareAbi.h"

#include "cellFiber.h"

LOG_CHANNEL(cellFiber);

#ifdef RPCS3_WEB
extern fiber_firmware_abi::scheduler_view ppu_web_find_fiber_scheduler(u32 export_opd);
extern bool ppu_web_stage_hle_transfer(ppu_thread& ppu, u32 continuation);
extern atomic_t<bool> g_web_strict_aot;

bool ppu_web_fiber_call_on_stack(ppu_thread& ppu, u32 firmware_pc)
{
	const u64 old_stack = ppu.gpr[1];
	const u64 new_stack = ppu.gpr[5];
	const u32 opd = static_cast<u32>(ppu.gpr[3]);
	if (!old_stack || !new_stack || (old_stack & 15) || (new_stack & 15) || (opd & 3) ||
		old_stack > u32{umax} - 24u || new_stack > u32{umax} - 48u || !opd || opd > u32{umax} - 8u)
		return false;

	// The firmware writes its stack frame before reading the descriptor.
	// Leave aliased or inaccessible inputs to the compiled implementation.
	const auto overlaps = [opd](u64 start, u32 size)
	{
		return start < opd + 8 && opd < start + size;
	};
	if (overlaps(old_stack + 16, 8) || overlaps(new_stack, 8) || overlaps(new_stack + 40, 8) ||
		!vm::check_addr(static_cast<u32>(old_stack) + 16, vm::page_writable, 8) ||
		!vm::check_addr(static_cast<u32>(new_stack), vm::page_writable, 48))
		return false;
	std::array<be_t<u32>, 2> callback{};
	if (!vm::try_access(opd, callback.data(), sizeof(callback), false) ||
		!vm::check_addr<4>(callback[0] & ~3u, vm::page_executable))
		return false;

	// The original return sequence restores the caller's TOC, SP and LR.
	vm::write64(static_cast<u32>(new_stack), old_stack, &ppu);
	vm::write64(static_cast<u32>(old_stack) + 16, ppu.lr, &ppu);
	vm::write64(static_cast<u32>(new_stack) + 40, ppu.gpr[2], &ppu);
	ppu.gpr[0] = callback[0];
	ppu.gpr[1] = new_stack;
	ppu.gpr[2] = callback[1];
	ppu.gpr[3] = ppu.gpr[4];
	ppu.gpr[7] = opd;
	ppu.gpr[8] = old_stack;
	ppu.gpr[9] = new_stack - old_stack;
	ppu.ctr = callback[0];
	ppu.lr = firmware_pc + fiber_firmware_abi::call_on_stack_return_offset;
	ppu.cia = callback[0] & ~3u;
	return true;
}
#endif

namespace
{
#ifdef RPCS3_WEB
	struct running_fiber
	{
		u32 address{};
		u32 scheduler{};
	};

	bool stage_fiber_export(ppu_thread& ppu, u32 opd, const fiber_firmware_abi::scheduler_view& resource)
	{
		be_t<u32> entry{};
		if (!vm::try_access(opd, &entry, sizeof(entry), false) || !ppu_web_stage_hle_transfer(ppu, entry))
			return false;
		ppu.gpr[2] = resource.toc;
		return true;
	}

	constexpr u32 fiber_scheduler_lock_held = 0x01000000;

	bool try_acquire_fiber_scheduler_lock(ppu_thread& ppu, vm::ptr<u32> lock)
	{
		ppu.state += cpu_flag::wait;
		return vm::reservation_op<true>(ppu, lock, [](be_t<u32>& value)
		{
			if (value)
				return false;
			value = fiber_scheduler_lock_held;
			return true;
		});
	}

	s32 release_fiber_scheduler_lock(ppu_thread& ppu, vm::ptr<u32> lock, const fiber_firmware_abi::scheduler_view& resource)
	{
		if (vm::reservation_op<true>(ppu, lock, [](be_t<u32>& value)
		{
			if (value != fiber_scheduler_lock_held)
				return false;
			value = 0u;
			return true;
		}))
			return CELL_OK;

		ppu.gpr[3] = lock.addr();
		ppu.fast_call(resource.join_unlock_pc, resource.toc);
		return static_cast<s32>(ppu.gpr[3]);
	}

	struct fiber_initial_context
	{
		be_t<u32> state, next;
		u8 before_resume_entry[8];
		be_t<u32> resume_entry;
		u8 before_resume_argument[4];
		be_t<u64> resume_argument;
		be_t<u32> stack_pointer;
		u8 saved_registers[508];
		be_t<u32> debugger_handle;
		u8 before_name[4];
		char name[32];
		be_t<u32> stack_base, stack_size, initial_entry, sdk_version;
		be_t<u64> initial_argument;
		u8 tail[32];
	};

	struct fiber_creation_record
	{
		be_t<u32> state, ready_next, scheduler;
		u8 priority;
		u8 before_metadata[3];
		be_t<u32> metadata;
		u8 before_metadata_argument[4];
		be_t<u64> metadata_argument;
		u8 before_context[96];
		fiber_initial_context context;
		be_t<u32> entry, exit_callback;
		be_t<u64> argument, exit_argument;
		be_t<s32> exit_status;
		be_t<u32> options, list_previous, list_next, self;
		u8 before_debugger_handle[12];
		be_t<u32> debugger_handle;
		u8 tail[68];
	};
	static_assert(sizeof(fiber_initial_context) == 640 && offsetof(fiber_initial_context, name) == 552);
	static_assert(sizeof(fiber_creation_record) == sizeof(CellFiberPpu) && offsetof(fiber_creation_record, context) == 128);
	static_assert(offsetof(fiber_creation_record, list_previous) == 800);

	s32 read_fiber_tls_slot(ppu_thread& ppu, const fiber_firmware_abi::scheduler_view& resource, u32& slot)
	{
		be_t<s32> offset{};
		if (!vm::try_access(resource.tls_word, &offset, sizeof(offset), false))
			return static_cast<s32>(CELL_EFAULT);
		slot = static_cast<u32>(ppu.gpr[13] + offset.value() + 32);
		if (offset == -1 || !slot)
			return static_cast<s32>(CELL_FIBER_ERROR_NOSYSINIT);
		return CELL_OK;
	}

	s32 read_running_fiber(ppu_thread& ppu, const fiber_firmware_abi::scheduler_view& resource, running_fiber& result)
	{
		u32 slot{};
		if (const s32 error = read_fiber_tls_slot(ppu, resource, slot))
			return error;
		be_t<u32> fiber{}, owner{};
		if (!vm::try_access(slot, &fiber, sizeof(fiber), false))
			return static_cast<s32>(CELL_EFAULT);
		if (!fiber)
			return static_cast<s32>(CELL_FIBER_ERROR_PERM);
		if (!vm::try_access(fiber + 8, &owner, sizeof(owner), false))
			return static_cast<s32>(CELL_EFAULT);
		result = {fiber, owner};
		return CELL_OK;
	}

	s64 enter_fiber_scheduler(ppu_thread& ppu, const fiber_firmware_abi::scheduler_view& resource, u32 owner,
		u32 frame_size, u32 resume_pc, u64 operation)
	{
		const u64 caller_sp = ppu.gpr[1];
		if (caller_sp < frame_size || caller_sp > u32{umax} - 24 || (caller_sp & 15))
			return static_cast<s32>(CELL_EFAULT);
		const u32 frame = static_cast<u32>(caller_sp - frame_size);
		if (!vm::check_addr(frame, vm::page_writable, frame_size + 24))
			return static_cast<s32>(CELL_EFAULT);
		if (!ppu_web_stage_hle_transfer(ppu, resource.call_pc))
			return static_cast<s32>(CELL_FIBER_ERROR_STAT);

		// Build the guest ABI frame expected by the compiled scheduler and
		// leave the caller's link register for its compiled return sequence.
		vm::write64(frame, caller_sp, &ppu);
		vm::write64(static_cast<u32>(caller_sp) + 16, ppu.lr, &ppu);
		ppu.gpr[1] = frame;
		ppu.gpr[2] = resource.toc;
		ppu.gpr[4] = owner;
		ppu.gpr[5] = operation;
		ppu.gpr[6] = frame + 112;
		ppu.gpr[7] = 0;
		ppu.lr = resume_pc;
		return resource.call_argument;
	}
#endif

	template <typename T>
	error_code write_fiber_attribute(vm::ptr<T> attr, T& initialized)
	{
#ifdef RPCS3_WEB
		if (!vm::web_is_contiguous(attr.addr(), sizeof(initialized)))
		{
			return vm::try_access(attr.addr(), &initialized, sizeof(initialized), true) ? CELL_OK : CELL_EFAULT;
		}
#endif
		std::memcpy(attr.get_ptr(), &initialized, sizeof(initialized));
		vm::note_write(attr.addr(), sizeof(initialized));
		return CELL_OK;
	}
}

template <>
void fmt_class_string<CellFiberError>::format(std::string& out, u64 arg)
{
	format_enum(out, arg, [](CellFiberError value)
	{
		switch (value)
		{
			STR_CASE(CELL_FIBER_ERROR_AGAIN);
			STR_CASE(CELL_FIBER_ERROR_INVAL);
			STR_CASE(CELL_FIBER_ERROR_NOMEM);
			STR_CASE(CELL_FIBER_ERROR_DEADLK);
			STR_CASE(CELL_FIBER_ERROR_PERM);
			STR_CASE(CELL_FIBER_ERROR_BUSY);
			STR_CASE(CELL_FIBER_ERROR_ABORT);
			STR_CASE(CELL_FIBER_ERROR_STAT);
			STR_CASE(CELL_FIBER_ERROR_ALIGN);
			STR_CASE(CELL_FIBER_ERROR_NULL_POINTER);
			STR_CASE(CELL_FIBER_ERROR_NOSYSINIT);
		}

		return unknown;
	});
}

s64 _cellFiberPpuInitialize([[maybe_unused]] ppu_thread& ppu, [[maybe_unused]] u64 tls_slot)
{
#ifdef RPCS3_WEB
	const auto& function = ppu_module_manager::find_static_function<&_cellFiberPpuInitialize>();
	if (const u32 word = ppu_web_find_fiber_scheduler(function.export_addr ? *function.export_addr : 0).tls_word)
	{
		const u64 displacement = tls_slot - ppu.gpr[13];
		be_t<u32> stored = static_cast<u32>(displacement);
		if (!vm::try_access(word, &stored, sizeof(stored), true))
			return std::bit_cast<s32>(static_cast<u32>(CELL_EFAULT));
		return std::bit_cast<s64>(displacement);
	}
#endif
	cellFiber.todo("_cellFiberPpuInitialize()");

	return CELL_OK;
}

error_code _cellFiberPpuSchedulerAttributeInitialize(vm::ptr<CellFiberPpuSchedulerAttribute> attr, u32 sdkVersion)
{
	cellFiber.trace("_cellFiberPpuSchedulerAttributeInitialize(attr=*0x%x, sdkVersion=0x%x)", attr, sdkVersion);

	if (!attr)
	{
		return CELL_FIBER_ERROR_NULL_POINTER;
	}

	if (!attr.aligned())
	{
		return CELL_FIBER_ERROR_ALIGN;
	}

	CellFiberPpuSchedulerAttribute initialized{};
	initialized.magic = 0x44007515864e5f4cull;
	initialized.sdkVersion = sdkVersion;
	return write_fiber_attribute(attr, initialized);
}

s64 cellFiberPpuInitializeScheduler([[maybe_unused]] ppu_thread& ppu, vm::ptr<CellFiberPpuScheduler> scheduler, vm::ptr<CellFiberPpuSchedulerAttribute> attr)
{
	if (!scheduler)
		return static_cast<s32>(CELL_FIBER_ERROR_NULL_POINTER);

	if (!scheduler.aligned() || !attr.aligned())
		return static_cast<s32>(CELL_FIBER_ERROR_ALIGN);

#ifdef RPCS3_WEB
	const auto& function = ppu_module_manager::find_static_function<&cellFiberPpuInitializeScheduler>();
	const u32 opd = function.export_addr ? *function.export_addr : 0;
	const auto resource = ppu_web_find_fiber_scheduler(opd);
	if (resource.tls_word)
	{
		cellFiber.trace("cellFiberPpuInitializeScheduler(scheduler=*0x%x, attr=*0x%x)", scheduler, attr);
		CellFiberPpuSchedulerAttribute options{};
		if (attr)
		{
			if (!vm::try_access(attr.addr(), &options, sizeof(options), false))
				return static_cast<s32>(CELL_EFAULT);
			if (options.magic != 0x44007515864e5f4cull)
				return static_cast<s32>(CELL_FIBER_ERROR_INVAL);
		}

		u32 tls_slot{};
		if (const s32 error = read_fiber_tls_slot(ppu, resource, tls_slot))
			return error;

		if (options.debuggerSupport)
		{
			// The debugger setup registers firmware callbacks and an event
			// port. Continue in the statically linked scheduler provider.
			if (!stage_fiber_export(ppu, opd, resource))
				return static_cast<s32>(CELL_FIBER_ERROR_STAT);
			ppu.gpr[4] = attr.addr();
			return scheduler.addr();
		}

		using namespace fiber_firmware_abi;
		const u32 base = scheduler.addr();
		CellFiberPpuScheduler initial{};
		initial.skip[scheduler_state_offset] = 1;
		if (!vm::check_addr(tls_slot + 12, vm::page_writable, sizeof(u32)) ||
			!vm::try_access(base, &initial, sizeof(initial), true))
			return static_cast<s32>(CELL_EFAULT);

		for (const u32 list : {scheduler_ready_list_offset, scheduler_fiber_list_offset})
		{
			vm::write32(base + list, base + list, &ppu);
			vm::write32(base + list + sizeof(u32), base + list, &ppu);
		}
		if (attr)
		{
			const u64 ticks = sys_time_get_timebase_frequency() * options.autoCheckFlagsIntervalUsec / 1'000'000;
			vm::write64(base + scheduler_flag_check_interval_offset, ticks, &ppu);
			vm::write8(base + scheduler_auto_check_flags_offset, static_cast<bool>(options.autoCheckFlags));
		}
		vm::write32(tls_slot + 12, 0, &ppu);

		vm::var<sys_semaphore_attribute_t> semaphore_attr(sys_semaphore_attribute_t{});
		semaphore_attr->protocol = SYS_SYNC_PRIORITY;
		semaphore_attr->pshared = SYS_SYNC_NOT_PROCESS_SHARED;
		semaphore_attr->name_u64 = "_fibRt\0\0"_u64;
		const auto lock_id = vm::ptr<u32>::make(base + scheduler_lock_offset + sizeof(u32));
		if (const auto error = sys_semaphore_create(ppu, lock_id, semaphore_attr, 0, 1))
			return +error;
		const auto event_id = vm::ptr<u32>::make(base + scheduler_event_offset + sizeof(u32));
		if (const auto error = sys_semaphore_create(ppu, event_id, semaphore_attr, 0, 1))
		{
			sys_semaphore_destroy(ppu, *lock_id);
			return +error;
		}

		// RPCS3's cellLibprof trace registration has no active provider.
		vm::write32(base + scheduler_trace_start_id_offset, umax, &ppu);
		vm::write32(base + scheduler_trace_stop_id_offset, umax, &ppu);
		return CELL_OK;
	}
#endif
	cellFiber.todo("cellFiberPpuInitializeScheduler(scheduler=*0x%x, attr=*0x%x)", scheduler, attr);
	return CELL_OK;
}

s64 cellFiberPpuFinalizeScheduler([[maybe_unused]] ppu_thread& ppu, vm::ptr<CellFiberPpuScheduler> scheduler)
{
	if (!scheduler)
		return static_cast<s32>(CELL_FIBER_ERROR_NULL_POINTER);

	if (!scheduler.aligned())
		return static_cast<s32>(CELL_FIBER_ERROR_ALIGN);

#ifdef RPCS3_WEB
	const auto& function = ppu_module_manager::find_static_function<&cellFiberPpuFinalizeScheduler>();
	const u32 opd = function.export_addr ? *function.export_addr : 0;
	const auto resource = ppu_web_find_fiber_scheduler(opd);
	if (resource.tls_word)
	{
		cellFiber.trace("cellFiberPpuFinalizeScheduler(scheduler=*0x%x)", scheduler);
		u32 tls_slot{};
		if (const s32 error = read_fiber_tls_slot(ppu, resource, tls_slot))
			return error;

		using namespace fiber_firmware_abi;
		const u32 base = scheduler.addr();
		if (!vm::check_addr(base, vm::page_writable, sizeof(CellFiberPpuScheduler)))
			return static_cast<s32>(CELL_EFAULT);
		if (vm::read8(base + scheduler_state_offset) != 1)
			return static_cast<s32>(CELL_FIBER_ERROR_STAT);

		const auto continue_in_firmware = [&]() -> s64
		{
			if (!stage_fiber_export(ppu, opd, resource))
				return static_cast<s32>(CELL_FIBER_ERROR_STAT);
			return base;
		};
		if (vm::read32(base + scheduler_trace_start_id_offset) != umax ||
			vm::read32(base + scheduler_trace_stop_id_offset) != umax ||
			vm::read32(base + scheduler_debugger_port_offset))
			return continue_in_firmware();

		// Claim the firmware lock only when its owner and waiter counts are
		// zero. A contended acquire can suspend in the original routine.
		const auto lock = vm::ptr<u32>::make(base + scheduler_lock_offset);
		if (!try_acquire_fiber_scheduler_lock(ppu, lock))
			return continue_in_firmware();

		const u32 fiber_list = base + scheduler_fiber_list_offset;
		const bool empty = vm::read32(fiber_list) == fiber_list;
		s32 result = CELL_OK;
		const auto state = vm::ptr<u32>::make(base + scheduler_worker_state_offset);
		vm::reservation_op<true>(ppu, state, [&](be_t<u32>& value)
		{
			constexpr u32 worker_mask = 0xff000000;
			if ((value & scheduler_state_mask) != scheduler_active_state)
				result = static_cast<s32>(CELL_FIBER_ERROR_STAT);
			else if (!empty || (value & worker_mask))
				result = static_cast<s32>(CELL_FIBER_ERROR_BUSY);
			else
			{
				value = value & ~scheduler_state_mask;
				return true;
			}
			return false;
		});

		if (const s32 error = release_fiber_scheduler_lock(ppu, lock, resource))
			return error;
		if (result)
			return result;

		if (const auto error = sys_semaphore_destroy(ppu, vm::read32(base + scheduler_lock_offset + sizeof(u32))))
			return +error;
		return +sys_semaphore_destroy(ppu, vm::read32(base + scheduler_event_offset + sizeof(u32)));
	}
#endif
	cellFiber.todo("cellFiberPpuFinalizeScheduler(scheduler=*0x%x)", scheduler);
	return CELL_OK;
}

s64 cellFiberPpuRunFibers([[maybe_unused]] ppu_thread& ppu, vm::ptr<CellFiberPpuScheduler> scheduler)
{
	if (!scheduler)
		return static_cast<s32>(CELL_FIBER_ERROR_NULL_POINTER);

	if (!scheduler.aligned())
		return static_cast<s32>(CELL_FIBER_ERROR_ALIGN);

#ifdef RPCS3_WEB
	const auto& function = ppu_module_manager::find_static_function<&cellFiberPpuRunFibers>();
	const auto resource = ppu_web_find_fiber_scheduler(function.export_addr ? *function.export_addr : 0);
	if (resource.tls_word)
	{
		cellFiber.trace("cellFiberPpuRunFibers(scheduler=*0x%x)", scheduler);
		u32 tls_slot{};
		if (const s32 error = read_fiber_tls_slot(ppu, resource, tls_slot))
			return error;

		be_t<u32> current_fiber{};
		if (!vm::try_access(tls_slot, &current_fiber, sizeof(current_fiber), false))
			return static_cast<s32>(CELL_EFAULT);
		if (current_fiber)
			return static_cast<s32>(CELL_FIBER_ERROR_PERM);

		using namespace fiber_firmware_abi;
		const u32 base = scheduler.addr();
		constexpr u32 frame_size = 176;
		const u64 caller_sp = ppu.gpr[1];
		if (caller_sp < frame_size || caller_sp > u32{umax} - 24 || (caller_sp & 15))
			return static_cast<s32>(CELL_EFAULT);
		const u32 frame = static_cast<u32>(caller_sp - frame_size);
		if (!vm::check_addr(frame, vm::page_writable, frame_size + 24) ||
			!vm::check_addr(tls_slot, vm::page_writable, 4 * sizeof(u32)) ||
			!vm::check_addr(base, vm::page_writable, sizeof(CellFiberPpuScheduler)))
			return static_cast<s32>(CELL_EFAULT);

		const auto worker_state = vm::ptr<u32>::make(base + scheduler_worker_state_offset);
		ppu.state += cpu_flag::wait;
		vm::write64(base + scheduler_flag_check_timestamp_offset, 0u, &ppu);
		if (!vm::reservation_op<true>(ppu, worker_state, [](be_t<u32>& word)
		{
			if ((word & scheduler_state_mask) != scheduler_active_state)
				return false;
			word = word.value() + scheduler_worker_increment;
			return true;
		}))
			return static_cast<s32>(CELL_FIBER_ERROR_STAT);
		if (!ppu_web_stage_hle_transfer(ppu, resource.run_call_pc))
		{
			vm::reservation_op<true>(ppu, worker_state, [](be_t<u32>& word)
			{
				word = word.value() - scheduler_worker_increment;
			});
			return static_cast<s32>(CELL_FIBER_ERROR_STAT);
		}

		vm::write32(tls_slot + 4, 0u, &ppu);
		vm::write32(tls_slot + 8, 1u, &ppu);
		vm::write32(tls_slot + 12, 0u, &ppu);

		// The scheduler can switch the guest stack. Its compiled return
		// continuation owns the worker cleanup and any subsequent iterations.
		vm::write64(frame, caller_sp, &ppu);
		vm::write64(static_cast<u32>(caller_sp) + 16, ppu.lr, &ppu);
		for (u32 reg = 26; reg < 32; ++reg)
			vm::write64(frame + 128 + (reg - 26) * sizeof(u64), ppu.gpr[reg], &ppu);
		vm::write8(frame + 112, 0);

		ppu.gpr[1] = frame;
		ppu.gpr[2] = resource.toc;
		ppu.gpr[4] = base;
		ppu.gpr[5] = 0;
		ppu.gpr[6] = frame + 116;
		ppu.gpr[7] = frame + 120;
		ppu.gpr[8] = 0;
		ppu.gpr[26] = worker_state.addr();
		ppu.gpr[27] = base;
		ppu.gpr[28] = tls_slot;
		ppu.gpr[29] = 0;
		ppu.gpr[30] = worker_state.addr();
		ppu.gpr[31] = base;
		ppu.lr = resource.run_return_pc;
		return resource.call_argument;
	}
#endif
	cellFiber.todo("cellFiberPpuRunFibers(scheduler=*0x%x)", scheduler);
	return CELL_OK;
}

error_code cellFiberPpuCheckFlags([[maybe_unused]] ppu_thread& ppu, vm::ptr<CellFiberPpuScheduler> scheduler)
{
	if (!scheduler)
	{
		return CELL_FIBER_ERROR_NULL_POINTER;
	}

	if (!scheduler.aligned())
	{
		return CELL_FIBER_ERROR_ALIGN;
	}

#ifdef RPCS3_WEB
	if (g_web_strict_aot)
	{
		using namespace fiber_firmware_abi;
		u8 state = 0;
		if (!vm::try_access(scheduler.addr() + scheduler_state_offset, &state, sizeof(state), false))
			return CELL_EFAULT;
		if (state != 1)
			return CELL_FIBER_ERROR_STAT;

		be_t<u32> waiters{};
		if (!vm::try_access(scheduler.addr() + scheduler_flag_waiters_offset, &waiters, sizeof(waiters), false))
			return CELL_EFAULT;
		if (!waiters)
			return CELL_OK;

		// The scheduler still owns the waiter list and its wakeup protocol.
		const auto& function = ppu_module_manager::find_static_function<&cellFiberPpuCheckFlags>();
		if (ppu_web_find_fiber_scheduler(function.export_addr ? *function.export_addr : 0).tls_word)
			return ppu_execute<&cellFiberPpuCheckFlags>(ppu, scheduler);
		return CELL_FIBER_ERROR_STAT;
	}
#endif
	cellFiber.todo("cellFiberPpuCheckFlags(scheduler=*0x%x)", scheduler);
	return CELL_OK;
}

error_code cellFiberPpuHasRunnableFiber([[maybe_unused]] ppu_thread& ppu, vm::ptr<CellFiberPpuScheduler> scheduler, vm::ptr<b8> flag)
{
	if (!scheduler || !flag)
	{
		return CELL_FIBER_ERROR_NULL_POINTER;
	}

	if (!scheduler.aligned())
	{
		return CELL_FIBER_ERROR_ALIGN;
	}

#ifdef RPCS3_WEB
	const auto& function = ppu_module_manager::find_static_function<&cellFiberPpuHasRunnableFiber>();
	if (ppu_web_find_fiber_scheduler(function.export_addr ? *function.export_addr : 0).tls_word)
	{
		using namespace fiber_firmware_abi;
		u8 state{};
		if (!vm::try_access(scheduler.addr() + scheduler_state_offset, &state, sizeof(state), false))
			return CELL_EFAULT;
		if (state != 1)
			return ppu_execute<&cellFiberPpuHasRunnableFiber>(ppu, scheduler, flag);

		u32 ready{};
		if (!vm::try_access(scheduler.addr() + scheduler_ready_flags_offset, &ready, sizeof(ready), false))
			return CELL_EFAULT;
		b8 runnable{ready != 0};
		if (!vm::try_access(flag.addr(), &runnable, sizeof(runnable), true))
			return CELL_EFAULT;
		return CELL_OK;
	}
#endif
	cellFiber.todo("cellFiberPpuHasRunnableFiber(scheduler=*0x%x, flag=*0x%x)", scheduler, flag);
	return CELL_OK;
}

error_code _cellFiberPpuAttributeInitialize(vm::ptr<CellFiberPpuAttribute> attr, u32 sdkVersion)
{
	cellFiber.trace("_cellFiberPpuAttributeInitialize(attr=*0x%x, sdkVersion=0x%x)", attr, sdkVersion);

	if (!attr)
	{
		return CELL_FIBER_ERROR_NULL_POINTER;
	}

	if (!attr.aligned())
	{
		return CELL_FIBER_ERROR_ALIGN;
	}

	CellFiberPpuAttribute initialized{};
	initialized.magic = 0xf784e782f9ea9359ull;
	initialized.sdkVersion = sdkVersion;
	constexpr char default_name[] = "*NO NAME*";
	std::memcpy(initialized.name, default_name, sizeof(default_name));
	return write_fiber_attribute(attr, initialized);
}

s64 cellFiberPpuCreateFiber([[maybe_unused]] ppu_thread& ppu, vm::ptr<CellFiberPpuScheduler> scheduler, vm::ptr<CellFiberPpu> fiber, vm::ptr<CellFiberPpuEntry> entry, u64 arg, u32 priority, vm::ptr<void> eaStack, u32 sizeStack, vm::cptr<CellFiberPpuAttribute> attr)
{
	if (!scheduler || !fiber || !entry || !eaStack)
		return static_cast<s32>(CELL_FIBER_ERROR_NULL_POINTER);

	if (!scheduler.aligned() || !fiber.aligned() || !eaStack.aligned(16) || (sizeStack & 15))
		return static_cast<s32>(CELL_FIBER_ERROR_ALIGN);

	if (priority > 3)
		return static_cast<s32>(CELL_FIBER_ERROR_INVAL);

#ifdef RPCS3_WEB
	const auto& function = ppu_module_manager::find_static_function<&cellFiberPpuCreateFiber>();
	const u32 opd = function.export_addr ? *function.export_addr : 0;
	const auto resource = ppu_web_find_fiber_scheduler(opd);
	if (resource.tls_word)
	{
		cellFiber.trace("cellFiberPpuCreateFiber(scheduler=*0x%x, fiber=*0x%x, entry=*0x%x, arg=0x%x, priority=%d, eaStack=*0x%x, sizeStack=0x%x, attr=*0x%x)", scheduler, fiber, entry, arg, priority, eaStack, sizeStack, attr);
		CellFiberPpuAttribute options{};
		std::memcpy(options.name, "*NO NAME*", sizeof("*NO NAME*"));
		if (attr)
		{
			if (!vm::try_access(attr.addr(), &options, sizeof(options), false))
				return static_cast<s32>(CELL_EFAULT);
			if (options.magic != 0xf784e782f9ea9359ull)
				return static_cast<s32>(CELL_FIBER_ERROR_INVAL);
		}

		u32 tls_slot{};
		if (const s32 error = read_fiber_tls_slot(ppu, resource, tls_slot))
			return error;

		using namespace fiber_firmware_abi;
		const u32 base = scheduler.addr();
		const u32 fiber_addr = fiber.addr();
		const u64 stack_end = u64{eaStack.addr()} + sizeStack;
		if (!vm::check_addr(base, vm::page_writable, sizeof(CellFiberPpuScheduler)) ||
			!vm::check_addr(fiber_addr, vm::page_writable, sizeof(CellFiberPpu)) ||
			!vm::check_addr(eaStack.addr(), vm::page_writable, 16))
			return static_cast<s32>(CELL_EFAULT);
		if (sizeStack < 16 || stack_end > (u64{1} << 32))
			return static_cast<s32>(CELL_FIBER_ERROR_INVAL);

		const auto continue_in_firmware = [&]() -> s64
		{
			if (!stage_fiber_export(ppu, opd, resource))
				return static_cast<s32>(CELL_FIBER_ERROR_STAT);
			return base;
		};
		if (!resource.fiber_bootstrap_opd || vm::read32(base + scheduler_debugger_port_offset) ||
			vm::read32(base + scheduler_trace_buffer_offset))
			return continue_in_firmware();

		const auto lock = vm::ptr<u32>::make(base + scheduler_lock_offset);
		if (!try_acquire_fiber_scheduler_lock(ppu, lock))
			return continue_in_firmware();
		const auto finish = [&](s32 result) -> s64
		{
			if (const s32 error = release_fiber_scheduler_lock(ppu, lock, resource))
				return error;
			return result;
		};
		if (vm::read8(base + scheduler_state_offset) != 1)
			return finish(static_cast<s32>(CELL_FIBER_ERROR_STAT));

		const u32 list = base + scheduler_fiber_list_offset;
		const u32 list_tail = vm::read32(list + sizeof(u32));
		const u32 ready_head = base + scheduler_priority_heads_offset + priority * sizeof(u32);
		const u32 ready_tail = base + scheduler_priority_tails_offset + priority * sizeof(u32);
		const u32 previous_ready = vm::read32(ready_tail);
		if (!list_tail || !vm::check_addr(list_tail, vm::page_writable, sizeof(u32)) ||
			(previous_ready && !vm::check_addr(previous_ready + offsetof(fiber_creation_record, ready_next), vm::page_writable, sizeof(u32))))
			return finish(static_cast<s32>(CELL_EFAULT));

		fiber_creation_record record{};
		if (!vm::try_access(fiber_addr, &record, sizeof(record), false))
			return finish(static_cast<s32>(CELL_EFAULT));
		record.state = 1u;
		record.ready_next = 0u;
		record.scheduler = base;
		record.priority = static_cast<u8>(priority);
		record.metadata = options.sdkVersion > 0x26ffffu ? options.__reserved0__.value() : 0u;
		record.metadata_argument = options.sdkVersion > 0x26ffffu ? options.__reserved1__.value() : 0ull;
		record.entry = entry.addr();
		record.exit_callback = options.onExitCallback.addr();
		record.argument = arg;
		record.options = options.onExitCallback ? 1u : 0u;
		if (options.onExitCallback)
			record.exit_argument = options.onExitCallbackArg;
		record.self = fiber_addr;
		record.debugger_handle = 0u;
		record.list_previous = list;
		record.list_next = list_tail;

		auto& context = record.context;
		context.state = 1u;
		context.next = 0u;
		context.stack_pointer = static_cast<u32>(stack_end - 1) & ~15u;
		context.stack_base = eaStack.addr();
		context.stack_size = sizeStack;
		context.resume_entry = resource.fiber_bootstrap_opd;
		context.initial_entry = resource.fiber_bootstrap_opd;
		context.resume_argument = fiber_addr;
		context.initial_argument = fiber_addr;
		context.debugger_handle = 0u;
		context.sdk_version = options.sdkVersion;
		std::memset(context.name, 0, sizeof(context.name));
		std::memcpy(context.name, options.name, strnlen(options.name, sizeof(context.name) - 1));

		// The verified libfiber image uses 0xdeadbeaf for all four guard words.
		std::array<be_t<u32>, 4> guard{0xdeadbeaf, 0xdeadbeaf, 0xdeadbeaf, 0xdeadbeaf};
		if (!vm::try_access(eaStack.addr(), guard.data(), sizeof(guard), true) ||
			!vm::try_access(fiber_addr, &record, sizeof(record), true))
			return finish(static_cast<s32>(CELL_EFAULT));

		const u32 link = fiber_addr + offsetof(fiber_creation_record, list_previous);
		vm::write32(list + sizeof(u32), link, &ppu);
		vm::write32(list_tail, link, &ppu);
		const u32 insertion = previous_ready ? previous_ready + offsetof(fiber_creation_record, ready_next) : ready_head;
		vm::write32(insertion, fiber_addr, &ppu);
		vm::write32(ready_tail, fiber_addr, &ppu);
		vm::write8(base + scheduler_ready_flags_offset + priority, 0xff);
		return finish(CELL_OK);
	}
#endif
	cellFiber.todo("cellFiberPpuCreateFiber(scheduler=*0x%x, fiber=*0x%x, entry=*0x%x, arg=0x%x, priority=%d, eaStack=*0x%x, sizeStack=0x%x, attr=*0x%x)", scheduler, fiber, entry, arg, priority, eaStack, sizeStack, attr);
	return CELL_OK;
}

s64 cellFiberPpuExit([[maybe_unused]] ppu_thread& ppu, s32 status)
{
#ifdef RPCS3_WEB
	const auto& function = ppu_module_manager::find_static_function<&cellFiberPpuExit>();
	const auto resource = ppu_web_find_fiber_scheduler(function.export_addr ? *function.export_addr : 0);
	if (resource.tls_word)
	{
		running_fiber fiber{};
		if (const s32 error = read_running_fiber(ppu, resource, fiber))
			return error;
		const u32 exit_status = fiber.address + 792;
		if (!vm::check_addr(exit_status, vm::page_writable, sizeof(s32)))
			return static_cast<s32>(CELL_EFAULT);

		const s64 argument = enter_fiber_scheduler(ppu, resource, fiber.scheduler, 128, resource.exit_return_pc, 4);
		if (argument >= 0)
			vm::write32(exit_status, static_cast<u32>(status), &ppu);
		return argument;
	}
#endif
	cellFiber.todo("cellFiberPpuExit(status=%d)", status);

	return CELL_OK;
}

s64 cellFiberPpuYield([[maybe_unused]] ppu_thread& ppu)
{
#ifdef RPCS3_WEB
	const auto& function = ppu_module_manager::find_static_function<&cellFiberPpuYield>();
	const auto resource = ppu_web_find_fiber_scheduler(function.export_addr ? *function.export_addr : 0);
	if (resource.tls_word)
	{
		running_fiber fiber{};
		if (const s32 error = read_running_fiber(ppu, resource, fiber))
			return error;
		return enter_fiber_scheduler(ppu, resource, fiber.scheduler, 128, resource.yield_return_pc, 1);
	}
#endif
	cellFiber.todo("cellFiberPpuYield()");

	return CELL_OK;
}

s64 cellFiberPpuJoinFiber([[maybe_unused]] ppu_thread& ppu, vm::ptr<CellFiberPpu> fiber, vm::ptr<s32> status)
{
	if (!fiber || !status)
	{
		return static_cast<s32>(CELL_FIBER_ERROR_NULL_POINTER);
	}

	if (!fiber.aligned())
	{
		return static_cast<s32>(CELL_FIBER_ERROR_ALIGN);
	}

#ifdef RPCS3_WEB
	const auto& function = ppu_module_manager::find_static_function<&cellFiberPpuJoinFiber>();
	const u32 opd = function.export_addr ? *function.export_addr : 0;
	const auto resource = ppu_web_find_fiber_scheduler(opd);
	if (resource.tls_word)
	{
		running_fiber current{};
		if (const s32 error = read_running_fiber(ppu, resource, current); error && error != static_cast<s32>(CELL_FIBER_ERROR_PERM))
			return error;
		if (current.address == fiber.addr())
			return static_cast<s32>(CELL_FIBER_ERROR_DEADLK);

		const auto enter_firmware_join = [&]() -> s64
		{
			if (!stage_fiber_export(ppu, opd, resource))
				return static_cast<s32>(CELL_FIBER_ERROR_STAT);
			ppu.gpr[4] = status.addr();
			return fiber.addr();
		};

		struct join_fields
		{
			be_t<u32> waiter;
			u8 reserved[16];
			be_t<s32> exit_status;
			be_t<u32> options;
			be_t<u32> previous;
			be_t<u32> next;
			u8 before_notification[16];
			be_t<u32> notification;
		} join{};
		constexpr u32 finished = 0x40;
		std::array<be_t<u32>, 3> header{};
		const auto can_collect = [&]
		{
			return vm::try_access(fiber.addr(), header.data(), sizeof(header), false) && header[0] == finished &&
				vm::try_access(fiber.addr() + 772, &join, sizeof(join), false) &&
				!join.waiter && !(join.options & 1) && !join.notification && join.previous && join.next;
		};
		if (!can_collect())
			return enter_firmware_join();
		const u32 owner = header[2];
		if (!owner || (owner & 127) || !vm::check_addr(owner + 160, vm::page_writable, 8) ||
			!vm::check_addr(fiber.addr(), vm::page_writable, sizeof(u32)) ||
			!vm::check_addr(status.addr(), vm::page_writable, sizeof(s32)))
			return static_cast<s32>(CELL_EFAULT);

		// Share the scheduler mutex with compiled exits and blocking joiners.
		ppu.gpr[3] = owner + 160;
		ppu.fast_call(resource.join_lock_pc, resource.toc);
		if (const auto error = static_cast<s32>(ppu.gpr[3]))
			return error;
		const bool collected = can_collect() && header[2] == owner &&
			vm::check_addr(join.previous + 4, vm::page_writable, sizeof(u32)) &&
			vm::check_addr(join.next, vm::page_writable, sizeof(u32)) &&
			vm::check_addr(fiber.addr() + 800, vm::page_writable, 2 * sizeof(u32));
		if (collected)
		{
			// Links point at the neighbors' list entries, including the
			// sentinel. Repair the list before marking the fiber reusable.
			vm::write32(join.previous + 4, join.next, &ppu);
			vm::write32(fiber.addr() + 804, 0, &ppu);
			vm::write32(join.next, join.previous, &ppu);
			vm::write32(fiber.addr() + 800, 0, &ppu);
			vm::write32(status.addr(), static_cast<u32>(join.exit_status.value()), &ppu);
			vm::write32(fiber.addr(), 0, &ppu);
		}
		ppu.gpr[3] = owner + 160;
		ppu.fast_call(resource.join_unlock_pc, resource.toc);
		if (const auto error = static_cast<s32>(ppu.gpr[3]))
			return error;
		return collected ? CELL_OK : enter_firmware_join();
	}
#endif
	cellFiber.todo("cellFiberPpuJoinFiber(fiber=*0x%x, status=*0x%x)", fiber, status);
	return CELL_OK;
}

vm::ptr<void> cellFiberPpuSelf([[maybe_unused]] ppu_thread& ppu)
{
	cellFiber.trace("cellFiberPpuSelf()");

#ifdef RPCS3_WEB
	const auto& function = ppu_module_manager::find_static_function<&cellFiberPpuSelf>();
	const auto resource = ppu_web_find_fiber_scheduler(function.export_addr ? *function.export_addr : 0);
	u32 slot{};
	be_t<u32> fiber{};
	if (resource.tls_word && !read_fiber_tls_slot(ppu, resource, slot)
		&& vm::try_access(slot, &fiber, sizeof(fiber), false))
	{
		return vm::ptr<void>::make(fiber.value());
	}
#endif
	return vm::null;
}

error_code cellFiberPpuSendSignal([[maybe_unused]] ppu_thread& ppu, vm::ptr<CellFiberPpu> fiber, vm::ptr<u32> numWorker)
{
	if (!fiber)
	{
		return CELL_FIBER_ERROR_NULL_POINTER;
	}

	if (!fiber.aligned())
	{
		return CELL_FIBER_ERROR_ALIGN;
	}

#ifdef RPCS3_WEB
	if (g_web_strict_aot)
	{
		// The scheduler and fibers share these fields with the compiled image.
		struct fiber_queue_link
		{
			be_t<u32> state;
			be_t<u32> next;
			be_t<u32> scheduler;
			u8 priority;
		} link{};
		struct alignas(128) scheduler_ready_queues
		{
			be_t<u32> heads[4];
			u8 before_ready[56];
			u8 ready_flags[4];
		};
		constexpr u32 ready = 0x1;
		constexpr u32 waiting_for_signal = 0x8;
		constexpr u32 finished = 0x40;

		if (!vm::try_access(fiber.addr(), &link, sizeof(link), false))
			return CELL_EFAULT;
		if (!link.state || (link.state & finished) || !link.scheduler || (link.scheduler & 127) || link.priority > 3)
			return CELL_FIBER_ERROR_STAT;

		const u32 scheduler = link.scheduler;
		const u32 head_addr = scheduler + sizeof(u32) * link.priority;
		if (!vm::check_addr(fiber.addr(), vm::page_writable, 2 * sizeof(u32)) ||
			!vm::check_addr(scheduler, vm::page_writable, sizeof(scheduler_ready_queues)) ||
			(numWorker && !vm::check_addr(numWorker.addr(), vm::page_writable, sizeof(u32))))
			return CELL_EFAULT;

		ppu.state += cpu_flag::wait;
		bool enqueue = false;
		const auto state = vm::ptr<u32>::make(fiber.addr());
		if (!vm::reservation_op<true>(ppu, state, [&](be_t<u32>& flags)
		{
			if (!flags || (flags & finished))
				return false;
			enqueue = (flags & waiting_for_signal) != 0u;
			if (enqueue)
				flags = (flags & ~waiting_for_signal) | ready;
			else
				flags |= fiber_firmware_abi::signal_pending;
			return true;
		}))
			return CELL_FIBER_ERROR_STAT;

		if (enqueue)
		{
			const auto queues = vm::ptr<scheduler_ready_queues>::make(scheduler);
			// Publish the link before installing the new head. Retry if the
			// scheduler consumed the old head or another sender pushed one.
			for (;;)
			{
				be_t<u32> previous{};
				if (!vm::try_access(head_addr, &previous, sizeof(previous), false))
					return CELL_EFAULT;
				vm::write32(fiber.addr() + offsetof(fiber_queue_link, next), previous, &ppu);
				if (vm::reservation_op<true>(ppu, queues, [&](scheduler_ready_queues& current)
				{
					if (current.heads[link.priority] != previous)
						return false;
					current.heads[link.priority] = fiber.addr();
					current.ready_flags[link.priority] = 0xff;
					return true;
				}))
					break;
			}
		}

		if (numWorker)
		{
			u8 workers = 0;
			if (!vm::try_access(scheduler + 64, &workers, sizeof(workers), false))
				return CELL_EFAULT;
			vm::write32(numWorker.addr(), be_t<u32>(workers), &ppu);
		}
		return CELL_OK;
	}
#endif
	cellFiber.todo("cellFiberPpuSendSignal(fiber=*0x%x, numWorker=*0x%x)", fiber, numWorker);
	return CELL_OK;
}

s64 cellFiberPpuWaitSignal([[maybe_unused]] ppu_thread& ppu)
{
#ifdef RPCS3_WEB
	const auto& function = ppu_module_manager::find_static_function<&cellFiberPpuWaitSignal>();
	const auto scheduler = ppu_web_find_fiber_scheduler(function.export_addr ? *function.export_addr : 0);
	if (scheduler.tls_word)
	{
		running_fiber fiber{};
		if (const s32 error = read_running_fiber(ppu, scheduler, fiber))
			return error;

		// A signal posted before the wait is consumed without blocking.
		// If a sender races this check, the firmware continuation checks
		// the same bit again before it can put the fiber to sleep.
		using fiber_firmware_abi::signal_pending;
		be_t<u32> observed{};
		if (!(fiber.address & 3) && vm::try_access(fiber.address, &observed, sizeof(observed), false) &&
			(observed & signal_pending) && vm::check_addr(fiber.address, vm::page_writable, sizeof(observed)))
		{
			const auto state = vm::ptr<u32>::make(fiber.address);
			ppu.state += cpu_flag::wait;
			if (vm::reservation_op<true>(ppu, state, [](be_t<u32>& flags)
			{
				if (!(flags & signal_pending))
					return false;
				flags &= ~signal_pending;
				return true;
			}))
			{
				std::atomic_thread_fence(std::memory_order_acq_rel);
				return CELL_OK;
			}
		}

		if (!ppu_web_stage_hle_transfer(ppu, scheduler.wait_signal_pc))
			return static_cast<s32>(CELL_FIBER_ERROR_STAT);

		// Tail-call the statically compiled scheduler with the firmware TOC and
		// its wait-for-signal operation code. The caller's LR is still live.
		ppu.gpr[2] = scheduler.toc;
		ppu.gpr[4] = fiber.scheduler;
		ppu.gpr[5] = 3;
		return fiber.address;
	}
#endif
	cellFiber.todo("cellFiberPpuWaitSignal()");

	return CELL_OK;
}

s64 cellFiberPpuWaitFlag([[maybe_unused]] ppu_thread& ppu, vm::ptr<u32> eaFlag, b8 flagValue)
{
	if (!eaFlag)
	{
		return static_cast<s32>(CELL_FIBER_ERROR_NULL_POINTER);
	}

#ifdef RPCS3_WEB
	const auto& function = ppu_module_manager::find_static_function<&cellFiberPpuWaitFlag>();
	const auto resource = ppu_web_find_fiber_scheduler(function.export_addr ? *function.export_addr : 0);
	if (resource.tls_word)
	{
		running_fiber fiber{};
		if (const s32 error = read_running_fiber(ppu, resource, fiber))
			return error;
		be_t<u32> value{};
		if (!vm::try_access(eaFlag.addr(), &value, sizeof(value), false))
			return static_cast<s32>(CELL_EFAULT);
		if (static_cast<bool>(value) == static_cast<bool>(flagValue))
			return CELL_OK;
		if (!vm::check_addr(fiber.address + 816, vm::page_writable, 2 * sizeof(u32)))
			return static_cast<s32>(CELL_EFAULT);

		constexpr u32 frame_size = 144;
		const u32 frame = static_cast<u32>(ppu.gpr[1] - frame_size);
		const u64 request = (u64{frame + 116} << 32) | 2;
		const s64 argument = enter_fiber_scheduler(ppu, resource, fiber.scheduler, frame_size, resource.wait_flag_return_pc, request);
		if (argument < 0)
			return argument;

		vm::write32(frame + 124, eaFlag.addr(), &ppu);
		vm::write32(frame + 128, fiber.address, &ppu);
		vm::write32(frame + 132, static_cast<u8>(flagValue) ^ 1, &ppu);
		vm::write32(fiber.address + 816, eaFlag.addr(), &ppu);
		vm::write32(fiber.address + 820, static_cast<u8>(flagValue), &ppu);
		return argument;
	}
#endif
	cellFiber.todo("cellFiberPpuWaitFlag(eaFlag=*0x%x, flagValue=%d)", eaFlag, flagValue);
	return CELL_OK;
}

error_code cellFiberPpuGetScheduler([[maybe_unused]] ppu_thread& ppu, vm::ptr<CellFiberPpu> fiber, vm::pptr<CellFiberPpuScheduler> pScheduler)
{
	if (!fiber || !pScheduler)
	{
		return CELL_FIBER_ERROR_NULL_POINTER;
	}

	if (!fiber.aligned())
	{
		return CELL_FIBER_ERROR_ALIGN;
	}

#ifdef RPCS3_WEB
	const auto& function = ppu_module_manager::find_static_function<&cellFiberPpuGetScheduler>();
	if (ppu_web_find_fiber_scheduler(function.export_addr ? *function.export_addr : 0).tls_word)
	{
		be_t<u32> owner{};
		if (!vm::try_access(fiber.addr() + offsetof(fiber_creation_record, scheduler), &owner, sizeof(owner), false))
			return CELL_EFAULT;
		if (!owner || owner % alignof(CellFiberPpuScheduler))
			return ppu_execute<&cellFiberPpuGetScheduler>(ppu, fiber, pScheduler);

		if (!vm::try_access(pScheduler.addr(), &owner, sizeof(owner), true))
			return CELL_EFAULT;
		return CELL_OK;
	}
#endif
	cellFiber.todo("cellFiberPpuGetScheduler(fiber=*0x%x, pScheduler=**0x%x)", fiber, pScheduler);
	return CELL_OK;
}

error_code cellFiberPpuSetPriority(u32 priority)
{
	cellFiber.todo("cellFiberPpuSetPriority(priority=%d)", priority);

	if (priority > 3)
	{
		return CELL_FIBER_ERROR_INVAL;
	}

	return CELL_OK;
}

error_code cellFiberPpuCheckStackLimit()
{
	cellFiber.todo("cellFiberPpuCheckStackLimit()");

	return CELL_OK;
}

error_code _cellFiberPpuContextAttributeInitialize(vm::ptr<CellFiberPpuContextAttribute> attr, u32 sdkVersion)
{
	cellFiber.trace("_cellFiberPpuContextAttributeInitialize(attr=*0x%x, sdkVersion=0x%x)", attr, sdkVersion);

	if (!attr)
	{
		return CELL_FIBER_ERROR_NULL_POINTER;
	}

	if (!attr.aligned())
	{
		return CELL_FIBER_ERROR_ALIGN;
	}

	CellFiberPpuContextAttribute initialized{};
	initialized.magic = 0x992d3b630b7df290ull;
	initialized.sdkVersion = sdkVersion;
	constexpr char default_name[] = "*NO NAME*";
	std::memcpy(initialized.name, default_name, sizeof(default_name));
	return write_fiber_attribute(attr, initialized);
}

error_code cellFiberPpuContextInitialize(vm::ptr<CellFiberPpuContext> context, vm::ptr<CellFiberPpuContextEntry> entry, u64 arg, vm::ptr<void> eaStack, u32 sizeStack, vm::cptr<CellFiberPpuContextAttribute> attr)
{
	cellFiber.todo("cellFiberPpuContextInitialize(context=*0x%x, entry=*0x%x, arg=0x%x, eaStack=*0x%x, sizeStack=0x%x, attr=*0x%x)", context, entry, arg, eaStack, sizeStack, attr);

	if (!context || !entry || !eaStack)
	{
		return CELL_FIBER_ERROR_NULL_POINTER;
	}

	if (!context.aligned())
	{
		return CELL_FIBER_ERROR_ALIGN;
	}

	return CELL_OK;
}

error_code cellFiberPpuContextFinalize(vm::ptr<CellFiberPpuContext> context)
{
	cellFiber.todo("cellFiberPpuContextFinalize(context=*0x%x)", context);

	if (!context)
	{
		return CELL_FIBER_ERROR_NULL_POINTER;
	}

	if (!context.aligned())
	{
		return CELL_FIBER_ERROR_ALIGN;
	}

	return CELL_OK;
}

error_code cellFiberPpuContextRun(vm::ptr<CellFiberPpuContext> context, vm::ptr<s32> cause, vm::pptr<CellFiberPpuContext> fiberFrom, vm::cptr<CellFiberPpuContextExecutionOption> option)
{
	cellFiber.todo("cellFiberPpuContextRun(context=*0x%x, cause=*0x%x, fiberFrom=**0x%x, option=*0x%x)", context, cause, fiberFrom, option);

	if (!context || !cause)
	{
		return CELL_FIBER_ERROR_NULL_POINTER;
	}

	if (!context.aligned())
	{
		return CELL_FIBER_ERROR_ALIGN;
	}

	return CELL_OK;
}

error_code cellFiberPpuContextSwitch(vm::ptr<CellFiberPpuContext> context, vm::pptr<CellFiberPpuContext> fiberFrom, vm::cptr<CellFiberPpuContextExecutionOption> option)
{
	cellFiber.todo("cellFiberPpuContextSwitch(context=*0x%x, fiberFrom=**0x%x, option=*0x%x)", context, fiberFrom, option);

	if (!context)
	{
		return CELL_FIBER_ERROR_NULL_POINTER;
	}

	if (!context.aligned())
	{
		return CELL_FIBER_ERROR_ALIGN;
	}

	return CELL_OK;
}

vm::ptr<CellFiberPpuContext> cellFiberPpuContextSelf()
{
	cellFiber.todo("cellFiberPpuContextSelf()");

	return vm::null;
}

error_code cellFiberPpuContextReturnToThread(s32 cause)
{
	cellFiber.todo("cellFiberPpuContextReturnToThread(cause=%d)", cause);

	return CELL_OK;
}

error_code cellFiberPpuContextCheckStackLimit()
{
	cellFiber.todo("cellFiberPpuContextCheckStackLimit()");

	return CELL_OK;
}

error_code cellFiberPpuContextRunScheduler(vm::ptr<CellFiberPpuSchedulerCallback> scheduler, u64 arg0, u64 arg1, vm::ptr<s32> cause, vm::pptr<CellFiberPpuContext> fiberFrom, vm::cptr<CellFiberPpuContextExecutionOption> option)
{
	cellFiber.todo("cellFiberPpuContextRunScheduler(scheduler=*0x%x, arg0=0x%x, arg1=0x%x, cause=*0x%x, fiberFrom=**0x%x, option=*0x%x)", scheduler, arg0, arg1, cause, fiberFrom, option);

	if (!scheduler || !cause)
	{
		return CELL_FIBER_ERROR_NULL_POINTER;
	}

	return CELL_OK;
}

error_code cellFiberPpuContextEnterScheduler(vm::ptr<CellFiberPpuSchedulerCallback> scheduler, u64 arg0, u64 arg1, vm::pptr<CellFiberPpuContext> fiberFrom, vm::cptr<CellFiberPpuContextExecutionOption> option)
{
	cellFiber.todo("cellFiberPpuContextEnterScheduler(scheduler=*0x%x, arg0=0x%x, arg1=0x%x, fiberFrom=**0x%x, option=*0x%x)", scheduler, arg0, arg1, fiberFrom, option);

	if (!scheduler)
	{
		return CELL_FIBER_ERROR_NULL_POINTER;
	}

	return CELL_OK;
}

error_code cellFiberPpuSchedulerTraceInitialize(vm::ptr<CellFiberPpuScheduler> scheduler, vm::ptr<void> buffer, u32 size, u32 mode)
{
	cellFiber.todo("cellFiberPpuSchedulerTraceInitialize(scheduler=*0x%x, buffer=*0x%x, size=0x%x, mode=0x%x)", scheduler, buffer, size, mode);

	if (!scheduler || !buffer)
	{
		return CELL_FIBER_ERROR_NULL_POINTER;
	}

	if (!scheduler.aligned())
	{
		return CELL_FIBER_ERROR_ALIGN;
	}

	return CELL_OK;
}

error_code cellFiberPpuSchedulerTraceFinalize(vm::ptr<CellFiberPpuScheduler> scheduler)
{
	cellFiber.todo("cellFiberPpuSchedulerTraceFinalize(scheduler=*0x%x)", scheduler);

	if (!scheduler)
	{
		return CELL_FIBER_ERROR_NULL_POINTER;
	}

	if (!scheduler.aligned())
	{
		return CELL_FIBER_ERROR_ALIGN;
	}

	return CELL_OK;
}

error_code cellFiberPpuSchedulerTraceStart(vm::ptr<CellFiberPpuScheduler> scheduler)
{
	cellFiber.todo("cellFiberPpuSchedulerTraceStart(scheduler=*0x%x)", scheduler);

	if (!scheduler)
	{
		return CELL_FIBER_ERROR_NULL_POINTER;
	}

	if (!scheduler.aligned())
	{
		return CELL_FIBER_ERROR_ALIGN;
	}

	return CELL_OK;
}

error_code cellFiberPpuSchedulerTraceStop(vm::ptr<CellFiberPpuScheduler> scheduler)
{
	cellFiber.todo("cellFiberPpuSchedulerTraceStop(scheduler=*0x%x)", scheduler);

	if (!scheduler)
	{
		return CELL_FIBER_ERROR_NULL_POINTER;
	}

	if (!scheduler.aligned())
	{
		return CELL_FIBER_ERROR_ALIGN;
	}

	return CELL_OK;
}

error_code _cellFiberPpuUtilWorkerControlAttributeInitialize(vm::ptr<CellFiberPpuUtilWorkerControlAttribute> attr, u32 sdkVersion)
{
	cellFiber.trace("_cellFiberPpuUtilWorkerControlAttributeInitialize(attr=*0x%x, sdkVersion=0x%x)", attr, sdkVersion);

	if (!attr)
	{
		return CELL_FIBER_ERROR_NULL_POINTER;
	}

	if (!attr.aligned())
	{
		return CELL_FIBER_ERROR_ALIGN;
	}

	CellFiberPpuUtilWorkerControlAttribute initialized{};
	initialized.sdkVersion = sdkVersion;
	return write_fiber_attribute(attr, initialized);
}

error_code cellFiberPpuUtilWorkerControlRunFibers(vm::ptr<CellFiberPpuUtilWorkerControl> control)
{
	cellFiber.todo("cellFiberPpuUtilWorkerControlRunFibers(control=*0x%x)", control);

	if (!control)
	{
		return CELL_FIBER_ERROR_NULL_POINTER;
	}

	if (!control.aligned())
	{
		return CELL_FIBER_ERROR_ALIGN;
	}

	return CELL_OK;
}

error_code cellFiberPpuUtilWorkerControlInitialize(vm::ptr<CellFiberPpuUtilWorkerControl> control)
{
	cellFiber.todo("cellFiberPpuUtilWorkerControlInitialize(control=*0x%x)", control);

	if (!control)
	{
		return CELL_FIBER_ERROR_NULL_POINTER;
	}

	if (!control.aligned())
	{
		return CELL_FIBER_ERROR_ALIGN;
	}

	return CELL_OK;
}

error_code cellFiberPpuUtilWorkerControlSetPollingMode(vm::ptr<CellFiberPpuUtilWorkerControl> control, s32 mode, s32 timeout)
{
	cellFiber.todo("cellFiberPpuUtilWorkerControlSetPollingMode(control=*0x%x, mode=%d, timeout=%d)", control, mode, timeout);

	if (!control)
	{
		return CELL_FIBER_ERROR_NULL_POINTER;
	}

	if (!control.aligned())
	{
		return CELL_FIBER_ERROR_ALIGN;
	}

	return CELL_OK;
}

error_code cellFiberPpuUtilWorkerControlJoinFiber(vm::ptr<CellFiberPpuUtilWorkerControl> control, vm::ptr<CellFiberPpu> fiber, vm::ptr<s32> exitCode)
{
	cellFiber.todo("cellFiberPpuUtilWorkerControlJoinFiber(control=*0x%x, fiber=*0x%x, exitCode=*0x%x)", control, fiber, exitCode);

	if (!control)
	{
		return CELL_FIBER_ERROR_NULL_POINTER;
	}

	if (!control.aligned())
	{
		return CELL_FIBER_ERROR_ALIGN;
	}

	return CELL_OK;
}

error_code cellFiberPpuUtilWorkerControlDisconnectEventQueue()
{
	cellFiber.todo("cellFiberPpuUtilWorkerControlDisconnectEventQueue()");

	return CELL_OK;
}

error_code cellFiberPpuUtilWorkerControlSendSignal(vm::ptr<CellFiberPpu> fiber, vm::ptr<u32> numWorker)
{
	cellFiber.todo("cellFiberPpuUtilWorkerControlSendSignal(fiber=*0x%x, numWorker=*0x%x)", fiber, numWorker);

	if (!fiber)
	{
		return CELL_FIBER_ERROR_NULL_POINTER;
	}

	if (!fiber.aligned())
	{
		return CELL_FIBER_ERROR_ALIGN;
	}

	return CELL_OK;
}

error_code cellFiberPpuUtilWorkerControlConnectEventQueueToSpurs()
{
	cellFiber.todo("cellFiberPpuUtilWorkerControlConnectEventQueueToSpurs()");

	return CELL_OK;
}

error_code cellFiberPpuUtilWorkerControlFinalize(vm::ptr<CellFiberPpuUtilWorkerControl> control)
{
	cellFiber.todo("cellFiberPpuUtilWorkerControlFinalize(control=*0x%x)", control);

	if (!control)
	{
		return CELL_FIBER_ERROR_NULL_POINTER;
	}

	if (!control.aligned())
	{
		return CELL_FIBER_ERROR_ALIGN;
	}

	return CELL_OK;
}

error_code cellFiberPpuUtilWorkerControlWakeup(vm::ptr<CellFiberPpuUtilWorkerControl> control)
{
	cellFiber.todo("cellFiberPpuUtilWorkerControlWakeup(control=*0x%x)", control);

	if (!control)
	{
		return CELL_FIBER_ERROR_NULL_POINTER;
	}

	if (!control.aligned())
	{
		return CELL_FIBER_ERROR_ALIGN;
	}

	return CELL_OK;
}

error_code cellFiberPpuUtilWorkerControlCreateFiber(vm::ptr<CellFiberPpuUtilWorkerControl> control, vm::ptr<CellFiberPpu> fiber, vm::ptr<CellFiberPpuEntry> entry, u64 arg, u32 priority, vm::ptr<void> eaStack, u32 sizeStack, vm::cptr<CellFiberPpuAttribute> attr)
{
	cellFiber.todo("cellFiberPpuUtilWorkerControlCreateFiber(control=*0x%x, fiber=*0x%x, entry=*0x%x, arg=0x%x, priority=%d, eaStack=*0x%x, sizeStack=0x%x, attr=*0x%x)", control, fiber, entry, arg, priority, eaStack, sizeStack, attr);

	if (!control)
	{
		return CELL_FIBER_ERROR_NULL_POINTER;
	}

	if (!control.aligned())
	{
		return CELL_FIBER_ERROR_ALIGN;
	}

	return CELL_OK;
}

error_code cellFiberPpuUtilWorkerControlShutdown(vm::ptr<CellFiberPpuUtilWorkerControl> control)
{
	cellFiber.todo("cellFiberPpuUtilWorkerControlShutdown(control=*0x%x)", control);

	if (!control)
	{
		return CELL_FIBER_ERROR_NULL_POINTER;
	}

	if (!control.aligned())
	{
		return CELL_FIBER_ERROR_ALIGN;
	}

	return CELL_OK;
}

error_code cellFiberPpuUtilWorkerControlCheckFlags(vm::ptr<CellFiberPpuUtilWorkerControl> control, b8 wakingUp)
{
	cellFiber.todo("cellFiberPpuUtilWorkerControlCheckFlags(control=*0x%x, wakingUp=%d)", control, wakingUp);

	if (!control)
	{
		return CELL_FIBER_ERROR_NULL_POINTER;
	}

	if (!control.aligned())
	{
		return CELL_FIBER_ERROR_ALIGN;
	}

	return CELL_OK;
}

error_code cellFiberPpuUtilWorkerControlInitializeWithAttribute(vm::ptr<CellFiberPpuUtilWorkerControl> control, vm::ptr<CellFiberPpuUtilWorkerControlAttribute> attr)
{
	cellFiber.todo("cellFiberPpuUtilWorkerControlInitializeWithAttribute(control=*0x%x, attr=*0x%x)", control, attr);

	if (!control)
	{
		return CELL_FIBER_ERROR_NULL_POINTER;
	}

	if (!control.aligned())
	{
		return CELL_FIBER_ERROR_ALIGN;
	}

	return CELL_OK;
}

DECLARE(ppu_module_manager::cellFiber)("cellFiber", []()
{
	REG_FUNC(cellFiber, _cellFiberPpuInitialize).flag(MFF_FIBER_SCHEDULER);

	REG_FUNC(cellFiber, _cellFiberPpuSchedulerAttributeInitialize).flag(MFF_PERFECT);
	REG_FUNC(cellFiber, cellFiberPpuInitializeScheduler).flag(MFF_FIBER_SCHEDULER).flag(MFF_WEB_HLE_TRANSFER);
	REG_FUNC(cellFiber, cellFiberPpuFinalizeScheduler).flag(MFF_FIBER_SCHEDULER).flag(MFF_WEB_HLE_TRANSFER);
	REG_FUNC(cellFiber, cellFiberPpuRunFibers).flag(MFF_FIBER_SCHEDULER).flag(MFF_WEB_HLE_TRANSFER);
	REG_FUNC(cellFiber, cellFiberPpuCheckFlags).flag(MFF_FIBER_SCHEDULER);
	REG_FUNC(cellFiber, cellFiberPpuHasRunnableFiber).flag(MFF_FIBER_SCHEDULER);

	REG_FUNC(cellFiber, _cellFiberPpuAttributeInitialize).flag(MFF_PERFECT);
	REG_FUNC(cellFiber, cellFiberPpuCreateFiber).flag(MFF_FIBER_SCHEDULER).flag(MFF_WEB_HLE_TRANSFER);
	REG_FUNC(cellFiber, cellFiberPpuExit).flag(MFF_FIBER_SCHEDULER).flag(MFF_WEB_HLE_TRANSFER);
	REG_FUNC(cellFiber, cellFiberPpuYield).flag(MFF_FIBER_SCHEDULER).flag(MFF_WEB_HLE_TRANSFER);
	REG_FUNC(cellFiber, cellFiberPpuJoinFiber).flag(MFF_FIBER_SCHEDULER).flag(MFF_WEB_HLE_TRANSFER);
	REG_FUNC(cellFiber, cellFiberPpuSelf).flag(MFF_FIBER_SCHEDULER);
	REG_FUNC(cellFiber, cellFiberPpuSendSignal).flag(MFF_FIBER_SCHEDULER);
	REG_FUNC(cellFiber, cellFiberPpuWaitSignal).flag(MFF_FIBER_SCHEDULER).flag(MFF_WEB_HLE_TRANSFER);
	REG_FUNC(cellFiber, cellFiberPpuWaitFlag).flag(MFF_FIBER_SCHEDULER).flag(MFF_WEB_HLE_TRANSFER);
	REG_FUNC(cellFiber, cellFiberPpuGetScheduler).flag(MFF_FIBER_SCHEDULER);
	REG_FUNC(cellFiber, cellFiberPpuSetPriority);
	REG_FUNC(cellFiber, cellFiberPpuCheckStackLimit);

	REG_FUNC(cellFiber, _cellFiberPpuContextAttributeInitialize).flag(MFF_PERFECT);
	REG_FUNC(cellFiber, cellFiberPpuContextInitialize);
	REG_FUNC(cellFiber, cellFiberPpuContextFinalize);
	REG_FUNC(cellFiber, cellFiberPpuContextRun);
	REG_FUNC(cellFiber, cellFiberPpuContextSwitch);
	REG_FUNC(cellFiber, cellFiberPpuContextSelf);
	REG_FUNC(cellFiber, cellFiberPpuContextReturnToThread);
	REG_FUNC(cellFiber, cellFiberPpuContextCheckStackLimit);

	REG_FUNC(cellFiber, cellFiberPpuContextRunScheduler);
	REG_FUNC(cellFiber, cellFiberPpuContextEnterScheduler);

	REG_FUNC(cellFiber, cellFiberPpuSchedulerTraceInitialize);
	REG_FUNC(cellFiber, cellFiberPpuSchedulerTraceFinalize);
	REG_FUNC(cellFiber, cellFiberPpuSchedulerTraceStart);
	REG_FUNC(cellFiber, cellFiberPpuSchedulerTraceStop);

	REG_FUNC(cellFiber, _cellFiberPpuUtilWorkerControlAttributeInitialize).flag(MFF_PERFECT);
	REG_FUNC(cellFiber, cellFiberPpuUtilWorkerControlRunFibers);
	REG_FUNC(cellFiber, cellFiberPpuUtilWorkerControlInitialize);
	REG_FUNC(cellFiber, cellFiberPpuUtilWorkerControlSetPollingMode);
	REG_FUNC(cellFiber, cellFiberPpuUtilWorkerControlJoinFiber);
	REG_FUNC(cellFiber, cellFiberPpuUtilWorkerControlDisconnectEventQueue);
	REG_FUNC(cellFiber, cellFiberPpuUtilWorkerControlSendSignal);
	REG_FUNC(cellFiber, cellFiberPpuUtilWorkerControlConnectEventQueueToSpurs);
	REG_FUNC(cellFiber, cellFiberPpuUtilWorkerControlFinalize);
	REG_FUNC(cellFiber, cellFiberPpuUtilWorkerControlWakeup);
	REG_FUNC(cellFiber, cellFiberPpuUtilWorkerControlCreateFiber);
	REG_FUNC(cellFiber, cellFiberPpuUtilWorkerControlShutdown);
	REG_FUNC(cellFiber, cellFiberPpuUtilWorkerControlCheckFlags);
	REG_FUNC(cellFiber, cellFiberPpuUtilWorkerControlInitializeWithAttribute);
});
