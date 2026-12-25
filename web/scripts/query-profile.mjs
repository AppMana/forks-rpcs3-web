#!/usr/bin/env node
// Fast, compact (< 2 KB output) indexer & search tool for Chrome .cpuprofile bundles,
// Chrome traces, hardware-acceptance reports, and offline AOT link reports.
//
// Usage examples:
//   node web/scripts/query-profile.mjs <path/to/run.cpuprofile | report.json | trace.json>
//   node web/scripts/query-profile.mjs run.cpuprofile --category hle --top 20
//   node web/scripts/query-profile.mjs run.cpuprofile --callers rpcs3_spu_run_chain --depth 10 --spu-catalog spu-program-catalog.json
//   node web/scripts/query-profile.mjs run.cpuprofile --callers-regex '^spu_web_copy_dma' --all-workers
//   node web/scripts/query-profile.mjs run.cpuprofile --combine-workers --window-sec 30 --top 5
//   --trailing-sec removes time from the end of that window, such as shutdown.
//   node web/scripts/query-profile.mjs run.cpuprofile --combine-workers --cpu-report report.json --gameplay-start-flip 4613 --gameplay-end-flip 4702
//   node web/scripts/query-profile.mjs run.cpuprofile --combine-workers --cpu-report report.json --gameplay-start-flip 4613 --gameplay-end-flip 4702 --semaphore-address 0x20300580 --semaphore-span
//   Add --min-flip-ms or --max-flip-ms to select frames by RSX flip interval.
//   node web/scripts/query-profile.mjs report.json --reservation-waits replay.log --semaphore-address 0x20300580
//   node web/scripts/query-profile.mjs run.cpuprofile --category spu --window-sec 15
//   node web/scripts/query-profile.mjs run.cpuprofile --search "cellGcm|sys_lwmutex|spu_"
//   node web/scripts/query-profile.mjs run.cpuprofile --callers "rpcs3_hle_call" --depth 3
//   node web/scripts/query-profile.mjs report.json --gameplay-anchor-dpf 300 --gameplay-start-flip 3340
//   Add --min-flip-ms or --max-flip-ms to compare RSX phases on selected intervals.
//   node web/scripts/query-profile.mjs report.json --thread-snapshot --search "RSX|SPU|sys_lwmutex"
//   node web/scripts/query-profile.mjs report.json --replay-options
//   node web/scripts/query-profile.mjs report.json --debug-words --gameplay-start-flip 4601 --top 3
//   node web/scripts/query-profile.mjs report.json --state-reference native-flips.json
//   node web/scripts/query-profile.mjs report.json --descriptor-get-pc 0x08bd8 --top 5
//   node web/scripts/query-profile.mjs report.json --replay-window --gameplay-start-flip 4613 --gameplay-end-flip 4702
//   node web/scripts/query-profile.mjs native-flips.json --replay-window --gameplay-start-flip 4601 --gameplay-end-flip 10600
//   node web/scripts/query-profile.mjs link-report.json --search "cellSpurs|cellFiber" --top 8
//   node web/scripts/query-profile.mjs link-report.json --importer 'EBOOT' --link-policy guest-aot --top 8
//   node web/scripts/query-profile.mjs link-report.json --observed-imports gameplay-summary.json --search spurs --top 8
//   node web/scripts/query-profile.mjs link-report.json --spu-policies edge-comparison.summary.json
//   node web/scripts/query-profile.mjs spu-edge-profile.json --search '0x07820' --top 8
//   node web/scripts/query-profile.mjs cold-edge-profile.json --edge-baseline quick-edge-profile.json --top 8
//   Add --spu-catalog spu-program-catalog.json to compare transitions by source image.
//   node web/scripts/query-profile.mjs replay.log --watch-writers --search '0x20300580' --top 5
//   Add --flip-report report.json to align watched writes with measured RSX flip intervals.
//   node web/scripts/query-profile.mjs native.log --native-dma-timeline --state-reference native-flips.json --gameplay-start-flip 4601
//   node web/scripts/query-profile.mjs capture.ls --spu-call
import fs from "node:fs";
import { descriptorTimeline, pairDescriptorReads, parseDescriptorFingerprint, parseDescriptorSpan } from "./descriptor-timeline.mjs";
import { firmwareOperation, rankImportCalls, summarizeSpuPolicies } from "./firmware-operations.mjs";
import { percentile } from "./performance-metrics.mjs";
import path from "node:path";
import { createInterface } from "node:readline";
import {
  activeWorkSampleCount,
  callersOf,
  classifyWorkerProfile,
  isSpinWaitFunction,
  selfTime,
  spuProfileFunctions,
  windowed,
  workSampleCount,
} from "./worker-profiler.mjs";

function parseArgs(argv) {
  const opts = {
    files: [],
    category: null,
    search: null,
    importer: null,
    linkPolicy: null,
    callers: null,
    depth: 3,
    top: 20,
    windowSec: 0,
    trailingSec: 0,
    gameplayAnchorDpf: 0,
    gameplayStartFlip: 0,
    gameplayEndFlip: Infinity,
    allWorkers: false,
    combineWorkers: false,
    json: false,
  };
  for (let i = 2; i < argv.length; i++) {
    const a = argv[i];
    if (a === "--category") opts.category = argv[++i];
    else if (a === "--descriptor-timeline") opts.descriptorTimeline = true;
    else if (a === "--descriptor-get-pc") {
      const value = argv[++i];
      opts.descriptorGetPc = value === undefined ? NaN : Number(value);
      if (!Number.isInteger(opts.descriptorGetPc) || opts.descriptorGetPc < 0 ||
        opts.descriptorGetPc > 0x3fffc || (opts.descriptorGetPc & 3)) {
        throw new Error("--descriptor-get-pc requires an aligned SPU local-store PC");
      }
      opts.descriptorTimeline = true;
    }
    else if (a === "--state-reference") {
      opts.stateReference = argv[++i];
      if (!opts.stateReference) throw new Error("--state-reference requires a native JSON report");
    }
    else if (a === "--search" || a === "--grep") opts.search = argv[++i];
    else if (a === "--importer") opts.importer = new RegExp(argv[++i], "i");
    else if (a === "--link-policy") opts.linkPolicy = argv[++i];
    else if (a === "--observed-imports") opts.observedImports = argv[++i];
    else if (a === "--spu-policies") opts.spuPolicies = argv[++i];
    else if (a === "--semaphore-address") {
      const address = argv[++i] === undefined ? NaN : Number(argv[i]);
      if (!Number.isInteger(address) || address < 0 || address > 0xffffffff) {
        throw new Error("--semaphore-address requires a 32-bit address");
      }
      opts.semaphoreAddress = address;
    }
    else if (a === "--semaphore-span") opts.semaphoreSpan = true;
    else if (a === "--reservation-waits") {
      const log = argv[++i];
      if (!log || log.startsWith("--")) throw new Error("--reservation-waits requires a replay log");
      opts.reservationWaits = log;
    }
    else if (a === "--callers") opts.callers = argv[++i];
    else if (a === "--callers-regex") {
      const pattern = argv[++i];
      if (!pattern) throw new Error("--callers-regex requires a pattern");
      opts.callers = new RegExp(pattern);
    }
    else if (a === "--spu-catalog") {
      opts.spuCatalog = argv[++i];
      opts.allWorkers = true;
    }
    else if (a === "--depth") opts.depth = Number(argv[++i]) || 3;
    else if (a === "--top") opts.top = Number(argv[++i]) || 20;
    else if (a === "--window-sec") opts.windowSec = Number(argv[++i]) || 0;
    else if (a === "--trailing-sec") opts.trailingSec = Number(argv[++i]) || 0;
    else if (a === "--cpu-report") opts.cpuReport = argv[++i];
    else if (a === "--flip-report") opts.flipReport = argv[++i];
    else if (a === "--min-flip-ms" || a === "--max-flip-ms") {
      const threshold = Number(argv[++i]);
      if (!Number.isFinite(threshold) || threshold <= 0) throw new Error(`Expected a positive interval for ${a}`);
      if (a === "--min-flip-ms") opts.minFlipMs = threshold;
      else opts.maxFlipMs = threshold;
    }
    else if (a === "--edge-baseline") opts.edgeBaseline = argv[++i];
    else if (a === "--gameplay-anchor-dpf") opts.gameplayAnchorDpf = Number(argv[++i]) || 0;
    else if (a === "--gameplay-start-flip") opts.gameplayStartFlip = Number(argv[++i]) || 0;
    else if (a === "--gameplay-end-flip") {
      const end = Number(argv[++i]);
      if (!Number.isSafeInteger(end) || end < 1) throw new Error("Expected a positive gameplay end flip");
      opts.gameplayEndFlip = end;
    }
    else if (a === "--all-workers") opts.allWorkers = true;
    else if (a === "--thread-snapshot") opts.threadSnapshot = true;
    else if (a === "--debug-words") opts.debugWords = true;
    else if (a === "--replay-options") opts.replayOptions = true;
    else if (a === "--replay-window") opts.replayWindow = true;
    else if (a === "--watch-writers") opts.watchWriters = true;
    else if (a === "--native-dma-timeline") opts.nativeDmaTimeline = true;
    else if (a === "--spu-call") opts.spuCall = true;
    else if (a === "--combine-workers") opts.combineWorkers = opts.allWorkers = true;
    else if (a === "--json") opts.json = true;
    else if (!a.startsWith("--")) opts.files.push(a);
  }
  return opts;
}

