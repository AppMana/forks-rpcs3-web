#include "stdafx.h"
#include "Emu/Cell/Modules/cellSpurs.h"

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
