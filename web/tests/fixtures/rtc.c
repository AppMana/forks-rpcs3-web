#include "ps3-dispatch-fixture.h"

struct rtc_date
{
	u16 year, month, day, hour, minute, second;
	u32 microseconds;
};

extern s32 rtc_current_local(struct rtc_date *date);
extern s32 rtc_current(struct rtc_date *date, s32 timezone);
extern s32 rtc_current_tick(u64 *tick);
extern s32 rtc_from_unix(struct rtc_date *date, u64 seconds);
extern s32 rtc_day_of_week(s32 year, s32 month, s32 day);
extern s32 rtc_get_tick(const struct rtc_date *date, u64 *tick);
extern s32 rtc_to_unix(const struct rtc_date *date, u64 *seconds);

__asm__(
	".pushsection .rodata.sceResident,\"a\"\nrtc_name: .asciz \"cellRtc\"\n.popsection\n"
	".pushsection .rodata.sceFNID,\"a\"\n.balign 4\nrtc_ids:\n.popsection\n"
	".pushsection .data.sceFStub,\"aw\"\n.balign 4\nrtc_slots:\n.popsection\n"
	".pushsection .lib.stub,\"aw\"\n.byte 44, 0\n.short 1, 0, 7, 0, 0\n"
	".long 0, rtc_name, rtc_ids, rtc_slots, 0, 0, 0, 0\n.popsection\n"
);

#define RTC_IMPORT(name, nid) \
	__asm__(".pushsection .rodata.sceFNID,\"a\"\n.long " #nid "\n.popsection\n" \
		".pushsection .data.sceFStub,\"aw\"\n.Lslot_" #name ": .long .L" #name "\n.popsection\n" \
		".pushsection .opd,\"aw\"\n.balign 8\n.globl " #name "\n" #name ": .quad .L" #name ", .TOC.@tocbase, 0\n.popsection\n" \
		".pushsection .text,\"ax\"\n.L" #name ":\n" \
		"lis 12, .Lslot_" #name "@ha\nlwz 12, .Lslot_" #name "@l(12)\n" \
		"std 2, 40(1)\nlwz 0, 0(12)\nlwz 2, 4(12)\nmtctr 0\nbctr\n.popsection\n");

RTC_IMPORT(rtc_current_local, 751738101)
RTC_IMPORT(rtc_current, 852050383)
RTC_IMPORT(rtc_current_tick, 2645541081)
RTC_IMPORT(rtc_from_unix, 3142857097)
RTC_IMPORT(rtc_day_of_week, 3268988821)
RTC_IMPORT(rtc_get_tick, 3351099371)
RTC_IMPORT(rtc_to_unix, 3415263073)

void fixture_main(void)
{
	const u64 epoch_tick = 62135596800000000ull;
	const u64 leap_day_seconds = 951782400;
	struct rtc_date date = {0};
	u64 tick = 0, seconds = 0;
	check("RPCS3-DISPATCH/1 FAIL rtc-from-unix\n", rtc_from_unix(&date, leap_day_seconds), 0);
	check("RPCS3-DISPATCH/1 FAIL rtc-leap-day\n", date.year == 2000 && date.month == 2 && date.day == 29, 1);
	check("RPCS3-DISPATCH/1 FAIL rtc-weekday\n", rtc_day_of_week(date.year, date.month, date.day), 2);
	check("RPCS3-DISPATCH/1 FAIL rtc-to-unix\n", rtc_to_unix(&date, &seconds), 0);
	check("RPCS3-DISPATCH/1 FAIL rtc-roundtrip\n", seconds == leap_day_seconds, 1);
	check("RPCS3-DISPATCH/1 FAIL rtc-get-tick\n", rtc_get_tick(&date, &tick), 0);
	check("RPCS3-DISPATCH/1 FAIL rtc-converted-tick\n", tick == epoch_tick + leap_day_seconds * 1000000, 1);
	check("RPCS3-DISPATCH/1 FAIL rtc-current-tick\n", rtc_current_tick(&tick), 0);
	check("RPCS3-DISPATCH/1 FAIL rtc-current-epoch\n", tick > epoch_tick, 1);
	check("RPCS3-DISPATCH/1 FAIL rtc-current-clock\n", rtc_current(&date, 0), 0);
	check("RPCS3-DISPATCH/1 FAIL rtc-current-date\n", date.year >= 1970 && date.month >= 1 && date.month <= 12, 1);
	check("RPCS3-DISPATCH/1 FAIL rtc-local-clock\n", rtc_current_local(&date), 0);
	check("RPCS3-DISPATCH/1 FAIL rtc-local-date\n", date.year >= 1970 && date.month >= 1 && date.month <= 12, 1);
	write_line("RPCS3-DISPATCH/1 PASS rtc\n");
	finish(0);
}
