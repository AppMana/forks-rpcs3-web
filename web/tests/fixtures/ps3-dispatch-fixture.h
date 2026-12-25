#pragma once

#include <sys/tty.h>

// Supply the PS3 import table bounds and a compact entry descriptor when
// linking a fixture without the SDK startup object.
__asm__(
	".pushsection .lib.stub.top,\"aw\"\n"
	"fixture_stubs_begin:\n"
	".popsection\n"
	".pushsection .lib.stub.btm,\"aw\"\n"
	"fixture_stubs_end:\n"
	".popsection\n"
	".pushsection .sys_proc_prx_param,\"a\"\n"
	".long 40, 0x1b434cec, 0, 0, 0, 0\n"
	".long fixture_stubs_begin, fixture_stubs_end, 0x00010000, 0\n"
	".popsection\n"
	".pushsection .rodata,\"a\"\n"
	".balign 4\n"
	".globl fixture_entry\n"
	"fixture_entry: .long fixture_entry_code, 0\n"
	".popsection\n"
	".pushsection .text,\"ax\"\n"
	"fixture_entry_code:\n"
	"lis 11, fixture_main@ha\n"
	"addi 11, 11, fixture_main@l\n"
	"ld 2, 8(11)\n"
	"b .fixture_main\n"
	".popsection\n");

static void write_line(const char* line)
{
	u32 size = 0, written;
	while (line[size])
		++size;
	sysTtyWrite(0, line, size, &written);
}

static __attribute__((noreturn)) void finish(int status)
{
	lv2syscall1(3, status);
	for (;;) {}
}

static void check(const char* operation, s32 actual, u32 expected)
{
	if ((u32)actual != expected)
	{
		write_line(operation);
		finish(1);
	}
}
