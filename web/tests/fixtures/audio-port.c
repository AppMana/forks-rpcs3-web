#include <audio/audio.h>
#include <sys/event_queue.h>

#include "ps3-dispatch-fixture.h"

__asm__(
	".pushsection .rodata.sceResident,\"a\"\n"
	"audio_library_name: .asciz \"cellAudio\"\n"
	".popsection\n"
	".pushsection .rodata.sceFNID,\"a\"\n"
	".balign 4\n"
	"audio_import_ids:\n"
	".popsection\n"
	".pushsection .data.sceFStub,\"aw\"\n"
	".balign 4\n"
	"audio_import_slots:\n"
	".popsection\n"
	".pushsection .lib.stub,\"aw\"\n"
	".byte 44, 0\n"
	".short 1, 0, 10, 0, 0\n"
	".long 0, audio_library_name, audio_import_ids, audio_import_slots, 0, 0, 0, 0\n"
	".popsection\n");

#define AUDIO_IMPORT(name, nid) \
	__asm__(".pushsection .rodata.sceFNID,\"a\"\n.long " #nid "\n.popsection\n" \
		".pushsection .data.sceFStub,\"aw\"\n.Lslot_" #name ": .long .L" #name "\n.popsection\n" \
		".pushsection .opd,\"aw\"\n.balign 8\n.globl " #name "\n" #name ": .quad .L" #name ", .TOC.@tocbase, 0\n.popsection\n" \
		".pushsection .text,\"ax\"\n.L" #name ":\n" \
		"lis 12, .Lslot_" #name "@ha\nlwz 12, .Lslot_" #name "@l(12)\n" \
		"std 2, 40(1)\nlwz 0, 0(12)\nlwz 2, 4(12)\nmtctr 0\nbctr\n.popsection\n")

AUDIO_IMPORT(audioInit, 186027922);
AUDIO_IMPORT(audioQuit, 3394945904);
AUDIO_IMPORT(audioPortOpen, 3447440433);
AUDIO_IMPORT(audioPortClose, 1093271085);
AUDIO_IMPORT(audioPortStart, 2310940914);
AUDIO_IMPORT(audioPortStop, 1528704115);
AUDIO_IMPORT(audioGetPortConfig, 1957063408);
AUDIO_IMPORT(audioCreateNotifyEventQueue, 78582606);
AUDIO_IMPORT(audioSetNotifyEventQueue, 931007705);
AUDIO_IMPORT(audioRemoveNotifyEventQueue, 4281739005);

void fixture_main(void)
{
	audioPortParam params = {AUDIO_PORT_2CH, AUDIO_BLOCK_8, 0, 0};
	audioPortConfig config;
	u32 port = 0;
	sys_event_queue_t queue = 0;
	sys_ipc_key_t key = 0;
	const char* failure = "RPCS3-DISPATCH/1 FAIL audio-port\n";

	check(failure, audioInit(), 0);
	check(failure, audioPortOpen(&params, &port), 0);
	check(failure, audioGetPortConfig(port, &config), 0);
	check(failure, config.status, AUDIO_STATUS_READY);
	check(failure, config.channelCount, AUDIO_PORT_2CH);
	check(failure, config.numBlocks, AUDIO_BLOCK_8);
	check(failure, config.portSize, AUDIO_PORT_2CH * AUDIO_BLOCK_8 * AUDIO_BLOCK_SAMPLES * sizeof(float));
	check(failure, config.audioDataStart != 0 && config.readIndex != 0, 1);
	check(failure, audioCreateNotifyEventQueue(&queue, &key), 0);
	check(failure, audioSetNotifyEventQueue(key), 0);
	check(failure, audioPortStart(port), 0);
	check(failure, audioGetPortConfig(port, &config), 0);
	check(failure, config.status, AUDIO_STATUS_RUN);
	check(failure, audioPortStop(port), 0);
	check(failure, audioRemoveNotifyEventQueue(key), 0);
	check(failure, sysEventQueueDestroy(queue, 0), 0);
	check(failure, audioPortClose(port), 0);
	check(failure, audioGetPortConfig(port, &config), 0);
	check(failure, config.status, AUDIO_STATUS_CLOSE);
	check(failure, audioQuit(), 0);
	write_line("RPCS3-DISPATCH/1 PASS audio-port\n");
	finish(0);
}
