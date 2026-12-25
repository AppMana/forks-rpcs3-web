#pragma once

#include <array>
#include <bit>
#include <cstdint>

namespace spurs_policy
{
	constexpr std::uint16_t kernel1_workload_affinity(std::uint32_t workload, std::uint32_t current_workload,
		std::uint8_t program, std::uint32_t current_program)
	{
		const std::uint16_t current = workload == current_workload ? 0x80 : 0;
		const std::uint16_t resident = program == static_cast<std::uint8_t>(current_program) ? 0x02 : 0;
		return current | resident;
	}

	// The low seven bits hold the capacity in 2 KiB blocks. LS block numbers
	// select the source, but only selected blocks consume context storage.
	struct task_context
	{
		std::uint64_t storage;
		std::array<std::uint32_t, 4> pattern;

		constexpr std::uint64_t base() const { return storage & ~std::uint64_t{127}; }

		constexpr bool valid() const
		{
			if (!base() || (pattern[0] & 0xfc000000u))
				return false;

			unsigned count = 0;
			for (auto word : pattern)
				count += std::popcount(word);

			return count <= (storage & 127) && base() <= (1ull << 32) - 0x400 - count * 0x800;
		}

		template <typename Transfer>
		bool transfer(Transfer copy) const
		{
			if (!valid() || !copy(0x2c80u, static_cast<std::uint32_t>(base()), 0x380u))
				return false;

			auto next = static_cast<std::uint32_t>(base()) + 0x400;
			for (unsigned block = 6; block < 128; ++block)
			{
				if (pattern[block / 32] & (0x80000000u >> (block % 32)))
				{
					if (!copy(block * 0x800, next, 0x800u))
						return false;
					next += 0x800;
				}
			}
			return true;
		}
	};

	// Called under the job-chain reservation. A peek or an empty queue
	// must leave both the bytes and the reservation timestamp unchanged.
	template <typename Word>
	bool consume_urgent(Word (&commands)[4], bool consume)
	{
		if (!consume || !commands[0])
			return false;

		for (unsigned i = 0; i < 3; ++i)
			commands[i] = commands[i + 1];
		commands[3] = 0;
		return true;
	}

	struct trace_packet_slot
	{
		std::uint64_t address = 0;
		std::uint32_t next = 0;
	};

	constexpr trace_packet_slot reserve_trace_packet(std::uint64_t buffer, std::uint32_t count, std::uint32_t capacity)
	{
		const auto base = buffer & ~std::uint64_t{15};
		if (!base || count >= capacity)
			return {};

		const auto next = count + 1;
		return {base + std::uint64_t{count} * 16, (buffer & 1) && next == capacity ? 0 : next};
	}
}
enum SpursTasksetRequest
{
	SPURS_TASKSET_REQUEST_POLL_SIGNAL = -1,
	SPURS_TASKSET_REQUEST_DESTROY_TASK = 0,
	SPURS_TASKSET_REQUEST_YIELD_TASK = 1,
	SPURS_TASKSET_REQUEST_WAIT_SIGNAL = 2,
	SPURS_TASKSET_REQUEST_POLL = 3,
	SPURS_TASKSET_REQUEST_WAIT_WKL_FLAG = 4,
	SPURS_TASKSET_REQUEST_SELECT_TASK = 5,
	SPURS_TASKSET_REQUEST_RECV_WKL_FLAG = 6,
};

namespace spurs_policy
{
	struct transition
	{
		int result = 0;
		int ready_delta = 0;
		unsigned selected = 128;
		bool resume = false;
		bool valid = true;
	};

