#include "ps3-dispatch-fixture.h"

typedef unsigned char byte_vector __attribute__((vector_size(16)));

static volatile unsigned char destination[256] __attribute__((aligned(128)));
static volatile unsigned char scalar_destination[8192] __attribute__((aligned(4096)));

void fixture_main(void)
{
	const byte_vector forward = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
	const byte_vector reverse = {31, 30, 29, 28, 27, 26, 25, 24, 23, 22, 21, 20, 19, 18, 17, 16};
	for (unsigned i = 0; i < sizeof(destination); ++i)
		destination[i] = 0xff;

	__asm__ volatile("stvx %1, 0, %0" :: "r"(destination + 112), "v"(forward) : "memory");
	__asm__ volatile("stvx %1, 0, %0" :: "r"(destination + 128), "v"(reverse) : "memory");

	for (unsigned i = 0; i < sizeof(destination); ++i)
	{
		const unsigned expected = i < 112 || i >= 144 ? 0xff : (i < 128 ? i - 112 : 159 - i);
		check("RPCS3-DISPATCH/1 FAIL ppu-vector-store\n", destination[i], expected);
	}

	__asm__ volatile("dcbz 0, %0" :: "r"(destination + 125) : "memory");
	for (unsigned i = 0; i < sizeof(destination); ++i)
	{
		const unsigned expected = i < 128 ? 0 : (i < 144 ? 159 - i : 0xff);
		check("RPCS3-DISPATCH/1 FAIL ppu-cache-line-zero\n", destination[i], expected);
	}

	const unsigned long long word = 0x0102030405060708ull;
	const unsigned offsets[] = {16, 124, 4092};
	for (unsigned i = 0; i < sizeof(offsets) / sizeof(offsets[0]); ++i)
	{
		volatile unsigned char* address = scalar_destination + offsets[i];
		address[-1] = 0xff;
		address[8] = 0xff;
		__asm__ volatile("std %1, 0(%0)" :: "b"(address), "r"(word) : "memory");
		for (unsigned byte = 0; byte < 8; ++byte)
			check("RPCS3-DISPATCH/1 FAIL ppu-scalar-store\n", address[byte], byte + 1);
		check("RPCS3-DISPATCH/1 FAIL ppu-scalar-store guard\n", address[-1], 0xff);
		check("RPCS3-DISPATCH/1 FAIL ppu-scalar-store guard\n", address[8], 0xff);
	}

	write_line("RPCS3-DISPATCH/1 PASS ppu-vector-store\n");
	finish(0);
}
