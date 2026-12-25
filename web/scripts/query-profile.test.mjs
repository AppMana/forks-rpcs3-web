import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { mkdtemp, rm, writeFile } from "node:fs/promises";
import { tmpdir } from "node:os";
import { join } from "node:path";
import test from "node:test";

test("report FPS prefers the runner summary and labels both windows", async t => {
  const directory = await mkdtemp(join(tmpdir(), "rpcs3-query-profile-"));
  t.after(() => rm(directory, { recursive: true, force: true }));
  const report = join(directory, "report.json");
  const frames = Array.from({ length: 4 }, (_, i) => ({
    emuFlipId: i + 1, hostTimeMs: (i + 1) * 35.7, spuInstructions: 0, ppuInstructions: 0,
    directStats: { draws: (i + 1) * 1000 },
  }));
  await writeFile(report, JSON.stringify({ result: { ok: true, frames } }));
  await writeFile(join(directory, "gameplay-summary.json"), JSON.stringify({
    fps: 26.76, gameplayFlips: 1935, msPerFrame: { unobserved: 106 },
  }));
  const query = new URL("./query-profile.mjs", import.meta.url);
  const result = JSON.parse(execFileSync(process.execPath, [query.pathname, report], { encoding: "utf8" }));
  assert.equal(result.gameplayFps, 26.76);
  assert.equal(result.reportGameplayFps, 28.01);
  assert.equal(result.summaryUnobservedFlips, 106);
  assert.match(result.fpsSource, /gameplay-summary\.json/);
});

test("report without a sibling summary keeps its own FPS", async t => {
  const directory = await mkdtemp(join(tmpdir(), "rpcs3-query-profile-"));
  t.after(() => rm(directory, { recursive: true, force: true }));
  const report = join(directory, "report.json");
  const frames = Array.from({ length: 4 }, (_, i) => ({
    emuFlipId: i + 1, hostTimeMs: (i + 1) * 40, spuInstructions: 0, ppuInstructions: 0,
    directStats: { draws: (i + 1) * 1000 },
  }));
  await writeFile(report, JSON.stringify({ result: { ok: true, frames } }));
  const query = new URL("./query-profile.mjs", import.meta.url);
  const result = JSON.parse(execFileSync(process.execPath, [query.pathname, report], { encoding: "utf8" }));
  assert.equal(result.fpsSource, undefined);
  assert.ok(result.gameplayFps > 0);
});
