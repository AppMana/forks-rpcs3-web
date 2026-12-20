import { createHash } from "node:crypto";
import { readFile, writeFile } from "node:fs/promises";
import { analyzeSpuLeafRegisterFlow, compileSpuBlockToWgsl, compileSpuLeafToWgsl, compileSpuRegionToWgsl, spuWgslDirectTargets, spuWgslEntryPrefixLength } from "../public/rpcs3-spu-wgsl.mjs";

const [imagePath, ...options] = process.argv.slice(2);
const localWords = options.find(option => option.startsWith("--local-words="));
const captureRegisters = options.find(option => option.startsWith("--capture-registers="));
if (localWords || captureRegisters) {
  const lsSize = 0x40000;
  const range = localWords?.slice("--local-words=".length).split(":") ?? ["0", "0"];
  const number = value => value?.trim() ? Number(value) : NaN;
  const [address, count] = range.map(number);
  const registers = captureRegisters?.slice("--capture-registers=".length).split(",").map(number) ?? [];
  if (options.length !== Number(Boolean(localWords)) + Number(Boolean(captureRegisters)) ||
      range.length !== 2 || !Number.isInteger(address) || address < 0 || address % 4 || !Number.isInteger(count) ||
      count < Number(Boolean(localWords)) || count > 32 || address + count * 4 > lsSize || registers.length > 24 ||
      registers.some(register => !Number.isInteger(register) || register < 0 || register > 127)) {
    throw new Error("usage: inspect-spu-wgsl.mjs CAPTURE.ls [--local-words=ALIGNED_ADDRESS:COUNT] [--capture-registers=REG,...]");
  }
  const store = localWords && await readFile(imagePath);
  const gprs = captureRegisters && await readFile(`${imagePath}.gpr`);
  if ((store && store.length !== lsSize) || (gprs && gprs.length !== 0x800)) {
    throw new Error("Expected a single SPU local-store or register snapshot");
  }
  const hex = word => `0x${word.toString(16).padStart(8, "0")}`;
  if (store) console.log(JSON.stringify({ address: hex(address), words: Array.from({ length: count }, (_, index) =>
    hex(store.readUInt32BE(address + index * 4))) }));
  if (gprs) console.log(JSON.stringify({ preferredLanes: Object.fromEntries(registers.map(register =>
    [`r${register}`, hex(gprs.readUInt32LE(register * 16 + 12))])) }));
  process.exit(0);
}
if (options.length === 1 && ["--pair-effects", "--pairing-abi"].includes(options[0])) {
  const localStoreSize = 0x40000;
  const [capture, registers] = await Promise.all([readFile(imagePath), readFile(`${imagePath}.gpr`)]);
  if (capture.length !== localStoreSize * 2 || registers.length !== 4096) {
    throw new Error("expected paired SPU local-store and GPR captures");
  }
  const registerSize = 16;
  const entryLane = reg => registers.readUInt32LE(reg * registerSize + 12);
  if (options[0] === "--pairing-abi") {
    console.log(JSON.stringify({
      recordOffset: entryLane(8), orientation: entryLane(9), candidates: entryLane(10) & 0xffffff, width: entryLane(11) / 4,
    }));
    process.exit(0);
  }
  const registerCount = 128;
  const changedRegisters = [];
  for (let reg = 0; reg < registerCount; reg++) {
    const start = reg * registerSize;
    const after = registerSize * registerCount + start;
    if (!registers.subarray(start, start + registerSize).equals(registers.subarray(after, after + registerSize))) {
      changedRegisters.push(reg);
    }
  }
  const changedLocalStore = [];
  for (let byte = 0; byte < localStoreSize; byte += 4) {
    if (capture.readUInt32LE(byte) === capture.readUInt32LE(localStoreSize + byte)) continue;
    const last = changedLocalStore.at(-1);
    if (last?.end === byte) last.end += 4;
    else changedLocalStore.push({ start: byte, end: byte + 4 });
  }
  const entryLanes = Array.from({ length: 8 }, (_, reg) => entryLane(reg));
  console.log(JSON.stringify({ entryLanes, changedRegisters, changedLocalStore }));
  process.exit(0);
}
const entryImage = options.find(option => option.startsWith("--entry-image="))?.slice("--entry-image=".length);
if (entryImage && options.length === 1) {
  const capture = await readFile(imagePath);
  if (capture.length !== 0x80000) throw new Error("expected a paired SPU call capture");
  await writeFile(entryImage, capture.subarray(0, 0x40000), { flag: "wx" });
  process.exit(0);
}
const leaf = options.includes("--leaf");
const validate = options.includes("--validate-webgpu");
const batched = options.includes("--batch");
const skipCompleted = options.includes("--skip-completed");
const stores = options.includes("--stores");
const cfg = options.includes("--cfg");
const loopLiveness = options.includes("--loop-liveness");
const recurrenceOption = options.find(option => option === "--loop-recurrences" ||
  option.startsWith("--loop-recurrences=") || option.startsWith("--loop-slice="));
