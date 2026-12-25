#pragma once

#include <string_view>
#include <cstdint>

namespace fiber_firmware_abi
{
	// libfiber image whose initializer and scheduler layout have been audited.
	inline constexpr std::string_view sha1 = "d9eaa722d5067d47cdb2dfc9d370cf33f6ff1985";
	inline constexpr char sha1_bytes[] = "\xd9\xea\xa7\x22\xd5\x06\x7d\x47\xcd\xb2\xdf\xc9\xd3\x70\xcf\x33\xf6\xff\x19\x85";
	inline constexpr unsigned tls_word_segment = 1;
	inline constexpr unsigned tls_word_offset = 0x190;
	inline constexpr unsigned tls_word_toc_displacement = 32656;
	inline constexpr unsigned wait_signal_toc_displacement = 32712;
	inline constexpr unsigned wait_signal_continuation = 0x34a4;
	inline constexpr std::uint32_t signal_pending = 0x10;
	inline constexpr unsigned scheduler_call = 0x748;
	inline constexpr unsigned context_save = 0x008;
	inline constexpr unsigned context_restore = 0x128;
	inline constexpr unsigned call_on_stack = 0x2a0;
	inline constexpr unsigned call_on_stack_return_offset = 0x30;
	// Internal AOT operations carried by the same bridge as direct PRX calls.
	inline constexpr std::uint32_t context_save_operation = 0xf1be0001;
	inline constexpr std::uint32_t context_restore_operation = 0xf1be0002;
	inline constexpr std::uint32_t call_on_stack_operation = 0xf1be0003;
	inline constexpr unsigned scheduler_argument_toc_displacement = 32708;
	inline constexpr unsigned fiber_bootstrap_toc_displacement = 32680;
	inline constexpr unsigned yield_return = 0x345c;
	inline constexpr unsigned wait_flag_return = 0x3cbc;
	inline constexpr unsigned exit_return = 0x1abc;
	// cellFiberPpuRunFibers calls a different scheduler entry than fiber yield/exit.
	inline constexpr unsigned run_call = 0x0bac;
	inline constexpr unsigned run_return = 0x2698;
	inline constexpr unsigned join_lock = 0x514;
	inline constexpr unsigned join_unlock = 0x3d4;
	inline constexpr unsigned scheduler_worker_state_offset = 64;
	inline constexpr unsigned scheduler_state_offset = scheduler_worker_state_offset + 1;
	inline constexpr std::uint32_t scheduler_state_mask = 0x00ff0000;
	inline constexpr std::uint32_t scheduler_active_state = 0x00010000;
	inline constexpr std::uint32_t scheduler_worker_increment = 0x01000000;
	inline constexpr unsigned scheduler_ready_flags_offset = 72;
	inline constexpr unsigned scheduler_priority_heads_offset = 128;
	inline constexpr unsigned scheduler_priority_tails_offset = 144;
	inline constexpr unsigned scheduler_lock_offset = 160;
	inline constexpr unsigned scheduler_event_offset = 192;
	inline constexpr unsigned scheduler_ready_list_offset = 224;
	inline constexpr unsigned scheduler_fiber_list_offset = 232;
	inline constexpr unsigned scheduler_flag_waiters_offset = 248;
	inline constexpr unsigned scheduler_flag_check_interval_offset = 312;
	inline constexpr unsigned scheduler_flag_check_timestamp_offset = 320;
	inline constexpr unsigned scheduler_auto_check_flags_offset = 328;
	inline constexpr unsigned scheduler_trace_buffer_offset = 344;
	inline constexpr unsigned scheduler_trace_start_id_offset = 352;
	inline constexpr unsigned scheduler_trace_stop_id_offset = 356;
	inline constexpr unsigned scheduler_debugger_port_offset = 360;

	struct scheduler_view
	{
		std::uint32_t tls_word{};
		std::uint32_t wait_signal_pc{};
		std::uint32_t toc{};
		std::uint32_t call_pc{};
		std::uint32_t call_argument{};
		std::uint32_t yield_return_pc{};
		std::uint32_t wait_flag_return_pc{};
		std::uint32_t exit_return_pc{};
		std::uint32_t join_lock_pc{};
		std::uint32_t join_unlock_pc{};
		std::uint32_t fiber_bootstrap_opd{};
		std::uint32_t run_call_pc{};
		std::uint32_t run_return_pc{};
	};
}
