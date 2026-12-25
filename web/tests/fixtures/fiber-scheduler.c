#include <stdint.h>
#include <sys/systime.h>
#include <sys/thread.h>
#include <sysmodule/sysmodule.h>

#include "ps3-dispatch-fixture.h"

// Keep these imports in the fixture's ordinary PRX table so the offline
// linker can resolve them without the SDK startup object.
__asm__(
	".pushsection .rodata.sceResident,\"a\"\n"
	"fiber_library_name: .asciz \"cellFiber\"\n"
	"sysmodule_library_name: .asciz \"cellSysmodule\"\n"
	"thread_library_name: .asciz \"sysPrxForUser\"\n"
	".popsection\n"
	".pushsection .rodata.sceFNID,\"a\"\n"
	".balign 4\n"
	"fiber_import_ids: .long 1434912772, 4140208140, 1813400379, 3996868685, 2083471412, 313634032, 2331738966, 2785034825, 2339088897, 205845569, 2757336307, 4203569045, 3240067158, 0x5d9a7034, 0xb0594b2d, 0xe492a675\n"
	"sysmodule_import_ids: .long 0x32267a31, 0x112a5ee9\n"
	"thread_import_ids: .long 0x24a1ea07, 0xaff080a4\n"
	".popsection\n"
	".pushsection .data.sceFStub,\"aw\"\n"
	".balign 4\n"
	"fiber_import_slots:\n"
	"fiber_init_slot: .long 0\n"
	"fiber_check_slot: .long .Lfiber_check_flags\n"
	"fiber_wait_slot: .long .Lfiber_wait_signal\n"
	"fiber_scheduler_init_slot: .long .Lfiber_scheduler_init\n"
	"fiber_create_slot: .long .Lfiber_create\n"
	"fiber_run_slot: .long .Lfiber_run\n"
	"fiber_signal_slot: .long .Lfiber_signal\n"
	"fiber_join_slot: .long .Lfiber_join\n"
	"fiber_scheduler_finish_slot: .long .Lfiber_scheduler_finish\n"
	"fiber_yield_slot: .long .Lfiber_yield\n"
	"fiber_wait_flag_slot: .long .Lfiber_wait_flag\n"
	"fiber_exit_slot: .long .Lfiber_exit\n"
	"fiber_attribute_slot: .long .Lfiber_attribute_init\n"
	"fiber_self_slot: .long .Lfiber_self\n"
	"fiber_get_scheduler_slot: .long .Lfiber_get_scheduler\n"
	"fiber_has_runnable_slot: .long .Lfiber_has_runnable\n"
	"sysmodule_load_slot: .long .LsysModuleLoad\n"
	"sysmodule_unload_slot: .long .LsysModuleUnload\n"
	"thread_create_slot: .long .Lfixture_thread_create\n"
	"thread_exit_slot: .long .Lfixture_thread_exit\n"
	".popsection\n"
	".pushsection .lib.stub,\"aw\"\n"
	".byte 44, 0\n"
	".short 1, 0, 16, 0, 0\n"
	".long 0, fiber_library_name, fiber_import_ids, fiber_import_slots, 0, 0, 0, 0\n"
	".byte 44, 0\n"
	".short 1, 0, 2, 0, 0\n"
	".long 0, sysmodule_library_name, sysmodule_import_ids, sysmodule_load_slot, 0, 0, 0, 0\n"
	".byte 44, 0\n"
	".short 1, 0, 2, 0, 0\n"
	".long 0, thread_library_name, thread_import_ids, thread_create_slot, 0, 0, 0, 0\n"
	".popsection\n"

	".macro fiber_call name, slot\n"
	".pushsection .opd,\"aw\"\n"
	".balign 8\n"
	".globl \\name\n"
	"\\name: .quad .\\name, .TOC.@tocbase, 0\n"
	".popsection\n"
	".pushsection .text,\"ax\"\n"
	".globl .\\name\n"
	".\\name:\n"
	"mflr 0\n"
	"std 0, 16(1)\n"
	"stdu 1, -112(1)\n"
	"bl .L\\name\n"
	"ld 2, 40(1)\n"
	"addi 1, 1, 112\n"
	"ld 0, 16(1)\n"
	"mtlr 0\n"
	"blr\n"
	".L\\name:\n"
	"lis 12, \\slot@ha\n"
	"lwz 12, \\slot@l(12)\n"
	"std 2, 40(1)\n"
	"lwz 0, 0(12)\n"
	"lwz 2, 4(12)\n"
	"mtctr 0\n"
	"bctr\n"
	".popsection\n"
	".endm\n"

	"fiber_call fiber_initialize, fiber_init_slot\n"
	"fiber_call sysModuleLoad, sysmodule_load_slot\n"
	"fiber_call sysModuleUnload, sysmodule_unload_slot\n"
	"fiber_call fixture_thread_create, thread_create_slot\n"
	"fiber_call fixture_thread_exit, thread_exit_slot\n"
	"fiber_call fiber_check_flags, fiber_check_slot\n"
	"fiber_call fiber_wait_signal, fiber_wait_slot\n"
	"fiber_call fiber_scheduler_init, fiber_scheduler_init_slot\n"
	"fiber_call fiber_create, fiber_create_slot\n"
	"fiber_call fiber_run, fiber_run_slot\n"
	"fiber_call fiber_signal, fiber_signal_slot\n"
	"fiber_call fiber_join, fiber_join_slot\n"
	"fiber_call fiber_scheduler_finish, fiber_scheduler_finish_slot\n"
	"fiber_call fiber_yield, fiber_yield_slot\n"
	"fiber_call fiber_wait_flag, fiber_wait_flag_slot\n"
	"fiber_call fiber_exit, fiber_exit_slot\n"
	"fiber_call fiber_attribute_init, fiber_attribute_slot\n"
	"fiber_call fiber_self, fiber_self_slot\n"
	"fiber_call fiber_get_scheduler, fiber_get_scheduler_slot\n"
	"fiber_call fiber_has_runnable, fiber_has_runnable_slot\n");