const recurrenceRegisters = recurrenceOption?.split("=")[1]?.split(",").map(Number) ?? [];
const instructions = options.includes("--instructions");
const regionCatalogPath = options.find(option => option.startsWith("--region-catalog="))?.slice("--region-catalog=".length);
const range = options.find(option => option.startsWith("--end="));
const output = options.find(option => option.startsWith("--output="))?.slice("--output=".length);
const entries = options.filter(option => !["--leaf", "--batch", "--skip-completed", "--validate-webgpu", "--stores", "--cfg", "--loop-liveness", "--instructions"].includes(option)
  && !option.startsWith("--output=") && !option.startsWith("--region-catalog=") && option !== range && option !== recurrenceOption);
const localStoreBytes = 256 * 1024;
const addresses = entries.map(Number);
if (!imagePath || !addresses.length || ((batched || skipCompleted || validate) && !leaf) || (output && (!leaf || addresses.length !== 1)) ||
  (regionCatalogPath && (instructions || leaf || cfg || stores || loopLiveness || recurrenceOption || range)) ||
  recurrenceRegisters.some(register => !Number.isInteger(register) || register < 0 || register > 127) ||
  addresses.some(pc => !Number.isInteger(pc) || pc < 0 || pc >= localStoreBytes || pc % 4)) {
  throw new Error("usage: inspect-spu-wgsl.mjs LOCAL_STORE [--region-catalog=PATH | --leaf [--batch] [--skip-completed] [--validate-webgpu] [--output=SHADER.wgsl] | --stores | --cfg | --loop-liveness | --loop-recurrences[=REG,...] | --loop-slice=REG,... | --instructions [--end=PC]] PC [PC ...], or PAIRED_CALL [--entry-image=PATH | --pair-effects | --pairing-abi]");
}

function selfLoopDependencies(body) {
  // Follow register dataflow through the straight-line body. A load depends on
  // its address registers here; possible local-store aliases need a separate audit.
  const assigned = new Map();
  const lastWrites = new Map();
  const inputsOf = expression => {
    const registers = new Set();
    const operations = new Set();
    for (const [, reg] of expression.matchAll(/ctx\.gpr\[(\d+)u\]/g)) {
      const definition = assigned.get(+reg);
      if (!definition) registers.add(+reg);
      else {
        for (const input of definition.registers) registers.add(input);
        for (const operation of definition.operations) operations.add(operation);
      }
    }
    return { registers, operations };
  };
  const stores = [];
  const lines = body.split("\n");
  for (const [index, line] of lines.entries()) {
    const setRegister = /^  ctx\.gpr\[(\d+)u\] = (.*);$/.exec(line);
    if (setRegister) {
      const inputs = inputsOf(setRegister[2]);
      inputs.operations.add(index);
      const expression = setRegister[2].replace(/ctx\.gpr\[(\d+)u\]/g, (_, register) =>
        assigned.get(+register)?.hash ?? `r${register}`);
      inputs.hash = createHash("sha256").update(expression).digest("hex");
      assigned.set(+setRegister[1], inputs);
      lastWrites.set(+setRegister[1], setRegister[2].replace(/ctx\.gpr\[(\d+)u\]/g, "r$1"));
    }
    const store = /^  spu_stqd\((.*),\s*(ctx\.gpr\[\d+u\])\);$/.exec(line);
    if (store) stores.push({ address: inputsOf(store[1]).registers, value: inputsOf(store[2]).registers });
  }
  return { stores, assigned, lastWrites, lines };
}

