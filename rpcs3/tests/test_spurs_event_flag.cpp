#include "stdafx.h"
#include "Emu/Cell/Modules/cellSpurs.h"
#include "Emu/Cell/Modules/SpursPolicy.h"

#include <gtest/gtest.h>

TEST(SpursEventFlag, PublishesMatchingEventsInWaitSlotOrder)
{
	CellSpursEventFlag_x00 flag{};
	flag.spuTaskUsedWaitSlots = 0xc003;
	flag.spuTaskWaitMode = 0xc000;
	flag.ctrl.spuTaskPendingRecv = 0x0002;
	flag.spuTaskWaitMask[0] = 0x0003;
	flag.spuTaskWaitMask[1] = 0x0006;
	flag.spuTaskWaitMask[14] = 0x0008;
	flag.spuTaskWaitMask[15] = 0x0018;

	u16 clear_bits = 0x0020;
	u16 received[CELL_SPURS_EVENT_FLAG_MAX_WAIT_SLOTS]{};
	EXPECT_EQ(flag.collect_spu_waiters(0x000b, clear_bits, received), 0x8001);
	EXPECT_EQ(clear_bits, 0x002b);
	EXPECT_EQ(received[0], 0x0003);
	EXPECT_EQ(received[1], 0);
	EXPECT_EQ(received[14], 0);
	EXPECT_EQ(received[15], 0x0008);
}

TEST(SpursEventFlag, PpuWaitChecksAndClaimsAGuestWaitSlot)
{
	CellSpursEventFlag_x00 flag{};
	flag.direction = CELL_SPURS_EVENT_FLAG_ANY2ANY;
	flag.clearMode = CELL_SPURS_EVENT_FLAG_CLEAR_AUTO;
	flag.ctrl.events = 0x0005;
	flag.spuTaskUsedWaitSlots = 0x0001;
	flag.spuTaskWaitMode = 0x0001;
	flag.spuTaskWaitMask[15] = 0x0006;

	EXPECT_EQ(flag.prepare_ppu_wait(0x0002, CELL_SPURS_EVENT_FLAG_OR, true).error, CELL_SPURS_TASK_ERROR_AGAIN);
	EXPECT_EQ(flag.prepare_ppu_wait(0x0008, CELL_SPURS_EVENT_FLAG_OR, false).error, CELL_SPURS_TASK_ERROR_BUSY);
	const auto ready = flag.prepare_ppu_wait(0x0001, CELL_SPURS_EVENT_FLAG_OR, true);
	EXPECT_EQ(ready.error, CELL_OK);
	EXPECT_EQ(ready.received, 0x0001);
	EXPECT_EQ(ready.slot, CELL_SPURS_EVENT_FLAG_MAX_WAIT_SLOTS);
	EXPECT_EQ(+flag.ctrl.events, 0x0004);

	const auto sleeping = flag.prepare_ppu_wait(0x0008, CELL_SPURS_EVENT_FLAG_AND, true);
	EXPECT_EQ(sleeping.error, CELL_OK);
	EXPECT_EQ(sleeping.slot, 14);
	EXPECT_EQ(flag.ctrl.ppuWaitSlotAndMode, 0xe1);
	EXPECT_EQ(+flag.ctrl.ppuWaitMask, 0x0008);
	EXPECT_EQ(flag.prepare_ppu_wait(0x0004, CELL_SPURS_EVENT_FLAG_OR, true).error, CELL_SPURS_TASK_ERROR_BUSY);
}

TEST(SpursQueue, ClearPreservesActiveWaitersAndResetsOnlyTheControlWords)
{
	CellSpursQueue queue{};
	queue.control[0] = 2;
	queue.control[1] = -1;
	queue.depth = 16;
	queue.reserved[0] = 0x5a;
	EXPECT_FALSE(queue.try_clear());
	EXPECT_EQ(+queue.control[0], 2);
	EXPECT_EQ(+queue.control[1], -1);

	queue.control[1] = 3;
	queue.wait_states[1][0] = 1;
	EXPECT_FALSE(queue.try_clear());
	EXPECT_EQ(+queue.control[1], 3);

	queue.wait_states[1][0] = 0;
	EXPECT_TRUE(queue.try_clear());
	EXPECT_EQ(+queue.control[0], 0);
	EXPECT_EQ(+queue.control[1], 0);
	EXPECT_EQ(+queue.depth, 16);
	EXPECT_EQ(queue.reserved[0], 0x5a);
}

