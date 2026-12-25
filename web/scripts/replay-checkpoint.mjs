import { execFile } from "node:child_process";
import { readFile } from "node:fs/promises";
import path from "node:path";
import { fileURLToPath } from "node:url";
import { promisify } from "node:util";

const isState = (file) => typeof file === "string" && /\.SAVESTAT(?:\.zst)?$/i.test(file);

export async function replayTitleBundles(publicDir, directory, spuBundle) {
  const titleDir = path.resolve(publicDir, directory);
  const titlePath = path.relative(publicDir, titleDir);
  if (!titlePath || titlePath === ".." || titlePath.startsWith(`..${path.sep}`) || path.isAbsolute(titlePath)) {
    throw new Error("RPCS3_TITLE_AOT_DIR must identify a build directory under web/public");
  }
  const inventory = JSON.parse(await readFile(path.join(titleDir, "inventory.json"), "utf8"));
  const bundles = {
    RPCS3_PPU_AOT_BUNDLE: inventory.ppu,
    RPCS3_SPU_AOT_BUNDLE: inventory.spu,
    RPCS3_PRX_AOT_INDEX: inventory.prx,
    ...(Array.isArray(inventory.executables) && inventory.executables.length > 0
      ? { RPCS3_PPU_EXEC_INVENTORY: "inventory.json" } : {}),
  };
  // A PPU-only build has no SPU path relative to this inventory. Keep an
  // explicitly supplied SPU bundle in the replay environment.
  if (inventory.spu === null && spuBundle) delete bundles.RPCS3_SPU_AOT_BUNDLE;
  return Object.fromEntries(Object.entries(bundles).map(([setting, entry]) => {
    if (typeof entry !== "string" || !entry || path.posix.isAbsolute(entry) || entry.includes("\\") || entry.split("/").includes("..")) {
      throw new Error(`Title inventory has an invalid ${setting} path`);
    }
    return [setting, path.posix.join(titlePath.split(path.sep).join("/"), entry)];
  }));
}

// Older restores recorded the input path only in the hardware report.
async function previousTarget(report) {
  const query = fileURLToPath(new URL("./query-profile.mjs", import.meta.url));
  const { stdout } = await promisify(execFile)(process.execPath, [query, report, "--replay-options"]);
  return JSON.parse(stdout).target;
}

export async function replayCheckpoint(summary, explicitTrace, lookup = previousTarget) {
  const capture = summary.savestateBytes > 0 && isState(summary.savestatePath);
  const repeat = summary.checkpointDiagnostic === true;
  if (!(summary.runtimeOk ?? summary.ok) || (!capture && (!repeat || !(summary.gameplayFlips > 0)))) {
    throw new Error("Expected a successful savestate capture or gameplay replay");
  }
  const game = capture ? summary.savestatePath : summary.checkpointPath ??
    (summary.report ? await lookup(summary.report) : undefined);
  if (!isState(game)) throw new Error("Could not identify the input savestate for this replay");

  // A repeated restore starts at the same guest frame. Only a new save
  // advances the checkpoint and consumes part of its input schedule.
  const advance = capture ? summary.savestateFlip ?? summary.finalFlip ?? summary.lastGameplayFlip : 0;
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

export function matchedCheckpointWindow(cold, checkpointFlip) {
  const endFlip = cold.lastGameplayFlip - checkpointFlip;
  const firstFlip = endFlip - cold.gameplayFlips + 1;
  if (!cold.runtimeOk || cold.checkpointDiagnostic ||
    !Number.isSafeInteger(checkpointFlip) || checkpointFlip < 1 ||
    !Number.isSafeInteger(cold.lastGameplayFlip) || !Number.isSafeInteger(cold.gameplayFlips) ||
    cold.gameplayFlips < 1 || firstFlip < 2) {
    throw new Error("Expected a successful cold gameplay window after the checkpoint");
  }
  return { firstFlip, endFlip, flips: cold.gameplayFlips };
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
