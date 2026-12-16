import { readFileSync } from "node:fs";
import { expect, it } from "vitest";
import { hardwareChromeArgs } from "../scripts/chrome-gpu.mjs";

const size = [64, 8];
const gammas = [1, 0.8, 1.2];
const input = Array.from({ length: size[0] * size[1] * 4 }, (_, i) => (i * 43 + (i >> 3)) & 255);

function presentationFixture() {
  const source = readFileSync(new URL("../../rpcs3/Emu/RSX/WG/WebGPUDirectGSRender.cpp", import.meta.url), "utf8");
  const [wgsl] = source.match(/(?<=const char\* blit_wgsl = R"\()[\s\S]*?(?=\)";)/) ?? [];
  expect(wgsl).toBeDefined();
  return { wgsl, input, size, gammas };
}

// Execute the same fixed input on both hosts. A live guest can submit
// different pixels at the same flip even on the same adapter.
async function renderPresentationFixture({ wgsl, input, size, gammas }, gpu = navigator.gpu, globals = globalThis) {
  let adapter;
  for (let attempt = 0; attempt < 5 && !adapter; attempt++) {
    adapter = await gpu?.requestAdapter({ powerPreference: "high-performance" }) ?? await gpu?.requestAdapter();
    if (!adapter && attempt < 4) await new Promise(resolve => setTimeout(resolve, 250));
  }
  if (!adapter) throw new Error("No WebGPU adapter was available");
  if (adapter.info?.isFallbackAdapter) throw new Error("Unexpected software WebGPU adapter: " + adapter.info.description);
  const device = await adapter.requestDevice();
  try {
    const { GPUTextureUsage: textures, GPUBufferUsage: buffers, GPUMapMode } = globals;
    const shader = device.createShaderModule({ code: wgsl });
    const pipeline = await device.createRenderPipelineAsync({
      layout: "auto",
      vertex: { module: shader, entryPoint: "vertex_main" },
      fragment: { module: shader, entryPoint: "fragment_main", targets: [{ format: "bgra8unorm" }] },
    });
    const image = device.createTexture({ size, format: "bgra8unorm", usage: textures.TEXTURE_BINDING | textures.COPY_DST });
    const output = device.createTexture({ size, format: "bgra8unorm", usage: textures.RENDER_ATTACHMENT | textures.COPY_SRC });
    const uniform = device.createBuffer({ size: 32, usage: buffers.UNIFORM | buffers.COPY_DST });
    const readback = device.createBuffer({ size: input.length, usage: buffers.COPY_DST | buffers.MAP_READ });
    const bytesPerRow = size[0] * 4;
    device.queue.writeTexture({ texture: image }, Uint8Array.from(input), { bytesPerRow }, size);
    const group = device.createBindGroup({
      layout: pipeline.getBindGroupLayout(0),
      entries: [
        { binding: 0, resource: image.createView() },
        { binding: 1, resource: device.createSampler() },
        { binding: 2, resource: { buffer: uniform } },
      ],
    });
    const outputs = [];
    for (const gamma of gammas) {
      device.queue.writeBuffer(uniform, 0, Float32Array.of(0, 0, 1, 1, gamma, 0, 0, 0));
      const encoder = device.createCommandEncoder();
      const pass = encoder.beginRenderPass({
        colorAttachments: [{ view: output.createView(), loadOp: "clear", storeOp: "store", clearValue: [0, 0, 0, 0] }],
      });
      pass.setPipeline(pipeline);
      pass.setBindGroup(0, group);
      pass.draw(3);
      pass.end();
      encoder.copyTextureToBuffer({ texture: output }, { buffer: readback, bytesPerRow }, size);
      device.queue.submit([encoder.finish()]);
      await readback.mapAsync(GPUMapMode.READ);
      outputs.push(Array.from(new Uint8Array(readback.getMappedRange())));
      readback.unmap();
    }
    return outputs;
  } finally {
    device.destroy();
  }
}

it.runIf(process.env.RPCS3_TEST_WEBGPU === "1")("applies presentation gamma to RGB and preserves alpha", async () => {
  const { create, globals } = await import("webgpu");
  const outputs = await renderPresentationFixture(presentationFixture(), create(["backend=vulkan"]), globals);
  expect(outputs[0]).toEqual(input);
  for (let i = 1; i < gammas.length; i++) {
    const mismatch = outputs[i].findIndex((channel, index) => {
      if ((index & 3) === 3) return channel !== input[index];
      const expected = Math.round(255 * (input[index] / 255) ** gammas[i]);
      return Math.abs(channel - expected) > 1;
    });
    expect(mismatch, "first incorrectly transformed BGRA byte").toBe(-1);
  }
});

it.runIf(process.env.RPCS3_TEST_WEBGPU_BROWSER_PARITY === "1")("matches Chrome and Dawn presentation pixels for a fixed BGRA texture", async () => {
  const fixture = presentationFixture();
  const { create, globals } = await import("webgpu");
  const dawn = await renderPresentationFixture(fixture, create(["backend=vulkan"]), globals);
  const { chromium } = await import("playwright");
  const browser = await chromium.launch({
    executablePath: process.env.RPCS3_CHROME_PATH ?? "/usr/bin/google-chrome",
    args: hardwareChromeArgs(),
  });
  try {
    const page = await browser.newPage();
    const origin = process.env.RPCS3_WEB_URL ?? "http://127.0.0.1:4176";
    await page.goto(new URL("/runtime.html", origin).href);
    const chrome = await page.evaluate(renderPresentationFixture, fixture);
    for (let i = 0; i < dawn.length; i++) {
      expect(chrome[i]).toHaveLength(dawn[i].length);
      const firstDifference = chrome[i].findIndex((channel, index) => channel !== dawn[i][index]);
      expect(firstDifference, "first differing BGRA byte for gamma " + gammas[i]).toBe(-1);
    }
  } finally {
    await browser.close();
  }
}, 30_000);