const CATEGORY_PATTERNS = {
  hle: /rpcs3_hle_call|cell[A-Z]|sceNp|sys_fs|sys_net|sys_prx|sys_lwmutex|sys_lwcond|sys_spu|sys_event|sys_semaphore|sys_rwlock|sys_mutex|sys_cond|sys_timer|sys_memory|sys_mmapper|sys_vm|ppu_function_manager/i,
  spu: spuProfileFunctions,
  ppu: /ppu_thread|ppu_interpreter|rpcs3_web_ppu_|^__0x|^__fn_0x|ppu_acall|rpcs3_ppu_/i,
  rsx: /WebGPU|RSXThread|wgpu|rpcs3_web_direct_|translateRsxProgram|GSRender|cellGcm/i,
  compiler: /SelectionDAG|MachineFunction|SPULLVMRecompiler|CompilePpu|CompileSpu|ps3recomp/i,
};

function categorizeFunction(fn = "", url = "") {
  if (!fn) return "other";
  if (isSpinWaitFunction(fn)) return "spin_wait";
  if (CATEGORY_PATTERNS.hle.test(fn)) return "hle";
  if (CATEGORY_PATTERNS.rsx.test(fn) || url.includes("rpcs3-webgpu-renderer")) return "rsx";
  if (CATEGORY_PATTERNS.spu.test(fn)) return "spu";
  if (CATEGORY_PATTERNS.ppu.test(fn)) return "ppu";
  if (CATEGORY_PATTERNS.compiler.test(fn)) return "compiler";
  return "other";
}

function summarizeDescriptorTimeline(data, result, opts) {
  const timeline = descriptorTimeline(data, result);
  const hex = value => `0x${value.toString(16).padStart(8, "0")}`;
  const filter = opts.search ? new RegExp(opts.search, "i") : null;
  const format = ({ seq, kind, thread, pc, ea, word, sourceEa, sourceWord, code, transferEa, lsa, size, fingerprint, span, completedFlip }) => ({
    seq, kind, thread: hex(thread), pc: hex(pc), ea: hex(ea), word: hex(word),
    ...(code ? { code } : {}),
    ...(fingerprint ? { fingerprint } : {}),
    ...(span ? { span } : {}),
    ...(Number.isSafeInteger(completedFlip) ? { completedFlip } : {}),
    ...(sourceEa ? { sourceEa: hex(sourceEa), sourceWord: hex(sourceWord) } : {}),
    ...(transferEa !== undefined ? { transferEa: hex(transferEa), lsa: hex(lsa), size, offset: ea - transferEa } : {}),
  });
  if (opts.descriptorGetPc !== undefined) {
    const filterByFlip = opts.gameplayStartFlip > 0 || Number.isFinite(opts.gameplayEndFlip);
    if (filterByFlip && timeline.length && !timeline.some(event => Number.isSafeInteger(event.completedFlip))) {
      throw new Error("Filtering the Web descriptor timeline by flip requires flip-aware capture");
    }
    const sorted = [...timeline].sort((a, b) => a.seq - b.seq);
    const gaps = sorted.slice(1).reduce((count, event, index) => count + Math.max(0, event.seq - sorted[index].seq - 1), 0);
    return { descriptorSequence: { first: sorted[0]?.seq ?? null, last: sorted.at(-1)?.seq ?? null, gaps },
      ...pairDescriptorReads(sorted, opts, format, event => !filterByFlip ||
        (event.completedFlip + 1 >= opts.gameplayStartFlip && event.completedFlip + 1 <= opts.gameplayEndFlip)) };
  }
  const matches = timeline.map(format).filter(event => !filter || filter.test(JSON.stringify(event)));
  return { records: timeline.length, matches: matches.length, events: matches.slice(-Math.max(1, opts.top)) };
}

function summarizeNativeReplayWindow(report, opts) {
  const frames = report.frames;
  const openingFlip = opts.gameplayStartFlip > 0 ? opts.gameplayStartFlip - 1 : frames[0].emuFlipId;
  const closingFlip = Number.isFinite(opts.gameplayEndFlip) ? opts.gameplayEndFlip : frames.at(-1).emuFlipId;
  const open = frames.findIndex(frame => frame.emuFlipId === openingFlip);
  const close = frames.findIndex(frame => frame.emuFlipId === closingFlip);
  if (open < 0 || close <= open) throw new Error(`Missing native flip samples for ${openingFlip} through ${closingFlip}`);

  const intervals = [];
  for (let index = open + 1; index <= close; index++) {
    const previous = frames[index - 1];
    const current = frames[index];
    const elapsed = (current.monotonicUs - previous.monotonicUs) / 1000;
    if (current.emuFlipId !== previous.emuFlipId + 1 || !Number.isFinite(elapsed) || elapsed <= 0) {
      throw new Error(`Invalid native flip interval ending at ${current.emuFlipId}`);
    }
    intervals.push(elapsed);
  }
  const flips = closingFlip - openingFlip;
  const elapsedMs = (frames[close].monotonicUs - frames[open].monotonicUs) / 1000;
  return {
    host: "native", openingFlip, closingFlip, flips, elapsedMs, fps: flips * 1000 / elapsedMs,
    msPerFrame: { samples: intervals.length, p50: percentile(intervals, 0.5), p95: percentile(intervals, 0.95),
      p99: percentile(intervals, 0.99), mean: elapsedMs / flips },
    inputEntriesApplied: report.inputEntriesApplied,
    droppedSamples: report.dropped,
  };
}

