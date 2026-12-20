import assert from "node:assert/strict";
import { spawnSync } from "node:child_process";
import { mkdir, mkdtemp, rm, writeFile } from "node:fs/promises";
import { tmpdir } from "node:os";
import path from "node:path";
import test from "node:test";
import { fileURLToPath } from "node:url";
import { checkpointInputs, checkpointPreview, matchedCheckpointWindow, replayCheckpoint, replayTitleBundles } from "./replay-checkpoint.mjs";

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
  assert.equal((await replayCheckpoint({ ...saved, savestateFlip: 13 })).flip, 13);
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

test("matches the measured window using the actual checkpoint clock", () => {
  const cold = { runtimeOk: true, lastGameplayFlip: 5412, gameplayFlips: 600 };
  assert.deepEqual(matchedCheckpointWindow(cold, 4803), { firstFlip: 10, endFlip: 609, flips: 600 });
  assert.throws(() => matchedCheckpointWindow(cold, 4812), /after the checkpoint/);
  assert.throws(() => matchedCheckpointWindow({ ...cold, checkpointDiagnostic: true }, 4803), /cold gameplay window/);
});

test("compares a checkpoint presentation at the same absolute flip and rejects shifted input", async () => {
  const directory = await mkdtemp(path.join(tmpdir(), "rpcs3-checkpoint-presentation-"));
  const coldPath = path.join(directory, "cold.json");
  const restoredPath = path.join(directory, "restored.json");
  const coldTrace = path.join(directory, "cold-trace.json");
  const restoredTrace = path.join(directory, "restored-trace.json");
  const compare = fileURLToPath(new URL("./compare-checkpoint-presentation.mjs", import.meta.url));
  const presentationHash = { frame: 30, width: 1280, height: 720, sha256: "a".repeat(64) };
  const replay = { runtimeOk: true, stoppedCleanly: true, replayInputVerified: true,
    inputEntriesDue: 2, ppuInstructions: 0, spuInstructions: 0 };
  const entries = [{ frame: 9, digital2: 0 }, { frame: 24, digital2: 64 }];
  try {
    await writeFile(coldTrace, JSON.stringify({ entries }));
    await writeFile(coldPath, JSON.stringify({ ...replay, inputTrace: coldTrace, finalFlip: 31, presentationHash }));
    await writeFile(restoredPath, JSON.stringify({
      ...replay, inputTrace: restoredTrace, checkpointDiagnostic: true, checkpointFlip: 20, finalFlip: 10,
      presentationHash: { ...presentationHash, frame: 10 },
    }));
    const run = () => spawnSync(process.execPath, [compare, coldPath, restoredPath], { encoding: "utf8" });
    await writeFile(restoredTrace, JSON.stringify({ entries: checkpointInputs(entries, 20) }));
    const matched = run();
    assert.equal(matched.status, 0, matched.stderr);
    assert.equal(JSON.parse(matched.stdout).presentationMatches, true);

    await writeFile(restoredTrace, JSON.stringify({ entries: [{ frame: 0 }, { frame: 5, digital2: 64 }] }));
    const shifted = run();
    assert.equal(shifted.status, 1, shifted.stderr);
    assert.equal(JSON.parse(shifted.stdout).inputScheduleMatches, false);

    const coldSummary = { ...replay, inputTrace: coldTrace, finalFlip: 31, presentationHash,
      padDelivery: [{ requested: entries[1], firstReport: entries[1] }] };
    const restoredInput = { frame: 4, digital2: 64 };
    const restoredSummary = { ...replay, inputTrace: restoredTrace, checkpointDiagnostic: true,
      checkpointFlip: 20, finalFlip: 10, presentationHash: { ...presentationHash, frame: 10 } };
    await writeFile(restoredTrace, JSON.stringify({ entries: checkpointInputs(entries, 20) }));
    await writeFile(coldPath, JSON.stringify(coldSummary));
    await writeFile(restoredPath, JSON.stringify({ ...restoredSummary, padDelivery: [
      { requested: { frame: 0 }, firstReport: { frame: 1 } },
      { requested: restoredInput, firstReport: restoredInput },
    ] }));
    const delivered = run();
    assert.equal(delivered.status, 0, delivered.stderr);
    assert.deepEqual(JSON.parse(delivered.stdout).padDelivery, { matched: 1, unobserved: 0, mismatched: 0 });

    await writeFile(restoredPath, JSON.stringify({ ...restoredSummary, padDelivery: [
      { requested: restoredInput, firstReport: { ...restoredInput, frame: 5 } },
    ] }));
    const delayed = run();
    assert.equal(delayed.status, 1, delayed.stderr);
    const difference = JSON.parse(delayed.stdout);
    assert.equal(difference.inputScheduleMatches, true);
    assert.equal(difference.padDelivery.mismatched, 1);
    assert.equal(difference.padDelivery.firstDifference.restored.packet.frame, 25);
  } finally {
    await rm(directory, { recursive: true, force: true });
  }
});
