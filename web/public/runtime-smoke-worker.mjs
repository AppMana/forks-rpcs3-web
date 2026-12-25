import { PacketKind, copyFrontPacket, discardFrontPacket, packetSummary } from "./rpcs3-webgpu-packet.mjs";
import { wasmMaximumMemoryPages } from "./rpcs3-wasm-memory.mjs";
// RPCS3 surface store effects carried by packets discarded without rendering; the next rendered frame applies them first
let carriedSurfaceOps = [];
import { createPpuDispatcher } from "./rpcs3-ppu-dispatcher.mjs";
import { createSpuDispatcher } from "./rpcs3-spu-dispatcher.mjs";

const scope = self;
let module;
let persistentMainInstance;
let persistentMainMemory;
let logs = [];
let initialized = 0;
let bootResult = -1;
let bootStartedAt = 0;
let fixtureBytes = 0;
let frameSequence = 0;
let debugAddresses = [];
let tracePc = 0;
let tracePcs = [];
let traceDelayPc = 0;
let watchAddress = 0;
let watchSpuDmaAddress = 0;
let watchSpuDmaLs;
let faultGuestRanges = [];
let descriptorTraceEnabled = false;
let collectDescriptorHistory = false;
let descriptorHistoryFloor = 0;
const descriptorHistory = new Map();
let stateProbeEnabled = false;
let padDeliveryTraceEnabled = false;

function setSpuDmaWatch(armed) {
  if (watchSpuDmaLs !== undefined) module._rpcs3_web_set_spu_dma_watch_ls?.(armed ? watchSpuDmaLs : 0xffffffff);
  else module._rpcs3_web_set_spu_dma_watch_address?.(armed ? watchSpuDmaAddress : 0);
}
let watchStartFlip = 0;
let pendingDescriptorWatch;
let descriptorWatchActualFlip;
let watchCaptureLive = false;
let watchCaptureLsWriteOpcode;
let watchCaptureCallOpcode;
let captureSpuCallMode = 4;
let clockScale = 0;
let accurateSpuDma;
let atomicNotifyReentry = 0;
let sparseVmProbe = 0;
let packetTimeoutMs = 10_000;
let progressIntervalMs = 250;
let progressTimer;
let dispatchLines = [];
let ppuDispatcher;
let ppuAotTable = null;
let spuAotTable = null;
let persistentStrictAot = false;
let strictAotFailure = false;
let spuLlvmPool = null;
let ppuJit = false;
let autoRecomp = false;
let spuDispatcher;
let padState = { digital1: 0, digital2: 0, leftX: 128, leftY: 128, rightX: 128, rightY: 128 };
let moduleCreateMs = 0;
let recordInputs = false;
const inputTrace = [];
const pendingScheduledInput = [];
let inputScheduleReady = false;
let scheduledInputLastFrame = 0;
let spuFallbackHistogram = false;
let spuInterpFallback = false;
let spuMlaaMode = "off";
let ppuProfile = false;
let diagnostics = false;
let presentLatestOnly = false;
let consumedFlips = 0;
let directGpu;
let consumedDirectDraws = 0;
// A core whose guest threads can suspend: its file-touching entry points return promises, and the
// boot has to run off this thread so this one can keep servicing them.
let suspendingCore = false;
let presentedSkips = 0;
let frameCounterAddress = 0;
let benchmark = false;
let spuProfileStartFlip;
let spuProfileActualFlip;
let spuReservationTraceUs;

function startSpuProfile() {
  module.ccall("rpcs3_web_spu_dispatch_profile_enable", null, [], []);
  if (spuReservationTraceUs !== undefined) {
    module._rpcs3_web_set_spu_reservation_trace_us(spuReservationTraceUs);
  }
}
let collectFrameTiming = false;

function spuAotStats() {
  if (!spuAotTable && !module?._rpcs3_web_spu_mlaa_dispatches) return null;
  const verifiedStage = module._rpcs3_web_spu_mlaa_verified_stage;
  const mlaaVerifiedByStage = verifiedStage && spuMlaaMode?.startsWith("verify")
    ? { edges: verifiedStage(0) >>> 0, runs: verifiedStage(1) >>> 0,
      compact: verifiedStage(2) >>> 0, transpose: verifiedStage(3) >>> 0 }
    : undefined;
  return {
    ...(spuAotTable || {}),
    dispatches: Number(module.ccall("rpcs3_web_spu_aot_dispatches", "number", [], [])),
    fallbacks: Number(module.ccall("rpcs3_web_spu_aot_fallbacks", "number", [], [])),
    overlaysLinked: module._rpcs3_web_spu_aot_overlays_linked?.() >>> 0,
    wgslDispatches: module._rpcs3_web_spu_wgsl_dispatches?.() >>> 0,
    mlaaMode: spuMlaaMode,
    mlaaVerified: module._rpcs3_web_spu_mlaa_verified?.() >>> 0,
    mlaaVerifiedByStage,
    mlaaMismatches: module._rpcs3_web_spu_mlaa_mismatches?.() >>> 0,
    mlaaDispatches: module._rpcs3_web_spu_mlaa_dispatches?.() >>> 0,
    gpuMlaaDispatches: module._rpcs3_web_gpu_mlaa_dispatches?.() >>> 0,
    gpuMlaaSkippedReadbacks: module._rpcs3_web_gpu_mlaa_skipped_readbacks?.() >>> 0,
    gpuMlaaSkippedUploads: module._rpcs3_web_gpu_mlaa_skipped_uploads?.() >>> 0,
    wgslRegions: module._rpcs3_web_spu_wgsl_regions?.() >>> 0,
    wgslInstructions: Number(module._rpcs3_web_spu_wgsl_instructions?.() ?? 0n),
  };
}

function frameTimings() {
  if (!collectFrameTiming) return undefined;
  const batch = JSON.parse(module.ccall("rpcs3_web_frame_timing_drain", "string", [], []));
  const hostTimeMs = performance.timeOrigin + performance.now();
  return { dropped: batch.dropped, frames: batch.frames.map(({ timeUs, ...frame }) => ({
    ...frame, monotonicUs: timeUs, hostTimeMs: hostTimeMs + (timeUs - batch.nowUs) / 1000,
  })) };
}

function readSpuDmaCapture() {
  const capture = Number(module?._rpcs3_web_spu_dma_capture_address?.() ?? 0);
  if (!capture) return undefined;
  const heap = module.HEAPU8;
  const [lsa, size, ea, watchedPc] = new Uint32Array(heap.buffer, capture, 4);
  const gprs = Number(module._rpcs3_web_spu_dma_capture_gpr_address?.() ?? 0);
  return {
    lsa, ea, watchedPc, bytes: heap.slice(capture + 16, capture + 16 + size),
    threadId: module._rpcs3_web_spu_dma_capture_thread?.() >>> 0,
    gprs: gprs ? heap.slice(gprs, gprs + (size === 0x80000 ? 2 : 1) * 128 * 16) : undefined,
  };
}

// Exact guest-memory slices at a fault, read straight out of the Wasm heap
// page by page (unmapped pages come back zeroed).
function readGuestFaultDump() {
  if (!faultGuestRanges.length || !module?._rpcs3_web_debug_guest_ptr) return undefined;
  const heap = module.HEAPU8;
  return faultGuestRanges.map(([address, size]) => {
    const bytes = new Uint8Array(size);
    for (let offset = 0; offset < size; offset += 0x1000) {
      const ptr = Number(module._rpcs3_web_debug_guest_ptr(address + offset));
      if (ptr) bytes.set(heap.subarray(ptr, ptr + Math.min(0x1000, size - offset)), offset);
    }
    return { address, bytes };
  });
}

function readDescriptorEvents() {
  if (!descriptorTraceEnabled || !module?._rpcs3_web_spu_dispatch_profile_report) return undefined;
  return JSON.parse(module.ccall("rpcs3_web_spu_dispatch_profile_report", "string", [], [])).descriptorTimeline;
}

function sampleDescriptorHistory() {
  const events = readDescriptorEvents();
  if (!collectDescriptorHistory) return events;
  for (const event of events ?? []) {
    if (event.seq > descriptorHistoryFloor) descriptorHistory.set(event.seq, event);
  }
}

function descriptorHistorySnapshot() {
  const events = sampleDescriptorHistory();
  return collectDescriptorHistory ? [...descriptorHistory.values()] : events;
}

function recordLog(line) {
  const text = String(line);
  logs.push(text);
  if (persistentStrictAot && !strictAotFailure && text.startsWith("RPCS3 thread fatal error:")) {
    strictAotFailure = true;
    const descriptorLogs = descriptorTraceEnabled ? logs.slice(-1024).filter(line => {
      if (!line.includes("SPU watched EA history:") && !line.includes("PPU descriptor publish history:")) return false;
      return !collectDescriptorHistory || Number(/\bseq=(\d+)\b/.exec(line)?.[1]) > descriptorHistoryFloor;
    }) : undefined;
    let rpcs3Log;
    try {
      const raw = module?.FS?.readFile?.("/opfs/cache/rpcs3/RPCS3.log", { encoding: "utf8" });
      if (typeof raw === "string" && raw.length) {
        rpcs3Log = raw.slice(-4096);
        console.error("RPCS3 Web RPCS3.log tail:\n" + rpcs3Log.slice(-1500));
      }
    } catch {}
    scope.postMessage({ type: "runtime-fatal", detail: text, logs: logs.slice(-30), rpcs3Log, descriptorLogs,
      descriptorTimeline: collectDescriptorHistory ? [...descriptorHistory.values()] : undefined, spuDmaCapture: readSpuDmaCapture(),
      spuFallbackReport: spuFallbackHistogram && module?._rpcs3_web_spu_aot_fallback_report
        ? module.ccall("rpcs3_web_spu_aot_fallback_report", "string", ["number"], [48]) : undefined });
  }
  const marker = text.indexOf("RPCS3-DISPATCH/1 ");
  if (marker >= 0) {
    const protocolLine = text.slice(marker).split(/\r?\n/, 1)[0];
    dispatchLines.push(protocolLine);
    scope.postMessage({ type: "runtime-dispatch", line: protocolLine });
  }
  if (text.includes("RPCS3 Web") || text.includes("[trace -") || text.startsWith("RPCS3 fatal error:") || text.startsWith("RPCS3 thread fatal error:") || text.startsWith("Aborted") ||
      text.includes("(in file ") || text.includes("Verification failed") || text.includes("Range check failed") ||
      text.includes("RuntimeError") || text.startsWith("worker:") || text.startsWith("Pthread ")) {
    console.error(text);
    scope.postMessage({ type: "runtime-log", line: text });
  }
}

