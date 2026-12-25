// Gameplay-sequence runner: boots LBP2 via the hardware-acceptance lane, replays a
// deterministic intro-skip trace, and reports the gameplay FPS from the first heavy draw interval.
// Capture with RPCS3_SAVE_STATE=1, then run with --resume <gameplay-summary.json>.
// Resume uses 50 warmup flips followed by 600 measured flips unless overridden.
// --quick <gameplay-summary.json> samples 30 flips after 12 warmup flips without PNG capture.
// Add --match-cold-window <gameplay-summary.json> to replay the same absolute gameplay window.
// The summary may come from either a new save or a previous checkpoint replay.
// Set RPCS3_QUICK_WARMUP and RPCS3_QUICK_FLIPS to change the sample.
// --probe <gameplay-summary.json> checks three 3D intervals after the initial
// flip. This includes renderer startup, so it intentionally has no FPS verdict.
// RPCS3_TITLE_AOT_DIR selects all bundles from an inventory under web/public.
// RPCS3_GAMEPLAY_MIN_DRAW_COVERAGE requires this fraction of measured flips
// to have an individually observed interval at or above the draw threshold.
import { spawn } from "node:child_process";
import { mkdir, readFile, writeFile } from "node:fs/promises";
import { homedir } from "node:os";
import path from "node:path";
import { percentile } from "./performance-metrics.mjs";
import { descriptorTimeline } from "./descriptor-timeline.mjs";
import { fileURLToPath } from "node:url";
import { matchedCheckpointWindow, replayCheckpoint, replayTitleBundles } from "./replay-checkpoint.mjs";

const here = path.dirname(fileURLToPath(import.meta.url));
const root = path.resolve(here, "..");
const startedAt = performance.now();
const runId = `gameplay-${new Date().toISOString().replace(/[:.]/g, "-")}`;
const out = path.resolve(process.env.RPCS3_OUT || path.join(root, "test-results", "gameplay-sequence", runId));
const replayKeys = [
  "WEB_URL", "CHROME_PROFILE", "CORE", "STRICT_AOT", "PPU_AOT_BUNDLE", "PRX_AOT_INDEX", "PPU_EXEC_INVENTORY",
  "PPU_RETURN_DISPATCH", "PPU_INLINE_WRITES",
  "SPU_AOT_BUNDLE", "SPU_AOT_REGIONS", "SPU_DISPATCH_CACHE", "SPU_EXECUTION_SLICES", "SPU_WGSL", "SPU_WGSL_MIN_PREFIX",
  "SPU_SINGLE_BLOCK",
  "ACCURATE_SPU_DMA", "SPU_MLAA_MODE", "SPURS_JOB_CHAIN_HLE", "SPURS_HANDLER_HLE", "SPURS_FIRMWARE_AOT", "FIBER_CONTEXT_HLE", "DIRECT_RENDERER",
  "DIRECT_BIND_CACHE", "DIRECT_SUBMIT_DRAWS", "READ_COLOR_BUFFERS", "PRESENTATION_YIELD", "CLOCK_SCALE", "RESOLUTION_SCALE",
].map((key) => `RPCS3_${key}`);
const probe = process.argv.includes("--probe");
const quick = process.argv.includes("--quick");
const matchIndex = process.argv.indexOf("--match-cold-window");
if (matchIndex >= 0 && (!quick || probe || !process.argv[matchIndex + 1]))
  throw new Error("--match-cold-window requires a cold gameplay summary and --quick");
