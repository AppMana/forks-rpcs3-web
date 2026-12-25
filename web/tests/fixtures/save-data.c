#include <stdint.h>

#include "ps3-dispatch-fixture.h"

struct save_buffer
{
	u32 dir_list_max, file_list_max, reserved[6], size;
	u32 data;
};

struct callback_result
{
	s32 result;
	u32 progress;
	s32 needed_size;
	u32 message;
	u32 userdata;
};

struct save_stat
{
	s32 free_kb;
	u32 is_new;
};

struct save_param
{
	char title[128], subtitle[128], detail[1024];
	u32 attribute, parental_level;
	char list_param[8], reserved[256];
};

struct save_stat_set
{
	u32 param, recreate_mode, indicator;
};

struct save_file_set
{
	u32 operation, reserved, type;
	char secure_id[16];
	u32 name, offset, size, buffer_size, buffer;
};

typedef void file_callback(struct callback_result*, const u32*, struct save_file_set*);

extern s32 save_data_auto_load(u32 version, u32 user_id, const char* name, u32 dialog,
	const struct save_buffer* buffer, const u32* stat,
	const u32* file, u32 container, void* userdata);
extern s32 save_data_auto_save(u32 version, u32 user_id, const char* name, u32 dialog,
	const struct save_buffer* buffer, const u32* stat,
	const u32* file, u32 container, void* userdata);

__asm__(
	".pushsection .rodata.sceResident,\"a\"\n"
	"savedata_library_name: .asciz \"cellSysutil\"\n"
	".popsection\n"
	".pushsection .rodata.sceFNID,\"a\"\n"
	".balign 4\n"
	"savedata_import_id: .long 3452350205, 1386923258\n"
	".popsection\n"
	".pushsection .data.sceFStub,\"aw\"\n"
	".balign 4\n"
	"savedata_import_slot: .long .Lsave_data_auto_load\n"
	"savedata_save_slot: .long .Lsave_data_auto_save\n"
	".popsection\n"
	".pushsection .lib.stub,\"aw\"\n"
	".byte 44, 0\n"
	".short 1, 0, 2, 0, 0\n"
	".long 0, savedata_library_name, savedata_import_id, savedata_import_slot, 0, 0, 0, 0\n"
	".popsection\n"
	".macro savedata_call name, slot\n"
	".pushsection .opd,\"aw\"\n"
	".balign 8\n"
	".globl \\name\n"
	"\\name: .quad .L\\name, .TOC.@tocbase, 0\n"
	".popsection\n"
	".pushsection .text,\"ax\"\n"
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
	"savedata_call save_data_auto_load, savedata_import_slot\n"
	"savedata_call save_data_auto_save, savedata_save_slot\n");

static u32 calls;
static u32 file_steps, write_mode, file_data = 0x12345678;
static const struct save_param parameters = {.title = "RPCS3 save-data fixture"};
static const char filename[] = "DATA.BIN";

static void check_stat(struct callback_result* result, const struct save_stat* stat, struct save_stat_set* set)
{
	check("RPCS3-DISPATCH/1 FAIL savedata-userdata\n", result->userdata == (u32)(uintptr_t)&calls, 1);
	check("RPCS3-DISPATCH/1 FAIL savedata-is-new\n", stat->is_new, write_mode);
	++calls;
	if (write_mode)
		set->param = (u32)(uintptr_t)&parameters;
	result->result = 0; // CELL_SAVEDATA_CBRESULT_OK_NEXT
}

static file_callback transfer_file;

static void transfer_file(struct callback_result* result, const u32* transferred, struct save_file_set* set)
{
	if (file_steps++)
	{
		check("RPCS3-DISPATCH/1 FAIL savedata-file-size\n", *transferred, sizeof(file_data));
		result->result = 2; // CELL_SAVEDATA_CBRESULT_OK_LAST_NOCONFIRM
		return;
	}

	set->operation = write_mode; // 1 = write, 0 = read
	set->type = 1; // CELL_SAVEDATA_FILETYPE_NORMALFILE
	set->name = (u32)(uintptr_t)filename;
	set->size = sizeof(file_data);
	set->buffer_size = sizeof(file_data);
	set->buffer = (u32)(uintptr_t)&file_data;
	result->result = 0;
}

void fixture_main(void)
{
	static const struct save_buffer buffer;
	static const char name[] = "RPCS3_AOT_TEST";
	// The SDK callback takes the PS3's two-word function descriptor.
	const u64* entry = (const u64*)(uintptr_t)check_stat;
	const u32 stat_callback[] = {(u32)entry[0], (u32)entry[1]};
	entry = (const u64*)(uintptr_t)transfer_file;
	const u32 file_callback_opd[] = {(u32)entry[0], (u32)entry[1]};

	write_mode = 1;
	check("RPCS3-DISPATCH/1 FAIL savedata-auto-save\n",
		save_data_auto_save(0, 0, name, 0, &buffer, stat_callback, file_callback_opd, 0xffffffffu, &calls), 0);
	check("RPCS3-DISPATCH/1 FAIL savedata-write-callback-count\n", file_steps, 2);

	write_mode = 0;
	file_steps = 0;
	file_data = 0;
	check("RPCS3-DISPATCH/1 FAIL savedata-auto-load\n",
		save_data_auto_load(0, 0, name, 0, &buffer, stat_callback, file_callback_opd, 0xffffffffu, &calls), 0);
	check("RPCS3-DISPATCH/1 FAIL savedata-read-callback-count\n", file_steps, 2);
	check("RPCS3-DISPATCH/1 FAIL savedata-stat-callback-count\n", calls, 2);
	check("RPCS3-DISPATCH/1 FAIL savedata-round-trip\n", file_data, 0x12345678);
	write_line("RPCS3-DISPATCH/1 PASS save-data\n");
	finish(0);
}
