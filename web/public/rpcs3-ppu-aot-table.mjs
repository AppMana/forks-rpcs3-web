import { dylinkInfo } from "./wasm-dylink.mjs";
import { broadcastAotLoad, openAotBundle } from "./rpcs3-aot-workers.mjs";
// Loads a title's compiled PPU blocks into RPCS3's function tables so the PPU
// pthreads call them directly (see web/host/rpcs3_web_pre.js for the per-worker
// side). One layout is computed here: each part gets a contiguous range of table
// indices for its `__0x<addr>` exports, RPCS3 learns (address, index) pairs
// through rpcs3_web_ppu_aot_register_many, and every Emscripten pthread worker
// instantiates the same modules at the same indices before it runs a thread.

// Imports the translator emits in wasm mode, bound to the runtime's direct
// dispatch exports (the native link table binds the same names the same way).
const bindings = Object.freeze({
  __check: "rpcs3_web_ppu_direct_check",
  __error: "rpcs3_web_ppu_direct_error",
  __ppu_trap: "rpcs3_web_ppu_direct_trap",
  __trap: "rpcs3_web_ppu_direct_trap",
  __syscall: "rpcs3_web_ppu_direct_syscall",
  __lv1call: "rpcs3_web_ppu_direct_lv1call",
  __hle_bridge: "rpcs3_web_ppu_direct_hle_bridge",
  __hle_call_fnid: "rpcs3_web_ppu_direct_hle_fnid",
  __get_tb: "rpcs3_web_ppu_direct_get_tb",
  __read_maybe_mmio32: "rpcs3_web_vm_mmio_read32",
  __write_maybe_mmio32: "rpcs3_web_vm_mmio_write32",
  __lwarx: "rpcs3_web_ppu_direct_lwarx",
  __lwarx_at: "rpcs3_web_ppu_direct_lwarx_at",
  __ldarx: "rpcs3_web_ppu_direct_ldarx",
  __ldarx_at: "rpcs3_web_ppu_direct_ldarx_at",
  __stwcx: "rpcs3_web_ppu_direct_stwcx",
  __stdcx: "rpcs3_web_ppu_direct_stdcx",
  fma: "rpcs3_web_libcall_fma",
  fmaf: "rpcs3_web_libcall_fmaf",
  fmod: "rpcs3_web_libcall_fmod",
  fmodf: "rpcs3_web_libcall_fmodf",
  memcpy: "rpcs3_web_libcall_memcpy",
  memmove: "rpcs3_web_libcall_memmove",
  memset: "rpcs3_web_libcall_memset",
  memcmp: "rpcs3_web_libcall_memcmp",
});