function summarizeReportJson(data, opts) {
  if (opts.replayOptions) {
    const options = Object.fromEntries(Object.entries(data.options ?? {})
      .filter(([, value]) => ["number", "boolean", "string"].includes(typeof value) && String(value).length < 256));
    if (Array.isArray(data.options?.watchPpuDescriptorPublish) && data.options.watchPpuDescriptorPublish.length <= 4 &&
      data.options.watchPpuDescriptorPublish.every(Number.isInteger)) {
      options.watchPpuDescriptorPublish = data.options.watchPpuDescriptorPublish;
    }
    return { target: data.target, coreVariant: data.coreVariant, options,
      cpuProfileStartFlip: data.acceptance?.cpuProfileStartFlip,
      cpuProfileActualStartFlip: data.acceptance?.cpuProfileActualStartFlip,
    };
  }
  const result = data.result ?? data;
  if (opts.descriptorTimeline) return summarizeDescriptorTimeline(data, result, opts);
  const frames = result.frames ?? data.frames ?? [];
  if (opts.stateReference) {
    const nativeReport = JSON.parse(fs.readFileSync(opts.stateReference, "utf8"));
    const probe = nativeReport.stateProbe ?? nativeReport.flips?.stateProbe;
    const expected = Object.entries(probe?.debugWords ?? {});
    if (!Number.isSafeInteger(probe?.emuFlipId) || !expected.length) throw new Error("Native reference has no state probe");
    const browserSample = Object.hasOwn(result.shutdown ?? {}, "stateProbe") ? result.shutdown.stateProbe
      : (frames.length ? frames : [result]).find(({ emuFlipId }) => emuFlipId === probe.emuFlipId);
    const browser = browserSample?.emuFlipId === probe.emuFlipId ? browserSample.debugWords ?? {} : {};
    const differences = [];
    const unavailable = [];
    for (const [address, native] of expected) {
      const observed = browser[address];
      const word = { address, native: native ?? null, browser: observed ?? null };
      if (!Number.isInteger(native) || !Number.isInteger(observed)) unavailable.push(word);
      else if (observed !== native) differences.push(word);
    }
    if (differences.length || unavailable.length) process.exitCode = 1;
    return {
      flip: probe.emuFlipId,
      compared: expected.length - unavailable.length,
      differences: differences.length,
      words: differences.slice(0, opts.top),
      unavailable: unavailable.length,
      unavailableWords: unavailable.slice(0, opts.top),
    };
  }
  if (opts.debugWords) {
    return frames.filter(({ emuFlipId, debugWords }) => debugWords && Object.keys(debugWords).length &&
      emuFlipId >= opts.gameplayStartFlip && emuFlipId <= opts.gameplayEndFlip)
      .slice(-opts.top).map(({ emuFlipId, debugWords }) => ({ flip: emuFlipId, words: debugWords }));
  }
  const gameplaySummary = !frames.length && typeof data.gameplayFlips === "number" ? data : undefined;
  // The runner's gameplay-summary.json is the acceptance FPS: it divides by the
  // full gameplayElapsedMs including unobserved flips. A report.json's own
  // gameplay.fps uses only observed frame intervals and reads higher; expose
  // both, labelled, instead of silently disagreeing.
  const siblingSummary = (() => {
    try {
      const candidate = path.join(path.dirname(targetFile), "gameplay-summary.json");
      if (path.resolve(candidate) !== path.resolve(targetFile) && fs.existsSync(candidate)) {
        const parsed = JSON.parse(fs.readFileSync(candidate, "utf8"));
        return typeof parsed?.fps === "number" ? parsed : undefined;
      }
    } catch { /* sibling is optional */ }
    return undefined;
  })();
  const replayMode = data.acceptance?.replayMode ?? gameplaySummary?.mode;
  const probe = replayMode === "probe";
  const checkpointDiagnostic = data.acceptance?.checkpointDiagnostic ?? gameplaySummary?.checkpointDiagnostic
    ?? (["probe", "restore", "quick"].includes(replayMode) || /\.SAVESTAT(?:\.zst)?$/i.test(data.target));
  const lastFrame = frames.at(-1) ?? result;
  const directStats = lastFrame?.directStats ?? data.webgpu?.stats;
  const flip = (frame) => frame.emuFlipId ?? frame.flipId;
  const firstJobChainHle = frames.find((frame) => frame.spursJobChainHleCreations > 0);
  const time = (frame) => frame.hostTimeMs ?? frame.elapsedMs;
  const draws = (frame) => frame.directStats?.draws ?? frame.gpu?.stats?.draws;
  if (opts.replayWindow) {
    const native = data.flips ?? data;
    if (native.schemaVersion === 2 && native.frames?.length && Number.isFinite(native.frames[0].monotonicUs)) {
      return summarizeNativeReplayWindow(native, opts);
    }
    if (!frames.length && data.gameplayWindow) {
      const { start, end, flips, draws: drawCount, fps, elapsedMs, spuWgslDispatches } = data.gameplayWindow;
      if ((opts.gameplayStartFlip && opts.gameplayStartFlip !== start)
        || (Number.isFinite(opts.gameplayEndFlip) && opts.gameplayEndFlip !== end)) {
        throw new Error(`Desktop report contains only the measured window ${start} through ${end}`);
      }
      return {
        host: data.host, openingFlip: start - 1, closingFlip: end, flips, drawCount, fps, elapsedMs,
        drawsPerFlip: drawCount / flips, spuWgslDispatches,
        msPerFrame: data.gameplayWindow.msPerFrame, drawActivity: data.gameplayWindow.drawActivity,
        ppuInstructions: data.ppuInstructionsTotal, spuInstructions: data.spuInstructionsTotal,
        droppedPackets: data.droppedPackets ?? data.webgpu?.stats?.droppedPackets ?? data.shutdown?.workingSet?.droppedPackets,
        stoppedCleanly: data.shutdown?.stoppedCleanly,
      };
    }
    const first = frames.find((frame) => flip(frame) > 0);
    const open = frames.findLast((frame) => flip(frame) < opts.gameplayStartFlip) ?? first;
    const close = frames.findLast((frame) => flip(frame) <= opts.gameplayEndFlip);
    if (!open || !close || flip(close) <= flip(open)) throw new Error("No captured frames in the requested interval");
    if (opts.gameplayStartFlip > 0 && flip(open) !== opts.gameplayStartFlip - 1) {
      throw new Error(`Missing opening counter sample at flip ${opts.gameplayStartFlip - 1}`);
    }
    if (Number.isFinite(opts.gameplayEndFlip) && flip(close) !== opts.gameplayEndFlip) {
      throw new Error(`Missing closing counter sample at flip ${opts.gameplayEndFlip}`);
    }
    const flips = flip(close) - flip(open);
    const drawCount = draws(close) - draws(open);
    const counterDelta = (read) => {
      const before = read(open);
      const after = read(close);
      return Number.isFinite(before) && Number.isFinite(after) && after >= before ? after - before : undefined;
    };
    const summaryPath = path.join(path.dirname(targetFile), "gameplay-summary.json");
    const summary = fs.existsSync(summaryPath) ? JSON.parse(fs.readFileSync(summaryPath, "utf8")) : {};
    const start = Date.parse(summary.runId?.replace(/^gameplay-(.*T)(\d+)-(\d+)-(\d+)-(\d+)Z$/, "$1$2:$3:$4.$5Z"));
    const ppuAotDispatches = counterDelta(frame => frame.ppuAotDispatches ?? frame.ppuAotTable?.dispatches);
    const spuAotDispatches = counterDelta(frame => frame.spuAotTable?.dispatches);
    const perFlip = count => count === undefined ? undefined : Math.round(count / flips);
    return {
      mode: replayMode ?? (checkpointDiagnostic ? "restore" : "full"), checkpointDiagnostic,
      firstFlip: flip(first), firstFlipMs: Math.round(first.hostTimeMs - start),
      startup: data.acceptance?.startup,
      compilation: data.browserConsole?.filter((line) => /(?:PPU|SPU) AOT bundle: .*\bms\b/.test(line))
        .slice(0, 6).map((line) => line.slice(0, 160)),
      wgslCatalog: data.browserConsole?.filter((line) => /SPU AOT bundle: (?:(?:kept|registered) \d+ .*WGSL kernels|installed \d+ WGSL chain runners)/.test(line))
        .slice(0, 4).map((line) => line.slice(0, 180)),
      wasmRegionSelection: data.browserConsole?.find((line) => /SPU AOT bundle: selected \d+ of \d+ Wasm regions/.test(line)),
      openingFlip: flip(open), closingFlip: flip(close), flips, drawCount, drawsPerFlip: drawCount / flips,
      ringUploadBytes: counterDelta(frame => frame.directStats?.ringUploadBytes),
      streamUploadBytes: counterDelta(frame => frame.directStats?.streamUploadBytes),
      streamReuseHits: counterDelta(frame => frame.directStats?.streamReuseHits),
      indexUploadBytes: counterDelta(frame => frame.directStats?.indexUploadBytes),
      ppuAotDispatches, ppuAotDispatchesPerFlip: perFlip(ppuAotDispatches),
      ppuUnregisteredHleCalls: counterDelta(frame => frame.ppuUnregisteredHleCalls),
      spuAotDispatches, spuAotDispatchesPerFlip: perFlip(spuAotDispatches),
      spuWgslDispatches: counterDelta(frame => frame.spuAotTable?.wgslDispatches),
      spuWgslRegions: counterDelta(frame => frame.spuAotTable?.wgslRegions),
      spuWgslInstructions: counterDelta(frame => frame.spuAotTable?.wgslInstructions),
      fps: probe ? null : flips * 1000 / (time(close) - time(open)),
      sampleReadyMs: Math.round(close.hostTimeMs - start), wallMs: summary.wallMs,
      ppuInstructions: close.ppuInstructions, spuInstructions: close.spuInstructions,
      droppedPackets: close.droppedPackets, stoppedCleanly: result.shutdown?.stoppedCleanly,
    };
  }
  const samples = frames.map((frame, index) => {
    const previous = frames[index - 1];
    const delta = previous ? flip(frame) - flip(previous) : 1;
    const currentDraws = draws(frame);
    const previousDraws = previous ? draws(previous) : 0;
    const dpf = delta > 0 && currentDraws !== undefined && previousDraws !== undefined
      ? (currentDraws - previousDraws) / delta
      : frame.drawPacketCount ?? 0;
    return { frame, dpf };
  });
  let maxDpf = 0;
  for (const { dpf } of samples) maxDpf = Math.max(maxDpf, dpf);
  const threshold = opts.gameplayAnchorDpf || Math.max(100, Math.floor(maxDpf * 0.25));
  const anchor = samples.findIndex(({ frame, dpf }) => flip(frame) >= opts.gameplayStartFlip && flip(frame) <= opts.gameplayEndFlip && dpf >= threshold);
  const stretch = anchor < 0 ? [] : frames.slice(anchor).filter(frame => flip(frame) <= opts.gameplayEndFlip);
  const beforeGameplay = frames[Math.max(0, anchor - 1)];
  const lastGameplay = stretch.at(-1);
  const gameplayFlips = gameplaySummary?.gameplayFlips ?? (lastGameplay ? flip(lastGameplay) - flip(beforeGameplay) : 0);
  const gameplayMs = gameplaySummary?.gameplayElapsedMs ?? (lastGameplay ? time(lastGameplay) - time(beforeGameplay) : 0);
  const beforeGameplayDraws = beforeGameplay && draws(beforeGameplay);
  const lastGameplayDraws = lastGameplay && draws(lastGameplay);
  const gameplayDraws = Number.isFinite(beforeGameplayDraws) && Number.isFinite(lastGameplayDraws)
    ? lastGameplayDraws - beforeGameplayDraws : undefined;
  const gameplayDirectCounter = name => {
    const before = beforeGameplay?.directStats?.[name];
    const after = lastGameplay?.directStats?.[name];
    return Number.isFinite(before) && Number.isFinite(after) ? after - before : undefined;
  };
  const gameplayRingUploadBytes = gameplayDirectCounter("ringUploadBytes");
  const gameplayStreamUploadBytes = gameplayDirectCounter("streamUploadBytes");
  const gameplayIndexUploadBytes = gameplayDirectCounter("indexUploadBytes");
  const gameplayUniformUploadBytes = [gameplayRingUploadBytes, gameplayStreamUploadBytes, gameplayIndexUploadBytes].every(Number.isFinite)
    ? gameplayRingUploadBytes - gameplayStreamUploadBytes - gameplayIndexUploadBytes : undefined;
  const ppuBefore = beforeGameplay?.ppuAotDispatches ?? beforeGameplay?.ppuAotTable?.dispatches;
  const ppuAfter = lastGameplay?.ppuAotDispatches ?? lastGameplay?.ppuAotTable?.dispatches;
  const hleBefore = beforeGameplay?.ppuDirectHleCalls;
  const hleAfter = lastGameplay?.ppuDirectHleCalls;
  const gameplayPpuDirectHleCalls = Number.isFinite(hleBefore) && Number.isFinite(hleAfter) && hleAfter >= hleBefore
    ? hleAfter - hleBefore : undefined;
  const spuBefore = beforeGameplay?.spuAotTable?.dispatches;
  const spuAfter = lastGameplay?.spuAotTable?.dispatches;
  const gameplayPpuAotDispatches = Number.isFinite(ppuBefore) && Number.isFinite(ppuAfter) && ppuAfter >= ppuBefore
    ? ppuAfter - ppuBefore : undefined;
  const gameplaySpuAotDispatches = Number.isFinite(spuBefore) && Number.isFinite(spuAfter) && spuAfter >= spuBefore
    ? spuAfter - spuBefore : undefined;
  const meanMs = data.gameplay?.meanMsPerFrame ?? gameplaySummary?.msPerFrame?.mean
    ?? (gameplayFlips > 0 && gameplayMs > 0 ? gameplayMs / gameplayFlips : 0);
  const rsxPhases = new Map();
  let timedFlips = 0;
  let previousTiming;
  let openingTime;
  let closingTime;
  let completeTiming = !result.timingDrops;
  const longestSemaphoreByAddress = new Map();
  const timedIntervals = [];
  const vblanksBetweenFlips = {};
  const filterIntervals = opts.minFlipMs !== undefined || opts.maxFlipMs !== undefined;
  for (const timing of result.flipTimings ?? []) {
    if (!lastGameplay || timing.emuFlipId < flip(beforeGameplay) || timing.emuFlipId > flip(lastGameplay)) continue;
    if (!Number.isFinite(timing.hostTimeMs) || (previousTiming &&
      (timing.emuFlipId !== previousTiming.emuFlipId + 1 || timing.hostTimeMs <= previousTiming.hostTimeMs))) {
      completeTiming = false;
    }
    const adjacent = previousTiming?.emuFlipId === timing.emuFlipId - 1;
    const durationMs = adjacent ? timing.hostTimeMs - previousTiming.hostTimeMs : NaN;
    const selected = durationMs > (opts.minFlipMs ?? 0) && durationMs <= (opts.maxFlipMs ?? Infinity);
    if (selected) {
      timedIntervals.push({ flip: timing.emuFlipId, durationMs,
        stall: timing.longestSemaphore, totalWaitUs: timing.phasesUs?.semaphoreWait });
    }
    if (adjacent && (!filterIntervals || selected) &&
        Number.isSafeInteger(previousTiming.vblankCount) && Number.isSafeInteger(timing.vblankCount) &&
        timing.vblankCount >= previousTiming.vblankCount) {
      const count = timing.vblankCount - previousTiming.vblankCount;
      vblanksBetweenFlips[count] = (vblanksBetweenFlips[count] ?? 0) + 1;
    }
    previousTiming = timing;
    if (timing.emuFlipId === flip(beforeGameplay)) {
      openingTime = timing.hostTimeMs;
      continue;
    }
    if (timing.emuFlipId === flip(lastGameplay)) closingTime = timing.hostTimeMs;
    if (!timing.phasesUs || (filterIntervals && !selected)) continue;
    timedFlips++;
    const stall = timing.longestSemaphore;
    if (Number.isInteger(stall?.address) && stall.durationUs > 0) {
      const stats = longestSemaphoreByAddress.get(stall.address) ?? { address: stall.address, flips: 0, durationUs: 0 };
      stats.flips++;
      stats.durationUs += stall.durationUs;
      if (stall.durationUs > (stats.maxUs ?? 0)) {
        stats.maxUs = stall.durationUs;
        stats.maxFlip = timing.emuFlipId;
      }
      longestSemaphoreByAddress.set(stall.address, stats);
    }
    for (const [phase, duration] of Object.entries(timing.phasesUs)) {
      rsxPhases.set(phase, (rsxPhases.get(phase) ?? 0) + duration);
    }
  }
  const measuredMs = completeTiming && Number.isFinite(openingTime) && closingTime > openingTime
    ? closingTime - openingTime : undefined;
  timedIntervals.sort((a, b) => b.durationMs - a.durationMs);
  const intervalPercentile = fraction =>
    Math.round(timedIntervals[timedIntervals.length - Math.ceil(timedIntervals.length * fraction)].durationMs * 100) / 100;
  const ok = data.acceptance?.completed ?? result.ok ?? (data.completed === true && !data.failures?.length);
  const progress = result.events?.findLast(event => event.type === "runtime-progress") ?? result.lastProgress;
  if (opts.threadSnapshot) {
    const snapshot = result.events?.findLast(event => event.type === "runtime-progress" && event.threads) ?? result;
    const filter = opts.search ? new RegExp(opts.search, "i") : /^(LV2|RSX|PPU|SPU) /;
    const matches = (snapshot.threads ?? "").split(/\r?\n/).filter(line => filter.test(line));
    const selected = matches.slice(0, Math.max(0, Math.min(opts.top, 8)));
    const lineLimit = Math.floor(1500 / Math.max(1, selected.length));
    return {
      type: "rpcs3-thread-snapshot",
      flip: snapshot.workingSet?.flipCounter ?? snapshot.emuFlipId,
      matchingThreads: matches.length,
      threads: selected.map(line => line.slice(0, lineLimit)),
    };
  }

  const wgslEligibility = (data.browserConsole ?? []).find(line =>
    typeof line === "string" && line.includes("SPU AOT bundle: kept "))?.match(
    /kept (\d+) of (\d+) WGSL kernels with at least (\d+) instructions/);
  return {
    type: "rpcs3-report",
    replayMode, checkpointDiagnostic,
    failure: ok ? undefined : (data.summary?.renderError ?? result.detail ?? data.failures?.[0]?.message)?.split("; events=", 1)[0]?.slice(0, 320),
    ok: Boolean(ok),
    ...(data.traceWindow ? { traceWindow: data.traceWindow } : {}),
    ...(result.flipTimings ? { recordedFlipTimings: result.flipTimings.length } : {}),
    totalFrames: data.framesCaptured ?? frames.length,
    padScheduleApplied: lastFrame.padScheduleApplied,
    ...(!ok && progress ? { lastProgress: {
      bootResult: progress.bootResult,
      emuFlipId: progress.workingSet?.flipCounter ?? progress.flipCounter,
      ppuAotDispatches: progress.ppuAotDispatches,
      spuAotDispatches: progress.spuAotTable?.dispatches ?? progress.spuAotDispatches,
      ppuLastPc: progress.ppuLastPc,
      ppuLastFunction: progress.ppuLastFunction,
      spuLastPcs: progress.spuLastPcs,
      rsx: progress.threads?.match(/^RSX [^\r\n]*/m)?.[0],
      scheduler: progress.threads?.match(/^LV2 [^\r\n]*/m)?.[0],
    } } : {}),
    ...(result.spuDispatchProfile ? { spuDispatchProfile: result.spuDispatchProfile } : {}),
    gameplayStretchFrames: data.gameplay?.stretchFrames ?? gameplaySummary?.stretchFrames ?? stretch.length,
    gameplayFlips,
    gameplayDraws,
    gameplayRingUploadBytes,
    gameplayStreamUploadBytes,
    gameplayIndexUploadBytes,
    gameplayUniformUploadBytes,
    gameplayStreamReuseHits: gameplayDirectCounter("streamReuseHits"),
    gameplayPpuAotDispatches,
    gameplayPpuDirectHleCalls,
    gameplaySpuAotDispatches,
    ...(timedFlips ? {
      rsxTiming: { mode: typeof data.options?.frameTiming === "string" ? data.options.frameTiming : "detailed",
        timedFlips, expectedFlips: gameplayFlips, dropped: result.timingDrops,
        ...(filterIntervals ? { minFlipMs: opts.minFlipMs, maxFlipMs: opts.maxFlipMs } : {}),
        ...(timedIntervals.length ? {
          intervalCount: timedIntervals.length,
          intervalMs: { p50: intervalPercentile(0.5), p95: intervalPercentile(0.95), p99: intervalPercentile(0.99) },
          slowestFlips: timedIntervals.slice(0, 5)
          .map(({ flip, durationMs, stall, totalWaitUs }) => ({ flip, durationMs: Math.round(durationMs * 100) / 100,
            ...(Number.isFinite(totalWaitUs) ? { totalSemaphoreMs: Math.round(totalWaitUs / 10) / 100 } : {}),
            ...(Number.isInteger(stall?.address) && stall.durationUs > 0 ? {
              semaphore: `0x${stall.address.toString(16)}`, waitMs: Math.round(stall.durationUs / 10) / 100,
            } : {}),
          })) } : {}),
        ...(Object.keys(vblanksBetweenFlips).length ? { vblanksBetweenFlips } : {}),
        ...(longestSemaphoreByAddress.size ? { longestSemaphores: [...longestSemaphoreByAddress.values()]
          .sort((a, b) => b.durationUs - a.durationUs).slice(0, 3)
          .map(({ address, flips, durationUs, maxUs, maxFlip }) => ({
            address: `0x${address.toString(16)}`, flips, durationUs: Math.round(durationUs), maxUs: Math.round(maxUs), maxFlip,
          })) } : {}),
        ...(!probe && !filterIntervals && measuredMs !== undefined ? { flipFps: Number((1000 * gameplayFlips / measuredMs).toFixed(2)) } : {}),
        meanUs: Object.fromEntries([...rsxPhases].map(([phase, duration]) => [phase, Math.round(duration / timedFlips)])) },
    } : {}),
    dpfMax: data.gameplay?.dpfMax ?? gameplaySummary?.dpfMax ?? maxDpf,
    gameplayFps: probe ? null : siblingSummary?.fps ?? data.gameplay?.fps ?? gameplaySummary?.fps ?? (meanMs > 0 ? Number((1000 / meanMs).toFixed(2)) : 0),
    ...(siblingSummary ? { fpsSource: "gameplay-summary.json (full elapsed, includes unobserved flips)",
      reportGameplayFps: data.gameplay?.fps ?? (meanMs > 0 ? Number((1000 / meanMs).toFixed(2)) : undefined), summaryGameplayFlips: siblingSummary.gameplayFlips,
      summaryUnobservedFlips: siblingSummary.msPerFrame?.unobserved } : {}),
    meanMsPerFrame: probe ? null : Number(meanMs.toFixed(2)),
    ppuInstructions: lastFrame?.ppuInstructions ?? data.ppuInstructionsTotal ?? data.workingSet?.ppuInstructions ?? data.status?.ppuInstructions,
    spuInstructions: lastFrame?.spuInstructions ?? data.spuInstructionsTotal ?? data.workingSet?.spuInstructions ?? data.status?.spuInstructions,
    ppuDirectHleCalls: lastFrame?.ppuDirectHleCalls ?? data.ppuDirectHleCallsTotal,
    ppuFirmwareHleCalls: lastFrame?.ppuFirmwareHleCalls ?? data.ppuFirmwareHleCallsTotal,
    spursTasksetHleCreations: lastFrame?.spursTasksetHleCreations ?? data.spursTasksetHleCreations,
    spursHandlerHleEntries: lastFrame?.spursHandlerHleEntries ?? data.spursHandlerHleEntries,
    spursTasksetAttributeHleCreations: lastFrame?.spursTasksetAttributeHleCreations ?? data.spursTasksetAttributeHleCreations,
    spursJobChainHleCreations: lastFrame?.spursJobChainHleCreations ?? data.spursJobChainHleCreations,
    spursHleInitializations: lastFrame?.spursHleInitializations ?? data.spursHleInitializations,
    spursHleFinalizations: lastFrame?.spursHleFinalizations ?? data.spursHleFinalizations,
    spursJobChainFirstHleFlip: firstJobChainHle ? flip(firstJobChainHle) : undefined,
    spuAotOverlaysLinked: lastFrame?.spuAotTable?.overlaysLinked ?? data.spuAotOverlaysLinked,
    spuWgslDispatches: lastFrame?.spuAotTable?.wgslDispatches ?? data.spuWgslDispatches,
    spuWgslRegions: lastFrame?.spuAotTable?.wgslRegions ?? data.spuWgslRegions,
    spuWgslInstructions: lastFrame?.spuAotTable?.wgslInstructions ?? data.spuWgslInstructions,
    ...(wgslEligibility ? { spuWgslEligibility: {
      kept: Number(wgslEligibility[1]), available: Number(wgslEligibility[2]), minimumPrefix: Number(wgslEligibility[3]),
    } } : {}),
    draws: data.webgpu?.drawsTotal ?? (lastFrame && draws(lastFrame)),
    drawAttempts: directStats?.drawAttempts,
    drawsSkipped: directStats?.drawsSkipped,
    bindGroupCreates: directStats?.bindGroupCreates,
    uniformRingGrows: directStats?.uniformRingGrows,
    bindGroupHits: directStats?.bindGroupHits,
    textureBindGroupCreates: directStats?.textureBindGroupCreates,
    textureBindGroupHits: directStats?.textureBindGroupHits,
    clears: directStats?.clears,
    droppedPackets: data.droppedPackets ?? data.summary?.droppedPackets,
    stoppedCleanly: result.shutdown?.stoppedCleanly ?? data.summary?.shutdown?.stoppedCleanly,
    recomp: data.recomp ?? lastFrame?.spuLlvm?.recomp ?? data.spuLlvm?.recomp ?? null,
    ppuJit: lastFrame?.ppuJitReport ?? data.ppuJit ?? null,
    spuHot: lastFrame?.spuHotReport ?? data.spuHot ?? null,
    spuMissCount: lastFrame?.spuMissCount ?? data.spuMissCount ?? undefined,
    spuFallbackReport: lastFrame?.spuFallbackReport ?? data.spuFallbackReport ?? undefined,
    spuWgsl: lastFrame?.spuLlvm?.spuWgsl ?? data.spuWgsl ?? null,
    workerErrors: (result.workerErrors ?? []).slice(0, 5),
    logTail: (data.logTail ?? []).slice(-10),
  };
}

