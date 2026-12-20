import { expect, it, vi } from "vitest";
import { readFile } from "node:fs/promises";
import { resolve } from "node:path";
import { pathToFileURL } from "node:url";
import { compileSpuBlockToWgsl, compileSpuRegionToWgsl, packSpuWgslRegisters, spuWgslEntryPrefixLength, SpuWgslCompiler } from "../public/rpcs3-spu-wgsl.mjs";
import { createSpuWgslDispatcher } from "../public/rpcs3-spu-wgsl-runtime.mjs";

const legacyBundle = process.env.RPCS3_TEST_LEGACY_WGSL_BUNDLE;
const packedBundle = process.env.RPCS3_TEST_PACKED_WGSL_BUNDLE;

const packedByteCompareAndShift = Uint32Array.of(
  (0x7e << 24) | (0x35a << 14) | (3 << 7) | 4, // ceqbi r4,r3,0x5a
  (0x05b << 21) | (6 << 14) | (5 << 7) | 7, // shl r7,r5,r6
  (0x060 << 23) | (0x40 << 7), // bra 0x100
);

it("admits CEQBI and variable SHL in one GPU block", () => {
  const block = compileSpuBlockToWgsl(0, packedByteCompareAndShift);
  expect(block.supportsGpuDispatch).toBe(true);
  expect(block.gpuUnsupportedInstructions).toEqual([]);
});

it("bounds entry work at an early direct or indirect branch", () => {
  const nop = 0x201 << 21;
  expect(spuWgslEntryPrefixLength([nop, nop, 0x064 << 23])).toBe(3);
  expect(spuWgslEntryPrefixLength([nop, 0x040 << 23, nop, 0x064 << 23])).toBe(2);
  expect(spuWgslEntryPrefixLength([0x128 << 21, nop, 0x064 << 23])).toBe(1);
});

it("stages indexed loads only when the block establishes both operands", () => {
  const words = new Uint32Array([
    (0x081 << 23) | (0xfff0 << 7) | 4, // il r4,-16
    (0x081 << 23) | (0x30 << 7) | 5, // il r5,48
    (0x1c4 << 21) | (5 << 14) | (4 << 7) | 6, // lqx r6,r4,r5
    (0x060 << 23) | (0x80 << 7), // bra 0x200
  ]);
  const indexed = compileSpuBlockToWgsl(0, words);
  expect(indexed.supportsGpuDispatch).toBe(true);
  expect(indexed.localReads).toEqual([0x20]);
  words[1] = (0x0c0 << 21) | (1 << 14) | 5; // a r5,r0,r1
  expect(compileSpuBlockToWgsl(0, words).supportsGpuDispatch).toBe(false);
});

it.each([0x74, 0x75])("invalidates the indexed address after immediate multiply opcode %i", (opcode) => {
  const words = new Uint32Array([
    (0x081 << 23) | (0x10 << 7) | 4, // il r4,16
    (0x081 << 23) | (0x20 << 7) | 5, // il r5,32
    (opcode << 24) | (2 << 14) | (3 << 7) | 5, // r5 = r3 * 2
    (0x1c4 << 21) | (5 << 14) | (4 << 7) | 6, // lqx r6,r4,r5
    (0x060 << 23) | (0x80 << 7), // bra 0x200
  ]);
  const dynamicLoad = compileSpuBlockToWgsl(0, words);
  expect(dynamicLoad.supportsGpuDispatch).toBe(false);
  expect(dynamicLoad.localReads).toEqual([]);
  words[3] = 0x201 << 21; // lnop
  expect(compileSpuBlockToWgsl(0, words).supportsGpuDispatch).toBe(true);
});

it("stages indexed stores only when both address registers are known", () => {
  const words = new Uint32Array([
    (0x081 << 23) | (0xfff0 << 7) | 4, // il r4,-16
    (0x081 << 23) | (0x40 << 7) | 5, // il r5,64
    (0x0c0 << 21) | (1 << 14) | 6, // a r6,r0,r1
    0x9 << 25, // hbrr
    (0x144 << 21) | (5 << 14) | (4 << 7) | 6, // stqx r6,r4,r5
    (0x060 << 23) | (0x80 << 7), // bra 0x200
  ]);
  const block = compileSpuBlockToWgsl(0, words);
  expect(block.supportsGpuDispatch).toBe(true);
  expect(block.localWrites).toEqual([0x30]);
  words[2] = (0x0c0 << 21) | (1 << 14) | 5; // a r5,r0,r1
  expect(compileSpuBlockToWgsl(0, words).supportsGpuDispatch).toBe(false);
});

it("counts guaranteed work across fused branches and stops at possible exits", () => {
  const words = new Uint32Array(64);
  words[0] = (0x064 << 23) | (16 << 7); // br 0x40
  words.fill(0x201 << 21, 16, 36); // nop
  words[36] = (0x060 << 23) | (0x80 << 7); // bra 0x200
  const successor = compileSpuBlockToWgsl(0x40, words);
  const fuse = () => compileSpuRegionToWgsl(compileSpuBlockToWgsl(0, words),
    pc => pc === successor.entryPc ? successor : undefined);
  expect(fuse().minCycles).toBe(22);
  words[0] = (0x042 << 23) | (0x40 << 7) | 1; // brnz r1, 0x100
  words[1] = (0x064 << 23) | (15 << 7); // br 0x40
  expect(fuse().minCycles).toBe(1);
});