TEST(SpursTaskset, JoinChecksPendingExitsBeforePublishingItsBit)
{
	using preparation = spurs_taskset_signal_op::JoinPreparation;
	spurs_taskset_signal_op state{};
	state.enable_clear_ls = CELL_SPURS_TASKSET_CLEAR_LS;
	state.x71 = 1;

	EXPECT_EQ(state.prepare_join(), preparation::needs_event);
	EXPECT_EQ(state.enable_clear_ls, CELL_SPURS_TASKSET_CLEAR_LS);

	state.x71 = 0;
	EXPECT_EQ(state.prepare_join(), preparation::started);
	EXPECT_EQ(state.enable_clear_ls, CELL_SPURS_TASKSET_CLEAR_LS | CELL_SPURS_TASKSET_JOINING);
	EXPECT_EQ(state.prepare_join(), preparation::already_joining);
}

TEST(SpursTaskset, FindsFirstFreeTaskAcrossGuestBitmapWords)
{
	spurs_taskset_signal_op state{};
	EXPECT_EQ(state.first_free_task(), 0u);
	state.enabled[0] = 0xfffffffeu;
	EXPECT_EQ(state.first_free_task(), 31u);
	state.enabled[0] = 0xffffffffu;
	EXPECT_EQ(state.first_free_task(), 32u);
	state.enabled[1] = 0xffffffffu;
	state.enabled[2] = 0xffffffffu;
	state.enabled[3] = 0xfffffffeu;
	EXPECT_EQ(state.first_free_task(), 127u);
	state.enabled[3] = 0xffffffffu;
	EXPECT_EQ(state.first_free_task(), CELL_SPURS_MAX_TASK);
}

TEST(SpursTaskset, DecodesGuidFromTaskElfInstructions)
{
	CellSpursTaskInfo task{};
	be_t<u32> code[4]{
		0x42000002u | (0x0123u << 9),
		0x42000082u | (0x4567u << 9),
		0x42000102u | (0x89abu << 9),
		0x42000182u | (0xcdefu << 9),
	};
	const u8 guid[]{0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef};
	EXPECT_TRUE(task.set_guid_from_code(code));
	EXPECT_TRUE(std::equal(std::begin(guid), std::end(guid), task.guid));

	code[3] = 0u;
	EXPECT_FALSE(task.set_guid_from_code(code));
	EXPECT_TRUE(std::equal(std::begin(guid), std::end(guid), task.guid));
}

TEST(SpursPolicy, SeparatesCurrentWorkloadFromResidentProgramAffinity)
{
	EXPECT_EQ(spurs_policy::kernel1_workload_affinity(1, 1, 2, 2), 0x82);
	EXPECT_EQ(spurs_policy::kernel1_workload_affinity(1, 1, 1, 2), 0x80);
	EXPECT_EQ(spurs_policy::kernel1_workload_affinity(2, 1, 2, 2), 0x02);
	EXPECT_EQ(spurs_policy::kernel1_workload_affinity(2, 1, 1, 2), 0);
	EXPECT_EQ(spurs_policy::kernel1_workload_affinity(2, 1, 2, 0x10002), 0x02);
}

TEST(SpursPolicy, ConsumesOnlyTheSelectedWorkloadNotification)
{
	CellSpurs spurs{};
	spurs.flags1 = SF1_32_WORKLOADS;
	spurs.wklSignal1 = 0xffff;
	spurs.wklSignal2 = 0xffff;
	spurs.wklFlagReceiver = 16;
	spurs.wklFlag.flag = 0;

	spurs.consume_workload_notification(0);
	spurs.consume_workload_notification(15);
	EXPECT_EQ(spurs.wklSignal1.load(), 0x7ffe);
	EXPECT_EQ(spurs.wklSignal2.load(), 0xffff);
	EXPECT_EQ(spurs.wklFlag.flag.load(), 0u);

	spurs.consume_workload_notification(CELL_SPURS_SYS_SERVICE_WORKLOAD_ID);
	EXPECT_EQ(spurs.wklSignal1.load(), 0x7ffe);
	EXPECT_EQ(spurs.wklSignal2.load(), 0xffff);
	EXPECT_EQ(spurs.wklFlag.flag.load(), 0u);

	spurs.consume_workload_notification(16);
	spurs.consume_workload_notification(31);
	EXPECT_EQ(spurs.wklSignal1.load(), 0x7ffe);
	EXPECT_EQ(spurs.wklSignal2.load(), 0x7ffe);
	EXPECT_EQ(spurs.wklFlag.flag.load(), 0xffffffffu);

	spurs.flags1 = 0;
	spurs.wklFlag.flag = 0;
	spurs.consume_workload_notification(17);
	EXPECT_EQ(spurs.wklSignal2.load(), 0x7ffe);
	EXPECT_EQ(spurs.wklFlag.flag.load(), 0u);
}

