#!/usr/bin/env node
// Reusable Chrome WebGPU gameplay video recorder & interactive vision driver for RPCS3-Web.
// Captures real 1280x720 WebGPU frames + the on-screen #hud FPS counter from play.html.
//
// Usage (record a video with an existing input trace):
//   node web/scripts/record-gameplay-video.mjs \
//     --boot "/opfs/games/LittleBigPlanet 2 - Special Edition (USA) (En,Fr,Es,Pt).iso" \
//     --coreUrl "./core/static-lbp2-m64/rpcs3-lbp2-m64.mjs" \
//     --trace web/public/traces/lbp2-gameplay.json \
//     --out test-results/workstream-evidence/videos/lbp2-wasm64-fps.mp4 \
//     --maxSeconds 120 --targetFrames 2700
//
// Usage (interactive vision driver to reach 3D gameplay & save trace):
//   node web/scripts/record-gameplay-video.mjs --drive \
//     --boot "/opfs/games/tekken6.iso" \
//     --coreUrl "./core/static-tekken6-m64/rpcs3-tekken6-m64.mjs" \
//     --outDir test-results/workstream-evidence/tekken6-vision \
//     --saveTrace web/public/traces/tekken6-3d-gameplay.json \
//     --spuInterpFallback 1 --port 4399

import http from "node:http";
import { mkdir, open, readFile, readdir, unlink, writeFile } from "node:fs/promises";
import { spawnSync } from "node:child_process";
import { homedir } from "node:os";
import path from "node:path";
import { chromium } from "@playwright/test";
import { hardwareChromeArgs, hardwareChromeEnv } from "./chrome-gpu.mjs";

const Digital1 = Object.freeze({
  select: 0x01, l3: 0x02, r3: 0x04, start: 0x08,
  up: 0x10, right: 0x20, down: 0x40, left: 0x80,
});
const Digital2 = Object.freeze({
  l2: 0x01, r2: 0x02, l1: 0x04, r1: 0x08,
  triangle: 0x10, circle: 0x20, cross: 0x40, square: 0x80,
});
const NeutralPad = Object.freeze({
  digital1: 0, digital2: 0, leftX: 128, leftY: 128, rightX: 128, rightY: 128,
});

function parseArgs(argv) {
  const opts = {
    drive: false,
    origin: "http://127.0.0.1:4175",
    boot: "",
    coreUrl: "",
    prxAotIndex: "firmware-wasm-m64/index.json",
    suspending: "1",
    strictAot: "1",
    spuDecoder: "static",
    spuInterpFallback: "0",
    spuFallbackHistogram: "1",
    clockScale: "100",
    captureEvery: "1",
    trace: "",
    out: "",
    outDir: "test-results/workstream-evidence/videos/tmp",
    saveTrace: "",
    port: 4399,
    maxSeconds: 180,
    targetFrames: 0,
    stopAfterGameplaySec: 0,
    gameplayDpfThreshold: 50,
    trimStartSec: 0,
    width: 1280,
    height: 720,
    keyframes: 4,
    profile: path.join(homedir(), ".cache/rpcs3-web-chrome-profile"),
  };
  for (let i = 0; i < argv.length; i++) {
    const a = argv[i];
    if (a === "--drive") { opts.drive = true; continue; }
    if (!a.startsWith("--")) continue;
    const key = a.slice(2);
    const val = argv[++i];
    if (key in opts) opts[key] = typeof opts[key] === "number" ? Number(val) : val;
    else throw new Error(`Unknown flag: --${key}`);
  }
  if (!opts.boot || !opts.coreUrl) {
    throw new Error("Required flags: --boot <opfs-path> --coreUrl <relative-mjs-url>");
  }
  return opts;
}

function buildPadState(params) {
  let digital1 = 0;
  let digital2 = 0;
  const buttons = (params.get("button") || params.get("buttons") || "")
    .split(",").map((s) => s.trim().toLowerCase()).filter(Boolean);
  for (const b of buttons) {
    if (b in Digital1) digital1 |= Digital1[b];
    if (b in Digital2) digital2 |= Digital2[b];
  }
  return {
    digital1,
    digital2,
    leftX: params.has("leftX") ? Number(params.get("leftX")) : 128,
    leftY: params.has("leftY") ? Number(params.get("leftY")) : 128,
    rightX: params.has("rightX") ? Number(params.get("rightX")) : 128,
    rightY: params.has("rightY") ? Number(params.get("rightY")) : 128,
  };
}