function samplesInFlipIntervals(profile, intervals) {
  const selected = [];
  let time = profile.startTime;
  let interval = 0;
  for (const [index, id] of profile.samples.entries()) {
    time += profile.timeDeltas?.[index] ?? 0;
    while (interval < intervals.length && time > intervals[interval][1]) interval++;
    if (interval === intervals.length) break;
    if (time > intervals[interval][0]) selected.push(id);
  }
  return selected;
}

function analyzeCpuProfile(profile, label, opts, targetInfo) {
  const byId = new Map((profile.nodes || []).map((n) => [n.id, n]));
  const { startTimeUs, endTimeUs } = opts;
  const samples = opts.flipIntervals ? samplesInFlipIntervals(profile, opts.flipIntervals)
    : windowed(profile, opts.windowSec, opts.trailingSec, startTimeUs, endTimeUs);
  const catCounts = { hle: 0, spu: 0, ppu: 0, rsx: 0, compiler: 0, spin_wait: 0, other: 0 };
  let activeTotal = 0;

  for (const id of samples) {
    const node = byId.get(id);
    if (!node) continue;
    const fn = node.callFrame?.functionName || "(anonymous)";
    const url = node.callFrame?.url || "";
    if (fn === "(idle)" || fn === "(program)" || fn === "emscripten_futex_wait" || fn === "_do_futex_wait") continue;
    const cat = categorizeFunction(fn, url);
    catCounts[cat] = (catCounts[cat] || 0) + 1;
    if (cat !== "spin_wait") activeTotal++;
  }

  let rows = selfTime(profile, opts.combineWorkers ? Infinity : 500, {
    excludeSpinWaits: opts.category !== "spin_wait",
    sampleIds: samples,
  });

  if (opts.category === "spin_wait") {
    rows = rows.filter(row => isSpinWaitFunction(row.name));
  } else if (opts.category && CATEGORY_PATTERNS[opts.category]) {
    const re = CATEGORY_PATTERNS[opts.category];
    rows = rows.filter((r) => re.test(r.name) || (opts.category === "rsx" && r.where?.includes("webgpu")));
  }
  if (opts.search) {
    const re = new RegExp(opts.search, "i");
    rows = rows.filter((r) => re.test(r.name) || re.test(r.where || ""));
  }

  const topRows = (opts.combineWorkers ? rows : rows.slice(0, opts.top)).map((r) => ({
    name: r.name,
    category: categorizeFunction(r.name, r.where),
    samples: r.samples,
    pct: Number(r.percent.toFixed(2)),
  }));

  const result = {
    label,
    role: classifyWorkerProfile(profile, targetInfo),
    window: opts.profileWindow,
    totalSamples: samples.length,
    activeWorkSamples: activeTotal,
    categoryBreakdown: catCounts,
    topFunctions: topRows,
  };

  if (opts.callers) {
    result.callers = callersOf(profile, opts.callers, opts.spuCatalog ? Infinity : opts.top, {
      depth: opts.depth,
      samples,
    });
  }
  return result;
}