async function captureDispatch(expectedVerdict = "", timeoutMs = 30_000) {
  const deadline = performance.now() + timeoutMs;
  let terminal = "";
  let aotSnapshot;
  while (bootResult === 0 && performance.now() < deadline) {
    if (ppuDispatcher) {
      const snapshot = ppuDispatcher.runBatch(256);
      aotSnapshot = snapshot;
    }
    if (spuDispatcher) spuDispatcher.runBatch(256);
    await runHostTasks();
    if (!ppuDispatcher || aotSnapshot?.context) refreshDispatchLines();
    terminal = dispatchLines.findLast((line) => / (PASS|FAIL) /.test(line)) ?? "";
    if (terminal) break;
    if (ppuDispatcher && aotSnapshot?.context) await ppuDispatcher.taskYield();
    else if (ppuDispatcher) {
      await new Promise((resolve) => setTimeout(resolve, 0));
    }
    else await new Promise((resolve) => setTimeout(resolve, 1));
  }
  module.ccall("rpcs3_web_sync_logs", null, [], []);
  refreshDispatchLines();
  terminal ||= dispatchLines.findLast((line) => / (PASS|FAIL) /.test(line)) ?? "";
  // The SPU LLVM tier answers asynchronously; let its outstanding compiles land in the report
  if (spuLlvmPool) await spuLlvmPool.drain(15_000);
  const verdict = terminal.startsWith("RPCS3-DISPATCH/1 PASS ") ? terminal.split(" ").at(-1) : "";
  const ppuInstructions = Number(module.ccall("rpcs3_web_ppu_instruction_count", "bigint", [], []));
  const spuInstructions = Number(module.ccall("rpcs3_web_spu_instruction_count", "bigint", [], []));
  scope.postMessage({
    type: "runtime-result",
    ok: initialized === 1 && bootResult === 0 && Boolean(verdict) && (!expectedVerdict || verdict === expectedVerdict),
    initialized,
    bootResult,
    status: module.ccall("rpcs3_web_status", "number", [], []),
    fixtureBytes,
    dispatchLines,
    verdict,
    expectedVerdict,
    fiberContextHle: module._rpcs3_web_fiber_context_hle_enabled?.(),
    spursHleInitializations: module._rpcs3_web_spurs_hle_initializations?.(),
    spursHleFinalizations: module._rpcs3_web_spurs_hle_finalizations?.(),
    ppuInstructions,
    ppuLastPc: module.ccall("rpcs3_web_ppu_last_pc", "number", [], []) >>> 0,
    spuInstructions,
    spuLastPcs: Array.from({ length: 6 }, (_, index) =>
      module.ccall("rpcs3_web_spu_last_pc", "number", ["number"], [index]) >>> 0),
    spuLsBoundaryCount: Number(module.ccall("rpcs3_web_spu_ls_boundary_count", "bigint", [], [])),
    spuLsBoundaryLast: `0x${module.ccall("rpcs3_web_spu_ls_boundary_last", "bigint", [], []).toString(16).padStart(16, "0")}`,
    spuPageSplitDmaCount: Number(module.ccall("rpcs3_web_spu_page_split_dma_count", "bigint", [], [])),
    atomicNotifyReentry,
    sparseVmProbe,
    ppuAot: ppuDispatcher?.snapshot() ?? null,
    ppuAotTable: ppuAotTable
      ? { ...ppuAotTable, dispatches: Number(module.ccall("rpcs3_web_ppu_aot_dispatches", "number", [], [])), blocksUsed: Number(module.ccall("rpcs3_web_ppu_blocks_used", "number", [], [])) }
      : null,
    spuAotTable: spuAotStats(),
    spuAot: spuDispatcher?.snapshot() ?? null,
    spuAotAbi: Array.from({ length: 7 }, (_, field) =>
      module.ccall("rpcs3_web_spu_aot_abi", "number", ["number"], [field]) >>> 0),
    spuHotReport: JSON.parse(module.ccall("rpcs3_web_spu_hot_report", "string", [], [])),
    spuLlvm: spuLlvmPool ? spuLlvmPool.stats() : undefined,
    ppuJitReport: (ppuJit || autoRecomp) ? JSON.parse(module.ccall("rpcs3_web_ppu_jit_report", "string", [], [])) : undefined,
    ppuHleHooks: module._rpcs3_web_ppu_hle_hooks ? Number(module.ccall("rpcs3_web_ppu_hle_hooks", "bigint", [], [])) : 0,
    ppuDirectHleCalls: module._rpcs3_web_ppu_direct_hle_calls ? Number(module.ccall("rpcs3_web_ppu_direct_hle_calls", "bigint", [], [])) : undefined,
    ppuFirmwareHleCalls: module._rpcs3_web_ppu_firmware_hle_calls ? Number(module.ccall("rpcs3_web_ppu_firmware_hle_calls", "bigint", [], [])) : undefined,
    ppuAotDispatches: Number(module.ccall("rpcs3_web_ppu_aot_dispatches", "number", [], [])),
    ppuUnregisteredHleCalls: module._rpcs3_web_ppu_unregistered_hle_calls
      ? Number(module.ccall("rpcs3_web_ppu_unregistered_hle_calls", "bigint", [], [])) : undefined,
    elapsedMs: performance.now() - bootStartedAt,
    logs: logs.slice(-300),
    detail: terminal || `dispatch protocol did not finish within ${timeoutMs} ms`,
  });
}

// The guest addresses this run entered, as little-endian u32s. The page asks for these once the run
// has produced its frames, the way it asks for the recorded SPU misses, so a profile large enough to
// matter never rides along in a per-frame record.
function ppuUsedBase64() {
  const max = 1 << 19;
  const rawPointer = module._malloc(max * 4);
  const pointer = Number(rawPointer);
  try {
    const count = Math.min(module.ccall("rpcs3_web_ppu_used_blocks", "number", ["number", "number"], [pointer, max]) >>> 0, max);
    const bytes = new Uint8Array(module.HEAPU8.buffer, pointer, count * 4);
    let binary = "";
    for (let offset = 0; offset < bytes.length; offset += 0x8000) {
      binary += String.fromCharCode.apply(null, bytes.subarray(offset, offset + 0x8000));
    }
    recordLog(`PPU profile: ${count} entered blocks`);
    return btoa(binary);
  } finally {
    module._free(rawPointer);
  }
}

function detail(error) {
  if (error instanceof Error) return `${error.name}: ${error.message}\n${error.stack ?? ""}`;
  // Emscripten can reject a worker operation with an ErrorEvent rather than Error.
  // Preserve its underlying exception and source location instead of [object ErrorEvent].
  if (error && typeof error === "object" && (error.message || error.error)) {
    const cause = error.error && error.error !== error ? detail(error.error) : String(error.message || "worker error");
    return `${cause}${error.filename ? ` at ${error.filename}:${error.lineno ?? 0}:${error.colno ?? 0}` : ""}`;
  }
  return String(error);
}

function refreshDispatchLines() {
  for (const path of ["/opfs/cache/rpcs3/TTY.log", "/opfs/rpcs3/TTY.log"]) {
    try {
      const text = module.FS.readFile(path, { encoding: "utf8" });
      const lines = text.split(/\r?\n/).filter((line) => line.startsWith("RPCS3-DISPATCH/1 "));
      if (lines.length >= dispatchLines.length) dispatchLines = lines;
    } catch {}
  }
}

function vmRangeLocks() {
  const read = (name, args = [], values = []) =>
    BigInt.asUintN(64, module.ccall(name, "bigint", args, values));
  const allocated = read("rpcs3_web_vm_range_lock_bits", ["number"], [0]);
  const exclusive = read("rpcs3_web_vm_range_lock_bits", ["number"], [1]);
  const active = [];
  const relevant = allocated | exclusive;
  for (let index = 0; index < 64; index += 1) {
    if ((relevant & (1n << BigInt(index))) === 0n) continue;
    const value = read("rpcs3_web_vm_range_lock", ["number"], [index]);
    active.push({ index, value: `0x${value.toString(16).padStart(16, "0")}` });
  }
  return {
    allocated: `0x${allocated.toString(16).padStart(16, "0")}`,
    exclusive: `0x${exclusive.toString(16).padStart(16, "0")}`,
    active,
  };
}

function vmPpuLocks() {
  const count = module.ccall("rpcs3_web_vm_ppu_lock_count", "number", [], []) >>> 0;
  return Array.from({ length: count }, (_, index) => ({
    index,
    id: module.ccall("rpcs3_web_vm_ppu_lock_id", "number", ["number"], [index]) >>> 0,
    state: module.ccall("rpcs3_web_vm_ppu_lock_state", "number", ["number"], [index]) >>> 0,
  })).filter(({ id }) => id !== 0);
}

// Working-set telemetry. These are the numbers that decide the Mobile Safari
// worker pool, stack size, and initial memory; they are recorded, never used
// as a correctness oracle.
// The two malloc figures come from mallinfo(), which walks every chunk of the arena: on a heap that
// has grown to a gigabyte one call costs tens of milliseconds on the thread the runtime's own event
// loop runs on. They are asked for where a run ends, not on every progress tick and every captured
// frame.
function workingSet({ arena = false } = {}) {
  if (!module) return undefined;
  const u64 = (name) => Number(module.ccall(name, "bigint", [], []));
  const u32 = (name) => module.ccall(name, "number", [], []) >>> 0;
  const pthreads = module.PThread?.pthreads ? Object.keys(module.PThread.pthreads).length : 0;
  const poolIdle = module.PThread?.unusedWorkers?.length ?? 0;
  return {
    heapBytes: module.HEAPU8?.byteLength ?? 0,
    mallocBytes: arena ? u64("rpcs3_web_malloc_bytes") : undefined,
    mallocArenaBytes: arena ? u64("rpcs3_web_malloc_arena_bytes") : undefined,
    vmMappedPages: u32("rpcs3_web_vm_mapped_pages"),
    vmBackingBytes: u64("rpcs3_web_vm_backing_bytes"),
    liveThreads: u32("rpcs3_web_live_thread_count"),
    peakThreads: u32("rpcs3_web_peak_thread_count"),
    startedThreads: u32("rpcs3_web_started_thread_count"),
    stackMaxUsedBytes: u64("rpcs3_web_stack_max_used"),
    poolIdle,
    poolBusy: pthreads,
    poolTotal: poolIdle + pthreads,
    queuedPacketBytes: u64("rpcs3_webgpu_queued_bytes"),
    peakQueuedPacketBytes: u64("rpcs3_webgpu_peak_queued_bytes"),
    droppedPackets: u64("rpcs3_webgpu_dropped_packets"),
    flipCounter: u32("rpcs3_webgpu_frame_counter"),
  };
}

function stackReport() {
  if (!module) return [];
  return module.ccall("rpcs3_web_stack_report", "string", [], [])
    .split("\n")
    .filter(Boolean)
    .map((line) => {
      const [name, used, size] = line.split("\t");
      return { name, usedBytes: Number(used), stackBytes: Number(size) };
    })
    .sort((a, b) => b.usedBytes - a.usedBytes);
}

// RPCS3 queues work for its main thread; this worker is that thread. On a suspending core that
// queue carries file access, which suspends, so draining it returns a promise the caller awaits.
// Serialize concurrent callers so two JSPI exports never share the main thread's C stack.
let hostTaskPromise = null;
let shuttingDown = false;

function runHostTasks() {
  if (!module) return 0;
  if (hostTaskPromise) return hostTaskPromise;
  const result = module.ccall("rpcs3_web_run_host_tasks", "number", [], []);
  if (result && typeof result.then === "function") {
    hostTaskPromise = result.finally(() => { hostTaskPromise = null; });
    return hostTaskPromise;
  }
  return result;
}

let progressInFlight = false;

async function progress(includeThreads = false, includeDescriptorHistory = false) {
  if (!module || progressInFlight) return;
  progressInFlight = true;
  try {
    await runHostTasks();
  } catch {
    progressInFlight = false;
    return;
  }
  scope.postMessage({
    type: includeDescriptorHistory ? "runtime-stall-snapshot" : "runtime-progress",
    frameTimings: frameTimings(),
    descriptorTimeline: includeDescriptorHistory ? descriptorHistorySnapshot() : undefined,
    bootResult,
    heapBytes: module.HEAPU8?.byteLength ?? 0,
    workingSet: workingSet(),
    stackReport: includeThreads ? stackReport() : undefined,
    ppuInstructions: Number(module.ccall("rpcs3_web_ppu_instruction_count", "bigint", [], [])),
    ppuAotTable: ppuAotTable
      ? { ...ppuAotTable, dispatches: Number(module.ccall("rpcs3_web_ppu_aot_dispatches", "number", [], [])), blocksUsed: Number(module.ccall("rpcs3_web_ppu_blocks_used", "number", [], [])) }
      : null,
    spuAotTable: spuAotStats(),
    ppuLastPc: module.ccall("rpcs3_web_ppu_last_pc", "number", [], []) >>> 0,
    ppuLastFunction: module.ccall("rpcs3_web_ppu_last_function", "string", [], []),
    ppuAotEntryReady: module.ccall("rpcs3_web_ppu_aot_entry_ready", "number", [], []),
    ppuAotDispatches: Number(module.ccall("rpcs3_web_ppu_aot_dispatches", "number", [], [])),
    ppuHleHooks: module._rpcs3_web_ppu_hle_hooks ? Number(module.ccall("rpcs3_web_ppu_hle_hooks", "bigint", [], [])) : 0,
    ppuDirectHleCalls: module._rpcs3_web_ppu_direct_hle_calls ? Number(module.ccall("rpcs3_web_ppu_direct_hle_calls", "bigint", [], [])) : undefined,
    ppuFirmwareHleCalls: module._rpcs3_web_ppu_firmware_hle_calls ? Number(module.ccall("rpcs3_web_ppu_firmware_hle_calls", "bigint", [], [])) : undefined,
    ppuJitReport: (ppuJit || autoRecomp) ? JSON.parse(module.ccall("rpcs3_web_ppu_jit_report", "string", [], [])) : undefined,
    spuLlvm: spuLlvmPool ? spuLlvmPool.stats() : undefined,
    spuInstructions: Number(module.ccall("rpcs3_web_spu_instruction_count", "bigint", [], [])),
    spuLastPcs: Array.from({ length: 6 }, (_, index) =>
      module.ccall("rpcs3_web_spu_last_pc", "number", ["number"], [index]) >>> 0),
    spuLsBoundaryCount: Number(module.ccall("rpcs3_web_spu_ls_boundary_count", "bigint", [], [])),
    spuLsBoundaryLast: `0x${module.ccall("rpcs3_web_spu_ls_boundary_last", "bigint", [], []).toString(16).padStart(16, "0")}`,
    spuPageSplitDmaCount: Number(module.ccall("rpcs3_web_spu_page_split_dma_count", "bigint", [], [])),
    vmRangeLocks: includeThreads ? vmRangeLocks() : undefined,
    vmPpuLocks: includeThreads ? vmPpuLocks() : undefined,
    tracePc,
    clockScale,
    traceHits: module.ccall("rpcs3_web_trace_hits", "number", [], []) >>> 0,
    threads: includeThreads ? module.ccall("rpcs3_web_thread_snapshot", "string", [], []) : "",
    logs: diagnostics ? logs.slice(-200) : undefined,
    elapsedMs: bootStartedAt ? performance.now() - bootStartedAt : 0,
  });
  progressInFlight = false;
}