extern s64 fiber_initialize(u64 tls_slot);
extern s32 fiber_check_flags(void* scheduler);
extern s32 fiber_wait_signal(void);
extern s32 fiber_scheduler_init(void* scheduler, const void* attributes);
extern s32 fiber_create(void* scheduler, void* fiber, const u32* entry, u64 arg, u32 priority, void* stack, u32 stack_size, const void* attributes);
extern s32 fiber_run(void* scheduler);
extern s32 fiber_signal(void* fiber, u32* workers);
extern s32 fiber_join(void* fiber, s32* status);
extern s32 fiber_scheduler_finish(void* scheduler);
extern s32 fiber_yield(void);
extern s32 fiber_wait_flag(u32* value, bool expected);
extern s32 fiber_exit(s32 status);
extern s32 fiber_attribute_init(void* attributes, u32 sdk_version);
extern void* fiber_self(void);
extern s32 fiber_get_scheduler(void* fiber, u32* scheduler);
extern s32 fiber_has_runnable(void* scheduler, u8* runnable);
extern s32 fixture_thread_create(sys_ppu_thread_t*, const u32*, void*, s32, u32, u64, const char*);
extern void fixture_thread_exit(u64);

static struct {
	u8 before_state[65];
	u8 state;
	u8 before_waiters[182];
	u32 flag_waiters;
	u8 reserved[260];
} scheduler __attribute__((aligned(128)));

static struct { u32 next, fiber, flag, queue, polarity; } waiter;
static u32 flag;
static __thread u8 fiber_tls[256] __attribute__((aligned(16)));