const resumeIndex = process.argv.indexOf(probe ? "--probe" : quick ? "--quick" : "--resume");
let checkpointFlip;
let checkpointInput;
if (resumeIndex >= 0) {
  const filename = process.argv[resumeIndex + 1];
  if (!filename) throw new Error("Expected a gameplay-summary.json after --resume, --quick or --probe");
  const saved = JSON.parse(await readFile(filename, "utf8"));
  const checkpoint = await replayCheckpoint(saved, process.env.RPCS3_INPUT_TRACE);
  for (const key of replayKeys) {
    if (typeof saved.replayOptions?.[key] === "string") process.env[key] ??= saved.replayOptions[key];
  }
  process.env.RPCS3_GAME = checkpoint.game;
  checkpointFlip = checkpoint.flip;
  checkpointInput = checkpoint.entries;
  if (probe) {
    if (Number(process.env.RPCS3_GAMEPLAY_MIN_FPS) > 0) {
      throw new Error("Use --quick or --resume to measure an FPS target");
    }
    Object.assign(process.env, {
      RPCS3_FRAMES: "4", RPCS3_GAMEPLAY_START_FLIP: "2", RPCS3_GAMEPLAY_END_FLIP: "4",
      RPCS3_GAMEPLAY_MIN_FLIPS: "3", RPCS3_STRICT_AOT: "1",
    });
    process.env.RPCS3_CAPTURE_RGBA ??= "0";
  } else if (quick) {
    if (matchIndex >= 0) {
      const cold = JSON.parse(await readFile(process.argv[matchIndex + 1], "utf8"));
      const { firstFlip, endFlip, flips } = matchedCheckpointWindow(cold, checkpointFlip);
      Object.assign(process.env, {
        RPCS3_FRAMES: String(endFlip), RPCS3_GAMEPLAY_START_FLIP: String(firstFlip),
        RPCS3_GAMEPLAY_END_FLIP: String(endFlip), RPCS3_GAMEPLAY_MIN_FLIPS: String(flips),
      });
      if (cold.presentationHash?.frame === cold.lastGameplayFlip) {
        process.env.RPCS3_PRESENTATION_HASH_FRAME = String(endFlip);
        if (process.env.RPCS3_CAPTURE_RGBA === "1")
          process.env.RPCS3_CAPTURE_EVERY ??= String(endFlip);
      }
    }
    const warmup = Number(process.env.RPCS3_QUICK_WARMUP ?? 12);
    const sample = Number(process.env.RPCS3_QUICK_FLIPS ?? 30);
    if (!Number.isSafeInteger(warmup) || warmup < 1 || !Number.isSafeInteger(sample) || sample < 1) {
      throw new Error("Quick replay needs positive warmup and sample flip counts");
    }
    process.env.RPCS3_GAMEPLAY_START_FLIP ??= String(warmup + 1);
    const start = Number(process.env.RPCS3_GAMEPLAY_START_FLIP);
    process.env.RPCS3_FRAMES ??= process.env.RPCS3_GAMEPLAY_END_FLIP ?? String(start + sample - 1);
    const end = Number(process.env.RPCS3_GAMEPLAY_END_FLIP ?? process.env.RPCS3_FRAMES);
    if (start < 2 || end < start || !Number.isSafeInteger(end) || end > 20_000) {
      throw new Error("Quick replay needs a warmup flip and a nonempty window within the 20,000 flip capture limit");
    }
    process.env.RPCS3_GAMEPLAY_MIN_FLIPS ??= String(end - start + 1);
    process.env.RPCS3_CAPTURE_RGBA ??= "0";
    process.env.RPCS3_STRICT_AOT ??= "1";
  } else if (process.env.RPCS3_FRAMES === undefined && process.env.RPCS3_GAMEPLAY_START_FLIP === undefined &&
      process.env.RPCS3_GAMEPLAY_END_FLIP === undefined) {
    process.env.RPCS3_GAMEPLAY_START_FLIP ??= "51";
    process.env.RPCS3_GAMEPLAY_END_FLIP ??= "650";
    process.env.RPCS3_GAMEPLAY_MIN_FLIPS ??= "600";
  }
}
const game = process.env.RPCS3_GAME
  || "/opfs/games/LittleBigPlanet 2 - Special Edition (USA) (En,Fr,Es,Pt).iso/LittleBigPlanet 2 - Special Edition (USA) (En,Fr,Es,Pt).iso";
