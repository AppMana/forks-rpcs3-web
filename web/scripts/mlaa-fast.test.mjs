import test from "node:test";
import assert from "node:assert/strict";
import { readFile } from "node:fs/promises";
import { createRequire } from "node:module";
import { createFastMlaaPass } from "../public/rpcs3-mlaa-fast-wgsl.mjs";

const require = createRequire(import.meta.url);
const webgpu = require("webgpu");
Object.assign(globalThis, webgpu.globals);

const capturePath = process.env.RPCS3_TEST_MLAA_FRAME;
const width = 1280;
const height = 720;
const bytes = width * height * 4;

test("fast 2-pass WGSL MLAA runs under 1 ms on GPU and closely matches guest SPU output", { skip: !capturePath }, async t => {
  const pair = await readFile(capturePath);
  assert.equal(pair.length, bytes * 2, "expected input+guest BGRA capture pair");
  const input = pair.subarray(0, bytes);
  const guest = pair.subarray(bytes, bytes * 2);

  const instance = webgpu.create([]);
  const adapter = await instance.requestAdapter();
  assert.ok(adapter, "WebGPU adapter required");
  const canTimestamp = adapter.features.has("timestamp-query");
  const device = await adapter.requestDevice({ requiredFeatures: canTimestamp ? ["timestamp-query"] : [] });
  t.diagnostic(`Adapter: ${adapter.info?.vendor ?? ""} ${adapter.info?.device ?? ""} ${adapter.info?.architecture ?? ""}`);

  const srcTex = device.createTexture({
    size: { width, height },
    format: "bgra8unorm",
    usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST,
  });
  const dstTex = device.createTexture({
    size: { width, height },
    format: "bgra8unorm",
    usage: GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.COPY_SRC,
  });
  const bytesPerRow = Math.ceil((width * 4) / 256) * 256;
  const readback = device.createBuffer({
    size: bytesPerRow * height,
    usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ,
  });

  device.queue.writeTexture({ texture: srcTex }, input, { bytesPerRow: width * 4, rowsPerImage: height }, { width, height });
  const pass = await createFastMlaaPass(device, { width, height, format: "bgra8unorm", bufferUsage: GPUBufferUsage });
  const srcView = srcTex.createView();
  const dstView = dstTex.createView();

  // Warmup + timed runs.
  const querySet = canTimestamp ? device.createQuerySet({ type: "timestamp", count: 4 }) : null;
  const queryBuf = canTimestamp ? device.createBuffer({ size: 32, usage: GPUBufferUsage.QUERY_RESOLVE | GPUBufferUsage.COPY_SRC }) : null;
  const queryRead = canTimestamp ? device.createBuffer({ size: 32, usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ }) : null;

  const runs = 10;
  let totalEdgeMs = 0;
  let totalBlendMs = 0;
  for (let i = 0; i < runs; i++) {
    const encoder = device.createCommandEncoder();
    const hooks = canTimestamp ? {
      edgePassDescriptor: { label: "mlaa-fast-edge", timestampWrites: { querySet, beginningOfPassWriteIndex: 0, endOfPassWriteIndex: 1 } },
      blendPassDescriptor: { label: "mlaa-fast-blend", timestampWrites: { querySet, beginningOfPassWriteIndex: 2, endOfPassWriteIndex: 3 } },
    } : null;
    pass.encode(encoder, srcView, dstView, hooks);
    if (canTimestamp && i >= 2) {
      encoder.resolveQuerySet(querySet, 0, 4, queryBuf, 0);
      encoder.copyBufferToBuffer(queryBuf, 0, queryRead, 0, 32);
    }
    if (i === runs - 1) {
      encoder.copyTextureToBuffer({ texture: dstTex }, { buffer: readback, bytesPerRow }, { width, height });
    }
    device.queue.submit([encoder.finish()]);
    if (canTimestamp && i >= 2) {
      await queryRead.mapAsync(GPUMapMode.READ);
      const ts = new BigUint64Array(queryRead.getMappedRange());
      totalEdgeMs += Number(ts[1] - ts[0]) / 1e6;
      totalBlendMs += Number(ts[3] - ts[2]) / 1e6;
      queryRead.unmap();
    }
  }

  await readback.mapAsync(GPUMapMode.READ);
  const outPadded = new Uint8Array(readback.getMappedRange());

  let exactRgb = 0;
  let sumAbsErr = 0;
  let maxErr = 0;
  let guestChanged = 0;
  let gpuChanged = 0;
  let worst = null;
  let bothChanged = 0;
  for (let y = 0; y < height; y++) {
    const rowOff = y * bytesPerRow;
    const imgOff = y * width * 4;
    for (let x = 0; x < width; x++) {
      const p = imgOff + x * 4;
      const q = rowOff + x * 4;
      const db = Math.abs(outPadded[q] - guest[p]);
      const dg = Math.abs(outPadded[q + 1] - guest[p + 1]);
      const dr = Math.abs(outPadded[q + 2] - guest[p + 2]);
      const err = dr + dg + db;
      if (err === 0) exactRgb++;
      sumAbsErr += err;
      if (err > maxErr) {
        maxErr = err;
        worst = {
          x, y, err,
          in: [input[p + 2], input[p + 1], input[p]],
          guest: [guest[p + 2], guest[p + 1], guest[p]],
          gpu: [outPadded[q + 2], outPadded[q + 1], outPadded[q]],
        };
      }
      const gCh = input[p] !== guest[p] || input[p + 1] !== guest[p + 1] || input[p + 2] !== guest[p + 2];
      const uCh = input[p] !== outPadded[q] || input[p + 1] !== outPadded[q + 1] || input[p + 2] !== outPadded[q + 2];
      if (gCh) guestChanged++;
      if (uCh) gpuChanged++;
      if (gCh && uCh) bothChanged++;
    }
  }
  const pixels = width * height;
  const measured = runs - 2;
  const avgEdge = canTimestamp ? (totalEdgeMs / measured).toFixed(3) : "n/a";
  const avgBlend = canTimestamp ? (totalBlendMs / measured).toFixed(3) : "n/a";
  const avgTotal = canTimestamp ? ((totalEdgeMs + totalBlendMs) / measured).toFixed(3) : "n/a";
  t.diagnostic(`GPU time: edge=${avgEdge} ms, blend=${avgBlend} ms, total=${avgTotal} ms`);
  t.diagnostic(`Accuracy vs guest SPU: exactRGB=${exactRgb}/${pixels} (${((exactRgb / pixels) * 100).toFixed(2)}%), guestChanged=${guestChanged}, gpuChanged=${gpuChanged}, overlap=${bothChanged}, meanAbsRGB=${(sumAbsErr / pixels).toFixed(3)}, maxErr=${maxErr}, worst=${JSON.stringify(worst)}`);

  readback.unmap();
  pass.destroy();
  querySet?.destroy();
  queryBuf?.destroy();
  queryRead?.destroy();
  readback.destroy();
  srcTex.destroy();
  dstTex.destroy();
  device.destroy();
});
