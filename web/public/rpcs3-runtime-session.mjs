import { supportsSuspending } from "./rpcs3-suspending.mjs";

export async function runtimeOptions(target, overrides = {}, assetBase = import.meta.url) {
  const commercial = Boolean(
    target?.startsWith("/opfs/games/") ||
    (target?.startsWith("/opfs/") && (/lbp|littlebigplanet|BCUS98245|BCUS98372/i.test(target) || /\.iso(?:\/|$)/i.test(target)))
  );
  let bundles = {};
  let titleSerial;
  if (commercial) {
    try {
      const response = await fetch(new URL("./local-aot/index.json", assetBase));
      const contentType = response.headers?.get("content-type") || "";
      if (response.ok && (!contentType || contentType.includes("json"))) {
        const titles = (await response.json()).titles ?? [];
        const entry = titles.find((title) => title.disc === target)
          ?? titles.find((title) => title.serial && target.includes(title.serial))
          ?? (/\.SAVESTAT(?:\.zst)?$/i.test(target) && titles.length === 1 ? titles[0] : undefined);
        if (entry) {
          titleSerial = entry.serial;
          bundles = { ppuAotBundle: entry.ppu, spuAotBundle: entry.spu, prxAotIndex: entry.prx, strictAot: entry.strictAot === true };
          if (entry.ppuInlineWrites === true && (overrides.ppuAotBundle === undefined || overrides.ppuAotBundle === entry.ppu)) {
            bundles.ppuInlineWrites = true;
          }
        }
      }
    } catch {}
  }
  const options = {
    // A commercial title always starts on the fail-closed AOT path. Its live
    // EBOOT/PRX code is compiled to Wasm before execution, and the worker's
    // persistent cache supplies the same modules on later boots. Block-JIT is
    // disabled by default; fail-closed misses still compile synchronously
    // through the same AOT worker rather than executing PPU instructions.
    ...(commercial ? {
      directRenderer: true,
      bindGroupCache: true,
      ppuBackend: "aot",
      ppuFailClosed: true,
      ppuJit: false,
      autoRecomp: true,
      spuDecoder: "llvm",
      clockScale: 100,
    } : {}),
    ...bundles,
    ...Object.fromEntries(Object.entries(overrides).filter(([, value]) => value !== undefined)),
  };
  if (options.strictAot) {
    Object.assign(options, {
      autoRecomp: false,
      ppuBackend: "aot",
      ppuFailClosed: true,
      ppuJit: false,
      spuDecoder: overrides.spuDecoder === "llvm" ? "llvm" : "static",
    });
  }
  if (options.ppuJit) {
    // Tiered mode links the relocatable prebuilt firmware index, whose
    // codegen policy is inline reads/writes with wasm regions.
    options.ppuInlineReads ??= true;
    options.ppuInlineWrites ??= true;
    options.wasmRegions ??= true;
  }
  if (options.suspending === undefined) options.suspending = options.directRenderer && await supportsSuspending();
  if (options.suspending && !await supportsSuspending()) throw new Error("this core requires JSPI");
  const lbp2 = titleSerial === "BCUS98372" || /(?:^|\/)(?:BCUS98372|LittleBigPlanet\s*2|lbp2)/i.test(target ?? "");
  if (lbp2 && options.strictAot && options.suspending && options.directRenderer) {
    options.directSubmitDraws ??= 512;
    options.accurateSpuDma ??= true;
  }
  options.coreUrl ??= options.suspending ? "./core/jspi/rpcs3-web.mjs" : "./core/rpcs3-web.mjs";
  return options;
}

export function presentationCanvas(canvas, suspending) {
  return {
    gpuCanvas: suspending ? canvas.transferControlToOffscreen() : new OffscreenCanvas(canvas.width, canvas.height),
    view: suspending ? undefined : canvas.getContext("bitmaprenderer"),
  };
}

export function requestRuntime(worker, request, response, timeoutMs = 15_000) {
  return new Promise((resolve, reject) => {
    const cleanup = () => { clearTimeout(timer); worker.removeEventListener("message", listener); };
    const listener = ({ data }) => {
      if (data?.type !== response) return;
      cleanup();
      resolve(data);
    };
    const timer = setTimeout(() => { cleanup(); reject(new Error(`${request.type} timed out`)); }, timeoutMs);
    worker.addEventListener("message", listener);
    worker.postMessage(request);
  });
}

export function frameCount(frame) {
  return frame.emuFlipId ?? frame.workingSet?.flipCounter ?? frame.frameSequence ?? 0;
}