const restoring = /\.SAVESTAT(?:\.zst)?$/i.test(game);
const frames = Number(process.env.RPCS3_FRAMES || (restoring ? 650 : 5300));
const anchorDpf = Number(process.env.RPCS3_GAMEPLAY_ANCHOR_DPF); // defaults below
const gameplayStartFlip = Number(process.env.RPCS3_GAMEPLAY_START_FLIP ?? 0);
const gameplayEndFlip = process.env.RPCS3_GAMEPLAY_END_FLIP === undefined ? Infinity : Number(process.env.RPCS3_GAMEPLAY_END_FLIP);
const menuRetryUntil = Number(process.env.RPCS3_GAMEPLAY_MENU_RETRY_UNTIL ?? 3340);
const minimumFps = Number(process.env.RPCS3_GAMEPLAY_MIN_FPS ?? 0);
const minimumDrawCoverage = Number(process.env.RPCS3_GAMEPLAY_MIN_DRAW_COVERAGE ?? 0);
if (!Number.isFinite(minimumDrawCoverage) || minimumDrawCoverage < 0 || minimumDrawCoverage > 1) {
  throw new Error("RPCS3_GAMEPLAY_MIN_DRAW_COVERAGE must be between 0 and 1");
}
const minimumGameplayFlips = Number(process.env.RPCS3_GAMEPLAY_MIN_FLIPS ?? 1);
if (!Number.isSafeInteger(gameplayStartFlip) || gameplayStartFlip < 0) {
  throw new Error("Expected a nonnegative gameplay start flip");
}
if (gameplayEndFlip !== Infinity && (!Number.isSafeInteger(gameplayEndFlip) || gameplayEndFlip <= gameplayStartFlip || gameplayEndFlip > frames)) {
  throw new Error("Expected the gameplay end flip to follow the start flip and fit in the replay");
}
if (!Number.isSafeInteger(menuRetryUntil) || menuRetryUntil < 3340 || menuRetryUntil > Math.max(frames, 3340)) {
  throw new Error("Expected menu retries to end between flip 3340 and the end of the replay");
}
if (!Number.isFinite(minimumFps) || minimumFps < 0 ||
    !Number.isSafeInteger(minimumGameplayFlips) || minimumGameplayFlips < 1) {
  throw new Error("Expected a nonnegative minimum FPS and a positive integer minimum gameplay flip count");
}
// GPU readback and PNG capture perturb the frame time measured by the FPS gate.
const captureRgba = process.env.RPCS3_CAPTURE_RGBA ?? (minimumFps > 0 ? "0" : "1");
const captureEvery = Number(process.env.RPCS3_CAPTURE_EVERY ?? (captureRgba === "1" ? 60 : 0));
const url = process.env.RPCS3_WEB_URL || "http://127.0.0.1:4175";
const profile = process.env.RPCS3_CHROME_PROFILE || path.join(homedir(), ".cache", "rpcs3-web-chrome-profile");
// Default lane: the monolithic static LBP2 build in strict JSPI mode against
// the local vite server. Env vars still override every piece of this.
if (!process.env.RPCS3_TITLE_AOT_DIR && !process.env.RPCS3_CORE_URL) {
  process.env.RPCS3_CORE_URL ??= "./core/static-lbp2-m64/rpcs3-lbp2-m64.mjs";
  process.env.RPCS3_PRX_AOT_INDEX ??= "firmware-wasm-m64/index.json";
}
process.env.RPCS3_STRICT_AOT ??= "1";

// Deterministic, frame-indexed intro skip. Cross (digital2 0x40) pulses through the
// movie/menu; a single START (digital1 0x08) confirms the level. All pad fields are 0..255 so the
// input protocol stays valid, and the whole trace is replayed on exact guest frames.
const entries = [];
const cross = 0x40;
const start = 0x08;
const neutral = 128;
const padAt = (frame, digital1 = 0, digital2 = 0) =>
  ({ frame, digital1, digital2, leftX: neutral, leftY: neutral, rightX: neutral, rightY: neutral });
