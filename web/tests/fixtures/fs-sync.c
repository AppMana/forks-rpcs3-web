#include <sys/file.h>

#include "ps3-dispatch-fixture.h"

extern s32 fs_sync(s32 fd);
extern s32 fs_open(const char *path, s32 flags, s32 *fd, const void *arg, u64 size);
extern s32 fs_sdata_open(const char *path, s32 flags, s32 *fd, const void *arg, u64 size);
extern s32 fs_sdata_open_by_fd(s32 fd, s32 flags, s32 *sdata_fd, u64 offset, const void *arg, u64 size);
extern s32 fs_mkdir(const char *path, s32 mode);
extern s32 fs_opendir(const char *path, s32 *fd);
extern s32 fs_rename(const char *from, const char *to);
extern s32 fs_stat(const char *path, sysFSStat *stat);
extern s32 fs_get_free_size(const char *path, u32 *block_size, u64 *block_count);
extern s32 fs_allocate_without_zero_fill(const char *path, u64 size);
extern s32 fs_get_directory_entries(s32 fd, sysFSDirectoryEntry *entry, u32 size, u32 *count);
extern s32 fs_unlink(const char *path);
extern s32 fs_rmdir(const char *path);

__asm__(
	".pushsection .rodata.sceResident,\"a\"\n"
	"fs_library_name: .asciz \"sys_fs\"\n"
	".popsection\n"
	".pushsection .rodata.sceFNID,\"a\"\n"
	".balign 4\n"
	"fs_import_ids:\n"
	".popsection\n"
	".pushsection .data.sceFStub,\"aw\"\n"
	".balign 4\n"
	"fs_import_slots:\n"
	".popsection\n"
	".pushsection .lib.stub,\"aw\"\n"
	".byte 44, 0\n"
	".short 1, 0, 13, 0, 0\n"
	".long 0, fs_library_name, fs_import_ids, fs_import_slots, 0, 0, 0, 0\n"
	".popsection\n"
);

#define FS_IMPORT(name, nid) \
	__asm__(".pushsection .rodata.sceFNID,\"a\"\n.long " #nid "\n.popsection\n" \
		".pushsection .data.sceFStub,\"aw\"\n.Lslot_" #name ": .long .L" #name "\n.popsection\n" \
		".pushsection .opd,\"aw\"\n.balign 8\n.globl " #name "\n" #name ": .quad .L" #name ", .TOC.@tocbase, 0\n.popsection\n" \
		".pushsection .text,\"ax\"\n.L" #name ":\n" \
		"lis 12, .Lslot_" #name "@ha\nlwz 12, .Lslot_" #name "@l(12)\n" \
		"std 2, 40(1)\nlwz 0, 0(12)\nlwz 2, 4(12)\nmtctr 0\nbctr\n.popsection\n");

FS_IMPORT(fs_sync, 2524583467)
FS_IMPORT(fs_open, 1904997880)
FS_IMPORT(fs_sdata_open, 2978220883)
FS_IMPORT(fs_sdata_open_by_fd, 1832628571)
FS_IMPORT(fs_mkdir, 3130007526)
FS_IMPORT(fs_opendir, 1063330908)
FS_IMPORT(fs_rename, 4046384328)
FS_IMPORT(fs_stat, 2112281837)
FS_IMPORT(fs_get_free_size, 2856012749)
FS_IMPORT(fs_allocate_without_zero_fill, 2047027617)
FS_IMPORT(fs_get_directory_entries, 2609390741)
FS_IMPORT(fs_unlink, 2135324584)
FS_IMPORT(fs_rmdir, 664206835)

