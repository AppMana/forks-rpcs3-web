import { afterEach, expect, it, vi } from "vitest";
import { runtimeOptions } from "../public/rpcs3-runtime-session.mjs";

vi.mock("../public/rpcs3-suspending.mjs", () => ({ supportsSuspending: async () => true }));

afterEach(() => vi.unstubAllGlobals());

it("selects an exact strict bundle alias before a serial fallback", async () => {
  vi.stubGlobal("fetch", vi.fn(async () => ({ ok: true, json: async () => ({ titles: [
    { disc: "/opfs/BCUS98372.iso", serial: "BCUS98372", ppu: "old.json" },
    { disc: "/opfs/BCUS98372.iso/00000027", serial: "BCUS98372", ppu: "ppu.json", spu: "spu.json", strictAot: true },
  ] }) })));
  const options = await runtimeOptions("/opfs/BCUS98372.iso/00000027", { suspending: false });
  expect(options.strictAot).toBe(true);
  expect(options.ppuAotBundle).toBe("ppu.json");
  expect(options.spuAotBundle).toBe("spu.json");
  expect(options.autoRecomp).toBe(false);
  expect(options.spuDecoder).toBe("static");
});

it("applies inline stores only to the indexed PPU bundle that requires them", async () => {
  const target = "/opfs/game.iso";
  vi.stubGlobal("fetch", vi.fn(async () => ({ ok: true, json: async () => ({ titles: [
    { disc: target, ppu: "inline-ppu.json", spu: "spu.json", strictAot: true, ppuInlineWrites: true },
  ] }) })));
  expect((await runtimeOptions(target, { suspending: false })).ppuInlineWrites).toBe(true);
  expect((await runtimeOptions(target, { suspending: false, ppuAotBundle: "other-ppu.json" })).ppuInlineWrites).toBeUndefined();
  expect((await runtimeOptions(target, { suspending: false, ppuInlineWrites: false })).ppuInlineWrites).toBe(false);
});

it("uses the verified LBP2 settings for its strict JSPI bundle and honors overrides", async () => {
  const target = "/opfs/rpcs3/savestates/BCUS98372/BCUS98372_1_4.SAVESTAT.zst";
  vi.stubGlobal("fetch", vi.fn(async () => ({ ok: true, json: async () => ({ titles: [
    { serial: "BCUS98372", ppu: "ppu.json", spu: "spu.json", strictAot: true },
  ] }) })));
  const options = await runtimeOptions(target);
  expect(options).toMatchObject({ strictAot: true, suspending: true, directSubmitDraws: 96, accurateSpuDma: true, clockScale: 100 });
  expect(options.spuMlaaMode).toBeUndefined();
  expect((await runtimeOptions(target, { spuMlaaMode: "hle" })).spuMlaaMode).toBe("hle");
  expect(await runtimeOptions(target, { spuMlaaMode: "off", directSubmitDraws: 0, clockScale: 50 }))
    .toMatchObject({ spuMlaaMode: "off", directSubmitDraws: 0, clockScale: 50 });
  expect((await runtimeOptions(target, { suspending: false })).spuMlaaMode).toBeUndefined();
});

it("preserves an explicit disabled bundle while supplying the other title default", async () => {
  vi.stubGlobal("fetch", vi.fn(async () => ({ ok: true, json: async () => ({ titles: [
    { disc: "/opfs/game.iso", ppu: "ppu.json", spu: "spu.json" },
  ] }) })));
  const options = await runtimeOptions("/opfs/game.iso", { suspending: false, ppuAotBundle: null });
  expect(options.ppuAotBundle).toBeNull();
  expect(options.spuAotBundle).toBe("spu.json");
  expect(options.ppuBackend).toBe("aot");
  expect(options.ppuFailClosed).toBe(true);
  expect(options.ppuJit).toBe(false);
  expect(options.autoRecomp).toBe(true);
});

it("allows an explicit native-JIT comparison backend", async () => {
  vi.stubGlobal("fetch", vi.fn(async () => ({ ok: false })));
  const options = await runtimeOptions("/opfs/game.iso", {
    suspending: false,
    ppuBackend: "jit",
    ppuFailClosed: false,
    ppuJit: true,
    autoRecomp: false,
  });
  expect(options.ppuBackend).toBe("jit");
  expect(options.ppuFailClosed).toBe(false);
  expect(options.ppuJit).toBe(true);
  expect(options.autoRecomp).toBe(false);
});
