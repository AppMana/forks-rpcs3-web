import { expect, it } from "vitest";
import { firmwareOperation, rankImportCalls } from "../scripts/firmware-operations.mjs";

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

it("does not duplicate observed NIDs or infer ambiguous providers", () => {
  const symbol = { module: "cellSpurs", name: "cellSpursRunJobChain", fnid: 1, policy: "hle" };
  const modules = [{ imports: [symbol, { ...symbol, fnid: 2 }] },
    { imports: [symbol, { ...symbol, fnid: 2, module: "other" }] }];
  const profile = { dropped: 2, calls: [
    { fnid: 3, hle: 0, guest: 3, transfers: 0 }, { fnid: 2, hle: 9, guest: 1, transfers: 2 },
    { fnid: 1, hle: 6, guest: 0, transfers: 0 },
  ] };
  const result = rankImportCalls(modules, profile, { top: 2 });
  expect(result).toMatchObject({ dropped: 2, symbols: 3, ambiguous: 1, unmatched: 1, hle: 15, guest: 4, transfers: 2 });
  expect(result.calls[0].audit).toBeUndefined();
  expect(result.calls[1].audit.operation).toBe("SubmitJobChain");
  expect(rankImportCalls(modules, profile, { search: /jobPolicy/, top: 2 }).symbols).toBe(1);
  expect(() => rankImportCalls(modules, undefined, {})).toThrow(/Missing importProfile/);
});