it("fuses entry-addressed loads only when the entire region preserves their address registers", () => {
  const words = new Uint32Array(18);
  words[0] = (0x060 << 23) | (16 << 7); // bra 0x40
  words[16] = (0x1c4 << 21) | (2 << 14) | (3 << 7) | 6; // lqx r6,r3,r2
  words[17] = (0x060 << 23) | (0x80 << 7); // bra 0x200
  const lift = pc => pc < words.byteLength ? compileSpuBlockToWgsl(pc, words) : undefined;
  const region = compileSpuRegionToWgsl(lift(0), lift);
  expect(region.continuations.map(block => block.entryPc)).toEqual([0x40]);
  expect(region.entryLocalReads).toEqual([{ registers: [3, 2], offset: 0 }]);
  expect(region.minCycles).toBe(3);

  words[1] = words[0];
  words[0] = (0x1c << 24) | (16 << 14) | (3 << 7) | 3; // ai r3,r3,16
  const changedAddress = lift(0);
  expect(compileSpuRegionToWgsl(changedAddress, lift)).toBe(changedAddress);

  for (const opcode of [0xd, 0xe, 0xf]) { // fnms, fma, fms
    words[0] = (opcode << 28) | (3 << 21) | (5 << 14) | (4 << 7) | 1;
    const floatingAddress = lift(0);
    expect(floatingAddress.writtenRegisters).toEqual([3]);
    expect(compileSpuRegionToWgsl(floatingAddress, lift)).toBe(floatingAddress);
  }
});

it("rejects local-store writes to code in a WGSL block or fused continuation", () => {
  const words = new Uint32Array(20);
  words[0] = (0x041 << 23) | (16 << 7) | 6; // stqa r6,0x40
  words[1] = (0x060 << 23) | (16 << 7); // bra 0x40
  words[16] = (0x060 << 23) | (0x80 << 7); // bra 0x200
  const root = compileSpuBlockToWgsl(0, words);
  expect(root.supportsGpuDispatch).toBe(true);
  expect(root.localWrites).toEqual([0x40]);
  expect(compileSpuRegionToWgsl(root, pc => compileSpuBlockToWgsl(pc, words))).toBe(root);
  words[0] = (0x041 << 23) | 6; // stqa r6,0
  expect(compileSpuBlockToWgsl(0, words).supportsGpuDispatch).toBe(false);
});

it("prefers the longest verified WGSL region and validates its continuation", async () => {
  const device = { createBuffer: vi.fn() };
  vi.stubGlobal("navigator", { gpu: { requestAdapter: async () => ({ requestDevice: async () => device }) } });
  vi.stubGlobal("GPUBufferUsage", { STORAGE: 1, COPY_SRC: 2, COPY_DST: 4, MAP_READ: 8 });
  const fetchShader = vi.fn(async () => ({ ok: false, status: 404 }));
  vi.stubGlobal("fetch", fetchShader);
  try {
    const ls = 2048;
    const memory = new Uint8Array(ls + 256 * 1024);
    const code = new DataView(memory.buffer, ls);
    const nop = 0x201 << 21;
    code.setUint32(0, nop);
    code.setUint32(32, nop);
    const dispatch = createSpuWgslDispatcher([
      { entryPc: 0, inputWords: [nop], minCycles: 1, url: "block.wgsl" },
      { entryPc: 0, inputWords: [nop], minCycles: 2, url: "region.wgsl",
        continuations: [{ entryPc: 32, inputWords: [nop] }] },
    ]);
    await dispatch(() => memory, 0, 0, ls);
    expect(fetchShader).toHaveBeenLastCalledWith("region.wgsl");

    code.setUint32(32, 0);
    await dispatch(() => memory, 0, 0, ls);
    expect(fetchShader).toHaveBeenLastCalledWith("block.wgsl");
  } finally {
    vi.unstubAllGlobals();
  }
});

it("discards WGSL register and store results if a DMA changes a destination during readback", async () => {
  const ls = 2048;
  const memory = new Uint8Array(ls + 256 * 1024);
  const code = new DataView(memory.buffer, ls);
  const nop = 0x201 << 21;
  code.setUint32(0, nop);
  const result = new Uint32Array(512 + 4 + 4);
  result[0] = 0xcafe;
  result[512] = 0x100;
  result[515] = 1;
  result[516] = 0xdead;
  const output = {
    mapAsync: async () => code.setUint32(64, 0xbeef),
    getMappedRange: () => result.buffer,
    unmap: vi.fn(),
  };
  const pass = { setPipeline() {}, setBindGroup() {}, dispatchWorkgroups() {}, end() {} };
  const device = {
    createBuffer: vi.fn().mockReturnValueOnce({}).mockReturnValueOnce(output),
    createBindGroup() {},
    createShaderModule() {},
    createComputePipelineAsync: async () => ({ getBindGroupLayout() {} }),
    createCommandEncoder: () => ({ beginComputePass: () => pass, copyBufferToBuffer() {}, finish() {} }),
    queue: { writeBuffer() {}, submit() {} },
  };
  vi.stubGlobal("navigator", { gpu: { requestAdapter: async () => ({ requestDevice: async () => device }) } });
  vi.stubGlobal("GPUBufferUsage", { STORAGE: 1, COPY_SRC: 2, COPY_DST: 4, MAP_READ: 8 });
  vi.stubGlobal("GPUMapMode", { READ: 1 });
  vi.stubGlobal("fetch", async () => ({ ok: true, text: async () => "" }));
  try {
    const dispatch = createSpuWgslDispatcher([{
      entryPc: 0, inputWords: [nop], localWrites: [64], url: "store.wgsl",
    }]);
    expect(await dispatch(() => memory, 0, 0, ls)).toBe(0xffffffff);
    expect(code.getUint32(64)).toBe(0xbeef);
    expect(new Uint32Array(memory.buffer, 0, 4)).toEqual(new Uint32Array(4));
    expect(output.unmap).toHaveBeenCalledOnce();
  } finally {
    vi.unstubAllGlobals();
  }
});