function attributeSpuCallers(summaries, opts) {
  const catalog = JSON.parse(fs.readFileSync(opts.spuCatalog, "utf8"));
  const sources = new Map(catalog.map(({ symbol, source }) => [symbol, source]));
  const samplesByProgram = new Map();
  const samplesBySource = new Map();
  let samples = 0;
  let programSamples = 0;
  let attributedSamples = 0;
  for (const summary of summaries) {
    if (summary.role !== "SPU") continue;
    for (const { caller, samples: count } of summary.callers) {
      samples += count;
      const symbol = caller.match(/__spu-0x[\da-f]+-[\da-z]+/i)?.[0];
      if (!symbol) continue;
      programSamples += count;
      samplesByProgram.set(symbol, (samplesByProgram.get(symbol) ?? 0) + count);
      const source = sources.get(symbol);
      if (!source) continue;
      attributedSamples += count;
      samplesBySource.set(source, (samplesBySource.get(source) ?? 0) + count);
    }
  }
  const top = (entries) => [...entries].sort((a, b) => b[1] - a[1]).slice(0, opts.top);
  const unidentifiedPrograms = [...samplesByProgram].filter(([symbol]) => !sources.get(symbol));
  return { target: String(opts.callers), window: opts.profileWindow, samples, programSamples, attributedSamples,
    programs: top(samplesByProgram).map(([symbol, samples]) => ({ symbol, samples, source: sources.get(symbol) ?? null })),
    unidentifiedPrograms: top(unidentifiedPrograms).map(([symbol, samples]) => ({ symbol, samples })),
    sources: top(samplesBySource).map(([source, samples]) => ({ source, samples })),
  };
}

function combineWorkerProfiles(summaries, opts) {
  const byRole = new Map();
  for (const { role, activeWorkSamples, categoryBreakdown, topFunctions } of summaries) {
    const includedSamples = activeWorkSamples + (opts.category === "spin_wait" ? categoryBreakdown.spin_wait : 0);
    if (!includedSamples) continue;
    if (!byRole.has(role)) byRole.set(role, { workers: 0, activeWorkSamples: 0, includedSamples: 0, functions: new Map() });
    const group = byRole.get(role);
    group.workers++;
    group.activeWorkSamples += activeWorkSamples;
    group.includedSamples += includedSamples;
    for (const { name, category, samples } of topFunctions) {
      const key = JSON.stringify([name, category]);
      const entry = group.functions.get(key) ?? { name, category, samples: 0 };
      entry.samples += samples;
      group.functions.set(key, entry);
    }
  }
  return Array.from(byRole, ([role, { workers, activeWorkSamples, includedSamples, functions }]) => ({
    role,
    workers,
    activeWorkSamples,
    ...(opts.profileWindow ? {
      window: opts.profileWindow,
      activeSamplesPerFlip: Number((activeWorkSamples / opts.profileWindow.flips).toFixed(2)),
    } : {}),
    topFunctions: [...functions.values()].sort((a, b) => b.samples - a.samples).slice(0, opts.top)
      .map(row => ({ ...row, pct: Number((100 * row.samples / includedSamples).toFixed(2)) })),
  })).sort((a, b) => b.activeWorkSamples - a.activeWorkSamples);
}

function analyzeTraceJson(data, opts) {
  const events = Array.isArray(data) ? data : (data.traceEvents || []);
  const durByName = new Map();
  const re = opts.search ? new RegExp(opts.search, "i") : null;
  for (const ev of events) {
    if (!ev || !ev.name) continue;
    if (re && !re.test(ev.name) && !re.test(ev.cat || "")) continue;
    const dur = Number(ev.dur || 0);
    const prev = durByName.get(ev.name) || { name: ev.name, cat: ev.cat || "", count: 0, totalUs: 0 };
    prev.count += 1;
    prev.totalUs += dur;
    durByName.set(ev.name, prev);
  }
  const ranked = [...durByName.values()]
    .sort((a, b) => (b.totalUs - a.totalUs) || (b.count - a.count))
    .slice(0, opts.top)
    .map((e) => ({ name: e.name, cat: e.cat, count: e.count, totalMs: Number((e.totalUs / 1000).toFixed(2)) }));
  return {
    type: "chrome-trace",
    totalEvents: events.length,
    topEvents: ranked,
  };
}

