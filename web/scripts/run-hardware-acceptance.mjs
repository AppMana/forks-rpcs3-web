import { calibrateCpuProfileClock, createWorkerProfiler, writeCpuProfiles } from "./worker-profiler.mjs";
import { writeReplayReport } from "./replay-report.mjs";
// Hardware (physical-adapter) acceptance runner. Drives the same page API
// (`__rpcs3Runtime.run`) as the Playwright lanes and the hosted-origin iPad
// runner, from a persistent Chrome profile whose origin-private storage holds
// firmware and games. This is the one desktop runner for homebrew fixtures and
// commercial titles alike; it only adds browser launch, adapter gating,
// evidence files, and optional CPU profiles/traces.
//
//   node scripts/run-hardware-acceptance.mjs <fixtures/x.elf | /opfs/games/x.iso> [report.json]
//
// Environment:
//   RPCS3_WEB_URL=http://127.0.0.1:4175   origin (keep it stable: OPFS is per origin)
//   RPCS3_CHROME_PROFILE=~/.cache/rpcs3-web-chrome-profile
//   RPCS3_CHROME_PATH=/usr/bin/google-chrome   RPCS3_HEADED=1
//   RPCS3_CHROME_SHM=0   Keep Playwright defaults (1 forces Linux /dev/shm even on small mounts)
//   RPCS3_FRAMES=1 (max 3600)   RPCS3_UNTIL_DRAW=1   RPCS3_RENDER_EVERY=1
//   RPCS3_TIMEOUT_MS=120000   RPCS3_WIDTH=1280 RPCS3_HEIGHT=720   RPCS3_READBACK=0|1
//   RPCS3_READ_COLOR_BUFFERS=1   Load direct WebGPU render targets from guest memory when requested
//   RPCS3_CLOCK_SCALE=<percent>   RPCS3_ACCURATE_SPU_DMA=1   RPCS3_RENDERER=webgpu|null
//   RPCS3_PACKET_CAPTURE_LEVEL=0..5   RPCS3_POOL_SIZE=12   RPCS3_CORE=release|profile|jspi
//   RPCS3_PACKET_FIXTURE=/path/frame.wgpf.gz   RPCS3_CAPTURE_RGBA=1   RPCS3_CAPTURE_SHADERS=1
//   RPCS3_PRESENTATION_HASH_FRAME=N   Hash raw BGRA output at presented frame N
//   RPCS3_CPU_PROFILE=/path/run.cpuprofile   RPCS3_CPU_INTERVAL_US=10000   RPCS3_TRACE=/path/trace.json
//   RPCS3_CPU_PROFILE_START_FLIP=4800   Begin CPU sampling after the first progress report at or beyond this flip
//   RPCS3_FRAME_TIMING=1   Collect per-flip RSX phase timings (waits skips per-draw and per-retry timers)
//   RPCS3_FRAME_TIMING=readback   Also observe queue-prefix completion before framebuffer copies
//   RPCS3_DIRECT_SUBMIT_DRAWS=256   Submit pending direct-renderer commands after this many draws
//   RPCS3_PACKET_TIMEOUT_MS=60000   Maximum time to wait for an individual frame
//   RPCS3_SPU_PROFILE_START_FLIP=3340   Collect SPU dispatch counters from this flip onward
//   RPCS3_SPU_RESERVATION_TRACE_US=100  Trace SPU reservation waits at least this long when SPU profiling starts
//   RPCS3_SPURS_JOB_CHAIN_HLE=0   Run the firmware job-chain constructor through guest AOT
//   RPCS3_SPURS_HANDLER_HLE=1      Use the host PPU scheduler for resource-backed SPURS
//   RPCS3_SPURS_FIRMWARE_AOT=1     Use the offline firmware provider for cellSpurs exports
//   RPCS3_FIBER_CONTEXT_HLE=0     Execute Cell Fiber context routines through guest AOT
//   RPCS3_SPU_SINGLE_BLOCK=1   Dispatch one compiled SPU entry at a time for fault isolation
//   RPCS3_DIRECT_BIND_CACHE=1   Reuse direct-renderer WebGPU bind groups
//   RPCS3_SPU_WGSL_MIN_PREFIX=32   Minimum guaranteed GPU instructions per dispatch (0 disables filtering)
//   RPCS3_SPU_MLAA_MODE=verify|hle|edges|runs|compact|verify-compact|transpose|verify-transpose   Verify or select native MLAA stages
//   RPCS3_SPU_MLAA_MODE=hle-no-transpose   Compare combined HLE with the transpose left in AOT
//   RPCS3_PPU_JIT=1   RPCS3_PPU_JIT_THRESHOLD=64   RPCS3_PPU_JIT_CAPACITY=65536
//   RPCS3_WATCH_ADDRESS / RPCS3_TRACE_PC / RPCS3_TRACE_DELAY_PC / RPCS3_TRACE_DELAY_MS / RPCS3_DEBUG_ADDRESSES=a,b
//   RPCS3_WATCH_START_FLIP=4601   Begin memory-write diagnostics at the requested flip
//   RPCS3_WATCH_SPU_DMA_EA=0x13200000   Watch SPU DMA independently of PPU tracing
//   RPCS3_WATCH_SPU_DMA_LSA=0x3bf20   Resolve transfers covering a local-store word
//   RPCS3_CAPTURE_SPU_FAULT=1 RPCS3_CAPTURE_SPU_DMA=fault.ls   Dump local store on DMA mapping or AOT continuation failure
//   RPCS3_WATCH_SPU_FAULT_EA=0x135d0a18,0x135d0b98   Report completed SPU DMA accesses to selected words on a fault
//   RPCS3_CAPTURE_SPU_PUT_TRANSITION=BEFORE:AFTER[:PC]   Capture a watched word change, optionally at a specific PUT instruction
//   RPCS3_CAPTURE_SPU_PUT_PC=PC   Capture a watched DMA PUT only at the supplied SPU instruction
//   RPCS3_CAPTURE_SPU_PUT_WORD=WORD   Also require the value written at the watched address
//   RPCS3_WATCH_PPU_DESCRIPTOR_PUBLISH=PC:GPR:OFFSET[:SOURCE_STACK_OFFSET]   Sample the destination and optional copy source
//   RPCS3_DESCRIPTOR_WATCH_START_FLIP=N   Arm the descriptor timeline at the requested guest flip
//   RPCS3_TRACE_SPU_DMA_RANGE=START:END[:SIZE[:LR]]   With live SPU capture, log the first 256 matching transfers
//   RPCS3_CAPTURE_SPU_ENTRY=1 with RPCS3_CAPTURE_SPU_DMA, RPCS3_WATCH_SPU_LS and RPCS3_CAPTURE_SPU_DMA_OPCODE
//   RPCS3_CAPTURE_SPU_EVENT_WAIT=1 captures the first blocking event read at RPCS3_WATCH_SPU_LS.
//   RPCS3_CAPTURE_SPU_CALL=1 uses the same selectors and saves the entry and return snapshots in that order
//   RPCS3_CAPTURE_SPU_CALL_SKIP=N skips N matching call entries after the watch is armed
//   RPCS3_CAPTURE_SPU_CALL_GPR=8:1280   Require the preferred lane of r8 to equal 1280
//   RPCS3_CAPTURE_SPU_CALL_GPR=10:0x200:0x200   Match only the specified register bits
//   RPCS3_CAPTURE_SPU_CALL_GPR=10:32:0xffffff,11:5120   Require both filters to match
//   RPCS3_CAPTURE_SPU_CALL_LS=3:-32:0x0ab00af4   Match a local-store word addressed by a GPR plus offset
//   RPCS3_CAPTURE_SPU_CALL_LS=5:2768:0x001d1c30:0x00ffffff   Match masked bits of a local-store word
//   RPCS3_CAPTURE_SPU_CALL_LS=3:-20:0x0009ff0d:0x00ffffff:2800   Follow a local-store pointer and match masked bits
//   RPCS3_CAPTURE_SPU_CALL_RETURN=0x3bf20:0x211f34:0xffffff   Match a local-store word at return
//   Append :changed to require that the masked word differs from the call entry
//   RPCS3_CAPTURE_MLAA_FRAMEBUFFER=/tmp/frame.bgra  Capture paired 1280×720 download and upload pixels
//   RPCS3_MLAA_SYNC_SPU_CAPTURE=1  Keep the framebuffer containing the matching SPU call or watched PUT
//   RPCS3_MLAA_VERIFY_BUNDLE=/local-aot/mlaa.json   Compare the live framebuffer with the offline WebGPU pass
//   RPCS3_MLAA_CAPTURE_START=N  Start looking for the paired transfers after N rendered frames
//   RPCS3_INPUT_TRACE=/path/trace.json   frame-indexed pad states recorded on play.html
//   RPCS3_TRACE_PAD_DELIVERY=1   record the first guest response to each scheduled input
//   RPCS3_SAVE_STATE=1   Save the guest state at the end of a successful replay
//   RPCS3_EXPORT_REPLAY_STATE=/path/checkpoint.SAVESTAT.zst   Export the input checkpoint from browser storage for desktop replay
//   RPCS3_EXPORT_REPLAY_SOURCE=/opfs/path   Export a checkpoint dependency in place of the input checkpoint
//   RPCS3_EXPORT_REPLAY_TROPHIES=/path/trophy   Export trophy metadata referenced by the checkpoint
//   RPCS3_RESET_OPFS_INSTALL_DATA=1   Remove installed trophy and temporary game data before a fresh boot
//   RPCS3_STALL_TIMEOUT_MS=30000   Stop if the guest flip counter stops increasing
//   RPCS3_STARTUP_TIMEOUT_MS=90000   Allow extra time before the first flip
import { readFileSync } from "node:fs";
import { mkdir, open, readFile, writeFile } from "node:fs/promises";
import { homedir } from "node:os";
import path from "node:path";
import { gzipSync } from "node:zlib";
import { hardwareChromeArgs, useChromeShm } from "./chrome-gpu.mjs";
import { checkpointPreview } from "./replay-checkpoint.mjs";
import { chromium } from "playwright";
import { PNG } from "pngjs";
import { matchesSpuCallCapture, parseDescriptorWatchStartFlip, parsePpuDescriptorPublish, parseSpuCallLsFilter, parseSpuCallRegisterFilters,
  parseSpuCallReturnFilters, parseSpuPutTransition } from "./spu-capture-options.mjs";

