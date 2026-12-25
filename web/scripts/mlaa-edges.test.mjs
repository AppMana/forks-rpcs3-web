import assert from "node:assert/strict";
import { createHash } from "node:crypto";
import { readFile } from "node:fs/promises";
import test from "node:test";
import { create, globals } from "webgpu";
import { createMlaaBlendPass, createMlaaBoundaryPairContexts, createMlaaFramebufferDirection, createMlaaFramebufferDirections, createMlaaFramebufferPass, createMlaaSpanBlendBatch, createMlaaSpanCompactionPass, createMlaaSpuLeafPass, createMlaaSpuPairExportPass, createMlaaSpuPairingInputPass, createMlaaSpuRunInputPass, createMlaaSpuShapeInputPass, createMlaaSpuStripInputPass, createMlaaStripBatch, createMlaaSurfaceTransfer, MLAA_STRIP_EDGES_WGSL, MLAA_STRIP_RUNS_WGSL, MLAA_TRANSPOSE_TILE_WGSL, parseMlaaFramebufferKernels } from "../public/rpcs3-mlaa-wgsl.mjs";
import { compileMlaaParallelPairingToWgsl, compileSpuLeafToWgsl, SPU_LEAF_STATE_BYTES } from "../public/rpcs3-spu-wgsl.mjs";

test("lifted SPU arithmetic handles MLAA pairing and tile writeback", async () => {
  const gpu = create(["backend=vulkan"]);
  const adapter = await gpu.requestAdapter();
  assert.ok(adapter);
  const device = await adapter.requestDevice();
  try {
    const { STORAGE, COPY_DST, COPY_SRC, MAP_READ } = globals.GPUBufferUsage;
    const context = new Uint32Array(SPU_LEAF_STATE_BYTES / 4);
    const image = context.subarray(512, -4);
    context[0] = 0x100;
    context.set([0x7ffffbe0, 0xfffffbe0, 0x3f7ffbe0, 0x3efffbe0], 4 * 4);
    context.set([0, 0x80000000, 0x3f800000, 0x40000000], 3 * 4);
    context.set([0x7f800000, 0xff800000, 0x3f800000, 0x40400000], 6 * 4);
    const left = [0x0002ffff, 0xffff0002, 0x80000001, 0x0001ffff];
    const right = [0x00040003, 0x0005ffff, 0xffff0020, 0x8000003f];
    context.set(left, 20 * 4);
    context.set(right, 21 * 4);
    const rr = (op, rt) => (op << 21) | (21 << 14) | (20 << 7) | rt;
    image.set([
      (0x3d4 << 21) | (4 << 14) | (3 << 7) | 5, // fi r5,r3,r4
      (0x2c6 << 21) | (6 << 14) | (3 << 7) | 7, // fm r7,r3,r6
      (0x065 << 23) | (0x8421 << 7) | 8, // fsmbi r8,0x8421
      rr(0x3c5, 9), // mpyh
      rr(0x3ce, 10), // mpyhhu
      rr(0x05b, 11), // shl
      rr(0x0c2, 12), // cg
      rr(0x0c2, 13), // cg
      rr(0x340, 13), // addx
      (0x74 << 24) | (0x3fe << 14) | (20 << 7) | 14, // mpyi r14,r20,-2
      (0x75 << 24) | (0x3fe << 14) | (20 << 7) | 15, // mpyui r15,r20,0xfffe
      (0x7f << 24) | (20 << 7), // heqi r20,0 is false
      (0x7f << 24) | (0x100 << 14), // heqi r0,0x100 hands back to the host
      0x35000000, // bi r0
    ], 0x80 / 4);
    const state = device.createBuffer({ size: context.byteLength, usage: STORAGE | COPY_DST | COPY_SRC });
    const result = device.createBuffer({ size: 192, usage: COPY_DST | MAP_READ });
    device.queue.writeBuffer(state, 0, context);
    const encoder = device.createCommandEncoder();
    const encode = await createMlaaSpuLeafPass(device, compileSpuLeafToWgsl(0x80, image));
    encode(encoder, state);
    encoder.copyBufferToBuffer(state, 5 * 16, result, 0, 176);
    encoder.copyBufferToBuffer(state, context.byteLength - 16, result, 176, 16);
    device.queue.submit([encoder.finish()]);
    await result.mapAsync(globals.GPUMapMode.READ);
    const words = new Uint32Array(result.getMappedRange());
    assert.deepEqual([...words.subarray(0, 4)], [0x7f7fffff, 0xff7fffff, 0x3f7ff800, 0x3efff800]);
    assert.deepEqual([...words.subarray(8, 12)], [0, 0, 0x3f800000, 0x40c00000]);
    assert.deepEqual([...words.subarray(12, 16)], [0xff000000, 0x00ff0000, 0x0000ff00, 0x000000ff]);
    assert.deepEqual([...words.subarray(16, 20)], [0x00060000, 0x00010000, 0, 0x003f0000]);
    assert.deepEqual([...words.subarray(20, 24)], [8, 0x4fffb, 0x7fff8000, 0x8000]);
    assert.deepEqual([...words.subarray(24, 28)], [0x17fff8, 0, 0, 0]);
    assert.deepEqual([...words.subarray(28, 32)], [0, 1, 1, 0]);
    assert.deepEqual([...words.subarray(32, 36)], [0x70002, 0x50002, 0x7fff0022, 0x8002003e]);
    assert.deepEqual([...words.subarray(36, 40)], [2, 0xfffffffc, 0xfffffffe, 2]);
    assert.deepEqual([...words.subarray(40, 44)], [0xfffd0002, 0x1fffc, 0xfffe, 0xfffd0002]);
    assert.deepEqual([...words.subarray(44, 46)], [0xb0, 2]);
  } finally {
    device.destroy();
  }
});

async function runStrip({ input, width, parameter, shader, entryPoint, outputWords, dispatch }) {
  const gpu = create(["backend=vulkan"]);
  const adapter = await gpu.requestAdapter();
  assert.ok(adapter);
  const device = await adapter.requestDevice();
  try {
    const { STORAGE, UNIFORM, COPY_DST, COPY_SRC, MAP_READ } = globals.GPUBufferUsage;
    const size = outputWords * Uint32Array.BYTES_PER_ELEMENT;
    const inputBuffer = device.createBuffer({ size: input.byteLength, usage: STORAGE | COPY_DST });
    const output = device.createBuffer({ size, usage: STORAGE | COPY_SRC });
    const readback = device.createBuffer({ size, usage: COPY_DST | MAP_READ });
    const params = device.createBuffer({ size: 8, usage: UNIFORM | COPY_DST });
    device.queue.writeBuffer(inputBuffer, 0, input);
    device.queue.writeBuffer(params, 0, Uint32Array.of(width, parameter));
    const pipeline = await device.createComputePipelineAsync({
      layout: "auto",
      compute: { module: device.createShaderModule({ code: shader }), entryPoint },
    });
    const bindGroup = device.createBindGroup({
      layout: pipeline.getBindGroupLayout(0),
      entries: [inputBuffer, output, params].map((buffer, binding) => ({ binding, resource: { buffer } })),
    });
    const commands = device.createCommandEncoder();
    const pass = commands.beginComputePass();
    pass.setPipeline(pipeline);
    pass.setBindGroup(0, bindGroup);
    pass.dispatchWorkgroups(...dispatch);
    pass.end();
    commands.copyBufferToBuffer(output, 0, readback, 0, size);
    device.queue.submit([commands.finish()]);
    await readback.mapAsync(globals.GPUMapMode.READ);
    const pixels = new Uint32Array(readback.getMappedRange()).slice();
    readback.unmap();
    return pixels;
  } finally {
    device.destroy();
  }
}

const runEdges = (input, width, writableWidth) => runStrip({
  input, width, parameter: writableWidth, shader: MLAA_STRIP_EDGES_WGSL, entryPoint: "classifyEdges",
  outputWords: width * 4, dispatch: [Math.ceil(width / 64), 4],
});

const runLengths = (input, width, edgeMask) => runStrip({
  input, width, parameter: edgeMask, shader: MLAA_STRIP_RUNS_WGSL, entryPoint: "scanRuns",
  outputWords: width * 12 + 4, dispatch: [4],
});

const transposeTile = (input, width, height) => runStrip({
  input, width, parameter: height, shader: MLAA_TRANSPOSE_TILE_WGSL, entryPoint: "transposeTile",
  outputWords: width * height, dispatch: [Math.ceil(height / 8), Math.ceil(width / 8)],
});

test("WebGPU MLAA strip classifies horizontal and vertical edges without modifying RGB", async () => {
  const width = 4;
  const input = new Uint32Array(width * 5).fill(0x0000000a);
  input[1] = 0x00000a0b;
  input[4] = 0x0015000a;
  const output = await runEdges(input, width, width - 1);
  assert.equal(output[0], 0xc0);
  assert.equal(output[1], 0x00000ac0);
  assert.equal(output[2], 0);
  assert.equal(output[3], input[3]);
  assert.equal(output[4], 0x001500c1);
});

const capturePath = process.env.RPCS3_TEST_MLAA_CALL_CAPTURE;
test("matches the SPU local store after the captured MLAA edge stage", { skip: !capturePath }, async () => {
  const snapshots = await readFile(capturePath);
  const registers = await readFile(`${capturePath}.gpr`);
  const lsSize = 0x40000;
  assert.equal(snapshots.byteLength, lsSize * 2);
  assert.equal(registers.byteLength, 4096);
  const width = registers.readUInt32LE(8 * 16 + 12);
  assert.equal(width, 720);
  const input = new Uint32Array(width * 5);
  const expected = new Uint32Array(width * 4);
  const starts = Array.from({ length: 5 }, (_, index) => registers.readUInt32LE((index + 3) * 16 + 12));
  for (const [row, start] of starts.entries()) {
    for (let x = 0; x < width; x++) {
      const byte = start + x * 4;
      input[row * width + x] = snapshots.readUInt32LE(byte);
      if (row < 4) expected[row * width + x] = snapshots.readUInt32LE(byte + lsSize);
    }
  }
  const actual = await runEdges(input, width, width - 4);
  const mismatch = actual.findIndex((value, index) => value !== expected[index]);
  assert.equal(mismatch, -1, mismatch === -1 ? undefined :
    `row ${Math.floor(mismatch / width)} pixel ${mismatch % width}: input ${input[mismatch].toString(16)}, got ${actual[mismatch].toString(16)}, expected ${expected[mismatch].toString(16)}`);
});

test("WebGPU MLAA run distances carry across workgroup lanes and reset at gaps", async () => {
  const width = 272;
  const input = new Uint32Array(width * 4).fill(0xdead0180);
  input[0] = 0xdead0100;
  input[266] = 0xdead0140;
  const output = await runLengths(input, width, 0x80);
  assert.equal(output[0], 0xffff0100);
  assert.equal(output[255], 0xfe000180);
  assert.equal(output[257], 0x00010180);
  assert.equal(output[266], 0xffff0140);
  assert.equal(output[267], 0x00000180);
  assert.equal(output[width], 0x00000180);
  assert.deepEqual(output.subarray(width * 4, width * 8), input);
  assert.deepEqual(output.subarray(width * 8, width * 8 + 4), Uint32Array.of(2, 1, 1, 1));
  assert.deepEqual(output.subarray(width * 8 + 4, width * 8 + 6), Uint32Array.of(0x08010400, 0x04002c04));
});

test("WebGPU MLAA run scan preserves descriptors beyond column 1024", async () => {
  const width = 1280;
  const input = new Uint32Array(width * 4).fill(0xdead0180);
  input[1100] = 0xdead0100;
  const output = await runLengths(input, width, 0x80);
  assert.equal(output[1024], 0x00040180);
  assert.equal(output[1100], 0xffff0100);
  assert.equal(output[1101], 0x00000180);
  assert.equal(output[1279], 0xb2000180);
  assert.deepEqual(output.subarray(width * 4, width * 8), input);
  assert.deepEqual(output.subarray(width * 8, width * 8 + 6), Uint32Array.of(2, 1, 1, 1, 0x4b040000, 0xb2003411));
});

const runsCapturePath = process.env.RPCS3_TEST_MLAA_RUNS_CAPTURE;
test("matches captured SPU run distances and original-pixel copies", { skip: !runsCapturePath }, async () => {
  const snapshots = await readFile(runsCapturePath);
  const registers = await readFile(`${runsCapturePath}.gpr`);
  const lsSize = 0x40000;
  assert.equal(snapshots.byteLength, lsSize * 2);
  assert.equal(registers.byteLength, 4096);
  const reg = i => registers.readUInt32LE(i * 16 + 12);
  const width = reg(15);
  assert.equal(width, 720);
  const input = new Uint32Array(width * 4);
  const expected = new Uint32Array(width * 8);
  for (let row = 0; row < 4; row++) {
    for (let x = 0; x < width; x++) {
      const byte = x * 4;
      const index = row * width + x;
      input[index] = snapshots.readUInt32LE(reg(3 + row) + byte);
      expected[index] = snapshots.readUInt32LE(lsSize + reg(3 + row) + byte);
      expected[index + width * 4] = snapshots.readUInt32LE(lsSize + reg(11 + row) + byte);
    }
  }
  const actual = await runLengths(input, width, reg(16) >>> 24);
  const mismatch = actual.subarray(0, expected.length).findIndex((value, index) => value !== expected[index]);
  assert.equal(mismatch, -1, mismatch === -1 ? undefined :
    `row ${Math.floor(mismatch / width)} pixel ${mismatch % width}: got ${actual[mismatch].toString(16)}, expected ${expected[mismatch].toString(16)}`);
  for (let row = 0; row < 4; row++) {
    const start = reg(7 + row);
    const end = registers.readUInt32LE(2048 + 3 * 16 + (3 - row) * 4);
    const count = actual[width * 8 + row];
    assert.equal(count, (end - start) / 16, `run count for row ${row}`);
    const first = width * (8 + row) + 4;
    for (let run = 0; run < count; run++) {
      const guest = snapshots.readUInt32LE(lsSize + start + run * 16 + row * 4);
      assert.equal(actual[first + run], guest, `row ${row} descriptor ${run}`);
    }
  }
});

test("WebGPU MLAA transposes rectangular tiles", async () => {
  const width = 8;
  const height = 12;
  const input = Uint32Array.from({ length: width * height }, (_, index) => index);
  const output = await transposeTile(input, width, height);
  assert.deepEqual(output.slice(0, height), Uint32Array.of(0, 8, 16, 24, 32, 40, 48, 56, 64, 72, 80, 88));
  assert.deepEqual(await transposeTile(output, height, width), input);
});

const transposeCapturePath = process.env.RPCS3_TEST_MLAA_TRANSPOSE_CAPTURE;
test("WebGPU matches the destination of a captured SPU MLAA transpose", { skip: !transposeCapturePath }, async () => {
  const [snapshots, registers] = await Promise.all([
    readFile(transposeCapturePath), readFile(`${transposeCapturePath}.gpr`),
  ]);
  const localStoreSize = 0x40000;
  assert.equal(snapshots.length, localStoreSize * 2);
  assert.equal(registers.length, 4096);
  const preferredLane = (reg) => registers.readUInt32LE(reg * 16 + 12);
  const src = preferredLane(3);
  const dst = preferredLane(4);
  const size = preferredLane(5);
  const words = size * size;
  assert.ok(size > 0 && words <= localStoreSize / 4, `Invalid tile size ${size}`);
  for (const address of [src, dst]) {
    assert.equal(address % 4, 0);
    assert.ok(address + words * 4 <= localStoreSize);
  }
  const input = Uint32Array.from({ length: words }, (_, i) => snapshots.readUInt32LE(src + i * 4));
  const expected = Uint32Array.from({ length: words }, (_, i) => snapshots.readUInt32LE(localStoreSize + dst + i * 4));
  assert.deepEqual(await transposeTile(input, size, size), expected);
});

async function assertCapturedSpuLeaf(entry, capturePath) {
  const [snapshots, registers] = await Promise.all([
    readFile(capturePath), readFile(`${capturePath}.gpr`),
  ]);
  const state = new Uint32Array(SPU_LEAF_STATE_BYTES / 4);
  const registerWords = 512;
  const image = state.subarray(registerWords, -4);
  assert.equal(snapshots.byteLength, 2 * image.byteLength, "paired local-store snapshots");
  assert.equal(registers.byteLength, 2 * registerWords * 4, "paired register snapshots");
  for (let i = 0; i < registerWords; i++) state[i] = registers.readUInt32LE((i ^ 3) * 4);
  for (let i = 0; i < image.length; i++) image[i] = snapshots.readUInt32BE(i * 4);
  const returnPc = state[0] & 0x3fffc;

  const gpu = create(["backend=vulkan"]);
  const adapter = await gpu.requestAdapter();
  assert.ok(adapter);
  const device = await adapter.requestDevice();
  try {
    const { STORAGE, COPY_DST, COPY_SRC, MAP_READ } = globals.GPUBufferUsage;
    const buffer = device.createBuffer({ size: state.byteLength, usage: STORAGE | COPY_DST | COPY_SRC });
    const readback = device.createBuffer({ size: state.byteLength, usage: COPY_DST | MAP_READ });
    device.queue.writeBuffer(buffer, 0, state);
    const encode = await createMlaaSpuLeafPass(device, compileSpuLeafToWgsl(entry, image));
    const encoder = device.createCommandEncoder();
    encode(encoder, buffer);
    encoder.copyBufferToBuffer(buffer, 0, readback, 0, state.byteLength);
    device.queue.submit([encoder.finish()]);
    await readback.mapAsync(globals.GPUMapMode.READ);
    const actual = new Uint32Array(readback.getMappedRange());
    assert.equal(actual.at(-3), 0, "SPU leaf status");
    assert.equal(actual.at(-4), returnPc, "SPU leaf return PC");
    for (let i = 0; i < registerWords; i++) {
      assert.equal(actual[i], registers.readUInt32LE((registerWords + (i ^ 3)) * 4), `r${i >> 2} lane ${i & 3}`);
    }
    for (let i = 0; i < image.length; i++) {
      assert.equal(actual[registerWords + i], snapshots.readUInt32BE(image.byteLength + i * 4), `LS word 0x${(i * 4).toString(16)}`);
    }
  } finally {
    device.destroy();
  }
}

test("the AOT WGSL transpose reproduces captured SPU registers and local store", { skip: !transposeCapturePath },
  () => assertCapturedSpuLeaf(0xa030, transposeCapturePath));

const interpolationCapturePath = process.env.RPCS3_TEST_SPU_INTERPOLATION_CAPTURE;
test("the AOT WGSL interpolation reproduces captured SPU registers and local store", { skip: !interpolationCapturePath },
  () => assertCapturedSpuLeaf(0x7b28, interpolationCapturePath));