it.runIf(legacyBundle && packedBundle)("keeps prebuilt packed kernels equivalent to the legacy register layout", async () => {
  const load = async (path) => {
    const manifestUrl = pathToFileURL(resolve(path));
    const { wgsl } = JSON.parse(await readFile(manifestUrl, "utf8"));
    return Promise.all(wgsl.map(async (kernel) => ({
      ...kernel,
      url: `data:text/plain,${encodeURIComponent(await readFile(new URL(kernel.url, manifestUrl), "utf8"))}`,
    })));
  };
  const [legacy, packed] = await Promise.all([load(legacyBundle), load(packedBundle)]);
  expect(packed).toHaveLength(legacy.length);
  const { create, globals } = await import("webgpu");
  const gpu = create(["backend=vulkan"]);
  const device = await (await gpu.requestAdapter()).requestDevice();
  vi.stubGlobal("navigator", { gpu: { requestAdapter: async () => ({ requestDevice: async () => device }) } });
  vi.stubGlobal("GPUBufferUsage", globals.GPUBufferUsage);
  vi.stubGlobal("GPUMapMode", globals.GPUMapMode);
  try {
    const dispatchLegacy = createSpuWgslDispatcher(legacy);
    const dispatchPacked = createSpuWgslDispatcher(packed);
    const memory = new WebAssembly.Memory({ initial: 5, maximum: 5, shared: true });
    const ls = 0x1000;
    const regs = new Uint32Array(memory.buffer, 0, 512);
    const local = new DataView(memory.buffer, ls, 256 * 1024);
    const inputs = Uint32Array.from({ length: 512 }, (_, lane) => Math.imul(lane, 0x9e3779b9));
    for (const [index, original] of legacy.entries()) {
      const compact = packed[index];
      expect(compact.entryPc).toBe(original.entryPc);
      expect(compact.inputWords).toEqual(original.inputWords);
      expect(compact.continuations).toEqual(original.continuations);
      expect(compact.localReads).toEqual(original.localReads);
      for (const address of original.localReads ?? []) {
        for (let lane = 0; lane < 4; lane++) local.setUint32(address + lane * 4, inputs[lane]);
      }
      for (const { entryPc, inputWords } of [original, ...(original.continuations ?? [])]) {
        inputWords.forEach((word, i) => local.setUint32((entryPc + i * 4) & 0x3fffc, word));
      }
      regs.set(inputs);
      const fullResult = await dispatchLegacy(() => memory, original.entryPc, 0, ls, true);
      expect(fullResult, `kernel ${index} dispatched`).not.toBe(0xffffffff);
      const expected = regs.slice();
      regs.set(inputs);
      const packedResult = await dispatchPacked(() => memory, compact.entryPc, 0, ls, true);
      expect(packedResult, `kernel ${index} exit`).toBe(fullResult);
      expect(regs, `kernel ${index} registers`).toEqual(expected);
    }
  } finally {
    device.destroy();
    vi.unstubAllGlobals();
  }
}, 60_000);

it("sets the next local-store PC and counts only executed shader instructions", () => {
  const words = new Uint32Array(65536);
  words[0] = 0x241 << 21;
  const result = compileSpuBlockToWgsl(0, words, 1);
  expect(result.instructionsLowered).toBe(1);
  expect(result.requiresHost).toBe(false);
  expect(result.wgsl).toContain("ctx.pc = 0x4u; ctx.cycles += 1u;");
});

it.each([0x000, 0x140])("leaves stop opcode %i for the scheduler at its current local-store PC", (opcode) => {
  const words = new Uint32Array(65536);
  words[0] = opcode << 21;
  const result = compileSpuBlockToWgsl(0, words);
  expect(result.instructionsLowered).toBe(0);
  expect(result.requiresHost).toBe(true);
  expect(result.wgsl).toContain("ctx.pc = 0x0u; ctx.status = 1u; return;");
});

it("leaves interrupt-changing branches for the scheduler", () => {
  const words = Uint32Array.of((0x1a8 << 21) | (1 << 18)); // bi r0 with interrupts enabled
  const result = compileSpuBlockToWgsl(0, words);
  expect(result.instructionsLowered).toBe(0);
  expect(result.requiresHost).toBe(true);
  expect(result.wgsl).toContain("ctx.pc = 0x0u; ctx.status = 2u; return;");
});

it("keeps SPU overlay variants with the same entry instruction separate", () => {
  const compiler = new SpuWgslCompiler();
  const words = new Uint32Array(65536);
  words[65535] = 0x001 << 21; // lnop
  const first = compiler.compileBlock(0x3fffc, words);
  words[0] = 0x140 << 21; // stopd
  const second = compiler.compileBlock(0x3fffc, words);
  expect(second).not.toBe(first);
  expect(second.inputWords).toEqual([words[65535], words[0]]);
  expect(compiler.compileBlock(0x3fffc, words)).toBe(second);
  words[0] = 0;
  expect(compiler.compileBlock(0x3fffc, words)).toBe(first);
});