TEST(SpursPolicy, PacksSparseStackAtEndOfContext)
{
	const spurs_policy::task_context layout{0x10002, {0x02000000, 0, 0, 1}};
	unsigned index = 0;
	ASSERT_TRUE(layout.transfer([&](u32 ls, u32 ea, u32 bytes)
	{
		constexpr u32 expected[][3] = {{0x2c80, 0x10000, 0x380}, {0x3000, 0x10400, 0x800}, {0x3f800, 0x10c00, 0x800}};
		if (index >= 3)
			return false;
		EXPECT_EQ(ls, expected[index][0]);
		EXPECT_EQ(ea, expected[index][1]);
		EXPECT_EQ(bytes, expected[index][2]);
		++index;
		return true;
	}));
	EXPECT_EQ(index, 3u);
}

TEST(SpursPolicy, RejectsInvalidContextBeforeWriting)
{
	for (const spurs_policy::task_context layout : std::array<spurs_policy::task_context, 5>{{
		{1, {0, 0, 0, 1}}, {0x10001, {0x04000000, 0, 0, 0}},
		{0x10001, {0, 0, 0, 3}}, {0xfffffc01, {0, 0, 0, 1}}, {0x100000001ull, {0, 0, 0, 1}}
	}})
	{
		EXPECT_FALSE(layout.transfer([](u32, u32, u32) { ADD_FAILURE(); return true; }));
	}
}

TEST(SpursPolicy, PeekAndPopPreserveChainState)
{
	CellSpursJobChain_x00 chain{};
	chain.workloadId = 17;
	chain.maxGrabbedJob = 2;
	chain.sizeJobDescriptor = 256;
	for (u32 i = 0; i < 4; ++i)
		chain.urgentCmds[i] = i + 1;
	const auto original = chain;
	EXPECT_FALSE(spurs_policy::consume_urgent(chain.urgentCmds, false));
	EXPECT_EQ(std::memcmp(&chain, &original, sizeof(chain)), 0);
	for (u32 i = 1; i <= 4; ++i)
	{
		EXPECT_EQ(+chain.urgentCmds[0], i);
		EXPECT_TRUE(spurs_policy::consume_urgent(chain.urgentCmds, true));
		EXPECT_EQ(+chain.urgentCmds[3], 0u);
	}
	EXPECT_FALSE(spurs_policy::consume_urgent(chain.urgentCmds, true));
	EXPECT_EQ(+chain.workloadId, 17u);
	EXPECT_EQ(+chain.maxGrabbedJob, 2u);
	EXPECT_EQ(+chain.sizeJobDescriptor, 256u);
}

TEST(SpursPolicy, SelectsAcrossWordsAndConsumesSignalsExactlyOnce)
{
	spurs_taskset_signal_op state{};
	state.wkl_flag_wait_task = 128;
	state.last_scheduled_task = 126;
	state.enabled[3] = state.pending_ready[3] = 1;
	state.enabled[0] = state.pending_ready[0] = 0x80000000u;
	const auto apply = [&](int op, u32 id = 128) { return spurs_policy::schedule(state, op, id, -2); };
	const auto start = apply(SPURS_TASKSET_REQUEST_SELECT_TASK);
	EXPECT_EQ(start.selected, 127u);
	EXPECT_EQ(start.ready_delta, 2);
	EXPECT_FALSE(start.resume);
	EXPECT_EQ(apply(SPURS_TASKSET_REQUEST_WAIT_SIGNAL, 127).ready_delta, -1);
	EXPECT_EQ(apply(SPURS_TASKSET_REQUEST_SELECT_TASK).selected, 0u);
	EXPECT_EQ(apply(SPURS_TASKSET_REQUEST_SELECT_TASK).selected, 128u);
	state.signalled[3] = 1;
	const auto resume = apply(SPURS_TASKSET_REQUEST_SELECT_TASK);
	EXPECT_EQ(resume.selected, 127u);
	EXPECT_EQ(resume.ready_delta, 1);
	EXPECT_TRUE(resume.resume);
	state.signalled[3] = 1;
	EXPECT_EQ(apply(SPURS_TASKSET_REQUEST_WAIT_SIGNAL, 127).result, 1);
	EXPECT_EQ(apply(SPURS_TASKSET_REQUEST_POLL_SIGNAL, 127).result, 0);
	EXPECT_EQ(+state.running[3], 1u);
	EXPECT_EQ(apply(SPURS_TASKSET_REQUEST_DESTROY_TASK, 127).ready_delta, -1);
	EXPECT_EQ(+state.enabled[3], 0u);
}