// Local AOT fixtures are fetched from the web server, even when supplied as
// origin-relative URLs. Other absolute paths refer to the emulator filesystem.
const target = process.argv[2]?.replace(/^\/(?=local-aot\/)/, "");
if (!target) {
  process.stderr.write("usage: run-hardware-acceptance.mjs <fixtures/x.elf | /opfs/games/x.iso> [report.json]\n");
  process.exit(2);
}
const outputPath = process.argv[3] ? path.resolve(process.argv[3]) : undefined;
const env = process.env;
const profilePath = env.RPCS3_CHROME_PROFILE || path.join(homedir(), ".cache", "rpcs3-web-chrome-profile");
const baseURL = env.RPCS3_WEB_URL || "https://rpcs3.appmana.com";
const headed = env.RPCS3_HEADED === "1";
const untilDraw = env.RPCS3_UNTIL_DRAW === "1";
// Until-draw runs keep going up to the cap unless a smaller frame budget is given explicitly. A
// commercial title spends thousands of flips on its logos, boot and intro before it reaches
// gameplay — LittleBigPlanet 2's first heavy frame is around flip 3500 — so a performance run needs
// a budget well past that to have a gameplay window at all.
const frames = Math.max(1, Math.min(20_000, Number(env.RPCS3_FRAMES) || (untilDraw ? 3600 : 1)));
const presentationHashFrame = env.RPCS3_PRESENTATION_HASH_FRAME === undefined ? undefined : Number(env.RPCS3_PRESENTATION_HASH_FRAME);
if (presentationHashFrame !== undefined && (!Number.isInteger(presentationHashFrame) || presentationHashFrame < 1 || presentationHashFrame > frames)) {
  throw new Error("RPCS3_PRESENTATION_HASH_FRAME must be within the replay window");
}
const renderEvery = Math.max(1, Number(env.RPCS3_RENDER_EVERY) || 1);
const timeoutMs = Math.max(5_000, Number(env.RPCS3_TIMEOUT_MS) || 120_000);
const width = Number(env.RPCS3_WIDTH) || 1280;
const height = Number(env.RPCS3_HEIGHT) || 720;
const packetFixturePath = env.RPCS3_PACKET_FIXTURE ? path.resolve(env.RPCS3_PACKET_FIXTURE) : undefined;
const captureRgba = env.RPCS3_CAPTURE_RGBA === "1";
const captureShaders = env.RPCS3_CAPTURE_SHADERS === "1";
const readback = env.RPCS3_READBACK ? env.RPCS3_READBACK === "1" : Boolean(packetFixturePath || captureRgba);
const cpuProfilePath = env.RPCS3_CPU_PROFILE ? path.resolve(env.RPCS3_CPU_PROFILE) : undefined;
const cpuSamplingIntervalUs = Math.max(1_000, Math.min(100_000, Number(env.RPCS3_CPU_INTERVAL_US) || 10_000));
const cpuProfileStartFlip = Number(env.RPCS3_CPU_PROFILE_START_FLIP ?? 0);
if (!Number.isSafeInteger(cpuProfileStartFlip) || cpuProfileStartFlip < 0) throw new Error("Invalid CPU profile start flip");
const tracePath = env.RPCS3_TRACE ? path.resolve(env.RPCS3_TRACE) : undefined;
const coreVariant = ["release", "profile", "jspi", "profile-jspi"].includes(env.RPCS3_CORE) ? env.RPCS3_CORE : "auto";
const inputTrace = env.RPCS3_INPUT_TRACE ? JSON.parse(await readFile(path.resolve(env.RPCS3_INPUT_TRACE), "utf8")).entries : undefined;
const spuDmaCapturePath = env.RPCS3_CAPTURE_SPU_DMA;
const mlaaFramebufferCapturePath = env.RPCS3_CAPTURE_MLAA_FRAMEBUFFER;
const mlaaSyncSpuCapture = env.RPCS3_MLAA_SYNC_SPU_CAPTURE === "1";
const mlaaVerifyBundle = env.RPCS3_MLAA_VERIFY_BUNDLE;
const directSubmitDraws = Number(env.RPCS3_DIRECT_SUBMIT_DRAWS ?? 0);
if (!Number.isInteger(directSubmitDraws) || directSubmitDraws < 0 || directSubmitDraws > 0xffffffff) {
  throw new RangeError("RPCS3_DIRECT_SUBMIT_DRAWS must be an unsigned draw count");
}
if (mlaaVerifyBundle && !mlaaFramebufferCapturePath) throw new Error("MLAA verification requires a paired framebuffer capture");
const captureSpuLive = env.RPCS3_CAPTURE_SPU_LIVE === "1";
// Match a write of CAPTURE_SPU_DMA_OPCODE to WATCH_SPU_LS at an AOT block boundary.
const captureSpuLsWrite = env.RPCS3_CAPTURE_SPU_LS_WRITE === "1";
if (captureSpuLsWrite) {
  const address = Number(env.RPCS3_WATCH_SPU_LS);
  const value = Number(env.RPCS3_CAPTURE_SPU_DMA_OPCODE);
  if (!spuDmaCapturePath || !Number.isInteger(address) || address < 0 || address >= 0x40000 || address % 4 ||
      !Number.isInteger(value) || value < 0 || value > 0xffffffff) {
    throw new Error("RPCS3_CAPTURE_SPU_LS_WRITE requires a capture path, aligned RPCS3_WATCH_SPU_LS and unsigned RPCS3_CAPTURE_SPU_DMA_OPCODE");
  }
}
const spuDmaTraceRange = env.RPCS3_TRACE_SPU_DMA_RANGE?.split(":").map(Number);
if (spuDmaTraceRange) {
  const [start, end, size = 0, lr = 0] = spuDmaTraceRange;
  if (!captureSpuLive || ![2, 3, 4].includes(spuDmaTraceRange.length) || !spuDmaTraceRange.every(Number.isInteger) ||
    start < 0 || end <= start || end > 0xffffffff || size < 0 || size > 0x4000 || lr < 0 || lr >= 0x40000 || lr % 4) {
    throw new Error("RPCS3_TRACE_SPU_DMA_RANGE requires live capture and a valid START:END[:SIZE[:LR]] range");
  }
}
const captureSpuEntry = env.RPCS3_CAPTURE_SPU_ENTRY === "1";
const captureSpuCall = env.RPCS3_CAPTURE_SPU_CALL === "1";
if (mlaaSyncSpuCapture && (!mlaaFramebufferCapturePath || (!captureSpuCall && env.RPCS3_CAPTURE_SPU_PUT_PC === undefined))) {
  throw new Error("RPCS3_MLAA_SYNC_SPU_CAPTURE requires framebuffer capture and an SPU call or watched PUT selector");
}
const captureSpuCallSkip = Number(env.RPCS3_CAPTURE_SPU_CALL_SKIP ?? 0);
const captureSpuCallRegisters = env.RPCS3_CAPTURE_SPU_CALL_GPR === undefined
  ? undefined : parseSpuCallRegisterFilters(env.RPCS3_CAPTURE_SPU_CALL_GPR);