it.runIf(process.env.RPCS3_TEST_WEBGPU === "1")("commits a prebuilt shader against the SPU Wasm register ABI", async () => {
  const { create, globals } = await import("webgpu");
  const gpu = create(["backend=vulkan"]);
  const adapter = await gpu.requestAdapter();
  const device = await adapter.requestDevice();
  vi.stubGlobal("navigator", { gpu: { requestAdapter: async () => ({ requestDevice: async () => device }) } });
  vi.stubGlobal("GPUBufferUsage", globals.GPUBufferUsage);
  vi.stubGlobal("GPUMapMode", globals.GPUMapMode);
  try {
    const words = Uint32Array.of((0x1a9 << 21) | (6 << 7) | 6); // bisl r6,r6
    const compiled = packSpuWgslRegisters(compileSpuBlockToWgsl(0, words));
    expect(compiled.registerKernel).toBe(true);
    expect(compiled.supportsGpuDispatch).toBe(true);
    expect(compiled.packedCounters).toBe(true);
    const dispatch = createSpuWgslDispatcher([{
      ...compiled,
      entryPoint: compiled.entryFnName,
      url: `data:text/plain,${encodeURIComponent(compiled.wgsl)}`,
    }]);
    const memory = new WebAssembly.Memory({ initial: 5, maximum: 5, shared: true });
    const ls = 0x1000;
    const regs = new Uint32Array(memory.buffer, 0, 512);
    expect(compiled.registers).toEqual([6]);
    regs.fill(0xa5a5a5a5);
    regs.set([0x11, 0x22, 0x33, 0x40], 6 * 4);
    expect(await dispatch(() => memory, 0, 0, ls)).toBe(0xffffffff);
    expect(regs[6 * 4 + 3]).toBe(0x40);
    new DataView(memory.buffer, ls).setUint32(0, words[0]);
    expect(await dispatch(() => memory, 0, 0, ls)).toBe(0x40);
    expect(Array.from(regs.subarray(6 * 4, 7 * 4))).toEqual([0, 0, 0, 4]);
    expect(Array.from(regs.subarray(0, 6 * 4))).toEqual(Array(24).fill(0xa5a5a5a5));
    expect(regs.at(-1)).toBe(0xa5a5a5a5);

    const byteAndShift = packSpuWgslRegisters(compileSpuBlockToWgsl(0, packedByteCompareAndShift));
    const runByteAndShift = createSpuWgslDispatcher([{
      ...byteAndShift, entryPoint: byteAndShift.entryFnName,
      url: `data:text/plain,${encodeURIComponent(byteAndShift.wgsl)}`,
    }]);
    const byteAndShiftMemory = new WebAssembly.Memory({ initial: 5, maximum: 5, shared: true });
    const byteAndShiftRegisters = new Uint32Array(byteAndShiftMemory.buffer, 0, 512);
    const byteAndShiftCode = new DataView(byteAndShiftMemory.buffer, ls);
    packedByteCompareAndShift.forEach((word, i) => byteAndShiftCode.setUint32(i * 4, word));
    byteAndShiftRegisters.set([0x5a5b5a00, 0x005a5a5a, 0x5b5958da, 0x5a5a5a5a], 3 * 4);
    byteAndShiftRegisters.set([1, 1, 1, 1], 5 * 4);
    byteAndShiftRegisters.set([0, 31, 32, 64], 6 * 4);
    expect(await runByteAndShift(() => byteAndShiftMemory, 0, 0, ls)).toBe(0x100);
    expect(Array.from(byteAndShiftRegisters.subarray(4 * 4, 5 * 4))).toEqual([0xff00ff00, 0x00ffffff, 0, 0xffffffff]);
    expect(Array.from(byteAndShiftRegisters.subarray(7 * 4, 8 * 4))).toEqual([1, 0x80000000, 0, 1]);

    const shuffleWords = new Uint32Array(49);
    const registerBytes = new Uint8Array(memory.buffer, 0, 128 * 16);
    const left = Uint8Array.from({ length: 16 }, (_, i) => 32 + i);
    const right = Uint8Array.from({ length: 16 }, (_, i) => 64 + i);
    registerBytes.set(left.slice().reverse(), 16);
    registerBytes.set(right.slice().reverse(), 32);
    for (let group = 0; group < 16; group++) {
      shuffleWords[group] = 0xb0000000 | ((32 + group) << 21) | (2 << 14) | (1 << 7) | (16 + group);
      shuffleWords[16 + group] = (0x1dc << 21) | ((80 + group) << 14) | (1 << 7) | (48 + group); // rotqby
      shuffleWords[32 + group] = (0x1fc << 21) | ((0x70 | group) << 14) | (1 << 7) | (64 + group); // rotqbyi
      regs.set([0x41, 0x42, 0x43, 0x120 | group], (80 + group) * 4);
      const selectors = Uint8Array.from({ length: 16 }, (_, lane) => group * 16 + lane);
      registerBytes.set(selectors.reverse(), (16 + group) * 16);
    }
    shuffleWords[48] = (0x060 << 23) | (0x40 << 7); // bra 0x100
    const shuffle = packSpuWgslRegisters(compileSpuBlockToWgsl(0, shuffleWords));
    expect(shuffle.supportsGpuDispatch).toBe(true);
    const runShuffle = createSpuWgslDispatcher([{
      ...shuffle, entryPoint: shuffle.entryFnName, url: `data:text/plain,${encodeURIComponent(shuffle.wgsl)}`,
    }]);
    const shuffleCode = new DataView(memory.buffer, ls);
    shuffleWords.forEach((word, i) => shuffleCode.setUint32(i * 4, word));
    expect(await runShuffle(() => memory, 0, 0, ls)).toBe(0x100);
    for (let group = 0; group < 16; group++) {
      const expected = Uint8Array.from({ length: 16 }, (_, lane) => {
        const selector = group * 16 + lane;
        if (selector >= 0xe0) return 0x80;
        if (selector >= 0xc0) return 0xff;
        if (selector >= 0x80) return 0;
        return (selector & 0x10 ? right : left)[selector & 0xf];
      });
      expect(registerBytes.slice((32 + group) * 16, (33 + group) * 16)).toEqual(expected.reverse());
      const rotated = left.map((_, lane) => left[(lane + group) & 15]).reverse();
      expect(registerBytes.slice((48 + group) * 16, (49 + group) * 16)).toEqual(rotated);
      expect(registerBytes.slice((64 + group) * 16, (65 + group) * 16)).toEqual(rotated);
    }

    const regionWords = new Uint32Array(64);
    regionWords[0] = 0x40800000 | (3 << 7) | 6; // il r6,3
    regionWords[1] = (0x064 << 23) | (7 << 7); // br 0x20
    regionWords[8] = 0x1c000000 | (0x3ff << 14) | (6 << 7) | 6; // ai r6,r6,-1
    regionWords[9] = (0x042 << 23) | (0xffff << 7) | 6; // brnz r6,0x20
    regionWords[10] = (0x060 << 23) | (0x40 << 7); // bra 0x100
    const root = compileSpuBlockToWgsl(0, regionWords);
    const loop = compileSpuBlockToWgsl(0x20, regionWords);
    const region = compileSpuRegionToWgsl(root, (pc) => pc === 0x20 ? loop : undefined);
    const loopRegion = compileSpuRegionToWgsl(loop, () => undefined);
    expect(region.continuations).toEqual([{ entryPc: 0x20, inputWords: loop.inputWords }]);
    const runRegion = createSpuWgslDispatcher([region, loopRegion].map((kernel) => ({
      ...kernel,
      entryPoint: kernel.entryFnName,
      url: `data:text/plain,${encodeURIComponent(kernel.wgsl)}`,
    })));
    const code = new DataView(memory.buffer, ls);
    regionWords.forEach((word, i) => code.setUint32(i * 4, word));
    code.setUint32(0x20, 0);
    expect(await runRegion(() => memory, 0, 0, ls)).toBe(0xffffffff);
    expect(regs[6 * 4 + 3]).toBe(4);
    code.setUint32(0x20, regionWords[8]);
    expect(await runRegion(() => memory, 0, 0, ls, true)).toBe((0x80000000 | (9 << 18) | 0x100) >>> 0);
    expect(Array.from(regs.subarray(6 * 4, 7 * 4))).toEqual([0, 0, 0, 0]);
    regs.fill(100, 6 * 4, 7 * 4);
    expect(await runRegion(() => memory, 0x20, 0, ls, true)).toBe((0x80000000 | (64 << 18) | 0x20) >>> 0);
    expect(Array.from(regs.subarray(6 * 4, 7 * 4))).toEqual([68, 68, 68, 68]);

    const callWords = new Uint32Array(18);
    callWords.fill(0x201 << 21, 0, 7); // nop
    callWords[7] = (0x066 << 23) | (9 << 7); // brsl lr,0x40
    callWords[8] = 0x1c000000 | (3 << 14) | (6 << 7) | 6; // ai r6,r6,3
    callWords[9] = (0x060 << 23) | (0x40 << 7); // bra 0x100
    callWords[16] = 0x1c000000 | (2 << 14) | (6 << 7) | 6; // ai r6,r6,2
    callWords[17] = 0x1a8 << 21; // bi lr
    const callRoot = compileSpuBlockToWgsl(0, callWords);
    const callRegion = compileSpuRegionToWgsl(callRoot, (pc) =>
      pc === 0x20 || pc === 0x40 ? compileSpuBlockToWgsl(pc, callWords) : undefined);
    expect(callRegion.continuations.map(({ entryPc }) => entryPc)).toEqual([0x40, 0x20]);
    callWords.forEach((word, i) => code.setUint32(i * 4, word));
    regs.fill(0, 6 * 4, 7 * 4);
    const runCall = createSpuWgslDispatcher([{
      ...callRegion,
      entryPoint: callRegion.entryFnName,
      url: `data:text/plain,${encodeURIComponent(callRegion.wgsl)}`,
    }]);
    expect(await runCall(() => memory, 0, 0, ls, true)).toBe((0x80000000 | (12 << 18) | 0x100) >>> 0);
    expect(Array.from(regs.subarray(6 * 4, 7 * 4))).toEqual([5, 5, 5, 5]);

    const storeWords = new Uint32Array([
      (0x081 << 23) | (0x190 << 7) | 4, // il r4,0x190
      (0x042 << 23) | (0x3f << 7) | 2, // brnz r2,0x100
      (0x24 << 24) | (0x3ff << 14) | (4 << 7) | 6, // stqd r6,-0x10(r4)
      (0x34 << 24) | (0x3ff << 14) | (4 << 7) | 7, // lqd r7,-0x10(r4)
      (0x060 << 23) | (0x40 << 7), // bra 0x100
    ]);
    const storeBlock = packSpuWgslRegisters(compileSpuBlockToWgsl(0, storeWords));
    expect(storeBlock.supportsGpuDispatch).toBe(true);
    expect(storeBlock.localWrites).toEqual([0x180]);
    expect(storeBlock.localReads).toEqual([0x180]);
    expect(storeBlock.packedCounters).toBeUndefined();
    const runStores = createSpuWgslDispatcher([{
      ...storeBlock,
      entryPoint: storeBlock.entryFnName,
      url: `data:text/plain,${encodeURIComponent(storeBlock.wgsl)}`,
    }]);
    storeWords.forEach((word, i) => code.setUint32(i * 4, word));
    const storedWords = () => Array.from({ length: 4 }, (_, i) => code.getUint32(0x180 + i * 4));
    regs.set([4, 3, 2, 0x12345678], 6 * 4);
    regs[2 * 4 + 3] = 1;
    code.setUint32(0x180, 0xaabbccdd);
    expect(await runStores(() => memory, 0, 0, ls)).toBe(0x100);
    expect(storedWords()).toEqual([0xaabbccdd, 0, 0, 0]);
    regs[2 * 4 + 3] = 0;
    expect(await runStores(() => memory, 0, 0, ls, false, true)).toBe(0x100);
    expect(storedWords()).toEqual([0x12345678, 2, 3, 4]);
    expect(Array.from(regs.subarray(7 * 4, 8 * 4))).toEqual([4, 3, 2, 0x12345678]);
    code.setUint32(0x184, 0xbeef);
    runStores.finish(false);
    expect(storedWords()).toEqual([0xaabbccdd, 0xbeef, 0, 0]);
    expect(await runStores(() => memory, 0, 0, ls, false, true)).toBe(0x100);
    runStores.finish(true);
    expect(storedWords()).toEqual([0x12345678, 2, 3, 4]);

    const entryWords = new Uint32Array([
      (0x07b << 21) | (4 << 14) | (2 << 7) | 5, // shli r5,r2,4
      (0x1c << 24) | (0x3f0 << 14) | (5 << 7) | 5, // ai r5,r5,-16
      (0x1c4 << 21) | (5 << 14) | (3 << 7) | 6, // lqx r6,r3,r5
      (0x144 << 21) | (5 << 14) | (4 << 7) | 6, // stqx r6,r4,r5
      (0x060 << 23) | (0x40 << 7), // bra 0x100
    ]);
    const entryBlock = packSpuWgslRegisters(compileSpuBlockToWgsl(0, entryWords));
    expect(entryBlock.supportsGpuDispatch).toBe(true);
    expect(entryBlock.entryLocalReads).toEqual([{ registers: [3, 2], scales: [1, 16], offset: 0x3fff0 }]);
    expect(entryBlock.entryLocalWrites).toEqual([{ registers: [4, 2], scales: [1, 16], offset: 0x3fff0 }]);
    expect(entryBlock.packedCounters).toBeUndefined();
    const runEntryAddresses = createSpuWgslDispatcher([{
      ...entryBlock,
      entryPoint: entryBlock.entryFnName,
      url: `data:text/plain,${encodeURIComponent(entryBlock.wgsl)}`,
    }]);
    entryWords.forEach((word, index) => code.setUint32(index * 4, word));
    regs[2 * 4 + 3] = 2;
    regs[3 * 4 + 3] = 0x170;
    regs[4 * 4 + 3] = 0x1a0;
    expect(await runEntryAddresses(() => memory, 0, 0, ls)).toBe(0x100);
    expect(Array.from({ length: 4 }, (_, i) => code.getUint32(0x1b0 + i * 4))).toEqual(storedWords());
    regs[2 * 4 + 3] = 1;
    regs[4 * 4 + 3] = 0;
    expect(await runEntryAddresses(() => memory, 0, 0, ls)).toBe(0xffffffff);
    expect(code.getUint32(0)).toBe(entryWords[0]);

    const fusedAddressWords = new Uint32Array(16 + entryWords.length);
    fusedAddressWords[0] = (0x060 << 23) | (16 << 7); // bra 0x40
    fusedAddressWords.set(entryWords, 16);
    const liftAddresses = pc => pc < fusedAddressWords.byteLength ? compileSpuBlockToWgsl(pc, fusedAddressWords) : undefined;
    const fusedAddresses = packSpuWgslRegisters(compileSpuRegionToWgsl(liftAddresses(0), liftAddresses));
    expect(fusedAddresses.minCycles).toBe(6);
    expect(fusedAddresses.entryLocalReads).toEqual(entryBlock.entryLocalReads);
    expect(fusedAddresses.entryLocalWrites).toEqual(entryBlock.entryLocalWrites);
    const runFusedAddresses = createSpuWgslDispatcher([{
      ...fusedAddresses,
      entryPoint: fusedAddresses.entryFnName,
      url: `data:text/plain,${encodeURIComponent(fusedAddresses.wgsl)}`,
    }]);
    fusedAddressWords.forEach((word, index) => code.setUint32(index * 4, word));
    regs[2 * 4 + 3] = 2;
    regs[3 * 4 + 3] = 0x170;
    regs[4 * 4 + 3] = 0x1d0;
    expect(await runFusedAddresses(() => memory, 0, 0, ls)).toBe(0x100);
    expect(Array.from({ length: 4 }, (_, i) => code.getUint32(0x1e0 + i * 4))).toEqual(storedWords());
    regs[4 * 4 + 3] = 0x30; // store would overwrite the continuation
    expect(await runFusedAddresses(() => memory, 0, 0, ls)).toBe(0xffffffff);
    expect(code.getUint32(0x40)).toBe(entryWords[0]);

    const multiplyWords = new Uint32Array([
      ((0xc << 28) | (8 << 21) | (6 << 14) | (5 << 7) | 7) >>> 0, // mpya r8,r5,r6,r7
      (0x060 << 23) | (0x40 << 7), // bra 0x100
    ]);
    const multiplyBlock = packSpuWgslRegisters(compileSpuBlockToWgsl(0, multiplyWords));
    expect(multiplyBlock.supportsGpuDispatch).toBe(true);
    const runMultiply = createSpuWgslDispatcher([{
      ...multiplyBlock,
      entryPoint: multiplyBlock.entryFnName,
      url: `data:text/plain,${encodeURIComponent(multiplyBlock.wgsl)}`,
    }]);
    multiplyWords.forEach((word, index) => code.setUint32(index * 4, word));
    regs.set([0xffff, 0x8000, 2, 0x7fff], 5 * 4);
    regs.set([2, 0xffff, 4, 0x7fff], 6 * 4);
    regs.set([3, 2, 0xffffffff, 0xffffffff], 7 * 4);
    expect(await runMultiply(() => memory, 0, 0, ls)).toBe(0x100);
    expect(Array.from(regs.subarray(8 * 4, 9 * 4))).toEqual([1, 32770, 7, 1073676288]);

    const loadWords = new Uint32Array(0xa8 / 4);
    loadWords[0x80 / 4] = (0x081 << 23) | (0x100 << 7) | 4; // il r4,0x100
    loadWords[0x84 / 4] = (0x081 << 23) | (0x20 << 7) | 5; // il r5,0x20
    loadWords[0x88 / 4] = (0x1c4 << 21) | (5 << 14) | (4 << 7) | 6; // lqx r6,r4,r5
    loadWords[0x8c / 4] = (0x064 << 23) | (5 << 7); // br 0xa0
    loadWords[0xa0 / 4] = (0x067 << 23) | (0x24 << 7) | 7; // lqr r7,0x130
    loadWords[0xa4 / 4] = (0x060 << 23) | (0x60 << 7); // bra 0x180
    const loadRoot = compileSpuBlockToWgsl(0x80, loadWords);
    const loadRegion = packSpuWgslRegisters(compileSpuRegionToWgsl(loadRoot,
      (pc) => pc === 0xa0 ? compileSpuBlockToWgsl(pc, loadWords) : undefined));
    expect(loadRegion.registerKernel).toBe(false);
    expect(loadRegion.localReads).toEqual([0x120, 0x130]);
    expect(loadRegion.registers).toEqual([4, 5, 6, 7]);
    const runLoads = createSpuWgslDispatcher([{
      ...loadRegion,
      entryPoint: loadRegion.entryFnName,
      url: `data:text/plain,${encodeURIComponent(loadRegion.wgsl)}`,
    }]);
    loadWords.forEach((word, i) => code.setUint32(i * 4, word));
    for (const [i, word] of [0x12345678, 2, 3, 4].entries()) code.setUint32(0x120 + i * 4, word);
    for (const [i, word] of [5, 6, 7, 0x89abcdef].entries()) code.setUint32(0x130 + i * 4, word);
    const branchOnly = packSpuWgslRegisters(compileSpuBlockToWgsl(0xa4, loadWords));
    expect(branchOnly.registers).toEqual([]);
    const runBranch = createSpuWgslDispatcher([{
      ...branchOnly,
      entryPoint: branchOnly.entryFnName,
      url: `data:text/plain,${encodeURIComponent(branchOnly.wgsl)}`,
    }]);
    const beforeBranch = regs.slice();
    expect(await runBranch(() => memory, 0xa4, 0, ls)).toBe(0x180);
    expect(regs).toEqual(beforeBranch);
    const queue = device.queue;
    const writeSpy = vi.spyOn(queue, "writeBuffer");
    const localWrites = () => writeSpy.mock.calls
      .filter(([, offset]) => offset === 2048 + 0x120 || offset === 2048 + 0x130)
      .map(([, offset, , , words]) => [offset, words]);
    const registerWrites = () => writeSpy.mock.calls
      .filter(([, offset]) => offset < 2048)
      .map(([, offset, , start, words]) => [offset, start, words]);
    try {
      expect(await runLoads(() => memory, 0x80, 0, ls)).toBe(0x180);
      expect(localWrites()).toEqual([[2048 + 0x120, 8]]);
      expect(registerWrites()).toEqual([[0, 0, 16]]);
      expect(Array.from(regs.subarray(6 * 4, 8 * 4))).toEqual([4, 3, 2, 0x12345678, 0x89abcdef, 7, 6, 5]);
      writeSpy.mockClear();
      expect(await runLoads(() => memory, 0x80, 0, ls)).toBe(0x180);
      expect(localWrites()).toEqual([]);
      expect(registerWrites()).toEqual([]);
      regs[5 * 4 + 3] = 0xdeadbeef;
      expect(await runLoads(() => memory, 0x80, 0, ls)).toBe(0x180);
      expect(registerWrites()).toEqual([[16, 4, 1]]);
      expect(regs[5 * 4 + 3]).toBe(0x20);
      code.setUint32(0x130, 0xfedcba98);
      expect(await runLoads(() => memory, 0x80, 0, ls)).toBe(0x180);
      expect(localWrites()).toEqual([[2048 + 0x130, 4]]);
      expect(regs[7 * 4 + 3]).toBe(0xfedcba98);
    } finally {
      writeSpy.mockRestore();
    }
    const submit = queue.submit.bind(queue);
    let overlappingDispatch;
    const submitSpy = vi.spyOn(queue, "submit").mockImplementationOnce((commands) => {
      submit(commands);
      overlappingDispatch = runLoads(() => memory, 0x80, 0, ls);
      code.setUint32(0x130, 0xabcdef01);
    });
    try {
      regs[7 * 4 + 3] = 0x13572468;
      expect(await runLoads(() => memory, 0x80, 0, ls)).toBe(0xffffffff);
      expect(await overlappingDispatch).toBe(0xffffffff);
      expect(regs[7 * 4 + 3]).toBe(0x13572468);
    } finally {
      submitSpy.mockRestore();
    }
  } finally {
    vi.unstubAllGlobals();
    device.destroy();
  }
});

