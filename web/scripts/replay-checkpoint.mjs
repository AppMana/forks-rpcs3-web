import { execFile } from "node:child_process";
import { readFile } from "node:fs/promises";
import { fileURLToPath } from "node:url";
import { promisify } from "node:util";

const isState = (file) => typeof file === "string" && /\.SAVESTAT(?:\.zst)?$/i.test(file);

// Older restores recorded the input path only in the hardware report.
async function previousTarget(report) {
  const query = fileURLToPath(new URL("./query-profile.mjs", import.meta.url));
  const { stdout } = await promisify(execFile)(process.execPath, [query, report, "--replay-options"]);
  return JSON.parse(stdout).target;
}

export async function replayCheckpoint(summary, explicitTrace, lookup = previousTarget) {
  const capture = summary.savestateBytes > 0 && isState(summary.savestatePath);
  const repeat = summary.checkpointDiagnostic === true;
  if (!(summary.runtimeOk ?? summary.ok) || !(summary.gameplayFlips > 0) || (!capture && !repeat)) {
    throw new Error("Expected successful gameplay from a saved state or a run that wrote one");
  }
  const game = capture ? summary.savestatePath : summary.checkpointPath ??
    (summary.report ? await lookup(summary.report) : undefined);
  if (!isState(game)) throw new Error("Could not identify the input savestate for this replay");

  // A repeated restore starts at the same guest frame. Only a new save
  // advances the checkpoint and consumes part of its input schedule.
  const advance = capture ? summary.finalFlip ?? summary.lastGameplayFlip : 0;
  const origin = repeat ? summary.checkpointFlip : 0;
  const flip = Number.isSafeInteger(origin) && Number.isSafeInteger(advance) ? origin + advance : undefined;
  if (explicitTrace || !summary.inputTrace || summary.traceEntries === 0) return { game, flip };
  const { entries } = JSON.parse(await readFile(summary.inputTrace, "utf8"));
  return { game, flip, entries: checkpointInputs(entries, advance) };
}

export function checkpointInputs(entries, advance) {
  if (!advance) return entries;
  const held = entries.findLast(({ frame }) => frame <= advance);
  const remaining = entries.filter(({ frame }) => frame > advance)
    .map((entry) => ({ ...entry, frame: entry.frame - advance }));
  if (held) remaining.unshift({ ...held, frame: 0 });
  return remaining;
}

// Console delivery timestamps provide early feedback while Chrome is running.
// Never use these estimates for the final worker-timestamp FPS or pass/fail.
export function checkpointPreview(startFlip, endFlip, minimumDraws) {
  let start;
  let lastFlip;
  return (line, now) => {
    const match = line.match(/^\[rpcs3-progress\] flip=(\d+) captures=\d+ draws=(\d+)\b/);
    if (!match) return;
    const flip = Number(match[1]);
    const draws = Number(match[2]);
    if (flip < startFlip - 1 || flip > endFlip) return;
    if (!start) {
      start = { flip, draws, now };
      lastFlip = flip;
      return;
    }
    if (flip <= lastFlip) return;
    const count = flip - start.flip;
    // Give the first estimate after ten flips, then at 30-flip boundaries.
    const next = lastFlip === start.flip ? 10 : (Math.floor((lastFlip - start.flip) / 30) + 1) * 30;
    if (count < next && flip !== endFlip) return;
    if (now <= start.now || draws - start.draws < minimumDraws * count) return;
    lastFlip = flip;
    return { flip, count, fps: 1000 * count / (now - start.now) };
  };
}
