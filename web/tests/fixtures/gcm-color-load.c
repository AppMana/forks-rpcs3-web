#include <rsx/rsx.h>
#include <stdint.h>
#include <sys/systime.h>
#include "ps3-dispatch-fixture.h"

enum { io_size = 1 << 20, width = 64, height = 64, pitch = width * 4 };
static unsigned char io_buffer[2 * io_size - 1];

void fixture_main(void)
{
	gcmContextData* context = 0;
	const uintptr_t io_address = ((uintptr_t)io_buffer + io_size - 1) & ~(uintptr_t)(io_size - 1);
	check("RPCS3-DISPATCH/1 FAIL gcm-init\n", gcmInitBody(&context, 0x10000, io_size, (void*)io_address), 0);
	gcmConfiguration configuration = {0};
	gcmGetConfiguration(&configuration);
	check("RPCS3-DISPATCH/1 FAIL gcm-config\n", configuration.localAddress != 0, 1);
	volatile uint32_t* pixels = configuration.localAddress;
	for (unsigned i = 0; i < width * height; i++)
		pixels[i] = 0xff183457;

	gcmSurface surface = {
		.type = GCM_SURFACE_TYPE_LINEAR,
		.antiAlias = GCM_SURFACE_CENTER_1,
		.colorFormat = GCM_SURFACE_A8R8G8B8,
		.colorTarget = GCM_SURFACE_TARGET_0,
		.colorLocation = {GCM_LOCATION_RSX},
		.colorPitch = {pitch, 64, 64, 64},
		.depthFormat = GCM_SURFACE_ZETA_Z16,
		.depthLocation = GCM_LOCATION_RSX,
		.depthOffset = width * height * 4,
		.depthPitch = width * 2,
		.width = width,
		.height = height,
	};
	rsxSetSurface(context, &surface);
	rsxSetScissor(context, 0, 0, width, height);
	// Updating red alone must preserve the guest's initial green and blue.
	rsxSetClearColor(context, 0xff810000);
	rsxClearSurface(context, GCM_CLEAR_R);

	check("RPCS3-DISPATCH/1 FAIL gcm-display-buffer\n", gcmSetDisplayBuffer(0, 0, pitch, width, height), 0);
	// Present the same target after a checkpoint. The guest backing still
	// has the original red channel because only the GPU performed the clear.
	for (;;)
	{
		gcmResetFlipStatus();
		check("RPCS3-DISPATCH/1 FAIL gcm-flip\n", gcmSetFlip(context, 0), 0);
		rsxFlushBuffer(context);
		while (gcmGetFlipStatus() != 0)
			sysUsleep(1000);
	}
}
