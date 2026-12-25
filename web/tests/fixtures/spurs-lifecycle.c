#include <spurs/spurs.h>
#include <sys/spu.h>
#include "ps3-dispatch-fixture.h"
#include <sysmodule/sysmodule.h>

static Spurs2 spurs;
extern s32 spursAttributeEnableSystemWorkload(SpursAttribute*, const u8*, u32, const bool*);

void fixture_main(void)
{
	const u32 spurs_state_error = 0x8041070f;
	const u32 group_missing = 0x80010005;
	check("RPCS3-DISPATCH/1 FAIL load-spurs\n", sysModuleLoad(SYSMODULE_SPURS), 0);
	check("RPCS3-DISPATCH/1 FAIL enable-spus\n", sysSpuInitialize(6, 0), 0);

	// Reuse the same storage to catch objects left live by the first teardown.
	for (int mode = 0; mode < 3; ++mode)
	{
		SpursAttribute attribute;
		sys_spu_group_t group;
		check("RPCS3-DISPATCH/1 FAIL initialize-attribute\n", spursAttributeInitialize(&attribute, mode == 2 ? 2 : 1, 100, 1000, mode == 1), 0);
		if (mode == 2)
		{
			const u8 priority[8] = {1, 1};
			const bool preemptible[8] = {false};
			check("RPCS3-DISPATCH/1 FAIL enable-system-workload\n",
				spursAttributeEnableSystemWorkload(&attribute, priority, 1, preemptible), 0);
		}
		check("RPCS3-DISPATCH/1 FAIL initialize-spurs\n", spursInitializeWithAttribute2(&spurs, &attribute), 0);
		check("RPCS3-DISPATCH/1 FAIL get-group\n", spursGetSpuThreadGroupId((Spurs*)&spurs, &group), 0);
		check("RPCS3-DISPATCH/1 FAIL finalize-spurs\n", spursFinalize((Spurs*)&spurs), 0);
		check("RPCS3-DISPATCH/1 FAIL group-destroyed\n", sysSpuThreadGroupStart(group), group_missing);
		check("RPCS3-DISPATCH/1 FAIL finalize-again\n", spursFinalize((Spurs*)&spurs), spurs_state_error);
	}

	write_line("RPCS3-DISPATCH/1 PASS spurs-lifecycle\n");
	finish(0);
}