for (let frame = 20; frame < 3000; frame += 90) {
  entries.push(padAt(frame, 0, cross), padAt(frame + 8));
}
entries.push(padAt(3300, start), padAt(3340));
for (let frame = 3380; frame + 48 <= menuRetryUntil; frame += 90) {
  entries.push(padAt(frame + 40, 0, cross), padAt(frame + 48));
}
// Opt-in active-play extension: after the level starts, keep the
// character moving (stick sweeps and jump pulses) so the 3D scene
// stays in active play instead of idling at neutral sticks. This is
// what lets a run reach thousands of active 3D flips; the default
// trace above is unchanged for comparability with older runs.
const activeUntil = Number(process.env.RPCS3_TRACE_ACTIVE_UNTIL ?? 0);
for (let frame = 3400; frame + 60 <= activeUntil; frame += 120) {
  entries.push(
    { frame, digital1: 0, digital2: 0, leftX: 255, leftY: neutral, rightX: neutral, rightY: neutral },
    { frame: frame + 30, digital1: 0, digital2: cross, leftX: 255, leftY: neutral, rightX: neutral, rightY: neutral },
    { frame: frame + 38, digital1: 0, digital2: 0, leftX: 255, leftY: neutral, rightX: neutral, rightY: neutral },
    { frame: frame + 60, digital1: 0, digital2: 0, leftX: 0, leftY: neutral, rightX: neutral, rightY: neutral },
    { frame: frame + 90, digital1: 0, digital2: 0, leftX: neutral, leftY: neutral, rightX: neutral, rightY: neutral },
  );
}

const tracePath = path.join(out, "trace.json");
const explicitTrace = process.env.RPCS3_INPUT_TRACE;
const replayInputs = explicitTrace ? JSON.parse(await readFile(explicitTrace, "utf8")).entries
  : restoring ? (checkpointInput ?? []) : entries;
await mkdir(out, { recursive: true });
await writeFile(tracePath, JSON.stringify({ schema: 1, target: "LittleBigPlanet 2 - Special Edition", entries: replayInputs }) + "\n");

const env = {
  ...process.env,
  RPCS3_REPLAY_MODE: probe ? "probe" : quick ? "quick" : restoring ? "restore" : "full",
  RPCS3_WEB_URL: url,
  RPCS3_CHROME_PROFILE: profile,
  RPCS3_FRAMES: String(frames),
  RPCS3_CAPTURE_RGBA: captureRgba,
  RPCS3_CAPTURE_EVERY: String(captureEvery),
  RPCS3_CORE: process.env.RPCS3_CORE || "jspi",
  ...(process.env.RPCS3_SPU_EXECUTION_SLICES ? { RPCS3_SPU_EXECUTION_SLICES: process.env.RPCS3_SPU_EXECUTION_SLICES } : {}),
  RPCS3_CLOCK_SCALE: process.env.RPCS3_CLOCK_SCALE || "100",
  RPCS3_READBACK: process.env.RPCS3_READBACK || "0",
  RPCS3_INPUT_TRACE: tracePath,
  ...(process.env.RPCS3_CPU_PROFILE ? { RPCS3_CPU_PROFILE: process.env.RPCS3_CPU_PROFILE } : {}),
  RPCS3_TIMEOUT_MS: String(process.env.RPCS3_TIMEOUT_MS || 1_500_000),
  RPCS3_PACKET_TIMEOUT_MS: String(process.env.RPCS3_PACKET_TIMEOUT_MS || (restoring ? 10_000 : 25_000)),
  RPCS3_STALL_TIMEOUT_MS: process.env.RPCS3_STALL_TIMEOUT_MS ?? "40000",
  RPCS3_PROGRESS_EVERY: process.env.RPCS3_PROGRESS_EVERY || (probe || quick ? "2" : "30"),
};

const reportPath = path.join(out, "report.json");
if (process.env.RPCS3_TITLE_AOT_DIR) {
  Object.assign(env, await replayTitleBundles(path.join(root, "public"), process.env.RPCS3_TITLE_AOT_DIR, env.RPCS3_SPU_AOT_BUNDLE));
}
const runner = path.join(here, "run-hardware-acceptance.mjs");
console.log(`booting ${game} (${frames} frames, trace ${env.RPCS3_INPUT_TRACE}) -> ${reportPath}`);
const child = spawn(process.execPath, [runner, game, reportPath], { env, stdio: "inherit" });
const { code, signal } = await new Promise((resolve, reject) => {
  child.once("exit", (code, signal) => resolve({ code, signal }));
  child.once("error", reject);
});

