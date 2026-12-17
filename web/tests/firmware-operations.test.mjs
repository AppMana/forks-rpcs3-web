import { expect, it } from "vitest";
import { firmwareOperation } from "../scripts/firmware-operations.mjs";

it("distinguishes a linked PPU wrapper from its SPU execution", () => {
  expect(firmwareOperation({ module: "cellSpurs", name: "cellSpursCreateJobChainWithAttribute", policy: "hle-with-firmware-resources" }))
    .toEqual({ operation: "SubmitJobChain", dependency: "spurs.jobPolicy", coverage: "partial-hle" });
  expect(firmwareOperation({ module: "cellFiber", name: "cellFiberPpuRunFibers", policy: "hle-with-firmware-resources" }))
    .toMatchObject({ coverage: "partial-hle", dependency: "fiber.scheduler" });
  expect(firmwareOperation({ module: "another", name: "cellSpursRunJobChain", policy: "hle" }))
    .toEqual({ coverage: "unverified" });
});

it("separates an unused stub from the selected guest implementation", () => {
  const gcm = { module: "cellGcmSys", name: "cellGcmSetDefaultFifoSize" };
  const firmware = { executable: "firmware/sys/external/libgcm_sys.sprx" };
  const game = { executable: "disc/PS3_GAME/USRDIR/EBOOT.BIN" };
  const guest = (...providers) => firmwareOperation({ ...gcm, providers, policy: "guest-aot" });
  expect(guest(firmware)).toMatchObject({ incompleteImplementation: true, coverage: "firmware-aot" });
  expect(guest(game).coverage).toBe("game-aot");
  expect(guest(game, firmware).coverage).toBe("unknown-aot");
  expect(firmwareOperation({ ...gcm, policy: "hle" }).coverage).toBe("incomplete-hle");
  expect(firmwareOperation({ ...gcm, policy: "unresolved" }).coverage).toBe("unresolved");
});