function runFfmpeg(args) {
  const res = spawnSync("ffmpeg", args, { encoding: "utf8" });
  if (res.status !== 0) {
    throw new Error(`ffmpeg failed (${res.status}): ${(res.stderr || "").slice(-500)}`);
  }
  return res;
}

function probeDuration(videoPath) {
  const res = spawnSync("ffprobe", [
    "-v", "error", "-show_entries", "format=duration",
    "-of", "default=noprint_wrappers=1:nokey=1", videoPath,
  ], { encoding: "utf8" });
  if (res.status !== 0) return 0;
  return Number.parseFloat(res.stdout.trim()) || 0;
}

async function convertAndExtractKeyframes(webmPath, outMp4, keyframeDir, numKeyframes, trimStartSec = 0) {
  await mkdir(path.dirname(outMp4), { recursive: true });
  await mkdir(keyframeDir, { recursive: true });
  const args = ["-y"];
  if (trimStartSec > 0) args.push("-ss", String(trimStartSec));
  args.push(
    "-i", webmPath,
    "-c:v", "libx264",
    "-preset", "veryfast",
    "-crf", "22",
    "-pix_fmt", "yuv420p",
    "-movflags", "+faststart",
    outMp4,
  );
  runFfmpeg(args);
  const duration = probeDuration(outMp4);
  const baseName = path.basename(outMp4, path.extname(outMp4));
  const keyframes = [];
  if (duration > 0.5 && numKeyframes > 0) {
    for (let i = 0; i < numKeyframes; i++) {
      const frac = numKeyframes === 1 ? 0.5 : (i + 0.5) / numKeyframes;
      const t = Math.max(0, Math.min(duration - 0.1, duration * frac));
      const pngPath = path.join(keyframeDir, `${baseName}-k${i + 1}.png`);
      runFfmpeg(["-y", "-ss", t.toFixed(2), "-i", outMp4, "-frames:v", "1", pngPath]);
      keyframes.push({ path: pngPath, timeSec: Number(t.toFixed(2)) });
    }
  }
  return { durationSec: Number(duration.toFixed(2)), keyframes };
}

const opts = parseArgs(process.argv.slice(2));
const rawVideoDir = path.join(path.dirname(opts.out || path.join(opts.outDir, "x.mp4")), ".raw-webm");
await mkdir(opts.outDir, { recursive: true });
if (opts.out) {
  await mkdir(path.dirname(opts.out), { recursive: true });
  await mkdir(rawVideoDir, { recursive: true });
}

const lockPath = `${opts.profile}.benchmark-lock`;
const lock = await open(lockPath, "wx");
await lock.writeFile(`${process.pid}\n`);

let context;
let page;
let shuttingDown = false;
const consoleLogs = [];
const consoleLogPath = path.join(opts.outDir, "console.log");

async function cleanup() {
  if (shuttingDown) return;
  shuttingDown = true;
  let videoPath = "";
  try {
    const v = page?.video();
    if (v) videoPath = await v.path().catch(() => "");
  } catch {}
  try { await page?.evaluate(() => window.__rpcs3Playable?.stop?.()).catch(() => {}); } catch {}
  try { await context?.close(); } catch {}
  await writeFile(consoleLogPath, `${consoleLogs.join("\n")}\n`).catch(() => {});
  try { await lock.close(); } catch {}
  try { await unlink(lockPath); } catch {}
  return videoPath;
}

process.on("SIGINT", async () => { await cleanup(); process.exit(130); });
process.on("SIGTERM", async () => { await cleanup(); process.exit(143); });