static void check_sdata_by_fd(const char *path)
{
	// Embed one debug SDATA block after a 16-byte prefix to exercise the offset.
	const u8 container[0x130] = {
		[0x10] = 'N', [0x11] = 'P', [0x12] = 'D', [0x17] = 1,
		[0x90] = 0x81, [0x97] = 16, [0x9f] = 4,
		[0x120] = 'S', [0x121] = 'D', [0x122] = 'A', [0x123] = 'T',
	};
	s32 fd = -1;
	s32 sdata_fd = 3;
	u64 transferred = 0;
	check("RPCS3-DISPATCH/1 FAIL sdata-fd-invalid\n", fs_sdata_open_by_fd(-1, SYS_O_RDONLY, &sdata_fd, 0x10, 0, 0), 0x8001002a);
	check("RPCS3-DISPATCH/1 FAIL sdata-fd-cleared\n", sdata_fd, -1);
	check("RPCS3-DISPATCH/1 FAIL sdata-container-create\n", fs_open(path, SYS_O_WRONLY | SYS_O_CREAT | SYS_O_EXCL, &fd, 0, 0), 0);
	check("RPCS3-DISPATCH/1 FAIL sdata-container-write\n", sysLv2FsWrite(fd, container, sizeof(container), &transferred), 0);
	check("RPCS3-DISPATCH/1 FAIL sdata-container-size\n", transferred == sizeof(container), 1);
	check("RPCS3-DISPATCH/1 FAIL sdata-container-close\n", sysLv2FsClose(fd), 0);
	check("RPCS3-DISPATCH/1 FAIL sdata-container-open\n", fs_open(path, SYS_O_RDONLY, &fd, 0, 0), 0);
	check("RPCS3-DISPATCH/1 FAIL sdata-fd-open\n", fs_sdata_open_by_fd(fd, SYS_O_RDONLY, &sdata_fd, 0x10, 0, 0), 0);
	char payload[4] = {0};
	check("RPCS3-DISPATCH/1 FAIL sdata-fd-read\n", sysLv2FsRead(sdata_fd, payload, sizeof(payload), &transferred), 0);
	check("RPCS3-DISPATCH/1 FAIL sdata-fd-data\n", transferred == sizeof(payload) && payload[0] == 'S' && payload[3] == 'T', 1);
	check("RPCS3-DISPATCH/1 FAIL sdata-fd-close\n", sysLv2FsClose(sdata_fd), 0);
	check("RPCS3-DISPATCH/1 FAIL sdata-container-close-read\n", sysLv2FsClose(fd), 0);
	check("RPCS3-DISPATCH/1 FAIL sdata-container-unlink\n", fs_unlink(path), 0);
}

