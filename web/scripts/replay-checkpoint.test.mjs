import assert from "node:assert/strict";
import test from "node:test";
import { checkpointInputs, checkpointPreview, replayCheckpoint } from "./replay-checkpoint.mjs";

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