TEST(SpursPolicy, WorkloadFlagAndInvalidTransition)
{
	spurs_taskset_signal_op state{};
	state.enabled[1] = state.ready[1] = state.running[1] = 1;
	state.wkl_flag_wait_task = 128;
	const auto apply = [&](int op) { return spurs_policy::schedule(state, op, 63, -2); };
	EXPECT_EQ(apply(SPURS_TASKSET_REQUEST_WAIT_WKL_FLAG).ready_delta, -1);
	EXPECT_EQ(apply(SPURS_TASKSET_REQUEST_POLL).result, 0);
	EXPECT_EQ(apply(SPURS_TASKSET_REQUEST_RECV_WKL_FLAG).ready_delta, 1);
	EXPECT_TRUE(apply(SPURS_TASKSET_REQUEST_SELECT_TASK).resume);
	state.waiting[1] = 1;
	const auto original = state;
	EXPECT_FALSE(apply(SPURS_TASKSET_REQUEST_SELECT_TASK).valid);
	EXPECT_EQ(std::memcmp(&state, &original, sizeof(state)), 0);
}

TEST(SpursPolicy, SystemServiceStartupPreservesOtherWorkers)
{
	spurs_wkl_state_op line{};
	line.wklState1[0] = SPURS_WKL_STATE_RUNNABLE;
	EXPECT_TRUE(line.start_system_service(5));
	EXPECT_TRUE(line.start_system_service(1));
	EXPECT_FALSE(line.start_system_service(5));
	EXPECT_FALSE(line.start_system_service(CELL_SPURS_MAX_SPU));
	EXPECT_EQ(line.sysSrvOnSpu, 0x22);
	EXPECT_EQ(line.wklState1[0], SPURS_WKL_STATE_RUNNABLE);
}

TEST(SpursPolicy, OnlyLastSpuPublishesShutdown)
{
	spurs_wkl_state_op line{};
	line.wklState1[0] = line.wklState2[15] = SPURS_WKL_STATE_RUNNABLE;
	EXPECT_EQ(line.activate(0, true).runnable, 0x80000001u);
	EXPECT_EQ(line.activate(5, true).runnable, 0x80000001u);
	line.wklEvent1[0] = 0x10;
	line.wklEvent2[15] = 0x02;
	line.wklState1[0] = line.wklState2[15] = SPURS_WKL_STATE_SHUTTING_DOWN;
	EXPECT_EQ(line.activate(5, true).notify, 0u);
	EXPECT_EQ(line.wklState1[0], SPURS_WKL_STATE_SHUTTING_DOWN);
	EXPECT_EQ(line.activate(0, false).notify, 0x80000000u);
	EXPECT_EQ(line.wklEvent1[0], 0x11);
	EXPECT_EQ(line.wklEvent2[15], 0x02);
	EXPECT_EQ(line.activate(0, true).notify, 1u);
	EXPECT_EQ(line.wklState2[15], SPURS_WKL_STATE_REMOVABLE);
	EXPECT_EQ(line.wklEvent2[15], 0x03);
	EXPECT_EQ(line.activate(0, true).notify, 0u);
}

TEST(SpursPolicy, ServiceRequestsKeepOtherWorkersPending)
{
	spurs_wkl_state_op line{};
	line.sysSrvOnSpu = line.sysSrvMsgUpdateWorkload = 0x22;
	line.sysSrvMsgTerminate = 0x20;
	line.trace.sysSrvMsgUpdateTrace = 0x02;
	const auto fifth = line.take_service_requests(5);
	EXPECT_TRUE(fifth.update_workload);
	EXPECT_FALSE(fifth.update_trace);
	EXPECT_TRUE(fifth.terminate);
	EXPECT_EQ(line.sysSrvOnSpu, 0x02);
	EXPECT_EQ(line.sysSrvMsgUpdateWorkload, 0x02);
	const auto first = line.take_service_requests(1);
	EXPECT_TRUE(first.update_workload);
	EXPECT_TRUE(first.update_trace);
	EXPECT_FALSE(first.terminate);
	EXPECT_EQ(line.trace.sysSrvMsgUpdateTrace, 0x02);
	EXPECT_EQ(line.sysSrvMsgTerminate, 0x20);
	EXPECT_EQ(line.sysSrvMsgUpdateWorkload, 0);
}