const leafCapturePath = process.env.RPCS3_TEST_SPU_LEAF_CAPTURE;
test("the AOT WGSL leaf reproduces a captured SPU call", { skip: !leafCapturePath }, async () => {
  const entryArg = process.env.RPCS3_TEST_SPU_LEAF_ENTRY;
  const entry = Number(entryArg);
  assert.ok(entryArg && Number.isInteger(entry) && entry >= 0 && entry < 0x40000 && entry % 4 === 0,
    "RPCS3_TEST_SPU_LEAF_ENTRY must specify an aligned local-store address");
  await assertCapturedSpuLeaf(entry, leafCapturePath);
});

const transposeReference = process.env.RPCS3_TEST_MLAA_TRANSPOSE_WASM;
const transposeImage = process.env.RPCS3_TEST_MLAA_TRANSPOSE_LS;
test("matches a tile transposition executed by the prebuilt SPU Wasm", { skip: !transposeReference || !transposeImage }, async () => {
  const memory = new WebAssembly.Memory({ initial: 16, maximum: 32768, shared: true });
  const env = { memory, __memory_base: 0, __table_base: 0 };
  const module = await WebAssembly.compile(await readFile(transposeReference));
  for (const entry of WebAssembly.Module.imports(module)) {
    if (entry.kind === "function") {
      env[entry.name] = /^__spu-.*-pp-\d+$/.test(entry.name) || entry.name === "spu_dispatch"
        ? () => {} : () => assert.fail(`Unexpected SPU host call: ${entry.name}`);
    }
  }
  const instance = await WebAssembly.instantiate(module, { env });
  const entries = new Map(Object.entries(instance.exports).flatMap(([name, fn]) => {
    const match = /^__spu-0x([0-9a-f]+)-[^-]+$/i.exec(name);
    return match ? [[Number.parseInt(match[1], 16), fn]] : [];
  }));
  const context = 0x1000;
  const localStore = 0x50000;
  const view = new DataView(memory.buffer);
  const bytes = new Uint8Array(memory.buffer);
  bytes.set(await readFile(transposeImage), localStore);

  const size = 16;
  const input = Uint32Array.from({ length: size * size }, (_, index) => index * 0x10203);
  const src = 0x12000;
  const dst = 0x13000;
  const returnPc = 0x30000;
  new Uint32Array(memory.buffer, localStore + src, input.length).set(input);
  const reg = (id, value) => view.setUint32(context + 48 + id * 16 + 12, value, true);
  reg(0, returnPc);
  reg(3, src);
  reg(4, dst);
  reg(5, size);
  view.setUint32(context + 24, 0xa030, true);
  for (let i = 0; i < 64; ++i) {
    const pc = view.getUint32(context + 24, true);
    if (pc === returnPc) break;
    assert.ok(entries.has(pc), `Missing AOT entry 0x${pc.toString(16)}`);
    entries.get(pc)(context, localStore, 0n);
  }
  assert.equal(view.getUint32(context + 24, true), returnPc);
  const expected = new Uint32Array(memory.buffer, localStore + dst, input.length).slice();
  const actual = await transposeTile(input, size, size);
  const mismatch = actual.findIndex((value, index) => value !== expected[index]);
  assert.equal(mismatch, -1, mismatch < 0 ? undefined :
    `tile pixel ${mismatch}: got ${actual[mismatch].toString(16)}, expected ${expected[mismatch].toString(16)}`);
});

test("batched MLAA scans the transposed view of a GPU-resident framebuffer", async () => {
  const gpu = create(["backend=vulkan"]);
  const adapter = await gpu.requestAdapter();
  assert.ok(adapter);
  const device = await adapter.requestDevice();
  try {
    const width = 8;
    const count = 2;
    const surfaceSize = { width: 9, height: width };
    const input = new Uint32Array(surfaceSize.width * surfaceSize.height).fill(0x0a000000);
    for (let y = 0; y < width; y++) input[y * surfaceSize.width + 5] = 0x0a000055;
    const { STORAGE, UNIFORM, COPY_DST, COPY_SRC, MAP_READ } = globals.GPUBufferUsage;
    const texture = device.createTexture({
      size: surfaceSize, format: "bgra8unorm", usage: globals.GPUTextureUsage.COPY_DST | globals.GPUTextureUsage.COPY_SRC,
    });
    const transfer = await createMlaaSurfaceTransfer(device, { ...surfaceSize, bufferUsage: globals.GPUBufferUsage });
    const classified = device.createBuffer({ size: width * 4 * count * 4, usage: STORAGE });
    const wordsPerStrip = width * 12 + 4;
    const size = wordsPerStrip * count * 4;
    const descriptors = device.createBuffer({ size, usage: STORAGE | COPY_SRC });
    const readback = device.createBuffer({ size, usage: COPY_DST | MAP_READ });
    const edgeParams = device.createBuffer({ size: 8, usage: UNIFORM | COPY_DST });
    const runParams = device.createBuffer({ size: 8, usage: UNIFORM | COPY_DST });
    device.queue.writeTexture({ texture }, input, { bytesPerRow: surfaceSize.width * 4 }, surfaceSize);
    device.queue.writeBuffer(edgeParams, 0, Uint32Array.of(width, width - 4));
    device.queue.writeBuffer(runParams, 0, Uint32Array.of(width, 0x80));
    const encode = await createMlaaStripBatch(device, { inputRowStride: 1, inputColumnStride: surfaceSize.width, stripStep: 4 });
    const encoder = device.createCommandEncoder();
    transfer.read(encoder, { texture });
    encode(encoder, { width, count, pixels: transfer.pixels, classified, descriptors, edgeParams, runParams });
    encoder.copyBufferToBuffer(descriptors, 0, readback, 0, size);
    device.queue.submit([encoder.finish()]);
    await readback.mapAsync(globals.GPUMapMode.READ);
    const output = new Uint32Array(readback.getMappedRange());
    assert.deepEqual(output.slice(width * 8, width * 8 + 4), Uint32Array.of(0, 0, 0, 0));
    assert.deepEqual(output.slice(wordsPerStrip + width * 8, wordsPerStrip + width * 8 + 4), Uint32Array.of(1, 1, 0, 0));
    assert.equal(output[wordsPerStrip + width * 8 + 4], 0x03000000);
    assert.equal(output[wordsPerStrip + width * 8 + 4 + width], 0x03000000);
    readback.unmap();
  } finally {
    device.destroy();
  }
});

test("WebGPU transfers an unaligned BGRA8 surface through guest ARGB storage", async () => {
  const gpu = create(["backend=vulkan"]);
  const adapter = await gpu.requestAdapter();
  assert.ok(adapter);
  const device = await adapter.requestDevice();
  try {
    const bufferUsage = globals.GPUBufferUsage;
    const { COPY_DST, MAP_READ } = bufferUsage;
    const size = { width: 3, height: 2 };
    const transfer = await createMlaaSurfaceTransfer(device, { ...size, bufferUsage });
    const format = "bgra8unorm";
    const output = device.createTexture({ size, format, usage: globals.GPUTextureUsage.COPY_DST | globals.GPUTextureUsage.COPY_SRC });
    const source = device.createTexture({ size, format, usage: globals.GPUTextureUsage.COPY_DST | globals.GPUTextureUsage.COPY_SRC });
    const sourceWords = Uint32Array.of(0x11223344, 0x55667788, 0x99aabbcc, 0xddeeff00, 0x01020304, 0x05060708);
    device.queue.writeTexture({ texture: source }, sourceWords, { bytesPerRow: 12 }, size);
    const readback = device.createBuffer({ size: 512 + 24, usage: COPY_DST | MAP_READ });
    const encoder = device.createCommandEncoder();
    transfer.read(encoder, { texture: source });
    transfer.write(encoder, { texture: output });
    encoder.copyBufferToBuffer(transfer.pixels, 0, readback, 512, 24);
    encoder.copyTextureToBuffer({ texture: output }, { buffer: readback, bytesPerRow: 256 }, size);
    device.queue.submit([encoder.finish()]);
    await readback.mapAsync(globals.GPUMapMode.READ);
    const result = new Uint32Array(readback.getMappedRange());
    assert.deepEqual([...result.subarray(0, 3), ...result.subarray(64, 67)], [...sourceWords]);
    assert.deepEqual([...result.subarray(128, 134)], [0x44332211, 0x88776655, 0xccbbaa99, 0x00ffeedd, 0x04030201, 0x08070605]);
    readback.unmap();
    transfer.destroy();
  } finally {
    device.destroy();
  }
});