function summarizeLinkReport(report, opts) {
  const search = opts.search && new RegExp(opts.search, "i");
  if (opts.spuPolicies) {
    const comparison = JSON.parse(fs.readFileSync(opts.spuPolicies, "utf8"));
    return summarizeSpuPolicies(report.modules, comparison);
  }
  if (opts.observedImports) {
    if (opts.importer || opts.linkPolicy) throw new Error("Observed import calls are process-wide, use --search to filter");
    const summary = JSON.parse(fs.readFileSync(opts.observedImports, "utf8"));
    return rankImportCalls(report.modules, summary.spuDispatchProfile?.importProfile, { search, top: opts.top });
  }
  const counts = { hle: 0, "hle-with-firmware-resources": 0, "guest-aot": 0, "runtime-binding": 0, unresolved: 0 };
  const coverage = {};
  const dependencies = {};
  let incompleteImplementations = 0;
  if (opts.linkPolicy && !Object.hasOwn(counts, opts.linkPolicy)) {
    throw new Error(`Unknown AOT link policy: ${opts.linkPolicy}`);
  }
  const remaining = new Map();
  const seen = new Set();
  const matches = [];
  for (const executable of report.modules) {
    const importer = `${executable.kind}/${executable.file}`;
    if (opts.importer && !opts.importer.test(importer)) continue;
    for (const { module, fnid, name, policy, providers } of executable.imports) {
      if (search && !search.test(`${module} ${fnid} ${name ?? ""}`)) continue;
      if (opts.linkPolicy && opts.linkPolicy !== policy) continue;
      const key = `${module}\t${fnid}`;
      if (seen.has(key)) continue;
      seen.add(key);
      if (!Object.hasOwn(counts, policy)) throw new Error(`Unknown AOT link policy for ${module}:${fnid}: ${policy}`);
      counts[policy]++;
      const audit = firmwareOperation({ module, fnid, name, policy, providers });
      coverage[audit.coverage] = (coverage[audit.coverage] ?? 0) + 1;
      if (audit.dependency) dependencies[audit.dependency] = (dependencies[audit.dependency] ?? 0) + 1;
      if (audit.incompleteImplementation) incompleteImplementations++;
      if ((search || opts.importer || opts.linkPolicy) && matches.length < opts.top) {
        matches.push({ module, fnid, name, policy, importer, audit, ...(providers?.length ? { providers } : {}) });
      }
      if (policy !== "hle" && policy !== "hle-with-firmware-resources") {
        const entry = remaining.get(module) ?? { module, guestAot: 0, runtimeBinding: 0, unresolved: 0 };
        if (policy === "guest-aot") entry.guestAot++;
        if (policy === "runtime-binding") entry.runtimeBinding++;
        if (policy === "unresolved") entry.unresolved++;
        remaining.set(module, entry);
      }
    }
  }
  const total = ({ guestAot, runtimeBinding, unresolved }) => guestAot + runtimeBinding + unresolved;
  return {
    type: "rpcs3-aot-link-report",
    coverage, dependencies, incompleteImplementations,
    distinctSymbols: seen.size,
    counts,
    ...(search || opts.importer || opts.linkPolicy ? { matches } : {}),
    remainingByModule: [...remaining.values()]
      .sort((left, right) => total(right) - total(left) || left.module.localeCompare(right.module))
      .slice(0, opts.top),
  };
}

function intervalUnionUs(intervals) {
  let total = 0;
  let coveredThrough = 0;
  for (const [begin, end] of intervals.sort(([left], [right]) => left - right)) {
    total += Math.max(0, end - Math.max(begin, coveredThrough));
    coveredThrough = Math.max(coveredThrough, end);
  }
  return total;
}

function summarizeReservationWaits(result, log, opts) {
  const events = [];
  const pattern = /reservation wait: event=(\d+) direction=(get|put) kind=(same-line|aliased-line|unknown) pc=(0x\w+) lr=(0x\w+) ea=(0x\w+) owner_pc=(0x\w+) owner_line=(0x\w+) start_us=(\d+) wait_us=(\d+) completed_flip=(\d+)/g;
  for (const [, event, direction, kind, pc, lr, ea, ownerPc, ownerLine, start, duration, completedFlip] of log.matchAll(pattern)) {
    events.push({ event: +event, direction, kind, pc, lr, ea, ownerPc, ownerLine, startUs: +start, waitUs: +duration, completedFlip: +completedFlip });
  }
  if (!(result.flipTimings?.length > 1)) throw new Error("Reservation waits require the same replay's RSX flip timings");
  const windows = [];
  for (let index = 1; index < result.flipTimings.length; index++) {
    const timing = result.flipTimings[index];
    const previous = result.flipTimings[index - 1];
    const durationMs = timing.hostTimeMs - previous.hostTimeMs;
    if (timing.emuFlipId !== previous.emuFlipId + 1 || timing.emuFlipId < opts.gameplayStartFlip ||
        timing.emuFlipId > opts.gameplayEndFlip || !(durationMs > (opts.minFlipMs ?? 0)) ||
        durationMs > (opts.maxFlipMs ?? Infinity)) continue;
    if (opts.semaphoreAddress === undefined) {
      windows.push([previous.monotonicUs, timing.monotonicUs]);
      continue;
    }
    const stall = timing.longestSemaphore;
    if (stall?.address === opts.semaphoreAddress && stall.durationUs > 0) {
      windows.push([stall.startedUs, stall.startedUs + stall.durationUs]);
    }
  }
  if (!windows.length || windows.some(([begin, end]) => !Number.isFinite(begin) || !(end > begin))) {
    throw new Error("No matching RSX intervals with monotonic timestamps");
  }
  const byOwner = new Map();
  const byRequester = new Map();
  let selected = 0;
  for (const event of events) {
    const intersections = [];
    for (const [begin, end] of windows) {
      const start = Math.max(begin, event.startUs);
      const stop = Math.min(end, event.startUs + event.waitUs);
      if (stop > start) intersections.push([start, stop]);
    }
    const overlapUs = intersections.reduce((total, [begin, end]) => total + end - begin, 0);
    if (!overlapUs) continue;
    selected++;
    const owner = byOwner.get(event.kind) ?? { count: 0, overlapUs: 0, intersections: [] };
    owner.count++;
    owner.overlapUs += overlapUs;
    owner.intersections.push(...intersections);
    byOwner.set(event.kind, owner);
    const key = `${event.direction} ${event.pc}`;
    const requester = byRequester.get(key) ?? { direction: event.direction, pc: event.pc, count: 0, overlapUs: 0, longest: event };
    requester.count++;
    requester.overlapUs += overlapUs;
    if (event.waitUs > requester.longest.waitUs) requester.longest = event;
    byRequester.set(key, requester);
  }
  const ownerSummary = Object.fromEntries([...byOwner].map(([kind, { count, overlapUs, intersections }]) =>
    [kind, { count, overlapUs, wallOverlapUs: intervalUnionUs(intersections) }]));
  return { events: events.length, selected, timingDrops: result.timingDrops ?? 0,
    truncated: log.includes("reservation wait trace reached its 4096-event limit"),
    windows: windows.length, wallOverlapUs: intervalUnionUs([...byOwner.values()].flatMap(owner => owner.intersections)),
    byOwner: ownerSummary, top: [...byRequester.values()].sort((a, b) => b.overlapUs - a.overlapUs).slice(0, opts.top) };
}

const opts = parseArgs(process.argv);
if (opts.spuCatalog && !opts.callers && !opts.edgeBaseline) {
  throw new Error("--spu-catalog requires --callers, --callers-regex, or --edge-baseline");
}
if (!opts.files.length) {
  console.error("Usage: node web/scripts/query-profile.mjs <file.cpuprofile|report.json|trace.json|link-report.json> [--category hle|spu|ppu|rsx] [--descriptor-timeline] [--state-reference native-flips.json] [--search regex] [--callers fn] [--top 20]");
  process.exit(1);
}