const captureSpuCallLs = env.RPCS3_CAPTURE_SPU_CALL_LS === undefined
  ? undefined : parseSpuCallLsFilter(env.RPCS3_CAPTURE_SPU_CALL_LS);
const captureSpuCallReturns = env.RPCS3_CAPTURE_SPU_CALL_RETURN === undefined
  ? undefined : parseSpuCallReturnFilters(env.RPCS3_CAPTURE_SPU_CALL_RETURN);
if (captureSpuCallReturns && !captureSpuCall) {
  throw new Error("RPCS3_CAPTURE_SPU_CALL_RETURN requires RPCS3_CAPTURE_SPU_CALL=1");
}
if (captureSpuCallLs && !captureSpuCall) {
  throw new Error("RPCS3_CAPTURE_SPU_CALL_LS requires RPCS3_CAPTURE_SPU_CALL=1");
}
if (captureSpuCallRegisters && !captureSpuCall) {
  throw new Error("RPCS3_CAPTURE_SPU_CALL_GPR requires RPCS3_CAPTURE_SPU_CALL=1");
}
if (!Number.isInteger(captureSpuCallSkip) || captureSpuCallSkip < 0 || captureSpuCallSkip > 0xffffff) {
  throw new Error("RPCS3_CAPTURE_SPU_CALL_SKIP must be an integer from 0 through 16777215");
}
if ((captureSpuEntry || captureSpuCall) && (!spuDmaCapturePath || !env.RPCS3_WATCH_SPU_LS || !env.RPCS3_CAPTURE_SPU_DMA_OPCODE)) {
  throw new Error("SPU entry and call capture require RPCS3_CAPTURE_SPU_DMA, RPCS3_WATCH_SPU_LS and RPCS3_CAPTURE_SPU_DMA_OPCODE");
}
const captureSpuFault = env.RPCS3_CAPTURE_SPU_FAULT === "1";
const captureSpuEventWait = env.RPCS3_CAPTURE_SPU_EVENT_WAIT === "1";
if (captureSpuEventWait) {
  const pc = Number(env.RPCS3_WATCH_SPU_LS);
  if (!spuDmaCapturePath || !Number.isInteger(pc) || pc < 0 || pc >= 0x40000 || pc % 4 ||
      captureSpuLive || captureSpuFault || captureSpuEntry || captureSpuCall || captureSpuLsWrite) {
    throw new Error("SPU event wait capture requires a capture path, an aligned RPCS3_WATCH_SPU_LS PC and no other capture mode");
  }
}
const watchSpuDmaAddress = env.RPCS3_WATCH_SPU_DMA_EA === undefined ? undefined : Number(env.RPCS3_WATCH_SPU_DMA_EA);
const captureSpuPutPc = env.RPCS3_CAPTURE_SPU_PUT_PC === undefined ? undefined : Number(env.RPCS3_CAPTURE_SPU_PUT_PC);
const captureSpuPutWord = env.RPCS3_CAPTURE_SPU_PUT_WORD === undefined ? undefined : Number(env.RPCS3_CAPTURE_SPU_PUT_WORD);
if (captureSpuPutWord !== undefined && (captureSpuPutPc === undefined || !Number.isInteger(captureSpuPutWord) ||
  captureSpuPutWord < 0 || captureSpuPutWord > 0xffffffff)) {
  throw new Error("RPCS3_CAPTURE_SPU_PUT_WORD requires an unsigned 32-bit word and RPCS3_CAPTURE_SPU_PUT_PC");
}
if (captureSpuPutPc !== undefined && (!spuDmaCapturePath || !captureSpuLive || watchSpuDmaAddress === undefined ||
  !Number.isInteger(captureSpuPutPc) || captureSpuPutPc < 0 || captureSpuPutPc >= 0x40000 || captureSpuPutPc % 4)) {
  throw new Error("RPCS3_CAPTURE_SPU_PUT_PC requires an aligned SPU PC, RPCS3_CAPTURE_SPU_DMA, RPCS3_CAPTURE_SPU_LIVE and RPCS3_WATCH_SPU_DMA_EA");
}
if (captureSpuPutPc !== undefined && (captureSpuEntry || captureSpuCall || captureSpuFault ||
  env.RPCS3_WATCH_SPU_LS !== undefined || env.RPCS3_CAPTURE_SPU_DMA_OPCODE !== undefined || env.RPCS3_CAPTURE_SPU_PUT_TRANSITION !== undefined)) {
  throw new Error("RPCS3_CAPTURE_SPU_PUT_PC requires a live DMA address watch without another SPU capture selector");
}
const watchSpuDmaLs = env.RPCS3_WATCH_SPU_DMA_LSA === undefined ? undefined : Number(env.RPCS3_WATCH_SPU_DMA_LSA);
if (watchSpuDmaLs !== undefined &&
    (watchSpuDmaAddress !== undefined || !Number.isInteger(watchSpuDmaLs) || watchSpuDmaLs < 0 || watchSpuDmaLs >= 0x40000 || watchSpuDmaLs % 4)) {
  throw new Error("RPCS3_WATCH_SPU_DMA_LSA requires an aligned local-store address and excludes RPCS3_WATCH_SPU_DMA_EA");
}
if (watchSpuDmaAddress !== undefined &&
    (!Number.isInteger(watchSpuDmaAddress) || watchSpuDmaAddress <= 0 || watchSpuDmaAddress > 0xfffffffc || watchSpuDmaAddress % 4)) {
  throw new Error("RPCS3_WATCH_SPU_DMA_EA requires an aligned guest address");
}
const watchSpuFaultEas = env.RPCS3_WATCH_SPU_FAULT_EA?.split(",").map(Number) ?? [];
const captureDescriptorHistory = env.RPCS3_CAPTURE_DESCRIPTOR_HISTORY === "1";
const descriptorTrace = captureSpuFault || captureDescriptorHistory;
const watchPpuDescriptorPublish = parsePpuDescriptorPublish(env.RPCS3_WATCH_PPU_DESCRIPTOR_PUBLISH, descriptorTrace, watchSpuFaultEas);
const descriptorWatchStartFlip = parseDescriptorWatchStartFlip(env.RPCS3_DESCRIPTOR_WATCH_START_FLIP, watchSpuFaultEas);
const captureSpuPutTransition = parseSpuPutTransition(env.RPCS3_CAPTURE_SPU_PUT_TRANSITION);
if (captureSpuPutTransition && (!spuDmaCapturePath || !watchSpuFaultEas.length || captureSpuPutPc !== undefined)) {
  throw new Error("RPCS3_CAPTURE_SPU_PUT_TRANSITION requires a capture path and watched addresses. Specify its PC as BEFORE:AFTER:PC");
}
if (watchSpuFaultEas.length && ((!descriptorTrace && !captureSpuPutTransition) || watchSpuFaultEas.length > 8 ||
  watchSpuFaultEas.some(ea => !Number.isInteger(ea) || ea <= 0 || ea > 0xfffffffc || ea % 4) ||
  new Set(watchSpuFaultEas).size !== watchSpuFaultEas.length)) {
  throw new Error("RPCS3_WATCH_SPU_FAULT_EA requires descriptor history, fault or PUT transition capture, and up to eight distinct aligned guest addresses");
}
if (spuDmaCapturePath && !captureSpuLive && !captureSpuLsWrite && !captureSpuFault && !captureSpuEventWait && !captureSpuPutTransition &&
  (!env.RPCS3_WATCH_SPU_LS || !env.RPCS3_CAPTURE_SPU_DMA_OPCODE)) {
  throw new Error("RPCS3_CAPTURE_SPU_DMA requires a capture mode or both RPCS3_WATCH_SPU_LS and RPCS3_CAPTURE_SPU_DMA_OPCODE");
}
const completion = env.RPCS3_COMPLETION || (target.endsWith("web_dispatch_conformance.self") ? "dispatch" : "frame");
const expectedVerdict = env.RPCS3_EXPECTED_VERDICT || (target.endsWith("web_dispatch_conformance.self") ? "76ec98ba0e352b1c" : undefined);
const isDispatch = completion === "dispatch";
const stallMs = isDispatch ? 0 : Math.max(0, Number(env.RPCS3_STALL_TIMEOUT_MS) || 0);
const startupMs = Math.max(1, Number(env.RPCS3_STARTUP_TIMEOUT_MS) || 90_000);
const runOptions = {
  presentationHashFrame,
  completion,
  expectedVerdict,
  dispatchTimeoutMs: timeoutMs,
  frames,
  untilDraw,
  renderEvery,
  timeoutMs,
  packetTimeoutMs: Number(env.RPCS3_PACKET_TIMEOUT_MS) || undefined,
  progressEvery: Number(env.RPCS3_PROGRESS_EVERY) || (stallMs ? 30 : 0),
  render: !isDispatch && env.RPCS3_RENDERER !== "null",
  renderer: (isDispatch || env.RPCS3_RENDERER === "null") ? "null" : "webgpu",
  directRenderer: env.RPCS3_DIRECT_RENDERER === undefined ? undefined : env.RPCS3_DIRECT_RENDERER === "1",
  presentationYield: env.RPCS3_PRESENTATION_YIELD,
  saveState: env.RPCS3_SAVE_STATE === "1",
  bindGroupCache: env.RPCS3_DIRECT_BIND_CACHE === undefined ? undefined : env.RPCS3_DIRECT_BIND_CACHE === "1",
  captureEvery: env.RPCS3_CAPTURE_EVERY ? Number(env.RPCS3_CAPTURE_EVERY) : undefined,
  width,
  height,
  readback,
  captureRgba,
  captureShaders,
  capturePacketFixture: Boolean(packetFixturePath),
  ppuAotBundle: env.RPCS3_NO_PPU_AOT === "1" ? null : env.RPCS3_PPU_AOT_BUNDLE || undefined,
  strictAot: env.RPCS3_STRICT_AOT === undefined ? undefined : env.RPCS3_STRICT_AOT === "1",
  prxAotIndex: env.RPCS3_PRX_AOT_INDEX,
  ppuExecInventory: env.RPCS3_PPU_EXEC_INVENTORY,
  ppuBackend: process.env.RPCS3_PPU_BACKEND || undefined,
  ppuFailClosed: process.env.RPCS3_PPU_FAIL_CLOSED === undefined ? undefined : process.env.RPCS3_PPU_FAIL_CLOSED === "1",
  ppuReturnDispatch: env.RPCS3_PPU_RETURN_DISPATCH === undefined ? undefined : env.RPCS3_PPU_RETURN_DISPATCH === "1",
  ppuInlineWrites: env.RPCS3_PPU_INLINE_WRITES === undefined ? true : env.RPCS3_PPU_INLINE_WRITES === "1",
  ppuInlineReads: env.RPCS3_PPU_INLINE_READS === undefined ? undefined : env.RPCS3_PPU_INLINE_READS === "1",
  wasmRegions: env.RPCS3_PPU_WASM_REGIONS === undefined ? undefined : env.RPCS3_PPU_WASM_REGIONS === "1",
  autoRecomp: env.RPCS3_AUTO_RECOMP === undefined ? undefined : env.RPCS3_AUTO_RECOMP === "1",
  spuAotBundle: process.env.RPCS3_SPU_AOT_BUNDLE || undefined,
  spuWgsl: env.RPCS3_SPU_WGSL === "1",
  spuMlaaMode: env.RPCS3_SPU_MLAA_MODE || "hle",
  gpuMlaa: true,
  spursJobChainHle: env.RPCS3_SPURS_JOB_CHAIN_HLE === "0" ? false : undefined,
  // Opt-in until its job-completion signalling is fixed: with it on, cold
  // LBP2 loses an SPU job wakeup (stall ~flip 4697 / bogus DMA ~flip 3511).
  spursHandlerHle: env.RPCS3_SPURS_HANDLER_HLE === "1",
  // Guest ranges (ADDR:SIZE,...) dumped verbatim from the Wasm heap when an
  // SPU fault capture exists, e.g. RPCS3_FAULT_GUEST_DUMP=0x135d0000:0x2000.
  faultGuestRanges: env.RPCS3_FAULT_GUEST_DUMP
    ? env.RPCS3_FAULT_GUEST_DUMP.split(",").map((pair) => pair.split(":").map(Number))
    : undefined,
  spursFirmwareAot: env.RPCS3_SPURS_FIRMWARE_AOT === "1",
  fiberContextHle: env.RPCS3_FIBER_CONTEXT_HLE === "0" ? false : undefined,
  spuSingleBlock: env.RPCS3_SPU_SINGLE_BLOCK === "1",
  spuAotRegions: env.RPCS3_SPU_AOT_REGIONS !== "0",
  spuDispatchCache: env.RPCS3_SPU_DISPATCH_CACHE !== "0",
  spuExecutionSlices: env.RPCS3_SPU_EXECUTION_SLICES === "1",
  spuWgslMinPrefix: env.RPCS3_SPU_WGSL_MIN_PREFIX === undefined ? undefined : Number(env.RPCS3_SPU_WGSL_MIN_PREFIX),
  frameTiming: ["waits", "readback"].includes(env.RPCS3_FRAME_TIMING)
    ? env.RPCS3_FRAME_TIMING : env.RPCS3_FRAME_TIMING === "1",
  spuProfileStartFlip: env.RPCS3_SPU_PROFILE_START_FLIP === undefined ? undefined : Number(env.RPCS3_SPU_PROFILE_START_FLIP),
  spuReservationTraceUs: env.RPCS3_SPU_RESERVATION_TRACE_US === undefined ? undefined : Number(env.RPCS3_SPU_RESERVATION_TRACE_US),
  spuFallbackHistogram: env.RPCS3_SPU_FALLBACK_HIST === "1",
  spuInterpFallback: env.RPCS3_SPU_INTERP_FALLBACK === "1",
  spuDecoder: env.RPCS3_SPU_DECODER || undefined,
  ppuProfile: env.RPCS3_PPU_PROFILE === "1",
  ppuJit: env.RPCS3_PPU_JIT === undefined ? undefined : env.RPCS3_PPU_JIT === "1",
  ppuJitThreshold: Number(env.RPCS3_PPU_JIT_THRESHOLD) || undefined,
  ppuJitCapacity: Number(env.RPCS3_PPU_JIT_CAPACITY) || undefined,
  spuBlockSize: env.RPCS3_SPU_BLOCK_SIZE || undefined,
  spuLlvmWorkers: Number(env.RPCS3_SPU_LLVM_WORKERS) || undefined,
  recompMaxBlocksPerShard: Number(env.RPCS3_RECOMP_MAX_BLOCKS_PER_SHARD) || undefined,
  spuHotThreshold: Number(env.RPCS3_SPU_HOT_THRESHOLD) || undefined,
  spuWasmSelftestBase64: env.RPCS3_SPU_WASM_SELFTEST ? readFileSync(path.resolve(env.RPCS3_SPU_WASM_SELFTEST)).toString("base64") : undefined,
  diagnostics: env.RPCS3_DIAGNOSTICS === "1",
  dumpSurfaces: env.RPCS3_DUMP_SURFACES === "1",
  skipDraws: env.RPCS3_SKIP_DRAWS ? env.RPCS3_SKIP_DRAWS.split(",").flatMap((item) => { const [a, b] = item.split("-").map(Number); return b === undefined ? [a] : Array.from({ length: b - a + 1 }, (_, i) => a + i); }) : undefined,
  vertexDiagnostics: env.RPCS3_VERTEX_DIAGNOSTICS === "1",
  spuTraceRange: env.RPCS3_SPU_TRACE_RANGE ? env.RPCS3_SPU_TRACE_RANGE.split("-").map((value) => Number(value)) : undefined,
  tolerateRenderErrors: env.RPCS3_TOLERATE_RENDER_ERRORS !== "0",
  inputTrace,
  clockScale: env.RPCS3_CLOCK_SCALE ? Number(env.RPCS3_CLOCK_SCALE) : undefined,
  resolutionScale: env.RPCS3_RESOLUTION_SCALE ? Number(env.RPCS3_RESOLUTION_SCALE) : undefined,
  accurateSpuDma: env.RPCS3_ACCURATE_SPU_DMA ? env.RPCS3_ACCURATE_SPU_DMA === "1" : undefined,
  packetCaptureLevel: env.RPCS3_PACKET_CAPTURE_LEVEL ? Number(env.RPCS3_PACKET_CAPTURE_LEVEL) : undefined,
  pthreadPoolSize: env.RPCS3_POOL_SIZE ? Number(env.RPCS3_POOL_SIZE) : undefined,
  coreUrl: env.RPCS3_CORE_URL || (coreVariant === "auto" ? undefined : `./core/${coreVariant === "release" ? "" : coreVariant + "/"}rpcs3-web.mjs`),
  suspending: coreVariant === "auto" ? undefined : coreVariant.endsWith("jspi"),
  tracePc: env.RPCS3_TRACE_PC || undefined,
  traceDelayPc: env.RPCS3_TRACE_DELAY_PC ? Number(env.RPCS3_TRACE_DELAY_PC) : undefined,
  traceDelayMs: env.RPCS3_TRACE_DELAY_MS ? Number(env.RPCS3_TRACE_DELAY_MS) : undefined,
  watchAddress: env.RPCS3_WATCH_ADDRESS ? Number(env.RPCS3_WATCH_ADDRESS) : undefined,
  watchSpuDmaAddress,
  captureSpuPutPc,
  captureSpuPutWord,
  watchSpuDmaLs,
  watchStartFlip: env.RPCS3_WATCH_START_FLIP ? Number(env.RPCS3_WATCH_START_FLIP) : undefined,
  watchSpuLs: spuDmaCapturePath && env.RPCS3_WATCH_SPU_LS !== undefined ? Number(env.RPCS3_WATCH_SPU_LS) >>> 0 : undefined,
  watchSpuDmaSize: env.RPCS3_WATCH_SPU_DMA_SIZE ? Number(env.RPCS3_WATCH_SPU_DMA_SIZE) >>> 0 : undefined,
  captureSpuDmaOpcode: spuDmaCapturePath && env.RPCS3_CAPTURE_SPU_DMA_OPCODE !== undefined ? Number(env.RPCS3_CAPTURE_SPU_DMA_OPCODE) >>> 0 : undefined,
  captureSpuLive,
  captureSpuLsWrite,
  spuDmaTraceRange,
  captureSpuEntry,
  captureSpuEventWait,
  captureSpuCall,
  captureSpuCallSkip,
  captureSpuCallRegister: captureSpuCallRegisters?.[0],
  captureSpuCallRegister2: captureSpuCallRegisters?.[1],
  captureSpuCallLs,
  captureSpuCallReturn: captureSpuCallReturns?.[0],
  captureSpuCallReturn2: captureSpuCallReturns?.[1],
  mlaaCaptureStart: mlaaFramebufferCapturePath ? Number(env.RPCS3_MLAA_CAPTURE_START ?? 0) : undefined,
  mlaaSyncSpuCapture,
  mlaaVerifyBundle,
  directSubmitDraws,
  captureSpuFault,
  captureDescriptorHistory,
  watchSpuFaultEas,
  watchPpuDescriptorPublish,
  descriptorWatchStartFlip,
  captureSpuPutTransition,
  debugAddresses: env.RPCS3_DEBUG_ADDRESSES ? env.RPCS3_DEBUG_ADDRESSES.split(",").map((value) => Number(value)) : [],
  readColorBuffers: env.RPCS3_READ_COLOR_BUFFERS === "1",
  tracePadDelivery: env.RPCS3_TRACE_PAD_DELIVERY === "1",
  progressIntervalMs: 1_000,
};
// Same flags and rejection rule as playwright.gpu.config.ts / the GPU specs.
const chromeArgs = hardwareChromeArgs();
if (env.RPCS3_CHROME_HOST_RESOLVER_RULES) {
  chromeArgs.push(
    `--host-resolver-rules=${env.RPCS3_CHROME_HOST_RESOLVER_RULES}`,
    "--ignore-certificate-errors",
  );
}
const softwareAdapterPattern = /SwiftShader|llvmpipe|software|CPU/i;