// Use draw density to locate gameplay, then count every elapsed interval through the end.
const gameplayAnchor = Number.isFinite(anchorDpf) && anchorDpf > 0 ? anchorDpf : 300;
const report = await readFile(reportPath, "utf8").then(JSON.parse, (error) => {
  if (error.code !== "ENOENT" || code === 0) throw error;
  return { result: { detail: `Hardware runner ${signal ? `stopped by ${signal}` : `exited with code ${code}`} before writing a report` } };
});
const list = [...(report?.result?.frames ?? report?.frames ?? [])]
  .filter((f) => Number.isFinite(f?.emuFlipId) && Number.isFinite(f?.hostTimeMs))
  .sort((a, b) => a.emuFlipId - b.emuFlipId);

const gameplay = [];
let gameplayDraws = 0;
let drawActiveIntervals = 0;
const intervals = [];
let beforeGameplay;
let firstDraw;
let maxDpf = 0;
for (let i = 1; i < list.length; i++) {
  const a = list[i - 1];
  const b = list[i];
  if (b.emuFlipId > gameplayEndFlip) break;
  const de = b.emuFlipId - a.emuFlipId;
  const dt = b.hostTimeMs - a.hostTimeMs;
  if (de <= 0 || dt <= 0) continue;
  const dpf = ((b.directStats?.draws ?? 0) - (a.directStats?.draws ?? 0)) / de;
  if (dpf >= gameplayAnchor) firstDraw ??= b;
  if (dpf > maxDpf) maxDpf = dpf;
  // A sparse sample straddling the start also contains warmup flips and time.
  if (a.emuFlipId < gameplayStartFlip - 1) continue;
  if (gameplay.length || (b.emuFlipId >= gameplayStartFlip && dpf >= gameplayAnchor)) {
    beforeGameplay ??= a;
    gameplayDraws += dpf * de;
    gameplay.push({ emuFlipId: b.emuFlipId, hostTimeMs: b.hostTimeMs, dpf });
    if (de === 1) {
      intervals.push(dt);
      if (dpf >= gameplayAnchor) drawActiveIntervals++;
    }
  }
}

const lastGameplay = gameplay.at(-1);
const gameplayFlips = lastGameplay ? lastGameplay.emuFlipId - beforeGameplay.emuFlipId : 0;
const gameplayElapsedMs = lastGameplay ? lastGameplay.hostTimeMs - beforeGameplay.hostTimeMs : 0;
// Chrome's presented-frame clock (rAF timestamps paired with presented counts,
// recorded by the page) is the browser's own frame model: prefer it when it
// covers the window. Each interval is spread over the frames presented in it.
const chromeFrames = [...(report?.result?.chromeFrames ?? report?.chromeFrames ?? [])]
  .filter((f) => Number.isFinite(f?.t) && Number.isSafeInteger(f?.presented))
  .sort((a, b) => a.t - b.t);
let chromeIntervals = [];
if (lastGameplay && chromeFrames.length) {
  const inWindow = chromeFrames.filter((f) => f.presented > beforeGameplay.emuFlipId && f.presented <= lastGameplay.emuFlipId);
  for (let i = 1; i < inWindow.length; i++) {
    const presented = inWindow[i].presented - inWindow[i - 1].presented;
    const dt = inWindow[i].t - inWindow[i - 1].t;
    if (presented > 0 && dt > 0) {
      const perFrame = dt / presented;
      for (let k = 0; k < presented; k++) chromeIntervals.push(perFrame);
    }
  }
  if (chromeIntervals.length < gameplayFlips * 0.95) chromeIntervals = [];
}
// Per-flip engine timings (RPCS3_FRAME_TIMING) cover every flip; the retained
// presented-frame records above only yield intervals where two records happen
// to be one flip apart, which biases percentiles away from stalled flips.
// When the timed flips cover the gameplay window, percentiles come from them.
const timedFlips = [...(report?.result?.flipTimings ?? report?.flipTimings ?? [])]
  .filter((f) => Number.isFinite(f?.emuFlipId) && Number.isFinite(f?.hostTimeMs))
  .sort((a, b) => a.emuFlipId - b.emuFlipId);
