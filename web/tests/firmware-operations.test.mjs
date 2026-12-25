import { expect, it } from "vitest";
import { firmwareOperation, rankImportCalls, summarizeSpuPolicies } from "../scripts/firmware-operations.mjs";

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

it("uses exact resource offsets and combines all kernel variants of a policy", () => {
  const modules = [{ kind: "firmware", file: "libsre.sprx", firmwareResources: {
    spursJobChain: { policyModule: { segment: 0, offset: 16 } },
    spursTaskset: { policyModule: { segment: 0, offset: 1 } },
  } }];
  const comparison = { type: "rpcs3-spu-edge-comparison", baselineSamples: 15, currentSamples: 3, sources: [
    { source: "firmware/libsre.sprx overlay 0x10/a", baselineSamples: 2, currentSamples: 1 },
    { source: "firmware/libsre.sprx overlay 0x10/b", baselineSamples: 5, currentSamples: 2 },
    { source: "disc/EBOOT overlay 0x10/a", baselineSamples: 8, currentSamples: 0 },
  ] };
  expect(summarizeSpuPolicies(modules, comparison).policies).toMatchObject([
    { policy: "spurs.tasksetPolicy", baselineSamples: 0, currentSamples: 0 },
    { policy: "spurs.jobPolicy", baselineSamples: 7, currentSamples: 3 },
  ]);
  expect(() => summarizeSpuPolicies(modules, {})).toThrow(/spu-catalog/);
  expect(() => summarizeSpuPolicies(modules, { ...comparison, baselineSamples: 16 })).toThrow(/Incomplete source/);
});

it("reports internal Fiber operations separately from import NIDs", () => {
  const result = rankImportCalls([], { dropped: 0, calls: [
    { fnid: 0xf1be0001, hle: 3, guest: 0, transfers: 0 },
    { fnid: 0xf1be0002, hle: 2, guest: 0, transfers: 0 },
    { fnid: 0xf1be0003, hle: 1, guest: 0, transfers: 0 },
  ] }, { search: /cellFiber/i, top: 3 });
  expect(result).toMatchObject({ symbols: 3, unmatched: 0, hle: 6 });
  expect(result.calls.map(call => call.audit.operation)).toEqual(["SaveFiberContext", "RestoreFiberContext", "CallOnFiberStack"]);
});