static u8 running_scheduler[512] __attribute__((aligned(128)));
static struct
{
	u64 magic;
	u32 sdk_version;
	u32 reserved;
	u8 auto_check_flags;
	u8 debugger_support;
	u8 padding[2];
	u32 interval_usec;
	u8 reserved_tail[232];
} scheduler_options = {.sdk_version = 0x460000, .auto_check_flags = 1, .interval_usec = 100};
static u8 waiting_fiber[896] __attribute__((aligned(128)));
static u8 fiber_stack[32768] __attribute__((aligned(128)));
static u8 presignaled_fiber[896] __attribute__((aligned(128)));
static u8 presignaled_stack[32768] __attribute__((aligned(128)));
static u32 fiber_phase;
static u8 concurrent_fibers[2][896] __attribute__((aligned(128)));
static u8 concurrent_stacks[2][32768] __attribute__((aligned(128)));
static u32 concurrent_phase[2];
static u32 signal_gate;
static u8 flag_fiber[896] __attribute__((aligned(128)));
static u8 flag_stack[32768] __attribute__((aligned(128)));
static u32 flag_phase;
static u32 flag_value;
static u8 exiting_fiber[896] __attribute__((aligned(128)));
static u8 exiting_stack[32768] __attribute__((aligned(128)));
static u8 joining_fiber[896] __attribute__((aligned(128)));
static u8 joining_stack[32768] __attribute__((aligned(128)));
static u8 callback_fiber[896] __attribute__((aligned(128)));
static u8 callback_stack[32768] __attribute__((aligned(128)));
static u32 exit_phase, join_phase, callback_count;
static struct {
	u8 before_callback[48];
	u32 callback;
	u32 reserved;
	u64 argument;
	u8 tail[192];
} exiting_attributes;

static s32 wait_for_signal(u64 arg)
{
	check("RPCS3-DISPATCH/1 FAIL fiber-argument\n", (u32)arg, 0xc0ffee);
	fiber_phase = 1;
	check("RPCS3-DISPATCH/1 FAIL fiber-wait-result\n", fiber_wait_signal(), 0);
	fiber_phase = 2;
	return 17;
}

static s32 wait_for_two_signals(u64 arg)
{
	wait_for_signal(arg);
	check("RPCS3-DISPATCH/1 FAIL second-wait-result\n", fiber_wait_signal(), 0);
	fiber_phase = 3;
	return 17;
}

static s32 wait_concurrently(u64 index)
{
	check("RPCS3-DISPATCH/1 FAIL fiber-self-before-wait\n", fiber_self() == concurrent_fibers[index], 1);
	u32 owner = 0;
	check("RPCS3-DISPATCH/1 FAIL fiber-get-scheduler-status\n", fiber_get_scheduler(fiber_self(), &owner), 0);
	check("RPCS3-DISPATCH/1 FAIL fiber-get-scheduler-owner\n", owner, (u32)(uintptr_t)running_scheduler);
	concurrent_phase[index] = 1;
	check("RPCS3-DISPATCH/1 FAIL concurrent-wait-status\n", fiber_wait_signal(), 0);
	check("RPCS3-DISPATCH/1 FAIL fiber-self-after-wait\n", fiber_self() == concurrent_fibers[index], 1);
	concurrent_phase[index] = 2;
	return 19;
}

static void signal_from_thread(void* fiber)
{
	while (!__atomic_load_n(&signal_gate, __ATOMIC_ACQUIRE))
		sysUsleep(1000);
	fixture_thread_exit((u32)fiber_signal(fiber, NULL));
}

static s32 wait_for_flag(u64 arg)
{
	check("RPCS3-DISPATCH/1 FAIL flag-fiber-argument\n", (u32)arg, 0xa11);
	check("RPCS3-DISPATCH/1 FAIL flag-already-clear\n", fiber_wait_flag(&flag_value, false), 0);
	flag_phase = 1;
	check("RPCS3-DISPATCH/1 FAIL flag-wait-result\n", fiber_wait_flag(&flag_value, true), 0);
	flag_phase = 2;
	check("RPCS3-DISPATCH/1 FAIL fiber-yield-result\n", fiber_yield(), 0);
	check("RPCS3-DISPATCH/1 FAIL flag-already-set\n", fiber_wait_flag(&flag_value, true), 0);
	flag_phase = 3;
	return 23;
}

static void on_fiber_exit(u64 arg, s32 status)
{
	check("RPCS3-DISPATCH/1 FAIL exit-callback-argument\n", (u32)arg, 0xf1be);
	check("RPCS3-DISPATCH/1 FAIL exit-callback-status\n", status, (u32)-17);
	++callback_count;
}

