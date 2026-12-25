import { runtimeOptions, presentationCanvas, frameCount } from "./rpcs3-runtime-session.mjs";
import { decodeDrawPacket, PacketKind, SectionKind } from "./rpcs3-webgpu-packet.mjs";
import { prepareWebGPU, releaseWebGPU, renderPacketsToWebGPU, stopWebGPUPresentation } from "./rpcs3-webgpu-renderer.mjs";
import { encodePacketFixture } from "./rpcs3-webgpu-fixture.mjs";

function base64Of(bytes) {
  let binary = "";
  for (let offset = 0; offset < bytes.byteLength; offset += 0x8000) {
    binary += String.fromCharCode(...bytes.subarray(offset, Math.min(bytes.byteLength, offset + 0x8000)));
  }
  return btoa(binary);
}

// A frame record kept for long runs: counts, progress, timings, and the GPU
// summary, without per-frame logs, stack reports, or packet summaries.
function compactFrame(frame, keepDetail) {
  if (keepDetail) return frame;
  const {
    logs: _logs, stackReport: _stack, packetSummaries: _summaries, textureWords: _words,
    dispatchProfile: _dispatchProfile, spuHotReport: _spuHotReport,
    descriptorTimeline: _descriptorTimeline, gpu, ...rest
  } = frame;
  return { ...rest, gpu: gpu && { ...gpu, drawDiagnostics: undefined, shaderPrograms: undefined, surfaceDumps: undefined, rgbaBase64: undefined, depthStates: undefined, rasterStates: undefined, scissorStates: undefined, targetStates: undefined } };
}

let active;
let abortActiveRun;
let activeWorker;
let persistentWorker;
// Keep the device/context alive after run() resolves. A WebGPU canvas is a
// presentation surface, not a retained bitmap; allowing the last device
// reference to be collected can clear the compositor surface even though the
// submitted texture readback was correct.
let activeGpu;
let currentPad = { digital1: 0, digital2: 0, leftX: 128, leftY: 128, rightX: 128, rightY: 128 };

function setPad(state = {}) {
  currentPad = { ...currentPad, ...state };
  activeWorker?.postMessage({ type: "pad", state: currentPad });
}