let timedIntervals = [];
if (lastGameplay && timedFlips.length) {
  const inWindow = timedFlips.filter((f) => f.emuFlipId > beforeGameplay.emuFlipId && f.emuFlipId <= lastGameplay.emuFlipId);
  for (let i = 1; i < inWindow.length; i++) {
    if (inWindow[i].emuFlipId === inWindow[i - 1].emuFlipId + 1) {
      const dt = inWindow[i].hostTimeMs - inWindow[i - 1].hostTimeMs;
      if (dt > 0) timedIntervals.push(dt);
    }
  }
  // Require near-complete coverage; a partial timed set is the same bias.
  if (timedIntervals.length < gameplayFlips * 0.95) timedIntervals = [];
}
const percentileIntervals = chromeIntervals.length ? chromeIntervals : timedIntervals.length ? timedIntervals : intervals;
const pct = q => percentile(percentileIntervals, q);
const mean = gameplayFlips ? gameplayElapsedMs / gameplayFlips : null;
const fps = probe || mean === null ? null : 1000 / mean;
const drawCoverage = gameplayFlips ? drawActiveIntervals / gameplayFlips : 0;
const meetsGameplayTarget = gameplayFlips >= minimumGameplayFlips && drawCoverage >= minimumDrawCoverage && (probe
  ? beforeGameplay?.emuFlipId === 1 && gameplay.length === 3 &&
    gameplay.every(({ emuFlipId, dpf }, index) => emuFlipId === index + 2 && dpf >= gameplayAnchor)
  : fps !== null && fps >= minimumFps);
const ppuInstructions = report.summary?.lastPpuInstructions ?? null;
const ppuUnregisteredHleCalls = report.summary?.ppuUnregisteredHleCalls ?? null;
const spuInstructions = report.summary?.lastSpuInstructions ?? null;
const droppedPackets = report.summary?.droppedPackets ?? null;
const stoppedCleanly = report.summary?.shutdown?.stoppedCleanly === true;
const strictAotVerified = ppuInstructions === 0 && spuInstructions === 0 && ppuUnregisteredHleCalls === 0 &&
  droppedPackets === 0 && stoppedCleanly;
const saved = typeof report.result?.shutdown?.savestatePath === "string" &&
  report.result.shutdown.savestatePath.length > 0 && report.result.shutdown.savestateBytes > 0;
const lastProgress = report.result?.events?.findLast((event) => event.type === "runtime-progress");
const spursJobChainHleCreations = list.at(-1)?.spursJobChainHleCreations ?? null;
const spursHandlerHleEntries = list.at(-1)?.spursHandlerHleEntries ?? null;
const spursHleInitializations = list.at(-1)?.spursHleInitializations ?? null;
const spursTasksetHleCreations = list.at(-1)?.spursTasksetHleCreations ?? null;
const spursTasksetAttributeHleCreations = list.at(-1)?.spursTasksetAttributeHleCreations ?? null;
const spursHleFinalizations = list.at(-1)?.spursHleFinalizations ?? null;
const finalReplayFlip = list.at(-1)?.emuFlipId ?? 0;
const inputEntriesDue = replayInputs?.filter(({ frame }) => frame < finalReplayFlip).length ?? 0;
const inputEntriesApplied = list.at(-1)?.padScheduleApplied ?? null;
const replayInputVerified = inputEntriesDue === 0 || inputEntriesApplied >= inputEntriesDue;
const verifiedSpursControl = env.RPCS3_SPURS_JOB_CHAIN_HLE !== "0" || spursJobChainHleCreations === 0;
const verifiedSpursFirmwareControl = env.RPCS3_SPURS_FIRMWARE_AOT !== "1" || [
  spursHleInitializations, spursTasksetHleCreations, spursTasksetAttributeHleCreations,
  spursJobChainHleCreations, spursHandlerHleEntries, spursHleFinalizations,
].every(count => count === 0);
const fiberContextHle = list.at(-1)?.fiberContextHle ?? null;
const verifiedFiberControl = env.RPCS3_FIBER_CONTEXT_HLE !== "0" || fiberContextHle === 0;
const runtimeOk = code === 0 && verifiedSpursControl && verifiedSpursFirmwareControl && verifiedFiberControl && replayInputVerified &&
  (env.RPCS3_STRICT_AOT !== "1" || strictAotVerified) && (env.RPCS3_SAVE_STATE !== "1" || saved);
