#include "ps3-dispatch-fixture.h"

extern s32 clear_event_flag(void *flag, u16 bits);
extern s32 set_taskset_size(void *attribute, u32 size);
extern s32 add_workload(void *spurs, u32 *id, const void *policy, u32 size,
	u64 data, const u8 *priority, u32 min_contention, u32 max_contention);

__asm__(
	".pushsection .rodata.sceResident,\"a\"\n"
	"spurs_library_name: .asciz \"cellSpurs\"\n.popsection\n"
	".pushsection .rodata.sceFNID,\"a\"\n.balign 4\nspurs_import_ids:\n.popsection\n"
	".pushsection .data.sceFStub,\"aw\"\n.balign 4\nspurs_import_slots:\n.popsection\n"
	".pushsection .lib.stub,\"aw\"\n"
	".byte 44, 0\n.short 1, 0, 3, 0, 0\n"
	".long 0, spurs_library_name, spurs_import_ids, spurs_import_slots, 0, 0, 0, 0\n.popsection\n"
);

#define SPURS_IMPORT(name, nid) \
	__asm__(".pushsection .rodata.sceFNID,\"a\"\n.long " #nid "\n.popsection\n" \
		".pushsection .data.sceFStub,\"aw\"\n.Lslot_" #name ": .long .L" #name "\n.popsection\n" \
		".pushsection .opd,\"aw\"\n.balign 8\n.globl " #name "\n" #name ": .quad .L" #name ", .TOC.@tocbase, 0\n.popsection\n" \
		".pushsection .text,\"ax\"\n.L" #name ":\n" \
		"lis 12, .Lslot_" #name "@ha\nlwz 12, .Lslot_" #name "@l(12)\n" \
		"std 2, 40(1)\nlwz 0, 0(12)\nlwz 2, 4(12)\nmtctr 0\nbctr\n.popsection\n")

SPURS_IMPORT(clear_event_flag, 1254603492);
SPURS_IMPORT(set_taskset_size, 2400333560);
SPURS_IMPORT(add_workload, 0x69726aa2);

static _Alignas(128) u16 event_flag[64] = {0xf305, 0x2345, 0x6789, 0x0101};
static _Alignas(8) u32 taskset_attribute[128];
static _Alignas(128) volatile u8 spurs[8192] = {
	[0x10] = 1,  // Ready count for workload 16.
	[0x20] = 5,  // Current contention for workload 0.
	[0x74] = 0x40, // SPURS2 supports IDs 0–31.
	[0xb0] = 0xff, [0xb1] = 0xff, // The lower bank is occupied.
};
static _Alignas(16) const u8 policy[16] = {0};

void fixture_main(void)
{
	const u32 invalid = 0x80410902;
	const u32 align = 0x80410910;
	const u32 null_pointer = 0x80410911;
	check("RPCS3-DISPATCH/1 FAIL clear-null\n", clear_event_flag(0, 1), null_pointer);
	check("RPCS3-DISPATCH/1 FAIL clear-align\n", clear_event_flag(event_flag + 1, 1), align);
	check("RPCS3-DISPATCH/1 FAIL clear\n", clear_event_flag(event_flag, 0xd006), 0);
	check("RPCS3-DISPATCH/1 FAIL event-bits\n", event_flag[0], 0x2301);
	check("RPCS3-DISPATCH/1 FAIL pending-receive\n", event_flag[1], 0x2345);
	check("RPCS3-DISPATCH/1 FAIL wait-mask\n", event_flag[2], 0x6789);
	check("RPCS3-DISPATCH/1 FAIL wait-mode\n", event_flag[3], 0x0101);
	check("RPCS3-DISPATCH/1 FAIL taskset-null\n", set_taskset_size(0, 6400), null_pointer);
	check("RPCS3-DISPATCH/1 FAIL taskset-align\n", set_taskset_size(taskset_attribute + 1, 6400), align);
	check("RPCS3-DISPATCH/1 FAIL taskset-size\n", set_taskset_size(taskset_attribute, 6400), 0);
	check("RPCS3-DISPATCH/1 FAIL taskset-size2\n", set_taskset_size(taskset_attribute, 10496), 0);
	check("RPCS3-DISPATCH/1 FAIL taskset-invalid\n", set_taskset_size(taskset_attribute, 1), invalid);
	check("RPCS3-DISPATCH/1 FAIL taskset-value\n", taskset_attribute[8], 10496);
	const u8 priority[8] = {1};
	u32 workload = 0;
	check("RPCS3-DISPATCH/1 FAIL add-upper-workload\n",
		add_workload((void *)spurs, &workload, policy, sizeof(policy), 0, priority, 1, 1), 0);
	check("RPCS3-DISPATCH/1 FAIL workload-id\n", workload, 16);
	check("RPCS3-DISPATCH/1 FAIL upper-ready-count\n", spurs[0x10], 0);
	check("RPCS3-DISPATCH/1 FAIL lower-contention\n", spurs[0x20], 5);
	write_line("RPCS3-DISPATCH/1 PASS spurs-event-flag\n");
	finish(0);
}
