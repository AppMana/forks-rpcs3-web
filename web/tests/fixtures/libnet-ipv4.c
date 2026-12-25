#include <arpa/inet.h>
#include <net/net.h>
#include <net/netdb.h>
#include <stdint.h>
#include <sys/thread.h>
#include <sysmodule/sysmodule.h>

#include "ps3-dispatch-fixture.h"

static char net_memory[128 * 1024] __attribute__((aligned(128)));

static const struct net_hostent* main_host;

extern s32 sysThreadCreateEx(sys_ppu_thread_t*, const u32*, void*, s32, u64, u64, const char*);

static bool same_string(const char* left, const char* right)
{
	if (!left)
		return false;
	while (*left == *right && *right)
	{
		++left;
		++right;
	}
	return *left == *right;
}

static void check_thread_buffer(void* main_buffer)
{
	const struct in_addr any = {0};
	char* buffer = inet_ntoa(any);
	const void* entry = netGetHostByName("localhost");
	sysThreadExit(buffer != main_buffer && same_string(buffer, "0.0.0.0") && entry && entry != main_host);
}

static bool check_hostent(const struct net_hostent* entry, const char* name, u32 address)
{
	if (!entry || !entry->h_name || !entry->h_aliases || !entry->h_addr_list || entry->h_addrtype != AF_INET || entry->h_length != 4)
		return false;
	const u32* aliases = (const u32*)(uintptr_t)entry->h_aliases;
	const u32* addresses = (const u32*)(uintptr_t)entry->h_addr_list;
	return same_string((const char*)(uintptr_t)entry->h_name, name) && !aliases[0]
		&& addresses[0] && *(const u32*)(uintptr_t)addresses[0] == address && !addresses[1];
}

void fixture_main(void)
{
	static const struct { const char* input; s64 address; } cases[] = {
		{"127.0.0.1", 0x7f000001}, {"127.1", 0x7f000001}, {"127.0.1", 0x7f000001},
		{"0300.0250.0.1", 0xc0a80001}, {"0xc0.0xa8.0.1", 0xc0a80001},
		{"0xffffffff", 0xffffffff}, {"037777777777", 0xffffffff}, {"255.255.255.255", 0xffffffff},
		{"08", -1}, {"09", 9}, {"019", -1}, {"0x", 0},
		{"4294967295", 0xffffffff}, {"4294967296", 0}, {"256.0.0.1", -1},
		{"1.2.65535", 0x0102ffff}, {"1.2.65536", -1}, {"1.2.3.256", -1},
		{"1.2.3.4 ", 0x01020304}, {"1.2.3.4 x", 0x01020304}, {"1.2.3.4x", -1},
		{" 1.2.3.4", -1}, {"1..2", -1}, {"1.2.3.4.5", -1}, {"1.2.3.", -1},
		{"", -1}, {"+1", -1},
	};
	check("RPCS3-DISPATCH/1 FAIL load-libnet\n", sysModuleLoad(SYSMODULE_NET), 0);
	for (u32 i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
	{
		const char* input = cases[i].input;
		const s64 expected = cases[i].address;
		struct in_addr result = {0x12345678};
		check("RPCS3-DISPATCH/1 FAIL parse-inet-addr\n", inet_addr(input), (u32)expected);
		check("RPCS3-DISPATCH/1 FAIL parse-inet-aton\n", inet_aton(input, &result), expected >= 0);
		check("RPCS3-DISPATCH/1 FAIL parse-destination\n", result.s_addr, expected >= 0 ? (u32)expected : 0x12345678);
	}

	struct in_addr parsed;
	check("RPCS3-DISPATCH/1 FAIL pton-abbreviated\n", inet_pton(AF_INET, "127.1", &parsed), 0);
	check("RPCS3-DISPATCH/1 FAIL pton-broadcast\n", inet_pton(AF_INET, "255.255.255.255", &parsed), 1);
	check("RPCS3-DISPATCH/1 FAIL pton-destination\n", parsed.s_addr, 0xffffffff);

	netInitParam param = {(u32)(uintptr_t)net_memory, sizeof(net_memory), 0};
	check("RPCS3-DISPATCH/1 FAIL initialize-libnet\n", netInitializeNetworkEx(&param), 0);
	struct in_addr addr = {0x7f000001};
	char* first = inet_ntoa(addr);
	check("RPCS3-DISPATCH/1 FAIL format-loopback\n", same_string(first, "127.0.0.1"), 1);
	addr.s_addr = 0xc0a801ff;
	char* second = inet_ntoa(addr);
	check("RPCS3-DISPATCH/1 FAIL format-reuses-buffer\n", first == second, 1);
	check("RPCS3-DISPATCH/1 FAIL format-broadcast\n", same_string(second, "192.168.1.255"), 1);

	main_host = netGetHostByName("localhost");
	check("RPCS3-DISPATCH/1 FAIL resolver-localhost\n", check_hostent(main_host, "localhost", 0x7f000001), 1);
	const void* numeric = netGetHostByName("192.0.2.8");
	check("RPCS3-DISPATCH/1 FAIL resolver-reuses-buffer\n", numeric == main_host, 1);
	check("RPCS3-DISPATCH/1 FAIL resolver-numeric\n", check_hostent(main_host, "192.0.2.8", 0xc0000208), 1);
	check("RPCS3-DISPATCH/1 FAIL resolver-empty-name\n", netGetHostByName("") == NULL, 1);
	check("RPCS3-DISPATCH/1 FAIL resolver-h-errno\n", net_h_errno, HOST_NOT_FOUND);
	char too_long[257];
	for (u32 i = 0; i < sizeof(too_long) - 1; ++i)
		too_long[i] = 'a';
	too_long[sizeof(too_long) - 1] = '\0';
	check("RPCS3-DISPATCH/1 FAIL resolver-name-length\n", netGetHostByName(too_long) == NULL, 1);

	sys_ppu_thread_t thread;
	u64 thread_result;
	// Supply the PS3 thread API's compact OPD from GCC's ELFv1 descriptor.
	const u64* callback = (const u64*)(uintptr_t)check_thread_buffer;
	const u32 entry[] = {(u32)callback[0], (u32)callback[1]};
	check("RPCS3-DISPATCH/1 FAIL create-thread\n", sysThreadCreateEx(&thread, entry, first, 1000, 0x4000, THREAD_JOINABLE, "inet_ntoa"), 0);
	check("RPCS3-DISPATCH/1 FAIL join-thread\n", sysThreadJoin(thread, &thread_result), 0);
	check("RPCS3-DISPATCH/1 FAIL distinct-thread-buffer\n", thread_result == 1, 1);
	check("RPCS3-DISPATCH/1 FAIL main-thread-buffer-preserved\n", same_string(first, "192.168.1.255"), 1);
	check("RPCS3-DISPATCH/1 FAIL main-thread-hostent-preserved\n", check_hostent(main_host, "192.0.2.8", 0xc0000208), 1);
	check("RPCS3-DISPATCH/1 FAIL finalize-libnet\n", netFinalizeNetwork(), 0);

	write_line("RPCS3-DISPATCH/1 PASS libnet-ipv4\n");
	finish(0);
}