const contextOptions = {
  executablePath: process.env.RPCS3_CHROME_PATH || "/usr/bin/google-chrome",
  headless: process.env.RPCS3_HEADED !== "1",
  viewport: { width: opts.width, height: opts.height },
  args: hardwareChromeArgs(),
  env: hardwareChromeEnv(),
  ...(opts.out ? { recordVideo: { dir: rawVideoDir, size: { width: opts.width, height: opts.height } } } : {}),
};

context = await chromium.launchPersistentContext(opts.profile, contextOptions);
page = context.pages()[0] ?? await context.newPage();
page.on("console", (msg) => {
  if (consoleLogs.length >= 2000) consoleLogs.shift();
  consoleLogs.push(`[${msg.type()}] ${msg.text().slice(0, 500)}`);
});
page.on("pageerror", (err) => {
  consoleLogs.push(`[pageerror] ${err.stack || err.message}`);
});
page.on("crash", () => consoleLogs.push("[pageerror] page crashed"));

const query = new URLSearchParams({
  boot: opts.boot,
  coreUrl: opts.coreUrl,
  prxAotIndex: opts.prxAotIndex,
  suspending: opts.suspending,
  strictAot: opts.strictAot,
  spuDecoder: opts.spuDecoder,
  spuInterpFallback: opts.spuInterpFallback,
  spuFallbackHistogram: opts.spuFallbackHistogram,
  benchmark: "video",
  capture: "1",
  captureEvery: opts.captureEvery,
  clockScale: opts.clockScale,
  spuDispatchCache: "1",
  spuExecutionSlices: "1",
});

if (opts.trace) {
  const trace = JSON.parse(await readFile(opts.trace, "utf8"));
  await page.route("**/benchmark-input.json", (route) => route.fulfill({ json: trace }));
  query.set("trace", `${opts.origin}/benchmark-input.json`);
}

const playUrl = `${opts.origin}/play.html?${query}`;
console.log(`Navigating to ${playUrl}`);
await page.goto(`${opts.origin}/storage.html?headless=1`, { waitUntil: "domcontentloaded" });
await page.waitForFunction(() => Boolean(window.__rpcs3Storage), null, { timeout: 30000 });
const navStartMs = Date.now();
await page.goto(playUrl, { waitUntil: "domcontentloaded" });
await page.bringToFront();

async function getSnapshot(tag = "", capture = false) {
  const state = await page.evaluate(() => {
    const p = window.__rpcs3Playable;
    if (!p) return null;
    const status = p.status();
    const bench = p.benchmark();
    const frames = bench?.frames ?? [];
    const last = frames.at(-1);
    const prev = frames.at(-15) ?? frames[0];
    let drawsPerFlip = 0;
    if (last && prev && last.emuFlipId > prev.emuFlipId) {
      drawsPerFlip = ((last.directStats?.draws ?? 0) - (prev.directStats?.draws ?? 0)) / (last.emuFlipId - prev.emuFlipId);
    }
    const hudText = document.querySelector("#status")?.textContent || "";
    const detailText = document.querySelector("#detail")?.textContent || "";
    return {
      status,
      hudText,
      detailText,
      drawsPerFlip: Number(drawsPerFlip.toFixed(1)),
      totalRecordedFrames: frames.length,
      workerErrors: bench?.workerErrors ?? [],
    };
  }).catch((err) => ({ error: err.message }));

  let framePath = null;
  if (capture) {
    const dataUrl = await page.evaluate(() => window.__rpcs3Playable?.capturePng?.()).catch(() => null);
    if (dataUrl?.startsWith("data:image/png;base64,")) {
      const buf = Buffer.from(dataUrl.slice("data:image/png;base64,".length), "base64");
      const flip = state?.status?.frames ?? 0;
      const suffix = tag ? `-${tag}` : "";
      framePath = path.join(opts.outDir, `frame-${String(flip).padStart(5, "0")}${suffix}.png`);
      await writeFile(framePath, buf);
      await writeFile(path.join(opts.outDir, "latest.png"), buf);
    }
  }
  return { ...state, framePath, recentConsole: consoleLogs.slice(-10) };
}