const pairingCapture = process.env.RPCS3_TEST_MLAA_PAIRS_CAPTURE;
const batchPairingCapture = process.env.RPCS3_TEST_MLAA_BATCH_PAIR_CAPTURE;
const compactLeafCapture = process.env.RPCS3_TEST_MLAA_COMPACT_LEAF_CAPTURE;
const candidateLeafCapture = process.env.RPCS3_TEST_MLAA_CANDIDATE_LEAF_CAPTURE;
const runLeafCapture = process.env.RPCS3_TEST_MLAA_RUN_LEAF_CAPTURE;
const linkedCompactionCapture = process.env.RPCS3_TEST_MLAA_LINKED_COMPACTION_CAPTURE;
const edgeLeafCapture = process.env.RPCS3_TEST_MLAA_EDGE_LEAF_CAPTURE;
const liveEdgeInput = process.env.RPCS3_TEST_MLAA_ACTUAL_EDGE_INPUT;
const batchEdgeCapture = process.env.RPCS3_TEST_MLAA_BATCH_EDGE_CAPTURE;
const linkedRunCapture = process.env.RPCS3_TEST_MLAA_LINKED_RUN_CAPTURE;
const linkedShapeCapture = process.env.RPCS3_TEST_MLAA_LINKED_SHAPE_CAPTURE;
const checkFramebufferPass = process.env.RPCS3_TEST_MLAA_FRAMEBUFFER_PASS === "1";
const framebufferBundlePath = process.env.RPCS3_TEST_MLAA_FRAMEBUFFER_BUNDLE;
const framebufferSize = process.env.RPCS3_TEST_MLAA_FRAME_SIZE;
const standaloneFramebuffer = framebufferSize !== undefined;
test("the offline MLAA framebuffer pass runs from texture import to writeback", {
  skip: !checkFramebufferPass || (!standaloneFramebuffer && (!edgeLeafCapture || !runLeafCapture || !candidateLeafCapture || !pairingCapture)),
}, async t => {
  const [edges, edgeRegisters, runRegisters, shapeRegisters, pairRegisters] = standaloneFramebuffer ? [] : await Promise.all([
    readFile(edgeLeafCapture), ...[edgeLeafCapture, runLeafCapture, candidateLeafCapture, pairingCapture].map(path => readFile(`${path}.gpr`)),
  ]);
  const reg = (registers, index) => registers.readUInt32LE(index * 16 + 12);
  const width = standaloneFramebuffer ? undefined : reg(edgeRegisters, 8);
  const stripCount = Number(process.env.RPCS3_TEST_MLAA_BATCH_STRIPS ?? 4);
  assert.ok(Number.isSafeInteger(stripCount) && stripCount > 0);
  const bundlePath = framebufferBundlePath;
  let size = { width: stripCount * (bundlePath ? 4 : 5), height: width };
  if (standaloneFramebuffer) {
    assert.ok(bundlePath, "RPCS3_TEST_MLAA_FRAME_SIZE requires an offline bundle");
    const dimensions = /^(\d+)x(\d+)$/.exec(framebufferSize);
    assert.ok(dimensions, "RPCS3_TEST_MLAA_FRAME_SIZE must be WIDTHxHEIGHT");
    size = { width: Number(dimensions[1]), height: Number(dimensions[2]) };
    assert.ok(Object.values(size).every(value => Number.isSafeInteger(value) && value > 0));
  }
  const rows = edgeRegisters && Array.from({ length: 5 }, (_, index) => reg(edgeRegisters, 3 + index));
  const bundle = bundlePath && parseMlaaFramebufferKernels(JSON.parse(await readFile(bundlePath, "utf8")));
  const code = bundle ? undefined : Uint32Array.from({ length: 0x10000 }, (_, word) => edges.readUInt32BE(word * 4));
  const kernels = bundle?.kernels ?? {
    edges: compileSpuLeafToWgsl(0x6f00, code, { batched: true }),
    runs: compileSpuLeafToWgsl(0x7820, code, { batched: true }),
    shape: compileSpuLeafToWgsl(0x7c00, code, { batched: true }),
    pair: compileSpuLeafToWgsl(0x8610, code, { batched: true, skipCompleted: true }),
  };
  const gpu = create(["backend=vulkan"]);
  const adapter = await gpu.requestAdapter();
  assert.ok(adapter);
  const profile = process.env.RPCS3_TEST_MLAA_FRAME_TIMESTAMPS === "1";
  if (profile) {
    const { vendor, architecture, device, description } = adapter.info;
    t.diagnostic(`WebGPU adapter ${[vendor, architecture, device, description].filter(Boolean).join(" ")}`);
  }
  const device = await adapter.requestDevice({ requiredFeatures: profile ? ["timestamp-query"] : [] });
  try {
    const bufferUsage = globals.GPUBufferUsage;
    const { STORAGE, COPY_SRC, COPY_DST, MAP_READ } = bufferUsage;
    const selectedList = index => index & 3;
    const bothDirections = bundle && (standaloneFramebuffer || process.env.RPCS3_TEST_MLAA_BOTH_DIRECTIONS === "1");
    const sharedEdges = process.env.RPCS3_TEST_MLAA_SHARED_EDGES !== "0";
    const jobRowsOverride = process.env.RPCS3_TEST_MLAA_HORIZONTAL_JOB_ROWS;
    const horizontalJobRows = jobRowsOverride === undefined ? undefined : Number(jobRowsOverride);
    const tracePixel = process.env.RPCS3_TEST_MLAA_TRACE_PIXEL;
    const allDirections = bothDirections && await createMlaaFramebufferDirections(device, {
      ...size, bundle, bufferUsage, sharedEdges, horizontalJobRows, readSeamSpans: Boolean(tracePixel),
    });
    const contextTrace = process.env.RPCS3_TEST_MLAA_PAIR_CONTEXT;
    let contextAxis;
    if (contextTrace) {
      const [axis, row] = contextTrace.split(",").map(Number);
      const vertical = axis === 0;
      const rowCount = vertical ? size.width : size.height;
      assert.ok(allDirections && [0, 1].includes(axis) && Number.isInteger(row) && row >= 3 && row + 4 < rowCount,
        "MLAA pair context requires AXIS,ROW with room for all four preceding-row contexts");
      contextAxis = axis;
      const original = allDirections[axis];
      const candidateLists = [0, 1, 2, 3];
      allDirections[axis] = await createMlaaFramebufferDirection(device, {
        bundle, width: original.width, pixelRowStride: original.pixelRowStride, pixelColumnStride: original.pixelColumnStride,
        edgeMask: vertical || !sharedEdges ? 0x80000000 : 0x40000000, orientation: Number(vertical || !sharedEdges), bufferUsage,
        firstPixels: candidateLists.map(list => (row - list) * original.pixelRowStride),
        pixelRows: candidateLists.map(() => [row, row + 1]), candidateLists,
      });
      original.destroy();
    }
    const directionFilter = process.env.RPCS3_TEST_MLAA_DIRECTION;
    const reverseDirections = process.env.RPCS3_TEST_MLAA_REVERSE_DIRECTIONS === "1";
    assert.ok(directionFilter === undefined || (allDirections && ["0", "1"].includes(directionFilter)));
    assert.ok(!reverseDirections || (allDirections && directionFilter === undefined));
    const generatedDirections = reverseDirections ? allDirections.toReversed()
      : directionFilter === undefined ? allDirections : [allDirections[Number(directionFilter)]];
    const generated = generatedDirections ? generatedDirections[0] : bundle && await createMlaaFramebufferDirection(device, {
      bundle, width, firstPixels: Array.from({ length: stripCount }, (_, i) => i * 4),
      pixelRows: Array.from({ length: stripCount }, (_, i) => Array.from({ length: 5 },
        (_, row) => Math.min(i * 4 + row, size.width - 1))),
      availableRows: Array.from({ length: stripCount }, (_, i) => Math.min(5, size.width - i * 4)),
      pixelRowStride: 1, pixelColumnStride: size.width, edgeMask: 0x80000000, orientation: 1, bufferUsage,
    });
    const state = generated ? generated.state
      : device.createBuffer({ size: stripCount * SPU_LEAF_STATE_BYTES, usage: STORAGE | COPY_SRC | COPY_DST });
    if (!bundle) {
      const initial = new Uint32Array(state.size / 4);
      const image = code.slice();
      for (const row of rows) image.fill(0, row / 4, row / 4 + width);
      for (let i = 0; i < stripCount; i++) initial.set(image, i * SPU_LEAF_STATE_BYTES / 4 + 512);
      device.queue.writeBuffer(state, 0, initial);
    }
    const records = (words, makeRecord) => {
      const data = new Uint32Array(stripCount * words);
      for (let i = 0; i < stripCount; i++) data.set(makeRecord(i), i * words);
      return uploadSpuArguments(device, data);
    };
    const pairBase = !generated && reg(pairRegisters, 8);
    const run = !generated && Uint32Array.of(...rows.slice(0, 4),
      ...Array.from({ length: 10 }, (_, i) => reg(runRegisters, i + 7)), reg(runRegisters, 0), 0);
    const shape = !generated && shapeArguments(shapeRegisters);
    const pairCapacity = 640;
    const direction = generated || {
      width, state, pixelRowStride: 1, pixelColumnStride: size.width,
      pairs: device.createBuffer({ size: stripCount * pairCapacity * 16, usage: STORAGE }),
      strip: device.createBuffer({ size: stripCount * 16, usage: STORAGE }),
      primary: device.createBuffer({ size: stripCount * pairCapacity * 48, usage: STORAGE }),
      secondary: device.createBuffer({ size: stripCount * pairCapacity * 48, usage: STORAGE }),
      primaryParams: device.createBuffer({ size: stripCount * 8, usage: STORAGE | COPY_SRC }),
      secondaryParams: device.createBuffer({ size: stripCount * 8, usage: STORAGE | COPY_SRC }),
      arguments: {
        edges: records(12, i => [width, i * 5, 1, size.width, ...rows, reg(edgeRegisters, 0), 0, 0]),
        runs: records(16, () => run),
        shape: records(20, () => shape),
        pair: records(12, i => [...rows.slice(0, 4), reg(shapeRegisters, 8 + selectedList(i)), pairBase,
          reg(shapeRegisters, 12 + selectedList(i)), reg(pairRegisters, 0), reg(pairRegisters, 9), width, 0, 0]),
        export: records(4, i => [pairBase, width, i * 5 + selectedList(i), i * 5 + selectedList(i) + 1]),
      },
    };
    const directions = generatedDirections || [direction];
    const livePath = process.env.RPCS3_TEST_MLAA_LIVE_FRAMEBUFFER;
    const edgeThreshold = Number(process.env.RPCS3_TEST_MLAA_EDGE_THRESHOLD ?? 10);
    const edgeThresholdScale = Number(process.env.RPCS3_TEST_MLAA_EDGE_THRESHOLD_SCALE ?? 89);
    const publishedSeamHalos = Number(process.env.RPCS3_TEST_MLAA_PUBLISHED_SEAM_HALOS ?? 0);
    assert.ok(Number.isInteger(edgeThreshold) && edgeThreshold >= 1 && edgeThreshold <= 256);
    assert.ok(Number.isInteger(edgeThresholdScale) && edgeThresholdScale >= 0 && edgeThresholdScale <= 256);
    assert.ok(Number.isInteger(publishedSeamHalos) && publishedSeamHalos >= 0 && publishedSeamHalos <= 0xffffffff);
    const passOptions = { ...size, kernels, directions, bufferUsage,
      refreshStripColors: process.env.RPCS3_TEST_MLAA_REFRESH_STRIP_COLORS !== "0",
      partitionBlend: process.env.RPCS3_TEST_MLAA_PARTITION_BLEND !== "0",
      copyBoundaryPairBuffers: process.env.RPCS3_TEST_MLAA_COPY_BOUNDARY_PAIRS === "1",
      rescanBoundaryRows: process.env.RPCS3_TEST_MLAA_RESCAN_BOUNDARY_ROWS === "1",
      hleRunScan: process.env.RPCS3_TEST_MLAA_HLE_RUN_SCAN === undefined ? undefined : process.env.RPCS3_TEST_MLAA_HLE_RUN_SCAN === "1",
      classifyBeforeBlend: process.env.RPCS3_TEST_MLAA_CLASSIFY_BEFORE_BLEND === "1",
      sharedEdges,
      ...(livePath ? { edgeThreshold, edgeThresholdScale, outputAlpha: 0 } : {}) };
    const boundaryModes = [process.env.RPCS3_TEST_MLAA_VERTICAL_BOUNDARY_PAIRS,
      process.env.RPCS3_TEST_MLAA_HORIZONTAL_BOUNDARY_PAIRS];
    const axes = [0, 1].filter(axis => boundaryModes[axis] === undefined
      ? bundle?.boundaryPairAxes.includes(axis) : boundaryModes[axis] === "1");
    const boundaryPairContexts = await createMlaaBoundaryPairContexts(device, {
      ...size, bundle, directions: allDirections, bufferUsage, axes, sharedEdges,
    });
    passOptions.boundaryPairContexts = boundaryPairContexts;
    const pass = await createMlaaFramebufferPass(device, passOptions);
    const seamHaloOrder = process.env.RPCS3_TEST_MLAA_PUBLISHED_SEAM_HALOS === undefined ? undefined :
      device.createBuffer({ size: 4, usage: bufferUsage.STORAGE | bufferUsage.COPY_DST });
    if (seamHaloOrder) device.queue.writeBuffer(seamHaloOrder, 0, Uint32Array.of(publishedSeamHalos));
    if (livePath) {
      t.diagnostic(`Framebuffer replay options ${JSON.stringify({
        bundlePath, size, edgeThreshold, edgeThresholdScale, sharedEdges, publishedSeamHalos,
        horizontalJobRows: horizontalJobRows ?? "auto",
        directions: generatedDirections?.map(work => allDirections.indexOf(work)),
        refreshStripColors: passOptions.refreshStripColors,
        classifyBeforeBlend: passOptions.classifyBeforeBlend,
        hleRunScan: passOptions.hleRunScan ?? "auto",
      })}`);
    }
    const usage = globals.GPUTextureUsage.COPY_SRC | globals.GPUTextureUsage.COPY_DST;
    const texture = device.createTexture({ size, format: "bgra8unorm", usage });
    const pattern = process.env.RPCS3_TEST_MLAA_FRAME_PATTERN ?? "sawtooth";
    const live = livePath ? await readFile(livePath) : undefined;
    if (live) assert.equal(live.byteLength, 2 * size.width * size.height * 4, "paired GPU framebuffer byte length");
    assert.ok(["sawtooth", "sparse"].includes(pattern));
    const pixels = Uint32Array.from({ length: size.width * size.height }, (_, index) => {
      if (live) return live.readUInt32LE(index * 4);
      const column = index % size.width;
      const row = Math.floor(index / size.width);
      const boundary = pattern === "sparse" && column >= 64 ? 340 : 340 + column % 5 * 4;
      return row < boundary ? 0x08000000 : 0x08ffffff;
    });
    const bytesPerRow = Math.ceil(size.width * 4 / 256) * 256;
    const surfaceBytes = bytesPerRow * size.height;
    const countBytes = direction.primaryParams.size;
    const spanBytes = live && generated ? 8 * 24 : 0;
    const readback = device.createBuffer({ size: surfaceBytes + countBytes * 2 + 16 + spanBytes, usage: COPY_DST | MAP_READ });
    const repeats = Number(process.env.RPCS3_TEST_MLAA_FRAME_REPEATS ?? 1);
    assert.ok(Number.isSafeInteger(repeats) && repeats > 0);
    const timings = [];
    const encodeTimings = [];
    const timestamps = profile && createMlaaTimestampCapture(device);
    for (let i = 0; i < repeats; i++) {
      device.queue.writeTexture({ texture }, pixels, { bytesPerRow: size.width * 4 }, size);
      const encodeStarted = performance.now();
      const encoder = device.createCommandEncoder();
      pass.encode(timestamps ? timestamps.wrap(encoder) : encoder, { texture }, { texture }, { seamHaloOrder });
      if (timestamps) timestamps.resolve(encoder);
      const commandBuffer = encoder.finish();
      encodeTimings.push((performance.now() - encodeStarted).toFixed(2));
      await device.queue.onSubmittedWorkDone();
      const started = performance.now();
      device.queue.submit([commandBuffer]);
      await device.queue.onSubmittedWorkDone();
      timings.push((performance.now() - started).toFixed(2));
      if (timestamps) t.diagnostic(`Frame ${i + 1}: ${await timestamps.summary()}`);
    }
    if (profile) t.diagnostic(`Command encoding took ${encodeTimings.join(", ")} ms`);
    t.diagnostic(`${directions.length} direction(s), ${size.width}×${size.height} ${live ? "captured LBP2" : pattern} framebuffer writeback took ${timings.join(", ")} ms`);
    for (const [index, pairDiagnostics] of pass.pairDiagnostics.entries()) {
      if (!pairDiagnostics) continue;
      const result = device.createBuffer({ size: pairDiagnostics.size, usage: COPY_DST | MAP_READ });
      const copy = device.createCommandEncoder();
      copy.copyBufferToBuffer(pairDiagnostics, 0, result, 0, result.size);
      device.queue.submit([copy.finish()]);
      await result.mapAsync(globals.GPUMapMode.READ);
      const words = new Uint32Array(result.getMappedRange());
      const outcomes = { untouched: 0, invalidInput: 0, empty: 0, unknownBlock: 0, invalidStore: 0, budget: 0, complete: 0, invalidReturn: 0 };
      const entries = Object.keys(outcomes).slice(1);
      const jobs = [];
      for (let i = 0; i < words.length; i += 4) {
        const [status, blocks, candidates, pairs] = words.subarray(i, i + 4);
        if (!status) outcomes.untouched++;
        for (const [bit, name] of entries.entries()) outcomes[name] += Number((status & (1 << bit)) !== 0);
        if (blocks) jobs.push({ index: i / 4, status, blocks, candidates, pairs });
      }
      jobs.sort((a, b) => b.blocks - a.blocks);
      assert.ok(outcomes.untouched < words.length / 4, "pair job diagnostics did not capture execution");
      t.diagnostic(`Pair jobs in direction ${index}: ${JSON.stringify({ outcomes, longest: jobs.slice(0, 5) })}`);
      result.destroy();
    }
    const candidateCount = process.env.RPCS3_TEST_MLAA_FIND_CANDIDATE_COUNT;
    if (candidateCount !== undefined) {
      const count = Number(candidateCount);
      assert.ok(Number.isInteger(count) && count > 0 && count <= 0xffffff);
      assert.ok(allDirections && kernels.parallelPair, "candidate lookup requires the parallel pairing pass");
      for (const work of directions) {
        const states = work.state.size / SPU_LEAF_STATE_BYTES;
        assert.equal(work.strip.size / 16, states * 4);
        const counts = device.createBuffer({ size: states * 16, usage: COPY_DST | MAP_READ });
        const encoder = device.createCommandEncoder();
        for (let state = 0; state < states; state++) {
          encoder.copyBufferToBuffer(work.state, state * SPU_LEAF_STATE_BYTES + 2048 + 0x2c8cc,
            counts, state * 16, 16);
        }
        device.queue.submit([encoder.finish()]);
        await counts.mapAsync(globals.GPUMapMode.READ);
        const matchingSlots = [];
        const words = new Uint32Array(counts.getMappedRange());
        words.forEach((word, slot) => {
          if ((word & 0xffffff) === count) matchingSlots.push(slot);
        });
        counts.destroy();
        t.diagnostic(`Axis ${allDirections.indexOf(work)} slots with ${count} candidates ${JSON.stringify(matchingSlots)}`);
      }
    }
    const pairWindow = process.env.RPCS3_TEST_MLAA_PAIR_WINDOW;
    if (pairWindow) {
      assert.ok(allDirections && kernels.parallelPair);
      const [axis, first, last] = pairWindow.split(",").map(Number);
      const work = allDirections[axis];
      assert.ok(work && directions.includes(work) && Number.isInteger(first) && Number.isInteger(last)
        && first >= 0 && first <= last && last < work.strip.size / 16 && last - first < 16);
      const slots = last - first + 1;
      const pairStride = work.pairs.size / (work.strip.size / 16);
      const pairBytes = slots * (16 + pairStride);
      const read = device.createBuffer({ size: pairBytes + slots * 4, usage: COPY_DST | MAP_READ });
      const encoder = device.createCommandEncoder();
      encoder.copyBufferToBuffer(work.strip, first * 16, read, 0, slots * 16);
      encoder.copyBufferToBuffer(work.pairs, first * pairStride, read, slots * 16, slots * pairStride);
      const inputSource = index => {
        if (axis === contextAxis) return { state: work.state, offset: index * SPU_LEAF_STATE_BYTES + 2048, list: index };
        const boundary = boundaryPairContexts.find(config => config.direction === work);
        const boundaryIndex = (index - boundary?.firstSlot) / 4;
        if (boundary && Number.isInteger(boundaryIndex) && boundaryIndex >= 0 && boundaryIndex < boundary.context.strip.size / 16) {
          return { state: boundary.context.state, offset: boundaryIndex * SPU_LEAF_STATE_BYTES + 2048, list: 1 };
        }
        return { state: work.state, offset: Math.floor(index / 4) * SPU_LEAF_STATE_BYTES + 2048, list: index % 4 };
      };
      // The four generated lists use consecutive count words. The parallel
      // pairing shader leaves them intact for inspection after blending.
      for (let slot = 0; slot < slots; slot++) {
        const { state, offset, list } = inputSource(first + slot);
        encoder.copyBufferToBuffer(state, offset + 0x2c8cc + list * 4, read, pairBytes + slot * 4, 4);
      }
      device.queue.submit([encoder.finish()]);
      await read.mapAsync(globals.GPUMapMode.READ);
      const words = new Uint32Array(read.getMappedRange());
      const expectedPairCapture = process.env.RPCS3_TEST_MLAA_EXPECT_PAIR_CAPTURE;
      const expectedCompactionCapture = process.env.RPCS3_TEST_MLAA_EXPECT_COMPACTION_CAPTURE;
      let unmatchedGuestRecords;
      assert.ok(!expectedPairCapture || !expectedCompactionCapture, "choose a pairing or compaction capture");
      if (expectedPairCapture || expectedCompactionCapture) {
        let expected;
        if (expectedCompactionCapture) {
          ({ pairWords: expected } = await readSpanOracle(expectedCompactionCapture));
        } else {
          const [localStore, registers] = await Promise.all([readFile(expectedPairCapture), readFile(`${expectedPairCapture}.gpr`)]);
          const start = registers.readUInt32LE(8 * 16 + 12);
          const end = registers.readUInt32LE(2048 + 12 * 4 + 12);
          const count = (end - start) / 16;
          assert.ok(Number.isInteger(count) && count >= 0 && count <= pairStride / 16, "invalid guest pair count");
          expected = Uint32Array.from({ length: count * 4 }, (_, i) => localStore.readUInt32BE(0x40000 + start + i * 4));
          if (slots === 1) {
            const reg = index => registers.readUInt32LE(index * 16 + 12);
            const guestCount = reg(10) & 0xffffff;
            const gpuCount = words[pairBytes / 4] & 0xffffff;
            const tileEdge = work.tileColumns && (first + 1) % work.tileColumns === 0;
            const input = inputSource(first);
            const rowAddresses = first % 4 === 3 && kernels.parallelPair.preparedPairNeighbors
              ? [tileEdge ? 0x16080 : 0xe880, 0xfc80, 0x13880, 0x14c80] : [0xc080, 0xd480, 0xe880, 0xfc80];
            const listAddress = [0x2a0b0, 0x22880, 0x25090, 0x278a0][input.list];
            const candidateWords = Math.min(guestCount, gpuCount, 640) * 4;
            const segments = rowAddresses.map((address, index) => [address, reg(3 + index), work.width, `distance row ${index}`]);
            if (candidateWords) segments.push([listAddress, reg(7), candidateWords, "candidate list"]);
            const inputBytes = segments.reduce((size, [, , count]) => size + count * 4, 0);
            const inputs = device.createBuffer({ size: inputBytes, usage: COPY_DST | MAP_READ });
            const inputEncoder = device.createCommandEncoder();
            let offset = 0;
            for (const [address, , count] of segments) {
              inputEncoder.copyBufferToBuffer(input.state, input.offset + address, inputs, offset, count * 4);
              offset += count * 4;
            }
            device.queue.submit([inputEncoder.finish()]);
            await inputs.mapAsync(globals.GPUMapMode.READ);
            const values = new Uint32Array(inputs.getMappedRange());
            const guestSelector = reg(10) >>> 24;
            const gpuSelector = words[pairBytes / 4] >>> 24;
            t.diagnostic(`Pair slot ${first} candidate counts and selectors, guest ${guestCount}/${guestSelector}, WGSL ${gpuCount}/${gpuSelector}`);
            offset = 0;
            const watchPositions = process.env.RPCS3_TEST_MLAA_PAIR_POSITIONS?.split(",").map(Number) ?? [];
            assert.ok(watchPositions.length <= 12 && watchPositions.every(position => Number.isInteger(position) && position >= 0 && position < work.width));
            for (const [gpuAddress, guestAddress, count, name] of segments) {
              let differences = 0;
              let lowDifferences = 0;
              let guestZeroPositions = 0;
              let gpuZeroPositions = 0;
              let packedIntensityMatches = 0;
              const examples = [];
              for (let index = 0; index < count; index++) {
                const guest = localStore.readUInt32BE(guestAddress + index * 4);
                const gpu = values[offset + index];
                guestZeroPositions += Number((guest & 0xffff) === 0);
                gpuZeroPositions += Number((gpu & 0xffff) === 0);
                const intensityFromPacked = ((gpu & 255) + ((gpu >>> 8) & 255) + ((gpu >>> 16) & 255)) >> 4;
                packedIntensityMatches += Number(intensityFromPacked === ((guest >>> 24) & 63));
                if (guest !== gpu) {
                  differences++;
                  lowDifferences += Number(((guest ^ gpu) & 0x8000ffff) !== 0);
                  if (examples.length < 4) examples.push([index, guest.toString(16), gpu.toString(16)]);
                }
              }
              t.diagnostic(`${name} guest LS 0x${guestAddress.toString(16)}, WGSL LS 0x${gpuAddress.toString(16)}: ` +
                `${differences}/${count} differences, ${lowDifferences} in edge flag or position (index, guest, WGSL) ${JSON.stringify(examples)}`);
              if (name.startsWith("distance")) {
                t.diagnostic(`${name} zero positions, guest ${guestZeroPositions}, WGSL ${gpuZeroPositions}`);
                if (axis === 0 && first === size.width - 1) {
                  t.diagnostic(`${name} intensity recomputed from packed bytes: ${packedIntensityMatches}/${count} matches`);
                }
                if (watchPositions.length && differences) {
                  const samples = watchPositions.map(index => [index, localStore.readUInt32BE(guestAddress + index * 4).toString(16), values[offset + index].toString(16)]);
                  t.diagnostic(`${name} selected positions (index, guest, WGSL) ${JSON.stringify(samples)}`);
                }
              }
              offset += count;
            }
            inputs.destroy();
            if (axis === 0 && live) {
              const edge = (a, b) => {
                const colors = [a, b].map(pixel => [0, 8, 16].map(shift => (pixel >>> shift) & 255));
                const thresholds = colors.map(color => Math.max(edgeThreshold, (Math.max(...color) * edgeThresholdScale) >> 8));
                return colors[0].some((value, channel) => Math.abs(value - colors[1][channel]) >= Math.min(...thresholds));
              };
              const matches = [];
              for (let x = Math.max(0, first - 2); x <= Math.min(size.width - 1, first + 2); x++) {
                let count = 0;
                for (let y = 0; y < size.height - 4; y++) {
                  const index = y * size.width + x;
                  const pixel = pixels[index] & 0xffffff;
                  const intensity = ((pixel & 255) + ((pixel >>> 8) & 255) + (pixel >>> 16)) >> 4;
                  const right = pixels[y * size.width + (x + 1) % size.width];
                  const flags = (edge(pixel, right) ? 128 : 0) | (edge(pixel, pixels[index + size.width]) ? 64 : 0);
                  const raw = (pixel | ((intensity | flags) << 24)) >>> 0;
                  count += Number(raw === localStore.readUInt32BE(reg(3) + y * 4));
                }
                matches.push([x, count]);
              }
              t.diagnostic("Guest first distance input matches classified columns (column, matching words) " + JSON.stringify(matches));
              if (first === size.width - 1) {
                const guestAddress = reg(6);
                const columns = Array.from({ length: size.width }, (_, x) => {
                  let redMatches = 0;
                  let intensityMatches = 0;
                  for (let y = 0; y < size.height - 4; y++) {
                    const pixel = pixels[y * size.width + x] & 0xffffff;
                    const guest = localStore.readUInt32BE(guestAddress + y * 4);
                    const red = pixel >>> 16;
                    const intensity = ((pixel & 255) + ((pixel >>> 8) & 255) + red) >> 4;
                    redMatches += Number(red === ((guest >>> 16) & 255));
                    intensityMatches += Number(intensity === ((guest >>> 24) & 63));
                  }
                  return [x, redMatches, intensityMatches];
                });
                columns.sort((a, b) => b[1] - a[1] || b[2] - a[2]);
                t.diagnostic("Guest wrapped distance source (column, matching red, matching intensity) " + JSON.stringify(columns.slice(0, 6)));
              }
            }
          }
        }
        const count = expected.length / 4;
        assert.ok(count > 0 || slots === 1, "an empty guest list requires a single framebuffer slot");
        const matchingSlots = [];
        for (let slot = 0; slot < slots; slot++) {
          const base = slots * 4 + slot * pairStride / 4;
          if (words[slot * 4 + 1] === count && expected.every((word, index) => words[base + index] === word)) {
            matchingSlots.push(first + slot);
          }
        }
        if (matchingSlots.length) {
          t.diagnostic(`Matched all ${count} captured SPU pair records in slots ${matchingSlots.join(", ")}`);
        } else {
          const records = Array.from({ length: Math.min(count, 16) }, (_, i) =>
            Array.from(expected.subarray(i * 4, (i + 1) * 4), word => word.toString(16).padStart(8, "0")));
          t.diagnostic(`Guest pair endpoints and weights ${JSON.stringify(records)}`);
        }
        if (!matchingSlots.length) unmatchedGuestRecords = count;
      }
      for (let slot = 0; slot < slots; slot++) {
        const [, count, rowA, rowB] = words.subarray(slot * 4, slot * 4 + 4);
        const start = slots * 4 + slot * pairStride / 4;
        const records = Array.from({ length: Math.min(count, slots === 1 ? 16 : 4) }, (_, pair) =>
          [...words.subarray(start + pair * 4, start + (pair + 1) * 4)].map(word => word.toString(16).padStart(8, "0")));
        const candidateWord = words[pairBytes / 4 + slot];
        const candidates = candidateWord & 0xffffff;
        const selector = candidateWord >>> 24;
        t.diagnostic(`Pair slot ${first + slot}, rows ${rowA}/${rowB}, candidates ${candidates}, selector ${selector}, pairs ${count}, endpoints and weights ${JSON.stringify(records)}`);
      }
      if (unmatchedGuestRecords !== undefined) {
        assert.fail(`No slot in ${first}–${last} matched the ${unmatchedGuestRecords} captured SPU pair records`);
      }
      read.destroy();
    }
    if (tracePixel) {
      assert.ok(allDirections, "pixel tracing requires framebuffer directions");
      const coordinates = /^(\d+),(\d+)$/.exec(tracePixel);
      assert.ok(coordinates, "RPCS3_TEST_MLAA_TRACE_PIXEL must be X,Y");
      const x = Number(coordinates[1]);
      const y = Number(coordinates[2]);
      assert.ok(x < size.width && y < size.height);
      for (const work of directions) {
        const axis = allDirections.indexOf(work);
        const [row, column] = axis === 0 ? [x, y] : [y, x];
        const firstSlot = Math.max(0, row - 1);
        const entries = ["primary", "secondary"].map(list => ({ list, spans: work[list], params: work[`${list}Params`],
          start: firstSlot, strip: firstSlot, slots: row - firstSlot + 1 }));
        for (let strip = firstSlot; strip <= row; strip++) {
          if (!work.seamBuffers || (strip + 1) % work.seamStride !== 0 || strip + 1 >= work.primaryParams.size / 8) continue;
          const seam = Math.floor(strip / work.seamStride);
          for (const [index, list] of ["primary", "secondary"].entries()) {
            entries.push({ list: `following owner ${list}`, spans: work.seamBuffers.spans, params: work.seamBuffers.params,
              start: 2 * seam + index, strip, slots: 1 });
          }
        }
        for (const { list, spans, params, start, strip, slots } of entries) {
          assert.ok((spans.usage & COPY_SRC) && (params.usage & COPY_SRC), `pixel trace can read ${list} buffers`);
          const slotBytes = spans.size / (params.size / 8);
          const spanOffset = slots * 8;
          const read = device.createBuffer({ size: spanOffset + slots * slotBytes, usage: COPY_DST | MAP_READ });
          const encoder = device.createCommandEncoder();
          encoder.copyBufferToBuffer(params, start * 8, read, 0, spanOffset);
          encoder.copyBufferToBuffer(spans, start * slotBytes, read, spanOffset, slots * slotBytes);
          device.queue.submit([encoder.finish()]);
          await read.mapAsync(globals.GPUMapMode.READ);
          const words = new Uint32Array(read.getMappedRange());
          for (let slot = 0; slot < slots; slot++) {
            const count = words[slot * 2 + 1];
            const base = (spanOffset + slot * slotBytes) / 4;
            assert.ok(count <= slotBytes / 24);
            let nearest;
            let nearestDistance = Infinity;
            for (let index = 0; index < count; index++) {
              const span = [...words.subarray(base + index * 6, base + (index + 1) * 6)];
              const [first, last, firstWeight, lastWeight, rowA, rowB] = span;
              if (rowA !== row && rowB !== row) continue;
              const distance = Math.max(first - column, column - last, 0);
              if (distance < nearestDistance) {
                nearest = span;
                nearestDistance = distance;
              }
              if (distance === 0) {
                const midpoint = Math.floor((first + last) / 2);
                const oddMidpoint = column === midpoint && midpoint % 2 === 1;
                const firstHalf = firstWeight !== 0 && column <= midpoint;
                const lastHalf = lastWeight !== 0 && (column > midpoint || oddMidpoint);
                const secondary = list.endsWith("secondary");
                const weighted = secondary
                  ? rowA === row && (column <= midpoint ? firstHalf : lastHalf)
                  : (rowA === row && firstHalf) || (rowB === row && lastHalf);
                const slotStrip = strip + slot;
                const seam = work.seamBuffers && (slotStrip + 1) % work.seamStride === 0;
                const suppressed = !secondary && !seam && row === slotStrip && slotStrip + 1 < work.primaryParams.size / 8 &&
                  work.jobRows > 0 && (slotStrip + 1) % work.jobRows === 0;
                t.diagnostic(`Pixel ${x},${y} axis ${axis} ${list} slot ${slotStrip} index ${index} span ${JSON.stringify(span)} weighted=${weighted} suppressed=${suppressed}`);
              }
            }
            if (nearestDistance > 0) {
              t.diagnostic(`Pixel ${x},${y} axis ${axis} ${list} slot ${strip + slot} has ${count} spans, nearest on row ${row}: ${JSON.stringify(nearest ?? null)}`);
            }
          }
          read.destroy();
        }
      }
    }
    const copy = device.createCommandEncoder();
    copy.copyTextureToBuffer({ texture }, { buffer: readback, bytesPerRow }, size);
    copy.copyBufferToBuffer(direction.primaryParams, 0, readback, surfaceBytes, countBytes);
    copy.copyBufferToBuffer(direction.secondaryParams, 0, readback, surfaceBytes + countBytes, countBytes);
    copy.copyBufferToBuffer(state, SPU_LEAF_STATE_BYTES - 16, readback, surfaceBytes + countBytes * 2, 16);
    if (spanBytes) copy.copyBufferToBuffer(direction.primary, direction.primary.size / (countBytes / 8), readback,
      surfaceBytes + countBytes * 2 + 16, spanBytes);
    device.queue.submit([copy.finish()]);
    await readback.mapAsync(globals.GPUMapMode.READ);
    const output = new Uint32Array(readback.getMappedRange());
    const counts = output.subarray(surfaceBytes / 4, (surfaceBytes + countBytes * 2) / 4);
    const statusOffset = (surfaceBytes + countBytes * 2) / 4;
    const status = output.subarray(statusOffset, statusOffset + 4);
    if (!live) assert.ok(counts.some((value, index) => (index & 1) && value > 0), `the workload generated blend spans (PC ${status[0].toString(16)}, status ${status[1]}, cycles ${status[3]})`);
    if (bundle) {
      assert.ok(counts.every((value, index) => (index & 1) || value === direction.width), "each candidate list reached compaction");
    }
    const pixelAt = index => output[Math.floor(index / size.width) * bytesPerRow / 4 + index % size.width];
    const rowReference = process.env.RPCS3_TEST_MLAA_ROW_REFERENCE ?? process.env.RPCS3_TEST_MLAA_PUT_REFERENCE;
    if (rowReference) {
      const [capturePath, ...fields] = rowReference.split(",");
      const coordinates = fields.slice(0, 4);
      const phase = fields[4];
      const [x, y, lsa, count] = coordinates.map(Number);
      assert.ok(capturePath && coordinates.length === 4 && fields.length <= 5 &&
        [x, y, lsa, count].every(Number.isSafeInteger) && [undefined, "entry", "return"].includes(phase),
        "MLAA row reference must be LOCAL_STORE,X,Y,LSA,WORDS[,entry|return]");
      const capture = await readFile(capturePath);
      assert.equal(capture.length, phase ? 0x80000 : 0x40000);
      const snapshotOffset = phase === "return" ? 0x40000 : 0;
      assert.ok(x >= 0 && y >= 0 && y < size.height && lsa >= 0 && lsa % 4 === 0 &&
        count > 0 && x + count <= size.width && lsa + count * 4 <= 0x40000);
      let mismatches = 0;
      const examples = [];
      for (let offset = 0; offset < count; offset++) {
        const guest = capture.readUInt32BE(snapshotOffset + lsa + offset * 4) & 0xffffff;
        const gpu = pixelAt(y * size.width + x + offset) & 0xffffff;
        if (guest === gpu) continue;
        mismatches++;
        if (examples.length < 8) examples.push([x + offset, guest.toString(16), gpu.toString(16)]);
      }
      t.diagnostic(`Guest ${phase ?? "DMA PUT"} row ${y}, columns ${x}–${x + count - 1}: ${mismatches}/${count} RGB differences (column, guest, GPU) ${JSON.stringify(examples)}`);
      assert.equal(mismatches, 0, "GPU framebuffer matches the captured guest row");
    }
    if (profile) {
      const hash = createHash("sha256");
      for (let row = 0; row < size.height; row++) {
        hash.update(new Uint8Array(output.buffer, output.byteOffset + row * bytesPerRow, size.width * 4));
      }
      t.diagnostic(`Framebuffer SHA-256 ${hash.digest("hex")}`);
    }
    const wrapInputCapture = process.env.RPCS3_TEST_MLAA_WRAP_INPUT_CAPTURE;
    if (wrapInputCapture) {
      assert.equal(directionFilter, "0", "wrapped input comparison requires the vertical pass alone");
      const [store, registers] = await Promise.all([readFile(wrapInputCapture), readFile(`${wrapInputCapture}.gpr`)]);
      const rowAddress = registers.readUInt32LE(5 * 16 + 12);
      const compareColumn = (column, read) => {
        let matches = 0;
        for (let row = 0; row < size.height; row++) {
          const rgb = read(row * size.width + column) & 0xffffff;
          const red = rgb >>> 16;
          const intensity = (red + ((rgb >>> 8) & 255) + (rgb & 255)) >> 4;
          const guest = store.readUInt32BE(rowAddress + row * 4);
          matches += Number(((intensity << 24) | (red << 16)) === (guest & 0x3fff0000));
        }
        return matches;
      };
      const original = [0, 1].map(column => compareColumn(column, index => pixels[index]));
      const blended = [0, 1].map(column => compareColumn(column, pixelAt));
      t.diagnostic(`Wrapped input color matches by source column, before vertical blending ${original}, after ${blended}, out of ${size.height}`);
    }
    if (tracePixel) {
      const [x, y] = tracePixel.split(",").map(Number);
      const index = y * size.width + x;
      t.diagnostic(`Pixel ${x},${y} output ${pixelAt(index).toString(16).padStart(8, "0")}`);
      if (live) {
        const rgb = word => (word & 0xffffff).toString(16).padStart(6, "0");
        for (const row of [y - 1, y, y + 1].filter(row => row >= 0 && row < size.height)) {
          const samples = [-2, -1, 0, 1, 2].map(offset => {
            const column = (x + offset + size.width) % size.width;
            const position = row * size.width + column;
            return [column, rgb(pixels[position]), rgb(live.readUInt32LE(pixels.byteLength + position * 4)), rgb(pixelAt(position))];
          });
          t.diagnostic(`Pixel neighborhood row ${row} (column, input, guest, WGSL) ${JSON.stringify(samples)}`);
        }
      }
    }
    const browserSummaryPath = process.env.RPCS3_TEST_MLAA_BROWSER_SUMMARY;
    if (browserSummaryPath) {
      const { mlaaVerification } = JSON.parse(await readFile(browserSummaryPath, "utf8"));
      assert.equal(mlaaVerification?.pixels, pixels.length);
      assert.match(mlaaVerification?.sha256 ?? "", /^[a-f0-9]{64}$/);
      if (mlaaVerification.inputSha256) {
        assert.ok(live, "the comparison requires the paired guest framebuffer capture");
        const inputSha256 = createHash("sha256").update(live.subarray(0, pixels.byteLength)).digest("hex");
        assert.equal(inputSha256, mlaaVerification.inputSha256, "the report and the paired capture must describe the same input frame");
      }
      const hash = createHash("sha256");
      for (let row = 0; row < size.height; row++) {
        hash.update(new Uint8Array(output.buffer, output.byteOffset + row * bytesPerRow, size.width * 4));
      }
      assert.equal(hash.digest("hex"), mlaaVerification.sha256, "live and offline WebGPU produced the same BGRA framebuffer");
      t.diagnostic(`Live and offline WebGPU matched all ${pixels.length} BGRA pixels`);
    }
    const pairingReferencePath = process.env.RPCS3_TEST_MLAA_REFERENCE_PAIR_BUNDLE;
    const compareBoundaryMerge = process.env.RPCS3_TEST_MLAA_COMPARE_BOUNDARY_MERGE === "1";
    const compareBoundaryRuns = process.env.RPCS3_TEST_MLAA_COMPARE_BOUNDARY_RUNS === "1";
    if (pairingReferencePath || compareBoundaryMerge || compareBoundaryRuns || process.env.RPCS3_TEST_MLAA_COMPARE_SERIAL_PAIRING === "1") {
      assert.ok(kernels.parallelPair && directions.every(work => work.arguments.pairBatch));
      const referencePair = pairingReferencePath && parseMlaaFramebufferKernels(
        JSON.parse(await readFile(pairingReferencePath, "utf8"))).kernels.parallelPair;
      if (pairingReferencePath) assert.ok(referencePair);
      const referenceOptions = compareBoundaryMerge || compareBoundaryRuns
        ? { copyBoundaryPairBuffers: compareBoundaryMerge, rescanBoundaryRows: compareBoundaryRuns }
        : { kernels: { ...kernels, parallelPair: referencePair || undefined } };
      const referencePass = await createMlaaFramebufferPass(device, {
        ...passOptions, ...referenceOptions,
      });
      const referenceReadback = device.createBuffer({ size: surfaceBytes, usage: COPY_DST | MAP_READ });
      try {
        device.queue.writeTexture({ texture }, pixels, { bytesPerRow: size.width * 4 }, size);
        const encoder = device.createCommandEncoder();
        referencePass.encode(encoder, { texture }, { texture }, { seamHaloOrder });
        encoder.copyTextureToBuffer({ texture }, { buffer: referenceReadback, bytesPerRow }, size);
        device.queue.submit([encoder.finish()]);
        await referenceReadback.mapAsync(globals.GPUMapMode.READ);
        const referencePixels = new Uint32Array(referenceReadback.getMappedRange());
        let differences = 0;
        for (let row = 0; row < size.height; row++) {
          const start = row * bytesPerRow / 4;
          for (let column = 0; column < size.width; column++) {
            differences += Number(output[start + column] !== referencePixels[start + column]);
          }
        }
        assert.equal(differences, 0, "candidate and reference pipelines produce identical framebuffer pixels");
        t.diagnostic(`Candidate and reference pipelines matched all ${pixels.length} BGRA pixels`);
      } finally {
        referenceReadback.destroy();
        referencePass.destroy();
      }
    }
    if (live && (directionFilter === undefined || !rowReference)) {
      let mismatches = 0;
      let rgbMismatches = 0;
      let guestChanges = 0;
      let gpuChanges = 0;
      let guestRgbChanges = 0;
      let gpuRgbChanges = 0;
      let sharedRgbChanges = 0;
      const columnThirds = Array.from({ length: 3 }, () => [0, 0, 0]);
      const rowThirds = Array.from({ length: 3 }, () => [0, 0, 0]);
      const rowLanes = [0, 0, 0, 0];
      const columnLanes = [0, 0, 0, 0];
      const mismatchesByRow = new Uint32Array(size.height);
      const mismatchesByColumn = new Uint32Array(size.width);
      const borders = [0, 0, 0, 0];
      const rightBorderSamples = [];
      const traceMismatchColumns = process.env.RPCS3_TEST_MLAA_MISMATCH_COLUMNS?.split(",").map(Number) ?? [];
      assert.ok(traceMismatchColumns.length <= 8 && traceMismatchColumns.every(x => Number.isInteger(x) && x >= 0 && x < size.width));
      const mismatchSamples = new Map(traceMismatchColumns.map(x => [x, []]));
      let absoluteRgbError = 0;
      let oneStepMismatches = 0;
      let largestRgbMismatch;
      const alphas = [new Uint32Array(256), new Uint32Array(256), new Uint32Array(256)];
      for (let index = 0; index < pixels.length; index++) {
        const reference = live.readUInt32LE(pixels.byteLength + index * 4);
        const gpuPixel = pixelAt(index);
        const x = index % size.width;
        const y = Math.floor(index / size.width);
        const rgbMismatch = ((gpuPixel ^ reference) & 0x00ffffff) !== 0;
        mismatches += Number(gpuPixel !== reference);
        rgbMismatches += Number(rgbMismatch);
        if (rgbMismatch) {
          const deltas = [0, 8, 16].map(shift => Math.abs(((gpuPixel >>> shift) & 255) - ((reference >>> shift) & 255)));
          const error = deltas[0] + deltas[1] + deltas[2];
          absoluteRgbError += error;
          if (!largestRgbMismatch || error > largestRgbMismatch.error) {
            largestRgbMismatch = {
              x, y, error,
              input: (pixels[index] & 0xffffff).toString(16).padStart(6, "0"),
              guest: (reference & 0xffffff).toString(16).padStart(6, "0"),
              gpu: (gpuPixel & 0xffffff).toString(16).padStart(6, "0"),
            };
          }
          oneStepMismatches += Number(Math.max(...deltas) === 1);
          rowLanes[y % 4]++;
          columnLanes[x % 4]++;
          mismatchesByRow[y]++;
          mismatchesByColumn[x]++;
          borders[0] += Number(y < 4);
          borders[1] += Number(y >= size.height - 4);
          borders[2] += Number(x < 4);
          borders[3] += Number(x >= size.width - 4);
          if (x >= size.width - 4 && rightBorderSamples.length < 6) {
            rightBorderSamples.push([x, y, ...[pixels[index], reference, gpuPixel].map(word => (word & 0xffffff).toString(16))]);
          }
          const samples = mismatchSamples.get(x);
          if (samples && samples.length < 6) {
            samples.push([y, error, ...[pixels[index], reference, gpuPixel].map(word => (word & 0xffffff).toString(16))]);
          }
        }
        guestChanges += Number(pixels[index] !== reference);
        const changedGuest = ((pixels[index] ^ reference) & 0x00ffffff) !== 0;
        const changedGpu = ((pixels[index] ^ gpuPixel) & 0x00ffffff) !== 0;
        guestRgbChanges += Number(changedGuest);
        gpuRgbChanges += Number(changedGpu);
        sharedRgbChanges += Number(changedGuest && changedGpu);
        const third = columnThirds[Math.floor(x * 3 / size.width)];
        third[0] += Number(changedGuest);
        third[1] += Number(changedGpu);
        third[2] += Number(changedGuest && changedGpu);
        const rowThird = rowThirds[Math.floor(y * 3 / size.height)];
        rowThird[0] += Number(changedGuest && !changedGpu);
        rowThird[1] += Number(changedGpu && !changedGuest);
        rowThird[2] += Number(changedGuest && changedGpu && rgbMismatch);
        gpuChanges += Number(pixels[index] !== gpuPixel);
        alphas[0][pixels[index] >>> 24]++;
        alphas[1][reference >>> 24]++;
        alphas[2][gpuPixel >>> 24]++;
      }
      t.diagnostic(`Guest changed ${guestChanges} pixels, GPU changed ${gpuChanges}, and ${mismatches} pixels differ (${rgbMismatches} in RGB)`);
      const alphaSummary = histogram => Array.from(histogram.entries()).sort((a, b) => b[1] - a[1])
        .filter(([, count]) => count).slice(0, 3).map(([value, count]) => `${value}:${count}`).join(", ");
      t.diagnostic(`RGB changes: guest ${guestRgbChanges}, GPU ${gpuRgbChanges}, overlap ${sharedRgbChanges}. Alpha value counts (input; guest; GPU): ${alphas.map(alphaSummary).join("; ")}`);
      t.diagnostic(`RGB changes by framebuffer third (guest, GPU, overlap): ${JSON.stringify(columnThirds)}`);
      t.diagnostic(`RGB mismatches from top to bottom (guest only, GPU only, both changed): ${JSON.stringify(rowThirds)}`);
      t.diagnostic(`RGB mismatches by four-pixel lane (rows, columns): ${JSON.stringify([rowLanes, columnLanes])}`);
      const hottest = counts => Array.from(counts.entries()).sort((a, b) => b[1] - a[1]).slice(0, 6);
      t.diagnostic(`Rows and columns with the most RGB mismatches: ${JSON.stringify([hottest(mismatchesByRow), hottest(mismatchesByColumn)])}`);
      t.diagnostic(`RGB mismatches within four pixels of each border (top, bottom, left, right): ${JSON.stringify(borders)}`);
      t.diagnostic(`Right border samples (x, y, input, guest, GPU): ${JSON.stringify(rightBorderSamples)}`);
      for (const [x, samples] of mismatchSamples) {
        t.diagnostic(`Column ${x} mismatches (y, error, input, guest, GPU): ${JSON.stringify(samples)}`);
      }
      t.diagnostic(`Total absolute RGB error ${absoluteRgbError}, with ${oneStepMismatches} pixels differing by at most one per channel`);
      if (largestRgbMismatch) t.diagnostic(`Largest RGB mismatch ${JSON.stringify(largestRgbMismatch)}`);
      t.diagnostic(`First strip span counts (primary; secondary): ${[0, countBytes / 4].map(offset =>
        [counts[offset + 1], counts[offset + 3], counts[offset + 5], counts[offset + 7]].join(", ")).join("; ")}`);
      if (spanBytes) {
        const spans = output.subarray(statusOffset + 4);
        const windows = Array.from({ length: Math.min(counts[3], 8) }, (_, index) => [...spans.subarray(index * 6, index * 6 + 6)]);
        t.diagnostic(`Primary spans for the second list: ${JSON.stringify(windows)}`);
      }
      assert.equal(mismatches, 0, "captured framebuffer output mismatches");
    } else {
      assert.ok(pixels.some((pixel, index) => pixelAt(index) !== pixel), "the workload changed framebuffer pixels");
    }
    readback.unmap();
    pass.destroy();
    seamHaloOrder?.destroy();
    if (generated) for (const work of allDirections || directions) work.destroy();
  } finally {
    device.destroy();
  }
});