// target: a fixture path relative to this page ("fixtures/x.elf") or an
// absolute guest boot path in origin-private storage ("/opfs/games/x.iso").
// This one API serves the desktop lanes, the hosted-origin iPad runner, and
// the hardware/commercial runner; runners differ only in how they launch a
// browser and where they write evidence.
async function run(target = "fixtures/gs_gcm_basic_triangle.elf", options = {}) {
  options = await runtimeOptions(target, options);
  if (active) return active;
  // A kept runtime (options.keepRuntime) is reused instead of terminated: Safari does not release a
  // finished run's 512 MiB shared memory in time to allocate the next one.
  if (activeWorker && activeWorker !== persistentWorker) activeWorker.terminate();
  active = new Promise((resolve, reject) => {
    const dispatchCompletion = options.completion === "dispatch";
    const bootPath = typeof target === "string" && target.startsWith("/") ? target : undefined;
    const fixture = bootPath ? undefined : target;
    const untilDraw = options.untilDraw === true;
    const requestedFrames = dispatchCompletion
      ? 1
      // A commercial title reaches gameplay thousands of flips in, so a performance run needs a
      // budget past that; a fixture still asks for the one frame it wants.
      : Number.isInteger(options.frames) ? Math.max(1, Math.min(20_000, options.frames)) : (untilDraw ? 3600 : 1);
    const renderEvery = Number.isInteger(options.renderEvery) ? Math.max(1, options.renderEvery) : 1;
    // Frames that are neither rendered nor final are discarded in the worker
    // (no packet copy, no transfer); RSX still executes them.
    const needsPackets = (frameNumber) => untilDraw || frameNumber % renderEvery === 0 || frameNumber === requestedFrames;
    // Runs up to the classic 60-frame cap keep every frame's full detail
    // (diagnostics, logs); longer runs keep it for the first and final frame.
    const keepDetail = (index, finalFrame) => requestedFrames <= 60 || index === 0 || finalFrame;
    const timeoutMs = Number.isFinite(options.timeoutMs) ? Math.max(1_000, options.timeoutMs) : 120_000;
    const canvas = document.querySelector("#gpu-output");
    if (options.render && !(canvas instanceof HTMLCanvasElement)) {
      reject(new Error("GPU output canvas is unavailable"));
      return;
    }
    if (options.render && Number.isInteger(options.width) && Number.isInteger(options.height)) {
      canvas.width = options.width;
      canvas.height = options.height;
    }
    // Keep the DOM canvas on the main thread. Chromium headless executes and
    // reads back WebGPU correctly from a transferred OffscreenCanvas, but does
    // not composite that one-shot worker surface into screenshots. Main-thread
    // ownership proves both the hardware render and the displayed frame.
    // Direct backend: the runtime's RSX worker renders into an OffscreenCanvas and hands each
    // frame back as an ImageBitmap; the DOM canvas only displays it.
    const direct = options.directRenderer === true;
    const preparedGpu = options.render && !direct ? prepareWebGPU(canvas) : undefined;
    const reuse = options.keepRuntime === true && Boolean(persistentWorker);
    const wantsCapture = Boolean(options.captureRgba || options.captureEvery || options.readback === true);
    const presentation = direct && !reuse ? presentationCanvas(canvas, options.suspending && !wantsCapture) : {};
    const directCanvas = presentation.gpuCanvas;
    const directView = presentation.view;
    const directScratch = direct && wantsCapture ? document.createElement("canvas") : undefined;
    let presentedFrames = 0;
    let captureReady;
    const finalCapture = wantsCapture ? new Promise((resolve) => { captureReady = resolve; }) : undefined;
    let presentedHash = 0;
    const frameImages = [];
    const captureEvery = Number.isInteger(options.captureEvery) && options.captureEvery > 0 ? options.captureEvery : 0;
    if (directScratch) { directScratch.width = canvas.width; directScratch.height = canvas.height; }
    const worker = reuse ? persistentWorker : new Worker("./runtime-smoke-worker.mjs", { type: "module" });
    persistentWorker = undefined;
    if (reuse && worker.__rpcs3Handler) worker.removeEventListener("message", worker.__rpcs3Handler);
    activeWorker = worker;
    const events = [];
    const frames = [];
    let latestFrame;
    const preserveLatestFrame = () => {
      if (latestFrame) frames[frames.length - 1] = latestFrame;
    };
    const flipTimings = [];
    // Chrome's own frame clock: one rAF timestamp per presented animation
    // frame, paired with how many engine frames had been presented by then.
    // This is the browser's frame model (what DevTools Performance shows);
    // no custom timing drain is involved.
    const chromeFrames = [];
    let chromeFrameRaf = 0;
    if (options.frameTiming) {
      let lastPresented = -1;
      const tick = (timestamp) => {
        if (presentedFrames !== lastPresented) {
          lastPresented = presentedFrames;
          chromeFrames.push({ t: Math.round(timestamp * 1000) / 1000, presented: presentedFrames });
        }
        chromeFrameRaf = requestAnimationFrame(tick);
      };
      chromeFrameRaf = requestAnimationFrame(tick);
    }
    const workerErrors = [];
    let timingDrops = 0;
    let firstResult;
    let failing = false;
    let lastProgressLog = performance.now();
    const stopHostProfilers = async () => {
      if (typeof window.__rpcs3BeforeShutdown === "function") {
        try { await window.__rpcs3BeforeShutdown(); } catch (_) {}
      }
    };
    let frameTimeout;
    const clearDeadlines = () => {
      clearTimeout(timeout);
      clearTimeout(frameTimeout);
    };
    const failTimeout = async (message) => {
      if (failing) return;
      failing = true;
      clearDeadlines();
      const snapshot = await requestWorker(worker, "stall-snapshot", "runtime-stall-snapshot", 10_000);
      await stopHostProfilers();
      worker.terminate();
      const error = new Error(message);
      const recentEvents = events.slice(snapshot ? -39 : -40);
      const { descriptorTimeline, ...snapshotProgress } = snapshot ?? {};
      if (snapshot) recentEvents.push(compactFrame(snapshotProgress, false));
      preserveLatestFrame();
      error.partial = { ok: false, detail: error.message, frames, flipTimings, timingDrops,
        events: recentEvents, descriptorTimeline };
      reject(error);
    };
    abortActiveRun = failTimeout;
    const timeout = setTimeout(() => failTimeout("real RPCS3 runtime timed out"), timeoutMs);
    const directFrameTimeoutMs = direct && Number.isFinite(options.packetTimeoutMs) && options.packetTimeoutMs > 0
      ? options.packetTimeoutMs : 0;
    let frameRequestedAt = performance.now();
    worker.addEventListener("message", worker.__rpcs3Handler = async (event) => {
      if (event.data?.type === "worker-error") {
        if (workerErrors.length < 100) workerErrors.push(event.data.error);
        return;
      }
      if (event.data?.type === "runtime-fatal") {
        if (failing) return;
        failing = true;
        clearDeadlines();
        const error = new Error(`real RPCS3 runtime failed: ${event.data.detail}; logs=${JSON.stringify(event.data.logs ?? [])}`);
        preserveLatestFrame();
        error.partial = { ok: false, detail: event.data.detail, logs: event.data.logs,
          frames, flipTimings, timingDrops, events: events.slice(-40), spuDmaCapture: event.data.spuDmaCapture,
          spuFallbackReport: event.data.spuFallbackReport,
          descriptorTimeline: event.data.descriptorTimeline, descriptorLogs: event.data.descriptorLogs };
        await stopHostProfilers();
        worker.terminate();
        reject(error);
        return;
      }
      if (failing) return;
      if (event.data?.frameTimings && event.data.type !== "runtime-shutdown") {
        flipTimings.push(...event.data.frameTimings.frames);
        timingDrops = event.data.frameTimings.dropped;
      }
      if (options.progressEvery > 0 && event.data?.type === "runtime-progress" && performance.now() - lastProgressLog >= 30_000) {
        lastProgressLog = performance.now();
        const { bootResult, workingSet, ppuAotDispatches, spuAotTable } = event.data;
        console.info(`[rpcs3-progress] boot=${bootResult ?? "pending"} flip=${workingSet?.flipCounter ?? 0} captures=${frames.length} ppuAot=${ppuAotDispatches ?? 0} spuAot=${spuAotTable?.dispatches ?? 0}`);
      }
      if (event.data?.type === "runtime-capture") {
        directScratch?.getContext("2d", { willReadFrequently: false }).drawImage(event.data.bitmap, 0, 0);
        if (directView) directView.transferFromImageBitmap(event.data.bitmap);
        else event.data.bitmap.close();
        if (event.data.frame + 1 >= requestedFrames || untilDraw) captureReady?.();
        return;
      }
      if (event.data?.type === "runtime-present") {
        const bitmap = event.data.bitmap;
        presentedFrames += 1;
        if (directScratch && (presentedFrames >= requestedFrames || options.readback === true || (captureEvery && presentedFrames % captureEvery === 0) || untilDraw)) {
          directScratch.getContext("2d", { willReadFrequently: false }).drawImage(bitmap, 0, 0);
          if (presentedFrames >= requestedFrames || untilDraw) captureReady?.();
        }
        directView?.transferFromImageBitmap(bitmap);
        return;
      }
      if (event.data?.type === "runtime-presented") { presentedFrames += 1; return; }
      if (event.data?.type === "runtime-frame-hash") {
        console.info("[rpcs3-frame-hash] " + JSON.stringify(event.data.hash));
        return;
      }
      const { packetBuffers = [], ...eventWithoutPackets } = event.data ?? {};
      const observation = compactFrame(eventWithoutPackets, requestedFrames <= 60 || events.length < 8);
      if (events.length >= 4_000) events.shift();
      events.push(observation);
      options.onEvent?.(observation);
      if (event.data?.type === "runtime-result" || event.data?.type === "runtime-frame") {
        const receivedAt = performance.now();
        try {
          if (!event.data.ok) {
            const failure = new Error(`${event.data.detail}; events=${JSON.stringify(events.slice(-40)).slice(0, 200_000)}`);
            failure.rpcs3Log = event.data.rpcs3Log;
            throw failure;
          }
          let gpu;
          let packetFixture;
          let renderError;
          if (preparedGpu && packetBuffers.length > 0) {
            activeGpu = await preparedGpu;
            const decodedPackets = packetBuffers.map((buffer) => decodeDrawPacket(new Uint8Array(buffer)));
            if (options.scissorOverride) {
              const { x, y, width, height } = options.scissorOverride;
              if (![x, y, width, height].every((value) => Number.isInteger(value) && value >= 0 && value <= 0xffffffff)) {
                throw new Error("scissorOverride must contain unsigned 32-bit x, y, width, and height");
              }
              for (const packet of decodedPackets.filter((candidate) => candidate.kind === PacketKind.draw)) {
                const bytes = packet.sections[SectionKind.rasterEnvironment].bytes;
                if (bytes.byteLength !== 16) throw new Error("draw packet has no raster environment");
                const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
                [x, y, width, height].forEach((value, index) => view.setUint32(index * 4, value, true));
              }
            }
            if (options.capturePacketFixture) {
              // The exact packet bytes of this frame, captured before rendering
              // so an unsupported draw still leaves a replayable artifact for
              // first-bad-draw bisection. Only the final frame is kept.
              const encoded = encodePacketFixture(packetBuffers.map((buffer) => new Uint8Array(buffer)));
              packetFixture = {
                base64: base64Of(encoded),
                bytes: encoded.byteLength,
                packetCount: packetBuffers.length,
                drawPacketCount: decodedPackets.filter((packet) => packet.kind === PacketKind.draw).length,
                frameSequence: event.data.frameSequence,
              };
            }
            let vertexBackendComparison;
            if (options.compareVertexBackends === true) {
              const oracle = await renderPacketsToWebGPU(activeGpu, decodedPackets, {
                captureRgba: Boolean(options.captureRgba),
                dumpSurfaces: Boolean(options.dumpSurfaces),
                skipDraws: options.skipDraws,
                carriedSurfaceOps: event.data.carriedSurfaceOps,
                replayPresentation: false,
                vertexBackend: "cpu-oracle",
                vertexDiagnostics: true,
              });
              vertexBackendComparison = {
                oracleBackend: oracle.vertexBackend,
                oracleFrameHash: oracle.frameHash,
                oracleChangedPixels: oracle.changedPixels,
                oracleTimings: oracle.timings,
              };
            }
            const renderOnce = () => renderPacketsToWebGPU(
              activeGpu,
              decodedPackets,
              {
                captureRgba: Boolean(options.captureRgba),
                dumpSurfaces: Boolean(options.dumpSurfaces),
                skipDraws: options.skipDraws,
                carriedSurfaceOps: event.data.carriedSurfaceOps,
                captureShaders: Boolean(options.captureShaders),
                vertexDiagnostics: options.vertexDiagnostics === true,
                textureCacheBytes: options.textureCacheBytes,
                // Readback (frame hash, changed pixels) stays on for the
                // deterministic acceptance gates; sustained runs turn it off.
                readback: options.readback !== false || Boolean(options.captureRgba),
              },
            );
            if (options.tolerateRenderErrors === true) {
              // Commercial bring-up: an unsupported RSX feature ends the run
              // with the frame's packets and the error recorded, not a throw.
              try { gpu = await renderOnce(); } catch (error) {
                renderError = error instanceof Error ? `${error.name}: ${error.message}` : String(error);
              }
            } else {
              gpu = await renderOnce();
            }
            if (gpu?.missingTextures?.length) {
              // Payloads the renderer never received (dropped or skipped packets): let the
              // packet builder forget them so the next reference carries the data again.
              worker.postMessage({ type: "texture-forget", textures: gpu.missingTextures });
            }
            if (gpu && vertexBackendComparison) {
              gpu.vertexBackendComparison = {
                ...vertexBackendComparison,
                frameHashMatch: vertexBackendComparison.oracleFrameHash === gpu.frameHash,
                changedPixelsMatch: vertexBackendComparison.oracleChangedPixels === gpu.changedPixels,
              };
            }
          }
          if (direct) {
            gpu = { direct: true, presented: presentedFrames, frameHash: presentedHash, device: event.data.directGpu, stats: event.data.directStats, width: canvas.width, height: canvas.height };
            const finalFrameExpected = dispatchCompletion || frameCount(event.data) >= requestedFrames || Boolean(renderError)
              || (untilDraw && (event.data.drawPacketCount ?? 0) > 0 && packetBuffers.length > 0);
            if (directScratch && captureEvery && presentedFrames > 0 && (frames.length + 1) % captureEvery === 0) {
              frameImages.push({ frame: frames.length + 1, presented: presentedFrames, png: directScratch.toDataURL("image/png") });
            }
            if (frameImages.length && finalFrameExpected) gpu.frameImages = frameImages;
            if (directScratch && presentedFrames > 0 && (finalFrameExpected || options.readback === true)) {
              if (finalFrameExpected) {
                let captureTimer;
                try { await Promise.race([finalCapture, new Promise((_, reject) => { captureTimer = setTimeout(() => reject(new Error("final presentation capture timed out")), 5000); })]); }
                finally { clearTimeout(captureTimer); }
              }
              const pixels = directScratch.getContext("2d", { willReadFrequently: false }).getImageData(0, 0, directScratch.width, directScratch.height).data;
              let hash = 0x811c9dc5;
              for (let i = 0; i < pixels.length; i += 1) { hash ^= pixels[i]; hash = Math.imul(hash, 0x01000193) >>> 0; }
              presentedHash = hash >>> 0;
              gpu.frameHash = presentedHash;
              if (options.captureRgba) gpu.rgbaBase64 = base64Of(pixels);
            }
          }
          const frame = {
            ...eventWithoutPackets,
            gpu,
            renderError,
            hostTimings: { waitForPacketsMs: receivedAt - frameRequestedAt, renderMs: performance.now() - receivedAt },
          };
          const finalFrame = dispatchCompletion || frameCount(frame) >= requestedFrames || Boolean(renderError)
            || (untilDraw && (frame.drawPacketCount ?? 0) > 0 && packetBuffers.length > 0);
          latestFrame = frame;
          frames.push(compactFrame(frame, keepDetail(frames.length, finalFrame)));
          if (options.progressEvery > 0 && (finalFrame || frames.length % options.progressEvery === 0)) {
            lastProgressLog = performance.now();
            console.info(`[rpcs3-progress] flip=${frame.emuFlipId} captures=${frames.length} draws=${frame.directStats?.draws ?? 0} wgsl=${frame.spuAotTable?.wgslDispatches ?? 0}`);
          }
          firstResult ??= frames[0];
          if (!finalFrame) {
            if (directFrameTimeoutMs) {
              clearTimeout(frameTimeout);
              frameTimeout = setTimeout(() => failTimeout(
                `real RPCS3 direct renderer stalled after flip ${frame.emuFlipId ?? frames.length}`
              ), directFrameTimeoutMs);
            }
            frameRequestedAt = performance.now();
            worker.postMessage({ type: "next-frame", discardPackets: !needsPackets(frames.length + 1), untilDraw });
            return;
          }
          clearDeadlines();
          // Recorded SPU AOT misses (SPU cache format) travel separately: they can be megabytes
          const spuMissBase64 = options.spuFallbackHistogram ? (await requestWorker(worker, "spu-misses", "spu-misses"))?.base64 : undefined;
          // The entered guest addresses travel the same way, for the same reason: they are far larger
          // than a frame record and are wanted once, after the run has produced its frames
          const ppuProfileBase64 = options.ppuProfile ? (await requestWorker(worker, "ppu-profile", "ppu-profile"))?.base64 : undefined;
          const spuDispatchProfile = Number.isSafeInteger(options.spuProfileStartFlip)
            ? (await requestWorker(worker, "spu-dispatch-profile", "spu-dispatch-profile"))?.report : undefined;
          let spuWasmSelftest;
          if (options.spuWasmSelftestBase64) {
            worker.postMessage({ type: "spu-wasm-selftest", base64: options.spuWasmSelftestBase64 });
            spuWasmSelftest = (await requestWorker(worker, "spu-wasm-selftest-noop", "spu-wasm-selftest", 120_000))?.report;
          }
          if (chromeFrameRaf) cancelAnimationFrame(chromeFrameRaf);
          const result = { flipTimings, chromeFrames, timingDrops, workerErrors, ...firstResult, ...frames.at(-1), gpu, renderError, packetFixture, events, spuMissBase64, ppuProfileBase64, spuDispatchProfile, spuWasmSelftest, frames: requestedFrames > 1 || untilDraw ? frames : undefined };
          // The returned result retains detailed evidence. Duplicating thousands of
          // frame records and base64 pixels into a DOM text node creates a large
          // transient allocation precisely when a long device run finishes.
          document.querySelector("#result").textContent = JSON.stringify({
            ok: result.ok, detail: result.detail, emuFlipId: result.emuFlipId,
            observations: frames.length, timingSamples: flipTimings.length, timingDrops,
            directStats: result.directStats, workingSet: result.workingSet,
            frameHash: gpu?.frameHash, renderError,
          }, null, 2);
          // The worker waits up to 5 s (or 65 s when saving state) for RPCS3's
          // threads to exit and then reports; allow that report to arrive before giving up on it.
          await stopHostProfilers();
          const shutdownWaitMs = options.saveState === true || Boolean(options.saveStatePath) ? 65_000 : 8_000;
          const shutdownTimer = setTimeout(() => {
            worker.terminate();
            if (activeWorker === worker) activeWorker = undefined;
            result.shutdown = { stoppedCleanly: false, detail: `no shutdown report within ${Math.round(shutdownWaitMs / 1000)} s` };
            resolve(result);
          }, shutdownWaitMs);
          const onShutdown = (shutdownEvent) => {
            if (shutdownEvent.data?.type !== "runtime-shutdown") return;
            clearTimeout(shutdownTimer);
            worker.removeEventListener("message", onShutdown);
            if (activeWorker === worker) activeWorker = undefined;
            // Stack high-water marks and the final working set are known only
            // after RPCS3's threads have exited.
            const { type: _type, frameTimings: finalTimings, ...shutdown } = shutdownEvent.data;
            if (finalTimings) {
              flipTimings.push(...finalTimings.frames);
              result.timingDrops = finalTimings.dropped;
            }
            result.shutdown = shutdown;
            if (shutdown.kept) {
              worker.removeEventListener("message", worker.__rpcs3Handler);
              persistentWorker = worker;
            }
            resolve(result);
          };
          worker.addEventListener("message", onShutdown);
          worker.postMessage({
            type: "shutdown",
            keepRuntime: options.keepRuntime === true,
            saveState: options.saveState === true || Boolean(options.saveStatePath),
            saveStatePath: typeof options.saveStatePath === "string" ? options.saveStatePath : undefined,
          });
        } catch (error) {
          clearDeadlines();
          if (failing) return;
          failing = true;
          if (error instanceof Error) {
            preserveLatestFrame();
            error.partial ??= { ok: false, detail: error.message, frames, flipTimings, timingDrops,
              events: events.slice(-40), workerErrors, rpcs3Log: error.rpcs3Log };
          }
          await stopHostProfilers();
          worker.terminate();
          reject(error);
        }
      }
    });
    worker.addEventListener("error", (event) => {
      clearDeadlines();
      worker.terminate();
      const error = new Error(`real RPCS3 runtime worker failed: ${event.message || ""} ${event.filename || ""}:${event.lineno || 0} ${String(event.error ?? "")}; events=${JSON.stringify(events.slice(-40))}`.trim());
      preserveLatestFrame();
      error.partial = { ok: false, detail: error.message, frames, flipTimings, timingDrops, events: events.slice(-40) };
      reject(error);
    }, { once: true });
    worker.postMessage({
      type: "boot",
      directRenderer: direct,
      bindGroupCache: options.bindGroupCache === true,
      presentationYield: options.presentationYield ?? "message",
      gpuCanvas: directCanvas,
      capture: wantsCapture || options.presentationHashFrame ? {
        frame: wantsCapture ? requestedFrames - 1 : undefined,
        every: wantsCapture ? (options.readback === true || untilDraw ? 1 : captureEvery) : undefined,
        hashFrame: options.presentationHashFrame,
      } : undefined,
      reuse,
      fixture,
      path: bootPath,
      returnPackets: Boolean(options.render),
      discardPackets: !needsPackets(1) && !dispatchCompletion,
      untilDraw: untilDraw && !dispatchCompletion,
      diagnostics: options.diagnostics === true,
      benchmark: options.benchmark === true,
      frameTiming: options.frameTiming,
      spuDispatchCache: options.spuDispatchCache !== false,
      spuExecutionSlices: options.spuExecutionSlices !== false,
      spuPortableCalls: options.spuPortableCalls === true,
      wasmRegions: options.strictAot === true ? options.wasmRegions : options.wasmRegions === true,
      dumpSurfaces: options.dumpSurfaces === true,
      skipDraws: Array.isArray(options.skipDraws) ? options.skipDraws : undefined,
      vertexDiagnostics: options.vertexDiagnostics === true,
      presentLatestOnly: options.presentLatestOnly === true,
      debugAddresses: Array.isArray(options.debugAddresses) ? options.debugAddresses : [],
      pad: options.pad ?? currentPad,
      completion: dispatchCompletion ? "dispatch" : "frame",
      expectedVerdict: options.expectedVerdict ?? "",
      dispatchTimeoutMs: options.dispatchTimeoutMs ?? 30_000,
      ppuAot: options.ppuAot === true,
      strictAot: options.strictAot === true,
      prxAotIndex: options.prxAotIndex,
      ppuExecInventory: options.ppuExecInventory,
      ppuAotBundle: typeof options.ppuAotBundle === "string" ? options.ppuAotBundle : undefined,
      ppuBackend: typeof options.ppuBackend === "string" ? options.ppuBackend : undefined,
      ppuFailClosed: typeof options.ppuFailClosed === "boolean" ? options.ppuFailClosed : undefined,
      autoRecomp: typeof options.autoRecomp === "boolean" ? options.autoRecomp : undefined,
      spuAotBundle: typeof options.spuAotBundle === "string" ? options.spuAotBundle : undefined,
      spuWgsl: options.spuWgsl === true,
      spuMlaaMode: options.spuMlaaMode,
      gpuMlaa: true,
      spursJobChainHle: options.spursJobChainHle,
      spursHandlerHle: options.spursHandlerHle,
      faultGuestRanges: options.faultGuestRanges,
      spursFirmwareAot: options.spursFirmwareAot,
      fiberContextHle: options.fiberContextHle,
      spuSingleBlock: options.spuSingleBlock,
      spuAotRegions: options.spuAotRegions,
      spuWgslMinPrefix: options.spuWgslMinPrefix,
      spuTraceRange: Array.isArray(options.spuTraceRange) ? options.spuTraceRange : undefined,
      spuFallbackHistogram: options.spuFallbackHistogram === true,
      spuInterpFallback: options.spuInterpFallback === true,
      spuDecoder: options.spuDecoder,
      ppuProfile: options.ppuProfile === true,
      spuProfileStartFlip: options.spuProfileStartFlip,
      spuReservationTraceUs: options.spuReservationTraceUs,
      ppuJit: options.ppuJit === true,
      ppuReturnDispatch: options.ppuReturnDispatch === true,
      ppuInlineReads: options.ppuInlineReads === true,
      ppuInlineWrites: options.ppuInlineWrites === true,
      llvmCompilerUrl: typeof options.llvmCompilerUrl === "string" ? options.llvmCompilerUrl : undefined,
      ppuBatchedDiagnostics: options.ppuBatchedDiagnostics !== false,
      ppuJitThreshold: options.ppuJitThreshold,
      ppuJitCapacity: options.ppuJitCapacity,
      spuBlockSize: options.spuBlockSize,
      spuLlvmWorkers: options.spuLlvmWorkers,
      recompMaxBlocksPerShard: options.recompMaxBlocksPerShard,
      spuHotThreshold: options.spuHotThreshold,
      spuAot: options.spuAot === true,
      clockScale: options.clockScale,
      resolutionScalePercent: typeof options.resolutionScale === "number" ? Math.round(options.resolutionScale * 100) : undefined,
      accurateSpuDma: options.accurateSpuDma,
      packetCaptureLevel: options.packetCaptureLevel,
      tracePc: options.tracePc,
      traceDelayPc: options.traceDelayPc,
      traceDelayMs: options.traceDelayMs,
      watchAddress: options.watchAddress,
      watchSpuDmaAddress: options.watchSpuDmaAddress,
      captureSpuPutPc: options.captureSpuPutPc,
      captureSpuPutWord: options.captureSpuPutWord,
      watchSpuDmaLs: options.watchSpuDmaLs,
      watchStartFlip: options.watchStartFlip,
      watchSpuLs: options.watchSpuLs,
      watchSpuFaultEa: options.watchSpuFaultEa,
      watchSpuFaultEas: options.watchSpuFaultEas,
      watchPpuDescriptorPublish: options.watchPpuDescriptorPublish,
      descriptorWatchStartFlip: options.descriptorWatchStartFlip,
      captureSpuPutTransition: options.captureSpuPutTransition,
      watchSpuDmaSize: options.watchSpuDmaSize,
      captureSpuDmaOpcode: options.captureSpuDmaOpcode,
      captureSpuLive: options.captureSpuLive,
      spuDmaTraceRange: options.spuDmaTraceRange,
      captureSpuEntry: options.captureSpuEntry,
      captureSpuEventWait: options.captureSpuEventWait,
      captureSpuCall: options.captureSpuCall,
      captureSpuCallSkip: options.captureSpuCallSkip,
      captureSpuCallRegister: options.captureSpuCallRegister,
      captureSpuCallRegister2: options.captureSpuCallRegister2,
      captureSpuCallLs: options.captureSpuCallLs,
      captureSpuCallReturn: options.captureSpuCallReturn,
      captureSpuCallReturn2: options.captureSpuCallReturn2,
      captureSpuLsWrite: options.captureSpuLsWrite,
      mlaaCaptureStart: options.mlaaCaptureStart,
      mlaaSyncSpuCapture: options.mlaaSyncSpuCapture,
      mlaaVerifyBundle: options.mlaaVerifyBundle,
      directSubmitDraws: options.directSubmitDraws,
      readColorBuffers: options.readColorBuffers,
      tracePadDelivery: options.tracePadDelivery,
      captureSpuFault: options.captureSpuFault,
      captureDescriptorHistory: options.captureDescriptorHistory,
      packetTimeoutMs: options.packetTimeoutMs ?? Math.max(1_000, timeoutMs - 5_000),
      progressIntervalMs: options.progressIntervalMs,
      pthreadPoolSize: options.pthreadPoolSize,
      memoryMaximumMiB: options.memoryMaximumMiB,
      coreUrl: options.coreUrl,
      // A suspending core's file-touching entry points return promises, so the module thread awaits
      // them and boots on a thread of its own (runtime-smoke-worker.mjs)
      suspending: options.suspending === true,
      inputTrace: Array.isArray(options.inputTrace) ? options.inputTrace : undefined,
      recordInputs: options.recordInputs === true,
      saveState: options.saveState === true,
      saveStatePath: typeof options.saveStatePath === "string" ? options.saveStatePath : undefined,
      // RPCS3's WebGPU RSX backend always produces packets; page-side WebGPU
      // rendering is separately gated by options.render. Only an explicit
      // renderer: "null" selects NullGSRender (dispatch-only fixtures).
      renderer: options.renderer ?? "webgpu",
    }, directCanvas ? [directCanvas] : []);
  }).finally(() => {
    active = undefined;
    abortActiveRun = undefined;
  });
  return active;
}

