#include "ps3-dispatch-fixture.h"

extern s32 game_boot_check(u32 *type, u32 *attributes, void *size, char *directory);
extern s32 game_get_param_int(s32 id, s32 *value);
extern s32 game_get_param_string(s32 id, char *value, u32 size);
extern s32 game_content_permit(char *content, char *usrdir);

__asm__(
	".pushsection .rodata.sceResident,\"a\"\n"
	"game_library_name: .asciz \"cellGame\"\n"
	".popsection\n"
	".pushsection .rodata.sceFNID,\"a\"\n.balign 4\ngame_import_ids:\n.popsection\n"
	".pushsection .data.sceFStub,\"aw\"\n.balign 4\ngame_import_slots:\n.popsection\n"
	".pushsection .lib.stub,\"aw\"\n"
	".byte 44, 0\n"
	".short 1, 0, 4, 0, 0\n"
	".long 0, game_library_name, game_import_ids, game_import_slots, 0, 0, 0, 0\n"
	".popsection\n"
);

#define GAME_IMPORT(name, nid) \
	__asm__(".pushsection .rodata.sceFNID,\"a\"\n.long " #nid "\n.popsection\n" \
		".pushsection .data.sceFStub,\"aw\"\n.Lslot_" #name ": .long .L" #name "\n.popsection\n" \
		".pushsection .opd,\"aw\"\n.balign 8\n.globl " #name "\n" #name ": .quad .L" #name ", .TOC.@tocbase, 0\n.popsection\n" \
		".pushsection .text,\"ax\"\n.L" #name ":\n" \
		"lis 12, .Lslot_" #name "@ha\nlwz 12, .Lslot_" #name "@l(12)\n" \
		"std 2, 40(1)\nlwz 0, 0(12)\nlwz 2, 4(12)\nmtctr 0\nbctr\n.popsection\n");

GAME_IMPORT(game_boot_check, 4112923114)
GAME_IMPORT(game_get_param_int, 3081002159)
GAME_IMPORT(game_get_param_string, 979202666)
GAME_IMPORT(game_content_permit, 1890380903)

void fixture_main(void)
{
	const u32 error_param = 0x8002cb07;
	const u32 error_failure = 0x8002cb22;
	const u32 error_invalid_id = 0x8002cb25;
	char content[128] = {0};
	char usrdir[128] = {0};
	u32 type = 0, attributes = 0;
	s32 value = 123;

	check("RPCS3-DISPATCH/1 FAIL game-permit-before-check\n", game_content_permit(content, usrdir), error_failure);
	check("RPCS3-DISPATCH/1 FAIL game-boot-null\n", game_boot_check(0, &attributes, 0, 0), error_param);
	check("RPCS3-DISPATCH/1 FAIL game-boot\n", game_boot_check(&type, &attributes, 0, 0), 0);
	check("RPCS3-DISPATCH/1 FAIL game-type\n", type == 1 || type == 2, 1);
	check("RPCS3-DISPATCH/1 FAIL game-int-id\n", game_get_param_int(-1, &value), error_invalid_id);
	check("RPCS3-DISPATCH/1 FAIL game-int-preserve\n", value, 123);
	check("RPCS3-DISPATCH/1 FAIL game-string-id\n", game_get_param_string(-1, usrdir, sizeof(usrdir)), error_invalid_id);
	check("RPCS3-DISPATCH/1 FAIL game-permit\n", game_content_permit(content, usrdir), 0);
	check("RPCS3-DISPATCH/1 FAIL game-permit-path\n", content[0] == '/' && usrdir[0] == '/', 1);
	check("RPCS3-DISPATCH/1 FAIL game-permit-consumed\n", game_content_permit(content, usrdir), error_failure);
	write_line("RPCS3-DISPATCH/1 PASS cell-game-permit\n");
	finish(0);
}