function createMlaaTimestampCapture(device) {
  const count = 128;
  const { QUERY_RESOLVE, COPY_SRC, COPY_DST, MAP_READ } = globals.GPUBufferUsage;
  const querySet = device.createQuerySet({ type: "timestamp", count });
  const resolved = device.createBuffer({ size: count * 8, usage: QUERY_RESOLVE | COPY_SRC });
  const readback = device.createBuffer({ size: count * 8, usage: COPY_DST | MAP_READ });
  const labels = [];
  return {
    wrap(encoder) {
      return {
        clearBuffer: encoder.clearBuffer.bind(encoder),
        copyBufferToBuffer: encoder.copyBufferToBuffer.bind(encoder),
        copyTextureToBuffer: encoder.copyTextureToBuffer.bind(encoder),
        copyBufferToTexture: encoder.copyBufferToTexture.bind(encoder),
        beginComputePass({ label }) {
          const index = labels.length * 2;
          assert.ok(index + 1 < count);
          labels.push(label);
          return encoder.beginComputePass({ label, timestampWrites: {
            querySet, beginningOfPassWriteIndex: index, endOfPassWriteIndex: index + 1,
          } });
        },
      };
    },
    resolve(encoder) {
      encoder.resolveQuerySet(querySet, 0, labels.length * 2, resolved, 0);
      encoder.copyBufferToBuffer(resolved, 0, readback, 0, labels.length * 16);
    },
    async summary() {
      await readback.mapAsync(globals.GPUMapMode.READ);
      const timestamps = new BigUint64Array(readback.getMappedRange());
      const totals = new Map();
      const pairingByDirection = [];
      for (const [index, label] of labels.entries()) {
        const elapsed = Number(timestamps[index * 2 + 1] - timestamps[index * 2]) / 1e6;
        if (label === "prepareSpuStrip") pairingByDirection.push(0);
        if (label === "spu_leaf_8610_batch" || label === "mlaa_pair_jobs") {
          pairingByDirection[pairingByDirection.length - 1] += elapsed;
        }
        totals.set(label, (totals.get(label) ?? 0) + elapsed);
      }
      readback.unmap();
      labels.length = 0;
      const stages = [...totals.entries()].sort((a, b) => b[1] - a[1]).map(([label, elapsed]) => `${label} ${elapsed.toFixed(2)} ms`).join(", ");
      return `${stages}. Pairing by direction: ${pairingByDirection.map(elapsed => elapsed.toFixed(2)).join(", ")} ms`;
    },
  };
}
test("offline SPU edge classification consumes the GPU framebuffer strip", { skip: !edgeLeafCapture },
  () => compareSpuLeaf(edgeLeafCapture, 0x6f00));