static s32 wait_then_exit(u64 arg)
{
	if (!arg)
	{
		exit_phase = 1;
		check("RPCS3-DISPATCH/1 FAIL exit-fiber-wait\n", fiber_wait_signal(), 0);
		exit_phase = 2;
	}
	fiber_exit(-17);
	write_line("RPCS3-DISPATCH/1 FAIL exit-returned-to-fiber\n");
	finish(1);
}

static s32 join_before_exit(u64 arg)
{
	(void)arg;
	s32 status = 0;
	join_phase = 1;
	check("RPCS3-DISPATCH/1 FAIL blocking-join\n", fiber_join(exiting_fiber, &status), 0);
	check("RPCS3-DISPATCH/1 FAIL blocking-join-status\n", status, (u32)-17);
	join_phase = 2;
	return 31;
}

static u32 start_order;

static s32 record_start(u64 arg)
{
	if (arg == 3)
	{
		u32 workers = 0;
		check("RPCS3-DISPATCH/1 FAIL scheduler-reentry-from-fiber\n", fiber_run(running_scheduler), 0x80760009);
		check("RPCS3-DISPATCH/1 FAIL signal-with-active-worker\n", fiber_signal(exiting_fiber, &workers), 0);
		check("RPCS3-DISPATCH/1 FAIL active-worker-count\n", workers, 1);
	}
	start_order = (start_order << 4) | (u32)arg;
	return (s32)arg;
}