scope.addEventListener("error", (event) => {
  scope.postMessage({
    type: "runtime-fatal",
    detail: detail(event.error ?? `${event.message} at ${event.filename}:${event.lineno}:${event.colno}`),
    logs: logs.slice(-200),
  });
});

scope.addEventListener("unhandledrejection", (event) => {
  scope.postMessage({ type: "runtime-fatal", detail: detail(event.reason), logs: logs.slice(-200) });
});

function debugRead32(address) {
  return module.ccall("rpcs3_web_debug_read32", "number", ["number"], [address]) >>> 0;
}

function applyPadState(next = {}) {
  padState = {
    digital1: Number(next.digital1 ?? padState.digital1) >>> 0,
    digital2: Number(next.digital2 ?? padState.digital2) >>> 0,
    leftX: Math.max(0, Math.min(255, Number(next.leftX ?? padState.leftX))) >>> 0,
    leftY: Math.max(0, Math.min(255, Number(next.leftY ?? padState.leftY))) >>> 0,
    rightX: Math.max(0, Math.min(255, Number(next.rightX ?? padState.rightX))) >>> 0,
    rightY: Math.max(0, Math.min(255, Number(next.rightY ?? padState.rightY))) >>> 0,
  };
  module?.ccall("rpcs3_web_set_pad", null,
    ["number", "number", "number", "number", "number", "number"],
    [padState.digital1, padState.digital2, padState.leftX, padState.leftY, padState.rightX, padState.rightY]);
}

function autoAdvanceEntries(delaySec, untilFrame = 1_500, intervalFrames = 60) {
  if (!(delaySec > 0)) return [];
  const entries = [];
  const delayFrames = Math.max(1, Math.round(delaySec * 60));
  const interval = Math.max(16, intervalFrames);
  for (let frame = delayFrames, presses = 0; frame < untilFrame && presses < 500; frame += interval, presses += 1) {
    const cross = (presses & 1) !== 0;
    entries.push({ frame, digital1: cross ? 0 : 0x08, digital2: cross ? 0x40 : 0, leftX: 128, leftY: 128, rightX: 128, rightY: 128 });
    entries.push({ frame: frame + 15, digital1: 0, digital2: 0, leftX: 128, leftY: 128, rightX: 128, rightY: 128 });
  }
  return entries;
}

function appendScheduledInput(entries) {
  const ordered = [...(Array.isArray(entries) ? entries : [])].sort((a, b) => a.frame - b.frame);
  for (const entry of ordered) {
    const frame = Number(entry.frame) >>> 0;
    if (frame < scheduledInputLastFrame) continue;
    module.ccall("rpcs3_web_pad_schedule_add", null, ["number", "number", "number", "number", "number", "number", "number"], [
      frame, Number(entry.digital1 ?? 0) >>> 0, Number(entry.digital2 ?? 0) >>> 0,
      Number(entry.leftX ?? 128) >>> 0, Number(entry.leftY ?? 128) >>> 0, Number(entry.rightX ?? 128) >>> 0, Number(entry.rightY ?? 128) >>> 0,
    ]);
    scheduledInputLastFrame = frame;
  }
}

function pendingFlips() {
  return (module.ccall("rpcs3_webgpu_frame_counter", "number", [], []) >>> 0) - consumedFlips;
}

// Sleep until RPCS3's RSX thread has pushed another flip (it notifies the
// frame counter word), or until the timeout. This worker is the module main
// thread that Emscripten proxies pthread creation through, so it must never
// block in Atomics.wait; waitAsync yields to the event loop instead.
async function waitForFlip(timeoutMs) {
  const expected = consumedFlips;
  if (frameCounterAddress && typeof Atomics.waitAsync === "function") {
    const heap = new Int32Array(module.HEAPU8.buffer);
    const result = Atomics.waitAsync(heap, frameCounterAddress >>> 2, expected, Math.max(1, timeoutMs));
    if (result.async) await result.value;
    return;
  }
  await new Promise((resolve) => setTimeout(resolve, 1));
}

// untilDraw: keep consuming whole frames inside the worker, without a page
// round trip, until one contains a draw packet (or the deadline passes).
// Skipped frames are counted; nothing is transferred for them, so a title
// that flips empty frames for seconds cannot back the host queue up.
// Recorded SPU AOT misses (SPU cache format) for the native compile pass
function spuMissBase64() {
  const size = Number(module.ccall("rpcs3_web_spu_miss_size", "number", [], [])) >>> 0;
  const pointer = Number(module.ccall("rpcs3_web_spu_miss_data", "number", [], []));
  if (!size || !pointer) return "";
  const bytes = module.HEAPU8.subarray(pointer, pointer + size);
  const chunks = [];
  for (let i = 0; i < bytes.length; i += 0x8000) chunks.push(String.fromCharCode.apply(null, bytes.subarray(i, i + 0x8000)));
  return btoa(chunks.join(""));
}

async function captureFrame(type, discardPackets = false, untilDraw = false) {
  let status = module.ccall("rpcs3_web_status", "number", [], []);
  let packetCount = 0;
  let drawPacketCount = 0;
  let flipPacketCount = 0;
  let directStats;
  const packetSummaries = [];
  const packets = [];
  const captureStartedAt = performance.now();
  let packetDeadline = captureStartedAt + packetTimeoutMs;
  // Interactive presentation only wants the newest complete frame. Skip
  // older complete frames that queued while the page was busy; they are
  // counted separately from host queue drops.
  if (presentLatestOnly) {
    let stale = pendingFlips() - 1;
    while (stale > 0) {
      const kind = discardFrontPacket(module, carriedSurfaceOps);
      if (!kind) break;
      if (kind === PacketKind.flip) {
        consumedFlips += 1;
        presentedSkips += 1;
        stale -= 1;
      }
    }
  }
  let skippedFrames = 0;
  // Capture exactly one coherent RSX frame. Stopping at the first draw can
  // omit overlays, while draining past a flip would blend independent frames.
  for (;;) {
  while (!shuttingDown && bootResult === 0 && flipPacketCount === 0 && status !== 0 && performance.now() < packetDeadline) {
    if (directGpu) {
      // Direct backend: frames are presented by the RSX thread itself; a frame is complete when
      // the host frame counter advanced (no packets to drain)
      const pending = pendingFlips();
      if (pending > 0) {
        consumedFlips += pending;
        presentedSkips += pending - 1;
        flipPacketCount = 1;
        directStats = JSON.parse(module.ccall("rpcs3_web_direct_stats", "string", [], []));
        const draws = directStats.draws ?? consumedDirectDraws;
        drawPacketCount = draws - consumedDirectDraws;
        consumedDirectDraws = draws;
        break;
      }
    }
    if (discardPackets) {
      let kind;
      while ((kind = discardFrontPacket(module, carriedSurfaceOps))) {
        packetCount += 1;
        drawPacketCount += kind === PacketKind.draw ? 1 : 0;
        flipPacketCount += kind === PacketKind.flip ? 1 : 0;
        if (kind === PacketKind.flip) { consumedFlips += 1; break; }
      }
    }
    let packet;
    while (!discardPackets && (packet = copyFrontPacket(module))) {
      packetCount += 1;
      drawPacketCount += packet.kind === PacketKind.draw ? 1 : 0;
      flipPacketCount += packet.kind === PacketKind.flip ? 1 : 0;
      if (diagnostics) packetSummaries.push(packetSummary(packet));
      packets.push(packet);
      if (packet.kind === PacketKind.flip) { consumedFlips += 1; break; }
    }
    if (flipPacketCount !== 0) break;
    // Wait for the RSX thread's flip notification (bounded so pad messages
    // and status changes are still observed). This is not guest pacing.
    await waitForFlip(Math.min(250, packetDeadline - performance.now()));
    await runHostTasks();
    const recompProgress = spuLlvmPool?.stats()?.recomp;
    if (recompProgress && recompProgress.modulesCompiled + recompProgress.modulesFailed < recompProgress.modulesRequested) {
      packetDeadline = Math.max(packetDeadline, performance.now() + packetTimeoutMs);
    }
    status = module.ccall("rpcs3_web_status", "number", [], []);
  }
  if (untilDraw && flipPacketCount === 1 && drawPacketCount === 0 && bootResult === 0 && status !== 0 && performance.now() < packetDeadline) {
    // Empty frame: drop it and capture the next one.
    skippedFrames += 1;
    packets.length = 0;
    packetSummaries.length = 0;
    packetCount = 0;
    flipPacketCount = 0;
    continue;
  }
  break;
  }
  frameSequence += 1;
  const captureMs = performance.now() - captureStartedAt;
  const packetBuffers = packets.map((packet) => packet.bytes.buffer);
  const debugWords = Object.fromEntries(debugAddresses.map((address) => [
    `0x${(address >>> 0).toString(16)}`,
    debugRead32(address >>> 0),
  ]));
  const textureWords = diagnostics ? Object.fromEntries(packets.flatMap((packet) => packet.textures.flatMap((texture) =>
    [0, 4, 0x100, Math.max(0, texture.dataSize - 4)].map((offset) => {
      const address = (texture.address + offset) >>> 0;
      return [`0x${address.toString(16)}`, debugRead32(address)];
    })))) : undefined;
  const drawRequired = untilDraw;
  const frameOk = initialized === 1 && bootResult === 0 && flipPacketCount === 1 && (!drawRequired || drawPacketCount > 0);
  const emuFlipId = module.ccall("rpcs3_webgpu_frame_counter", "number", [], []) >>> 0;
  if (pendingDescriptorWatch && emuFlipId >= pendingDescriptorWatch.startFlip) {
    pendingDescriptorWatch.arm();
    pendingDescriptorWatch = undefined;
    descriptorWatchActualFlip = emuFlipId;
  }
  if (collectDescriptorHistory && !pendingDescriptorWatch) sampleDescriptorHistory();
  if (watchStartFlip && emuFlipId >= watchStartFlip) {
    if (watchCaptureLive) module._rpcs3_web_set_spu_dma_capture?.(0xffffffff, 1);
    if (watchCaptureLsWriteOpcode !== undefined) module._rpcs3_web_set_spu_dma_capture?.(watchCaptureLsWriteOpcode, 5);
    if (watchCaptureCallOpcode !== undefined) module._rpcs3_web_set_spu_dma_capture?.(watchCaptureCallOpcode, captureSpuCallMode);
    module.ccall("rpcs3_web_set_watch_address", null, ["number"], [watchAddress]);
    setSpuDmaWatch(true);
    watchStartFlip = 0;
  }
  if (spuProfileStartFlip !== undefined && spuProfileActualFlip === undefined && emuFlipId >= spuProfileStartFlip) {
    startSpuProfile();
    spuProfileActualFlip = emuFlipId;
  }
  const ppuInstructions = Number(module.ccall("rpcs3_web_ppu_instruction_count", "bigint", [], []));
  const spuInstructions = Number(module.ccall("rpcs3_web_spu_instruction_count", "bigint", [], []));
  const spuHotReport = JSON.parse(module.ccall("rpcs3_web_spu_hot_report", "string", [], []));
  const spuLlvm = spuLlvmPool?.stats();
  if (persistentStrictAot) {
    const recomp = spuLlvm?.recomp;
    const modulesCompiled = recomp?.modulesCompiled ?? 0;
    const shardsCompiled = recomp?.shardsCompiled ?? 0;
    const spuCompiled = spuHotReport.compiled ?? 0;
    const spuLlvmEnabled = (spuHotReport?.llvm?.enabled ?? 0) > 0;
    const allowSpuFallback = spuLlvmEnabled || spuInterpFallback;
    if (ppuInstructions || (!allowSpuFallback && (spuInstructions || spuCompiled)) || modulesCompiled || shardsCompiled) {
      throw new Error(`Strict AOT executed outside the prebuilt bundle (PPU interpreted=${ppuInstructions}, SPU interpreted=${spuInstructions}, runtime modules=${modulesCompiled}, runtime shards=${shardsCompiled}, runtime SPU blocks=${spuCompiled})`);
    }
  }
  let failRpcs3Log;
  if (!frameOk) {
    try {
      module?.ccall("rpcs3_web_sync_logs", null, [], []);
      const fullLog = module.FS.readFile("/opfs/cache/rpcs3/RPCS3.log", { encoding: "utf8" });
      // The log file persists across runs in OPFS; keep only this run's decisive
      // lines (errors, boot, thread and stop events) instead of the shutdown tail.
      const decisive = fullLog.split(/\r?\n/).filter((line) =>
        /·[EF] |BootGame|Stopping emulator|fatal|Failed|failed|invalid|Invalid|PPU|SPU|EBOOT|ELF|SPRX|Thread|RSX|SYS:/.test(line));
      failRpcs3Log = decisive.slice(-160).join("\n").slice(-16000);
    } catch {}
  }
  scope.postMessage({
    type,
    directGpu,
    dispatchProfile: benchmark ? JSON.parse(module.ccall("rpcs3_web_spu_dispatch_profile_report", "string", [], [])) : undefined,
    directStats,
    carriedSurfaceOps: packets.length ? carriedSurfaceOps.splice(0) : undefined,
    ok: frameOk,
    rpcs3Log: failRpcs3Log,
    initialized,
    storageState: module.ccall("rpcs3_web_storage_state", "number", [], []),
    bootResult,
    status,
    frameSequence,
    packetCount,
    emuFlipId,
    hostTimeMs: performance.timeOrigin + performance.now(),
    drawPacketCount,
    flipPacketCount,
    ppuUnregisteredHleCalls: module._rpcs3_web_ppu_unregistered_hle_calls
      ? Number(module.ccall("rpcs3_web_ppu_unregistered_hle_calls", "bigint", [], [])) : undefined,
    packetSummaries,
    packetBuffers,
    debugWords,
    textureWords,
    droppedPackets: Number(module.ccall("rpcs3_webgpu_dropped_packets", "bigint", [], [])),
    presentedSkips,
    skippedFrames,
    padScheduleApplied: module.ccall("rpcs3_web_pad_schedule_applied", "number", [], []) >>> 0,
    descriptorWatchActualFlip,
    captureMs,
    workingSet: workingSet(),
    liveThreadNames: diagnostics ? module.ccall("rpcs3_web_live_thread_names", "string", [], []).split("\n").filter(Boolean) : undefined,
    threads: diagnostics ? module.ccall("rpcs3_web_thread_snapshot", "string", [], []) : "",
    spuFallbackReport: spuFallbackHistogram ? module.ccall("rpcs3_web_spu_aot_fallback_report", "string", ["number"], [48]) : undefined,
    spuHot: module.rpcs3SpuHotStats ? module.rpcs3SpuHotStats() : undefined,
    spuHotReport,
    spuLlvm,
    ppuJitReport: (ppuJit || autoRecomp) ? JSON.parse(module.ccall("rpcs3_web_ppu_jit_report", "string", [], [])) : undefined,
    ppuHot: (ppuJit || autoRecomp) && module.rpcs3PpuHotStats ? module.rpcs3PpuHotStats() : undefined,
    ppuHleHooks: module._rpcs3_web_ppu_hle_hooks ? Number(module.ccall("rpcs3_web_ppu_hle_hooks", "bigint", [], [])) : 0,
    ppuDirectHleCalls: module._rpcs3_web_ppu_direct_hle_calls ? Number(module.ccall("rpcs3_web_ppu_direct_hle_calls", "bigint", [], [])) : undefined,
    ppuFirmwareHleCalls: module._rpcs3_web_ppu_firmware_hle_calls ? Number(module.ccall("rpcs3_web_ppu_firmware_hle_calls", "bigint", [], [])) : undefined,
    ppuAotDispatches: Number(module.ccall("rpcs3_web_ppu_aot_dispatches", "number", [], [])),
    spursTasksetHleCreations: module._rpcs3_web_spurs_taskset_hle_creations?.(0),
    spursTasksetAttributeHleCreations: module._rpcs3_web_spurs_taskset_hle_creations?.(1),
    spursJobChainHleCreations: module._rpcs3_web_spurs_job_chain_hle_creations?.(),
    spursHandlerHleEntries: module._rpcs3_web_spurs_handler_hle_entries?.(),
    fiberContextHle: module._rpcs3_web_fiber_context_hle_enabled?.(),
    spursHleInitializations: module._rpcs3_web_spurs_hle_initializations?.(),
    spursHleFinalizations: module._rpcs3_web_spurs_hle_finalizations?.(),
    spuMissCount: spuFallbackHistogram ? module.ccall("rpcs3_web_spu_miss_count", "number", [], []) >>> 0 : 0,
    stackReport: diagnostics ? stackReport() : undefined,
    ppuInstructions,
    ppuAotTable: ppuAotTable
      ? { ...ppuAotTable, dispatches: Number(module.ccall("rpcs3_web_ppu_aot_dispatches", "number", [], [])), blocksUsed: Number(module.ccall("rpcs3_web_ppu_blocks_used", "number", [], [])) }
      : null,
    spuAotTable: spuAotStats(),
    ppuLastPc: module.ccall("rpcs3_web_ppu_last_pc", "number", [], []) >>> 0,
    ppuLastFunction: module.ccall("rpcs3_web_ppu_last_function", "string", [], []),
    spuInstructions,
    spuLastPcs: Array.from({ length: 6 }, (_, index) =>
      module.ccall("rpcs3_web_spu_last_pc", "number", ["number"], [index]) >>> 0),
    spuLsBoundaryCount: Number(module.ccall("rpcs3_web_spu_ls_boundary_count", "bigint", [], [])),
    spuLsBoundaryLast: `0x${module.ccall("rpcs3_web_spu_ls_boundary_last", "bigint", [], []).toString(16).padStart(16, "0")}`,
    spuPageSplitDmaCount: Number(module.ccall("rpcs3_web_spu_page_split_dma_count", "bigint", [], [])),
    tracePc,
    traceHits: module.ccall("rpcs3_web_trace_hits", "number", [], []) >>> 0,
    atomicNotifyReentry,
    sparseVmProbe,
    entryOpd: [0x40250, 0x40254].map((address) => debugRead32(address)),
    entryCodeWord: debugRead32(0x1022c),
    elapsedMs: performance.now() - bootStartedAt,
    moduleCreateMs,
    fixtureBytes,
    logs: diagnostics || frameSequence <= 1 ? logs.slice(-200) : undefined,
    detail: flipPacketCount === 0 && performance.now() >= packetDeadline
      ? `No RSX flip after ${Math.round(captureMs)} ms at guest flip ${consumedFlips} (boot=${bootResult}, status=${status})`
      : drawRequired && drawPacketCount === 0
      ? `No frame with RSX draws arrived before the capture deadline (skipped ${skippedFrames} empty frames)`
      : `Emu.Init=${initialized}; System::BootGame=${bootResult}; frame=${frameSequence}`,
  }, packetBuffers);
}