	// Operate on the same big-endian reservation line as the PPU. Task zero
	// is the high bit in word zero, including on little-endian Wasm hosts.
	template <typename State>
	transition schedule(State& state, int request, unsigned current, int busy)
	{
		transition out;
		const bool local = request <= SPURS_TASKSET_REQUEST_WAIT_SIGNAL || request == SPURS_TASKSET_REQUEST_WAIT_WKL_FLAG;
		if (request < SPURS_TASKSET_REQUEST_POLL_SIGNAL || request > SPURS_TASKSET_REQUEST_RECV_WKL_FLAG ||
			(local && current >= 128))
			return {.valid = false};

		for (unsigned i = 0; i < 4; ++i)
		{
			const auto active = state.running[i] | state.waiting[i] | state.ready[i] | state.pending_ready[i] | state.signalled[i];
			if ((active & ~state.enabled[i]) || (state.running[i] & state.waiting[i]) || (state.ready[i] & state.pending_ready[i]))
				return {.valid = false};
		}

		const unsigned word = current / 32;
		const unsigned bit = 0x80000000u >> (current % 32);
		if (local && !(state.running[word] & bit))
			return {.valid = false};

		for (unsigned i = 0; i < 4; ++i)
		{
			const unsigned ready = state.ready[i] | state.pending_ready[i];
			const unsigned merged = ready | state.signalled[i];
			out.ready_delta += std::popcount(merged & ~state.ready[i]);
			state.signalled[i] &= ready;
			state.ready[i] = merged;
			state.pending_ready[i] = 0;
		}

		const auto suspend = [&]
		{
			state.running[word] &= ~bit;
			state.waiting[word] |= bit;
		};

		switch (request)
		{
		case SPURS_TASKSET_REQUEST_POLL_SIGNAL:
		case SPURS_TASKSET_REQUEST_WAIT_SIGNAL:
			out.result = !!(state.signalled[word] & bit);
			state.signalled[word] &= ~bit;
			if (!out.result && request == SPURS_TASKSET_REQUEST_WAIT_SIGNAL)
			{
				suspend();
				state.ready[word] &= ~bit;
				--out.ready_delta;
			}
			break;
		case SPURS_TASKSET_REQUEST_DESTROY_TASK:
			state.running[word] &= ~bit;
			state.enabled[word] &= ~bit;
			state.ready[word] &= ~bit;
			state.signalled[word] &= ~bit;
			--out.ready_delta;
			break;
		case SPURS_TASKSET_REQUEST_YIELD_TASK:
			suspend();
			break;
		case SPURS_TASKSET_REQUEST_WAIT_WKL_FLAG:
			if (state.wkl_flag_wait_task == 0x81)
				state.wkl_flag_wait_task = 0x80;
			else if (state.wkl_flag_wait_task == 0x80)
			{
				state.wkl_flag_wait_task = static_cast<std::uint8_t>(current);
				suspend();
				--out.ready_delta;
				out.result = 1;
			}
			else
				out.result = busy;
			break;
		case SPURS_TASKSET_REQUEST_RECV_WKL_FLAG:
			if (state.wkl_flag_wait_task < 128)
			{
				state.wkl_flag_wait_task = 0x80;
				++out.ready_delta;
				out.result = 1;
			}
			else
				state.wkl_flag_wait_task = 0x81;
			break;
		case SPURS_TASKSET_REQUEST_SELECT_TASK:
		case SPURS_TASKSET_REQUEST_POLL:
			for (unsigned step = 1; step <= 128; ++step)
			{
				const unsigned id = (state.last_scheduled_task + step) % 128;
				const unsigned i = id / 32;
				const unsigned mask = 0x80000000u >> (id % 32);
				if (state.wkl_flag_wait_task == id || !(state.ready[i] & ~state.running[i] & mask))
					continue;
				if (request == SPURS_TASKSET_REQUEST_POLL)
					out.result = 1;
				else
				{
					out.selected = id;
					out.resume = !!(state.waiting[i] & mask);
					state.last_scheduled_task = static_cast<std::uint8_t>(id);
					state.running[i] |= mask;
					state.waiting[i] &= ~mask;
				}
				break;
			}
			break;
		}
		return out;
	}
}