const restoreSavestate = /\.SAVESTAT(?:\.zst)?$/i.test(target);
const replayStateExport = env.RPCS3_EXPORT_REPLAY_STATE;
const replayStateExportSource = env.RPCS3_EXPORT_REPLAY_SOURCE ?? target;
const replayTrophyExport = env.RPCS3_EXPORT_REPLAY_TROPHIES;
if (replayStateExport && (!replayStateExportSource.startsWith("/opfs/") || (!env.RPCS3_EXPORT_REPLAY_SOURCE && !restoreSavestate))) {
  throw new Error("Replay export requires an OPFS savestate target or an explicit RPCS3_EXPORT_REPLAY_SOURCE");
}
const chromeShm = useChromeShm({ checkpoint: restoreSavestate, override: env.RPCS3_CHROME_SHM });
const launchStart = performance.now();
const context = await chromium.launchPersistentContext(profilePath, {
  executablePath: env.RPCS3_CHROME_PATH || "/usr/bin/google-chrome",
  headless: !headed,
  ...(chromeShm ? { ignoreDefaultArgs: ["--disable-dev-shm-usage"] } : {}),
  args: chromeArgs,
});
const launchedAt = performance.now();
let workerProfiler;
let cpuProfileClock;
let cpuProfileStart;
let cpuProfileActualStartFlip;
let traceSession;
let traceComplete;