const targetFile = path.resolve(opts.files[0]);
if (opts.spuCall) {
  const lsSize = 0x40000;
  const gprSize = 128 * 16;
  const store = fs.readFileSync(targetFile);
  const regs = fs.readFileSync(`${targetFile}.gpr`);
  if (store.length !== lsSize * 2 || regs.length !== gprSize * 2) {
    throw new Error("Expected paired SPU local-store and register captures");
  }
  const scalar = (reg, snapshot = 0) => regs.readUInt32LE(snapshot * gprSize + reg * 16 + 12);
  if (scalar(1) !== scalar(1, 1)) throw new Error("SPU stack pointer changed across the call");
  const hex = value => `0x${value.toString(16)}`;
  const changedBytesByLane = [0, 0, 0, 0];
  const changedBitsByLane = [0, 0, 0, 0];
  const changedBytesByPage = new Map();
  for (let offset = 0; offset < lsSize; offset++) {
    const changedBits = store[offset] ^ store[lsSize + offset];
    if (!changedBits) continue;
    changedBytesByLane[offset % 4]++;
    changedBitsByLane[offset % 4] |= changedBits;
    const page = offset & ~0xfff;
    changedBytesByPage.set(page, (changedBytesByPage.get(page) ?? 0) + 1);
  }
  console.log(JSON.stringify({
    type: "rpcs3-spu-call",
    returnPc: hex(scalar(0) & 0x3fffc),
    entryArguments: Array.from({ length: 6 }, (_, index) => hex(scalar(3 + index))),
    changedBytesByLane,
    changedBitsByLane: changedBitsByLane.map(hex),
    pages: [...changedBytesByPage].map(([base, bytes]) => ({ base: hex(base), bytes })),
  }, null, 2));
  process.exit(0);
}
if (opts.nativeDmaTimeline) {
  const reference = opts.stateReference ? JSON.parse(fs.readFileSync(opts.stateReference, "utf8")) : null;
  const flips = reference?.frames ?? reference?.flips?.frames ?? [];
  if (reference && (!flips.length || flips.some(({ monotonicUs }, index) =>
    !Number.isFinite(monotonicUs) || (index > 0 && monotonicUs < flips[index - 1].monotonicUs)))) {
    throw new Error("Native DMA timeline requires ordered monotonic flip timestamps");
  }
  if (!reference && (opts.gameplayStartFlip || Number.isFinite(opts.gameplayEndFlip))) {
    throw new Error("Filtering native DMA by flip requires --state-reference");
  }

  const records = [];
  const fields = /native SPU DMA probe: direction=(GET|PUT) thread=(0x[\da-f]+) pc=(0x[\da-f]+) ea=(0x[\da-f]+) ls=(0x[\da-f]+) size=(0x[\da-f]+) offset=(0x[\da-f]+) monotonicUs=([\d.]+) word=(0x[\da-f]+)(?: code=([\da-f]{24}))?/i;
  const publishFields = /native PPU publish probe: pc=(0x[\da-f]+) ea=(0x[\da-f]+) monotonicUs=([\d.]+) word=(0x[\da-f]+)/i;
  const lines = createInterface({ input: fs.createReadStream(targetFile), crlfDelay: Infinity });
  for await (const line of lines) {
    const fingerprint = parseDescriptorFingerprint(line);
    const span = parseDescriptorSpan(line);
    const match = fields.exec(line);
    if (match) {
      const [, direction, thread, pc, ea, ls, size, offset, timestamp, word, code] = match;
      records.push({ direction, thread, pc, ea, ls, size, offset, monotonicUs: Number(timestamp), word, code, fingerprint, span });
    } else {
      const publish = publishFields.exec(line);
      if (publish) {
        const [, pc, ea, timestamp, word] = publish;
        records.push({ direction: "PUBLISH", pc, ea, monotonicUs: Number(timestamp), word, fingerprint, span });
      }
    }
  }
  records.sort((a, b) => a.monotonicUs - b.monotonicUs);

  const search = opts.search ? new RegExp(opts.search, "i") : null;
  let flipIndex = 0;
  if (reference) {
    for (const record of records) {
      while (flipIndex < flips.length && flips[flipIndex].monotonicUs < record.monotonicUs) flipIndex++;
      record.endingFlip = flips[flipIndex]?.emuFlipId ?? null;
    }
  }
  const inWindow = record => !reference || (record.endingFlip !== null &&
    record.endingFlip >= opts.gameplayStartFlip && record.endingFlip <= opts.gameplayEndFlip);
  let output;
  if (opts.descriptorGetPc !== undefined) {
    const events = records.map(record => ({
      kind: record.direction.toLowerCase(), ea: Number(record.ea), pc: Number(record.pc), word: Number(record.word),
      lsa: Number(record.ls), offset: Number(record.offset),
      fingerprint: record.fingerprint, span: record.span,
      endingFlip: record.endingFlip, record,
    }));
    output = pairDescriptorReads(events, opts, ({ record }) => record, inWindow);
  } else {
    const matched = records.filter(record => inWindow(record) && (!search || search.test(JSON.stringify(record))));
    const words = {};
    for (const { word } of matched) words[word] = (words[word] ?? 0) + 1;
    output = { records: records.length, matches: matched.length, words, events: matched.slice(-opts.top) };
  }
  await new Promise((resolve, reject) => {
    process.stdout.write(JSON.stringify(output, null, 2) + "\n", error => error ? reject(error) : resolve());
  });
  process.exit(0);
}

if (opts.watchWriters) {
  const writers = new Map();
  const timestampsByAddress = new Map();
  const publications = [];
  const search = opts.search ? new RegExp(opts.search, "i") : null;
  const lines = createInterface({ input: fs.createReadStream(targetFile), crlfDelay: Infinity });
  for await (const line of lines) {
    if (search && !search.test(line)) continue;
    const ppu = line.match(/PPU memory watch write: .*?address=(0x[\da-f]+) .*?thread=(0x[\da-f]+) pc=(0x[\da-f]+) instruction=(0x[\da-f]+)/i);
    const spu = ppu ? null : line.match(/SPU DMA memory watch: .*?direction=PUT thread=(0x[\da-f]+) pc=(0x[\da-f]+).*?watch=(0x[\da-f]+)/i);
    if (!ppu && !spu) continue;
    const core = ppu ? "PPU" : "SPU";
    const address = ppu?.[1] ?? spu[3];
    const thread = ppu?.[2] ?? spu[1];
    const pc = ppu && Number(ppu[4]) ? ppu[4] : ppu?.[3] ?? spu[2];
    const lr = spu ? line.match(/\blr=(0x[\da-f]+)/i)?.[1] : undefined;
    const key = `${address} ${core} ${thread} ${pc} ${lr ?? ""}`;
    const writer = writers.get(key) ?? { address, core, thread, pc, ...(lr ? { lr } : {}), writes: 0 };
    writer.writes++;
    writers.set(key, writer);
    const clock = opts.flipReport && spu && line.match(/\bmonotonicUs=([\d.]+)/);
    if (clock) publications.push(Number(clock[1]));
    const received = line.match(/ receivedMs=(\d+)$/);
    if (received) {
      const stamps = timestampsByAddress.get(address) ?? [];
      stamps.push(Number(received[1]));
      timestampsByAddress.set(address, stamps);
    }
  }
  const ranked = [...writers.values()].sort((a, b) => b.writes - a.writes);
  const publicationGaps = [...timestampsByAddress].flatMap(([address, stamps]) => {
    if (stamps.length < 2) return [];
    const gaps = stamps.slice(1).map((stamp, index) => stamp - stamps[index]).sort((a, b) => a - b);
    return [{ address, samples: gaps.length, p50Ms: gaps[Math.floor(gaps.length / 2)],
      p95Ms: gaps[Math.ceil(gaps.length * 0.95) - 1], maxMs: gaps.at(-1) }];
  }).sort((a, b) => b.samples - a.samples);
  let flipPublications;
  if (opts.flipReport) {
    const report = JSON.parse(fs.readFileSync(opts.flipReport, "utf8"));
    const flips = report.result?.flipTimings ?? [];
    if (flips.length < 2 || flips.some(({ monotonicUs }, index) =>
      !Number.isFinite(monotonicUs) || (index && monotonicUs <= flips[index - 1].monotonicUs))) {
      throw new Error("The report needs strictly increasing monotonic flip timings");
    }
    publications.sort((a, b) => a - b);
    let cursor = 0;
    const measured = [];
    for (let i = 1; i < flips.length; i++) {
      const start = flips[i - 1];
      const end = flips[i];
      while (publications[cursor] <= start.monotonicUs) cursor++;
      const first = cursor;
      while (publications[cursor] <= end.monotonicUs) cursor++;
      if (end.emuFlipId !== start.emuFlipId + 1 ||
          end.emuFlipId < opts.gameplayStartFlip || end.emuFlipId > opts.gameplayEndFlip) continue;
      const writes = cursor - first;
      const durationMs = (end.monotonicUs - start.monotonicUs) / 1000;
      const waitMs = (end.phasesUs?.semaphoreWait ?? 0) / 1000;
      measured.push({ flip: end.emuFlipId, durationMs, waitMs, writes,
        ...(writes ? { firstWriteMs: (publications[first] - start.monotonicUs) / 1000,
          lastWriteMs: (publications[cursor - 1] - start.monotonicUs) / 1000 } : {}) });
    }
    flipPublications = { measuredFlips: measured.length,
      flipsWithWrites: measured.filter(({ writes }) => writes).length,
      slowest: measured.sort((a, b) => b.durationMs - a.durationMs).slice(0, opts.top) };
  }
  console.log(JSON.stringify({ type: "rpcs3-memory-writers", writers: ranked.slice(0, opts.top),
    ...(publicationGaps.length ? { receivedGaps: publicationGaps.slice(0, opts.top) } : {}),
    ...(flipPublications ? { flipPublications } : {}) }, null, 2));
  process.exit(0);
}
let raw = JSON.parse(fs.readFileSync(targetFile, "utf8"));
if (opts.descriptorTimeline && Number.isInteger(raw?.descriptorRecords) && typeof raw.report === "string") {
  const reportPath = path.resolve(path.dirname(targetFile), raw.report);
  const siblingReport = path.join(path.dirname(targetFile), path.basename(reportPath));
  raw = JSON.parse(fs.readFileSync(fs.existsSync(reportPath) ? reportPath : siblingReport, "utf8"));
}