test("fused framebuffer import reproduces captured SPU edge classification", { skip: !edgeLeafCapture },
  () => compareSpuLeaf(edgeLeafCapture, 0x6f00, { classifyOnImport: true, framebufferPath: liveEdgeInput }));
test("offline SPU run scan preserves its full candidate records in GPU-owned local store", { skip: !runLeafCapture },
  () => compareSpuLeaf(runLeafCapture, 0x7820));
test("offline SPU candidate shaping matches the captured GPU-owned local store", { skip: !candidateLeafCapture },
  () => compareSpuLeaf(candidateLeafCapture, 0x7c00));
test("offline SPU edge pairing matches the captured GPU-owned local store", { skip: !pairingCapture },
  () => compareSpuLeaf(pairingCapture, 0x8610));
test("offline SPU span compaction matches the captured GPU-owned local store", { skip: !compactLeafCapture },
  () => compareSpuLeaf(compactLeafCapture, 0x76b0));
const descriptorWriterCapture = process.env.RPCS3_TEST_SPU_DESCRIPTOR_WRITER_CAPTURE;
test("the lifted SPU tile writer reproduces the captured descriptor overwrite", { skip: !descriptorWriterCapture },
  () => compareSpuLeaf(descriptorWriterCapture, 0x7b28));
for (const pc of [0x91b0, 0x93a0]) {
  const entry = pc.toString(16);
  const capture = process.env[`RPCS3_TEST_MLAA_WRITEBACK_${entry.toUpperCase()}_CAPTURE`];
  test(`offline SPU writeback routine 0x${entry} matches captured local store`, { skip: !capture },
    () => compareSpuLeaf(capture, pc));
}

test("one offline SPU dispatch pairs captured strips independently", { skip: !pairingCapture || !batchPairingCapture },
  t => compareSpuBatch(t, 0x8610, [pairingCapture, batchPairingCapture]));

test("parallel pairing reproduces captured SPU descriptors for independent strips", { skip: !pairingCapture || !batchPairingCapture }, async t => {
  const captures = await Promise.all([pairingCapture, batchPairingCapture].map(async path => ({
    image: await readFile(path), registers: await readFile(`${path}.gpr`),
  })));
  const traceScan = process.env.RPCS3_TEST_MLAA_TRACE_PAIR_SCAN === "1";
  if (traceScan) {
    // Use the same SDK rows and list with fewer iterations to exercise the short loop.
    captures.push({ ...captures[0], scanCount: 2 }, { ...captures[0], scanCount: 3 });
  }
  const lsSize = 0x40000;
  const stateWords = SPU_LEAF_STATE_BYTES / 4;
  const capacity = 640;
  const states = new Uint32Array(captures.length * stateWords);
  const jobs = new Uint32Array(captures.length * 12);
  const expected = captures.map(({ image, registers, scanCount }, index) => {
    assert.equal(image.length, lsSize * 2);
    assert.equal(registers.length, 4096);
    const base = index * stateWords + 512;
    for (let word = 0; word < lsSize / 4; word++) states[base + word] = image.readUInt32BE(word * 4);
    const countAddress = 0x3ff00;
    const lane = (reg, word = 0) => registers.readUInt32LE(reg * 16 + (3 - word) * 4);
    for (let word = 0; word < 4; word++) states[base + countAddress / 4 + word] = lane(10, word);
    if (scanCount) states[base + countAddress / 4] = (lane(10) & 0xff000000) | scanCount;
    const start = lane(8);
    const width = lane(11) / 4;
    assert.ok(Number.isInteger(width) && width > 0 && width <= 1280, "invalid guest pairing width");
    jobs.set([lane(3), lane(4), lane(5), lane(6), lane(7), start, countAddress, lane(0), lane(9), width, 0, width], index * 12);
    if (scanCount) return undefined;
    const end = registers.readUInt32LE(2048 + 3 * 16 + 12);
    assert.ok(end >= start && (end - start) % 16 === 0 && end - start <= capacity * 16);
    return Uint32Array.from({ length: (end - start) / 4 }, (_, word) => image.readUInt32BE(lsSize + start + word * 4));
  });
  const deferTrialRecords = process.env.RPCS3_TEST_MLAA_DEFER_TRIAL_RECORDS === "1";
  const { wgsl, entryFnName, workgroupSize, deferred, dispatchUniform } = compileMlaaParallelPairingToWgsl(states.subarray(512, 512 + lsSize / 4), {
    traceScan,
    deferTrialRecords,
  });
  if (deferTrialRecords) assert.equal(deferred.length, 2, "both pairing loops defer trial records");
  const gpu = create(["backend=vulkan"]);
  const adapter = await gpu.requestAdapter();
  assert.ok(adapter);
  const device = await adapter.requestDevice();
  try {
    const { STORAGE, COPY_DST, COPY_SRC, MAP_READ } = globals.GPUBufferUsage;
    const pairsBytes = captures.length * capacity * 16;
    const stripsBytes = captures.length * 16;
    const state = device.createBuffer({ size: states.byteLength, usage: STORAGE | COPY_DST });
    const job = device.createBuffer({ size: jobs.byteLength, usage: STORAGE | COPY_DST });
    const pairs = device.createBuffer({ size: pairsBytes, usage: STORAGE | COPY_SRC });
    const strips = device.createBuffer({ size: stripsBytes, usage: STORAGE | COPY_SRC });
    const traceBytes = traceScan ? captures.length * 7 * 16 : 0;
    const trace = traceBytes ? device.createBuffer({ size: traceBytes, usage: STORAGE | COPY_SRC }) : undefined;
    const maxCandidates = Math.max(1, ...captures.map(({ registers, scanCount }) =>
      scanCount ?? (registers.readUInt32LE(10 * 16 + 12) & 0xffffff)));
    const searchStride = Math.ceil(Math.min(maxCandidates, 4096) / 32) * 32;
    const searchBytes = trace ? searchStride * captures.length * 8 : 0;
    const searches = searchBytes ? device.createBuffer({ size: searchBytes, usage: STORAGE | COPY_SRC }) : undefined;
    const matchBytes = searchBytes / 2;
    const matches = matchBytes ? device.createBuffer({ size: matchBytes, usage: STORAGE | COPY_SRC }) : undefined;
    const readback = device.createBuffer({ size: pairsBytes + stripsBytes + traceBytes + searchBytes + matchBytes, usage: COPY_DST | MAP_READ });
    device.queue.writeBuffer(state, 0, states);
    device.queue.writeBuffer(job, 0, jobs);
    const module = device.createShaderModule({ code: wgsl });
    const pipeline = await device.createComputePipelineAsync({ layout: "auto", compute: { module, entryPoint: entryFnName } });
    const encoder = device.createCommandEncoder();
    const pass = encoder.beginComputePass();
    pass.setPipeline(pipeline);
    const bindings = [state, job, pairs, strips, job].map((buffer, binding) => ({ binding, resource: { buffer } }));
    if (trace) bindings.push({ binding: 5, resource: { buffer: trace } }, { binding: 7, resource: { buffer: matches } });
    if (dispatchUniform) {
      const dispatch = device.createBuffer({ size: 16, usage: globals.GPUBufferUsage.UNIFORM | COPY_DST });
      device.queue.writeBuffer(dispatch, 0, Uint32Array.of(0, 1, captures.length, 0));
      bindings.push({ binding: 5, resource: { buffer: dispatch } });
    }
    pass.setBindGroup(0, device.createBindGroup({ layout: pipeline.getBindGroupLayout(0), entries: bindings }));
    pass.dispatchWorkgroups(Math.ceil(captures.length / workgroupSize));
    pass.end();
    if (searches) {
      const search = await device.createComputePipelineAsync({ layout: "auto", compute: { module, entryPoint: "mlaa_find_pair_runs" } });
      const searchPass = encoder.beginComputePass();
      searchPass.setPipeline(search);
      searchPass.setBindGroup(0, device.createBindGroup({ layout: search.getBindGroupLayout(0), entries: [
        { binding: 0, resource: { buffer: state } }, { binding: 1, resource: { buffer: job } },
        { binding: 5, resource: { buffer: trace } }, { binding: 6, resource: { buffer: searches } },
      ] }));
      searchPass.dispatchWorkgroups(searchStride / 32, captures.length);
      searchPass.end();
    }
    encoder.copyBufferToBuffer(pairs, 0, readback, 0, pairsBytes);
    encoder.copyBufferToBuffer(strips, 0, readback, pairsBytes, stripsBytes);
    if (trace) encoder.copyBufferToBuffer(trace, 0, readback, pairsBytes + stripsBytes, traceBytes);
    if (searches) encoder.copyBufferToBuffer(searches, 0, readback, pairsBytes + stripsBytes + traceBytes, searchBytes);
    if (matches) encoder.copyBufferToBuffer(matches, 0, readback, pairsBytes + stripsBytes + traceBytes + searchBytes, matchBytes);
    device.queue.submit([encoder.finish()]);
    await readback.mapAsync(globals.GPUMapMode.READ);
    const actual = new Uint32Array(readback.getMappedRange());
    const scanLoops = new Set();
    for (const [index, descriptors] of expected.entries()) {
      if (descriptors) {
        assert.equal(actual[pairsBytes / 4 + index * 4 + 1], descriptors.length / 4, `strip ${index} count`);
        const start = index * capacity * 4;
        assert.deepEqual(actual.subarray(start, start + descriptors.length), descriptors, `strip ${index} descriptors`);
      }
      if (trace) {
        const offset = (pairsBytes + stripsBytes) / 4 + index * 28;
        const scan = actual.subarray(offset, offset + 28);
        if (scan[3]) {
          scanLoops.add(scan[3]);
          t.diagnostic(`Pair scan ${index}, loop 0x${scan[3].toString(16)}, ${scan[22]} steps, ${scan[23]} advances, ${scan[25]} mismatches`);
          assert.equal(scan[24], 1, `strip ${index} candidate ABI, masks ${Array.from(scan.subarray(4, 20), value => value.toString(16)).join(" ")}`);
          assert.equal(scan[25], 0, `strip ${index} scalar cursor after each step`);
          assert.equal(scan[22], scan[2], `strip ${index} loop consumes its entry budget`);
          assert.ok(scan[2] <= searchStride, `strip ${index} search covers the loop budget`);
          const candidates = (pairsBytes + stripsBytes + traceBytes) / 4 + index * searchStride * 2;
          const guestMatches = (pairsBytes + stripsBytes + traceBytes + searchBytes) / 4 + index * searchStride;
          let remaining = scan[2];
          let advances = 0;
          let nextDistance = scan[0];
          while (remaining) {
            const start = actual[candidates + advances * 2];
            const steps = actual[candidates + advances * 2 + 1];
            if (steps === 0 || steps > remaining) {
              nextDistance = start + remaining * 4;
              break;
            }
            assert.equal(start + (steps - 1) * 4, actual[guestMatches + advances], `strip ${index} match ${advances} position`);
            remaining -= steps;
            advances++;
            nextDistance = captures[index].image.readUInt16BE((jobs[index * 12 + 4] + scan[1] +
              advances * 16 + (jobs[index * 12 + 8] ? 8 : 0)) & 0x3ffff);
          }
          assert.equal(advances, scan[23], `strip ${index} parallel search match count`);
          assert.equal(nextDistance, scan[20], `strip ${index} parallel search final distance cursor`);
        } else t.diagnostic(`Pair scan ${index} used a path without an inner loop`);
      }
    }
    if (traceScan) assert.ok(scanLoops.has(0x8ea8), "limited counts exercise the short scan loop");
  } finally {
    device.destroy();
  }
});
test("one GPU framebuffer import feeds a batch of offline SPU edge classifiers", { skip: !edgeLeafCapture || !batchEdgeCapture },
  t => compareSpuBatch(t, 0x6f00, [edgeLeafCapture, batchEdgeCapture]));