function printLoopLiveness(graph) {
  const flow = analyzeSpuLeafRegisterFlow([...graph.values()]);
  const predecessors = new Map([...graph.keys()].map(pc => [pc, new Set()]));
  for (const [pc, block] of graph) {
    for (const target of block.successors) predecessors.get(target).add(pc);
  }
  const reachable = (start, neighbors) => {
    const reached = new Set([start]);
    for (const pc of reached) for (const target of neighbors(pc)) reached.add(target);
    return reached;
  };
  const registers = values => [...values].sort((a, b) => a - b).map(value => `r${value}`);
  const leafEntry = graph.keys().next().value;
  const remaining = new Set(graph.keys());
  for (const start of remaining) {
    const forward = reachable(start, pc => graph.get(pc).successors);
    const backward = reachable(start, pc => predecessors.get(pc));
    const component = [...forward].filter(pc => backward.has(pc));
    for (const pc of component) remaining.delete(pc);
    if (component.length === 1 && !graph.get(start).successors.has(start)) continue;

    const writes = new Set(component.flatMap(pc => [...flow.get(pc).writes]));
    const loopEntries = component.filter(pc => pc === leafEntry ||
      [...predecessors.get(pc)].some(source => !component.includes(source)));
    const liveIn = new Set(loopEntries.flatMap(pc => [...flow.get(pc).liveIn]));
    const carried = [...liveIn].filter(register => writes.has(register));
    const dependencies = component.length === 1 ? selfLoopDependencies(graph.get(start).body) : undefined;
    if (recurrenceOption) {
      if (!dependencies) continue;
      const carriedInputs = register => carried.filter(input => dependencies.assigned.get(register)?.registers.has(input));
      const selected = recurrenceRegisters.length ? recurrenceRegisters : carried;
      const recurrence = Object.fromEntries([...selected].sort((a, b) => a - b)
        .map(register => [`r${register}`, registers(carriedInputs(register))]));
      const lastWrites = Object.fromEntries(recurrenceRegisters.map(register =>
        [`r${register}`, dependencies.lastWrites.get(register) ?? null]));
      const operations = [...new Set(recurrenceRegisters.flatMap(register =>
        [...(dependencies.assigned.get(register)?.operations ?? [])]))].sort((a, b) => a - b);
      const source = operations.map(index => dependencies.lines[index].trim().replace(/ctx\.gpr\[(\d+)u\]/g, "r$1"));
      if (recurrenceOption.startsWith("--loop-slice=")) {
        console.log(`${hex(start)}\n${source.join("\n")}`);
        continue;
      }
      const loads = source.flatMap(line => {
        const match = /spu_lqd\((.*)\);$/.exec(line);
        return match ? [match[1]] : [];
      });
      // Comparing hashes ignores instruction scheduling and temporary register names.
      // The comparison assumes identical live inputs and values returned by loads.
      const hash = createHash("sha256");
      for (const register of [...recurrenceRegisters].sort((a, b) => a - b)) {
        hash.update(`${register}:${dependencies.assigned.get(register)?.hash ?? "unchanged"}\n`);
      }
      const slice = { assignments: operations.length, loads, sha256: hash.digest("hex") };
      console.log(JSON.stringify({ loop: hex(start), recurrence, ...(recurrenceRegisters.length && { lastWrites, slice }) }));
      continue;
    }
    console.log(JSON.stringify({
      loopEntries: loopEntries.map(hex),
      blocks: component.map(hex),
      carried: registers(carried),
      invariant: registers([...liveIn].filter(register => !writes.has(register))),
      localStoreLoads: component.reduce((count, pc) => count + [...graph.get(pc).body.matchAll(/\bspu_lqd\(/g)].length, 0),
      localStoreStores: component.reduce((count, pc) => count + [...graph.get(pc).body.matchAll(/\bspu_stqd\(/g)].length, 0),
      storeInputs: (dependencies?.stores ?? []).map(({ address, value }) => ({
        addressCarried: registers(carried.filter(register => address.has(register))),
        valueCarried: registers(carried.filter(register => value.has(register))),
      })),
    }));
  }
}

const image = await readFile(imagePath);
if (image.length !== localStoreBytes && image.length !== 2 * localStoreBytes) {
  throw new Error("expected one local-store image or a paired entry/return capture");
}
const words = Uint32Array.from({ length: localStoreBytes / 4 }, (_, index) => image.readUInt32BE(index * 4));
const hex = value => `0x${value.toString(16)}`;
const regionBlocks = regionCatalogPath
  ? new Map(JSON.parse(await readFile(regionCatalogPath, "utf8")).map(({ pc }) => [pc, null]))
  : null;
const liftRegionBlock = (pc) => {
  if (!regionBlocks.has(pc)) return undefined;
  if (!regionBlocks.get(pc)) regionBlocks.set(pc, compileSpuBlockToWgsl(pc, words));
  return regionBlocks.get(pc);
};
for (const pc of addresses) {
  if (regionBlocks) {
    const block = liftRegionBlock(pc);
    if (!block) throw new Error(`SPU entry ${hex(pc)} is missing from the region catalog`);
    const region = compileSpuRegionToWgsl(block, liftRegionBlock);
    console.log(JSON.stringify({
      entry: hex(pc), gpuDispatch: region.supportsGpuDispatch,
      hostExit: region.requiresHost,
      unsupported: region.gpuUnsupportedInstructions.map(({ pc }) => hex(pc)),
      minCycles: region.minCycles ?? spuWgslEntryPrefixLength(region.inputWords),
      maxCycles: region.maxCycles ?? region.inputWords.length,
      continuations: region.continuations?.map(({ entryPc }) => hex(entryPc)) ?? [],
    }));
    continue;
  }
  if (range) {
    const end = Number(range.slice(6));
    if (!instructions || !Number.isInteger(end) || end <= pc || end > localStoreBytes || end % 4) throw new RangeError("invalid SPU instruction range");
    for (let address = pc; address < end; address += 4) {
      const word = words[address / 4];
      console.log(`${hex(address)} ${hex(word)} op11=${hex(word >>> 21)}`);
    }
    continue;
  }
  if (stores || cfg || loopLiveness || recurrenceOption) {
    const pending = new Set([pc]);
    const graph = new Map();
    for (const start of pending) {
      if (pending.size > 256) throw new RangeError("SPU leaf exceeds 256 compiled blocks");
      const block = compileSpuBlockToWgsl(start, words, 128, { splitConditionalBranches: true });
      for (const [index, word] of block.inputWords.entries()) {
        if (stores && ((word >>> 24) === 0x24 || (word >>> 21) === 0x144 || [0x041, 0x047].includes(word >>> 23))) {
          console.log(`${hex(start + index * 4)} store ${hex(word)} source r${word & 127} block ${hex(start)}`);
        }
      }
      const last = block.inputWords.at(-1);
      const terminal = block.requiresHost || [0x1a8, 0x1a9, 0x128, 0x129].includes(last >>> 21);
      const successors = terminal ? new Set() : spuWgslDirectTargets(block);
      if (!terminal && ![0x060, 0x064].includes(last >>> 23)) {
        successors.add((start + block.inputWords.length * 4) & 0x3fffc);
      }
      if (loopLiveness || recurrenceOption) {
        // Branch-and-link to the next instruction materializes a PC-relative address.
        if ([0x062, 0x066].includes(last >>> 23) && successors.size !== 1) {
          throw new Error(`loop liveness requires a leaf without calls, found a call in ${hex(start)}`);
        }
        if (terminal && (block.requiresHost || last >>> 21 !== 0x1a8 || ((last >>> 7) & 127) !== 0)) {
          throw new Error(`loop liveness requires a fully lifted leaf, unresolved exit at ${hex(start)}`);
        }
        graph.set(start, { pc: start, body: block.body, returns: terminal, successors });
      }
      if (terminal) continue;
      if (cfg) console.log(`${hex(start)} ${block.inputWords.length} words → ${[...successors].map(hex).join(", ")}`);
      for (const target of successors) pending.add(target);
    }
    if (loopLiveness || recurrenceOption) printLoopLiveness(graph);
    continue;
  }
  if (leaf) {
    const { blockCount, wgsl, entryFnName } = compileSpuLeafToWgsl(pc, words, { batched, skipCompleted });
    if (validate) {
      const { create } = await import("webgpu");
      const gpu = create(["backend=vulkan"]);
      const adapter = await gpu.requestAdapter();
      if (!adapter) throw new Error("WebGPU validation requires a Vulkan adapter");
      const device = await adapter.requestDevice();
      try {
        await device.createComputePipelineAsync({ layout: "auto", compute: { module: device.createShaderModule({ code: wgsl }), entryPoint: entryFnName } });
      } finally {
        device.destroy();
      }
    }
    if (output) await writeFile(output, wgsl, { flag: "wx" });
    console.log(`${hex(pc)} ${blockCount} compiled blocks, ${wgsl.length} WGSL bytes`);
    continue;
  }
  const block = compileSpuBlockToWgsl(pc, words);
  if (instructions) {
    for (const [index, word] of block.inputWords.entries()) console.log(`${hex(pc + index * 4)} ${hex(word)} op11=${hex(word >>> 21)}`);
    continue;
  }
  console.log(`${hex(pc)} ${block.instructionsLowered} lowered, GPU dispatch ${block.supportsGpuDispatch ? "supported" : "unavailable"}, host exit ${block.requiresHost}`);
  for (const { pc: address, word } of block.gpuUnsupportedInstructions) {
    console.log(`  ${hex(address)} ${hex(word)}`);
  }
}