export async function loadPpuAotBundle({
  module, mainInstance, mainMemory, manifestUrl, bundle, expectedPolicy,
  readyTimeoutMs = 60_000, log = () => {},
}) {
  if (!(mainMemory instanceof WebAssembly.Memory)) throw new TypeError("mainMemory must be RPCS3's WebAssembly.Memory");
  bundle ??= openAotBundle("PPU", manifestUrl);
  if (bundle.kind !== "PPU" || bundle.manifestUrl !== manifestUrl) throw new Error("Mismatched PPU AOT bundle");
  const { startedAt } = bundle;
  const manifest = await bundle.manifest;
  if (expectedPolicy) {
    const mismatched = Object.entries(expectedPolicy)
      .filter(([key, value]) => manifest.codegen?.[key] !== value)
      .map(([key, value]) => `${key}=${JSON.stringify(manifest.codegen?.[key])} (need ${JSON.stringify(value)})`);
    if (mismatched.length) {
      log(`PPU AOT bundle: rejected stale codegen policy: ${mismatched.join(", ")}`);
      return null;
    }
  }
  if (manifest.hle !== undefined) {
    if (manifest.hle?.version !== 1 || !Array.isArray(manifest.hle.required) ||
        !manifest.hle.required.every(symbol => typeof symbol === "string") ||
        typeof mainInstance.exports.rpcs3_web_ppu_hle_catalog !== "function") {
      throw new Error("Unsupported PPU AOT HLE catalog");
    }
    const catalog = new Set(module.ccall("rpcs3_web_ppu_hle_catalog", "string", [], []).trimEnd().split("\n"));
    const missing = manifest.hle.required.find(symbol => !catalog.has(`${symbol}\t1`));
    if (missing !== undefined) throw new Error(`PPU AOT HLE binding unavailable: ${missing}`);
    log(`PPU AOT bundle: validated ${manifest.hle.required.length} required HLE symbols`);
  }
  const runtimeManifest = manifest.version === 1;
  const ps3recompManifest = manifest.version === 2
    && manifest.schema === "ppu-codegen-v2"
    && manifest.target === "wasm32";
  if ((!runtimeManifest && !ps3recompManifest) || !Array.isArray(manifest.parts)) {
    throw new Error("unsupported PPU AOT manifest");
  }
  const { descriptors, compiled, compileMs } = await bundle.compile();
  log(`PPU AOT bundle: compiled ${compiled.length} parts in ${Math.round(compileMs)} ms`);

  const table = mainInstance.exports.__indirect_function_table;
  if (!(table instanceof WebAssembly.Table)) throw new Error("the runtime did not export its function table");
  const tableBase = table.length;
  let cursor = tableBase;
  const parts = [];
  for (let index = 0; index < compiled.length; index += 1) {
    const wasm = compiled[index];
    const info = dylinkInfo(wasm);
    for (const imported of WebAssembly.Module.imports(wasm)) {
      if (imported.module === "GOT.mem" && imported.kind === "global" && imported.name === "__rpcs3_guest_pages") {
        if (typeof module._rpcs3_web_vm_page_table_address !== "function") {
          throw new Error("PPU bundle requires direct guest-page reads unsupported by this runtime");
        }
        continue;
      }
      if (imported.module === "GOT.mem" && imported.kind === "global" && imported.name === "__rpcs3_guest_write_pages") {
        if (typeof module._rpcs3_web_vm_write_page_table_address !== "function") {
          throw new Error("PPU bundle requires direct guest-page writes unsupported by this runtime");
        }
        continue;
      }
      if (imported.module === "GOT.mem" && imported.kind === "global" && imported.name === "__rpcs3_web_page_versions") {
        if (typeof module._rpcs3_web_versions_address !== "function") {
          throw new Error("PPU bundle requires the write-version array unsupported by this runtime");
        }
        continue;
      }
      if (imported.module === "GOT.mem" && imported.kind === "global" && imported.name === "__rpcs3_web_store_metadata") {
        if (typeof module._rpcs3_web_vm_store_metadata_address !== "function") {
          throw new Error("PPU bundle requires inline guest-store metadata unsupported by this runtime");
        }
        continue;
      }
      if (imported.module !== "env") throw new Error(`unsupported PPU AOT import module ${imported.module}.${imported.name}`);
      if (imported.kind !== "function") continue;
      if (imported.name.startsWith("rpcs3_web_vm_") || imported.name.startsWith("rpcs3_direct_hle_")) {
        // Direct exports of the core module, bound by identity like the VM
        // helpers (the native link table binds the same names the same way).
        bindingsFor(imported.name);
        continue;
      }
      if (!(imported.name in bindings)) throw new Error(`unsupported PPU AOT function import env.${imported.name}`);
    }
    if (!WebAssembly.Module.exports(wasm).some((entry) => entry.kind === "global" && entry.name.startsWith("__ppu_blocks_"))) {
      throw new Error(`PPU AOT part ${descriptors[index].url} carries no block table`);
    }
    const align = Math.max(1, 1 << info.memoryAlign);
    let memoryBase = 0;
    if (info.memorySize > 0) {
      const allocation = module._malloc(info.memorySize + align) >>> 0;
      memoryBase = (allocation + align - 1) & ~(align - 1);
      // __wasm_init_memory copies the passive data segments only when its flag word in this area is
      // zero; reused heap memory is not.
      new Uint8Array(mainMemory.buffer, memoryBase, info.memorySize).fill(0);
    }
    const elemBase = cursor;
    cursor += info.tableSize;
    // A worker must not call malloc before its thread runtime is initialized, so any side stack the
    // part still imports comes from a pool reserved here; workers claim slots with an atomic counter.
    let stackPool = null;
    if (WebAssembly.Module.imports(wasm).some((entry) => entry.kind === "global" && entry.name === "__stack_pointer")) {
      const slots = 64;
      const bytes = 65536;
      const base = module._malloc(16 + slots * bytes) >>> 0;
      new Uint8Array(mainMemory.buffer, base, 16).fill(0);
      stackPool = { base, slots, bytes };
    }
    parts.push({ module: wasm, memoryBase, elemBase, tableSize: info.tableSize, stackPool });
  }
  const load = {
    tableBase,
    tableSize: cursor - tableBase,
    parts,
    bindings: { ...bindings, ...Object.fromEntries(vmBindings) },
  };

  // Each side module owns one contiguous element segment. Publish these immutable spans
  // before guest execution, so portable PPU branches can retain tail calls.
  // Safari 27 beta requires per-instance spans for return_call_indirect; Chrome/Firefox/Dawn
  // share one WebAssembly.Table safely across all parts of the same bundle.
  if (module._rpcs3_web_ppu_register_instance_span) {
    const isSafari = typeof navigator === "object"
      && /^((?!chrome|android|chromium|crios).)*safari/i.test(navigator.userAgent || "");
    const anyLocal = parts.some((part, index) => part.tableSize && descriptors[index].localTableOnly === true);
    const allLocal = parts.length > 1 && parts.every((part, index) => part.tableSize && descriptors[index].localTableOnly === true);
    if (parts.length > 1 && !isSafari && globalThis.RPCS3_PPU_PER_PART_SPANS !== true && load.tableSize > 0) {
      module.ccall("rpcs3_web_ppu_register_instance_span", null, ["number", "number"],
        [load.tableBase, load.tableBase + load.tableSize]);
      log(`PPU AOT bundle: registered contiguous cross-shard tail-call span ${load.tableBase}+${load.tableSize} (anyLocal=${anyLocal} allLocal=${allLocal})`);
    } else {
      for (const [index, part] of parts.entries()) if (part.tableSize && descriptors[index].localTableOnly === true) {
        module.ccall("rpcs3_web_ppu_register_instance_span", null, ["number", "number"],
          [part.elemBase, part.elemBase + part.tableSize]);
      }
    }
  }
  log(`PPU AOT bundle: layout ${parts.length} parts at table ${tableBase}+${load.tableSize}`);
  const populateStartedAt = performance.now();
  // A bundle that carries its blocks in the manifest is registered without instantiating anything
  // here: this thread runs no PPU thread, and instantiating every part costs a function reference
  // per table entry, which a phone does not have room for. Workers still populate their own tables
  // when a PPU thread first runs on them.
  const prebuilt = descriptors.every((part) => typeof part.blocks === "string");
  if (prebuilt) {
    const decodedParts = [];
    let totalWords = 0;
    for (let position = 0; position < descriptors.length; position += 1) {
      const b64 = descriptors[position].blocks;
      let bytes;
      if (typeof Uint8Array.fromBase64 === "function") {
        bytes = Uint8Array.fromBase64(b64);
      } else {
        const bin = atob(b64);
        bytes = new Uint8Array(bin.length);
        for (let i = 0; i < bin.length; i += 1) bytes[i] = bin.charCodeAt(i);
      }
      const relative = new Uint32Array(bytes.buffer, bytes.byteOffset, bytes.byteLength >>> 2);
      const elemBase = load.parts[position].elemBase >>> 0;
      for (let entry = 1; entry < relative.length; entry += 2) {
        relative[entry] = (relative[entry] + elemBase) >>> 0;
      }
      decodedParts.push(relative);
      totalWords += relative.length;
    }
    if (!totalWords) throw new Error("PPU AOT bundle has no blocks");
    // Registration without instantiation still owns these indices. Otherwise a
    // later SPU bundle starts at the same table.length and a worker changing
    // roles overwrites one layout with the other while retaining both ready flags.
    if (table.length < cursor) table.grow(cursor - table.length);
    const pairBytes = module._malloc(totalWords * 4) >>> 0;
    const heapWords = new Uint32Array(mainMemory.buffer, pairBytes, totalWords);
    let wordOffset = 0;
    for (const partWords of decodedParts) {
      heapWords.set(partWords, wordOffset);
      wordOffset += partWords.length;
    }
    const blockCount = totalWords >>> 1;
    module.ccall("rpcs3_web_ppu_aot_register_many", null, ["number", "number"], [pairBytes, blockCount]);
    module._free(pairBytes);
    module.ccall("rpcs3_web_ppu_set_block_base", null, ["number"], [tableBase]);
    const registerMs = performance.now() - populateStartedAt;
    log(`PPU AOT bundle: registered ${blockCount} blocks from the manifest in ${Math.round(registerMs)} ms`);
    const ready = await broadcastAotLoad({ module, key: "rpcs3PpuAot", load, readyTimeoutMs });
    log(`PPU AOT bundle: ${ready.workersReady} workers acknowledged, ${ready.errors.length} errors`);
    if (ready.errors.length) throw new Error(`PPU AOT worker population failed: ${ready.errors[0]}`);
    return {
      parts: parts.length, blocks: blockCount, tableBase, tableSize: load.tableSize,
      sha1: typeof manifest.sha1 === "string" ? manifest.sha1 : null,
      bindings: load.bindings, compileMs, populateMs: registerMs, prebuilt: true,
      idleWorkersReady: ready.idleWorkersReady, idleWorkers: ready.idleWorkers,
      workersReady: ready.workersReady, workersSent: ready.workersSent,
      skippedRelocatable: manifest.parts.length - descriptors.length,
      totalMs: performance.now() - startedAt,
    };
  }
  // Older bundles carry no block lists, so this thread instantiates to read them out.
  const placed = module.rpcs3PopulatePpuAot(load);
  const pairs = [];
  // Read through the live memory: growth during population would leave a cached view stale.
  const heap = new Uint32Array(mainMemory.buffer);
  for (let position = 0; position < placed.parts.length; position += 1) {
    const part = placed.parts[position];
    // A shared module exports its data symbols as offsets from __memory_base.
    const memoryBase = load.parts[position].memoryBase;
    for (const [name, value] of Object.entries(part.instance.exports)) {
      if (!name.startsWith("__ppu_blocks_") || !(value instanceof WebAssembly.Global)) continue;
      const indexOf = part.instance.exports[`__ppu_block_index_${name.slice("__ppu_blocks_".length)}`];
      if (typeof indexOf !== "function") throw new Error(`${name} has no index function`);
      const address = (memoryBase + (value.value >>> 0)) >>> 0;
      const count = heap[address >>> 2];
      for (let entry = 0; entry < count; entry += 1) {
        const guest = heap[(address >>> 2) + 1 + entry];
        const index = indexOf(entry) >>> 0;
        if (index < part.elemBase || index >= part.elemBase + part.tableSize) {
          throw new Error(`block 0x${guest.toString(16)} placed at table index ${index} outside ${part.elemBase}+${part.tableSize}`);
        }
        pairs.push(guest, index);
      }
    }
  }
  if (!pairs.length) throw new Error("PPU AOT bundle has no blocks");
  const pairBytes = module._malloc(pairs.length * 4) >>> 0;
  new Uint32Array(mainMemory.buffer, pairBytes, pairs.length).set(pairs);
  module.ccall("rpcs3_web_ppu_aot_register_many", null, ["number", "number"], [pairBytes, pairs.length / 2]);
  module._free(pairBytes);
  const populateMs = performance.now() - populateStartedAt;
  log(`PPU AOT bundle: module worker populated and registered ${pairs.length / 2} blocks in ${Math.round(populateMs)} ms`);

  const ready = await broadcastAotLoad({ module, key: "rpcs3PpuAot", load, readyTimeoutMs });
  log(`PPU AOT bundle: ${ready.workersReady} workers acknowledged, ${ready.errors.length} errors`);
  if (ready.errors.length) throw new Error(`PPU AOT worker population failed: ${ready.errors[0]}`);
  const stats = {
    parts: parts.length,
    sha1: typeof manifest.sha1 === "string" ? manifest.sha1 : null,
    skippedRelocatable: manifest.parts.length - descriptors.length,
    blocks: pairs.length / 2,
    tableBase,
    tableSize: load.tableSize,
    compileMs,
    populateMs,
    idleWorkersReady: ready.idleWorkersReady,
    idleWorkers: ready.idleWorkers,
    workersReady: ready.workersReady,
    workersSent: ready.workersSent,
    totalMs: performance.now() - startedAt,
  };
  log(`PPU AOT bundle: ${stats.blocks} blocks in ${stats.parts} parts, table ${tableBase}+${stats.tableSize}, ${ready.workersReady}/${ready.idleWorkers} idle workers ready`);
  return stats;

  function bindingsFor(name) {
    if (!vmBindings.has(name)) vmBindings.set(name, name);
  }
}

const vmBindings = new Map();
