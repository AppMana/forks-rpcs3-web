import { dylinkInfo } from "./wasm-dylink.mjs";
import { broadcastAotLoad, openAotBundle } from "./rpcs3-aot-workers.mjs";
export { dylinkInfo } from "./wasm-dylink.mjs";
// Loads a title's compiled SPU programs into RPCS3's function tables so the SPU
// pthreads call them directly (web/host/rpcs3_web_pre.js holds the per-worker
// side). Every exported `__spu-0x<entry>-<hash>` program gets a table index;
// RPCS3 learns (entry address, index) pairs through
// rpcs3_web_spu_aot_register_many. A program verifies its own local-store
// contents at entry, so no program data travels to the browser.

// Imports the SPU LLVM translator emits in wasm mode, bound to the runtime's
// direct dispatch exports (the native link table binds the same helpers).
const bindings = Object.freeze({
  spu_escape: "rpcs3_web_spu_direct_escape",
  spu_dispatch: "rpcs3_web_spu_direct_dispatch",
  spu_dispatcher: "rpcs3_web_spu_direct_dispatcher_address",
  spu_exec_check_state: "rpcs3_web_spu_direct_check_state",
  spu_exec_mfc_cmd: "rpcs3_web_spu_direct_mfc_cmd",
  spu_exec_mfc_cmd_saveable: "rpcs3_web_spu_direct_mfc_cmd_saveable",
  spu_read_channel: "rpcs3_web_spu_direct_read_channel",
  spu_read_channel_count: "rpcs3_web_spu_direct_read_channel_count",
  spu_read_in_mbox: "rpcs3_web_spu_direct_read_in_mbox",
  spu_read_decrementer: "rpcs3_web_spu_direct_read_decrementer",
  spu_read_events: "rpcs3_web_spu_direct_read_events",
  spu_read_events_committed: "rpcs3_web_spu_direct_read_events",
  spu_get_events: "rpcs3_web_spu_direct_get_events",
  spu_write_channel: "rpcs3_web_spu_direct_write_channel",
  spu_list_unstall: "rpcs3_web_spu_direct_list_unstall",
  spu_check_interrupts: "rpcs3_web_spu_direct_check_interrupts",
  spu_syscall: "rpcs3_web_spu_direct_syscall",
  spu_unknown: "rpcs3_web_spu_direct_unknown",
  spu_web_fatal: "rpcs3_web_spu_direct_fatal",
  spu_memcpy: "rpcs3_web_spu_direct_memcpy",
  wait_on_spu_channel: "rpcs3_web_spu_direct_wait_on_channel",
  wait_spu_inbox: "rpcs3_web_spu_direct_wait_inbox",
  get_timebased_time: "rpcs3_web_spu_direct_get_tb",
});
const patchpointPattern = /^__spu-0x[0-9a-f]+-.+-(?:pp|chunkpp)-/i;
const programPattern = /^__spu-0x([0-9a-f]+)-/i;

// Program export names of a module in the order the worker hook places them.
export function programExports(module, exports = WebAssembly.Module.exports(module)) {
  const names = [];
  for (const exported of exports) {
    if (exported.kind === "function" && programPattern.test(exported.name)) names.push(exported.name);
  }
  return names;
}

