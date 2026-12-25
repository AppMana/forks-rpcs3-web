#include <net/net.h>
#include <netinet/in.h>
#include <stdint.h>
#include <sys/thread.h>
#include <sysmodule/sysmodule.h>

#include "ps3-dispatch-fixture.h"

static char net_memory[8192] __attribute__((aligned(128)));
static const u32 net_error_base = 0x80010200;

extern s32 sysThreadCreateEx(sys_ppu_thread_t*, const u32*, void*, s32, u64, u64, const char*);
extern s32 netFreethreadContext(u64 thread, s32 flags);

static void check_thread_errno(void* parent_errno)
{
	s32* child_errno = netErrnoLoc();
	const bool starts_clean = child_errno != parent_errno && *child_errno == 0;
	const s32 result = netSocket(-1, SOCK_DGRAM, 0);
	sysThreadExit(starts_clean && result == -1 && *child_errno == NET_EAFNOSUPPORT);
}

static void sweep_thread_contexts(void* parent_errno)
{
	s32* child_errno = netErrnoLoc();
	if (child_errno == parent_errno || *child_errno != 0)
		sysThreadExit(0);
	*child_errno = NET_EINVAL;
	const s32 released = netFreethreadContext(0, 2);
	sysThreadExit(released == 2 && net_errno == 0);
}

static void report_thread_tls(void* unused)
{
	(void)unused;
	u64 tls;
	__asm__("mr %0,13" : "=r"(tls));
	sysThreadExit(tls);
}