it.runIf(process.env.RPCS3_TEST_WEBGPU === "1")("executes SPU register, local-store and branch operations on Dawn Vulkan", async () => {
  const { create, globals } = await import("webgpu");
  const gpu = create(["backend=vulkan"]);
  const adapter = await gpu.requestAdapter();
  expect(adapter).not.toBeNull();
  const device = await adapter.requestDevice();
  try {
    const words = new Uint32Array(65536);
    words[0] = 0x40800000 | (42 << 7) | 4; // il r4,42
    words[1] = 0x1c000000 | ((-7 & 0x3ff) << 14) | (4 << 7) | 5; // ai r5,r4,-7
    words[2] = 0x40800000 | (0x20 << 7) | 6; // il r6,0x20
    words[3] = 0x40800000 | (0x30 << 7) | 7; // il r7,0x30
    words[4] = (0x144 << 21) | (7 << 14) | (6 << 7) | 5; // stqx r5,r6,r7
    words[5] = (0x1c4 << 21) | (7 << 14) | (6 << 7) | 8; // lqx r8,r6,r7
    words[6] = (0x07b << 21) | (32 << 14) | (8 << 7) | 9; // shli r9,r8,32
    words[7] = (0x079 << 21) | (96 << 14) | (8 << 7) | 10; // rotmi r10,r8,-32
    words[8] = (0x078 << 21) | (1 << 14) | (8 << 7) | 11; // roti r11,r8,1
    words[9] = (0x8 << 28) | (12 << 21) | (4 << 14) | (8 << 7) | 9; // selb r12,r8,r4,r9
    words[10] = (0x2a5 << 21) | (8 << 7) | 13; // clz r13,r8
    words[11] = (0x2b4 << 21) | (8 << 7) | 14; // cntb r14,r8
    words[12] = (0x3cc << 21) | (4 << 14) | (8 << 7) | 15; // mpyu r15,r8,r4
    words[13] = (0x082 << 23) | (0x23ff << 7) | 16; // ilhu r16,0x23ff
    words[14] = (0x0c1 << 23) | (0x007f << 7) | 16; // iohl r16,0x007f
    words[15] = (0x082 << 23) | (0x2a80 << 7) | 17; // ilhu r17,0x2a80
    words[16] = (0x0c1 << 23) | (0x0080 << 7) | 17; // iohl r17,0x0080
    words[17] = (0x053 << 21) | (17 << 14) | (16 << 7) | 18; // absdb r18,r16,r17
    words[18] = (0x253 << 21) | (17 << 14) | (16 << 7) | 19; // sumb r19,r16,r17
    words[19] = (0x2d0 << 21) | (17 << 14) | (16 << 7) | 20; // clgtb r20,r16,r17
    words[20] = (0x082 << 23) | (0x4080 << 7) | 21; // ilhu r21,0x4080 (4.0f)
    words[21] = (0x1b8 << 21) | (21 << 7) | 22; // frest r22,r21
    words[22] = (0x3d4 << 21) | (22 << 14) | (21 << 7) | 23; // fi r23,r21,r22
    words[23] = (0x1f8 << 21) | (4 << 14) | (16 << 7) | 24; // rotqbii r24,r16,4
    words[24] = (0x1f9 << 21) | (126 << 14) | (16 << 7) | 25; // rotqmbii r25,r16,-2
    words[25] = (0x1fb << 21) | (4 << 14) | (16 << 7) | 26; // shlqbii r26,r16,4
    words[26] = (0x082 << 23) | (0x0011 << 7) | 27; // ilhu r27,0x0011
    words[27] = (0x0c1 << 23) | (0xc0e0 << 7) | 27; // iohl r27,0xc0e0
    words[28] = (0xb << 28) | (28 << 21) | (17 << 14) | (16 << 7) | 27; // shufb r28,r16,r17,r27
    words[29] = (0x1d9 << 22) | (173 << 14) | (29 << 7) | 31; // cfltu r31,r29,173
    words[30] = (0x1d9 << 22) | (157 << 14) | (29 << 7) | 32; // cfltu r32,r29,157
    words[31] = (0x1d9 << 22) | (173 << 14) | (30 << 7) | 33; // cfltu r33,r30,173
    words[32] = (0x1d9 << 22) | (45 << 14) | (30 << 7) | 34; // cfltu r34,r30,45
    words[33] = (0x1a9 << 21) | (6 << 7) | 6; // bisl r6,r6
    const compiled = compileSpuBlockToWgsl(0, words);
    expect(compiled.requiresHost).toBe(false);
    const shader = device.createShaderModule({ code: compiled.wgsl });
    const info = await shader.getCompilationInfo();
    expect(info.messages.filter(({ type }) => type === "error").map(({ message }) => message)).toEqual([]);
    const pipeline = await device.createComputePipelineAsync({
      layout: "auto",
      compute: { module: shader, entryPoint: compiled.entryFnName },
    });
    const { STORAGE, COPY_SRC, COPY_DST, MAP_READ } = globals.GPUBufferUsage;
    const counters = 128 * 16 + 256 * 1024;
    const size = counters + 16;
    const state = device.createBuffer({ size, usage: STORAGE | COPY_SRC | COPY_DST });
    const output = device.createBuffer({ size, usage: MAP_READ | COPY_DST });
    device.queue.writeBuffer(state, 29 * 16, Uint32Array.of(0x3fc00000, 0xc7800000, 0x4f7fffff, 0x4f800000));
    device.queue.writeBuffer(state, 30 * 16, Uint32Array.of(0x7f800001, 0xff800001, 0x00800000, 0x007fffff));
    const bindings = device.createBindGroup({
      layout: pipeline.getBindGroupLayout(0),
      entries: [{ binding: 0, resource: { buffer: state } }],
    });
    const commands = device.createCommandEncoder();
    const pass = commands.beginComputePass();
    pass.setPipeline(pipeline);
    pass.setBindGroup(0, bindings);
    pass.dispatchWorkgroups(1);
    pass.end();
    commands.copyBufferToBuffer(state, 0, output, 0, size);
    device.queue.submit([commands.finish()]);
    await output.mapAsync(globals.GPUMapMode.READ);
    const result = new Uint32Array(output.getMappedRange());
    const register = (index) => Array.from(result.subarray(index * 4, index * 4 + 4));
    expect(register(5)).toEqual([35, 35, 35, 35]);
    expect(register(6)).toEqual([136, 0, 0, 0]);
    expect(register(8)).toEqual([35, 35, 35, 35]);
    expect(register(9)).toEqual([0, 0, 0, 0]);
    expect(register(10)).toEqual([0, 0, 0, 0]);
    expect(register(11)).toEqual([70, 70, 70, 70]);
    expect(register(12)).toEqual([35, 35, 35, 35]);
    expect(register(13)).toEqual([26, 26, 26, 26]);
    expect(register(14)).toEqual([3, 3, 3, 3]);
    expect(register(15)).toEqual([1470, 1470, 1470, 1470]);
    expect(register(18)).toEqual(Array(4).fill(0x077f0001));
    expect(register(19)).toEqual(Array(4).fill(0x012a01a1));
    expect(register(20)).toEqual(Array(4).fill(0x00ff0000));
    expect(register(22)).toEqual(Array(4).fill(0x3e7ffbe0));
    expect(register(23)).toEqual(Array(4).fill(0x3e7ff800));
    expect(register(24)).toEqual(Array(4).fill(0x3ff007f2));
    expect(register(25)).toEqual([0x08ffc01f, 0xc8ffc01f, 0xc8ffc01f, 0xc8ffc01f]);
    expect(register(26)).toEqual([0x3ff007f2, 0x3ff007f2, 0x3ff007f2, 0x3ff007f0]);
    expect(register(28)).toEqual(Array(4).fill(0x2380ff80));
    expect(register(31)).toEqual([1, 0, 0xffffff00, 0xffffffff]);
    expect(register(32)).toEqual([98304, 0, 0xffffffff, 0xffffffff]);
    expect(register(33)).toEqual([0xffffffff, 0, 0, 0]);
    expect(register(34)).toEqual([0xffffffff, 0, 4, 0]);
    expect(compileSpuBlockToWgsl(40, words).gpuUnsupportedInstructions).toEqual([
      { pc: 120, word: words[30] },
      { pc: 128, word: words[32] },
    ]);
    expect(compileSpuBlockToWgsl(0, Uint32Array.of(words[29], words[33])).supportsGpuDispatch).toBe(true);
    expect(Array.from(result.subarray(counters / 4, counters / 4 + 4))).toEqual([0x20, 0, 0, 34]);
    output.unmap();
  } finally {
    device.destroy();
  }
});