test("one offline SPU dispatch scans a batch of captured edge runs", { skip: !runLeafCapture },
  t => compareSpuBatch(t, 0x7820, [runLeafCapture, runLeafCapture]));
test("one offline SPU dispatch shapes a batch of captured candidate lists", { skip: !candidateLeafCapture },
  t => compareSpuBatch(t, 0x7c00, [candidateLeafCapture, candidateLeafCapture]));

async function compareSpuBatch(t, pc, paths) {
  const captures = await Promise.all(paths.map(async path => ({
    image: await readFile(path), registers: await readFile(`${path}.gpr`),
  })));
  const registerWords = 128 * 4;
  const lsBytes = 256 * 1024;
  const stride = SPU_LEAF_STATE_BYTES / 4;
  const stripCount = Number(process.env.RPCS3_TEST_MLAA_BATCH_STRIPS ?? captures.length);
  assert.ok(Number.isSafeInteger(stripCount) && stripCount >= captures.length);
  const stateCount = stripCount + Number(pc === 0x8610);
  const input = new Uint32Array(stride * stateCount);
  for (const [index, { image, registers }] of captures.entries()) {
    const base = index * stride;
    for (let i = 0; i < registerWords; i++) input[base + i] = registers.readUInt32LE((i ^ 3) * 4);
    for (let i = 0; i < lsBytes / 4; i++) input[base + registerWords + i] = image.readUInt32BE(i * 4);
  }
  for (let i = captures.length; i < stateCount; i++) {
    const previous = i % captures.length * stride;
    input.copyWithin(i * stride, previous, previous + stride);
  }
  const code = input.subarray(registerWords, registerWords + lsBytes / 4);
  const bundlePath = process.env.RPCS3_TEST_MLAA_FRAMEBUFFER_BUNDLE;
  const bundle = bundlePath && parseMlaaFramebufferKernels(JSON.parse(await readFile(bundlePath, "utf8")));
  const stageName = { 0x6f00: "edges", 0x7820: "runs", 0x7c00: "shape", 0x8610: "pair" }[pc];
  const leaf = bundle?.kernels[stageName] ?? compileSpuLeafToWgsl(pc, code, { batched: true, skipCompleted: pc === 0x8610 });
  const gpu = create(["backend=vulkan"]);
  const adapter = await gpu.requestAdapter();
  assert.ok(adapter);
  const device = await adapter.requestDevice();
  try {
    const { STORAGE, COPY_SRC, COPY_DST, MAP_READ } = globals.GPUBufferUsage;
    assert.ok(input.byteLength <= device.limits.maxStorageBufferBindingSize);
    const state = device.createBuffer({ size: input.byteLength, usage: STORAGE | COPY_SRC | COPY_DST });
    const sample = Array.from(new Set([0, 1, stripCount - 2, stripCount - 1, stateCount - 1]));
    const readback = device.createBuffer({ size: sample.length * SPU_LEAF_STATE_BYTES, usage: COPY_DST | MAP_READ });
    const encode = await createMlaaSpuLeafPass(device, leaf);
    const encoder = device.createCommandEncoder();
    if (pc === 0x6f00) await encodeCapturedEdgeIngress(device, encoder, state, input, captures);
    if (pc === 0x7820) {
      const records = new Uint32Array(stripCount * 16);
      for (let index = 0; index < stripCount; index++) {
        const context = input.subarray(index * stride, (index + 1) * stride);
        records.set(runArguments(context), index * 16);
        context.fill(0, 3 * 4, 17 * 4);
      }
      const prepareRuns = await createMlaaSpuRunInputPass(device);
      prepareRuns(encoder, { state, input: uploadSpuArguments(device, records) });
    }
    if (pc === 0x7c00) {
      const records = new Uint32Array(stripCount * 20);
      for (let index = 0; index < stripCount; index++) {
        const context = input.subarray(index * stride, (index + 1) * stride);
        const ends = context.slice(17 * 4, 18 * 4);
        records.set(shapeArguments(captures[index % captures.length].registers), index * 20);
        context.fill(0, 3 * 4, 18 * 4);
        context.set(ends, 3 * 4);
      }
      const prepareShapes = await createMlaaSpuShapeInputPass(device);
      prepareShapes(encoder, { state, input: uploadSpuArguments(device, records) });
    }
    if (pc === 0x8610) {
      const records = new Uint32Array(stateCount * 12);
      for (let index = 0; index < stateCount; index++) {
        const context = input.subarray(index * stride, (index + 1) * stride);
        const args = pairingArguments(context);
        if (index === stripCount) context[512 + args[6] / 4] &= 0xff000000;
        records.set(args, index * 12);
        context.fill(0, 3 * 4, 12 * 4);
      }
      const preparePairs = await createMlaaSpuPairingInputPass(device);
      preparePairs(encoder, { state, input: uploadSpuArguments(device, records) });
    }
    device.queue.writeBuffer(state, 0, input);
    encode(encoder, state);
    let exported;
    const pairCapacity = pc === 0x8610 ? Math.max(1, ...captures.map(({ registers }) =>
      (registers.readUInt32LE(2048 + 60) - registers.readUInt32LE(8 * 16 + 12)) / 16)) : 0;
    if (pc === 0x8610) {
      const pairInputs = Uint32Array.from({ length: stateCount * 4 }, (_, index) => {
        const { registers } = captures[Math.floor(index / 4) % captures.length];
        return [registers.readUInt32LE(8 * 16 + 12), registers.readUInt32LE(11 * 16 + 12) / 4, 0, 1][index % 4];
      });
      const pairs = device.createBuffer({ size: stateCount * pairCapacity * 16, usage: STORAGE | COPY_SRC });
      const strip = device.createBuffer({ size: stateCount * 16, usage: STORAGE | COPY_SRC });
      exported = { pairs, strip, readback: device.createBuffer({ size: pairs.size + strip.size, usage: COPY_DST | MAP_READ }) };
      const exportPairs = await createMlaaSpuPairExportPass(device);
      exportPairs(encoder, { state, pairs, strip, input: uploadSpuArguments(device, pairInputs) });
    }
    await device.queue.onSubmittedWorkDone();
    const started = performance.now();
    device.queue.submit([encoder.finish()]);
    await device.queue.onSubmittedWorkDone();
    const stage = { 0x6f00: "framebuffer import and classification", 0x7820: "run argument setup and scanning", 0x7c00: "candidate shaping", 0x8610: "edge pairing and pair export" }[pc];
    t.diagnostic(`${stripCount} strips took ${(performance.now() - started).toFixed(2)} ms for ${stage}`);
    const copy = device.createCommandEncoder();
    for (const [slot, index] of sample.entries()) {
      copy.copyBufferToBuffer(state, index * SPU_LEAF_STATE_BYTES, readback, slot * SPU_LEAF_STATE_BYTES, SPU_LEAF_STATE_BYTES);
    }
    if (exported) {
      copy.copyBufferToBuffer(exported.strip, 0, exported.readback, 0, exported.strip.size);
      copy.copyBufferToBuffer(exported.pairs, 0, exported.readback, exported.strip.size, exported.pairs.size);
    }
    device.queue.submit([copy.finish()]);
    await readback.mapAsync(globals.GPUMapMode.READ);
    const result = new Uint32Array(readback.getMappedRange());
    for (const [slot, index] of sample.entries()) {
      const { image, registers } = captures[index % captures.length];
      const state = result.subarray(slot * stride, (slot + 1) * stride);
      assert.deepEqual([...state.subarray(stride - 4, stride - 2)], [registers.readUInt32LE(12) & 0x3fffc, 0]);
      if (pc === 0x7820) assert.deepEqual([...state.subarray(12, 16)],
        Array.from({ length: 4 }, (_, lane) => registers.readUInt32LE(2048 + 60 - lane * 4)));
      const localStore = state.subarray(registerWords, stride - 4);
      if (index === stripCount) {
        assert.equal(state[12], registers.readUInt32LE(8 * 16 + 12));
        assert.equal(state[stride - 1], 0, "empty strip executed no pairing instructions");
        assert.deepEqual(localStore, input.subarray(index * stride + registerWords, (index + 1) * stride - 4));
        continue;
      }
      if (pc === 0x8610) assert.equal(state[12], registers.readUInt32LE(2048 + 60));
      const mismatch = localStore.findIndex((word, wordIndex) => word !== image.readUInt32BE(lsBytes + wordIndex * 4));
      assert.equal(mismatch, -1, `local store of strip ${index}`);
    }
    readback.unmap();
    if (exported) {
      await exported.readback.mapAsync(globals.GPUMapMode.READ);
      const words = new Uint32Array(exported.readback.getMappedRange());
      for (const index of sample) {
        const { image, registers } = captures[index % captures.length];
        const start = registers.readUInt32LE(8 * 16 + 12);
        const count = index === stripCount ? 0 : (registers.readUInt32LE(2048 + 60) - start) / 16;
        assert.deepEqual([...words.subarray(index * 4, index * 4 + 4)], [registers.readUInt32LE(11 * 16 + 12) / 4, count, 0, 1]);
        const offset = stateCount * 4 + index * pairCapacity * 4;
        const expected = Uint32Array.from({ length: count * 4 }, (_, word) => image.readUInt32BE(lsBytes + start + word * 4));
        assert.deepEqual(words.subarray(offset, offset + count * 4), expected);
      }
      exported.readback.unmap();
    }
  } finally {
    device.destroy();
  }
}

async function encodeCapturedEdgeIngress(device, encoder, state, stateWords, captures, { classifyOnImport = false, framebuffer } = {}) {
  const stride = SPU_LEAF_STATE_BYTES / 4;
  const stateCount = state.size / SPU_LEAF_STATE_BYTES;
  const width = stateWords[8 * 4];
  const size = { width: stateCount * 5, height: width };
  const texture = device.createTexture({ size, format: "bgra8unorm", usage: globals.GPUTextureUsage.COPY_DST | globals.GPUTextureUsage.COPY_SRC });
  const pixels = new Uint32Array(size.width * size.height);
  const inputs = new Uint32Array(stateCount * 12);
  for (let i = 0; i < stateCount; i++) {
    const { image } = captures[i % captures.length];
    const context = stateWords.subarray(i * stride, (i + 1) * stride);
    assert.equal(context[8 * 4], width);
    const starts = Array.from({ length: 5 }, (_, row) => context[(3 + row) * 4]);
    inputs.set([width, i * 5, 1, size.width, ...starts, context[0] & 0x3fffc, 0, 0], i * 12);
    for (const [row, start] of starts.entries()) {
      for (let x = 0; x < width; x++) {
        pixels[x * size.width + i * 5 + row] = framebuffer
          ? framebuffer.readUInt32LE((x * 1280 + i * 5 + row) * 4) : image.readUInt32BE(start + x * 4);
      }
      context.fill(0, 512 + start / 4, 512 + start / 4 + width);
    }
    context.fill(0, 3 * 4, 9 * 4);
  }
  device.queue.writeTexture({ texture }, pixels, { bytesPerRow: size.width * 4 }, size);
  const bufferUsage = globals.GPUBufferUsage;
  const transfer = await createMlaaSurfaceTransfer(device, { ...size, bufferUsage });
  const strips = device.createBuffer({ size: inputs.byteLength, usage: bufferUsage.STORAGE | bufferUsage.COPY_DST });
  device.queue.writeBuffer(strips, 0, inputs);
  transfer.read(encoder, { texture });
  const prepare = await createMlaaSpuStripInputPass(device, { classifyOnImport,
    ...(framebuffer ? { edgeThreshold: 10, edgeThresholdScale: 89 } : {}) });
  prepare(encoder, { width, pixels: transfer.pixels, state, strips });
}

async function compareSpuLeaf(capturePath, pc, { classifyOnImport = false, framebufferPath } = {}) {
  const snapshots = await readFile(capturePath);
  const registers = await readFile(`${capturePath}.gpr`);
  const lsSize = 0x40000;
  const registerWords = 128 * 4;
  const stateWords = new Uint32Array(registerWords + lsSize / 4 + 4);
  for (let i = 0; i < registerWords; i++) stateWords[i] = registers.readUInt32LE((i ^ 3) * 4);
  const words = stateWords.subarray(registerWords, registerWords + lsSize / 4);
  for (let i = 0; i < words.length; i++) words[i] = snapshots.readUInt32BE(i * 4);
  const stopPc = pc === 0x8610 ? process.env.RPCS3_TEST_MLAA_PAIR_STOP_PC : undefined;
  if (stopPc !== undefined) {
    const address = Number(stopPc);
    assert.ok(Number.isInteger(address) && address >= pc && address < lsSize && address % 4 === 0);
    words[address / 4] = 0x35000000; // bi r0
  }
  let { wgsl, entryFnName } = compileSpuLeafToWgsl(pc, words, { skipCompleted: pc === 0x8610 });
  const watchStore = pc === 0x8610 ? process.env.RPCS3_TEST_MLAA_PAIR_WATCH_STORE : undefined;
  const watchRegisters = process.env.RPCS3_TEST_MLAA_PAIR_WATCH_REGISTERS?.split(",").map(Number) ?? [];
  if (watchStore !== undefined) {
    const address = Number(watchStore);
    assert.ok(Number.isInteger(address) && address >= 0 && address < lsSize && address % 16 === 0);
    wgsl = wgsl.replace("fn spu_stqd(lsa: u32, val: vec4<u32>) {", `$&
  if ((lsa & 0x3fff0u) == ${address}u) { ctx.hle_calls = ctx.pc; }`);
  }
  const probe = pc === 0x6cb8 && process.env.RPCS3_TEST_MLAA_SECONDARY_LEAF_PROBE?.split(":").map(Number);
  if (probe) {
    const [address, value, output, count = 1] = probe;
    assert.ok([address, output].every(word => Number.isInteger(word) && word >= 0 && word < lsSize && word % 4 === 0));
    assert.ok(Number.isInteger(value) && value >= 0 && value <= 0xffffffff);
    assert.ok(Number.isInteger(count) && count > 0 && address + count * 4 <= lsSize);
    words.fill(value, address / 4, address / 4 + count);
  }
  const gpu = create(["backend=vulkan"]);
  const adapter = await gpu.requestAdapter();
  assert.ok(adapter);
  const device = await adapter.requestDevice();
  try {
    const { STORAGE, UNIFORM, COPY_DST, COPY_SRC, MAP_READ } = globals.GPUBufferUsage;
    const state = device.createBuffer({ size: stateWords.byteLength, usage: STORAGE | COPY_DST | COPY_SRC });
    const result = device.createBuffer({ size: stateWords.byteLength, usage: COPY_DST | MAP_READ });
    const encoder = device.createCommandEncoder();
    if (pc === 0x6f00) {
      const framebuffer = framebufferPath && await readFile(framebufferPath);
      await encodeCapturedEdgeIngress(device, encoder, state, stateWords, [{ image: snapshots }], { classifyOnImport, framebuffer });
    }
    if (pc === 0x7c00) {
      const args = uploadSpuArguments(device, shapeArguments(registers));
      const ends = stateWords.slice(17 * 4, 18 * 4);
      stateWords.fill(0, 3 * 4, 18 * 4);
      stateWords.set(ends, 3 * 4);
      const prepareShape = await createMlaaSpuShapeInputPass(device);
      prepareShape(encoder, { state, input: args });
    }
    if (pc === 0x8610 && process.env.RPCS3_TEST_MLAA_PAIR_RAW_REGISTERS !== "1") {
      const preparePairing = await createMlaaSpuPairingInputPass(device);
      preparePairing(encoder, { state, input: uploadSpuArguments(device, pairingArguments(stateWords)) });
      stateWords.fill(0, 3 * 4, 11 * 4);
    }
    device.queue.writeBuffer(state, 0, stateWords);
    if (!classifyOnImport) {
      const encodeLeaf = await createMlaaSpuLeafPass(device, { wgsl, entryFnName });
      encodeLeaf(encoder, state);
    }
    let pairResult;
    let pairStart;
    const pairWidth = registers.readUInt32LE(11 * 16 + 12) / 4;
    let pairCount;
    let spanResult;
    let blendResult;
    let spanOracle;
    if (pc === 0x8610) {
      pairStart = registers.readUInt32LE(8 * 16 + 12);
      pairCount = (registers.readUInt32LE(2048 + 60) - pairStart) / 16;
      assert.ok(pairCount > 0);
      const pairs = device.createBuffer({ size: pairCount * 16, usage: STORAGE | COPY_SRC });
      const strip = device.createBuffer({ size: 16, usage: STORAGE | UNIFORM | COPY_SRC });
      const input = device.createBuffer({ size: 16, usage: STORAGE | COPY_DST });
      pairResult = device.createBuffer({ size: 16 + pairs.size, usage: COPY_DST | MAP_READ });
      device.queue.writeBuffer(input, 0, Uint32Array.of(pairStart, pairWidth, 0, 1));
      const exportPairs = await createMlaaSpuPairExportPass(device);
      exportPairs(encoder, { state, pairs, strip, input });
      if (linkedCompactionCapture) {
        spanOracle = { ...await readSpanOracle(linkedCompactionCapture), width: pairWidth };
        assert.equal(pairCount, spanOracle.pairWords.length / 4);
        const compact = await createMlaaSpanCompactionPass(device);
        const spans = encodeSpanVerification(device, encoder, compact, pairs, strip, spanOracle.capacity);
        spanResult = spans.readback;
        blendResult = await encodeLinkedBlendVerification(device, encoder, spans, spanOracle);
      }
      encoder.copyBufferToBuffer(strip, 0, pairResult, 0, 16);
      encoder.copyBufferToBuffer(pairs, 0, pairResult, 16, pairs.size);
    }
    encoder.copyBufferToBuffer(state, 0, result, 0, stateWords.byteLength);
    const runs = pc === 0x6f00 && linkedRunCapture && !classifyOnImport
      ? await encodeLinkedRunVerification(device, encoder, state, snapshots, registers, linkedRunCapture)
      : undefined;
    device.queue.submit([encoder.finish()]);
    await result.mapAsync(globals.GPUMapMode.READ);
    const actual = new Uint32Array(result.getMappedRange());
    if (watchStore !== undefined) {
      assert.equal(actual.at(-3), 0, "leaf completion status");
      assert.ok(actual.at(-2) > 1, "the lifted leaf must write the watched address");
      console.log(`Last pair store at ${watchStore}, block fallthrough 0x${actual.at(-2).toString(16)}`);
      assert.ok(watchRegisters.length <= 8 && watchRegisters.every(reg => Number.isInteger(reg) && reg >= 0 && reg < 128));
      for (const reg of watchRegisters) {
        const words = [...actual.subarray(reg * 4, reg * 4 + 4)].map(word => word.toString(16).padStart(8, "0"));
        console.log(`Pair store r${reg} ${words.join(" ")}`);
      }
      return;
    }
    assert.equal(actual.at(-4), stateWords[0] & 0x3fffc, "leaf return PC");
    assert.equal(actual.at(-3), 0, "leaf completion status");
    if (stopPc !== undefined) {
      for (const reg of (watchRegisters.length ? watchRegisters : [26])) {
        assert.ok(Number.isInteger(reg) && reg >= 0 && reg < 128);
        const words = [...actual.subarray(reg * 4, reg * 4 + 4)].map(word => word.toString(16).padStart(8, "0"));
        console.log(`WGSL r${reg} ${words.join(" ")}`);
      }
      return;
    }
    const returnRegister = Array.from({ length: 4 }, (_, lane) => registers.readUInt32LE(2048 + 60 - lane * 4));
    if (pc === 0x8610) assert.equal(actual[12], returnRegister[0], "pairing output end pointer");
    else if (pc !== 0x6f00 && pc !== 0x7c00) assert.deepEqual([...actual.subarray(12, 16)], returnRegister, "return register");
    const localStore = actual.subarray(registerWords, registerWords + lsSize / 4);
    if (probe) {
      const [address, value, output, count = 1] = probe;
      const hex = word => word.toString(16).padStart(8, "0");
      console.log(`Secondary blend probe ${count} word(s) at 0x${hex(address)} ← 0x${hex(value)}, output 0x${hex(output)} captured ${hex(snapshots.readUInt32BE(lsSize + output))}, lifted ${hex(localStore[output / 4])}`);
      return;
    }
    const mismatch = localStore.findIndex((word, index) => word !== snapshots.readUInt32BE(lsSize + index * 4));
    assert.equal(mismatch, -1, mismatch < 0 ? undefined :
      `local-store word at 0x${(mismatch * 4).toString(16)}: GPU ${localStore[mismatch].toString(16)}, SPU ${snapshots.readUInt32BE(lsSize + mismatch * 4).toString(16)}`);
    result.unmap();
    if (pairResult) {
      await pairResult.mapAsync(globals.GPUMapMode.READ);
      const exported = new Uint32Array(pairResult.getMappedRange());
      assert.deepEqual([...exported.subarray(0, 4)], [pairWidth, pairCount, 0, 1]);
      const expectedPairs = Uint32Array.from({ length: pairCount * 4 },
        (_, index) => snapshots.readUInt32BE(lsSize + pairStart + index * 4));
      assert.deepEqual(exported.subarray(4), expectedPairs);
      if (spanOracle) assert.deepEqual(expectedPairs, spanOracle.pairWords);
      pairResult.unmap();
    }
    if (spanResult) await compareSpanResult(spanResult, spanOracle);
    for (const stage of runs ?? []) await compareLinkedStage(stage);
    if (blendResult) {
      const { readback, input, returnPc, pitchWords, rows } = blendResult;
      await readback.mapAsync(globals.GPUMapMode.READ);
      const bytes = readback.getMappedRange();
      const pixelCount = input.length;
      const surfaceWords = pitchWords * pixelCount / rows;
      const actualSurface = new Uint32Array(bytes, 0, surfaceWords);
      const referencePixels = new Uint32Array(bytes, surfaceWords * 4, pixelCount);
      const completion = new Uint32Array(bytes, surfaceWords * 4 + input.byteLength, 2);
      const actualPixels = Uint32Array.from(input, (_, index) => actualSurface[Math.floor(index / rows) * pitchWords + index % rows]);
      assert.deepEqual([...completion], [returnPc, 0], "reference blend completed");
      assert.ok(actualPixels.some((pixel, index) => pixel !== input[index]), "linked blend changed pixels");
      const width = pixelCount / rows;
      const mismatchPixel = actualPixels.findIndex((pixel, index) => pixel !== referencePixels[(index % rows) * width + Math.floor(index / rows)]);
      assert.equal(mismatchPixel, -1, "linked MLAA pixel mismatch index");
      readback.unmap();
    }
  } finally {
    device.destroy();
  }
}

