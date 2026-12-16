// Only immutable Wasm modules can be prepared concurrently. The runtime still
// validates its policy and HLE catalog and places SPU, then PPU, in one table.
export function openAotBundle(kind, manifestUrl, { eager = false } = {}) {
  const startedAt = performance.now();
  const manifest = fetch(manifestUrl).then(async response => {
    if (!response.ok) throw new Error(`${kind} AOT manifest fetch returned ${response.status} for ${manifestUrl}`);
    return response.json().catch(cause => {
      throw new Error(`${kind} AOT manifest is not valid JSON at ${manifestUrl}`, { cause });
    });
  });
  let preparation;
  const compile = () => preparation ??= manifest.then(async data => {
    if (!Array.isArray(data.parts)) throw new Error(`unsupported ${kind} AOT manifest`);
    const ppu = kind === "PPU";
    // PRX parts carry segment-relative block names and are linked separately.
    const descriptors = ppu ? data.parts.filter(part => !part.relocatable) : data.parts;
    const compiled = new Array(descriptors.length);
    let next = 0;
    await Promise.all(Array.from({ length: Math.min(ppu ? 8 : 4, descriptors.length) }, async () => {
      while (next < descriptors.length) {
        const index = next++;
        const part = descriptors[index];
        const response = await fetch(new URL(part.url, manifestUrl));
        if (!response.ok) throw new Error(`${kind} AOT part ${part.url} fetch returned ${response.status}`);
        compiled[index] = await WebAssembly.compileStreaming(response);
      }
    }));
    return { descriptors, compiled, compileMs: performance.now() - startedAt };
  });
  // Core startup can fail before a loader awaits the original promise.
  if (eager) compile().catch(() => {});
  return { manifest, compile, startedAt, manifestUrl, kind };
}

// Delivers an AOT table layout to every Emscripten pthread worker, present and
// future, and waits for the idle ones to acknowledge. WebAssembly tables are
// per instance, so each worker instantiates the same modules at the same
// indices (web/host/rpcs3_web_pre.js); it does so lazily, when a PPU or SPU
// thread first runs on it, so service threads do not pay the per-instance
// JS-heap cost. A worker busy running a thread reads its queue only once idle,
// so the message waits there and is applied before any later "run".
export function broadcastAotLoad({ module, key, load, readyTimeoutMs = 60_000 }) {
  const PThread = module.PThread;
  const populated = new WeakSet();
  const pending = new Map();
  const status = new Map();
  const ready = { workersReady: 0, errors: [] };
  const readyKey = `${key}Ready`;
  const errorKey = `${key}Error`;
  const send = (worker) => {
    if (populated.has(worker)) return;
    populated.add(worker);
    // Uncaught errors forwarded by the worker hook (stays registered for the worker's lifetime)
    worker.addEventListener("message", (event) => {
      const data = event.data;
      if (data && typeof data.rpcs3WorkerError === "string") {
        console.log(`[rpcs3 worker error] ${data.rpcs3WorkerError}`);
        // An uncaught error in a pthread worker reaches the page as an opaque ErrorEvent, so the
        // stack the worker hook forwarded is the only account of what actually failed
        self.postMessage({ type: "worker-error", error: data.rpcs3WorkerError.slice(0, 2000) });
      }
    });
    const promise = new Promise((resolve) => {
      worker.addEventListener("message", function listener(event) {
        const data = event.data;
        if (data && typeof data[readyKey] === "number") {
          worker.removeEventListener("message", listener);
          ready.workersReady += 1;
          status.set(worker, "ready");
          resolve();
        } else if (data && data[errorKey]) {
          worker.removeEventListener("message", listener);
          ready.errors.push(data[errorKey]);
          resolve();
        }
      });
    });
    pending.set(worker, promise);
    worker.postMessage({ [key]: load });
  };
  PThread.__rpcs3AotSenders ??= {};
  PThread.__rpcs3AotSenders[key] = send;
  const roleName = key === "rpcs3SpuAot" ? "spu" : key === "rpcs3PpuAot" ? "ppu" : null;
  const roleQuota = key === "rpcs3SpuAot" ? 8 : 24;
  if (roleName && PThread.unusedWorkers.length >= 32 && typeof module._rpcs3_web_rsx_spawn_flag_address === "function") {
    PThread.__rpcs3RoleScoped = true;
    module.rpcs3PinWorkerPools?.(module._rpcs3_web_rsx_spawn_flag_address() >>> 0);
  }
  const idle = [];
  if (PThread.__rpcs3RoleScoped && roleName) {
    for (const worker of PThread.unusedWorkers) {
      if (idle.length >= roleQuota) break;
      if (!worker.__rpcs3Role || worker.__rpcs3Role === roleName) {
        worker.__rpcs3Role = roleName;
        idle.push(worker);
      }
    }
    for (const worker of idle) send(worker);
  } else {
    idle.push(...PThread.unusedWorkers);
    for (const worker of idle) send(worker);
    for (const worker of Object.values(PThread.pthreads ?? {})) if (worker && typeof worker.postMessage === "function") send(worker);
  }
  const originalLoad = PThread.loadWasmModuleToWorker;
  PThread.loadWasmModuleToWorker = (worker) => {
    const result = originalLoad.call(PThread, worker);
    const maybeSend = () => {
      if (!PThread.__rpcs3RoleScoped || !roleName || worker.__rpcs3Role === roleName) send(worker);
    };
    if (result && typeof result.then === "function") {
      result.then(maybeSend, () => {});
    } else {
      maybeSend();
    }
    return result;
  };
  const originalReturn = PThread.returnWorkerToPool;
  PThread.returnWorkerToPool = (worker) => {
    originalReturn.call(PThread, worker);
    if (!PThread.__rpcs3RoleScoped || !roleName || worker.__rpcs3Role === roleName) send(worker);
  };
  return Promise.race([
    Promise.all(idle.map((worker) => pending.get(worker))),
    new Promise((resolve) => setTimeout(resolve, readyTimeoutMs)),
  ]).then(() => ({
    idleWorkers: idle.length,
    idleWorkersReady: idle.filter((worker) => status.get(worker) === "ready").length,
    workersReady: ready.workersReady,
    workersSent: pending.size,
    errors: ready.errors,
  }));
}