function startCpuProfile(flip) {
  cpuProfileActualStartFlip = flip;
  cpuProfileStart = workerProfiler.start();
  return cpuProfileStart;
}

async function finishCpuProfile() {
  if (!workerProfiler || !cpuProfileStart) return;
  const profiler = workerProfiler;
  workerProfiler = undefined;
  await cpuProfileStart;
  await writeCpuProfiles(await profiler.stop(), cpuProfilePath, cpuSamplingIntervalUs, cpuProfileClock);
}

async function stopTrace() {
  if (!traceSession || !traceComplete) return;
  await traceSession.send("Tracing.end");
  const { stream } = await traceComplete;
  let trace = "";
  while (true) {
    const chunk = await traceSession.send("IO.read", { handle: stream });
    trace += chunk.data;
    if (chunk.eof) break;
  }
  await traceSession.send("IO.close", { handle: stream });
  await mkdir(path.dirname(tracePath), { recursive: true });
  await writeFile(tracePath, trace);
  traceSession = undefined;
  traceComplete = undefined;
}

try {
  const page = context.pages()[0] ?? await context.newPage();
  const browserConsole = [];
  const gameplayStartFlip = Number(env.RPCS3_GAMEPLAY_START_FLIP);
  const preview = env.RPCS3_REPLAY_MODE === "quick"
    ? checkpointPreview(gameplayStartFlip, Number(env.RPCS3_GAMEPLAY_END_FLIP ?? frames), Number(env.RPCS3_GAMEPLAY_ANCHOR_DPF) || 300)
    : undefined;
  const measureCpuPressure = process.platform === "linux" && Number.isSafeInteger(gameplayStartFlip) && gameplayStartFlip > 0;
  let hostCpuAffinity;
  if (measureCpuPressure) {
    try {
      hostCpuAffinity = readFileSync("/proc/self/status", "utf8").match(/^Cpus_allowed_list:\s*(\S+)/m)?.[1];
    } catch {
      // The runner can also be used without a mounted procfs.
    }
  }
  let pressureBeforeGameplay;
  let pressureDuringGameplay;
  let onProgress;
  let startup;
  let firstEstimateTimeMs;
  let mlaaVerification;
  let presentationHash;
  page.on("response", (response) => {
    if (response.status() < 400) return;
    const line = `[http ${response.status()}] ${response.url()}`;
    if (browserConsole.length < 2_000) browserConsole.push(line);
    process.stderr.write(`${line}\n`);
  });
  page.on("console", (message) => {
    const messageText = message.text();
    const frameHashMarker = "[rpcs3-frame-hash] ";
    if (messageText.startsWith(frameHashMarker)) {
      presentationHash = JSON.parse(messageText.slice(frameHashMarker.length));
    }
    const mlaaResult = /^RPCS3 MLAA GPU verification (\d+) RGB pixel mismatches out of (\d+)(?: ([a-f0-9]{64}))?(?: (\d+))?$/.exec(messageText);
    if (mlaaResult) mlaaVerification = {
      rgbMismatches: Number(mlaaResult[1]), pixels: Number(mlaaResult[2]), sha256: mlaaResult[3],
      waitMs: mlaaResult[4] === undefined ? undefined : Number(mlaaResult[4]),
    };
    if (messageText.startsWith("[rpcs3-startup] ")) {
      startup = JSON.parse(messageText.slice("[rpcs3-startup] ".length));
      if (preview) process.stderr.write(`[checkpoint] guest boot completed in ${Math.round(performance.now())} ms, waiting for 3D draws\n`);
    }
    const progress = messageText.startsWith("[rpcs3-progress]");
    if (progress && workerProfiler && !cpuProfileStart && cpuProfileStartFlip) {
      const flip = Number(messageText.match(/\bflip=(\d+)/)?.[1]);
      if (flip >= cpuProfileStartFlip) startCpuProfile(flip).catch(() => {});
    }
    if (progress) onProgress?.(messageText);
    const estimate = progress && preview?.(messageText, performance.now());
    if (estimate) {
      firstEstimateTimeMs ??= performance.timeOrigin + performance.now();
      process.stderr.write(`[checkpoint estimate] ${estimate.fps.toFixed(2)} FPS over ${estimate.count} flips through ${estimate.flip}, validation pending\n`);
    }
    const watchWrite = /(?:PPU memory watch write:|SPU DMA memory watch: .*direction=PUT)/.test(messageText);
    const received = progress || watchWrite ? ` receivedMs=${Math.round(performance.now())}` : "";
    const flip = measureCpuPressure && progress ? messageText.match(/^\[rpcs3-progress\] flip=(\d+)/)?.[1] : undefined;
    if (flip !== undefined) {
      try {
        const total = readFileSync("/proc/pressure/cpu", "utf8").match(/^some .* total=(\d+)/m)?.[1];
        if (total !== undefined) {
          const sample = { flip: Number(flip), hostMs: performance.now(), stalledUs: Number(total) };
          if (sample.flip < gameplayStartFlip) pressureBeforeGameplay = sample;
          else pressureDuringGameplay = sample;
        }
      } catch {
        // PSI is unavailable in some Linux environments.
      }
    }
    const line = `[${message.type()}] ${messageText}${received}`;
    if (browserConsole.length < 2_000) browserConsole.push(line);
    if (message.type() === "error" || progress) process.stderr.write(`${line}\n`);
  });
  page.on("pageerror", (error) => {
    const line = `[pageerror] ${error.stack || error.message}`;
    browserConsole.push(line);
    process.stderr.write(`${line}\n`);
  });

  if (tracePath) {
    traceSession = await context.newCDPSession(page);
    traceComplete = new Promise((resolve) => traceSession.once("Tracing.tracingComplete", resolve));
    await traceSession.send("Tracing.start", {
      transferMode: "ReturnAsStream",
      traceConfig: {
        recordMode: "recordContinuously",
        includedCategories: ["toplevel", "v8", "v8.execute", "v8.wasm", "disabled-by-default-v8.cpu_profiler", "disabled-by-default-v8.cpu_profiler.hires"],
      },
    });
  }

  await page.goto(`${baseURL}/runtime.html`, { waitUntil: "domcontentloaded" });
  if (replayStateExport) {
    const source = await page.evaluateHandle(async parts => {
      let directory = await navigator.storage.getDirectory();
      const filename = parts.pop();
      for (const part of parts) directory = await directory.getDirectoryHandle(part);
      return (await directory.getFileHandle(filename)).getFile();
    }, replayStateExportSource.slice("/opfs/".length).split("/"));
    const bytes = await source.evaluate(file => file.size);
    console.error(`Exporting ${bytes} bytes from ${replayStateExportSource}`);
    const destination = await open(replayStateExport, "wx");
    try {
      const chunkSize = 4 * 1024 * 1024;
      for (let offset = 0; offset < bytes; offset += chunkSize) {
        const encoded = await source.evaluate(async (file, [start, end]) => {
          const chunk = new Uint8Array(await file.slice(start, end).arrayBuffer());
          let binary = "";
          for (let i = 0; i < chunk.length; i += 8192) binary += String.fromCharCode(...chunk.subarray(i, i + 8192));
          return btoa(binary);
        }, [offset, offset + chunkSize]);
        await destination.writeFile(Buffer.from(encoded, "base64"));
      }
    } finally {
      await destination.close();
      await source.dispose();
    }
    console.error(`Exported ${replayStateExportSource} to ${replayStateExport}`);
  }
  if (replayTrophyExport) {
    const files = await page.evaluate(async () => {
      let directory = await navigator.storage.getDirectory();
      for (const part of ["rpcs3", "dev_hdd0", "home", "00000001", "trophy"]) {
        directory = await directory.getDirectoryHandle(part);
      }
      const metadata = [];
      for await (const [name, title] of directory.entries()) {
        if (title.kind !== "directory") continue;
        for (const filename of ["TROPUSR.DAT", "TROPCONF.SFM"]) {
          try {
            const file = await (await title.getFileHandle(filename)).getFile();
            metadata.push({ name, filename, bytes: Array.from(new Uint8Array(await file.arrayBuffer())) });
          } catch (error) {
            if (error.name !== "NotFoundError") throw error;
          }
        }
      }
      return metadata;
    });
    for (const { name, filename, bytes } of files) {
      const title = path.join(replayTrophyExport, name);
      await mkdir(title, { recursive: true });
      await writeFile(path.join(title, filename), Uint8Array.from(bytes), { flag: "wx" });
    }
    console.error(`Exported ${files.length} trophy metadata files to ${replayTrophyExport}`);
  }
  // WebGPU adapter acquisition is occasionally refused while another browser
  // instance is tearing down; probe it before booting and retry with reloads.
  let capabilities;
  for (let attempt = 1; attempt <= 5; attempt += 1) {
    capabilities = await page.evaluate(async () => {
      const adapter = await navigator.gpu?.requestAdapter({ powerPreference: "high-performance" }) ?? await navigator.gpu?.requestAdapter();
      const info = adapter?.info ?? {};
      return {
        crossOriginIsolated,
        sharedArrayBuffer: typeof SharedArrayBuffer === "function",
        webGpu: Boolean(adapter),
        adapter: adapter ? { vendor: info.vendor || "", architecture: info.architecture || "", device: info.device || "", description: info.description || "", isFallbackAdapter: Boolean(info.isFallbackAdapter), features: [...adapter.features].sort() } : undefined,
        userAgent: navigator.userAgent,
        hardwareConcurrency: navigator.hardwareConcurrency,
      };
    });
    if (capabilities.webGpu) break;
    process.stderr.write(`WebGPU adapter unavailable (attempt ${attempt}); reloading\n`);
    await page.waitForTimeout(1_000);
    await page.reload({ waitUntil: "domcontentloaded" });
  }
  const adapterIdentity = capabilities.adapter
    ? [capabilities.adapter.vendor, capabilities.adapter.architecture, capabilities.adapter.device, capabilities.adapter.description].filter(Boolean).join(" \u00b7 ")
    : "";
  const softwareAdapter = !capabilities.webGpu || capabilities.adapter.isFallbackAdapter || softwareAdapterPattern.test(adapterIdentity);
  if (softwareAdapter && runOptions.render) {
    throw new Error(`hardware WebGPU adapter required, got ${JSON.stringify(capabilities.adapter ?? null)}`);
  }

  if (cpuProfilePath) {
    // Navigation and adapter retries can replace the renderer's CDP sessions.
    // Attach to the final document before it starts the emulator workers.
    const profilerSession = await context.newCDPSession(page);
    cpuProfileClock = await calibrateCpuProfileClock(profilerSession, page);
    workerProfiler = createWorkerProfiler(profilerSession, cpuSamplingIntervalUs);
    if (!cpuProfileStartFlip) await startCpuProfile(0);
    await page.exposeFunction("__rpcs3BeforeShutdown", finishCpuProfile);
  }

  const startedAt = Date.now();
  const runStarted = performance.now();
  const resetInstallData = env.RPCS3_RESET_OPFS_INSTALL_DATA === "1" && !restoreSavestate;
  const replay = page.evaluate(async ({ target, options, resetInstallData }) => {
    // Savestates reference the installed trophy and game data on the virtual HDD.
    if (resetInstallData) try {
      const root = await navigator.storage.getDirectory();
      const getSubDir = async (dir, parts) => {
        let cur = dir;
        for (const p of parts) {
          cur = await cur.getDirectoryHandle(p);
        }
        return cur;
      };
      try {
        const trophyDir = await getSubDir(root, ["rpcs3", "dev_hdd0", "home", "00000001", "trophy"]);
        const names = [];
        for await (const [name] of trophyDir.entries()) names.push(name);
        for (const name of names) {
          await trophyDir.removeEntry(name, { recursive: true });
        }
      } catch {}
      try {
        const gameDir = await getSubDir(root, ["rpcs3", "dev_hdd0", "game"]);
        const names = [];
        for await (const [name] of gameDir.entries()) {
          if (name.startsWith("_GDATA_") || name.includes("temp")) names.push(name);
        }
        for (const name of names) {
          await gameDir.removeEntry(name, { recursive: true });
        }
      } catch {}
    } catch {}
    const runtime = window.__rpcs3Runtime;
    if (!runtime) throw new Error("runtime acceptance API is unavailable");
    try { return await runtime.run(target, options); }
    catch (error) {
      // Serialize partial evidence here: Playwright does not transport custom
      // Error properties when page.evaluate rejects across the process boundary.
      return { ...error.partial, ok: false, detail: String(error), stack: error.stack };
    }
  }, { target, options: runOptions, resetInstallData });
  // The browser's packet deadline can be extended by compilation. Keep this
  // timer in Node so a blocked page or worker cannot also block its watchdog.
  let watchdog;
  let stall;
  const stalled = new Promise((resolve) => {
    if (!stallMs) return;
    let lastFlip = 0;
    let lastProgress;
    const arm = (ms, reachedTarget = false) => {
      clearTimeout(watchdog);
      watchdog = setTimeout(() => {
        const detail = reachedTarget
          ? `Replay at flip ${lastFlip} did not finish collecting evidence within ${ms} ms`
          : `No guest flip progress for ${ms} ms after flip ${lastFlip}`;
        process.stderr.write(`${detail}\n`);
        stall = { lastFlip, lastProgress, timeoutMs: ms, detail };
        onProgress = undefined;
        // A responsive page can serialize its frames even when the worker is stalled.
        watchdog = setTimeout(() => resolve({ ok: false, detail, frames: [] }), 3_000);
        page.evaluate((message) => { window.__rpcs3Runtime?.abort(message); }, detail).catch(() => {});
      }, ms);
    };
    arm(startupMs);
    onProgress = (line) => {
      lastProgress = line;
      const flip = Number(line.match(/\bflip=(\d+)/)?.[1]);
      if (!(flip > lastFlip)) return;
      lastFlip = flip;
      const reachedTarget = flip >= frames;
      const nearSavestate = runOptions.saveState && flip >= frames - runOptions.progressEvery;
      arm(reachedTarget || nearSavestate ? Math.max(90_000, stallMs) : stallMs, reachedTarget);
    };
  });
  const result = await Promise.race([replay, stalled]).finally(() => {
    clearTimeout(watchdog);
    onProgress = undefined;
  });
  if (stall) {
    result.ok = false;
    result.detail ??= stall.detail;
    result.stall = stall;
  }
  const elapsedMs = Date.now() - startedAt;
  const hostCpuPressure = pressureBeforeGameplay && pressureDuringGameplay && {
    startFlip: pressureBeforeGameplay.flip,
    endFlip: pressureDuringGameplay.flip,
    stalledPercent: Number(((pressureDuringGameplay.stalledUs - pressureBeforeGameplay.stalledUs)
      / ((pressureDuringGameplay.hostMs - pressureBeforeGameplay.hostMs) * 10)).toFixed(2)),
  };
  const spuDmaCapture = result.spuDmaCapture ?? result.shutdown?.spuDmaCapture;
  const callCapture = captureSpuCall && matchesSpuCallCapture(spuDmaCapture, runOptions.watchSpuLs);
  if (spuDmaCapture && spuDmaCapturePath) {
    const { lsa, ea, watchedPc, bytes, gprs, threadId } = spuDmaCapture;
    const auxiliaryCapture = captureSpuCall && !callCapture;
    const { ext, name, dir } = path.parse(spuDmaCapturePath);
    const capturePath = auxiliaryCapture ? path.join(dir, `${name}-unexpected${ext}`) : spuDmaCapturePath;
    await writeFile(capturePath, bytes, { flag: "wx" });
    if (gprs) await writeFile(`${capturePath}.gpr`, gprs, { flag: "wx" });
    for (const range of result.shutdown?.guestFaultDump ?? []) {
      await writeFile(`${capturePath}.guest-${range.address.toString(16)}.bin`, range.bytes, { flag: "wx" });
    }
    const origin = captureSpuFault ? `local store at SPU fault${ea ? ` (DMA address 0x${ea.toString(16)})` : ""}` :
      auxiliaryCapture ? `auxiliary SPU snapshot${ea ? ` (DMA address 0x${ea.toString(16)})` : ""}` :
      ea ? `DMA source 0x${ea.toString(16)}` : "live local store";
    console.error(`Captured ${bytes.length} SPU bytes from ${origin} at LS 0x${lsa.toString(16)} for PC 0x${watchedPc.toString(16)}${threadId ? ` on thread 0x${threadId.toString(16)}` : ""}${auxiliaryCapture ? ` in ${capturePath}` : ""}`);
  }
  delete result.spuDmaCapture;
  if (result.shutdown) delete result.shutdown.spuDmaCapture;
  const mlaaCapture = result.shutdown?.mlaaFramebufferCapture;
  mlaaVerification = result.shutdown?.mlaaVerification ?? mlaaVerification;
  if (result.shutdown) delete result.shutdown.mlaaFramebufferCapture;
  const captureErrors = [];
  if (presentationHashFrame && (presentationHash?.frame !== presentationHashFrame || !/^[0-9a-f]{64}$/.test(presentationHash.sha256))) {
    captureErrors.push(`No presentation hash for frame ${presentationHashFrame}`);
  }
  if (mlaaFramebufferCapturePath) {
    if (mlaaCapture?.length === 2 * 1280 * 720 * 4) {
      await writeFile(mlaaFramebufferCapturePath, mlaaCapture, { flag: "wx" });
      const address = result.shutdown?.mlaaFramebufferGuestAddress;
      console.error(`Captured ${mlaaCapture.length} BGRA bytes from the MLAA framebuffer round trip${address ? ` at guest address 0x${address.toString(16)}` : ""}`);
    } else {
      captureErrors.push("No paired MLAA framebuffer transfers were captured");
    }
  }
  if (captureSpuCallRegisters && spuDmaCapturePath && !callCapture) {
    const filters = captureSpuCallRegisters.map(([register, value, mask]) =>
      `r${register}=${value}${mask === undefined ? "" : ` with mask 0x${mask.toString(16)}`}`);
    captureErrors.push(`No SPU call matched ${filters.join(" and ")}`);
  }
  if (captureSpuCallLs && spuDmaCapturePath && !callCapture) {
    captureErrors.push(`No SPU call matched the local-store filter ${env.RPCS3_CAPTURE_SPU_CALL_LS}`);
  }
  if (captureSpuCallReturns && !callCapture) {
    captureErrors.push(`No SPU call matched the return filter ${env.RPCS3_CAPTURE_SPU_CALL_RETURN}`);
  }
  if (captureSpuLsWrite && (spuDmaCapture?.ea !== 0 || spuDmaCapture?.bytes.length !== 0x40000)) {
    captureErrors.push(`No SPU block wrote ${env.RPCS3_CAPTURE_SPU_DMA_OPCODE} to local store at ${env.RPCS3_WATCH_SPU_LS}`);
  }
  if (captureSpuEventWait && (spuDmaCapture?.watchedPc !== runOptions.watchSpuLs || spuDmaCapture?.bytes.length !== 0x40000)) {
    captureErrors.push(`No SPU event wait was captured at ${env.RPCS3_WATCH_SPU_LS}`);
  }
  if (captureSpuCall && !captureSpuCallRegisters && !captureSpuCallLs && !captureSpuCallReturns && !callCapture) {
    captureErrors.push(`No SPU call capture completed at ${env.RPCS3_WATCH_SPU_LS}`);
  }
  if (captureSpuPutPc !== undefined && spuDmaCapture?.watchedPc !== captureSpuPutPc) {
    captureErrors.push(`No watched SPU DMA PUT captured at PC 0x${captureSpuPutPc.toString(16)}`);
  }
  if (mlaaVerifyBundle && !mlaaVerification) captureErrors.push("No live WebGPU MLAA comparison completed");
  for (const error of captureErrors) console.error(error);
  await finishCpuProfile();
  await stopTrace();

  const frameList = result.frames ?? [result];
  const completed = Boolean(result.ok) && !result.renderError
    && (isDispatch ? true : (untilDraw ? frameList.some((frame) => (frame.drawPacketCount ?? 0) > 0) : (result.emuFlipId ?? result.workingSet?.flipCounter ?? frameList.length) >= frames));
  const { packetFixture, ...resultWithoutFixture } = result;
  const rgbaBase64 = result.gpu?.rgbaBase64;
  if (result.spuMissBase64) {
    // Recorded SPU AOT misses in SPU cache format: append to the title's native cache and rerun the IR dump
    await writeFile(outputPath.replace(/\.json$/, "") + ".spu-misses.dat", Buffer.from(result.spuMissBase64, "base64"));
    delete result.spuMissBase64;
  }
  if (result.ppuProfileBase64) {
    // Guest addresses this run entered, little-endian u32s, for building a profile-guided PPU bundle
    await writeFile(outputPath.replace(/\.json$/, "") + ".ppu-used.bin", Buffer.from(result.ppuProfileBase64, "base64"));
    delete result.ppuProfileBase64;
    delete resultWithoutFixture.ppuProfileBase64;
  }
  for (const image of result.gpu?.frameImages ?? []) {
    const data = String(image.png).replace(/^data:image\/png;base64,/, "");
    await writeFile(outputPath.replace(/\.json$/, "") + `.frame${image.frame}.png`, Buffer.from(data, "base64"));
  }
  if (result.gpu?.frameImages) result.gpu = { ...result.gpu, frameImages: result.gpu.frameImages.map((image) => ({ frame: image.frame, presented: image.presented })) };
  const surfaceDumps = result.gpu?.surfaceDumps;
  if (resultWithoutFixture.gpu) resultWithoutFixture.gpu = { ...resultWithoutFixture.gpu, rgbaBase64: undefined, surfaceDumps: undefined };
  const percentile = (values, fraction) => {
    const sorted = values.filter((value) => Number.isFinite(value)).sort((a, b) => a - b);
    return sorted.length ? sorted[Math.min(sorted.length - 1, Math.floor(fraction * sorted.length))] : undefined;
  };
  const rendered = frameList.filter((frame) => frame.gpu);
  const report = {
    target,
    baseURL,
    adapter: adapterIdentity,
    softwareAdapter,
    coreVariant,
    options: runOptions,
    capabilities,
    acceptance: {
      hostCpuAffinity,
      replayMode: env.RPCS3_REPLAY_MODE,
      checkpointDiagnostic: restoreSavestate,
      firstEstimateTimeMs,
      completed,
      softwareAdapterRejected: softwareAdapter,
      requestedFrames: frames,
      completedFrames: frameList.length,
      renderedFrames: rendered.length,
      untilDraw,
      elapsedMs,
      startup: {
        chromeShm,
        runnerInitMs: Math.round(launchStart),
        launchChromeMs: Math.round(launchedAt - launchStart),
        preparePageMs: Math.round(runStarted - launchedAt),
        ...startup,
      },
      ...(cpuProfilePath ? { cpuProfileStartFlip, cpuProfileActualStartFlip } : {}),
      hostCpuPressure,
    },
    summary: {
      ...(captureErrors.length ? { captureErrors } : {}),
      ...(mlaaVerification ? { mlaaVerification } : {}),
      ...(presentationHash ? { presentationHash } : {}),
      bootResult: result.bootResult,
      renderError: result.renderError,
      moduleCreateMs: result.moduleCreateMs,
      droppedPackets: frameList.reduce((sum, frame) => sum + (frame.droppedPackets ?? 0), 0),
      presentedSkips: frameList.at(-1)?.presentedSkips,
      lastPpuInstructions: frameList.at(-1)?.ppuInstructions,
      ppuUnregisteredHleCalls: frameList.at(-1)?.ppuUnregisteredHleCalls,
      lastSpuInstructions: frameList.at(-1)?.spuInstructions,
      captureMs: { p50: percentile(frameList.map((frame) => frame.captureMs), 0.5), p95: percentile(frameList.map((frame) => frame.captureMs), 0.95) },
      waitForPacketsMs: { p50: percentile(frameList.map((frame) => frame.hostTimings?.waitForPacketsMs), 0.5), p95: percentile(frameList.map((frame) => frame.hostTimings?.waitForPacketsMs), 0.95) },
      renderMs: { p50: percentile(rendered.map((frame) => frame.hostTimings?.renderMs), 0.5), p95: percentile(rendered.map((frame) => frame.hostTimings?.renderMs), 0.95) },
      lastGpu: result.gpu && { draws: result.gpu.draws, vertices: result.gpu.vertices, frameHash: result.gpu.frameHash, changedPixels: result.gpu.changedPixels, timings: result.gpu.timings, pipelineCache: result.gpu.pipelineCache, textureCache: result.gpu.textureCache },
      workingSet: frameList.at(-1)?.workingSet,
      shutdown: result.shutdown && { stoppedCleanly: result.shutdown.stoppedCleanly, stopMs: result.shutdown.stopMs, liveThreadNames: result.shutdown.liveThreadNames, maxStackUsedBytes: Math.max(0, ...(result.shutdown.stackReport ?? []).map((entry) => entry.usedBytes)), workingSet: result.shutdown.workingSet },
    },
    packetFixture: packetFixture && { path: packetFixturePath, ...packetFixture, base64: undefined },
    result: resultWithoutFixture,
    browserConsole,
  };
  process.stdout.write(`${JSON.stringify({ target, adapter: adapterIdentity, acceptance: report.acceptance, summary: report.summary }, null, 2)}\n`);
  if (outputPath) {
    await mkdir(path.dirname(outputPath), { recursive: true });
    await writeReplayReport(outputPath, report);
    if (rgbaBase64 && result.gpu?.width && result.gpu?.height) {
      const png = new PNG({ width: result.gpu.width, height: result.gpu.height });
      png.data.set(Buffer.from(rgbaBase64, "base64"));
      await writeFile(outputPath.replace(/\.json$/, "") + ".frame.png", PNG.sync.write(png));
    }
    for (const dump of surfaceDumps ?? []) {
      const png = new PNG({ width: dump.width, height: dump.height });
      png.data.set(Buffer.from(dump.rgbaBase64, "base64"));
      await writeFile(`${outputPath.replace(/\.json$/, "")}.${dump.key.replace(/[^a-z0-9]+/gi, "_")}.png`, PNG.sync.write(png));
    }
  }
  if (packetFixturePath) {
    if (!packetFixture) throw new Error("the requested packet fixture frame was not captured");
    await mkdir(path.dirname(packetFixturePath), { recursive: true });
    const fixture = gzipSync(Buffer.from(packetFixture.base64, "base64"), { level: 9 });
    await writeFile(packetFixturePath, fixture);
    await writeFile(`${packetFixturePath}.json`, `${JSON.stringify({
      target,
      adapter: adapterIdentity,
      frameSequence: packetFixture.frameSequence,
      packetCount: packetFixture.packetCount,
      drawPacketCount: packetFixture.drawPacketCount,
      uncompressedBytes: packetFixture.bytes,
      compressedBytes: fixture.byteLength,
      gpu: report.summary.lastGpu,
    }, null, 2)}\n`);
  }
  if (!completed || captureErrors.length) process.exitCode = 1;
} finally {
  try { await finishCpuProfile(); } catch {}
  try { await stopTrace(); } catch {}
  await context.close();
}