if (raw && Array.isArray(raw.nodes) && Array.isArray(raw.samples)) {
  if (opts.semaphoreSpan && opts.semaphoreAddress === undefined) {
    throw new Error("--semaphore-span requires --semaphore-address");
  }
  const targetsPath = `${targetFile}.targets.json`;
  const meta = (opts.allWorkers || opts.cpuReport) && fs.existsSync(targetsPath)
    ? JSON.parse(fs.readFileSync(targetsPath, "utf8")) : undefined;
  if (opts.cpuReport) {
    const report = JSON.parse(fs.readFileSync(opts.cpuReport, "utf8"));
    // Older run-performance captures recorded the calibration only in the sibling report.
    const isPerformanceReport = report.profileWindow && path.basename(targetFile) === "run.cpuprofile"
      && path.resolve(opts.cpuReport) === path.resolve(path.dirname(targetFile), "report.json");
    const clock = meta?.clock ?? (isPerformanceReport ? report.clock : undefined);
    if (!Number.isFinite(clock?.offsetUs)) throw new Error("CPU profile has no calibrated clock");
    const result = report.result ?? report;
    const flip = (frame) => frame.emuFlipId ?? frame.flipId;
    const bounds = [result.flipTimings, result.frames ?? report.frames].flatMap(frames => {
      if (!frames) return [];
      const open = frames.find(frame => flip(frame) === opts.gameplayStartFlip - 1)?.hostTimeMs;
      const close = frames.find(frame => flip(frame) === opts.gameplayEndFlip)?.hostTimeMs;
      return Number.isFinite(open) && Number.isFinite(close) && close > open ? [{ open, close }] : [];
    })[0];
    if (!bounds) {
      throw new Error("CPU profile needs captured opening and closing flips with increasing timestamps");
    }
    const { open, close } = bounds;
    opts.startTimeUs = open * 1000 + clock.offsetUs;
    opts.endTimeUs = close * 1000 + clock.offsetUs;
    opts.profileWindow = {
      firstFlip: opts.gameplayStartFlip,
      lastFlip: opts.gameplayEndFlip,
      flips: opts.gameplayEndFlip - opts.gameplayStartFlip + 1,
      elapsedMs: Math.round(close - open),
      clockUncertaintyUs: Math.round(clock.uncertaintyUs),
    };
    if (opts.minFlipMs !== undefined || opts.maxFlipMs !== undefined || opts.semaphoreAddress !== undefined) {
      const timings = new Map((result.flipTimings ?? []).map(timing => [flip(timing), timing]));
      const intervals = [];
      let elapsedMs = 0;
      for (let frame = opts.gameplayStartFlip; frame <= opts.gameplayEndFlip; frame++) {
        const timing = timings.get(frame);
        const start = timings.get(frame - 1)?.hostTimeMs;
        const end = timing?.hostTimeMs;
        if (!Number.isFinite(start) || !Number.isFinite(end) || end <= start) {
          throw new Error(`CPU profile flip filtering requires consecutive RSX timestamps through flip ${frame}`);
        }
        const duration = end - start;
        if (duration <= (opts.minFlipMs ?? 0) || duration > (opts.maxFlipMs ?? Infinity)) continue;
        const stall = timing.longestSemaphore;
        if (opts.semaphoreAddress !== undefined &&
            (stall?.address !== opts.semaphoreAddress || !(stall.durationUs > 0))) continue;
        let intervalStart = start * 1000;
        let intervalEnd = end * 1000;
        if (opts.semaphoreSpan) {
          if (!Number.isFinite(stall.startedUs) || !Number.isFinite(timing.monotonicUs)) {
            throw new Error("Semaphore spans require a capture with both wait and flip timestamps");
          }
          const waitStart = intervalEnd + stall.startedUs - timing.monotonicUs;
          intervalStart = Math.max(intervalStart, waitStart);
          intervalEnd = Math.min(intervalEnd, waitStart + stall.durationUs);
          if (intervalStart >= intervalEnd) continue;
        }
        intervals.push([intervalStart + clock.offsetUs, intervalEnd + clock.offsetUs]);
        elapsedMs += (intervalEnd - intervalStart) / 1000;
      }
      if (!intervals.length) throw new Error("No measured flip intervals matched the duration filter");
      opts.flipIntervals = intervals;
      Object.assign(opts.profileWindow, {
        flips: intervals.length,
        elapsedMs: Math.round(elapsedMs),
        minFlipMs: opts.minFlipMs,
        maxFlipMs: opts.maxFlipMs,
        ...(opts.semaphoreAddress !== undefined && { semaphoreAddress: opts.semaphoreAddress, semaphoreSpan: !!opts.semaphoreSpan }),
      });
    }
  } else if (opts.minFlipMs !== undefined || opts.maxFlipMs !== undefined || opts.semaphoreAddress !== undefined) {
    throw new Error("CPU profile flip filtering requires --cpu-report");
  }
  if (opts.allWorkers && meta) {
    const summaries = [];
    for (const t of meta.targets || []) {
      if (!t.profilePath || !fs.existsSync(t.profilePath) || (t.activeWorkSamples || 0) === 0) continue;
      const prof = JSON.parse(fs.readFileSync(t.profilePath, "utf8"));
      summaries.push(analyzeCpuProfile(prof, path.basename(t.profilePath), opts, t.targetInfo));
    }
    const output = opts.spuCatalog ? attributeSpuCallers(summaries, opts)
      : opts.combineWorkers ? combineWorkerProfiles(summaries, opts) : summaries;
    console.log(JSON.stringify(output, null, 2));
  } else {
    const summary = analyzeCpuProfile(raw, path.basename(targetFile), opts);
    const output = opts.spuCatalog ? attributeSpuCallers([summary], opts)
      : opts.combineWorkers ? combineWorkerProfiles([summary], opts) : summary;
    console.log(JSON.stringify(output, null, 2));
  }
} else if (Array.isArray(raw) && /^__spu-0x/i.test(raw[0]?.symbol) && Number.isSafeInteger(raw[0]?.instructions)) {
  const search = opts.search ? new RegExp(opts.search, "i") : null;
  const matches = search ? raw.filter(program => search.test(program.symbol) || search.test(program.source ?? "")) : raw;
  console.log(JSON.stringify({ type: "rpcs3-spu-program-catalog", programs: raw.length,
    matchingPrograms: matches.length, matches: matches.slice(0, opts.top) }, null, 2));
} else if (raw && (Array.isArray(raw.traceEvents) || Array.isArray(raw))) {
  console.log(JSON.stringify(analyzeTraceJson(raw, opts), null, 2));
} else if (raw?.schemaVersion === 1 && Array.isArray(raw.edges) && Array.isArray(raw.beginFrames) && Array.isArray(raw.endFrames)) {
  const search = opts.search ? new RegExp(opts.search, "i") : null;
  if (opts.edgeBaseline) {
    const baseline = JSON.parse(fs.readFileSync(opts.edgeBaseline, "utf8"));
    if (baseline?.schemaVersion !== 1 || !Array.isArray(baseline.edges) || !raw.sourceSha256
      || raw.sourceSha256 !== baseline.sourceSha256 || !(raw.samples > 0) || !(baseline.samples > 0)) {
      throw new Error("Edge comparison requires nonempty profiles of the same offline SPU inputs");
    }
    const edges = new Map();
    const images = opts.spuCatalog && new Map(JSON.parse(fs.readFileSync(opts.spuCatalog, "utf8"))
      .filter(({ source }) => source).map(({ symbol, source }) => [symbol, source]));
    const sourceCounts = new Map();
    for (const [profile, field] of [[baseline, "baselineShare"], [raw, "currentShare"]]) {
      for (const { from, to, samples } of profile.edges) {
        const source = images && (images.get(from.symbol) ?? "(unattributed)");
        if (search && !search.test(`${from.symbol} ${to.symbol} ${source || ""}`)) continue;
        if (source) {
          const row = sourceCounts.get(source) ?? { source, baselineSamples: 0, currentSamples: 0 };
          row[field === "baselineShare" ? "baselineSamples" : "currentSamples"] += samples;
          sourceCounts.set(source, row);
        }
        const key = `${from.symbol}:${to.symbol}`;
        const row = edges.get(key) ?? { from: from.symbol, to: to.symbol, baselineShare: 0, currentShare: 0 };
        row[field] += samples / profile.samples;
        edges.set(key, row);
      }
    }
    const changes = Array.from(edges.values(), row => ({ ...row, shareDelta: row.currentShare - row.baselineShare }))
      .sort((a, b) => Math.abs(b.shareDelta) - Math.abs(a.shareDelta)).slice(0, opts.top);
    const sources = Array.from(sourceCounts.values(), row => ({ ...row,
      shareDelta: row.currentSamples / raw.samples - row.baselineSamples / baseline.samples,
    })).sort((a, b) => Math.abs(b.shareDelta) - Math.abs(a.shareDelta)).slice(0, opts.top);
    console.log(JSON.stringify({ type: "rpcs3-spu-edge-comparison", baselineSamples: baseline.samples,
      currentSamples: raw.samples, baselineDropped: baseline.dropped, currentDropped: raw.dropped,
      baselineWindow: [baseline.beginFrames, baseline.endFrames], currentWindow: [raw.beginFrames, raw.endFrames], changes,
      ...(images ? { sources } : {}),
    }, null, 2));
  } else {
    const matches = raw.edges.filter(({ from, to }) => !search || search.test(`${from.symbol} ${to.symbol}`));
    console.log(JSON.stringify({ type: "rpcs3-spu-edge-profile", samples: raw.samples, dropped: raw.dropped,
      matchingSamples: matches.reduce((total, edge) => total + edge.samples, 0),
      matches: matches.slice(0, opts.top).map(({ from, to, samples, observedSourceShare }) => ({
        from: from.symbol, to: to.symbol, samples, observedSourceShare,
      })),
    }, null, 2));
  }
} else if (raw?.version === 1 && Array.isArray(raw.modules) && raw.modules.every((module) => Array.isArray(module.imports))) {
  console.log(JSON.stringify(summarizeLinkReport(raw, opts), null, 2));
} else if (opts.reservationWaits) {
  const log = fs.readFileSync(opts.reservationWaits, "utf8");
  console.log(JSON.stringify(summarizeReservationWaits(raw.result ?? raw, log, opts), null, 2));
} else {
  console.log(JSON.stringify(summarizeReportJson(raw, opts), null, 2));
}