function pairingArguments(context) {
  const rows = Array.from({ length: 4 }, (_, row) => context[(3 + row) * 4]);
  const output = context[8 * 4];
  const countTable = output - 32;
  const start = 512 + countTable / 4;
  const counts = context.subarray(10 * 4, 11 * 4);
  const slot = [...context.subarray(start, start + 8)].findIndex((word, index) =>
    word === counts[0] && counts.every((value, lane) => value === context[start + (index & ~3) + ((index + lane) & 3)]));
  assert.ok(slot >= 0, "pairing count vector is in the preceding count table");
  return Uint32Array.of(...rows, context[7 * 4], output, countTable + slot * 4,
    context[0] & 0x3fffc, context[9 * 4], context[11 * 4] / 4, 0, 0);
}

function uploadSpuArguments(device, words) {
  const { STORAGE, COPY_DST } = globals.GPUBufferUsage;
  const input = device.createBuffer({ size: words.byteLength, usage: STORAGE | COPY_DST });
  device.queue.writeBuffer(input, 0, words);
  return input;
}

function runArguments(context) {
  const args = Array.from({ length: 14 }, (_, index) => context[(3 + index) * 4]);
  return Uint32Array.of(...args, context[0] & 0x3fffc, 0);
}

function shapeArguments(registers) {
  const reg = (index, lane = 0) => registers.readUInt32LE(index * 16 + 12 - lane * 4);
  const argumentsByRegister = [3, 4, 5, 6, 8, 9, 10, 11, 12, 13, 14, 15].map(index => reg(index));
  const neighbor = Array.from({ length: 4 }, (_, lane) => reg(7, lane));
  return Uint32Array.of(...argumentsByRegister, ...neighbor, reg(16), reg(0) & 0x3fffc, 0, 0);
}

async function compareLinkedStage({ readback, returnPc, stage }) {
  await readback.mapAsync(globals.GPUMapMode.READ);
  const words = new Uint32Array(readback.getMappedRange());
  const half = words.length / 2;
  assert.deepEqual([...words.subarray(half - 4, half - 2)], [returnPc, 0], `${stage} completion`);
  assert.deepEqual([...words.subarray(half * 2 - 4, half * 2 - 2)], [returnPc, 0], `${stage} reference completion`);
  const mismatch = words.subarray(512, half - 4).findIndex((word, index) => word !== words[half + 512 + index]);
  assert.equal(mismatch, -1, `${stage} local-store mismatch index`);
  readback.unmap();
}

async function encodeLinkedRunVerification(device, encoder, state, edges, edgeRegisters, runCapture) {
  const capturedRegisters = await readFile(`${runCapture}.gpr`);
  const registerWords = 128 * 4;
  const lsSize = 0x40000;
  const expected = new Uint32Array(registerWords + lsSize / 4 + 4);
  for (let i = 0; i < registerWords; i++) expected[i] = capturedRegisters.readUInt32LE((i ^ 3) * 4);
  expected[0] = 0x4050;
  for (let row = 0; row < 4; row++) {
    expected[(3 + row) * 4] = edgeRegisters.readUInt32LE((3 + row) * 16 + 12);
  }
  const image = expected.subarray(registerWords, registerWords + lsSize / 4);
  for (let i = 0; i < image.length; i++) image[i] = edges.readUInt32BE(lsSize + i * 4);
  const { STORAGE, COPY_SRC, COPY_DST, MAP_READ } = globals.GPUBufferUsage;
  const reference = device.createBuffer({ size: expected.byteLength, usage: STORAGE | COPY_SRC | COPY_DST });
  device.queue.writeBuffer(reference, 0, expected);
  const encodeRuns = await createMlaaSpuLeafPass(device, compileSpuLeafToWgsl(0x7820, image));
  const prepareRuns = await createMlaaSpuRunInputPass(device);
  prepareRuns(encoder, { state, input: uploadSpuArguments(device, runArguments(expected)) });
  encodeRuns(encoder, state);
  encodeRuns(encoder, reference);
  const copyResult = (stage, returnPc) => {
    const readback = device.createBuffer({ size: expected.byteLength * 2, usage: COPY_DST | MAP_READ });
    encoder.copyBufferToBuffer(state, 0, readback, 0, expected.byteLength);
    encoder.copyBufferToBuffer(reference, 0, readback, expected.byteLength, expected.byteLength);
    return { stage, readback, returnPc };
  };
  const stages = [copyResult("edge to run scan", 0x4050)];
  if (linkedShapeCapture) {
    const shapeRegisters = await readFile(`${linkedShapeCapture}.gpr`);
    const input = uploadSpuArguments(device, shapeArguments(shapeRegisters));
    const prepare = await createMlaaSpuShapeInputPass(device);
    const encodeShape = await createMlaaSpuLeafPass(device, compileSpuLeafToWgsl(0x7c00, image));
    for (const shapeState of [state, reference]) {
      prepare(encoder, { state: shapeState, input });
      encodeShape(encoder, shapeState);
    }
    stages.push(copyResult("run scan to candidate shaping", shapeRegisters.readUInt32LE(12) & 0x3fffc));
    if (pairingCapture) {
      const pairRegisters = await readFile(`${pairingCapture}.gpr`);
      const selectedList = 2;
      const list = shapeRegisters.readUInt32LE((8 + selectedList) * 16 + 12);
      const countAddress = shapeRegisters.readUInt32LE((12 + selectedList) * 16 + 12);
      const output = pairRegisters.readUInt32LE(8 * 16 + 12);
      const orientation = pairRegisters.readUInt32LE(9 * 16 + 12);
      const width = pairRegisters.readUInt32LE(11 * 16 + 12) / 4;
      const returnPc = pairRegisters.readUInt32LE(12) & 0x3fffc;
      const rows = Array.from(expected.subarray(12, 28).filter((_, lane) => (lane & 3) === 0));
      const encodePairing = await createMlaaSpuLeafPass(device, compileSpuLeafToWgsl(0x8610, image, { skipCompleted: true }));
      const preparePairing = await createMlaaSpuPairingInputPass(device);
      const pairingInput = uploadSpuArguments(device, Uint32Array.of(...rows, list, output, countAddress, returnPc, orientation, width, 0, 0));
      for (const pairingState of [state, reference]) {
        preparePairing(encoder, { state: pairingState, input: pairingInput });
        encodePairing(encoder, pairingState);
      }
      stages.push(copyResult("candidate shaping to edge pairing", returnPc));
    }
  }
  return stages;
}

const shapeCaptures = process.env.RPCS3_TEST_MLAA_SHAPES_CAPTURE?.split(",") ?? [];
test("WebGPU compacts the SPU span lists in blend order", { skip: !shapeCaptures.length }, async t => {
  for (const shapeCapture of shapeCaptures) {
    await t.test(shapeCapture, subtest => compareCompactedSpans(subtest, shapeCapture));
  }
});

async function readSpanOracle(shapeCapture) {
  const snapshots = await readFile(shapeCapture);
  const registers = await readFile(`${shapeCapture}.gpr`);
  const register = i => registers.readUInt32LE(i * 16 + 12);
  const base = register(3);
  const count = register(4);
  const rowAddresses = [register(5), register(6)];
  const descriptorSlots = register(7);
  assert.ok(count > 0 && count <= descriptorSlots / 2 && base + descriptorSlots * 32 <= 0x40000,
    "expected an SPU span compaction capture with descriptor storage in local store");
  const lastSpan = 0x40000 + base + (descriptorSlots - 1) * 32;
  const expectedCounts = [registers.readUInt32LE(2048 + 60), registers.readUInt32LE(2048 + 56)];
  const pairWords = Uint32Array.from({ length: count * 4 }, (_, i) => snapshots.readUInt32BE(base + i * 4));
  const capacity = count * 2 * 24;
  return { snapshots, descriptorSlots, rowAddresses, lastSpan, expectedCounts, pairWords, capacity };
}

function encodeSpanVerification(device, encoder, encode, pairs, strip, capacity) {
  const { STORAGE, UNIFORM, COPY_DST, COPY_SRC, MAP_READ } = globals.GPUBufferUsage;
  const primary = device.createBuffer({ size: capacity, usage: STORAGE | COPY_SRC });
  const secondary = device.createBuffer({ size: capacity, usage: STORAGE | COPY_SRC });
  const primaryParams = device.createBuffer({ size: 8, usage: STORAGE | UNIFORM | COPY_SRC });
  const secondaryParams = device.createBuffer({ size: 8, usage: STORAGE | UNIFORM | COPY_SRC });
  const readback = device.createBuffer({ size: 16 + 2 * capacity, usage: COPY_DST | MAP_READ });
  encode(encoder, { pairs, primary, secondary, primaryParams, secondaryParams, strip });
  encoder.copyBufferToBuffer(primaryParams, 0, readback, 0, 8);
  encoder.copyBufferToBuffer(secondaryParams, 0, readback, 8, 8);
  encoder.copyBufferToBuffer(primary, 0, readback, 16, capacity);
  encoder.copyBufferToBuffer(secondary, 0, readback, 16 + capacity, capacity);
  return { readback, primary, primaryParams };
}

async function encodeLinkedBlendVerification(device, encoder, spans, oracle) {
  const { snapshots, width, rowAddresses, lastSpan, expectedCounts } = oracle;
  assert.ok(expectedCounts[0] > 0);
  assert.equal(expectedCounts[1], 0, "linked capture uses the primary blend");
  const lsSize = 0x40000;
  const registerWords = 128 * 4;
  const returnPc = 0x4708;
  const referenceWords = new Uint32Array(registerWords + lsSize / 4 + 4);
  const image = referenceWords.subarray(registerWords, registerWords + lsSize / 4);
  for (let i = 0; i < image.length; i++) image[i] = snapshots.readUInt32BE(lsSize + i * 4);
  referenceWords[0] = returnPc;
  referenceWords[12] = lastSpan - lsSize;
  referenceWords[16] = expectedCounts[0];
  referenceWords[20] = 0xb4c0; // Primary blend shuffle masks for the captured orientation.

  const { STORAGE, COPY_SRC, COPY_DST, MAP_READ } = globals.GPUBufferUsage;
  const reference = device.createBuffer({ size: referenceWords.byteLength, usage: STORAGE | COPY_SRC | COPY_DST });
  device.queue.writeBuffer(reference, 0, referenceWords);
  const encodeReference = await createMlaaSpuLeafPass(device, compileSpuLeafToWgsl(0x6a00, image));
  encodeReference(encoder, reference);

  const rows = rowAddresses.length;
  const size = { width: rows, height: width };
  const input = Uint32Array.from({ length: width * rows }, (_, index) =>
    snapshots.readUInt32BE(lsSize + rowAddresses[index % rows] + Math.floor(index / rows) * 4));
  const usage = globals.GPUTextureUsage.COPY_SRC | globals.GPUTextureUsage.COPY_DST;
  const texture = device.createTexture({ size, format: "bgra8unorm", usage });
  device.queue.writeTexture({ texture }, input, { bytesPerRow: rows * 4 }, size);
  const transfer = await createMlaaSurfaceTransfer(device, { ...size, bufferUsage: globals.GPUBufferUsage });
  transfer.read(encoder, { texture });
  const encodeBlend = await createMlaaBlendPass(device, { pixelRowStride: 1, pixelColumnStride: rows });
  encodeBlend(encoder, { width, pixels: transfer.pixels, spans: spans.primary, params: spans.primaryParams });
  transfer.write(encoder, { texture });
  const bytesPerRow = Math.ceil(rows * 4 / 256) * 256;
  const surfaceBytes = bytesPerRow * width;
  const readback = device.createBuffer({ size: surfaceBytes + input.byteLength + 8, usage: COPY_DST | MAP_READ });
  encoder.copyTextureToBuffer({ texture }, { buffer: readback, bytesPerRow }, size);
  for (const [index, row] of rowAddresses.entries()) {
    encoder.copyBufferToBuffer(reference, registerWords * 4 + row, readback, surfaceBytes + index * width * 4, width * 4);
  }
  encoder.copyBufferToBuffer(reference, registerWords * 4 + lsSize, readback, surfaceBytes + input.byteLength, 8);
  return { readback, input, returnPc, pitchWords: bytesPerRow / 4, rows };
}

async function compareSpanResult(readback, { snapshots, width, rowAddresses, lastSpan, expectedCounts, capacity }) {
  await readback.mapAsync(globals.GPUMapMode.READ);
  const words = new Uint32Array(readback.getMappedRange());
  assert.deepEqual([...words.subarray(0, 4)], [width, expectedCounts[0], width, expectedCounts[1]]);
  for (const [list, listCount] of expectedCounts.entries()) {
    for (let i = 0; i < listCount; i++) {
      const cursor = lastSpan + list * 16 - i * 32;
      const expected = [
        snapshots.readUInt16BE(cursor) / 4,
        snapshots.readUInt16BE(cursor + 2) / 4,
        snapshots.readUInt16BE(cursor + 4),
        snapshots.readUInt16BE(cursor + 6),
        rowAddresses.indexOf(snapshots.readUInt32BE(cursor + 8)),
        rowAddresses.indexOf(snapshots.readUInt32BE(cursor + 12)),
      ];
      const word = 4 + list * capacity / 4 + i * 6;
      assert.deepEqual([...words.subarray(word, word + 6)], expected, `list ${list}, span ${i}`);
    }
  }
  readback.unmap();
}