if (opts.drive) {
  const server = http.createServer(async (req, res) => {
    try {
      const url = new URL(req.url, `http://127.0.0.1:${opts.port}`);
      if (url.pathname === "/status") {
        const snap = await getSnapshot(url.searchParams.get("tag") || "", url.searchParams.get("capture") === "1");
        res.writeHead(200, { "Content-Type": "application/json" });
        res.end(JSON.stringify(snap, null, 2));
        return;
      }
      if (url.pathname === "/screenshot") {
        const flip = (await getSnapshot("", false))?.status?.frames ?? 0;
        const shotPath = path.join(opts.outDir, `page-${String(flip).padStart(5, "0")}.png`);
        await page.screenshot({ path: shotPath });
        res.writeHead(200, { "Content-Type": "application/json" });
        res.end(JSON.stringify({ path: shotPath, flip }, null, 2));
        return;
      }
      if (url.pathname === "/press") {
        const padState = buildPadState(url.searchParams);
        const holdMs = Number(url.searchParams.get("holdMs") || 250);
        const repeat = Number(url.searchParams.get("repeat") || 1);
        const intervalMs = Number(url.searchParams.get("intervalMs") || 350);
        for (let i = 0; i < repeat; i++) {
          await page.evaluate((s) => window.__rpcs3Playable?.setPad(s), padState);
          await new Promise((r) => setTimeout(r, holdMs));
          await page.evaluate((s) => window.__rpcs3Playable?.setPad(s), NeutralPad);
          if (i + 1 < repeat) await new Promise((r) => setTimeout(r, intervalMs));
        }
        const trace = await page.evaluate(() => window.__rpcs3Playable?.exportInputTrace());
        if (trace) {
          const outTrace = opts.saveTrace || path.join(opts.outDir, "input-trace.json");
          await mkdir(path.dirname(outTrace), { recursive: true });
          await writeFile(outTrace, JSON.stringify(trace, null, 2));
        }
        const snap = await getSnapshot("after-press", url.searchParams.get("capture") === "1");
        res.writeHead(200, { "Content-Type": "application/json" });
        res.end(JSON.stringify({ pressed: padState, repeat, holdMs, traceEntries: trace?.entries?.length ?? 0, ...snap }, null, 2));
        return;
      }
      if (url.pathname === "/trace") {
        const trace = await page.evaluate(() => window.__rpcs3Playable?.exportInputTrace());
        if (trace && opts.saveTrace) {
          await mkdir(path.dirname(opts.saveTrace), { recursive: true });
          await writeFile(opts.saveTrace, JSON.stringify(trace, null, 2));
        }
        res.writeHead(200, { "Content-Type": "application/json" });
        res.end(JSON.stringify(trace ?? { error: "no trace" }, null, 2));
        return;
      }
      if (url.pathname === "/spu-misses") {
        const misses = await page.evaluate(() => window.__rpcs3Playable?.exportSpuMisses());
        res.writeHead(200, { "Content-Type": "application/json" });
        res.end(JSON.stringify({ hasMisses: Boolean(misses?.base64), base64Bytes: misses?.base64?.length ?? 0 }, null, 2));
        return;
      }
      if (url.pathname === "/clock") {
        const percent = Number(url.searchParams.get("percent") || 100);
        await page.evaluate((p) => window.__rpcs3Playable?.setClockScale(p), percent);
        res.writeHead(200, { "Content-Type": "application/json" });
        res.end(JSON.stringify({ clockScale: percent }, null, 2));
        return;
      }
      if (url.pathname === "/stop") {
        const trace = await page.evaluate(() => window.__rpcs3Playable?.exportInputTrace()).catch(() => null);
        if (trace && opts.saveTrace) {
          await mkdir(path.dirname(opts.saveTrace), { recursive: true });
          await writeFile(opts.saveTrace, JSON.stringify(trace, null, 2));
        }
        res.writeHead(200, { "Content-Type": "application/json" });
        res.end(JSON.stringify({ stopping: true, traceEntries: trace?.entries?.length ?? 0 }, null, 2));
        server.close();
        const videoPath = await cleanup();
        if (opts.out && videoPath) {
          const kfDir = path.join(path.dirname(opts.out), "keyframes");
          const result = await convertAndExtractKeyframes(videoPath, opts.out, kfDir, opts.keyframes, opts.trimStartSec);
          console.log(JSON.stringify({ out: opts.out, ...result }));
        }
        process.exit(0);
      }
      res.writeHead(404);
      res.end("not found");
    } catch (err) {
      res.writeHead(500, { "Content-Type": "application/json" });
      res.end(JSON.stringify({ error: err.message }));
    }
  });
  server.listen(opts.port, "127.0.0.1", () => {
    console.log(`Vision driver listening on http://127.0.0.1:${opts.port}`);
  });
} else {
  const fpsSamples = [];
  let gameplayStartMs = 0;
  let lastLogMs = 0;
  let lastSnap = null;
  while (true) {
    await new Promise((r) => setTimeout(r, 1000));
    const now = Date.now();
    const elapsedSec = (now - navStartMs) / 1000;
    const snap = await getSnapshot("", false);
    lastSnap = snap;
    const frames = snap?.status?.frames ?? 0;
    const fps = snap?.status?.fps ?? 0;
    const draws = snap?.status?.draws ?? 0;
    const dpf = snap?.drawsPerFlip ?? 0;
    if (dpf >= opts.gameplayDpfThreshold && !gameplayStartMs) {
      gameplayStartMs = now;
    }
    if (gameplayStartMs && fps > 0) fpsSamples.push(fps);
    if (now - lastLogMs >= 5000) {
      lastLogMs = now;
      console.log(`[t+${elapsedSec.toFixed(1)}s] frame=${frames} fps=${fps.toFixed(1)} draws=${draws} dpf=${dpf} state=${snap?.status?.state} errs=${snap?.workerErrors?.length ?? 0}`);
    }
    if (snap?.status?.state === "failed") {
      console.error(`Runtime failed: ${snap.status.detail}`);
      break;
    }
    if (opts.targetFrames > 0 && frames >= opts.targetFrames) {
      console.log(`Reached targetFrames=${opts.targetFrames} (frame=${frames})`);
      break;
    }
    if (opts.stopAfterGameplaySec > 0 && gameplayStartMs && (now - gameplayStartMs) / 1000 >= opts.stopAfterGameplaySec) {
      console.log(`Completed stopAfterGameplaySec=${opts.stopAfterGameplaySec}s of gameplay`);
      break;
    }
    if (elapsedSec >= opts.maxSeconds) {
      console.log(`Reached maxSeconds=${opts.maxSeconds}s`);
      break;
    }
  }

  const spuMissInfo = await page.evaluate(() => window.__rpcs3Playable?.exportSpuMisses()).catch(() => null);
  const videoPath = await cleanup();
  let videoInfo = null;
  if (opts.out && videoPath) {
    const kfDir = path.join(path.dirname(opts.out), "keyframes");
    videoInfo = await convertAndExtractKeyframes(videoPath, opts.out, kfDir, opts.keyframes, opts.trimStartSec);
    // Clean up raw webm files in this dir
    for (const f of await readdir(rawVideoDir).catch(() => [])) {
      if (f.endsWith(".webm")) await unlink(path.join(rawVideoDir, f)).catch(() => {});
    }
  }
  const avgFps = fpsSamples.length ? (fpsSamples.reduce((a, b) => a + b, 0) / fpsSamples.length) : 0;
  const maxFps = fpsSamples.length ? Math.max(...fpsSamples) : 0;
  const summary = {
    boot: opts.boot,
    coreUrl: opts.coreUrl,
    trace: opts.trace || null,
    finalFrame: lastSnap?.status?.frames ?? 0,
    finalDraws: lastSnap?.status?.draws ?? 0,
    finalDpf: lastSnap?.drawsPerFlip ?? 0,
    gameplayAvgFps: Number(avgFps.toFixed(1)),
    gameplayMaxFps: Number(maxFps.toFixed(1)),
    workerErrors: lastSnap?.workerErrors ?? [],
    spuMissBase64Bytes: spuMissInfo?.base64?.length ?? 0,
    out: opts.out || null,
    ...videoInfo,
  };
  console.log("SUMMARY=" + JSON.stringify(summary));
}