void fixture_main(void)
{
	check("RPCS3-DISPATCH/1 FAIL load-libnet\n", sysModuleLoad(SYSMODULE_NET), 0);
	check("RPCS3-DISPATCH/1 FAIL socket-before-init\n", netSocket(AF_INET, SOCK_DGRAM, 0), -1);
	check("RPCS3-DISPATCH/1 FAIL errno-before-init\n", net_errno, NET_EBUSY);
	check("RPCS3-DISPATCH/1 FAIL init-no-parameter\n", netInitializeNetworkEx(NULL), net_error_base | NET_EINVAL);

	netInitParam param = {(u32)(uintptr_t)net_memory, sizeof(net_memory) - 1, 0};
	check("RPCS3-DISPATCH/1 FAIL init-short-buffer\n", netInitializeNetworkEx(&param), net_error_base | NET_EINVAL);
	param.memory_size = sizeof(net_memory);
	param.flags = 2;
	check("RPCS3-DISPATCH/1 FAIL init-unknown-flag\n", netInitializeNetworkEx(&param), net_error_base | NET_EINVAL);
	param.flags = 0;
	check("RPCS3-DISPATCH/1 FAIL initialize-libnet\n", netInitializeNetworkEx(&param), 0);
	check("RPCS3-DISPATCH/1 FAIL init-errno-reset\n", net_errno, 0);
	check("RPCS3-DISPATCH/1 FAIL init-idempotent\n", netInitializeNetworkEx(&param), 0);
	param.flags = 1;
	check("RPCS3-DISPATCH/1 FAIL init-exclusive\n", netInitializeNetworkEx(&param), net_error_base | NET_EBUSY);

	check("RPCS3-DISPATCH/1 FAIL invalid-protocol\n", netSocket(AF_INET, SOCK_DGRAM, -1), -1);
	check("RPCS3-DISPATCH/1 FAIL protocol-errno\n", net_errno, NET_EPROTONOSUPPORT);
	// The current JSPI host has no POSIX socket transport. The existing
	// emulated raw socket still exercises successful descriptor allocation.
	check("RPCS3-DISPATCH/1 FAIL unsupported-host-datagram\n", netSocket(AF_INET, SOCK_DGRAM, 0), -1);
	check("RPCS3-DISPATCH/1 FAIL unsupported-host-errno\n", net_errno, NET_EOPNOTSUPP);
	const s32 socket = netSocket(AF_INET, SOCK_RAW, 0);
	check("RPCS3-DISPATCH/1 FAIL create-emulated-socket\n", socket >= 0, 1);
	check("RPCS3-DISPATCH/1 FAIL successful-call-keeps-errno\n", net_errno, NET_EOPNOTSUPP);
	check("RPCS3-DISPATCH/1 FAIL close-emulated-socket\n", netClose(socket), 0);
	check("RPCS3-DISPATCH/1 FAIL close-invalid\n", netClose(socket), -1);
	check("RPCS3-DISPATCH/1 FAIL close-errno\n", net_errno, NET_EBADF);

	struct sockaddr_in loopback = {sizeof(loopback), AF_INET, 0, {0x7f000001}, {0}};
	char byte = 0;
	u32 enabled = 1;
	check("RPCS3-DISPATCH/1 FAIL accept-invalid\n", netAccept(-1, NULL, NULL), -1);
	check("RPCS3-DISPATCH/1 FAIL bind-invalid\n", netBind(-1, (const void*)&loopback, sizeof(loopback)), -1);
	check("RPCS3-DISPATCH/1 FAIL connect-invalid\n", netConnect(-1, (const void*)&loopback, sizeof(loopback)), -1);
	check("RPCS3-DISPATCH/1 FAIL listen-invalid\n", netListen(-1, 1), -1);
	check("RPCS3-DISPATCH/1 FAIL recv-invalid\n", netRecv(-1, &byte, 1, 0), -1);
	check("RPCS3-DISPATCH/1 FAIL recvfrom-invalid\n", netRecvFrom(-1, &byte, 1, 0, NULL, NULL), -1);
	check("RPCS3-DISPATCH/1 FAIL send-invalid\n", netSend(-1, &byte, 1, 0), -1);
	check("RPCS3-DISPATCH/1 FAIL sendto-invalid\n", netSendTo(-1, &byte, 1, 0, (const void*)&loopback, sizeof(loopback)), -1);
	check("RPCS3-DISPATCH/1 FAIL setsockopt-invalid\n", netSetSockOpt(-1, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled)), -1);
	check("RPCS3-DISPATCH/1 FAIL shutdown-invalid\n", netShutdown(-1, 0), -1);
	check("RPCS3-DISPATCH/1 FAIL invalid-descriptor-errno\n", net_errno, NET_EBADF);
	struct timeval timeout = {0, 0};
	check("RPCS3-DISPATCH/1 FAIL select-invalid-count\n", netSelect(0, NULL, NULL, NULL, &timeout), -1);
	check("RPCS3-DISPATCH/1 FAIL select-errno\n", net_errno, NET_EINVAL);
	check("RPCS3-DISPATCH/1 FAIL select-empty\n", netSelect(1, NULL, NULL, NULL, &timeout), 0);
	check("RPCS3-DISPATCH/1 FAIL select-preserves-errno\n", net_errno, NET_EINVAL);

	sys_ppu_thread_t thread;
	u64 result;
	const u64* callback = (const u64*)(uintptr_t)check_thread_errno;
	u32 entry[] = {(u32)callback[0], (u32)callback[1]};
	check("RPCS3-DISPATCH/1 FAIL create-thread-null-output\n",
		sysThreadCreateEx(NULL, entry, netErrnoLoc(), 1000, 0x4000, THREAD_JOINABLE, "net_errno"), 0x80010004);
	check("RPCS3-DISPATCH/1 FAIL start-errno-thread\n", sysThreadCreateEx(&thread, entry, netErrnoLoc(), 1000, 0x4000, THREAD_JOINABLE, "net_errno"), 0);
	check("RPCS3-DISPATCH/1 FAIL join-errno-thread\n", sysThreadJoin(thread, &result), 0);
	check("RPCS3-DISPATCH/1 FAIL distinct-errno\n", result == 1 && net_errno == NET_EINVAL, 1);

	check("RPCS3-DISPATCH/1 FAIL context-invalid-flags\n", netFreethreadContext(0, 8), -NET_EINVAL);
	check("RPCS3-DISPATCH/1 FAIL context-invalid-combination\n", netFreethreadContext(0, 3), -NET_EINVAL);
	check("RPCS3-DISPATCH/1 FAIL context-invalid-thread\n", netFreethreadContext(thread, 1), -NET_EINVAL);
	check("RPCS3-DISPATCH/1 FAIL context-no-op\n", netFreethreadContext(thread, 0), 0);
	check("RPCS3-DISPATCH/1 FAIL context-keeps-errno\n", net_errno, NET_EINVAL);
	check("RPCS3-DISPATCH/1 FAIL release-current-context\n", netFreethreadContext(0, 1), 1);
	check("RPCS3-DISPATCH/1 FAIL release-missing-context\n", netFreethreadContext(0, 1), 0);
	const s32 fresh_socket = netSocket(AF_INET, SOCK_RAW, 0);
	check("RPCS3-DISPATCH/1 FAIL recreate-context-on-success\n", fresh_socket >= 0, 1);
	check("RPCS3-DISPATCH/1 FAIL close-fresh-socket\n", netClose(fresh_socket), 0);
	check("RPCS3-DISPATCH/1 FAIL release-successful-context\n", netFreethreadContext(0, 1), 1);
	check("RPCS3-DISPATCH/1 FAIL recreate-clean-context\n", net_errno, 0);

	net_errno = NET_EAFNOSUPPORT;
	callback = (const u64*)(uintptr_t)sweep_thread_contexts;
	entry[0] = (u32)callback[0];
	entry[1] = (u32)callback[1];
	check("RPCS3-DISPATCH/1 FAIL start-context-sweep\n", sysThreadCreateEx(&thread, entry, netErrnoLoc(), 1000, 0x4000, THREAD_JOINABLE, "net_sweep"), 0);
	check("RPCS3-DISPATCH/1 FAIL join-context-sweep\n", sysThreadJoin(thread, &result), 0);
	check("RPCS3-DISPATCH/1 FAIL context-sweep-count\n", result, 1);
	check("RPCS3-DISPATCH/1 FAIL context-sweep-parent-errno\n", net_errno, 0);

	callback = (const u64*)(uintptr_t)report_thread_tls;
	entry[0] = (u32)callback[0];
	entry[1] = (u32)callback[1];
	u64 first_tls;
	check("RPCS3-DISPATCH/1 FAIL start-first-tls-thread\n",
		sysThreadCreateEx(&thread, entry, NULL, 1000, 0x4000, THREAD_JOINABLE, "tls-first"), 0);
	check("RPCS3-DISPATCH/1 FAIL join-first-tls-thread\n", sysThreadJoin(thread, &first_tls), 0);
	check("RPCS3-DISPATCH/1 FAIL create-thread-invalid-priority\n",
		sysThreadCreateEx(&thread, entry, NULL, 3072, 0x4000, THREAD_JOINABLE, "tls-invalid"), 0x80010002);
	check("RPCS3-DISPATCH/1 FAIL start-second-tls-thread\n",
		sysThreadCreateEx(&thread, entry, NULL, 1000, 0x4000, THREAD_JOINABLE, "tls-second"), 0);
	check("RPCS3-DISPATCH/1 FAIL join-second-tls-thread\n", sysThreadJoin(thread, &result), 0);
	check("RPCS3-DISPATCH/1 FAIL reuse-tls-after-create-failure\n", first_tls && first_tls == result, 1);

	check("RPCS3-DISPATCH/1 FAIL finalize-libnet\n", netFinalizeNetwork(), 0);
	check("RPCS3-DISPATCH/1 FAIL socket-after-finalize\n", netSocket(AF_INET, SOCK_DGRAM, 0), -1);
	check("RPCS3-DISPATCH/1 FAIL errno-after-finalize\n", net_errno, NET_EBUSY);
	check("RPCS3-DISPATCH/1 FAIL reinit-libnet\n", netInitializeNetworkEx(&param), 0);
	check("RPCS3-DISPATCH/1 FAIL reinit-errno-reset\n", net_errno, 0);
	check("RPCS3-DISPATCH/1 FAIL finalize-reinit\n", netFinalizeNetwork(), 0);
	write_line("RPCS3-DISPATCH/1 PASS libnet-sockets\n");
	finish(0);
}