void fixture_main(void)
{
	const u32 bad_fd = 0x8001002a;
	const char directory[] = "/dev_hdd0/tmp/rpcs3-fs-sync-paths";
	const char path[] = "/dev_hdd0/tmp/rpcs3-fs-sync-paths/data";
	const char renamed[] = "/dev_hdd0/tmp/rpcs3-fs-sync-paths/renamed";
	const char payload[] = "sync";
	s32 fd = -1;
	u64 written = 0;
	sysFSStat stat;
	u32 block_size = 1;
	u64 block_count = 1;
	check("RPCS3-DISPATCH/1 FAIL free-size-null-path\n", fs_get_free_size(0, &block_size, &block_count), 0x8001000d);
	check("RPCS3-DISPATCH/1 FAIL free-size-cleared\n", block_size == 0 && block_count == 0, 1);
	block_count = 1;
	check("RPCS3-DISPATCH/1 FAIL free-size-null-output\n", fs_get_free_size("/dev_hdd0", 0, &block_count), 0x8001000d);
	check("RPCS3-DISPATCH/1 FAIL free-size-count-cleared\n", block_count == 0, 1);
	check("RPCS3-DISPATCH/1 FAIL free-size\n", fs_get_free_size("/dev_hdd0", &block_size, &block_count), 0);
	check("RPCS3-DISPATCH/1 FAIL free-size-blocks\n", block_size != 0 && block_count != 0, 1);
	check("RPCS3-DISPATCH/1 FAIL free-size-missing-mount\n", fs_get_free_size("/rpcs3-fs-unmounted", &block_size, &block_count), 0x80010002);
	check("RPCS3-DISPATCH/1 FAIL free-size-missing-mount-cleared\n", block_size == 0 && block_count == 0, 1);

	check("RPCS3-DISPATCH/1 FAIL mkdir\n", fs_mkdir(directory, 0700), 0);
	check("RPCS3-DISPATCH/1 FAIL opendir\n", fs_opendir(directory, &fd), 0);
	check("RPCS3-DISPATCH/1 FAIL closedir\n", sysLv2FsCloseDir(fd), 0);
	check("RPCS3-DISPATCH/1 FAIL sync-invalid\n", fs_sync(-1), bad_fd);
	check("RPCS3-DISPATCH/1 FAIL open-null-output\n", fs_open(path, SYS_O_RDONLY, 0, 0, 0), 0x8001000d);
	check("RPCS3-DISPATCH/1 FAIL open-write\n",
		fs_open(path, SYS_O_WRONLY | SYS_O_CREAT | SYS_O_EXCL, &fd, 0, 0), 0);
	check("RPCS3-DISPATCH/1 FAIL write\n", sysLv2FsWrite(fd, payload, sizeof(payload), &written), 0);
	check("RPCS3-DISPATCH/1 FAIL write-size\n", written == sizeof(payload), 1);
	check("RPCS3-DISPATCH/1 FAIL sync-write\n", fs_sync(fd), 0);
	check("RPCS3-DISPATCH/1 FAIL close-write\n", sysLv2FsClose(fd), 0);
	check("RPCS3-DISPATCH/1 FAIL open-read\n", fs_open(path, SYS_O_RDONLY, &fd, 0, 0), 0);
	check("RPCS3-DISPATCH/1 FAIL sync-read-only\n", fs_sync(fd), bad_fd);
	check("RPCS3-DISPATCH/1 FAIL close-read\n", sysLv2FsClose(fd), 0);
	check("RPCS3-DISPATCH/1 FAIL sdata-write-access\n", fs_sdata_open(path, SYS_O_WRONLY, &fd, 0, 0), 0x80010002);
	check("RPCS3-DISPATCH/1 FAIL sdata-missing\n", fs_sdata_open(renamed, SYS_O_RDONLY, &fd, 0, 0), 0x80010006);
	check("RPCS3-DISPATCH/1 FAIL sdata-open\n", fs_sdata_open(path, SYS_O_RDONLY, &fd, 0, 0), 0);
	char data[sizeof(payload)] = {0};
	u64 read = 0;
	check("RPCS3-DISPATCH/1 FAIL sdata-read\n", sysLv2FsRead(fd, data, sizeof(data), &read), 0);
	check("RPCS3-DISPATCH/1 FAIL sdata-data\n", read == sizeof(payload) && data[0] == 's' && data[3] == 'c', 1);
	check("RPCS3-DISPATCH/1 FAIL sdata-close\n", sysLv2FsClose(fd), 0);
	check("RPCS3-DISPATCH/1 FAIL rename\n", fs_rename(path, renamed), 0);
	check("RPCS3-DISPATCH/1 FAIL stat\n", fs_stat(renamed, &stat), 0);
	sysFSDirectoryEntry entry;
	u32 count = 9;
	check("RPCS3-DISPATCH/1 FAIL entries-invalid-fd\n", fs_get_directory_entries(-1, &entry, sizeof(entry), &count), bad_fd);
	check("RPCS3-DISPATCH/1 FAIL reopen-directory\n", fs_opendir(directory, &fd), 0);
	check("RPCS3-DISPATCH/1 FAIL entries-empty-buffer\n", fs_get_directory_entries(fd, &entry, 0, &count), 0);
	check("RPCS3-DISPATCH/1 FAIL entries-empty-count\n", count, 0);
	u32 found = 0;
	for (u32 i = 0; i < 4; ++i)
	{
		check("RPCS3-DISPATCH/1 FAIL entries-read\n", fs_get_directory_entries(fd, &entry, sizeof(entry), &count), 0);
		if (!count)
			break;
		check("RPCS3-DISPATCH/1 FAIL entries-count\n", count, 1);
		if (entry.entry_name.d_name[0] != '.')
		{
			check("RPCS3-DISPATCH/1 FAIL entry-name\n", entry.entry_name.d_namlen == 7 && entry.entry_name.d_name[0] == 'r', 1);
			check("RPCS3-DISPATCH/1 FAIL entry-size\n", entry.attribute.st_size == sizeof(payload), 1);
			++found;
		}
	}
	check("RPCS3-DISPATCH/1 FAIL entries-found\n", found, 1);
	check("RPCS3-DISPATCH/1 FAIL close-reopened-directory\n", sysLv2FsCloseDir(fd), 0);
	check("RPCS3-DISPATCH/1 FAIL allocate-null\n", fs_allocate_without_zero_fill(0, 64), 0x8001000d);
	check("RPCS3-DISPATCH/1 FAIL allocate-expand\n", fs_allocate_without_zero_fill(renamed, 4096), 0);
	check("RPCS3-DISPATCH/1 FAIL allocate-stat\n", fs_stat(renamed, &stat), 0);
	check("RPCS3-DISPATCH/1 FAIL allocate-size\n", stat.st_size == 4096, 1);
	check("RPCS3-DISPATCH/1 FAIL allocate-reopen\n", fs_open(renamed, SYS_O_RDONLY, &fd, 0, 0), 0);
	check("RPCS3-DISPATCH/1 FAIL allocate-read\n", sysLv2FsRead(fd, data, sizeof(data), &read), 0);
	check("RPCS3-DISPATCH/1 FAIL allocate-preserve\n", read == sizeof(payload) && data[0] == 's' && data[3] == 'c', 1);
	check("RPCS3-DISPATCH/1 FAIL allocate-close\n", sysLv2FsClose(fd), 0);
	check("RPCS3-DISPATCH/1 FAIL unlink\n", fs_unlink(renamed), 0);
	check_sdata_by_fd(path);
	check("RPCS3-DISPATCH/1 FAIL rmdir\n", fs_rmdir(directory), 0);
	write_line("RPCS3-DISPATCH/1 PASS fs-sync\n");
	finish(0);
}