const wallMs = Math.round(performance.now() - startedAt);
const sampleReadyMs = lastGameplay ? Math.round(lastGameplay.hostTimeMs - performance.timeOrigin - startedAt) : undefined;
const summary = {
  ok: runtimeOk && meetsGameplayTarget,
  runtimeOk,
  spursJobChainHleCreations,
  spursHandlerHleEntries,
  spursHleInitializations,
  spursTasksetHleCreations,
  spursTasksetAttributeHleCreations,
  spursHleFinalizations,
  verifiedSpursFirmwareControl,
  runId,
  out,
  report: reportPath,
  wallMs,
  mode: env.RPCS3_REPLAY_MODE,
  checkpointDiagnostic: restoring,
  checkpointPath: restoring ? game : undefined,
  checkpointFlip,
  startup: report.acceptance?.startup,
  firstFlipMs: list.length ? Math.round(list[0].hostTimeMs - performance.timeOrigin - startedAt) : undefined,
  firstHeavyDrawMs: firstDraw ? Math.round(firstDraw.hostTimeMs - performance.timeOrigin - startedAt) : undefined,
  firstHeavyDrawFlip: firstDraw?.emuFlipId,
  firstEstimateMs: report.acceptance?.firstEstimateTimeMs === undefined ? undefined
    : Math.round(report.acceptance.firstEstimateTimeMs - performance.timeOrigin - startedAt),
  warmupMs: beforeGameplay ? Math.round(beforeGameplay.hostTimeMs - list[0].hostTimeMs) : undefined,
  sampleReadyMs,
  afterSampleMs: sampleReadyMs === undefined ? undefined : wallMs - sampleReadyMs,
  finalFlip: list.at(-1)?.emuFlipId,
  elapsedMs: report.acceptance?.elapsedMs,
  stopMs: report.summary?.shutdown?.stopMs,
  detail: report.result?.detail?.split("; events=", 1)[0].slice(0, 320),
  stall: report.result?.stall,
  lastProgress: code !== 0 && lastProgress ? {
    flip: lastProgress.workingSet?.flipCounter,
    ppuAot: lastProgress.ppuAotDispatches,
    threads: lastProgress.threads?.split("\n").filter((line) => /^(RSX |PPU .*name=main_thread )/.test(line))
      .map((line) => line.slice(0, 190)),
  } : undefined,
  traceEntries: replayInputs?.length,
  inputTrace: tracePath,
  inputEntriesDue,
  inputEntriesApplied,
  replayInputVerified,
  padDelivery: report.result?.shutdown?.padDelivery,
  gameplayFrames: gameplay.length,
  gameplayFlips,
  gameplayDraws: Math.round(gameplayDraws),
  captureErrors: report.summary?.captureErrors,
  mlaaVerification: report.summary?.mlaaVerification,
  presentationHash: report.summary?.presentationHash,
  probeFrames: probe ? gameplay.map(({ emuFlipId, dpf }) => ({ emuFlipId, drawsPerFlip: dpf })) : undefined,
  drawsPerFlip: gameplayFlips ? gameplayDraws / gameplayFlips : null,
  drawActivity: {
    thresholdPerFlip: gameplayAnchor,
    observedIntervals: intervals.length,
    intervalsAtOrAboveThreshold: drawActiveIntervals,
    coverage: drawCoverage,
  },
  gameplayElapsedMs,
  hostCpuPressure: report.acceptance?.hostCpuPressure,
  hostCpuAffinity: report.acceptance?.hostCpuAffinity,
  stretchFrames: intervals.length,
  anchorFlip: gameplay[0]?.emuFlipId ?? null,
  lastGameplayFlip: lastGameplay?.emuFlipId ?? null,
  dpfMax: Math.round(maxDpf * 10) / 10,
  drawsTotal: list.at(-1)?.directStats?.draws ?? report.summary?.lastGpu?.draws ?? 0,
  ppuInstructions,
  ppuUnregisteredHleCalls,
  spuInstructions,
  strictAotVerified,
  droppedPackets,
  stoppedCleanly,
  spuDispatchProfile: report.result?.spuDispatchProfile
    ? Object.fromEntries(Object.entries(report.result.spuDispatchProfile).filter(([key]) => key !== "descriptorTimeline")) : null,
  fiberContextHle,
  descriptorRecords: descriptorTimeline(report).length,
  accurateSpuDma: env.RPCS3_ACCURATE_SPU_DMA === undefined ? null : env.RPCS3_ACCURATE_SPU_DMA === "1",
  spuAotRegions: env.RPCS3_SPU_AOT_REGIONS !== "0",
  requestedResolutionScale: env.RPCS3_RESOLUTION_SCALE ? Number(env.RPCS3_RESOLUTION_SCALE) : null,
  recomp: report.result?.spuLlvm?.recomp ?? null,
  spuWgsl: report.result?.spuLlvm?.spuWgsl ?? null,
  spuWgslDispatches: list.at(-1)?.spuAotTable?.wgslDispatches ?? null,
  spuMlaaMode: list.at(-1)?.spuAotTable?.mlaaMode ?? null,
  spuMlaaVerified: list.at(-1)?.spuAotTable?.mlaaVerified ?? null,
  spuMlaaVerifiedByStage: list.at(-1)?.spuAotTable?.mlaaVerifiedByStage ?? null,
  spuMlaaMismatches: list.at(-1)?.spuAotTable?.mlaaMismatches ?? null,
  spuMlaaDispatches: list.at(-1)?.spuAotTable?.mlaaDispatches ?? null,
  spuWgslRegions: list.at(-1)?.spuAotTable?.wgslRegions ?? null,
  spuWgslInstructions: list.at(-1)?.spuAotTable?.wgslInstructions ?? null,
  lastGpu: report.summary?.lastGpu ?? null,
  presentationYield: report.result?.directGpu?.presentationYield ?? null,
  bindGroupCache: report.result?.directGpu?.bindGroupCache ?? null,
  framePng: captureRgba === "1" ? reportPath.replace(/\.json$/, "") + ".frame.png" : undefined,
  workerErrors: report.workerErrors ?? [],
  savestatePath: report.result?.shutdown?.savestatePath,
  savestateBytes: report.result?.shutdown?.savestateBytes,
  savestateFlip: report.result?.shutdown?.savestateFlip,
  replayOptions: Object.fromEntries(replayKeys.map((key) => [key, env[key]])),
  msPerFrame: probe ? undefined : {
    samples: percentileIntervals.length, unobserved: gameplayFlips - percentileIntervals.length,
    timingSource: chromeIntervals.length ? "chrome rAF presented frames" : timedIntervals.length ? "per-flip engine timings" : "presented-frame records",
    p50: pct(0.5), p95: pct(0.95), p99: pct(0.99), mean,
  },
  fps,
  target: { minimumFps: probe ? undefined : minimumFps, minimumGameplayFlips,
    minimumDrawCoverage,
    minimumDrawsPerFlip: probe ? gameplayAnchor : undefined, met: meetsGameplayTarget },
};
await writeFile(path.join(out, "gameplay-summary.json"), JSON.stringify(summary, null, 2) + "\n");
process.stdout.write(JSON.stringify(summary, null, 2) + "\n");
if (quick || probe) {
  const result = summary.ok ? "PASS" : "FAIL";
  const rate = !probe && fps !== null ? `, ${fps.toFixed(2)} FPS` : "";
  console.error(`[checkpoint diagnostic] ${result} ${gameplayFlips} flips, ${summary.gameplayDraws} draws${rate}, ${wallMs} ms total. ${out}/gameplay-summary.json`);
}
process.exit(summary.ok ? 0 : 1);
