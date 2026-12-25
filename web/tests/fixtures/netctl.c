#include <net/netctl.h>
#include <stdint.h>
#include <sys/systime.h>
#include <sysmodule/sysmodule.h>
#include <sysutil/sysutil.h>

#include "ps3-dispatch-fixture.h"

// The guest ABI uses 32-bit size fields, including in a GCC ELFv1 executable.
struct nat_info { u32 size, upnp, stun, type, mapped_addr; };
struct dialog_param { u32 size; s32 type; u32 container; };
struct dialog_result { u32 size; s32 result; };

extern s32 sysUtilRegisterCallbackEx(s32 slot, const u32* entry, void* user_data);

static u32 callbacks;
static bool callback_error;

static void on_sysutil(u64 status, u64 param, void* user_data)
{
	static const u32 expected[] = {
		SYSUTIL_NET_CTL_NETSTART_LOADED,
		SYSUTIL_NET_CTL_NETSTART_FINISHED,
		SYSUTIL_NET_CTL_NETSTART_UNLOADED,
	};
	if (user_data != &callbacks || param || callbacks >= 3 || status != expected[callbacks])
		callback_error = true;
	++callbacks;
}

static void wait_for_callbacks(u32 count)
{
	for (u32 attempt = 0; callbacks < count && attempt < 250; ++attempt)
	{
		check("RPCS3-DISPATCH/1 FAIL sysutil-poll\n", sysUtilCheckCallback(), 0);
		if (callbacks < count)
			sysUsleep(10000);
	}
	check("RPCS3-DISPATCH/1 FAIL callback-count\n", callbacks, count);
	check("RPCS3-DISPATCH/1 FAIL callback-order\n", callback_error, 0);
}

void fixture_main(void)
{
	check("RPCS3-DISPATCH/1 FAIL load-netctl\n", sysModuleLoad(SYSMODULE_NETCTL), 0);
	s32 state = -1;
	check("RPCS3-DISPATCH/1 FAIL state-before-init\n", netCtlGetState(&state), NET_CTL_ERROR_NOT_INITIALIZED);
	check("RPCS3-DISPATCH/1 FAIL init-netctl\n", netCtlInit(), 0);
	check("RPCS3-DISPATCH/1 FAIL duplicate-init\n", netCtlInit(), NET_CTL_ERROR_NOT_TERMINATED);
	check("RPCS3-DISPATCH/1 FAIL state-null\n", netCtlGetState(NULL), NET_CTL_ERROR_INVALID_ADDR);
	check("RPCS3-DISPATCH/1 FAIL get-state\n", netCtlGetState(&state), 0);
	check("RPCS3-DISPATCH/1 FAIL expected-state\n", state == NET_CTL_STATE_Disconnected || state == NET_CTL_STATE_IPObtained, 1);

	union net_ctl_info info;
	check("RPCS3-DISPATCH/1 FAIL get-ether-addr\n", netCtlGetInfo(NET_CTL_INFO_ETHER_ADDR, &info), 0);
	check("RPCS3-DISPATCH/1 FAIL invalid-info-code\n", netCtlGetInfo(-1, &info), NET_CTL_ERROR_INVALID_CODE);
	check("RPCS3-DISPATCH/1 FAIL ip-info\n", netCtlGetInfo(NET_CTL_INFO_IP_ADDRESS, &info),
		state == NET_CTL_STATE_Disconnected ? NET_CTL_ERROR_NOT_CONNECTED : 0);

	struct nat_info nat = {15, 0, 0, 0, 0xaabbccdd};
	check("RPCS3-DISPATCH/1 FAIL bad-nat-size\n", netCtlGetNatInfo((struct net_ctl_nat_info*)&nat), NET_CTL_ERROR_INVALID_SIZE);
	nat.size = 16;
	check("RPCS3-DISPATCH/1 FAIL legacy-nat\n", netCtlGetNatInfo((struct net_ctl_nat_info*)&nat), 0);
	check("RPCS3-DISPATCH/1 FAIL legacy-nat-bound\n", nat.mapped_addr, 0xaabbccdd);
	nat.size = 20;
	check("RPCS3-DISPATCH/1 FAIL extended-nat\n", netCtlGetNatInfo((struct net_ctl_nat_info*)&nat), 0);
	check("RPCS3-DISPATCH/1 FAIL nat-mapped-address\n", nat.mapped_addr, 0);

	static u32 entry[2];
	const u64* callback = (const u64*)(uintptr_t)on_sysutil;
	entry[0] = (u32)callback[0];
	entry[1] = (u32)callback[1];
	check("RPCS3-DISPATCH/1 FAIL register-sysutil\n", sysUtilRegisterCallbackEx(0, entry, &callbacks), 0);
	struct dialog_param param = {12, NET_CTL_NETSTART_TYPE_MAX, 0};
	check("RPCS3-DISPATCH/1 FAIL bad-dialog-type\n", netCtlNetStartDialogLoadAsync((void*)&param), NET_CTL_ERROR_INVALID_TYPE);
	param.type = NET_CTL_NETSTART_TYPE_NET;
	check("RPCS3-DISPATCH/1 FAIL load-dialog\n", netCtlNetStartDialogLoadAsync((void*)&param), 0);
	wait_for_callbacks(2);

	struct dialog_result result = {8, 0x31323334};
	check("RPCS3-DISPATCH/1 FAIL unload-dialog\n", netCtlNetStartDialogUnloadAsync((void*)&result), 0);
	check("RPCS3-DISPATCH/1 FAIL dialog-result\n", result.result,
		state == NET_CTL_STATE_IPObtained ? 0 : NET_CTL_ERROR_DIALOG_CANCELED);
	wait_for_callbacks(3);
	check("RPCS3-DISPATCH/1 FAIL unregister-sysutil\n", sysUtilUnregisterCallback(0), 0);
	netCtlTerm();
	check("RPCS3-DISPATCH/1 FAIL state-after-term\n", netCtlGetState(&state), NET_CTL_ERROR_NOT_INITIALIZED);
	check("RPCS3-DISPATCH/1 FAIL reinit-netctl\n", netCtlInit(), 0);
	netCtlTerm();
	write_line("RPCS3-DISPATCH/1 PASS netctl\n");
	finish(0);
}
