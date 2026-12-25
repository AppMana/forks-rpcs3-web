#include "stdafx.h"
#include "Utilities/FrameTiming.h"
#include "nv406e.h"
#include "nv47_sync.hpp"

#include "Emu/RSX/RSXThread.h"

#include "context_accessors.define.h"

namespace rsx
{
	namespace nv406e
	{
		void set_reference(context* ctx, u32 /*reg*/, u32 arg)
		{
			RSX(ctx)->sync();

			// Write ref+get (get will be written again with the same value at command end)
			auto& dma = *vm::_ptr<RsxDmaControl>(RSX(ctx)->dma_address);
			dma.get.release(RSX(ctx)->fifo_ctrl->get_pos());
			dma.ref.store(arg);
		}

		void semaphore_acquire(context* ctx, u32 /*reg*/, u32 arg)
		{
			RSX(ctx)->sync_point_request.release(true);
			const u32 addr = get_address(REGS(ctx)->semaphore_offset_406e(), REGS(ctx)->semaphore_context_dma_406e());

			// Syncronization point, may be associated with memory changes without actually changing addresses
			RSX(ctx)->m_graphics_state |= rsx::pipeline_state::fragment_program_needs_rehash;

			const auto& atomic_sema = vm::_ref<atomic_t<RsxSemaphore>>(addr);

			if (atomic_sema.load() == arg)
			{
				// Flip semaphore doesnt need wake-up delay
				if (addr != RSX(ctx)->label_addr + 0x10)
				{
					RSX(ctx)->flush_fifo();
					RSX(ctx)->fifo_wake_delay(2);
				}

				return;
			}
			else
			{
				RSX(ctx)->flush_fifo();
			}

			utils::frame_timing::semaphore_scope wait_timing(addr);
			utils::frame_timing::phase_scope flip_wait_timing(utils::frame_timing::phase::flip_semaphore_wait,
				addr == RSX(ctx)->label_addr + 0x10 || addr == RSX(ctx)->device_addr + 0x30);
			u64 start = get_system_time();
			u64 last_check_val = start;

			// The watchdog below is measured in seconds, so the clock only has to be read every so
			// many turns of the spin; on hosts where reading it is not a register read, doing so on
			// every turn costs more than the wait itself
			constexpr u32 watchdog_period = 8;
			u32 turns_until_watchdog = 0;
			constexpr u64 wait_timeout_us = 100;

#ifdef RPCS3_WEB
			const u32 wait_raddr = addr & -128u;
			auto* const wait_word = reinterpret_cast<s32*>(const_cast<RsxSemaphore*>(&atomic_sema.raw()));
			vm::web_set_write_page_waiter(wait_raddr, true);
			vm::g_web_rsx_wait_ptr.store(wait_word, std::memory_order_release);
			vm::g_web_rsx_wait_raddr.store(wait_raddr, std::memory_order_release);
			struct rsx_wait_guard_t
			{
				u32 raddr;
				~rsx_wait_guard_t()
				{
					vm::g_web_rsx_wait_raddr.store(0xffff'ffffu, std::memory_order_relaxed);
					vm::g_web_rsx_wait_ptr.store(nullptr, std::memory_order_relaxed);
					vm::web_set_write_page_waiter(raddr, false);
				}
			} rsx_wait_guard{wait_raddr};
#endif
#if defined(RPCS3_WEB) && (defined(ARCH_WASM32) || defined(ARCH_WASM64))
			const bool measure_wait = utils::frame_timing::detailed_enabled() && !emscripten_is_main_runtime_thread();
			double last_timeout_us = 0;
#endif

			while (true)
			{
				const auto observed = atomic_sema.load();
				if (observed == arg)
				{
#if defined(RPCS3_WEB) && (defined(ARCH_WASM32) || defined(ARCH_WASM64))
					if (last_timeout_us > 0)
					{
						utils::frame_timing::add_phase_us(utils::frame_timing::phase::semaphore_ready_after_timeout, last_timeout_us);
					}
#endif
					break;
				}

				if (RSX(ctx)->test_stopped())
				{
					RSX(ctx)->state += cpu_flag::again;
					return;
				}

				if (const auto tdr = static_cast<u64>(g_cfg.video.driver_recovery_timeout); tdr && turns_until_watchdog-- == 0)
				{
					turns_until_watchdog = watchdog_period;
					const u64 current = get_system_time();

					if (current - last_check_val > 20'000)
					{
						// Suspicious amnount of time has passed
						// External pause such as debuggers' pause or operating system sleep may have taken place
						// Ignore it
						start += current - last_check_val;
					}

					last_check_val = current;

					if ((current - start) > tdr)
					{
						// If longer than driver timeout force exit
						rsx_log.error("nv406e::semaphore_acquire has timed out. semaphore_address=0x%X", addr);
						break;
					}
				}

				if (RSX(ctx)->external_interrupt_lock ||
					(RSX(ctx)->state & (cpu_flag::dbg_global_pause + cpu_flag::exit)) == cpu_flag::dbg_global_pause)
				{
					RSX(ctx)->cpu_wait({});
					continue;
				}

				RSX(ctx)->on_semaphore_acquire_wait();

				// Use the same snapshot for the readiness check and the wait.
#if defined(RPCS3_WEB) && (defined(ARCH_WASM32) || defined(ARCH_WASM64))
				if (measure_wait)
				{
					last_timeout_us = 0;
					const double wait_start = utils::frame_timing::now_us();
					const int result = __builtin_wasm_memory_atomic_wait32(wait_word, std::bit_cast<s32>(observed), wait_timeout_us * 1000);
					// Result 1 means the word changed before sleeping.
					if (result != 1)
					{
						const auto phase = result == 0 ? utils::frame_timing::phase::semaphore_notified_wait
							: utils::frame_timing::phase::semaphore_timeout_wait;
						const double elapsed_us = utils::frame_timing::now_us() - wait_start;
						utils::frame_timing::add_phase_us(phase, elapsed_us);
						if (result == 2) last_timeout_us = elapsed_us;
					}
					continue;
				}
#endif
				utils::spin_on_cacheline_once(atomic_sema, observed, wait_timeout_us);
			}

			RSX(ctx)->fifo_wake_delay();
			RSX(ctx)->performance_counters.idle_time += (get_system_time() - start);
		}

		void semaphore_release(context* ctx, u32 reg, u32 arg)
		{
			const u32 offset = REGS(ctx)->semaphore_offset_406e();

			if (offset % 4)
			{
				rsx_log.warning("NV406E semaphore release is using unaligned semaphore, ignoring. (offset=0x%x)", offset);
				return;
			}

			const u32 ctxt = REGS(ctx)->semaphore_context_dma_406e();

			// By avoiding doing this on flip's semaphore release
			// We allow last gcm's registers reset to occur in case of a crash
			if (const bool is_flip_sema = (offset == 0x10 && ctxt == CELL_GCM_CONTEXT_DMA_SEMAPHORE_R);
				!is_flip_sema)
			{
				RSX(ctx)->sync_point_request.release(true);
			}

			const u32 addr = get_address(offset, ctxt);

			// TODO: Check if possible to write on reservations
			if (RSX(ctx)->label_addr >> 28 != addr >> 28)
			{
				rsx_log.error("NV406E semaphore unexpected address. Please report to the developers. (offset=0x%x, addr=0x%x)", offset, addr);
				RSX(ctx)->recover_fifo();
				return;
			}

			if (addr == RSX(ctx)->device_addr + 0x30 && !arg)
			{
				// HW flip synchronization related, 1 is not written without display queue command (TODO: make it behave as real hw)
				arg = 1;
			}

			util::write_gcm_label<false, true>(ctx, reg, addr, arg);
		}
	}
}
