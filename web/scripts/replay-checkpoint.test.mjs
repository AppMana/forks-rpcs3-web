import assert from "node:assert/strict";
import { mkdir, mkdtemp, rm, writeFile } from "node:fs/promises";
import { tmpdir } from "node:os";
import path from "node:path";
import test from "node:test";
import { checkpointInputs, checkpointPreview, replayCheckpoint, replayTitleBundles } from "./replay-checkpoint.mjs";

test("selects all replay bundles from one build inventory", async () => {
  const publicDir = await mkdtemp(path.join(tmpdir(), "rpcs3-title-inventory-"));
  try {
    const directory = "local-aot/title";
    const inventoryPath = path.join(publicDir, directory, "inventory.json");
    const inventory = { ppu: "ppu/module-5/manifest.json", spu: "spu/manifest.json", prx: "prx.json" };
    await mkdir(path.dirname(inventoryPath), { recursive: true });
    await writeFile(inventoryPath, JSON.stringify(inventory));
    assert.deepEqual(await replayTitleBundles(publicDir, directory), {
      RPCS3_PPU_AOT_BUNDLE: "local-aot/title/ppu/module-5/manifest.json",
      RPCS3_SPU_AOT_BUNDLE: "local-aot/title/spu/manifest.json",
      RPCS3_PRX_AOT_INDEX: "local-aot/title/prx.json",
    });
    await assert.rejects(replayTitleBundles(publicDir, "../other"), /under web\/public/);
    await writeFile(inventoryPath, JSON.stringify({ ...inventory, spu: "../old/manifest.json" }));
    await assert.rejects(replayTitleBundles(publicDir, directory), /invalid RPCS3_SPU_AOT_BUNDLE/);
    await assert.rejects(replayTitleBundles(publicDir, directory, "local-aot/stock-spu/spu/manifest.json"), /invalid RPCS3_SPU_AOT_BUNDLE/);
    await writeFile(inventoryPath, JSON.stringify({ ...inventory, spu: null }));
    await assert.rejects(replayTitleBundles(publicDir, directory), /invalid RPCS3_SPU_AOT_BUNDLE/);
    assert.deepEqual(await replayTitleBundles(publicDir, directory, "local-aot/stock-spu/spu/manifest.json"), {
      RPCS3_PPU_AOT_BUNDLE: "local-aot/title/ppu/module-5/manifest.json",
      RPCS3_PRX_AOT_INDEX: "local-aot/title/prx.json",
    });
  } finally {
    await rm(publicDir, { recursive: true, force: true });
  }
});

const state = "/opfs/rpcs3/savestates/game.SAVESTAT.zst";
const entries = [{ frame: 1, digital1: 8 }, { frame: 12, digital1: 0 }, { frame: 80, digital1: 8 }];
const saved = {
  ok: true, gameplayFlips: 10, finalFlip: 12,
  savestateBytes: 500, savestatePath: state,
};
const restored = { ...saved, savestatePath: undefined, savestateBytes: 0, checkpointDiagnostic: true, checkpointFlip: 4600 };

test("repeating a diagnostic keeps the original input origin and skips report lookup", async () => {
  const checkpoint = await replayCheckpoint({
    ...restored, checkpointPath: state, inputTrace: "/missing-empty-trace.json", traceEntries: 0,
  }, false, assert.fail);
  assert.deepEqual(checkpoint, { game: state, flip: 4600 });
  assert.deepEqual(checkpointInputs(entries, 0), entries);
});

test("legacy diagnostic recovers only its state path and leaves unknown origin unknown", async () => {
  const checkpoint = await replayCheckpoint({ ...restored, checkpointFlip: undefined, report: "report.json" }, true,
    async (report) => { assert.equal(report, "report.json"); return state; });
  assert.deepEqual(checkpoint, { game: state, flip: undefined });
});

test("advances input and held state only for a newly saved checkpoint", async () => {
  const next = await replayCheckpoint({ ...restored, ...saved });
  assert.equal(next.flip, 4612);
  assert.deepEqual(checkpointInputs(entries, 12), [{ frame: 0, digital1: 0 }, { frame: 68, digital1: 8 }]);
  assert.equal((await replayCheckpoint(saved)).flip, 12);
});

test("restores a valid capture made before the draw threshold", async () => {
  const checkpoint = await replayCheckpoint({
    ...saved, runtimeOk: true, ok: false, gameplayFlips: 0,
  });
  assert.deepEqual(checkpoint, { game: state, flip: 12 });
  await assert.rejects(replayCheckpoint({ ...restored, gameplayFlips: 0 }));
});

test("rejects missing or failed checkpoints", async () => {
  await assert.rejects(replayCheckpoint({ ...saved, runtimeOk: false }));
  await assert.rejects(replayCheckpoint({ ...restored, checkpointPath: "/opfs/games/disc.iso" }));
  await assert.rejects(replayCheckpoint({ ...restored, checkpointDiagnostic: false }));
});

test("live FPS uses only sampled draws and ignores warmup, repeated progress and the tail", () => {
  const sample = checkpointPreview(13, 102, 300);
  const progress = (flip, draws, ms) => sample(`[rpcs3-progress] flip=${flip} captures=${flip} draws=${draws} wgsl=0`, ms);
  assert.equal(progress(2, 1168, 12978), undefined);
  assert.equal(progress(12, 12808, 14411), undefined);
  assert.equal(progress(20, 22120, 14800), undefined);
  assert.equal(progress(22, 24448, 14911).fps, 20);
  assert.equal(progress(24, 26776, 15000), undefined);
  assert.equal(progress(42, 12809, 15770), undefined);
  assert.equal(progress(42, 47728, 15771).fps.toFixed(2), "22.06");
  assert.equal(progress(42, 47728, 15780), undefined);
  assert.equal(progress(102, 117568, 18144).fps.toFixed(2), "24.11");
  assert.equal(progress(104, 119896, 18225), undefined);
});