async function compareCompactedSpans(t, shapeCapture) {
  const oracle = await readSpanOracle(shapeCapture);
  const { pairWords, capacity, descriptorSlots, rowAddresses, expectedCounts, lastSpan, snapshots } = oracle;
  if (process.env.RPCS3_TEST_MLAA_VERIFY_COMPACTION_INPUT === "1") {
    assert.ok(pairingCapture, "compaction input verification requires RPCS3_TEST_MLAA_PAIRS_CAPTURE");
    const [pairedStore, pairedRegisters] = await Promise.all([
      readFile(pairingCapture), readFile(`${pairingCapture}.gpr`),
    ]);
    const first = pairedRegisters.readUInt32LE(8 * 16 + 12);
    const end = pairedRegisters.readUInt32LE(2048 + 3 * 16 + 12);
    assert.equal(end - first, pairWords.length * 4, "guest pairing produced the captured compaction input length");
    const expected = Uint32Array.from(pairWords, (_, index) => pairedStore.readUInt32BE(0x40000 + first + index * 4));
    assert.deepEqual(pairWords, expected, "guest pairing output equals guest compaction input");
    t.diagnostic(`Verified all ${pairWords.length / 4} input pairs against the captured guest pairing call`);
  }
  const traceColumn = process.env.RPCS3_TEST_MLAA_BLEND_TRACE_COLUMN;
  if (traceColumn !== undefined) {
    const column = Number(traceColumn);
    assert.ok(Number.isInteger(column) && column >= 0 && column < 1280);
    t.diagnostic(`Compaction returned primary/secondary counts ${expectedCounts.join("/")}`);
    t.diagnostic(`Primary blend starts at 0x${(lastSpan - 0x40000).toString(16)} with source rows ${rowAddresses.map(row => `0x${row.toString(16)}`).join("/")}`);
    for (const [list, count] of expectedCounts.entries()) {
      for (let index = 0; index < count; index++) {
        const descriptor = lastSpan + list * 16 - index * 32;
        const first = snapshots.readUInt16BE(descriptor) / 4;
        const end = snapshots.readUInt16BE(descriptor + 2) / 4;
        if (column >= first && column <= end) {
          const rows = [8, 12].map(offset => rowAddresses.indexOf(snapshots.readUInt32BE(descriptor + offset)));
          const weights = [4, 6].map(offset => snapshots.readUInt16BE(descriptor + offset));
          t.diagnostic(`Compacted span list ${list} index ${index} columns ${first}–${end} rows ${rows.join("/")} weights ${weights.join("/")}`);
        }
      }
    }
  }
  const gpu = create(["backend=vulkan"]);
  const adapter = await gpu.requestAdapter();
  assert.ok(adapter);
  const device = await adapter.requestDevice();
  try {
    const { STORAGE, COPY_DST } = globals.GPUBufferUsage;
    const pairs = device.createBuffer({ size: pairWords.byteLength, usage: STORAGE | COPY_DST });
    const strip = device.createBuffer({ size: 16, usage: STORAGE | COPY_DST });
    device.queue.writeBuffer(pairs, 0, pairWords);
    device.queue.writeBuffer(strip, 0, Uint32Array.of(descriptorSlots, pairWords.length / 4, 0, 1));
    const encode = await createMlaaSpanCompactionPass(device);
    const encoder = device.createCommandEncoder();
    const { readback } = encodeSpanVerification(device, encoder, encode, pairs, strip, capacity);
    device.queue.submit([encoder.finish()]);
    await compareSpanResult(readback, { ...oracle, width: descriptorSlots });
  } finally {
    device.destroy();
  }
}

test("batched compaction and blending preserve strip order on a shared row", async () => {
  const gpu = create(["backend=vulkan"]);
  const adapter = await gpu.requestAdapter();
  assert.ok(adapter);
  const device = await adapter.requestDevice();
  try {
    const width = 8;
    const input = new Uint32Array(width * 3);
    input.set(new Uint32Array(width).fill(0x6080a0ff), width);
    input.set(new Uint32Array(width).fill(0x90b0d0ff), width * 2);
    const pair = [65535, 0xffff001c, 0x40000000, 0x4000];
    const first = [width, 1, 0, 1];
    const second = [width, 1, 1, 2];
    const { STORAGE, COPY_DST, COPY_SRC, MAP_READ } = globals.GPUBufferUsage;
    const encode = await createMlaaSpanBlendBatch(device);
    async function render(groups, encodePass = encode, pairRecords = pair, seed = input, firstOwnerPairs) {
      const pixels = device.createBuffer({ size: input.byteLength, usage: STORAGE | COPY_SRC | COPY_DST });
      const readback = device.createBuffer({ size: input.byteLength, usage: COPY_DST | MAP_READ });
      device.queue.writeBuffer(pixels, 0, seed);
      const encoder = device.createCommandEncoder();
      for (const strips of groups) {
        const count = strips.length;
        const pairs = uploadSpuArguments(device, Uint32Array.from(strips.flatMap(() => pairRecords)));
        const strip = uploadSpuArguments(device, Uint32Array.from(strips.flat()));
        const spanCapacity = count * pairRecords.length / 4 * 48;
        const primary = device.createBuffer({ size: spanCapacity, usage: STORAGE | COPY_SRC });
        const secondary = device.createBuffer({ size: spanCapacity, usage: STORAGE | COPY_SRC });
        const primaryParams = device.createBuffer({ size: count * 8, usage: STORAGE | COPY_SRC });
        const secondaryParams = device.createBuffer({ size: count * 8, usage: STORAGE | COPY_SRC });
        const prepareFirstOwner = firstOwnerPairs && (() => {
          const records = Uint32Array.from(strips.flatMap(() => firstOwnerPairs));
          const source = device.createBuffer({ size: records.byteLength, usage: COPY_DST | COPY_SRC });
          device.queue.writeBuffer(source, 0, records);
          encoder.copyBufferToBuffer(source, 0, pairs, 0, records.byteLength);
        });
        encodePass(encoder, { width, pixels, pairs, primary, secondary, primaryParams, secondaryParams, strip }, prepareFirstOwner);
      }
      encoder.copyBufferToBuffer(pixels, 0, readback, 0, input.byteLength);
      device.queue.submit([encoder.finish()]);
      await readback.mapAsync(globals.GPUMapMode.READ);
      const output = new Uint32Array(readback.getMappedRange()).slice();
      readback.unmap();
      return output;
    }
    const sequential = await render([[first], [second]]);
    const reversed = await render([[second], [first]]);
    assert.notDeepEqual(sequential, reversed, "the shared row makes strip order observable");
    assert.deepEqual(await render([[first, second]]), sequential);
    const partitioned = await createMlaaSpanBlendBatch(device, { partitionBlend: true });
    assert.deepEqual(await render([[first, second]], partitioned), sequential);
    const split = await createMlaaSpanBlendBatch(device, { jobRows: 1 });
    const protectedHalo = await render([[first, second]], split);
    assert.notDeepEqual(sequential.subarray(0, width), input.subarray(0, width));
    assert.deepEqual(protectedHalo.subarray(0, width), input.subarray(0, width), "a previous job owns the halo row");
    assert.deepEqual(protectedHalo.subarray(width), sequential.subarray(width), "the halo is still used as a blend input");
    const secondaryPair = [0x00000004, 0xffffffff, 0x80008000, 0];
    const secondary = await render([[first, second]], encode, secondaryPair);
    assert.notDeepEqual(secondary.subarray(0, width), input.subarray(0, width));
    assert.deepEqual(await render([[first, second]], split, secondaryPair), secondary,
      "the secondary blend still writes the boundary row");
    const widePair = [0x0000001c, 0xffffffff, 0x80008000, 0];
    const changedSource = input.slice();
    changedSource.fill(0xffffffff, width + 4, width * 2);
    const wide = await render([[first]], encode, widePair);
    const changed = await render([[first]], encode, widePair, changedSource);
    assert.notEqual(wide[7], input[7]);
    assert.deepEqual(changed.subarray(0, width), wide.subarray(0, width), "the secondary span reuses the first source quad");
    assert.deepEqual(await render([[first]], partitioned, widePair, changedSource), changed);
    const partialPair = [0x0008001c, 0xffffffff, 0x80008000, 0];
    const partial = await render([[first]], encode, partialPair);
    const changedPartial = await render([[first]], encode, partialPair, changedSource);
    assert.deepEqual(await render([[first]], partitioned, partialPair, changedSource), changedPartial);
    assert.notEqual(changedPartial[5], partial[5], "a lane before the span start reads its current source pixel");
    assert.equal(changedPartial[7], partial[7], "an active first-quad lane reuses its source pixel");
    const reversedPair = [0xffff001c, 0x0010ffff, 0x00004000, 0x40000000];
    const overlappingPairs = [...reversedPair, 0x0000ffff, 0xffff001c, 0x40000000, 0x00004000];
    const realHalo = await render([[[width, 2, 1, 0]]], encode, overlappingPairs);
    const privateHalo = await render([[[width, 2, 1, 0xffffffff]]], encode, overlappingPairs);
    assert.notDeepEqual(realHalo.subarray(0, width), input.subarray(0, width));
    assert.deepEqual(privateHalo.subarray(0, width), input.subarray(0, width), "wrapped halo updates stay private");
    assert.deepEqual(privateHalo.subarray(width), realHalo.subarray(width), "later spans see earlier halo updates");

    const vertical = await createMlaaSpanBlendBatch(device, { pixelRowStride: 1, pixelColumnStride: 3 });
    const seam = await createMlaaSpanBlendBatch(device, { pixelRowStride: 1, pixelColumnStride: 3, tileColumns: 1 });
    const columns = Uint32Array.from(input, (_, index) => input[(index % 3) * width + Math.floor(index / 3)]);
    const seamPair = [0x0000001c, 0x0000001c, 0x80008000, 0x80008000];
    const tile = [[first, [width, 0, 1, 2]]];
    const owner = await render(tile, vertical, seamPair, columns);
    const replayInput = owner.map((pixel, index) => index % 3 === 0 ? columns[index] : pixel);
    const replayed = await render(tile, vertical, seamPair, replayInput);
    const expected = owner.map((pixel, index) => index % 3 === 0 ? replayed[index] : pixel);
    assert.notDeepEqual(expected, owner, "the neighboring tile's published color changes the seam");
    assert.deepEqual(await render(tile, seam, seamPair, columns), expected);
    const partitionedSeam = await createMlaaSpanBlendBatch(device, {
      pixelRowStride: 1, pixelColumnStride: 3, tileColumns: 1, partitionBlend: true,
    });
    assert.deepEqual(await render(tile, partitionedSeam, seamPair, columns), expected);
    const separateOwners = await createMlaaSpanBlendBatch(device, {
      pixelRowStride: 1, pixelColumnStride: 3, tileColumns: 1, partitionBlend: true,
      seamBuffers: {
        spans: device.createBuffer({ size: 96, usage: STORAGE | COPY_DST }),
        params: device.createBuffer({ size: 16, usage: STORAGE | COPY_DST }),
      },
    });
    const secondaryOwnerPair = [0x0000001c, 0xffffffff, 0x80008000, 0];
    const emptyPair = [0xffffffff, 0xffffffff, 0, 0];
    const oneSeam = [[first, [width, 0, 1, 2]]];
    const secondOwnerOutput = await render(oneSeam, vertical, secondaryOwnerPair, columns);
    assert.notDeepEqual(secondOwnerOutput, columns);
    assert.deepEqual(await render(oneSeam, separateOwners, secondaryOwnerPair, columns, emptyPair), secondOwnerOutput,
      "the second owner publishes its secondary span even when the first owner has no spans");
    const firstOwnerPair = [0xffffffff, 0x0000001c, 0, 0x80008000];
    const firstOwnerOutput = await render(oneSeam, vertical, firstOwnerPair, columns);
    assert.notDeepEqual(firstOwnerOutput, columns);
    assert.deepEqual(await render(oneSeam, separateOwners, emptyPair, columns, firstOwnerPair), firstOwnerOutput,
      "the second owner leaves the first owner's secondary output visible on its own side");
    const horizontalOwners = await createMlaaSpanBlendBatch(device, {
      pixelRowStride: width, jobRows: 1, seamStride: 1, partitionBlend: true,
      seamBuffers: {
        spans: device.createBuffer({ size: 96, usage: STORAGE | COPY_DST }),
        params: device.createBuffer({ size: 16, usage: STORAGE | COPY_DST }),
      },
    });
    const published = await render(oneSeam, encode, firstOwnerPair);
    const composed = await render(oneSeam, encode, secondaryOwnerPair, published);
    assert.notDeepEqual(composed.subarray(0, width), (await render(oneSeam, encode, secondaryOwnerPair)).subarray(0, width));
    assert.deepEqual(await render(oneSeam, horizontalOwners, secondaryOwnerPair, input, firstOwnerPair), composed,
      "the preceding horizontal job reads the following job's published halo");
  } finally {
    device.destroy();
  }
});

const blendCapture = process.env.RPCS3_TEST_MLAA_BLEND_CAPTURE;
test("the lifted primary blend matches the captured SPU local store", { skip: !blendCapture },
  () => compareSpuLeaf(blendCapture, 0x6a00));
const secondaryBlendCapture = process.env.RPCS3_TEST_MLAA_SECONDARY_BLEND_CAPTURE;
const secondaryBlendLeafCapture = process.env.RPCS3_TEST_MLAA_SECONDARY_BLEND_LEAF_CAPTURE;
test("the lifted secondary blend matches the captured SPU local store", { skip: !secondaryBlendLeafCapture },
  () => compareSpuLeaf(secondaryBlendLeafCapture, 0x6cb8));
test("WebGPU applies the primary blend spans from an SPU invocation", { skip: !blendCapture },
  t => compareBlendedPixels(t, blendCapture, false));
test("WebGPU applies the secondary blend spans from an SPU invocation", { skip: !secondaryBlendCapture },
  t => compareBlendedPixels(t, secondaryBlendCapture, true));

async function compareBlendedPixels(t, capturePath, secondary) {
  const snapshots = await readFile(capturePath);
  const registers = await readFile(`${capturePath}.gpr`);
  const lsSize = 0x40000;
  const width = Number(process.env.RPCS3_TEST_MLAA_BLEND_WIDTH ?? 720);
  assert.ok(Number.isInteger(width) && width > 0 && width <= 1280);
  const descriptor = registers.readUInt32LE(3 * 16 + 12);
  const count = registers.readUInt32LE(4 * 16 + 12);
  const addresses = new Set();
  for (let i = 0; i < count; i++) {
    const cursor = descriptor - i * 32;
    addresses.add(snapshots.readUInt32BE(cursor + 8));
    addresses.add(snapshots.readUInt32BE(cursor + 12));
  }
  const rows = [...addresses];
  const spans = new Uint32Array(count * 6);
  for (let i = 0; i < count; i++) {
    const cursor = descriptor - i * 32;
    spans.set([
      snapshots.readUInt16BE(cursor) / 4,
      snapshots.readUInt16BE(cursor + 2) / 4,
      snapshots.readUInt16BE(cursor + 4),
      snapshots.readUInt16BE(cursor + 6),
      rows.indexOf(snapshots.readUInt32BE(cursor + 8)),
      rows.indexOf(snapshots.readUInt32BE(cursor + 12)),
    ], i * 6);
  }
  const capturePixels = offset => Uint32Array.from(rows.flatMap(row => Array.from(
    { length: width }, (_, x) => snapshots.readUInt32LE(offset + row + x * 4),
  )));
  const input = capturePixels(0);
  const expected = capturePixels(lsSize);
  assert.ok(input.some((pixel, i) => pixel !== expected[i]), "the SPU invocation must have blended pixels");

  const gpu = create(["backend=vulkan"]);
  const adapter = await gpu.requestAdapter();
  assert.ok(adapter);
  const device = await adapter.requestDevice();
  try {
    const { STORAGE, UNIFORM, COPY_DST, COPY_SRC, MAP_READ } = globals.GPUBufferUsage;
    const pixels = device.createBuffer({ size: input.byteLength, usage: STORAGE | COPY_DST | COPY_SRC });
    const descriptors = device.createBuffer({ size: spans.byteLength * 2, usage: STORAGE | COPY_DST });
    const params = device.createBuffer({ size: 8, usage: STORAGE | UNIFORM | COPY_DST });
    const readback = device.createBuffer({ size: input.byteLength, usage: COPY_DST | MAP_READ });
    device.queue.writeBuffer(pixels, 0, input);
    const encoder = device.createCommandEncoder();
    if (rows.length === 2) {
      // Encode the captured spans as one valid edge pair apiece in scan order.
      const words = new Uint32Array(count * 4);
      for (let i = 0; i < count; i++) {
        const [start, end, startWeight, endWeight, rowA] = spans.subarray(i * 6, i * 6 + 6);
        const first = start * 4;
        const last = end * 4;
        const endpoints = (first << 16) | last;
        const weights = (startWeight << 16) | endWeight;
        let pair;
        if (secondary) {
          pair = rowA === 0 ? [endpoints, 0xffffffff, weights, 0] : [0xffffffff, endpoints, 0, weights];
        } else {
          pair = rowA === 0
            ? [(first << 16) | 65535, 0xffff0000 | last, startWeight << 16, endWeight]
            : [0xffff0000 | last, (first << 16) | 65535, endWeight, startWeight << 16];
        }
        words.set(pair, (count - 1 - i) * 4);
      }
      const pairs = device.createBuffer({ size: words.byteLength, usage: STORAGE | COPY_DST });
      const strip = device.createBuffer({ size: 16, usage: STORAGE | COPY_DST });
      const otherSpans = device.createBuffer({ size: descriptors.size, usage: STORAGE });
      const otherParams = device.createBuffer({ size: 8, usage: STORAGE | UNIFORM });
      device.queue.writeBuffer(pairs, 0, words);
      device.queue.writeBuffer(strip, 0, Uint32Array.of(width, count, 0, 1));
      const encodeBatch = await createMlaaSpanBlendBatch(device);
      encodeBatch(encoder, {
        width, pixels, pairs, strip,
        primary: secondary ? otherSpans : descriptors,
        secondary: secondary ? descriptors : otherSpans,
        primaryParams: secondary ? otherParams : params,
        secondaryParams: secondary ? params : otherParams,
      });
    } else {
      device.queue.writeBuffer(descriptors, 0, spans);
      device.queue.writeBuffer(params, 0, Uint32Array.of(width, count));
      const encodeBlend = await createMlaaBlendPass(device, { secondary });
      encodeBlend(encoder, { width, pixels, spans: descriptors, params });
    }
    encoder.copyBufferToBuffer(pixels, 0, readback, 0, input.byteLength);
    device.queue.submit([encoder.finish()]);
    await readback.mapAsync(globals.GPUMapMode.READ);
    const actual = new Uint32Array(readback.getMappedRange());
    const traceColumns = process.env.RPCS3_TEST_MLAA_BLEND_TRACE_COLUMN;
    if (traceColumns !== undefined) {
      const columns = traceColumns.split(",").map(Number);
      assert.ok(columns.length <= 16 && columns.every(column => Number.isInteger(column) && column >= 0 && column < width));
      for (const column of columns) {
        const samples = rows.map((address, row) => {
          const index = row * width + column;
          const words = [input[index], expected[index], actual[index]].map(word => word.toString(16).padStart(8, "0"));
          return `0x${address.toString(16)} ${words.join("/")}`;
        });
        t.diagnostic(`Blend column ${column}, input/guest/WGSL ${samples.join("; ")}`);
      }
    }
    const mismatch = actual.findIndex((pixel, i) => pixel !== expected[i]);
    assert.equal(mismatch, -1, mismatch < 0 ? undefined :
      `row ${Math.floor(mismatch / width)} pixel ${mismatch % width}: got ${actual[mismatch].toString(16)}, expected ${expected[mismatch].toString(16)}`);
    readback.unmap();
  } finally {
    device.destroy();
  }
}
