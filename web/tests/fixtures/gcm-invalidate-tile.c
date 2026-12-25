#include <rsx/gcm_sys.h>
#include <stdint.h>
#include "ps3-dispatch-fixture.h"

enum { io_size = 1 << 20 };
static unsigned char io_buffer[2 * io_size - 1];

void fixture_main(void)
{
	gcmContextData* context = 0;
	const uintptr_t io_address = ((uintptr_t)io_buffer + io_size - 1) & ~(uintptr_t)(io_size - 1);
	check("RPCS3-DISPATCH/1 FAIL gcm-init\n", gcmInitBody(&context, 0x10000, io_size, (void*)io_address), 0);
	const volatile gcmTileInfo* tiles = gcmGetTileInfo();
	check("RPCS3-DISPATCH/1 FAIL gcm-tile-table\n", tiles != 0, 1);

	gcmSetTile(0, 0, 0, 0x10000, 0x200, 0, 0, 0);
	gcmSetTile(1, 0, 0x10000, 0x10000, 0x200, 0, 0, 0);
	check("RPCS3-DISPATCH/1 FAIL gcm-tile-installed\n", tiles[0].tile != 0 && tiles[1].tile != 0, 1);
	gcmSetInvalidateTile(0);
	check("RPCS3-DISPATCH/1 FAIL gcm-tile-invalidated\n", tiles[0].tile | tiles[0].limit | tiles[0].pitch | tiles[0].format, 0);
	check("RPCS3-DISPATCH/1 FAIL gcm-adjacent-tile\n", tiles[1].tile != 0, 1);
	gcmSetInvalidateTile(15);
	check("RPCS3-DISPATCH/1 FAIL gcm-invalid-tile-index\n", tiles[1].tile != 0, 1);

	write_line("RPCS3-DISPATCH/1 PASS gcm-invalidate-tile\n");
	finish(0);
}