TEST(SpursPolicy, LastServiceTraceAcknowledgementNotifiesOnce)
{
	spurs_wkl_state_op line{};
	line.trace.sysSrvMsgUpdateTrace = 0x22;
	line.trace.sysSrvNotifyUpdateTraceComplete = 1;
	const auto first = line.acknowledge_service_trace(1, true);
	EXPECT_TRUE(first.completed);
	EXPECT_FALSE(first.notify);
	const auto last = line.acknowledge_service_trace(5, true);
	EXPECT_TRUE(last.completed);
	EXPECT_TRUE(last.notify);
	EXPECT_FALSE(line.acknowledge_service_trace(5, true).notify);
	EXPECT_EQ(line.trace.sysSrvTraceInitialised, 0x22);
	EXPECT_EQ(line.trace.sysSrvMsgUpdateTrace, 0);
	EXPECT_EQ(line.trace.sysSrvNotifyUpdateTraceComplete, 0);
}

TEST(SpursPolicy, TraceRequestPublishedDuringStartupRemainsPending)
{
	spurs_wkl_state_op line{};
	line.trace.sysSrvMsgUpdateTrace = 0x02;
	line.trace.sysSrvNotifyUpdateTraceComplete = 1;
	const auto startup = line.acknowledge_service_trace(1, false);
	EXPECT_FALSE(startup.completed);
	EXPECT_FALSE(startup.notify);
	EXPECT_EQ(line.trace.sysSrvTraceInitialised, 0x02);
	EXPECT_EQ(line.trace.sysSrvMsgUpdateTrace, 0x02);
	EXPECT_TRUE(line.acknowledge_service_trace(1, true).notify);
}

TEST(SpursPolicy, TracePacketUsesAlignedSlotsAndWrapsOnlyWhenEnabled)
{
	const auto first = spurs_policy::reserve_trace_packet(0x1001, 0, 2);
	EXPECT_EQ(first.address, 0x1000);
	EXPECT_EQ(first.next, 1);
	const auto wrapped = spurs_policy::reserve_trace_packet(0x1001, 1, 2);
	EXPECT_EQ(wrapped.address, 0x1010);
	EXPECT_EQ(wrapped.next, 0);
	const auto last = spurs_policy::reserve_trace_packet(0x1000, 1, 2);
	EXPECT_EQ(last.address, 0x1010);
	EXPECT_EQ(last.next, 2);
	EXPECT_EQ(spurs_policy::reserve_trace_packet(0x1000, 2, 2).address, 0);
	EXPECT_EQ(spurs_policy::reserve_trace_packet(1, 0, 2).address, 0);
	EXPECT_EQ(spurs_policy::reserve_trace_packet(0x1001, 0, 0).address, 0);
}

TEST(SpursPolicy, TraceRetirementCompletesTheLastPendingWorker)
{
	spurs_wkl_state_op line{};
	line.trace.sysSrvTraceInitialised = 0x03;
	line.trace.sysSrvMsgUpdateTrace = 0x03;
	line.trace.sysSrvNotifyUpdateTraceComplete = 1;
	EXPECT_FALSE(line.retire_service_trace(0, false));
	EXPECT_EQ(line.trace.sysSrvTraceInitialised, 0x02);
	EXPECT_EQ(line.trace.sysSrvMsgUpdateTrace, 0x02);
	EXPECT_TRUE(line.retire_service_trace(1, false));
	EXPECT_EQ(line.trace.sysSrvTraceInitialised, 0);
	EXPECT_EQ(line.trace.sysSrvMsgUpdateTrace, 0);
	EXPECT_FALSE(line.retire_service_trace(1, true));
}