void fixture_main(void)
{
	check("RPCS3-DISPATCH/1 FAIL load-libfiber\n", sysModuleLoad(SYSMODULE_FIBER), 0);

	u64 tls;
	__asm__("mr %0, 13" : "=r"(tls));
	check("RPCS3-DISPATCH/1 FAIL fiber-tls-disable\n", fiber_initialize(tls - 1) == -1, 1);
	check("RPCS3-DISPATCH/1 FAIL fiber-wait-no-init\n", fiber_wait_signal(), 0x80760020);
	check("RPCS3-DISPATCH/1 FAIL scheduler-no-init\n", fiber_scheduler_init(running_scheduler, NULL), 0x80760020);
	check("RPCS3-DISPATCH/1 FAIL run-scheduler-no-init\n", fiber_run(running_scheduler), 0x80760020);
	const u64 slot = (u32)(uintptr_t)fiber_tls;
	check("RPCS3-DISPATCH/1 FAIL fiber-tls-offset\n", fiber_initialize(slot) == (s64)(slot - tls), 1);
	check("RPCS3-DISPATCH/1 FAIL fiber-self-from-thread\n", fiber_self() == NULL, 1);
	check("RPCS3-DISPATCH/1 FAIL fiber-wait-from-thread\n", fiber_wait_signal(), 0x80760009);
	check("RPCS3-DISPATCH/1 FAIL yield-from-thread\n", fiber_yield(), 0x80760009);
	check("RPCS3-DISPATCH/1 FAIL flag-wait-from-thread\n", fiber_wait_flag(&flag_value, true), 0x80760009);
	check("RPCS3-DISPATCH/1 FAIL exit-from-thread\n", fiber_exit(0), 0x80760009);
	check("RPCS3-DISPATCH/1 FAIL null-scheduler\n", fiber_check_flags(NULL), 0x80760011);
	check("RPCS3-DISPATCH/1 FAIL unaligned-scheduler\n", fiber_check_flags((u8*)&scheduler + 1), 0x80760010);
	check("RPCS3-DISPATCH/1 FAIL uninitialized-scheduler\n", fiber_check_flags(&scheduler), 0x8076000f);
	scheduler.state = 1;
	check("RPCS3-DISPATCH/1 FAIL empty-flag-queue\n", fiber_check_flags(&scheduler), 0);
	waiter.flag = (u32)(uintptr_t)&flag;
	scheduler.flag_waiters = (u32)(uintptr_t)&waiter;
	check("RPCS3-DISPATCH/1 FAIL pending-flag-queue\n", fiber_check_flags(&scheduler), 0);
	check("RPCS3-DISPATCH/1 FAIL pending-waiter-retained\n", scheduler.flag_waiters, (u32)(uintptr_t)&waiter);

	check("RPCS3-DISPATCH/1 FAIL initialize-null-scheduler\n", fiber_scheduler_init(NULL, NULL), 0x80760011);
	check("RPCS3-DISPATCH/1 FAIL initialize-unaligned-attributes\n",
		fiber_scheduler_init(running_scheduler, (u8*)&scheduler_options + 1), 0x80760010);
	check("RPCS3-DISPATCH/1 FAIL initialize-invalid-attributes\n", fiber_scheduler_init(running_scheduler, &scheduler_options), 0x80760002);
	check("RPCS3-DISPATCH/1 FAIL init-running-scheduler\n", fiber_scheduler_init(running_scheduler, NULL), 0);
	u8 runnable = 0xa5;
	check("RPCS3-DISPATCH/1 FAIL empty-scheduler-status\n", fiber_has_runnable(running_scheduler, &runnable), 0);
	check("RPCS3-DISPATCH/1 FAIL empty-scheduler-runnable\n", runnable, 0);
	check("RPCS3-DISPATCH/1 FAIL signal-uninitialized-fiber\n", fiber_signal(waiting_fiber, NULL), 0x8076000f);
	const u64* callback = (const u64*)(uintptr_t)wait_for_signal;
	const u32 entry[] = {(u32)callback[0], (u32)callback[1]};
	check("RPCS3-DISPATCH/1 FAIL create-waiting-fiber\n", fiber_create(running_scheduler, waiting_fiber, entry, 0xc0ffee, 1, fiber_stack, sizeof(fiber_stack), NULL), 0);
	check("RPCS3-DISPATCH/1 FAIL ready-scheduler-status\n", fiber_has_runnable(running_scheduler, &runnable), 0);
	check("RPCS3-DISPATCH/1 FAIL ready-scheduler-runnable\n", runnable, 1);
	check("RPCS3-DISPATCH/1 FAIL run-until-wait\n", fiber_run(running_scheduler), 0);
	check("RPCS3-DISPATCH/1 FAIL finalize-with-waiting-fiber\n", fiber_scheduler_finish(running_scheduler), 0x8076000a);
	check("RPCS3-DISPATCH/1 FAIL fiber-did-not-wait\n", fiber_phase, 1);
	check("RPCS3-DISPATCH/1 FAIL waiting-scheduler-status\n", fiber_has_runnable(running_scheduler, &runnable), 0);
	check("RPCS3-DISPATCH/1 FAIL waiting-scheduler-runnable\n", runnable, 0);
	u32 workers = 0xffffffff;
	check("RPCS3-DISPATCH/1 FAIL signal-waiting-fiber\n", fiber_signal(waiting_fiber, &workers), 0);
	check("RPCS3-DISPATCH/1 FAIL signal-worker-count\n", workers, 0);
	check("RPCS3-DISPATCH/1 FAIL signal-ready-fiber\n", fiber_signal(waiting_fiber, NULL), 0);
	check("RPCS3-DISPATCH/1 FAIL run-after-signal\n", fiber_run(running_scheduler), 0);
	check("RPCS3-DISPATCH/1 FAIL fiber-did-not-resume\n", fiber_phase, 2);
	s32 status = 0;
	check("RPCS3-DISPATCH/1 FAIL join-waiting-fiber\n", fiber_join(waiting_fiber, &status), 0);
	check("RPCS3-DISPATCH/1 FAIL waiting-fiber-status\n", status, 17);

	fiber_phase = 0;
	const u64* presignaled_callback = (const u64*)(uintptr_t)wait_for_two_signals;
	const u32 presignaled_entry[] = {(u32)presignaled_callback[0], (u32)presignaled_callback[1]};
	check("RPCS3-DISPATCH/1 FAIL create-presignaled-fiber\n", fiber_create(running_scheduler, presignaled_fiber, presignaled_entry, 0xc0ffee, 1, presignaled_stack, sizeof(presignaled_stack), NULL), 0);
	check("RPCS3-DISPATCH/1 FAIL signal-before-wait\n", fiber_signal(presignaled_fiber, NULL), 0);
	check("RPCS3-DISPATCH/1 FAIL run-presignaled-fiber\n", fiber_run(running_scheduler), 0);
	check("RPCS3-DISPATCH/1 FAIL presignal-not-consumed-once\n", fiber_phase, 2);
	check("RPCS3-DISPATCH/1 FAIL signal-second-wait\n", fiber_signal(presignaled_fiber, NULL), 0);
	check("RPCS3-DISPATCH/1 FAIL run-after-second-signal\n", fiber_run(running_scheduler), 0);
	check("RPCS3-DISPATCH/1 FAIL second-wait-did-not-resume\n", fiber_phase, 3);
	check("RPCS3-DISPATCH/1 FAIL join-presignaled-fiber\n", fiber_join(presignaled_fiber, &status), 0);
	check("RPCS3-DISPATCH/1 FAIL presignaled-fiber-status\n", status, 17);

	const u64* concurrent_callback = (const u64*)(uintptr_t)wait_concurrently;
	const u32 concurrent_entry[] = {(u32)concurrent_callback[0], (u32)concurrent_callback[1]};
	for (u32 i = 0; i < 2; ++i)
		check("RPCS3-DISPATCH/1 FAIL create-concurrent-fiber\n",
			fiber_create(running_scheduler, concurrent_fibers[i], concurrent_entry, i, 1, concurrent_stacks[i], sizeof(concurrent_stacks[i]), NULL), 0);
	check("RPCS3-DISPATCH/1 FAIL run-concurrent-waiters\n", fiber_run(running_scheduler), 0);
	check("RPCS3-DISPATCH/1 FAIL concurrent-fibers-did-not-wait\n", concurrent_phase[0] == 1 && concurrent_phase[1] == 1, 1);

	const u64* sender_callback = (const u64*)(uintptr_t)signal_from_thread;
	const u32 sender_entry[] = {(u32)sender_callback[0], (u32)sender_callback[1]};
	sys_ppu_thread_t senders[2];
	for (u32 i = 0; i < 2; ++i)
		check("RPCS3-DISPATCH/1 FAIL start-sender\n",
			fixture_thread_create(&senders[i], sender_entry, concurrent_fibers[i], 1000, 0x4000, THREAD_JOINABLE, "fiber signal"), 0);
	__atomic_store_n(&signal_gate, 1, __ATOMIC_RELEASE);
	for (u32 i = 0; i < 2; ++i)
	{
		u64 result;
		check("RPCS3-DISPATCH/1 FAIL join-sender\n", sysThreadJoin(senders[i], &result), 0);
		check("RPCS3-DISPATCH/1 FAIL sender-result\n", (u32)result, 0);
	}
	check("RPCS3-DISPATCH/1 FAIL run-concurrent-signals\n", fiber_run(running_scheduler), 0);
	check("RPCS3-DISPATCH/1 FAIL concurrent-fiber-lost\n", concurrent_phase[0] == 2 && concurrent_phase[1] == 2, 1);
	for (u32 i = 0; i < 2; ++i)
	{
		check("RPCS3-DISPATCH/1 FAIL join-concurrent-fiber\n", fiber_join(concurrent_fibers[i], &status), 0);
		check("RPCS3-DISPATCH/1 FAIL concurrent-fiber-status\n", status, 19);
	}

	const u64* flag_callback = (const u64*)(uintptr_t)wait_for_flag;
	const u32 flag_entry[] = {(u32)flag_callback[0], (u32)flag_callback[1]};
	check("RPCS3-DISPATCH/1 FAIL create-flag-fiber\n", fiber_create(running_scheduler, flag_fiber, flag_entry, 0xa11, 1, flag_stack, sizeof(flag_stack), NULL), 0);
	check("RPCS3-DISPATCH/1 FAIL run-until-flag\n", fiber_run(running_scheduler), 0);
	check("RPCS3-DISPATCH/1 FAIL flag-fiber-did-not-wait\n", flag_phase, 1);
	flag_value = 1;
	check("RPCS3-DISPATCH/1 FAIL poll-flag-waiters\n", fiber_check_flags(running_scheduler), 0);
	check("RPCS3-DISPATCH/1 FAIL resume-flag-fiber\n", fiber_run(running_scheduler), 0);
	check("RPCS3-DISPATCH/1 FAIL flag-fiber-did-not-resume\n", flag_phase, 3);
	check("RPCS3-DISPATCH/1 FAIL join-flag-fiber\n", fiber_join(flag_fiber, &status), 0);
	check("RPCS3-DISPATCH/1 FAIL flag-fiber-status\n", status, 23);

	const u64* on_exit = (const u64*)(uintptr_t)on_fiber_exit;
	const u32 exit_callback_entry[] = {(u32)on_exit[0], (u32)on_exit[1]};
	const u64* exit_callback = (const u64*)(uintptr_t)wait_then_exit;
	const u32 exit_entry[] = {(u32)exit_callback[0], (u32)exit_callback[1]};
	const u64* join_callback = (const u64*)(uintptr_t)join_before_exit;
	const u32 join_entry[] = {(u32)join_callback[0], (u32)join_callback[1]};
	check("RPCS3-DISPATCH/1 FAIL create-exiting-fiber\n", fiber_create(running_scheduler, exiting_fiber, exit_entry, 0, 1, exiting_stack, sizeof(exiting_stack), NULL), 0);
	check("RPCS3-DISPATCH/1 FAIL create-joining-fiber\n", fiber_create(running_scheduler, joining_fiber, join_entry, 0, 1, joining_stack, sizeof(joining_stack), NULL), 0);
	check("RPCS3-DISPATCH/1 FAIL run-until-join\n", fiber_run(running_scheduler), 0);
	check("RPCS3-DISPATCH/1 FAIL exit-and-join-did-not-wait\n", exit_phase == 1 && join_phase == 1, 1);
	check("RPCS3-DISPATCH/1 FAIL signal-exiting-fiber\n", fiber_signal(exiting_fiber, NULL), 0);
	check("RPCS3-DISPATCH/1 FAIL run-exit-and-join\n", fiber_run(running_scheduler), 0);
	check("RPCS3-DISPATCH/1 FAIL join-did-not-resume\n", exit_phase == 2 && join_phase == 2, 1);
	check("RPCS3-DISPATCH/1 FAIL collect-joining-fiber\n", fiber_join(joining_fiber, &status), 0);
	check("RPCS3-DISPATCH/1 FAIL joining-fiber-status\n", status, 31);
	check("RPCS3-DISPATCH/1 FAIL collected-fiber-rejoined\n", fiber_join(joining_fiber, &status), 0x8076000f);
	check("RPCS3-DISPATCH/1 FAIL blocking-target-rejoined\n", fiber_join(exiting_fiber, &status), 0x8076000f);
	check("RPCS3-DISPATCH/1 FAIL finalize-join-scheduler\n", fiber_scheduler_finish(running_scheduler), 0);
	check("RPCS3-DISPATCH/1 FAIL run-inactive-scheduler\n", fiber_run(running_scheduler), 0x8076000f);
	check("RPCS3-DISPATCH/1 FAIL finalize-inactive-scheduler\n", fiber_scheduler_finish(running_scheduler), 0x8076000f);

	// An on-exit callback makes the target detached in libfiber.
	scheduler_options.magic = 0x44007515864e5f4cull;
	check("RPCS3-DISPATCH/1 FAIL init-callback-scheduler\n", fiber_scheduler_init(running_scheduler, &scheduler_options), 0);
	check("RPCS3-DISPATCH/1 FAIL init-exit-attributes\n", fiber_attribute_init(&exiting_attributes, 0x460000), 0);
	exiting_attributes.callback = (u32)(uintptr_t)exit_callback_entry;
	exiting_attributes.argument = 0xf1be;
	check("RPCS3-DISPATCH/1 FAIL create-callback-fiber\n", fiber_create(running_scheduler, callback_fiber, exit_entry, 1, 1, callback_stack, sizeof(callback_stack), &exiting_attributes), 0);
	check("RPCS3-DISPATCH/1 FAIL join-detached-fiber\n", fiber_join(callback_fiber, &status), 0x80760002);
	check("RPCS3-DISPATCH/1 FAIL run-callback-fiber\n", fiber_run(running_scheduler), 0);
	check("RPCS3-DISPATCH/1 FAIL exit-callback-count\n", callback_count, 1);
	check("RPCS3-DISPATCH/1 FAIL finalize-running-scheduler\n", fiber_scheduler_finish(running_scheduler), 0);

	check("RPCS3-DISPATCH/1 FAIL initialize-ready-order\n", fiber_scheduler_init(running_scheduler, NULL), 0);
	const u64* record_descriptor = (const u64*)(uintptr_t)record_start;
	const u32 record_entry[] = {(u32)record_descriptor[0], (u32)record_descriptor[1]};
	check("RPCS3-DISPATCH/1 FAIL create-first-ready-fiber\n",
		fiber_create(running_scheduler, exiting_fiber, record_entry, 1, 2, exiting_stack, sizeof(exiting_stack), NULL), 0);
	for (unsigned i = 0; i < 16; i += 4)
		check("RPCS3-DISPATCH/1 FAIL initialize-stack-guard\n",
			exiting_stack[i] == 0xde && exiting_stack[i + 1] == 0xad &&
			exiting_stack[i + 2] == 0xbe && exiting_stack[i + 3] == 0xaf, 1);
	check("RPCS3-DISPATCH/1 FAIL create-second-ready-fiber\n",
		fiber_create(running_scheduler, joining_fiber, record_entry, 2, 2, joining_stack, sizeof(joining_stack), NULL), 0);
	check("RPCS3-DISPATCH/1 FAIL create-higher-priority-fiber\n",
		fiber_create(running_scheduler, callback_fiber, record_entry, 3, 0, callback_stack, sizeof(callback_stack), NULL), 0);
	check("RPCS3-DISPATCH/1 FAIL run-ready-order\n", fiber_run(running_scheduler), 0);
	check("RPCS3-DISPATCH/1 FAIL priority-and-fifo-order\n", start_order, 0x312);
	s32 ready_status = 0;
	check("RPCS3-DISPATCH/1 FAIL collect-first-ready\n", fiber_join(exiting_fiber, &ready_status), 0);
	check("RPCS3-DISPATCH/1 FAIL status-first-ready\n", ready_status, 1);
	check("RPCS3-DISPATCH/1 FAIL collect-second-ready\n", fiber_join(joining_fiber, &ready_status), 0);
	check("RPCS3-DISPATCH/1 FAIL status-second-ready\n", ready_status, 2);
	check("RPCS3-DISPATCH/1 FAIL collect-higher-priority\n", fiber_join(callback_fiber, &ready_status), 0);
	check("RPCS3-DISPATCH/1 FAIL status-higher-priority\n", ready_status, 3);
	check("RPCS3-DISPATCH/1 FAIL finalize-ready-order\n", fiber_scheduler_finish(running_scheduler), 0);

	check("RPCS3-DISPATCH/1 FAIL unload-libfiber\n", sysModuleUnload(SYSMODULE_FIBER), 0);
	check("RPCS3-DISPATCH/1 FAIL reload-libfiber\n", sysModuleLoad(SYSMODULE_FIBER), 0);
	check("RPCS3-DISPATCH/1 FAIL initialize-reloaded-libfiber\n", fiber_initialize(slot) == (s64)(slot - tls), 1);
	check("RPCS3-DISPATCH/1 FAIL initialize-reloaded-scheduler\n", fiber_scheduler_init(running_scheduler, NULL), 0);
	check("RPCS3-DISPATCH/1 FAIL run-reloaded-scheduler\n", fiber_run(running_scheduler), 0);
	check("RPCS3-DISPATCH/1 FAIL finalize-reloaded-scheduler\n", fiber_scheduler_finish(running_scheduler), 0);

	write_line("RPCS3-DISPATCH/1 PASS fiber-scheduler\n");
	finish(0);
}