export async function loadSpuAotBundle({
  module, mainInstance, mainMemory, manifestUrl, bundle, regions = true, wgsl = false, wgslMinPrefix = 32,
  hleBoundaries = false, readyTimeoutMs = 60_000, log = () => {},
}) {
  if (!(mainMemory instanceof WebAssembly.Memory)) throw new TypeError("mainMemory must be RPCS3's WebAssembly.Memory");
  bundle ??= openAotBundle("SPU", manifestUrl);
  if (bundle.kind !== "SPU" || bundle.manifestUrl !== manifestUrl) throw new Error("Mismatched SPU AOT bundle");
  const { startedAt } = bundle;
  const manifest = await bundle.manifest;
  if (manifest.version !== 1 || !Array.isArray(manifest.parts)) throw new Error("unsupported SPU AOT manifest");
  const boundaryAddress = hleBoundaries ? module._rpcs3_web_spu_dispatch_boundaries?.() >>> 0 : 0;
  const hasHleBoundary = (programs) => {
    if (!boundaryAddress) return false;
    const bitmap = new Uint32Array(mainMemory.buffer, boundaryAddress, 2048);
    return programs.some(name => {
      const pc = Number(/^__spu-(0x[0-9a-f]+)-/i.exec(name)?.[1]);
      return Number.isSafeInteger(pc) && pc >= 0 && pc < 0x40000 &&
        (bitmap[pc >>> 7] & (1 << ((pc >>> 2) & 31))) !== 0;
    });
  };
  let kernels;
  if (wgsl) {
    const { spuWgslWritesCode, spuWgslEntryPrefixLength } = await import("./rpcs3-spu-wgsl.mjs");
    if (!Array.isArray(manifest.wgsl) || manifest.wgsl.length === 0) throw new Error("SPU AOT bundle has no WGSL kernels");
    const validBlock = ({ entryPc, inputWords }) => (entryPc & 0x3fffc) === entryPc
      && Array.isArray(inputWords) && inputWords.length >= 1 && inputWords.length <= 128
      && inputWords.every((word) => (word >>> 0) === word);
    const validAddresses = (addresses) => Array.isArray(addresses) && addresses.length <= 12 * 128
      && addresses.every((address) => (address & 0x3fff0) === address)
      && new Set(addresses).size === addresses.length;
    const validEntryAddresses = (addresses) => Array.isArray(addresses) && addresses.length <= 12 * 128
      && addresses.every(address => address && (address.offset & 0x3ffff) === address.offset
        && Array.isArray(address.registers) && address.registers.length >= 1 && address.registers.length <= 2
        && address.registers.every(register => Number.isInteger(register) && register >= 0 && register < 128));
    kernels = manifest.wgsl.map(({ entryPc, inputWords, continuations = [], localReads = [], localWrites = [],
      entryLocalReads = [], entryLocalWrites = [], registers, packedCounters, minCycles, maxCycles, initializesCounters, entryPoint, url }) => {
      if (!validBlock({ entryPc, inputWords }) || !Array.isArray(continuations) || continuations.length > 11
        || !continuations.every((block) => block && validBlock(block))
        || !validAddresses(localReads) || !validAddresses(localWrites)
        || !validEntryAddresses(entryLocalReads) || !validEntryAddresses(entryLocalWrites)
        || spuWgslWritesCode(localWrites, [{ entryPc, inputWords }, ...continuations])
        || (registers !== undefined && (!Array.isArray(registers) || registers.length > 128
          || new Set(registers).size !== registers.length
          || !registers.every((register) => Number.isInteger(register) && register >= 0 && register < 128)))
        || (maxCycles !== undefined && (!Number.isInteger(maxCycles) || maxCycles < inputWords.length || maxCycles > 4096))
        || (minCycles !== undefined && (!Number.isInteger(minCycles) || minCycles < 1 || minCycles > (maxCycles ?? inputWords.length)))
        || (initializesCounters !== undefined && typeof initializesCounters !== "boolean")
        || (packedCounters !== undefined && (packedCounters !== true || !registers?.length || registers.length >= 128
          || localReads.length || localWrites.length || entryLocalReads.length || entryLocalWrites.length))
        || typeof entryPoint !== "string" || !/^[A-Za-z_]\w*$/.test(entryPoint) || typeof url !== "string") {
        throw new Error("invalid SPU WGSL kernel");
      }
      return { entryPc, inputWords, continuations, localReads, localWrites, entryLocalReads, entryLocalWrites,
        registers, packedCounters, minCycles, maxCycles, initializesCounters, entryPoint, url: new URL(url, manifestUrl).href };
    });
    if (!Number.isInteger(wgslMinPrefix) || wgslMinPrefix < 0 || wgslMinPrefix > 128) {
      throw new Error("SPU WGSL minimum entry prefix must be an integer from 0 to 128");
    }
    if (wgslMinPrefix) {
      kernels = kernels.filter(({ inputWords, minCycles }) => (minCycles ?? spuWgslEntryPrefixLength(inputWords)) >= wgslMinPrefix);
      log(`SPU AOT bundle: kept ${kernels.length} of ${manifest.wgsl.length} WGSL kernels with at least ${wgslMinPrefix} instructions before returning to Wasm`);
    }
  }
  if (manifest.dispatchMarkerAbi !== undefined && (manifest.dispatchMarkerAbi !== 1
    || mainInstance.exports.rpcs3_web_spu_dispatch_marker_abi?.() !== 1)) {
    throw new Error("unsupported SPU dispatch marker ABI");
  }
  const { compiled, compileMs } = await bundle.compile();
  log(`SPU AOT bundle: compiled ${compiled.length} parts in ${Math.round(compileMs)} ms`);

  const table = mainInstance.exports.__indirect_function_table;
  if (!(table instanceof WebAssembly.Table)) throw new Error("the runtime did not export its function table");
  const tableBase = table.length;
  let cursor = tableBase;
  const parts = [];
  const pairs = [];
  const overlaySymbols = new Map();
  const boundNames = { ...bindings };
  let exportedPrograms = 0;
  const regionRegister = `rpcs3_web_spu_register_chain_span_v${manifest.chainAbi >= 4 ? manifest.chainAbi : 3}`;
  // Keep table ownership fixed when isolating a region in a title replay.
  const manifestFragment = new URL(manifestUrl).hash;
  const regionWindow = /(?:#|&)regions=(\d+)-(\d+)(?:&|$)/.exec(manifestFragment);
  const chainEnabled = !/(?:#|&)chain=0(?:&|$)/.test(manifestFragment);
  const regionFirst = regionWindow ? Number(regionWindow[1]) : 0;
  const regionEnd = regionWindow ? Number(regionWindow[2]) : Infinity;
  let regionOrdinal = 0;
  let selectedRegions = 0;
  const selectedRegionSymbols = [];
  for (let index = 0; index < compiled.length; index += 1) {
    const wasm = compiled[index];
    const info = dylinkInfo(wasm);
    let importsTable = false;
    let legacyEventRead = false;
    const imports = WebAssembly.Module.imports(wasm);
    for (const imported of imports) {
      if (imported.module !== "env") throw new Error(`unsupported SPU AOT import module ${imported.module}.${imported.name}`);
      if (imported.kind === "table" && imported.name === "__indirect_function_table") { importsTable = true; continue; }
      if (imported.kind !== "function") continue;
      if (imported.name === "spu_read_events") legacyEventRead = true;
      if (imported.name in boundNames) continue;
      if (patchpointPattern.test(imported.name)) {
        boundNames[imported.name] = "rpcs3_web_spu_direct_patchpoint";
        continue;
      }
      throw new Error(`unsupported SPU AOT function import env.${imported.name}`);
    }
    const exports = WebAssembly.Module.exports(wasm);
    const functionNames = new Set(exports.filter(({ kind }) => kind === "function").map(({ name }) => name));
    const names = programExports(wasm, exports);
    if (!names.length) throw new Error(`SPU AOT part ${manifest.parts[index].url} exports no programs`);
    exportedPrograms += names.length;
    const hasChain = functionNames.has("rpcs3_spu_run_chain");
    if (hasChain && ![1, 2, 3, 4, 5].includes(manifest.chainAbi)) throw new Error("unsupported SPU chain ABI");
    const hasProfile = functionNames.has("rpcs3_spu_run_chain_profile");
    if (hasProfile && (![2, 3, 4, 5].includes(manifest.chainAbi) || typeof mainInstance.exports.rpcs3_web_spu_register_chain_span_v2 !== "function")) {
      throw new Error("SPU chain edge profiling requires ABI 2 runtime support");
    }
    if (hasChain && typeof mainInstance.exports.rpcs3_web_spu_register_chain_span !== "function") {
      throw new Error("SPU same-instance chaining unsupported by this runtime");
    }
    const align = Math.max(1, 1 << info.memoryAlign);
    let memoryBase = 0;
    if (info.memorySize > 0) {
      const allocation = module._malloc(info.memorySize + align) >>> 0;
      memoryBase = (allocation + align - 1) & ~(align - 1);
      new Uint8Array(mainMemory.buffer, memoryBase, info.memorySize).fill(0);
    }
    let stackPool = null;
    if (imports.some((entry) => entry.kind === "global" && entry.name === "__stack_pointer")) {
      const slots = 64;
      const bytes = 65536;
      const base = module._malloc(16 + slots * bytes) >>> 0;
      new Uint8Array(mainMemory.buffer, base, 16).fill(0);
      stackPool = { base, slots, bytes };
    }
    const elemBase = cursor;
    cursor += importsTable ? info.tableSize : 0;
    const exportBase = cursor;
    cursor += names.length;
    const chainIndex = hasChain ? cursor++ : 0;
    const profileIndex = hasProfile ? cursor++ : 0;
    const partHasHleBoundary = hasHleBoundary(names);
    const useWgslChain = (kernels?.length || partHasHleBoundary) && functionNames.has("rpcs3_spu_run_chain_wgsl");
    if (useWgslChain && (!hasChain || typeof mainInstance.exports.rpcs3_web_spu_register_chain_span_wgsl !== "function")) {
      throw new Error("SPU WGSL chains require runtime support");
    }
    const wgslChainIndex = useWgslChain ? cursor++ : 0;
    const linkedRegions = manifest.parts[index].linkedRegions || [];
    if (!Array.isArray(linkedRegions)) throw new Error("invalid SPU region descriptors");
    if (linkedRegions.length && (!hasChain || ![3, 4, 5].includes(manifest.chainAbi)
      || typeof mainInstance.exports[regionRegister] !== "function")) {
      throw new Error(`SPU regions require ABI ${manifest.chainAbi} runtime support`);
    }
    const usedPrograms = new Set();
    const regionEntries = linkedRegions.map(region => {
      if (!Array.isArray(region.programs) || region.programs.length < 2
        || region.programs.length > (manifest.chainAbi === 5 ? 6 : 3)
        || !/^__spu-rx[0-9a-f]+$/.test(region.symbol)
        || !/^rpcs3_spu_region_aliases_[0-9a-f]+$/.test(region.aliases)) throw new Error("invalid SPU region descriptor");
      for (const name of [region.symbol, region.aliases]) if (!functionNames.has(name)) {
        throw new Error(`SPU region export missing: ${name}`);
      }
      const targets = region.programs.map(name => {
        const position = names.indexOf(name);
        if (position < 0 || usedPrograms.has(name)) throw new Error("SPU region members must be distinct programs in this part");
        usedPrograms.add(name);
        return exportBase + position;
      });
      return { ...region, targets, index: cursor++ };
    });
    const useRegions = regions && regionEntries.length > 0;
    const regionMap = useRegions ? module._malloc(names.length * 4) >>> 0 : 0;
    if (useRegions && !regionMap) throw new Error("SPU region map allocation failed");
    if (regionMap) {
      const map = new Uint32Array(mainMemory.buffer, regionMap, names.length);
      map.fill(0);
      for (const [offset, entry] of regionEntries.entries()) {
        const ordinal = regionOrdinal + offset;
        if (ordinal < regionFirst || ordinal >= regionEnd) continue;
        // Older regions continue in the plain chain instead of returning to the dispatcher.
        if (partHasHleBoundary && (manifest.chainAbi < 5 || hasHleBoundary(entry.programs))) continue;
        for (const target of entry.targets) map[target - exportBase] = entry.index;
        selectedRegions++;
        if (regionWindow && selectedRegionSymbols.length < 4) selectedRegionSymbols.push(entry.symbol);
      }
    }
    regionOrdinal += regionEntries.length;
    parts.push({ regionEntries, regionMap, memorySize: info.memorySize, module: wasm, memoryBase, elemBase, importsTable, tableSize: importsTable ? info.tableSize : 0, exportBase, exportCount: names.length, stackPool, chainIndex, profileIndex, wgslChainIndex });
    for (let position = 0; position < names.length; position += 1) {
      const pc = Number.parseInt(programPattern.exec(names[position])[1], 16) >>> 0;
      // Older bundles can call the blocking event helper with stale GPR memory.
      if (legacyEventRead && (pc === 0x00cc8 || pc === 0x02310)) continue;
      pairs.push(pc, exportBase + position);
      // Rebuilt parts precede the base bundle. Overlay activation must use
      // the same first candidate as ordinary dispatch for a repeated symbol.
      if (manifest.overlays?.length && !overlaySymbols.has(names[position])) {
        overlaySymbols.set(names[position], exportBase + position);
      }
    }
  }
  // Diagnosis aid: `manifest.json#range=lo-hi` registers only programs [lo, hi) in placement order.
  const range = /#range=(\d+)-(\d+)/.exec(manifestUrl);
  if (range) {
    const lo = Number(range[1]);
    const hi = Number(range[2]);
    const kept = [];
    for (let entry = 0; entry < pairs.length / 2; entry += 1) {
      if (entry >= lo && entry < hi) kept.push(pairs[entry * 2], pairs[entry * 2 + 1]);
    }
    log(`SPU AOT bundle: registering programs ${lo}-${hi} of ${pairs.length / 2}`);
    pairs.length = 0;
    pairs.push(...kept);
  }
  const load = { initializeRegionAliases: true, tableBase, tableSize: cursor - tableBase, parts, bindings: boundNames };
  if (kernels?.length) {
    const addresses = Uint32Array.from(kernels.flatMap(({ entryPc, inputWords }) => [entryPc, inputWords[0]]));
    const address = module._malloc(addresses.byteLength);
    if (!address) throw new Error("could not allocate SPU WGSL entries");
    try {
      new Uint32Array(mainMemory.buffer, address, addresses.length).set(addresses);
      module.ccall("rpcs3_web_spu_wgsl_register", null, ["number", "number"], [address, kernels.length]);
    } finally {
      module._free(address);
    }
    load.wgsl = { runtimeUrl: new URL("./rpcs3-spu-wgsl-runtime.mjs", import.meta.url).href, entries: kernels };
    const regions = kernels.filter(({ maxCycles }) => maxCycles !== undefined).length;
    const packed = kernels.filter((kernel) => kernel.packedCounters).length;
    const stores = kernels.filter((kernel) => kernel.localWrites.length || kernel.entryLocalWrites.length).length;
    log(`SPU AOT bundle: registered ${kernels.length} WGSL kernels, including ${regions} fused regions, ${packed} with packed counters, and ${stores} with local-store writes`);
  }
  log(`SPU AOT bundle: layout ${pairs.length / 2} programs in ${parts.length} parts at table ${tableBase}+${load.tableSize}`);
  if (regionOrdinal) {
    const range = regionWindow ? ` for [${regionFirst}, ${regionEnd})` : "";
    const symbols = selectedRegionSymbols.length ? ` (${selectedRegionSymbols.join(", ")})` : "";
    log(`SPU AOT bundle: selected ${selectedRegions} of ${regionOrdinal} Wasm regions${range}${symbols}`);
  }

  const populateStartedAt = performance.now();
  const placed = module.rpcs3PopulateSpuAot(load);
  if (placed !== exportedPrograms) throw new Error(`placed ${placed} programs, expected ${exportedPrograms}`);
  load.initializeRegionAliases = false;
  if (!chainEnabled) log("SPU AOT bundle: chain registration disabled for replay");
  for (const part of chainEnabled ? parts : []) {
    const values = [part.exportBase, part.exportBase + part.exportCount, part.chainIndex];
    if (part.wgslChainIndex) {
      values.push(part.profileIndex, part.regionMap || 0, Number(Boolean(part.regionMap && manifest.chainAbi >= 5)), part.wgslChainIndex);
      if (!module.ccall("rpcs3_web_spu_register_chain_span_wgsl", "number", values.map(() => "number"), values)) {
        throw new Error("runtime rejected SPU WGSL chain module bounds");
      }
      continue;
    }
    if (part.profileIndex || part.regionMap) values.push(part.profileIndex);
    if (part.regionMap) values.push(part.regionMap);
    if (part.chainIndex && !module.ccall(part.regionMap ? regionRegister : part.profileIndex ? "rpcs3_web_spu_register_chain_span_v2" : "rpcs3_web_spu_register_chain_span", "number",
      values.map(() => "number"), values)) {
      throw new Error("runtime rejected SPU chain module bounds");
    }
  }
  const wgslChains = chainEnabled ? parts.filter(({ wgslChainIndex }) => wgslChainIndex).length : 0;
  if (wgslChains) log(`SPU AOT bundle: installed ${wgslChains} WGSL chain runners`);
  const pairBytes = module._malloc(pairs.length * 4) >>> 0;
  new Uint32Array(mainMemory.buffer, pairBytes, pairs.length).set(pairs);
  module.ccall("rpcs3_web_spu_aot_register_many", null, ["number", "number"], [pairBytes, pairs.length / 2]);
  module._free(pairBytes);
  if (!range) {
    for (const { signature, extent, entries } of manifest.overlays ?? []) {
      if (!Array.isArray(signature) || signature.length !== 4 || !signature.every(Number.isInteger) ||
          !Number.isInteger(extent) || extent < 16 || extent > 0x40000 || !Array.isArray(entries) || !entries.length) {
        throw new Error("invalid SPU overlay catalog");
      }
      const words = new Uint32Array(5 + entries.length * 3);
      words.set(signature);
      words[4] = extent;
      entries.forEach(([offset, opcode, name], index) => {
        const target = overlaySymbols.get(name);
        if (!target || !Number.isInteger(offset) || offset < 0 || offset + 4 > extent || offset % 4 ||
            !Number.isInteger(opcode) || !opcode) {
          throw new Error(`invalid SPU overlay entry ${name}`);
        }
        words.set([offset, target, opcode], 5 + index * 3);
      });
      const address = module._malloc(words.byteLength) >>> 0;
      if (!address) throw new Error("SPU overlay allocation failed");
      try {
        new Uint32Array(mainMemory.buffer, address, words.length).set(words);
        if (!module.ccall("rpcs3_web_spu_aot_register_overlay", "number", ["number", "number"], [address, entries.length])) {
          throw new Error("runtime rejected SPU overlay");
        }
      } finally {
        module._free(address);
      }
    }
  }
  const populateMs = performance.now() - populateStartedAt;
  log(`SPU AOT bundle: module worker populated and registered in ${Math.round(populateMs)} ms`);

  const ready = await broadcastAotLoad({ module, key: "rpcs3SpuAot", load, readyTimeoutMs });
  log(`SPU AOT bundle: ${ready.workersReady} workers acknowledged, ${ready.errors.length} errors`);
  if (ready.errors.length) throw new Error(`SPU AOT worker population failed: ${ready.errors[0]}`);
  return {
    parts: parts.length,
    programs: pairs.length / 2,
    tableBase,
    tableSize: load.tableSize,
    bindings: load.bindings,
    compileMs,
    populateMs,
    idleWorkersReady: ready.idleWorkersReady,
    idleWorkers: ready.idleWorkers,
    workersReady: ready.workersReady,
    totalMs: performance.now() - startedAt,
  };
}
