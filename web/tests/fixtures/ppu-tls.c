#include <stdint.h>

#include "ps3-dispatch-fixture.h"

// The fixture loader initializes TLS before entry. Clear the current thread
// pointer immediately before the SDK import to exercise its R13 return value.
extern void initialize_tls(u64 thread, u32 image, u32 image_size, u32 memory_size);

__asm__(
	".pushsection .rodata.sceResident,\"a\"\n"
	"tls_library_name: .asciz \"sysPrxForUser\"\n"
	".popsection\n"
	".pushsection .rodata.sceFNID,\"a\"\n"
	".balign 4\n"
	"tls_import_id: .long 1950777506\n"
	".popsection\n"
	".pushsection .data.sceFStub,\"aw\"\n"
	".balign 4\n"
	"tls_import_slot: .long .Linitialize_tls\n"
	".popsection\n"
	".pushsection .lib.stub,\"aw\"\n"
	".byte 44, 0\n"
	".short 1, 0, 1, 0, 0\n"
	".long 0, tls_library_name, tls_import_id, tls_import_slot, 0, 0, 0, 0\n"
	".popsection\n"
	".pushsection .opd,\"aw\"\n"
	".balign 8\n"
	".globl initialize_tls\n"
	"initialize_tls: .quad .initialize_tls, .TOC.@tocbase, 0\n"
	".popsection\n"
	".pushsection .text,\"ax\"\n"
	".globl .initialize_tls\n"
	".initialize_tls:\n"
	"mflr 0\n"
	"std 0, 16(1)\n"
	"stdu 1, -112(1)\n"
	"li 13, 0\n"
	"bl .Linitialize_tls\n"
	"ld 2, 40(1)\n"
	"addi 1, 1, 112\n"
	"ld 0, 16(1)\n"
	"mtlr 0\n"
	"blr\n"
	".Linitialize_tls:\n"
	"lis 12, tls_import_slot@ha\n"
	"lwz 12, tls_import_slot@l(12)\n"
	"std 2, 40(1)\n"
	"lwz 0, 0(12)\n"
	"lwz 2, 4(12)\n"
	"mtctr 0\n"
	"bctr\n"
	".popsection\n");

static const u32 initial_data[] = {0x12345678, 0x9abcdef0};

void fixture_main(void)
{
	initialize_tls(0, (u32)(uintptr_t)initial_data, sizeof(initial_data), 16);

	u64 thread_pointer;
	__asm__ volatile("mr %0,13" : "=r"(thread_pointer));
	check("RPCS3-DISPATCH/1 FAIL tls-thread-pointer\n", thread_pointer >= 0x7030, 1);

	const volatile u32* tls = (const u32*)(uintptr_t)(thread_pointer - 0x7000);
	check("RPCS3-DISPATCH/1 FAIL tls-image-first\n", tls[0], initial_data[0]);
	check("RPCS3-DISPATCH/1 FAIL tls-image-second\n", tls[1], initial_data[1]);
	check("RPCS3-DISPATCH/1 FAIL tls-zero-fill\n", tls[2] | tls[3], 0);
	write_line("RPCS3-DISPATCH/1 PASS ppu-tls\n");
	finish(0);
}