// Ask the running worker for a thread/stack snapshot; it arrives as a
// runtime-progress event in the final result's event list.
function snapshot() {
  activeWorker?.postMessage({ type: "snapshot" });
}

// Frame-indexed pad states recorded from setPad() during this run.
// One request/reply exchange with the worker
function requestWorker(worker, requestType, replyType, timeoutMs = 10_000) {
  return new Promise((resolve) => {
    const timer = setTimeout(() => { worker.removeEventListener("message", onReply); resolve(undefined); }, timeoutMs);
    const onReply = (event) => {
      if (event.data?.type !== replyType) return;
      clearTimeout(timer);
      worker.removeEventListener("message", onReply);
      resolve(event.data);
    };
    worker.addEventListener("message", onReply);
    worker.postMessage({ type: requestType });
  });
}

function exportInputTrace() {
  const worker = activeWorker;
  if (!worker) return Promise.resolve(undefined);
  return new Promise((resolve) => {
    const onTrace = (event) => {
      if (event.data?.type !== "input-trace") return;
      worker.removeEventListener("message", onTrace);
      resolve(event.data);
    };
    worker.addEventListener("message", onTrace);
    worker.postMessage({ type: "export-input-trace" });
  });
}

// Resolves with the worker's shutdown report (stack high-water marks per
// thread name and the final working set) once RPCS3 has stopped.
function stop() {
  stopWebGPUPresentation();
  const worker = activeWorker;
  const shutdown = new Promise((resolve) => {
    if (!worker) { resolve(undefined); return; }
    const timer = setTimeout(() => resolve(undefined), 5_000);
    worker.addEventListener("message", (event) => {
      if (event.data?.type !== "runtime-shutdown") return;
      clearTimeout(timer);
      resolve(event.data);
    });
  });
  worker?.postMessage({ type: "shutdown" });
  if (worker) setTimeout(() => worker.terminate(), 5_000);
  activeWorker = undefined;
  releaseWebGPU(activeGpu);
  activeGpu = undefined;
  return shutdown;
}

window.__rpcs3Runtime = { run, stop, setPad, snapshot, exportInputTrace,
  abort: (message) => abortActiveRun?.(message) };