TEST(SpursPolicy, GroupExitReleasesATraceWaitThatArrivedDuringRetirement)
{
	spurs_wkl_state_op line{};
	line.trace.sysSrvTraceInitialised = 0x02;
	line.trace.sysSrvMsgUpdateTrace = 0x03;
	line.trace.sysSrvNotifyUpdateTraceComplete = 1;
	EXPECT_TRUE(line.retire_service_trace(1, true));
	EXPECT_EQ(line.trace.sysSrvTraceInitialised, 0);
	EXPECT_EQ(line.trace.sysSrvMsgUpdateTrace, 0x01);
	EXPECT_FALSE(line.retire_service_trace(1, true));
}

TEST(SpursPolicy, IdleGroupExitWaitsForEveryDistinctWorker)
{
	spurs_wkl_state_op line{};
	line.sysSrvOnSpu = 0x07;
	EXPECT_FALSE(line.arrive_at_service_exit(3, 3));
	EXPECT_FALSE(line.arrive_at_service_exit(2, 3));
	EXPECT_EQ(line.sysSrvOnSpu, 0x03);
	EXPECT_FALSE(line.arrive_at_service_exit(2, 3));
	EXPECT_FALSE(line.arrive_at_service_exit(0, 3));
	EXPECT_TRUE(line.arrive_at_service_exit(1, 3));
	EXPECT_FALSE(line.arrive_at_service_exit(1, 3));
	EXPECT_EQ(line.sysSrvOnSpu, 0);
	EXPECT_EQ(line.sysSrvExitBarrier, 0x07);
}

TEST(SpursPolicy, RetiringAnSPUReleasesBothWorkloadBanks)
{
	spurs_wkl_state_op line{};
	line.wklState1[0] = SPURS_WKL_STATE_RUNNABLE;
	line.wklState2[0] = SPURS_WKL_STATE_SHUTTING_DOWN;
	line.wklStatus1[0] = 0x03;
	line.wklStatus2[0] = 0x03;
	line.wklEvent2[0] = 0x10;

	const auto first = line.update_workload_ownership<false>(1, true);
	EXPECT_EQ(first.runnable, 0u);
	EXPECT_EQ(first.notify, 0u);
	EXPECT_EQ(line.wklStatus1[0], 0x01);
	EXPECT_EQ(line.wklStatus2[0], 0x01);
	EXPECT_EQ(line.wklState2[0], SPURS_WKL_STATE_SHUTTING_DOWN);

	const auto last = line.update_workload_ownership<false>(0, true);
	EXPECT_EQ(last.runnable, 0u);
	EXPECT_EQ(last.notify, 0x00008000u);
	EXPECT_EQ(line.wklStatus1[0], 0);
	EXPECT_EQ(line.wklState1[0], SPURS_WKL_STATE_RUNNABLE);
	EXPECT_EQ(line.wklStatus2[0], 0);
	EXPECT_EQ(line.wklState2[0], SPURS_WKL_STATE_REMOVABLE);
	EXPECT_EQ(line.update_workload_ownership<false>(0, true).notify, 0u);
}

TEST(SpursPolicy, PreemptedWorkloadReleasesItsContentionBank)
{
	spurs_wkl_contention_op line{};
	line.wklCurrentContention[3] = 0x32;
	line.wklReadyCount1[3] = 3;
	line.wklIdleSpuCountOrReadyCount2[3] = 2;
	EXPECT_FALSE(line.release_preempted_workload(19, false));
	EXPECT_EQ(line.wklCurrentContention[3], 0x32);
	EXPECT_TRUE(line.release_preempted_workload(19, true));
	EXPECT_EQ(line.wklCurrentContention[3], 0x22);
	EXPECT_EQ(line.wklReadyCount1[3], 3);
	EXPECT_EQ(line.wklIdleSpuCountOrReadyCount2[3], 1);
	EXPECT_TRUE(line.release_preempted_workload(3, true));
	EXPECT_EQ(line.wklCurrentContention[3], 0x21);
	EXPECT_EQ(line.wklReadyCount1[3], 2);
	EXPECT_EQ(line.wklIdleSpuCountOrReadyCount2[3], 1);

	spurs_wkl_contention_op legacy{};
	legacy.wklCurrentContention[3] = 1;
	legacy.wklReadyCount1[3] = 2;
	legacy.wklIdleSpuCountOrReadyCount2[3] = 4;
	EXPECT_TRUE(legacy.release_preempted_workload(3, false));
	EXPECT_EQ(legacy.wklCurrentContention[3], 0);
	EXPECT_EQ(legacy.wklReadyCount1[3], 1);
	EXPECT_EQ(legacy.wklIdleSpuCountOrReadyCount2[3], 4);
}
