import { readFile, writeFile } from "node:fs/promises";
import { compileSpuBlockToWgsl, compileSpuLeafToWgsl, compileSpuRegionToWgsl, spuWgslDirectTargets, spuWgslEntryPrefixLength } from "../public/rpcs3-spu-wgsl.mjs";

const [imagePath, ...options] = process.argv.slice(2);
if (options.length === 1 && options[0] === "--pair-effects") {
  const localStoreSize = 0x40000;
  const [capture, registers] = await Promise.all([readFile(imagePath), readFile(`${imagePath}.gpr`)]);
  if (capture.length !== localStoreSize * 2 || registers.length !== 4096) {
    throw new Error("expected paired SPU local-store and GPR captures");
  }
  const registerSize = 16;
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
  const entryLanes = Array.from({ length: 8 }, (_, reg) => registers.readUInt32LE(reg * registerSize + 12));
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
const instructions = options.includes("--instructions");
const regionCatalogPath = options.find(option => option.startsWith("--region-catalog="))?.slice("--region-catalog=".length);
const range = options.find(option => option.startsWith("--end="));
const output = options.find(option => option.startsWith("--output="))?.slice("--output=".length);
const entries = options.filter(option => !["--leaf", "--batch", "--skip-completed", "--validate-webgpu", "--stores", "--cfg", "--instructions"].includes(option)
  && !option.startsWith("--output=") && !option.startsWith("--region-catalog=") && option !== range);
const localStoreBytes = 256 * 1024;
const addresses = entries.map(Number);
if (!imagePath || !addresses.length || ((batched || skipCompleted || validate) && !leaf) || (output && (!leaf || addresses.length !== 1)) ||
  (regionCatalogPath && (instructions || leaf || cfg || stores || range)) ||
  addresses.some(pc => !Number.isInteger(pc) || pc < 0 || pc >= localStoreBytes || pc % 4)) {
  throw new Error("usage: inspect-spu-wgsl.mjs LOCAL_STORE [--region-catalog=PATH | --leaf [--batch] [--skip-completed] [--validate-webgpu] [--output=SHADER.wgsl] | --stores | --cfg | --instructions [--end=PC]] PC [PC ...], or PAIRED_CALL [--entry-image=PATH | --pair-effects]");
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
  if (stores || cfg) {
    const pending = new Set([pc]);
    for (const start of pending) {
      if (pending.size > 256) throw new RangeError("SPU leaf exceeds 256 compiled blocks");
      const block = compileSpuBlockToWgsl(start, words, 128, { splitConditionalBranches: true });
      for (const [index, word] of block.inputWords.entries()) {
        if (stores && ((word >>> 24) === 0x24 || (word >>> 21) === 0x144 || [0x041, 0x047].includes(word >>> 23))) {
          console.log(`${hex(start + index * 4)} store ${hex(word)} source r${word & 127} block ${hex(start)}`);
        }
      }
      const last = block.inputWords.at(-1);
      if (block.requiresHost || [0x1a8, 0x1a9, 0x128, 0x129].includes(last >>> 21)) continue;
      const successors = spuWgslDirectTargets(block);
      if (![0x060, 0x064].includes(last >>> 23)) successors.add((start + block.inputWords.length * 4) & 0x3fffc);
      if (cfg) console.log(`${hex(start)} ${block.inputWords.length} words → ${[...successors].map(hex).join(", ")}`);
      for (const target of successors) pending.add(target);
    }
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