scope.addEventListener("message", async (event) => {
  if (event.data?.type === "spu-chain-edges") {
    try {
      const beginFrame = module.ccall("rpcs3_webgpu_frame_counter", "number", [], []) >>> 0;
      const report = JSON.parse(module.ccall("rpcs3_web_spu_chain_edge_report", "string", [], []));
      const endFrame = module.ccall("rpcs3_webgpu_frame_counter", "number", [], []) >>> 0;
      scope.postMessage({ type: "spu-chain-edges", beginFrame, endFrame, report });
    } catch (error) {
      scope.postMessage({ type: "spu-chain-edges", error: String(error?.stack ?? error) });
    }
    return;
  }
  if (event.data?.type === "snapshot" || event.data?.type === "stall-snapshot") {
    module?.ccall("rpcs3_web_sync_logs", null, [], []);
    progress(true, event.data.type === "stall-snapshot");
    return;
  }
  if (event.data?.type === "pad") {
    applyPadState(event.data.state);
    if (recordInputs && module) {
      // Frame-indexed record: the state takes effect after this guest flip count (backend-agnostic).
      const frame = module._rpcs3_web_pad_schedule_frame
        ? (module.ccall("rpcs3_web_pad_schedule_frame", "number", [], []) >>> 0)
        : (module.ccall("rpcs3_webgpu_frame_counter", "number", [], []) >>> 0);
      inputTrace.push({ frame, ...padState });
    }
    return;
  }
  if (event.data?.type === "schedule-input") {
    if (inputScheduleReady) {
      appendScheduledInput(event.data.entries);
    } else {
      pendingScheduledInput.push(...(Array.isArray(event.data.entries) ? event.data.entries : []));
    }
    return;
  }
  if (event.data?.type === "export-input-trace") {
    scope.postMessage({
      type: "input-trace",
      schema: 1,
      entries: inputTrace.slice(),
      flipCounter: module
        ? (module._rpcs3_web_pad_schedule_frame
          ? (module.ccall("rpcs3_web_pad_schedule_frame", "number", [], []) >>> 0)
          : (module.ccall("rpcs3_webgpu_frame_counter", "number", [], []) >>> 0))
        : 0,
      applied: module ? module.ccall("rpcs3_web_pad_schedule_applied", "number", [], []) >>> 0 : 0,
    });
    return;
  }
  if (event.data?.type === "spu-wasm-selftest") {
    // SPU wasm recompiler self-test over an SPU cache image (base64)
    let report = "";
    try {
      const bytes = Uint8Array.from(atob(String(event.data.base64 || "")), (c) => c.charCodeAt(0));
      const rawPointer = module._malloc(bytes.length + 16);
      const pointer = Number(rawPointer);
      module.HEAPU8.set(bytes, pointer);
      report = module.ccall("rpcs3_web_spu_wasm_selftest", "string", ["number", "number"], [pointer, bytes.length]);
      module._free(rawPointer);
    } catch (error) {
      report = JSON.stringify({ error: String(error && error.message ? error.message : error) });
    }
    scope.postMessage({ type: "spu-wasm-selftest", report });
    return;
  }

  if (event.data?.type === "ppu-profile") {
    // The guest addresses this run entered, for building a bundle of only the blocks a run reaches
    scope.postMessage({ type: "ppu-profile", base64: module ? ppuUsedBase64() : "" });
    return;
  }
  if (event.data?.type === "spu-dispatch-profile") {
    const report = spuProfileActualFlip !== undefined && module
      ? { startFlip: spuProfileActualFlip, reservationTraceUs: spuReservationTraceUs,
        ...JSON.parse(module.ccall("rpcs3_web_spu_dispatch_profile_report", "string", [], [])) }
      : undefined;
    scope.postMessage({ type: "spu-dispatch-profile", report });
    return;
  }

  if (event.data?.type === "spu-misses") {
    // Recorded SPU AOT misses (SPU cache format) for the native compile pass
    scope.postMessage({ type: "spu-misses", base64: spuFallbackHistogram && module ? spuMissBase64() : "" });
    return;
  }

  if (event.data?.type === "shutdown") {
    shuttingDown = true;
    try {
      clearInterval(progressTimer);
      if (hostTaskPromise) {
        try { await hostTaskPromise; } catch {}
      }
      const stopStartedAt = performance.now();
      const spuDmaCapture = readSpuDmaCapture();
      const guestFaultDump = spuDmaCapture ? readGuestFaultDump() : undefined;
      const mlaaCaptureAddress = Number(module?._rpcs3_web_mlaa_capture_address?.() ?? 0);
      const mlaaFramebufferCapture = mlaaCaptureAddress
        ? module.HEAPU8.slice(mlaaCaptureAddress, mlaaCaptureAddress + 2 * 1280 * 720 * 4) : undefined;
      const mlaaFramebufferGuestAddress = mlaaCaptureAddress ? module._rpcs3_web_mlaa_capture_guest_address?.() >>> 0 : undefined;
      const mlaaComparison = mlaaCaptureAddress && module._rpcs3_web_mlaa_capture_comparison
        ? module.ccall("rpcs3_web_mlaa_capture_comparison", "string", [], []) : "";
      const saveState = event.data.saveState === true;
      const stopTimeoutMs = saveState ? 60_000 : 5_000;
      await module?.ccall(saveState ? "rpcs3_web_save_state" : "rpcs3_web_stop", null, [], []);
      // Emu.Kill is asynchronous. Wait (without blocking this event-loop
      // thread) for RPCS3's threads to exit cooperatively: they record their
      // stack high-water marks on the way out, and a clean exit is what lets
      // the browser release the workers and the shared heap.
      let stoppedCleanly = false;
      while (module && performance.now() - stopStartedAt < stopTimeoutMs) {
        await runHostTasks();
        if (module.ccall("rpcs3_web_is_stopped", "number", [], []) === 1
          && (module.ccall("rpcs3_web_live_thread_count", "number", [], []) >>> 0) === 0) {
          stoppedCleanly = true;
          break;
        }
        await new Promise((resolve) => setTimeout(resolve, 10));
      }
      spuLlvmPool?.stop();
      spuLlvmPool = null;
      ppuDispatcher?.release();
      ppuDispatcher = undefined;
      spuDispatcher?.release();
      spuDispatcher = undefined;
      let savestatePath;
      let savestateBytes = 0;
      if (saveState && module && module._rpcs3_web_last_savestate_path) {
        savestatePath = module.ccall("rpcs3_web_last_savestate_path", "string", [], []);
        if (savestatePath && typeof event.data.saveStatePath === "string" && event.data.saveStatePath && savestatePath !== event.data.saveStatePath) {
          try {
            if (module._rpcs3_web_move_savestate) {
              const movedBytes = (await Promise.resolve(module.ccall(
                "rpcs3_web_move_savestate",
                "number",
                ["string"],
                [event.data.saveStatePath],
              ))) >>> 0;
              if (movedBytes > 0) {
                savestatePath = event.data.saveStatePath;
                savestateBytes = movedBytes;
              } else {
                recordLog(`savestate move from ${savestatePath} to ${event.data.saveStatePath} returned 0 bytes`);
              }
            } else {
              const bytes = module.FS.readFile(savestatePath);
              try { module.FS.unlink(event.data.saveStatePath); } catch {}
              module.FS.writeFile(event.data.saveStatePath, bytes);
              savestatePath = event.data.saveStatePath;
            }
          } catch (copyErr) {
            recordLog(`savestate copy to ${event.data.saveStatePath} failed: ${String(copyErr)}`);
          }
        }
        if (!savestateBytes && savestatePath) {
          try {
            if (module._rpcs3_web_savestate_size) {
              savestateBytes = (await Promise.resolve(module.ccall(
                "rpcs3_web_savestate_size",
                "number",
                ["string"],
                [savestatePath],
              ))) >>> 0;
            } else {
              savestateBytes = Number(module.FS.stat(savestatePath).size) || 0;
            }
          } catch {}
        }
      }
      const shutdownStackReport = stackReport();
      const shutdownWorkingSet = workingSet({ arena: true });
      const shutdownTimings = stoppedCleanly && module ? frameTimings() : undefined;
      const descriptorTimeline = descriptorHistorySnapshot();
      const stateProbe = stateProbeEnabled && module
        ? JSON.parse(module.ccall("rpcs3_web_state_probe_report", "string", [], [])) : undefined;
      const stoppedGuestFlip = stoppedCleanly && savestateBytes > 0
        ? module?._rpcs3_web_pad_schedule_frame?.() >>> 0 : 0;
      const padDelivery = padDeliveryTraceEnabled && module
        ? JSON.parse(module.ccall("rpcs3_web_pad_delivery_report", "string", [], [])) : undefined;
      const liveThreadNames = module ? module.ccall("rpcs3_web_live_thread_names", "string", [], []).split("\n").filter(Boolean) : [];
      const keepRuntime = event.data.keepRuntime === true && stoppedCleanly;
      if (!keepRuntime) module?.PThread?.terminateAllThreads();
      scope.postMessage({
        type: "runtime-shutdown",
        ok: true,
        kept: keepRuntime,
        stoppedCleanly,
        savestatePath,
        savestateBytes,
        savestateFlip: stoppedGuestFlip || undefined,
        padDelivery,
        spuDmaCapture,
        guestFaultDump,
        descriptorTimeline,
        stateProbe,
        mlaaFramebufferCapture,
        mlaaFramebufferGuestAddress,
        mlaaVerification: mlaaComparison ? JSON.parse(mlaaComparison) : undefined,
        stopMs: performance.now() - stopStartedAt,
        stackReport: shutdownStackReport,
        workingSet: shutdownWorkingSet,
        frameTimings: shutdownTimings,
        liveThreadNames,
        logs: logs.slice(-50),
      });
    } catch (error) {
      scope.postMessage({ type: "runtime-shutdown", ok: false, detail: detail(error) });
    }
    if (!(event.data.keepRuntime === true)) scope.close();
    return;
  }
  if (event.data?.type === "texture-forget") {
    if (module) {
      for (const key of event.data.textures ?? []) {
        module.ccall("rpcs3_webgpu_texture_forget", null, Array(12).fill("number"), key);
      }
    }
    return;
  }
  if (event.data?.type === "next-frame") {
    if (!module) {
      scope.postMessage({ type: "runtime-frame", ok: false, detail: "RPCS3 runtime is not booted" });
      return;
    }
    try {
      await captureFrame("runtime-frame", event.data.discardPackets === true, event.data.untilDraw === true);
    } catch (error) {
      scope.postMessage({ type: "runtime-frame", ok: false, detail: detail(error), logs: logs.slice(-200) });
    }
    return;
  }
  // Mid-session guest-clock change: the page uses this to fast-forward through a
  // title's movie/menu (high clocks_scale) and then snap back to real time once
  // gameplay (sustained per-frame draws) begins, so benchmarking only measures the
  // interactive 3D rendering instead of the long intro.
  if (event.data?.type === "set-clock-scale") {
    if (module) module.ccall("rpcs3_web_set_clock_scale", null, ["number"], [Number(event.data.percent) >>> 0]);
    recordLog(`set-clock-scale=${Number(event.data.percent) >>> 0} at frame ${module ? module.ccall("rpcs3_webgpu_frame_counter", "number", [], []) >>> 0 : "-"}`);
    return;
  }
  if (event.data?.type !== "boot") return;
  logs = [];
  dispatchLines = [];
  debugAddresses = Array.isArray(event.data.debugAddresses) ? event.data.debugAddresses : [];
  tracePcs = String(event.data.tracePc ?? "")
    .split(",")
    .map((value) => Number(value) >>> 0)
    .filter(Boolean)
    .slice(0, 8);
  tracePc = tracePcs[0] ?? 0;
  traceDelayPc = Number(event.data.traceDelayPc) >>> 0;
  watchAddress = Number(event.data.watchAddress) >>> 0;
  watchSpuDmaAddress = Number(event.data.watchSpuDmaAddress) >>> 0;
  watchSpuDmaLs = event.data.watchSpuDmaLs;
  watchStartFlip = watchAddress || watchSpuDmaAddress || watchSpuDmaLs !== undefined || event.data.captureSpuCall === true || event.data.captureSpuLsWrite === true
    ? Number(event.data.watchStartFlip) >>> 0 : 0;
  watchCaptureCallOpcode = watchStartFlip > 0 && event.data.captureSpuCall === true ? event.data.captureSpuDmaOpcode : undefined;
  watchCaptureLsWriteOpcode = watchStartFlip > 0 && event.data.captureSpuLsWrite === true ? event.data.captureSpuDmaOpcode : undefined;
  captureSpuCallMode = ((event.data.captureSpuCallSkip ?? 0) << 8) | 4;
  watchCaptureLive = watchStartFlip > 0 && event.data.captureSpuLive === true
    && event.data.captureSpuDmaOpcode === undefined && event.data.watchSpuLs === undefined;
  clockScale = Math.max(0, Math.min(3_000, Number(event.data.clockScale) || 0)) >>> 0;
  accurateSpuDma = typeof event.data.accurateSpuDma === "boolean" ? event.data.accurateSpuDma : undefined;
  packetTimeoutMs = Math.max(1_000, Math.min(1_800_000, Number(event.data.packetTimeoutMs) || 10_000));
  diagnostics = event.data.diagnostics === true;
  presentLatestOnly = event.data.presentLatestOnly === true;
  recordInputs = event.data.recordInputs === true;
  inputTrace.length = 0;
  pendingScheduledInput.length = 0;
  inputScheduleReady = false;
  scheduledInputLastFrame = 0;
  consumedFlips = 0;
  presentedSkips = 0;
  consumedDirectDraws = 0;
  progressIntervalMs = Math.max(100, Math.min(10_000, Number(event.data.progressIntervalMs) || 250));
  const startup = {};
  let phaseStart = performance.now();
  const finishPhase = (phase) => {
    const now = performance.now();
    startup[phase] = Math.round(now - phaseStart);
    phaseStart = now;
  };
  try {
    // Keep Emscripten out of module evaluation so the host can acquire and
    // configure its WebGPU device before allocating the shared Wasm memory.
    // coreUrl/wasmUrl/fixtureUrl let the iPad harness inject Blob URLs and let
    // desktop profiling select the symbolized profile build.
    const coreUrl = new URL(event.data.coreUrl ?? "./core/rpcs3-web.mjs", scope.location.href).href;
    suspendingCore = event.data.suspending === true;
    const resolveCoreFile = (name) => {
      if (event.data.wasmUrl && name.endsWith(".wasm")) return event.data.wasmUrl;
      try { return new URL(name, coreUrl).href; } catch { return name; }
    };
    // Persistent runtime: a second boot reuses the module, its shared memory, the pthread pool and
    // the GPU worker (Safari does not release a 512 MiB shared memory promptly enough to allocate
    // another one for the next run)
    const reuse = Boolean(module) && event.data.reuse === true;
    const strictAot = event.data.strictAot === true;
    if (reuse && (strictAot || persistentStrictAot)) {
      throw new Error("Strict AOT requires a fresh runtime for each boot");
    }
    if (reuse) {
      recordLog("persistent runtime: booting again in the existing module");
      consumedFlips = module.ccall("rpcs3_webgpu_frame_counter", "number", [], []) >>> 0;
      frameSequence = 0;
      carriedSurfaceOps = [];
      module.ccall("rpcs3_webgpu_clear", null, [], []);
    }
    const { default: createRPCS3 } = reuse ? { default: undefined } : await import(coreUrl);
    let mainInstance = reuse ? persistentMainInstance : undefined;
    let mainMemory = reuse ? persistentMainMemory : undefined;
    const coreWasmName = coreUrl.split("/").pop().replace(/\.mjs(\?.*)?$/, ".wasm");
    const [mainWasm, aotWasm, spuAotWasm] = reuse ? [] : await Promise.all([
      event.data.ppuAot === true || event.data.spuAot === true || typeof event.data.ppuAotBundle === "string" || typeof event.data.spuAotBundle === "string"
        ? WebAssembly.compileStreaming(fetch(resolveCoreFile(coreWasmName))) : undefined,
      event.data.ppuAot === true
        ? WebAssembly.compileStreaming(fetch("./fixtures/web_dispatch_conformance-aot.wasm")) : undefined,
      event.data.spuAot === true
        ? WebAssembly.compileStreaming(fetch("./fixtures/web_dispatch_conformance-spu-aot.wasm")) : undefined,
    ]);
    const moduleCreateStartedAt = performance.now();
    finishPhase("loadCoreMs");
    if (!reuse) module = await createRPCS3({
      locateFile: resolveCoreFile,
      // A smaller shared-memory ceiling reduces WebKit's up-front reservation. Explicit
      // benchmark option only: lowering the ceiling can make a large title run out of memory.
      ...(event.data.memoryMaximumMiB ? { wasmMemory: new WebAssembly.Memory({
        initial: 8192, maximum: Math.max(8192, Math.min(wasmMaximumMemoryPages(false), Math.floor(event.data.memoryMaximumMiB * 16))), shared: true,
      }) } : {}),
      // Emscripten workers started up front; RPCS3's homebrew boot uses 7-8
      // threads and commercial titles like LBP2 reach ~69 threads. Pre-warming
      // 72 workers avoids cold Worker creation + Wasm/AOT cloning mid-gameplay.
      pthreadPoolSize: Math.max(2, Math.min(96, Number(event.data.pthreadPoolSize) || 72)),
      print: recordLog,
      printErr: recordLog,
      ...(mainWasm ? {
        instantiateWasm(imports, receiveInstance) {
          mainMemory = imports.env.memory;
          mainInstance = new WebAssembly.Instance(mainWasm, imports);
          receiveInstance(mainInstance, mainWasm);
          return mainInstance.exports;
        },
      } : {}),
    });
    moduleCreateMs = performance.now() - moduleCreateStartedAt;
    finishPhase("createModuleMs");
    // Start fetching after the core's pool is ready. Earlier requests contend
    // with worker startup. Keep this import dynamic for Blob-backed devices.
    const { openAotBundle } = strictAot && suspendingCore ? await import("./rpcs3-aot-workers.mjs") : {};
    const prepareBundle = (kind, url) => {
      if (reuse || typeof url !== "string") return;
      const manifestUrl = new URL(url, scope.location.href).href;
      return { manifestUrl, bundle: openAotBundle?.(kind, manifestUrl, { eager: true }) };
    };
    let hasStaticPpu = typeof module._rpcs3_web_register_static_title_blocks === "function";
    let hasStaticSpu = typeof module._rpcs3_web_register_static_spu_blocks === "function";
    let spuBundle = hasStaticSpu ? undefined : prepareBundle("SPU", event.data.spuAotBundle);
    let ppuBundle = hasStaticPpu ? undefined : prepareBundle("PPU", event.data.ppuAotBundle);
    persistentMainInstance = mainInstance;
    persistentMainMemory = mainMemory;
    frameCounterAddress = Number(module.ccall("rpcs3_webgpu_frame_counter_address", "number", [], []));
    atomicNotifyReentry = module.ccall("rpcs3_web_atomic_notify_reentry_probe", "number", [], []);
    let path = event.data.path;
    let stagedElf;
    if (!path) {
      const fixtureUrl = new URL(event.data.fixtureUrl ?? `./${event.data.fixture}`, scope.location.href);
      const response = await fetch(fixtureUrl);
      if (!response.ok) throw new Error(`fixture fetch returned ${response.status}`);
      const elf = new Uint8Array(await response.arrayBuffer());
      fixtureBytes = elf.byteLength;
      // Fetch can decode transport compression before we stage the capture.
      const urlSuffix = fixtureUrl.pathname.match(/\.rrc(?:\.gz|\.zst)?$/i)?.[0].toLowerCase();
      const uncompressedCapture = elf[0] === 0x52 && elf[1] === 0x52 && elf[2] === 0x43 && elf[3] === 0;
      const captureSuffix = urlSuffix && uncompressedCapture ? ".rrc" : urlSuffix;
      path = captureSuffix ? `/acceptance-capture${captureSuffix}` : "/acceptance-homebrew.elf";
      module.FS.writeFile(path, elf);
      if (!captureSuffix) stagedElf = elf;
    }
    module.ccall("rpcs3_web_set_null_renderer", null, ["number"], [event.data.renderer === "null" ? 1 : 0]);
    bootStartedAt = performance.now();
    if (event.data.readColorBuffers && !event.data.directRenderer) {
      throw new Error("Guest color-buffer loading requires direct WebGPU");
    }
    if (event.data.directRenderer) {
      // Direct WebGPU backend: the RSX thread's pool worker owns the device and the presentation canvas
      module.ccall("rpcs3_web_set_direct_renderer", null, ["number"], [1]);
      if (event.data.readColorBuffers && !module._rpcs3_web_set_direct_read_color_buffers) {
        throw new Error("This core does not support guest color-buffer loading");
      }
      module._rpcs3_web_set_direct_read_color_buffers?.(event.data.readColorBuffers ? 1 : 0);
      const flagAddress = Number(module.ccall("rpcs3_web_rsx_spawn_flag_address", "number", [], []));
      module.rpcs3OnPresent = (data) => scope.postMessage({ type: "runtime-present", frame: data.frame, bitmap: data.rpcs3Present }, [data.rpcs3Present]);
      module.rpcs3OnCapture = (data) => scope.postMessage({ type: "runtime-capture", frame: data.frame, bitmap: data.rpcs3Capture }, [data.rpcs3Capture]);
      module.rpcs3OnFrameHash = (hash) => scope.postMessage({ type: "runtime-frame-hash", hash });
      module.rpcs3OnPresented = (frame) => scope.postMessage({ type: "runtime-presented", frame });
      module.rpcs3OnWorkerError = (err) => {
        const msg = String(err || "").slice(0, 2000);
        recordLog(`[rpcs3 gpu worker error] ${msg}`);
        console.error(`[rpcs3 gpu worker error] ${msg}`);
        scope.postMessage({ type: "worker-error", error: msg });
      };
      if (!module.__rpcs3GpuWorker) {
        directGpu = await module.rpcs3PrepareGpu(event.data.gpuCanvas, flagAddress, event.data.capture, event.data.presentationYield, event.data.bindGroupCache);
        module.__rpcs3GpuWorker?.addEventListener("message", (gpuEvent) => {
          const err = gpuEvent.data?.rpcs3WorkerError;
          if (typeof err === "string") module.rpcs3OnWorkerError?.(err);
        });
        recordLog(`direct WebGPU device ready on a pool worker: ${JSON.stringify(directGpu)}`);
      }
    }
    // A suspending core's file-touching entry points return a promise, because the file system they
    // reach suspends the calling stack rather than blocking it.
    initialized = await module.ccall("rpcs3_web_init", "number", [], []);
    if (!hasStaticPpu && logs.some((line) => typeof line === "string" && line.includes("statically linked PPU blocks"))) {
      hasStaticPpu = true;
      ppuBundle = undefined;
    }
    if (!hasStaticSpu && logs.some((line) => typeof line === "string" && line.includes("statically linked SPU programs"))) {
      hasStaticSpu = true;
      spuBundle = undefined;
    }
    finishPhase("initializeMs");
    if (stagedElf && (event.data.saveState || event.data.saveStatePath)) {
      try {
        module.FS.writeFile("/opfs/rpcs3/dev_hdd0/acceptance-homebrew.elf", stagedElf);
        path = "/opfs/rpcs3/dev_hdd0/acceptance-homebrew.elf";
      } catch {}
    }
    sparseVmProbe = module.ccall("rpcs3_web_sparse_vm_probe", "number", [], []);
    module.ccall("rpcs3_webgpu_set_capture_level", null, ["number"], [Number(event.data.packetCaptureLevel ?? 4)]);
    if (clockScale) module.ccall("rpcs3_web_set_clock_scale", null, ["number"], [clockScale]);
    // RPCS3's SPU decoder: static (interpreter only), asmjit (SPU->wasm recompiler), llvm (adds the LLVM tier)
    const spuDecoder = event.data.spuDecoder === "llvm" ? "llvm" : strictAot ? "static" : (["static", "asmjit", "llvm"].includes(event.data.spuDecoder) ? event.data.spuDecoder : "asmjit");
    module.ccall("rpcs3_web_set_spu_decoder", null, ["number"], [{ static: 0, asmjit: 1, llvm: 2 }[spuDecoder]]);
    // How much code one SPU program may cover: safe, mega or giga (RPCS3's own setting)
    const spuBlockSize = ["safe", "mega", "giga"].includes(event.data.spuBlockSize) ? event.data.spuBlockSize : "safe";
    module.ccall("rpcs3_web_set_spu_block_size", null, ["number"], [{ safe: 0, mega: 1, giga: 2 }[spuBlockSize]]);
    if (event.data.resolutionScalePercent) module.ccall("rpcs3_web_set_resolution_scale", null, ["number"], [Number(event.data.resolutionScalePercent) >>> 0]);
    if (typeof accurateSpuDma === "boolean") {
      module.ccall("rpcs3_web_set_accurate_spu_dma", null, ["number"], [accurateSpuDma ? 1 : 0]);
    }
    module.ccall("rpcs3_web_set_trace_pc", null, ["number"], [tracePc]);
    for (const pc of tracePcs.slice(1)) module.ccall("rpcs3_web_add_trace_pc", null, ["number"], [pc]);
    module.ccall("rpcs3_web_set_trace_delay", null, ["number", "number"], [
      traceDelayPc,
      Number(event.data.traceDelayMs) >>> 0,
    ]);
    module.ccall("rpcs3_web_set_watch_address", null, ["number"], [watchStartFlip ? 0 : watchAddress]);
    if (watchSpuDmaAddress && !module._rpcs3_web_set_spu_dma_watch_address) {
      throw new Error("SPU DMA address tracing requires a core with independent watch support");
    }
    if (watchSpuDmaLs !== undefined && !module._rpcs3_web_set_spu_dma_watch_ls) {
      throw new Error("SPU DMA local-store tracing requires a core with local-store watch support");
    }
    if (event.data.captureSpuPutPc !== undefined && !module._rpcs3_web_set_spu_capture_put_pc) {
      throw new Error("SPU DMA PUT PC capture requires core support");
    }
    module._rpcs3_web_set_spu_capture_put_pc?.(event.data.captureSpuPutPc ?? 0xffffffff,
      Number(event.data.captureSpuPutWord !== undefined), event.data.captureSpuPutWord ?? 0);
    setSpuDmaWatch(!watchStartFlip);
    if (event.data.watchTocThread) {
      module.ccall("rpcs3_web_set_watch_toc_thread", null, ["number"], [event.data.watchTocThread]);
    }
    module._rpcs3_web_set_watch_spu_ls?.(event.data.watchSpuLs ?? 0xffffffff, event.data.watchSpuDmaSize ?? 0);
    const spuDmaTraceRange = event.data.spuDmaTraceRange;
    if (spuDmaTraceRange && !module._rpcs3_web_set_spu_dma_trace_range) {
      throw new Error("This core does not support SPU DMA range tracing");
    }
    module._rpcs3_web_set_spu_dma_trace_range?.(spuDmaTraceRange?.[0] ?? 0, spuDmaTraceRange?.[1] ?? 0,
      spuDmaTraceRange?.[2] ?? 0, spuDmaTraceRange?.[3] ?? 0);
    const faultWatch = event.data.watchSpuFaultEas ?? (event.data.watchSpuFaultEa ? [event.data.watchSpuFaultEa] : []);
    pendingDescriptorWatch = undefined;
    descriptorWatchActualFlip = undefined;
    descriptorTraceEnabled = (event.data.captureSpuFault === true || event.data.captureDescriptorHistory === true) && faultWatch.length > 0;
    collectDescriptorHistory = descriptorTraceEnabled && event.data.captureDescriptorHistory === true;
    descriptorHistory.clear();
    descriptorHistoryFloor = 0;
    if (faultWatch.length > 1 && !module._rpcs3_web_set_spu_fault_watch_ea_slot) {
      throw new Error("This core does not support watching multiple SPU DMA fault addresses");
    }
    if (faultWatch.length && !module._rpcs3_web_set_spu_fault_watch_ea) {
      throw new Error("This core does not support SPU DMA fault history by guest address");
    }
    const publishWatch = event.data.watchPpuDescriptorPublish;
    if (publishWatch && !module._rpcs3_web_set_ppu_descriptor_publish_watch) {
      throw new Error("This core does not support tracing PPU descriptor publications");
    }
    if (publishWatch?.[3] !== undefined && !module._rpcs3_web_set_ppu_descriptor_publish_source_stack) {
      throw new Error("This core does not support tracing PPU descriptor copy sources");
    }
    const armDescriptorWatch = () => {
      if (collectDescriptorHistory) descriptorHistoryFloor = readDescriptorEvents()?.at(-1)?.seq ?? 0;
      module._rpcs3_web_set_ppu_descriptor_publish_source_stack?.(publishWatch?.[3] ?? 0xffffffff);
      module._rpcs3_web_set_ppu_descriptor_publish_watch?.(publishWatch?.[0] ?? 0, publishWatch?.[1] ?? 0, publishWatch?.[2] ?? 0);
      for (let slot = 1; slot < 8; slot++) module._rpcs3_web_set_spu_fault_watch_ea_slot?.(slot, faultWatch[slot] ?? 0);
      module._rpcs3_web_set_spu_fault_watch_ea?.(faultWatch[0] ?? 0);
    };
    const descriptorWatchStartFlip = Number(event.data.descriptorWatchStartFlip) >>> 0;
    if (descriptorTraceEnabled && descriptorWatchStartFlip) {
      module._rpcs3_web_set_spu_fault_watch_ea(0);
      module._rpcs3_web_set_ppu_descriptor_publish_watch?.(0, 0, 0);
      pendingDescriptorWatch = { startFlip: descriptorWatchStartFlip, arm: armDescriptorWatch };
    } else {
      armDescriptorWatch();
    }
    const putTransition = event.data.captureSpuPutTransition;
    if (putTransition && !module._rpcs3_web_set_spu_put_transition) {
      throw new Error("This core does not support SPU DMA PUT transition capture");
    }
    if (putTransition?.[2] !== undefined && !module._rpcs3_web_set_spu_put_transition_pc) {
      throw new Error("This core does not support selecting a PUT transition writer by PC");
    }
    module._rpcs3_web_set_spu_put_transition_pc?.(putTransition?.[2] ?? 0xffffffff);
    module._rpcs3_web_set_spu_put_transition?.(putTransition?.[0] ?? 0, putTransition?.[1] ?? 0);
    module._rpcs3_web_set_spu_capture_call_register?.(event.data.captureSpuCallRegister?.[0] ?? 0xffffffff,
      event.data.captureSpuCallRegister?.[1] ?? 0, event.data.captureSpuCallRegister?.[2] ?? 0xffffffff);
    const secondSpuCallFilter = event.data.captureSpuCallRegister2;
    if (secondSpuCallFilter && !module._rpcs3_web_set_spu_capture_call_register2) {
      throw new Error("This core supports only one SPU call capture register filter");
    }
    module._rpcs3_web_set_spu_capture_call_register2?.(secondSpuCallFilter?.[0] ?? 0xffffffff,
      secondSpuCallFilter?.[1] ?? 0, secondSpuCallFilter?.[2] ?? 0xffffffff);
    const spuCallLsFilter = event.data.captureSpuCallLs;
    const returnFilter = event.data.captureSpuCallReturn;
    if (returnFilter && !module._rpcs3_web_set_spu_capture_call_return) {
      throw new Error("SPU call return tracing requires a core with return filter support");
    }
    const [returnAddress = 0xffffffff, returnWord = 0, returnMask = 0xffffffff, returnChanged = false] = returnFilter ?? [];
    module._rpcs3_web_set_spu_capture_call_return?.(returnAddress, returnWord, returnMask);
    const secondReturnFilter = event.data.captureSpuCallReturn2;
    if (secondReturnFilter && !module._rpcs3_web_set_spu_capture_call_return2) {
      throw new Error("SPU call return tracing requires a core with two return filters");
    }
    const [secondAddress = 0xffffffff, secondWord = 0, secondMask = 0xffffffff, secondChanged = false] = secondReturnFilter ?? [];
    module._rpcs3_web_set_spu_capture_call_return2?.(secondAddress, secondWord, secondMask);
    if ((returnChanged || secondChanged) && !module._rpcs3_web_set_spu_capture_call_return_changed) {
      throw new Error("This core does not support SPU call return changes");
    }
    module._rpcs3_web_set_spu_capture_call_return_changed?.(Number(returnChanged), Number(secondChanged));
    if (spuCallLsFilter && !module._rpcs3_web_set_spu_capture_call_ls) {
      throw new Error("This core does not support SPU call local-store filters");
    }
    if (spuCallLsFilter?.length >= 4) {
      if (!module._rpcs3_web_set_spu_capture_call_ls_indirect) {
        throw new Error("This core does not support indirect SPU call local-store filters");
      }
      const [reg, offset, word, mask, indirectOffset = 0xffffffff] = spuCallLsFilter;
      module._rpcs3_web_set_spu_capture_call_ls_indirect(reg, offset, word, mask, indirectOffset);
    } else {
      module._rpcs3_web_set_spu_capture_call_ls?.(spuCallLsFilter?.[0] ?? 0xffffffff,
        spuCallLsFilter?.[1] ?? 0, spuCallLsFilter?.[2] ?? 0);
    }
    module._rpcs3_web_set_spu_dma_capture?.(watchCaptureCallOpcode === undefined ? event.data.captureSpuDmaOpcode ?? 0xffffffff : 0xffffffff,
      event.data.captureSpuCall === true ? captureSpuCallMode : event.data.captureSpuEntry === true ? 3 :
        event.data.captureSpuEventWait === true ? 6 :
        event.data.captureSpuLsWrite === true ? (watchCaptureLsWriteOpcode === undefined ? 5 : 0) :
        event.data.captureSpuLive === true && !watchCaptureLive ? 1 : event.data.captureSpuFault === true ? 2 : 0);
    if (event.data.spuFallbackHistogram === true) {
      module.ccall("rpcs3_web_set_spu_fallback_histogram", null, ["number"], [1]);
      spuFallbackHistogram = true;
    }
    ppuProfile = event.data.ppuProfile === true;
    const mlaaModes = new Map([["verify", 1], ["hle", 2], ["edges", 3], ["runs", 4], ["compact", 5], ["verify-compact", 6],
      ["verify-transpose", 7], ["transpose", 8], ["hle-no-transpose", 9]]);
    spuMlaaMode = module._rpcs3_web_set_spu_mlaa_mode && mlaaModes.has(event.data.spuMlaaMode)
      ? event.data.spuMlaaMode : "off";
    module._rpcs3_web_set_spu_mlaa_mode?.(mlaaModes.get(spuMlaaMode) ?? 0);
    module._rpcs3_web_set_gpu_mlaa?.(1);
    if (event.data.spursJobChainHle === false && !module._rpcs3_web_set_spurs_job_chain_hle) {
      throw new Error("This core does not support the SPURS job-chain AOT control");
    }
    module._rpcs3_web_set_spurs_job_chain_hle?.(event.data.spursJobChainHle === false ? 0 : 1);
    if (event.data.spursFirmwareAot && !module._rpcs3_web_set_spurs_firmware_aot) {
      throw new Error("This core does not support the SPURS firmware AOT control");
    }
    module._rpcs3_web_set_spurs_firmware_aot?.(event.data.spursFirmwareAot ? 1 : 0);
    if (event.data.spursHandlerHle && !module._rpcs3_web_set_spurs_handler_hle) {
      throw new Error("This core does not support the SPURS scheduler handler HLE");
    }
    module._rpcs3_web_set_spurs_handler_hle?.(event.data.spursHandlerHle ? 1 : 0);
    faultGuestRanges = Array.isArray(event.data.faultGuestRanges)
      ? event.data.faultGuestRanges.filter(([a, s]) => Number.isInteger(a) && Number.isInteger(s) && a >= 0 && s > 0 && s <= 0x100000)
      : [];
    if (event.data.fiberContextHle === false && !module._rpcs3_web_set_fiber_context_hle) {
      throw new Error("The core does not support the Cell Fiber context control");
    }
    module._rpcs3_web_set_fiber_context_hle?.(event.data.fiberContextHle === false ? 0 : 1);
    if (event.data.spuSingleBlock === true && !module._rpcs3_web_set_spu_single_block) {
      throw new Error("This core does not support single-block SPU AOT dispatch");
    }
    module._rpcs3_web_set_spu_single_block?.(event.data.spuSingleBlock === true ? 1 : 0);
    if (event.data.spuSingleBlock === true) startup.spuSingleBlock = true;
    module._rpcs3_web_direct_set_submit_draws?.(event.data.directSubmitDraws ?? 0);
    if (module._rpcs3_web_mlaa_set_verify_bundle) {
      module.ccall("rpcs3_web_mlaa_set_verify_bundle", null, ["string"], [event.data.mlaaVerifyBundle ?? ""]);
    }
    module._rpcs3_web_mlaa_capture_arm?.(Number(event.data.mlaaCaptureStart !== undefined), Number(event.data.mlaaCaptureStart) >>> 0,
      Number(event.data.mlaaSyncSpuCapture === true));
    module._rpcs3_web_ppu_profile_blocks?.(ppuProfile ? 1 : 0);
    if (Array.isArray(event.data.spuTraceRange)) {
      module.ccall("rpcs3_web_set_spu_trace_range", null, ["number", "number"], [Number(event.data.spuTraceRange[0]) >>> 0, Number(event.data.spuTraceRange[1]) >>> 0]);
    }
    // Input replay is applied on the RSX thread at the recorded flips. Put the opening
    // auto-advance on the same frame schedule so it cannot race boot or overwrite trace
    // entries once the recorded gameplay section begins.
    const scheduledInput = [
      ...autoAdvanceEntries(Number(event.data.autoStartSec) || 0, Number(event.data.autoStartUntilFrame) || 1_500, Number(event.data.autoStartIntervalFrames) || 60),
      ...(Array.isArray(event.data.inputTrace) ? event.data.inputTrace : []),
      ...pendingScheduledInput.splice(0),
    ];
    module.ccall("rpcs3_web_pad_schedule_clear", null, [], []);
    padDeliveryTraceEnabled = event.data.tracePadDelivery === true;
    if (padDeliveryTraceEnabled && !module._rpcs3_web_trace_pad_delivery) {
      throw new Error("This core does not support controller delivery tracing");
    }
    module._rpcs3_web_trace_pad_delivery?.(padDeliveryTraceEnabled ? 1 : 0);
    appendScheduledInput(scheduledInput);
    // Keep event-loop schedule updates queued while the guest boots. The boot
    // loop yields to this worker, so accepting a trace update here can race
    // PPU initialization and leave a thread branching through address zero.
    inputScheduleReady = false;
    // The delivered LLVM compiler stack is wasm32: it cannot instantiate
    // against a memory64 main module (LinkError: cannot import i64 memory
    // as i32). On memory64, AOT misses fall back to the SPU interpreter in
    // the dispatcher instead of JIT compilation.
    const mainMemory64 = module._rpcs3_web_is_memory64
      ? module.ccall("rpcs3_web_is_memory64", "number", [], []) !== 0
      : false;
    if (mainMemory64 && !strictAot) {
      const line = "memory64 core: LLVM JIT unavailable (wasm32 compiler), using AOT + interpreter fallback";
      recordLog(line); console.log(line);
    }
    autoRecomp = !mainMemory64 && !strictAot && event.data.autoRecomp !== false && event.data.ppuAot !== true;
    // Prebuilt firmware modules are wasm64 in the m64 index, so they can link
    // on memory64 even without strict AOT; without them the boot firmware
    // would fall back to interpreted PPU execution and crawl.
    const ppuBackend = mainMemory64 || strictAot || event.data.ppuBackend === "aot" || event.data.ppuAot === true ? "aot" : "jit";
    const linkPrebuiltPrx = (strictAot || mainMemory64 || ppuBackend === "aot") && typeof event.data.prxAotIndex === "string";
    if (strictAot && (!suspendingCore || (!hasStaticPpu && typeof event.data.ppuAotBundle !== "string") || (!hasStaticSpu && typeof event.data.spuAotBundle !== "string"))) {
      throw new Error("Strict AOT requires JSPI and prebuilt PPU and SPU bundles");
    }
    if (hasStaticPpu && module._rpcs3_web_ppu_register_instance_span && mainInstance?.exports?.__indirect_function_table) {
      const staticEnd = Number(mainInstance.exports.__indirect_function_table.length);
      if (staticEnd > 1) {
        module.ccall("rpcs3_web_ppu_register_instance_span", null, ["number", "number"], [1, staticEnd]);
        recordLog(`Static title PPU: registered monolithic tail-call span 1+${staticEnd - 1} (direct C-ABI HLE active)`);
      }
    }
    const ppuSemanticsVersion = module._rpcs3_web_ppu_codegen_semantics_version
      ? module.ccall("rpcs3_web_ppu_codegen_semantics_version", "number", [], []) >>> 0
      : 0;
    // The relocatable prebuilt firmware index declares the codegen policy its
    // modules were built with; that policy is authoritative when linking them.
    let prebuiltCodegen = null;
    if (linkPrebuiltPrx) {
      try {
        const resp = await fetch(new URL(event.data.prxAotIndex, scope.location.href).href);
        if (resp.ok) prebuiltCodegen = (await resp.json())?.codegen ?? null;
      } catch {}
    }
    const expectedPpuPolicy = prebuiltCodegen ? {
      semanticsVersion: ppuSemanticsVersion,
      returnDispatch: prebuiltCodegen.returnDispatch === true,
      inlineReads: prebuiltCodegen.inlineReads === true,
      inlineWrites: prebuiltCodegen.inlineWrites === true,
      ...(prebuiltCodegen.inlineWrites === true ? { inlineStoreAbi: prebuiltCodegen.inlineStoreAbi ?? 1 } : {}),
      wasmRegions: prebuiltCodegen.wasmRegions === true,
    } : {
      semanticsVersion: ppuSemanticsVersion,
      ...(event.data.ppuReturnDispatch === true ? { returnDispatch: true } : {}),
      inlineReads: strictAot || (autoRecomp ? event.data.ppuInlineReads !== false : event.data.ppuInlineReads === true),
      inlineWrites: event.data.ppuInlineWrites === true,
      ...(event.data.ppuInlineWrites === true ? { inlineStoreAbi: 1 } : {}),
      wasmRegions: (strictAot || autoRecomp) ? event.data.wasmRegions !== false : event.data.wasmRegions === true,
    };
    if (spuBundle) {
      const { loadSpuAotBundle } = await import("./rpcs3-spu-aot-table.mjs");
      spuAotTable = await loadSpuAotBundle({
        module,
        mainInstance,
        mainMemory,
        ...spuBundle,
        regions: event.data.spuAotRegions !== false,
        wgsl: suspendingCore && event.data.spuWgsl === true,
        hleBoundaries: spuMlaaMode !== "off",
        wgslMinPrefix: event.data.spuWgslMinPrefix,
        log: (line) => { recordLog(line); console.log(line); },
      });
      // Reserve a dedicated 16384-slot SPU hot/LLVM region immediately above SPU AOT before PPU AOT
      // claims 575k slots, so SPU workers never grow their WebAssembly.Table across the PPU AOT span.
      const table = mainInstance?.exports?.__indirect_function_table;
      if ((!strictAot || spuDecoder === "llvm") && table && module._rpcs3_web_spu_set_hot_table_base) {
        const spuHotBase = Math.max(Number(table.length), (spuAotTable.tableBase >>> 0) + (spuAotTable.tableSize >>> 0));
        const spuHotEnd = spuHotBase + 16384;
        if (Number(table.length) < spuHotEnd) table.grow(spuHotEnd - Number(table.length));
        module.ccall("rpcs3_web_spu_set_hot_table_base", null, ["number"], [spuHotBase]);
      }
    }
    if (ppuBundle) {
      // Title bundle: compiled blocks placed in every worker's function table before boot, run by the PPU pthreads.
      const { loadPpuAotBundle } = await import("./rpcs3-ppu-aot-table.mjs");
      ppuAotTable = await loadPpuAotBundle({
        module,
        mainInstance,
        mainMemory,
        ...ppuBundle,
        expectedPolicy: expectedPpuPolicy,
        log: (line) => { recordLog(line); console.log(line); },
      });
      // Declare which exec module the startup bundle placed so a later exec
      // load is not mistaken for the placed module's own blocks.
      if (ppuAotTable?.sha1 && module._rpcs3_web_ppu_aot_declare_exec_module) {
        module.ccall("rpcs3_web_ppu_aot_declare_exec_module", null, ["string"], [ppuAotTable.sha1]);
      }
    }
    if (!reuse) {
      if (strictAot && ((!hasStaticPpu && !ppuAotTable) || (!hasStaticSpu && !spuAotTable))) {
        throw new Error("Strict AOT could not register compatible PPU and SPU bundles");
      }
      if (module._rpcs3_web_set_strict_aot || strictAot) {
        module.ccall("rpcs3_web_set_strict_aot", null, ["number"], [strictAot ? 1 : 0]);
      }
      spuInterpFallback = event.data.spuInterpFallback === true;
      if (module._rpcs3_web_set_spu_interp_fallback) {
        module.ccall("rpcs3_web_set_spu_interp_fallback", null, ["number"], [spuInterpFallback ? 1 : 0]);
      }
      persistentStrictAot = strictAot;
      strictAotFailure = false;
      if (!strictAot || linkPrebuiltPrx) module.rpcs3InstallHotTable(ppuAotTable, spuAotTable);
      // The binding map (one entry per patchpoint import) is not report material
      if (spuAotTable) spuAotTable = { ...spuAotTable, bindings: undefined };
      const ppuFailClosed = event.data.ppuFailClosed === true || ppuBackend === "aot";
      if (module._rpcs3_web_ppu_set_backend) {
        module.ccall("rpcs3_web_ppu_set_backend", null, ["number", "number"], [ppuBackend === "aot" ? 1 : 0, ppuFailClosed ? 1 : 0]);
      }
      const effectiveSpuHotThreshold = Number(event.data.spuHotThreshold) > 0
        ? Number(event.data.spuHotThreshold)
        : (autoRecomp ? 1 : 0);
      if (effectiveSpuHotThreshold > 0) {
        module.ccall("rpcs3_web_spu_set_hot_threshold", null, ["number"], [effectiveSpuHotThreshold]);
      }
      ppuJit = !strictAot && (event.data.ppuJit === true || (autoRecomp && event.data.ppuJit !== false));
      if (ppuJit) {
        const effectivePpuThreshold = Number(event.data.ppuJitThreshold) > 0 ? Number(event.data.ppuJitThreshold) : 1;
        module.ccall("rpcs3_web_ppu_llvm_set_threshold", null, ["number"], [effectivePpuThreshold]);
        if (Number(event.data.ppuJitCapacity) > 0) {
          module.ccall("rpcs3_web_ppu_llvm_set_capacity", null, ["number"], [Number(event.data.ppuJitCapacity)]);
        }
        module.ccall("rpcs3_web_ppu_llvm_set_enabled", null, ["number"], [1]);
      }
      if (spuDecoder === "llvm" || ppuJit || autoRecomp || linkPrebuiltPrx) {
        const defaultWorkers = autoRecomp
          ? Math.max(2, Math.min(16, Math.floor((Number(scope.navigator?.hardwareConcurrency) || 8) / 2)))
          : 2;
        const { createLlvmCompilerPool } = await import("./rpcs3-spu-llvm.mjs");
        try {
        spuLlvmPool = await createLlvmCompilerPool({
          module,
          memory: mainMemory ?? module.wasmMemory,
          workers: Number(event.data.spuLlvmWorkers) > 0 ? Number(event.data.spuLlvmWorkers) : defaultWorkers,
          moduleUrl: new URL(event.data.llvmCompilerUrl || "./core/rpcs3-spu-llvm.mjs", scope.location.href).href,
          log: (line) => { recordLog(line); console.log(line); },
          spu: spuDecoder === "llvm",
          // Fail-closed AOT misses compile synchronously through the same PPU worker tier
          // even when block-JIT is disabled.
          ppu: ppuJit || (autoRecomp && ppuBackend === "aot"),
          autoRecomp,
          recompMaxBlocksPerShard: Number(event.data.recompMaxBlocksPerShard) > 0 ? Number(event.data.recompMaxBlocksPerShard) : 2048,
          prebuiltOnly: linkPrebuiltPrx,
          onPrebuiltError: (detail) => scope.postMessage({ type: "runtime-fatal", detail, logs: logs.slice(-30) }),
          firmwareWasmIndexUrl: linkPrebuiltPrx ? new URL(event.data.prxAotIndex, scope.location.href).href : undefined,
          titleInventoryUrl: typeof event.data.ppuExecInventory === "string"
            ? new URL(event.data.ppuExecInventory, scope.location.href).href : undefined,
          ppuReturnDispatch: expectedPpuPolicy.returnDispatch,
          ppuInlineReads: expectedPpuPolicy.inlineReads,
          ppuInlineWrites: expectedPpuPolicy.inlineWrites,
          spuPortableCalls: event.data.spuPortableCalls === true,
          wasmRegions: expectedPpuPolicy.wasmRegions,
        });
        } catch (error) {
          // Prebuilt firmware linking is the only firmware path in this mode;
          // degrading silently boots with no firmware and freezes the guest.
          if (linkPrebuiltPrx) {
            const detail = `Prebuilt firmware pool failed: ${error?.message ?? error}`;
            recordLog(detail); console.log(detail);
            scope.postMessage({ type: "runtime-fatal", detail, logs: logs.slice(-30) });
            throw error;
          }
          // The LLVM compiler stack is a wasm32 module; against a memory64
          // main module it cannot instantiate. Degrade to AOT + interpreter
          // fallback instead of failing the whole runtime at link time.
          spuLlvmPool = null;
          const line = `LLVM JIT unavailable, continuing without it: ${error?.message ?? error}`;
          recordLog(line); console.log(line);
        }
        if (spuLlvmPool) {
          if ((autoRecomp || linkPrebuiltPrx) && module._rpcs3_web_recomp_set_enabled) {
            module.ccall("rpcs3_web_recomp_set_enabled", null, ["number"], [1]);
          }
          if (spuDecoder === "llvm") module.ccall("rpcs3_web_spu_llvm_set_enabled", null, ["number"], [1]);
        }
      }
    }
    if (aotWasm) module.ccall("rpcs3_web_set_ppu_aot_handoff", null, ["number"], [1]);
    if (spuAotWasm) module.ccall("rpcs3_web_set_spu_aot_handoff", null, ["number"], [1]);
    if (event.data.path && !suspendingCore) {
      try { fixtureBytes = Number(module.FS.stat(path).size); } catch { fixtureBytes = 0; }
    }
    applyPadState(event.data.pad);
    benchmark = event.data.benchmark === true;
    spuProfileStartFlip = Number.isSafeInteger(event.data.spuProfileStartFlip) && event.data.spuProfileStartFlip >= 0
      ? event.data.spuProfileStartFlip : undefined;
    spuProfileActualFlip = undefined;
    module._rpcs3_web_set_spu_reservation_trace_us?.(0);
    spuReservationTraceUs = event.data.spuReservationTraceUs;
    if (spuReservationTraceUs !== undefined) {
      if (!Number.isSafeInteger(spuReservationTraceUs) || spuReservationTraceUs < 1 ||
          spuReservationTraceUs > 0xffffffff || spuProfileStartFlip === undefined) {
        throw new Error("SPU reservation tracing requires a positive microsecond threshold and a profile start flip");
      }
      if (!module._rpcs3_web_set_spu_reservation_trace_us) {
        throw new Error("This core does not support SPU reservation tracing");
      }
    }
    if (module._rpcs3_web_ppu_batched_diagnostics_enable) module.ccall("rpcs3_web_ppu_batched_diagnostics_enable", null, ["number"], [event.data.ppuBatchedDiagnostics === false ? 0 : 1]);
    module._rpcs3_web_ppu_boundary_history_enable?.(diagnostics ? 1 : 0);
    module.ccall("rpcs3_web_spu_dispatch_cache_enable", null, ["number"], [event.data.spuDispatchCache === false ? 0 : 1]);
    if (module._rpcs3_web_spu_execution_slices_enable) {
      const enableSlices = event.data.spuExecutionSlices !== false;
      module.ccall("rpcs3_web_spu_execution_slices_enable", null, ["number"], [enableSlices ? 1 : 0]);
      if (!enableSlices) startup.spuExecutionSlices = false;
    }
    const readbackProbe = event.data.frameTiming === "readback";
    const waitsOnly = event.data.frameTiming === "waits" || readbackProbe;
    const probeFrame = event.data.capture?.hashFrame;
    stateProbeEnabled = Boolean(probeFrame && debugAddresses.length);
    collectFrameTiming = benchmark || event.data.frameTiming === true || waitsOnly || stateProbeEnabled;
    if (readbackProbe && !module._rpcs3_web_frame_timing_set_readback_probe) {
      throw new Error("WebGPU readback timing requires a JSPI core with readback probe support");
    }
    module._rpcs3_web_frame_timing_set_readback_probe?.(readbackProbe ? 1 : 0);
    if (collectFrameTiming) {
      if (waitsOnly && !module._rpcs3_web_frame_timing_set_waits_only) {
        throw new Error("Waits-only frame timing requires a JSPI core with wait timing support");
      }
      module._rpcs3_web_frame_timing_set_waits_only?.(waitsOnly ? 1 : 0);
      module.ccall("rpcs3_web_frame_timing_start", null, [], []);
    }
    if (stateProbeEnabled) {
      if (!module._rpcs3_web_state_probe_configure) throw new Error("This core does not support flip-time state probes");
      if (debugAddresses.length > 64 || debugAddresses.some(address => !Number.isInteger(address) || address < 0 || address > 0xfffffffc || address % 4)) {
        throw new Error("Expected up to 64 aligned guest word addresses for the flip-time state probe");
      }
      const rawAddressList = module._malloc(debugAddresses.length * 4);
      const addressList = Number(rawAddressList);
      if (!addressList) throw new Error("Could not allocate the flip-time state probe");
      try {
        module.HEAPU32.set(debugAddresses, addressList / 4);
        if (!module._rpcs3_web_state_probe_configure(probeFrame, rawAddressList, debugAddresses.length)) {
          throw new Error("The core rejected the flip-time state probe");
        }
      } finally {
        module._free(rawAddressList);
      }
    }
    if (benchmark || spuProfileStartFlip === 0) {
      if (spuProfileStartFlip === 0) startSpuProfile();
      else module.ccall("rpcs3_web_spu_dispatch_profile_enable", null, [], []);
      if (spuProfileStartFlip === 0) spuProfileActualFlip = 0;
    }
    if (suspendingCore || autoRecomp) {
      // Booting on its own thread keeps this worker's JS event loop free to service both
      // suspending filesystem tasks and whole-module static recompilation of EBOOT + .sprx modules!
      finishPhase("configureAndLinkMs");
      if (spuAotTable) startup.spuCompileMs = Math.round(spuAotTable.compileMs);
      if (ppuAotTable) startup.ppuCompileMs = Math.round(ppuAotTable.compileMs);
      console.log(`RPCS3 Web: starting async boot of ${path} (suspending=${suspendingCore}, autoRecomp=${autoRecomp})`);
      bootResult = module.ccall("rpcs3_web_boot_begin", "number", ["string"], [path]);
      while (bootResult === 0 && !module.ccall("rpcs3_web_boot_finished", "number", [], [])) {
        spuLlvmPool?.pump();
        await runHostTasks();
        await new Promise((resolve) => setTimeout(resolve, 4));
      }
      if (bootResult === 0) bootResult = module.ccall("rpcs3_web_boot_result", "number", [], []);
      finishPhase("bootGuestMs");
      console.info("[rpcs3-startup] " + JSON.stringify(startup));
      console.log(`RPCS3 Web: async boot finished with result ${bootResult}`);
    } else {
      bootResult = module.ccall("rpcs3_web_boot", "number", ["string"], [path]);
    }
    if (aotWasm) {
      ppuDispatcher = createPpuDispatcher({
        module,
        mainExports: mainInstance.exports,
        mainMemory,
        aotModule: aotWasm,
        entryReadyAddress: Number(mainInstance.exports.rpcs3_web_ppu_aot_entry_ready_address()),
      });
    }
    if (spuAotWasm) {
      spuDispatcher = createSpuDispatcher({
        module,
        mainExports: mainInstance.exports,
        mainMemory,
        aotModules: [spuAotWasm],
      });
    }
    progress();
    progressTimer = setInterval(() => progress(diagnostics && Boolean(initialized)), progressIntervalMs);
    if (event.data.completion === "dispatch") {
      await captureDispatch(String(event.data.expectedVerdict ?? ""), Number(event.data.dispatchTimeoutMs) || 30_000);
    } else {
      // The runtime is initialized at this point. Merge any trace fetched while
      // boot was in flight, then allow later schedule messages to be applied live.
      appendScheduledInput(pendingScheduledInput.splice(0));
      inputScheduleReady = true;
      await captureFrame("runtime-result", event.data.discardPackets === true, event.data.untilDraw === true);
    }
  } catch (error) {
    // Attach the tail of RPCS3's own log so a boot failure is diagnosable
    // without a second run.
    let rpcs3Log = "";
    try {
      module?.ccall("rpcs3_web_sync_logs", null, [], []);
      rpcs3Log = module.FS.readFile("/opfs/cache/rpcs3/RPCS3.log", { encoding: "utf8" }).slice(-4000);
    } catch {}
    scope.postMessage({ type: "runtime-result", ok: false, detail: detail(error), logs: logs.slice(-200), rpcs3Log });
  }
});
