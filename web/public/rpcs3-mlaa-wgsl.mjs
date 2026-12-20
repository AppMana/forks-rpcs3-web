import { MLAA_PAIR_JOB_WGSL, SPU_LEAF_STATE_BYTES, SPU_LEAF_STATE_WGSL, SPU_RECIPROCAL_WGSL } from "./rpcs3-spu-wgsl.mjs";

const MLAA_BYTE_SWAP_WGSL = /* wgsl */ `
fn swapBytes(word: u32) -> u32 {
  return (word << 24u) | ((word & 0xff00u) << 8u) | ((word >> 8u) & 0xff00u) | (word >> 24u);
}
`;

const MLAA_PAIR_JOB_BUCKETS = 8;
const MLAA_PAIR_JOB_ORDER_WGSL = /* wgsl */ `
${SPU_LEAF_STATE_WGSL}
${MLAA_PAIR_JOB_WGSL}
@group(0) @binding(0) var<storage, read> states: array<SpuContext>;
@group(0) @binding(1) var<storage, read> jobs: array<PairJob>;
@group(0) @binding(2) var<storage, read_write> order: array<u32>;
var<workgroup> counts: array<atomic<u32>, ${MLAA_PAIR_JOB_BUCKETS}>;
var<workgroup> offsets: array<u32, ${MLAA_PAIR_JOB_BUCKETS}>;

@compute @workgroup_size(64)
fn orderPairJobs(@builtin(local_invocation_index) lane: u32) {
  // Group similar candidate counts while leaving each job's output slot intact.
  let jobCount = arrayLength(&jobs);
  let jobsPerState = jobCount / arrayLength(&states);
  for (var index = lane; index < jobCount; index += 64u) {
    let state = index / jobsPerState;
    let address = jobs[index].addresses.z;
    let candidates = states[state].ls[address / 16u][(address >> 2u) & 3u] & 0xffffffu;
    let bin = min(${MLAA_PAIR_JOB_BUCKETS - 1}u, 32u - countLeadingZeros(candidates));
    let rank = atomicAdd(&counts[bin], 1u);
    order[(bin + 1u) * jobCount + rank] = index;
  }
  storageBarrier();
  workgroupBarrier();
  if (lane < ${MLAA_PAIR_JOB_BUCKETS}u) {
    var start = 0u;
    for (var bin = 0u; bin < lane; bin++) { start += atomicLoad(&counts[bin]); }
    offsets[lane] = start;
  }
  workgroupBarrier();
  for (var bin = 0u; bin < ${MLAA_PAIR_JOB_BUCKETS}u; bin++) {
    let count = atomicLoad(&counts[bin]);
    for (var rank = lane; rank < count; rank += 64u) {
      order[offsets[bin] + rank] = order[(bin + 1u) * jobCount + rank];
    }
  }
}
`;

const MLAA_MERGE_BOUNDARY_PAIRS_WGSL = /* wgsl */ `
@group(0) @binding(0) var<storage, read> boundaryPairs: array<vec4u>;
@group(0) @binding(1) var<storage, read> boundaryStrips: array<vec4u>;
@group(0) @binding(2) var<storage, read_write> pairs: array<vec4u>;
@group(0) @binding(3) var<storage, read_write> strips: array<vec4u>;
override firstSlot: u32;

@compute @workgroup_size(64)
fn mergeBoundaryPairs(@builtin(workgroup_id) group: vec3u, @builtin(local_invocation_index) lane: u32) {
  let source = group.x;
  let destination = firstSlot + source * 4u;
  if (destination >= arrayLength(&strips) || source >= arrayLength(&boundaryStrips)) { return; }
  let sourceCapacity = arrayLength(&boundaryPairs) / arrayLength(&boundaryStrips);
  let targetCapacity = arrayLength(&pairs) / arrayLength(&strips);
  let boundary = boundaryStrips[source];
  let count = min(boundary.y, min(sourceCapacity, targetCapacity));
  if (lane == 0u) { strips[destination] = vec4u(boundary.x, count, boundary.zw); }
  for (var pair = lane; pair < count; pair += 64u) {
    pairs[destination * targetCapacity + pair] = boundaryPairs[source * sourceCapacity + pair];
  }
}
`;

const MLAA_SURFACE_TRANSFER_WGSL = /* wgsl */ `
struct Surface {
  width: u32,
  height: u32,
  pitchWords: u32,
}

@group(0) @binding(0) var<storage, read_write> surface: array<u32>;
@group(0) @binding(1) var<storage, read_write> pixels: array<u32>;
@group(0) @binding(2) var<uniform> geometry: Surface;
override outputAlpha: u32 = 256u;

${MLAA_BYTE_SWAP_WGSL}

@compute @workgroup_size(16, 8)
fn unpackSurface(@builtin(global_invocation_id) id: vec3u) {
  if (id.x < geometry.width && id.y < geometry.height) {
    pixels[id.y * geometry.width + id.x] = swapBytes(surface[id.y * geometry.pitchWords + id.x]);
  }
}

@compute @workgroup_size(16, 8)
fn packSurface(@builtin(global_invocation_id) id: vec3u) {
  if (id.x < geometry.width && id.y < geometry.height) {
    let pixel = pixels[id.y * geometry.width + id.x];
    surface[id.y * geometry.pitchWords + id.x] = swapBytes(select(pixel, (pixel & 0xffffff00u) | outputAlpha, outputAlpha < 256u));
  }
}
`;

// Keep the BGRA8 texture transfer and the guest ARGB compute buffer on the
// renderer device. The caller owns submission order and texture lifetime.
export async function createMlaaSurfaceTransfer(device, { width, height, outputAlpha = 256, bufferUsage = globalThis.GPUBufferUsage }) {
  if (!Number.isInteger(width) || width < 1 || !Number.isInteger(height) || height < 1) {
    throw new RangeError("MLAA surface dimensions must be positive integers");
  }
  const module = device.createShaderModule({ code: MLAA_SURFACE_TRANSFER_WGSL });
  const [unpack, pack] = await Promise.all(["unpackSurface", "packSurface"].map(entryPoint =>
    device.createComputePipelineAsync({ label: entryPoint, layout: "auto", compute: {
      module, entryPoint, constants: entryPoint === "packSurface" ? { outputAlpha } : {},
    } })));
  const { STORAGE, UNIFORM, COPY_SRC, COPY_DST } = bufferUsage;
  const bytesPerRow = Math.ceil(width * 4 / 256) * 256;
  const surface = device.createBuffer({ size: bytesPerRow * height, usage: STORAGE | COPY_SRC | COPY_DST });
  const pixels = device.createBuffer({ size: width * height * 4, usage: STORAGE | COPY_SRC | COPY_DST });
  const layout = device.createBuffer({ size: 16, usage: UNIFORM | COPY_DST });
  device.queue.writeBuffer(layout, 0, Uint32Array.of(width, height, bytesPerRow / 4, 0));
  const extent = { width, height };
  const dispatch = [Math.ceil(width / 16), Math.ceil(height / 8)];
  const padded = { buffer: surface, bytesPerRow };
  return {
    pixels,
    read(encoder, source) {
      encoder.copyTextureToBuffer(source, padded, extent);
      encodeMlaaPass(device, encoder, unpack, [surface, pixels, layout], dispatch);
    },
    write(encoder, destination) {
      encodeMlaaPass(device, encoder, pack, [surface, pixels, layout], dispatch);
      encoder.copyBufferToTexture(padded, destination, extent);
    },
    destroy() {
      for (const buffer of [surface, pixels, layout]) buffer.destroy();
    },
  };
}

// Edge classification for a four-row MLAA strip and its following neighbor row.
// The guest stores ARGB bytes. In a little-endian storage word the threshold
// occupies bits 0..7 and the RGB channels occupy bits 8..31.
const MLAA_CLASSIFY_PIXEL_WGSL = /* wgsl */ `
fn rgb(pixel: u32) -> vec3<u32> {
  return (vec3<u32>(pixel) >> vec3<u32>(8u, 16u, 24u)) & vec3<u32>(255u);
}

fn isEdge(a: u32, b: u32) -> bool {
  let first = rgb(a);
  let second = rgb(b);
  let delta = max(first, second) - min(first, second);
  let threshold = min(a & 255u, b & 255u);
  return any(delta >= vec3<u32>(threshold));
}

fn classifyPixel(pixel: u32, right: u32, nextRow: u32) -> u32 {
  let horizontal = select(0u, 0x40u, isEdge(pixel, right));
  let vertical = select(0u, 0x80u, isEdge(pixel, nextRow));
  let color = rgb(pixel);
  let intensity = (color.x + color.y + color.z) >> 4u;
  return (pixel & 0xffffff00u) | horizontal | vertical | intensity;
}
`;

const MLAA_CLASSIFY_FRAME_WGSL = /* wgsl */ `
${MLAA_CLASSIFY_PIXEL_WGSL}
@group(0) @binding(0) var<storage, read> pixels: array<u32>;
@group(0) @binding(1) var<storage, read_write> classified: array<u32>;
override width: u32;
override height: u32;
override edgeThreshold: u32 = 256u;
override edgeThresholdScale: u32 = 0u;

fn sourcePixel(index: u32) -> u32 {
  let pixel = pixels[index];
  let color = rgb(pixel);
  let peak = max(color.x, max(color.y, color.z));
  let threshold = max(edgeThreshold, (peak * edgeThresholdScale) >> 8u);
  return select(pixel, (pixel & 0xffffff00u) | threshold, edgeThreshold < 256u);
}

@compute @workgroup_size(16, 8)
fn classifyFrame(@builtin(global_invocation_id) id: vec3u) {
  if (id.x >= width || id.y >= height) { return; }
  let index = id.y * width + id.x;
  let pixel = sourcePixel(index);
  if (id.y + 4u >= height) {
    classified[index] = pixel;
    return;
  }
  let right = sourcePixel(select(index + 1u, id.y * width, id.x + 1u == width));
  // The SDK classifies the vertically scanned layout before transposing it.
  // Its 0x40 flag compares framebuffer rows, and 0x80 compares columns.
  classified[index] = classifyPixel(pixel, sourcePixel(index + width), right);
}
`;

async function createMlaaFrameClassifier(device, { width, height, edgeThreshold = 256, edgeThresholdScale = 0, bufferUsage }) {
  const classified = device.createBuffer({ size: width * height * 4, usage: bufferUsage.STORAGE });
  const pipeline = await device.createComputePipelineAsync({
    label: "classifyFrame", layout: "auto",
    compute: { module: device.createShaderModule({ code: MLAA_CLASSIFY_FRAME_WGSL }), entryPoint: "classifyFrame",
      constants: { width, height, edgeThreshold, edgeThresholdScale } },
  });
  return {
    classified,
    encode(encoder, pixels) {
      encodeMlaaPass(device, encoder, pipeline, [pixels, classified], [Math.ceil(width / 16), Math.ceil(height / 8)]);
    },
  };
}

export const MLAA_STRIP_EDGES_WGSL = /* wgsl */ `
${MLAA_CLASSIFY_PIXEL_WGSL}
struct Strip {
  width: u32,
  writableWidth: u32,
}

@group(0) @binding(0) var<storage, read> inputPixels: array<u32>;
@group(0) @binding(1) var<storage, read_write> outputPixels: array<u32>;
@group(0) @binding(2) var<uniform> strip: Strip;
override inputRowStride: u32 = 0u;
override inputColumnStride: u32 = 1u;
override stripStep: u32 = 5u;

@compute @workgroup_size(64)
fn classifyEdges(@builtin(global_invocation_id) id: vec3<u32>) {
  let x = id.x;
  let row = id.y;
  if (x >= strip.width || row >= 4u) {
    return;
  }
  let rowStride = select(inputRowStride, strip.width, inputRowStride == 0u);
  let inputIndex = (id.z * stripStep + row) * rowStride + x * inputColumnStride;
  let outputIndex = (id.z * 4u + row) * strip.width + x;
  let pixel = inputPixels[inputIndex];
  if (x >= strip.writableWidth || x + 1u >= strip.width) {
    outputPixels[outputIndex] = pixel;
    return;
  }
  outputPixels[outputIndex] = classifyPixel(pixel, inputPixels[inputIndex + inputColumnStride], inputPixels[inputIndex + rowStride]);
}
`;

// Four independent prefix scans over a strip, with up to 2048 pixels per row.
// Output contains the run-distance rows, preserved RGB rows, four run counts,
// then four compact lists with space for width descriptors each.
// The distance word retains the first two source bytes and replaces the last
// two with a big-endian distance (0xffff marks a non-edge). Each descriptor
// has the run's big-endian start byte offset followed by its final distance.
export const MLAA_STRIP_RUNS_WGSL = /* wgsl */ `
struct Runs {
  width: u32,
  edgeMask: u32,
}

@group(0) @binding(0) var<storage, read> inputPixels: array<u32>;
@group(0) @binding(1) var<storage, read_write> output: array<u32>;
@group(0) @binding(2) var<uniform> strip: Runs;
var<workgroup> prefix: array<vec2<u32>, 128>;

fn isRunEnd(pixel: u32, row: u32, x: u32) -> bool {
  return (pixel & strip.edgeMask) != 0u &&
    (x + 1u == strip.width || (inputPixels[row + x + 1u] & strip.edgeMask) == 0u);
}

fn be16(value: u32) -> u32 {
  return ((value & 255u) << 8u) | (value >> 8u);
}

@compute @workgroup_size(128)
fn scanRuns(@builtin(local_invocation_index) lane: u32, @builtin(workgroup_id) group: vec3<u32>) {
  let pixelsPerLane = (strip.width + 127u) / 128u;
  let start = lane * pixelsPerLane;
  let end = min(start + pixelsPerLane, strip.width);
  let row = group.x * strip.width;
  let inputRow = group.y * 4u * strip.width + row;
  var last = 0u;
  var runs = 0u;
  for (var x = start; x < end; x += 1u) {
    let pixel = inputPixels[inputRow + x];
    if ((pixel & strip.edgeMask) == 0u) {
      last = x + 1u;
    }
    runs += u32(isRunEnd(pixel, inputRow, x));
  }
  prefix[lane] = vec2u(last, runs);
  workgroupBarrier();
  for (var step = 1u; step < 128u; step *= 2u) {
    var predecessor = vec2u(0);
    if (lane >= step) {
      predecessor = prefix[lane - step];
    }
    workgroupBarrier();
    last = max(last, predecessor.x);
    runs += predecessor.y;
    prefix[lane] = vec2u(last, runs);
    workgroupBarrier();
  }

  var runStart = 0u;
  var runIndex = 0u;
  if (lane != 0u) {
    runStart = prefix[lane - 1u].x;
    runIndex = prefix[lane - 1u].y;
  }
  let outputBase = group.y * (12u * strip.width + 4u);
  let countBase = outputBase + 8u * strip.width;
  let listBase = countBase + 4u + row;
  if (lane == 127u) {
    output[countBase + group.x] = runs;
  }
  for (var x = start; x < end; x += 1u) {
    let index = outputBase + row + x;
    let pixel = inputPixels[inputRow + x];
    var distance = 0xffffu;
    if ((pixel & strip.edgeMask) != 0u) {
      distance = x - runStart;
    } else {
      runStart = x + 1u;
    }
    let packedDistance = be16(distance) << 16u;
    output[index] = (pixel & 0xffffu) | packedDistance;
    output[index + 4u * strip.width] = pixel;
    if (isRunEnd(pixel, inputRow, x)) {
      output[listBase + runIndex] = packedDistance | be16(runStart * 4u);
      runIndex += 1u;
    }
  }
}
`;

function encodeMlaaPass(device, encoder, pipeline, buffers, dispatch) {
  const group = device.createBindGroup({
    layout: pipeline.getBindGroupLayout(0),
    entries: buffers.map((buffer, binding) => ({ binding, resource: { buffer } })),
  });
  const pass = encoder.beginComputePass({ label: pipeline.label });
  pass.setPipeline(pipeline);
  pass.setBindGroup(0, group);
  pass.dispatchWorkgroups(...dispatch);
  pass.end();
}

export async function createMlaaSpuLeafPass(device, { wgsl, entryFnName, batched = false }) {
  const pipeline = await device.createComputePipelineAsync({
    label: entryFnName, layout: "auto", compute: { module: device.createShaderModule({ code: wgsl }), entryPoint: entryFnName },
  });
  return (encoder, state) => {
    const count = batched ? state.size / SPU_LEAF_STATE_BYTES : 1;
    if (!Number.isSafeInteger(count) || count < 1 || count > device.limits.maxComputeWorkgroupsPerDimension) {
      throw new RangeError("SPU leaf batch has an invalid state count");
    }
    encodeMlaaPass(device, encoder, pipeline, [state], [count]);
  };
}

// Encode all strips into the caller's command stream. The edge output stays
// in storage and is consumed by the run pass in submission order.
export async function createMlaaStripBatch(device, { inputRowStride = 0, inputColumnStride = 1, stripStep = 5 } = {}) {
  if (![inputRowStride, inputColumnStride, stripStep].every(Number.isSafeInteger) ||
    inputRowStride < 0 || inputColumnStride < 1 || stripStep < 1) {
    throw new RangeError("MLAA strip input strides must be valid word counts");
  }
  const createPipeline = (code, entryPoint, constants) => device.createComputePipelineAsync({
    layout: "auto",
    compute: { module: device.createShaderModule({ code }), entryPoint, constants },
  });
  const [edges, runs] = await Promise.all([
    createPipeline(MLAA_STRIP_EDGES_WGSL, "classifyEdges", { inputRowStride, inputColumnStride, stripStep }),
    createPipeline(MLAA_STRIP_RUNS_WGSL, "scanRuns"),
  ]);
  return (encoder, { width, count, pixels, classified, descriptors, edgeParams, runParams }) => {
    if (!Number.isInteger(width) || width < 1 || width > 2048 || !Number.isInteger(count) || count < 1) {
      throw new RangeError("MLAA batches require 1–2048 pixels per row and at least one strip");
    }
    const lastInputWord = ((count - 1) * stripStep + 4) * (inputRowStride || width) + (width - 1) * inputColumnStride;
    if (lastInputWord >= pixels.size / 4) {
      throw new RangeError("MLAA strip input is missing the last neighbor row");
    }
    encodeMlaaPass(device, encoder, edges, [pixels, classified, edgeParams], [Math.ceil(width / 64), 4, count]);
    encodeMlaaPass(device, encoder, runs, [classified, descriptors, runParams], [4, count]);
  };
}

// Transpose a tile so both directional MLAA passes can scan contiguous rows.
export const MLAA_TRANSPOSE_TILE_WGSL = /* wgsl */ `
@group(0) @binding(0) var<storage, read> inputPixels: array<u32>;
@group(0) @binding(1) var<storage, read_write> outputPixels: array<u32>;
@group(0) @binding(2) var<uniform> size: vec2u;

@compute @workgroup_size(8, 8)
fn transposeTile(@builtin(global_invocation_id) id: vec3u) {
  if (any(id.xy >= size.yx)) {
    return;
  }
  outputPixels[id.y * size.y + id.x] = inputPixels[id.x * size.x + id.y];
}
`;

const MLAA_BLEND_KERNEL_WGSL = /* wgsl */ `
struct Span {
  first: u32,
  last: u32,
  firstWeight: u32,
  lastWeight: u32,
  rowA: u32,
  rowB: u32,
}

@group(0) @binding(0) var<storage, read_write> pixels: array<u32>;
override pixelRowStride: u32 = 0u;
override pixelColumnStride: u32 = 1u;

fn mixRgb(original: u32, other: u32, keep: u32) -> u32 {
  let shifts = vec3u(8u, 16u, 24u);
  let a = vec3i((vec3u(original) >> shifts) & vec3u(255u));
  let b = vec3i((vec3u(other) >> shifts) & vec3u(255u));
  let rgb = vec3u((b * 256 + (a - b) * i32(keep)) >> vec3u(8u));
  return (original & 255u) | (rgb.x << 8u) | (rgb.y << 16u) | (rgb.z << 24u);
}

${SPU_RECIPROCAL_WGSL}

// Positive, integral span lengths use the normal-number FREST/FI sequence.
// IEEE division can round the final fixed-point weight differently.
fn reciprocalSpanLength(length: u32) -> f32 {
  let word = bitcast<u32>(f32(length));
  return bitcast<f32>(spu_fi_lane(word, spu_frest_lane(word)));
}

fn blendSpan(span: Span, x: u32, width: u32, secondaryBlend: bool, secondarySource: u32, skipRow: u32, halo: ptr<function, vec2u>) {
    let mid = (span.first + span.last) / 2u;
    let start = select(span.first, mid, span.firstWeight == 0u);
    let end = select(span.last, mid, span.lastWeight == 0u);
    if (x < start || x > end) {
      return;
    }

    let reciprocal = reciprocalSpanLength(span.last - span.first + 1u);
    let slopeA = select(u32(f32(131072u - 2u * span.firstWeight) * reciprocal), 0u, span.firstWeight == 0u);
    let slopeB = select(u32(f32(131072u - 2u * span.lastWeight) * reciprocal), 0u, span.lastWeight == 0u);
    let oddMid = (mid & 1u) != 0u;
    var a = 65535u;
    var b = 65535u;
    if (x == mid && oddMid) {
      a -= slopeA >> 3u;
      b -= slopeB >> 3u;
    } else if (x <= mid && span.firstWeight != 0u) {
      a = span.firstWeight + (slopeA >> 1u) + (x - start) * slopeA;
      // The SPU clamps each lane after advancing to the next four pixels.
      if (x - start >= 4u) {
        a = min(a, 65535u);
      }
    } else if (x > mid && span.lastWeight != 0u) {
      b = 65535u - (x - (mid + 1u)) * slopeB - select(slopeB >> 1u, slopeB, oddMid);
    }
    let rowStride = select(pixelRowStride, width, pixelRowStride == 0u);
    let realA = span.rowA != 0xffffffffu;
    let realB = span.rowB != 0xffffffffu;
    let indexA = select(0u, span.rowA, realA) * rowStride + x * pixelColumnStride;
    let indexB = select(0u, span.rowB, realB) * rowStride + x * pixelColumnStride;
    // Wrapped neighbors can be modified by earlier spans inside this strip.
    // Retain their color and initialization flag without writing the framebuffer.
    if ((!realA || !realB) && (*halo).y == 0u) {
      *halo = vec2u(pixels[x * pixelColumnStride], 1u);
    }
    let pixelA = select((*halo).x, pixels[indexA], realA);
    let pixelB = select(select((*halo).x, pixels[indexB], realB), secondarySource, secondaryBlend);
    let keepA = select(a, b, secondaryBlend && x > mid);
    let mixedA = mixRgb(pixelA, pixelB, ((keepA & 65535u) >> 8u) + 1u);
    if (!realA) { (*halo).x = mixedA; }
    else if (span.rowA != skipRow) { pixels[indexA] = mixedA; }
    if (!secondaryBlend) {
      let mixedB = mixRgb(pixelB, pixelA, ((b & 65535u) >> 8u) + 1u);
      if (!realB) { (*halo).x = mixedB; }
      else if (span.rowB != skipRow) { pixels[indexB] = mixedB; }
    }
}
`;

export const MLAA_BLEND_SPANS_WGSL = /* wgsl */ `
${MLAA_BLEND_KERNEL_WGSL}
@group(0) @binding(1) var<storage, read> spans: array<Span>;
@group(0) @binding(2) var<uniform> params: vec2u;
override secondaryBlend: bool = false;

@compute @workgroup_size(64)
fn blendSpans(@builtin(global_invocation_id) id: vec3u) {
  if (id.x >= params.x) { return; }
  var halo = vec2u(0u);
  for (var i = 0u; i < params.y; i++) {
    let span = spans[i];
    let rowStride = select(pixelRowStride, params.x, pixelRowStride == 0u);
    let source = select(0u, span.rowB, span.rowB != 0xffffffffu) * rowStride + id.x * pixelColumnStride;
    blendSpan(span, id.x, params.x, secondaryBlend, pixels[source], 0xffffffffu, &halo);
  }
}
`;

const MLAA_BLEND_SPAN_BATCH_WGSL = /* wgsl */ `
${MLAA_BLEND_KERNEL_WGSL}
@group(0) @binding(1) var<storage, read> primary: array<Span>;
@group(0) @binding(2) var<storage, read> secondary: array<Span>;
@group(0) @binding(3) var<storage, read> primaryParams: array<vec2u>;
@group(0) @binding(4) var<storage, read> secondaryParams: array<vec2u>;
@group(0) @binding(5) var<storage, read> seamSpans: array<Span>;
@group(0) @binding(6) var<storage, read> seamParams: array<vec2u>;
@group(0) @binding(7) var<storage, read> seamHaloOrder: array<u32>;
override jobRows: u32 = 0u;
override seamStride: u32 = 0u;
override separateSeamOwners: bool = false;
override blendWorkgroupSize: u32 = 64u;
var<workgroup> stripParams: vec3u;
var<workgroup> sourceQuad: array<u32, 4>;
var<workgroup> seamCounts: vec2u;

fn blendSecondary(span: Span, lane: u32, width: u32, halo: ptr<function, array<vec2u, 32>>) {
  // The SPU retains the active lanes from its first source quad.
  storageBarrier();
  let mid = (span.first + span.last) / 2u;
  let start = select(span.first, mid, span.firstWeight == 0u);
  let rowStride = select(pixelRowStride, width, pixelRowStride == 0u);
  let reusesQuad = (lane & 3u) >= (start & 3u);
  let sourceColumn = (start & ~3u) | (lane & 3u);
  if ((lane & ~3u) == (start & 60u)) {
    var color = 0u;
    if (sourceColumn < width) {
      if (span.rowB == 0xffffffffu) {
        let wrapped = (*halo)[sourceColumn / 64u];
        color = select(pixels[sourceColumn * pixelColumnStride], wrapped.x, wrapped.y != 0u);
      } else {
        color = pixels[span.rowB * rowStride + sourceColumn * pixelColumnStride];
      }
    }
    sourceQuad[lane & 3u] = color;
  }
  workgroupBarrier();
  let source = sourceQuad[lane & 3u];
  workgroupBarrier();
  let first = span.first + ((lane - span.first) & 63u);
  let end = min(span.last + 1u, width);
  for (var x = first; x < end; x += 64u) {
    var sourceColor = source;
    if (!reusesQuad) {
      let sourceIndex = select(0u, span.rowB, span.rowB != 0xffffffffu) * rowStride + x * pixelColumnStride;
      let saved = (*halo)[x / 64u];
      sourceColor = select(pixels[sourceIndex], saved.x, span.rowB == 0xffffffffu && saved.y != 0u);
    }
    blendSpan(span, x, width, true, sourceColor, 0xffffffffu, &(*halo)[x / 64u]);
  }
}

// Primary spans only read their own column. Secondary spans reuse the
// matching lane of a source quad, so columns with different residues
// modulo four can run in separate workgroups.
@compute @workgroup_size(blendWorkgroupSize)
fn blendSpanBatch(@builtin(local_invocation_index) localLane: u32, @builtin(workgroup_id) group: vec3u) {
  let lane = localLane * (64u / blendWorkgroupSize) + group.x;
  let stripCount = arrayLength(&primaryParams);
  let primaryCapacity = arrayLength(&primary) / stripCount;
  let secondaryCapacity = arrayLength(&secondary) / stripCount;
  let seamCapacity = arrayLength(&seamSpans) / arrayLength(&seamParams);
  for (var strip = 0u; strip < stripCount; strip++) {
    let seam = seamStride != 0u && strip + 1u < stripCount && (strip + 1u) % max(seamStride, 1u) == 0u;
    let bothOwners = seam && separateSeamOwners;
    let seamIndex = strip / max(seamStride, 1u);
    if (localLane == 0u) {
      stripParams = vec3u(primaryParams[strip], secondaryParams[strip].y);
      seamCounts = vec2u(0u);
      if (bothOwners) {
        seamCounts = vec2u(seamParams[2u * seamIndex].y, seamParams[2u * seamIndex + 1u].y);
      }
    }
    let params = workgroupUniformLoad(&stripParams);
    let secondCounts = workgroupUniformLoad(&seamCounts);
    if (params.y == 0u && params.z == 0u && all(secondCounts == vec2u(0u))) { continue; }
    // Suppress the primary cross-row write to the preceding job's halo.
    let nextJob = strip + 1u < stripCount && jobRows != 0u && (strip + 1u) % max(jobRows, 1u) == 0u;
    let skipRow = select(0xffffffffu, strip, nextJob && !bothOwners);
    var halo: array<vec2u, 32>;
    let replaySeam = seam && (params.y != 0u || secondCounts.x != 0u ||
      (bothOwners && (params.z != 0u || secondCounts.y != 0u)));
    let readsPublishedHalo = bothOwners && (nextJob || (seamIndex < 32u &&
      (seamHaloOrder[0] & (1u << (seamIndex & 31u))) != 0u));
    var seamColors: array<vec3u, 32>;
    let rowStride = select(pixelRowStride, params.x, pixelRowStride == 0u);
    if (replaySeam) {
      for (var x = lane; x < params.x; x += 64u) {
        let pixel = strip * rowStride + x * pixelColumnStride;
        seamColors[x / 64u] = vec3u(pixels[pixel], pixels[pixel + rowStride], 0u);
      }
    }
    for (var phase = 0u; phase < select(1u, 2u, replaySeam); phase++) {
      if (phase == 1u) {
        // The second tile reads an earlier publication only when that halo was transferred before blending.
        for (var x = lane; x < params.x; x += 64u) {
          let pixel = strip * rowStride + x * pixelColumnStride;
          seamColors[x / 64u].z = pixels[pixel + rowStride];
          pixels[pixel] = seamColors[x / 64u].x;
          if (separateSeamOwners && !readsPublishedHalo) { pixels[pixel + rowStride] = seamColors[x / 64u].y; }
        }
      }
      let secondOwner = phase == 1u && separateSeamOwners;
      for (var i = 0u; i < select(params.y, secondCounts.x, secondOwner); i++) {
        var span = primary[strip * primaryCapacity + i];
        if (secondOwner) { span = seamSpans[2u * seamIndex * seamCapacity + i]; }
        let first = span.first + ((lane - span.first) & 63u);
        let end = min(span.last + 1u, params.x);
        for (var x = first; x < end; x += 64u) {
          blendSpan(span, x, params.x, false, 0u, skipRow, &halo[x / 64u]);
        }
      }
      if (bothOwners) {
        // Each tile blends its secondary spans before handing off its halo.
        for (var i = 0u; i < select(params.z, secondCounts.y, secondOwner); i++) {
          var span = secondary[strip * secondaryCapacity + i];
          if (secondOwner) { span = seamSpans[(2u * seamIndex + 1u) * seamCapacity + i]; }
          blendSecondary(span, lane, params.x, &halo);
        }
      }
    }
    if (replaySeam) {
      for (var x = lane; x < params.x; x += 64u) {
        pixels[(strip + 1u) * rowStride + x * pixelColumnStride] = seamColors[x / 64u].z;
      }
    }
    if (!bothOwners) {
      for (var i = 0u; i < params.z; i++) {
        blendSecondary(secondary[strip * secondaryCapacity + i], lane, params.x, &halo);
      }
    }
  }
}
`;

export async function createMlaaBlendPass(device, { secondary = false, pixelRowStride = 0, pixelColumnStride = 1 } = {}) {
  if (![pixelRowStride, pixelColumnStride].every(Number.isSafeInteger) || pixelRowStride < 0 || pixelColumnStride < 1) {
    throw new RangeError("MLAA blend strides must be valid word counts");
  }
  const pipeline = await device.createComputePipelineAsync({
    layout: "auto",
    compute: {
      module: device.createShaderModule({ code: MLAA_BLEND_SPANS_WGSL }),
      entryPoint: "blendSpans",
      constants: { secondaryBlend: Number(secondary), pixelRowStride, pixelColumnStride },
    },
  });
  return (encoder, { width, pixels, spans, params }) => {
    encodeMlaaPass(device, encoder, pipeline, [pixels, spans, params], [Math.ceil(width / 64)]);
  };
}

// Compact packed edge pairs in reverse scan order. The two lists feed the
// primary and secondary blends independently.
export const MLAA_COMPACT_SPANS_WGSL = /* wgsl */ `
struct Span {
  first: u32,
  last: u32,
  firstWeight: u32,
  lastWeight: u32,
  rowA: u32,
  rowB: u32,
}

struct EdgePair {
  endpoints: vec2u,
  weights: vec2u,
}

struct Strip {
  width: u32,
  pairCount: u32,
  rowA: u32,
  rowB: u32,
}

@group(0) @binding(0) var<storage, read> pairs: array<EdgePair>;
@group(0) @binding(1) var<storage, read_write> primary: array<Span>;
@group(0) @binding(2) var<storage, read_write> secondary: array<Span>;
@group(0) @binding(3) var<storage, read_write> primaryParams: array<vec2u>;
@group(0) @binding(4) var<storage, read_write> secondaryParams: array<vec2u>;
@group(0) @binding(5) var<storage, read> strips: array<Strip>;
override stripStride: u32 = 1u;

fn unpackPair(words: vec2u) -> vec4u {
  return vec4u(words.x >> 16u, words.x & 65535u, words.y >> 16u, words.y & 65535u);
}

fn validSpan(first: u32, last: u32) -> bool {
  return first <= last && last != 65535u;
}

@compute @workgroup_size(1)
fn compactSpans(@builtin(workgroup_id) id: vec3u) {
  let count = arrayLength(&strips);
  let slot = (id.x + 1u) * stripStride - 1u;
  let strip = strips[slot];
  let pairCapacity = arrayLength(&pairs) / count;
  let pairBase = slot * pairCapacity;
  let primaryBase = slot * (arrayLength(&primary) / count);
  let secondaryBase = slot * (arrayLength(&secondary) / count);
  var primaryCount = 0u;
  var secondaryCount = 0u;
  for (var remaining = min(strip.pairCount, pairCapacity); remaining > 0u; remaining -= 1u) {
    let pair = pairs[pairBase + remaining - 1u];
    let x = unpackPair(pair.endpoints);
    let w = unpackPair(pair.weights);
    let crossesA = validSpan(x.x, x.w);
    let crossesB = validSpan(x.z, x.y);
    if (crossesA) {
      primary[primaryBase + primaryCount] = Span(x.x / 4u, x.w / 4u, w.x, w.w, strip.rowA, strip.rowB);
      primaryCount += 1u;
    }
    if (crossesB) {
      primary[primaryBase + primaryCount] = Span(x.z / 4u, x.y / 4u, w.z, w.y, strip.rowB, strip.rowA);
      primaryCount += 1u;
    }
    if (!crossesA && !crossesB) {
      if (validSpan(x.x, x.y)) {
        secondary[secondaryBase + secondaryCount] = Span(x.x / 4u, x.y / 4u, w.x, w.y, strip.rowA, strip.rowB);
        secondaryCount += 1u;
      }
      if (validSpan(x.z, x.w)) {
        secondary[secondaryBase + secondaryCount] = Span(x.z / 4u, x.w / 4u, w.z, w.w, strip.rowB, strip.rowA);
        secondaryCount += 1u;
      }
    }
  }
  primaryParams[slot] = vec2u(strip.width, primaryCount);
  secondaryParams[slot] = vec2u(strip.width, secondaryCount);
}
`;

export async function createMlaaSpanCompactionPass(device, { stripStride = 1 } = {}) {
  const pipeline = await device.createComputePipelineAsync({
    layout: "auto",
    compute: { module: device.createShaderModule({ code: MLAA_COMPACT_SPANS_WGSL }), entryPoint: "compactSpans",
      constants: { stripStride } },
    label: "compactSpans",
  });
  return (encoder, { pairs, primary, secondary, primaryParams, secondaryParams, strip }) => {
    const count = strip.size / 16;
    const pairCapacity = pairs.size / (16 * count);
    if (!Number.isSafeInteger(count) || count < 1 || count > device.limits.maxComputeWorkgroupsPerDimension ||
      !Number.isSafeInteger(pairCapacity) || pairCapacity < 1 ||
      [primary, secondary].some(buffer => buffer.size % (24 * count) !== 0 || buffer.size < 48 * pairCapacity * count) ||
      primaryParams.size !== 8 * count || secondaryParams.size !== 8 * count) {
      throw new RangeError("MLAA span compaction requires two span slots per pair and separate counts per strip");
    }
    const workgroups = stripStride === 1 ? count : Math.floor((count - 1) / stripStride);
    encodeMlaaPass(device, encoder, pipeline, [pairs, primary, secondary, primaryParams, secondaryParams, strip], [workgroups]);
  };
}

const MLAA_PREPARE_SPU_STRIP_WGSL = /* wgsl */ `
${SPU_LEAF_STATE_WGSL}
${MLAA_BYTE_SWAP_WGSL}
${MLAA_CLASSIFY_PIXEL_WGSL}

struct StripInput {
  // Width, first pixel, row stride, column stride in packed guest pixels.
  geometry: vec4u,
  rowAddresses: vec4u,
  neighborAddress: u32,
  returnPc: u32,
  availableRows: u32,
}

@group(0) @binding(0) var<storage, read> pixels: array<u32>;
@group(0) @binding(1) var<storage, read_write> states: array<SpuContext>;
@group(0) @binding(2) var<storage, read> strips: array<StripInput>;
@group(0) @binding(3) var<storage, read> currentColors: array<u32>;
override classifyOnImport: bool = false;
override edgeThreshold: u32 = 256u;
override edgeThresholdScale: u32 = 0u;

fn stripPixel(index: u32) -> u32 {
  // The second scan sees the RGB written by the first blend and keeps the
  // edge flags that were classified before either blend.
  let pixel = (pixels[index] & 255u) | (currentColors[index] & 0xffffff00u);
  let color = rgb(pixel);
  let peak = max(color.x, max(color.y, color.z));
  let threshold = max(edgeThreshold, (peak * edgeThresholdScale) >> 8u);
  return select(pixel, (pixel & 0xffffff00u) | threshold, edgeThreshold < 256u);
}

@compute @workgroup_size(64)
fn prepareSpuStrip(@builtin(global_invocation_id) id: vec3u) {
  let strip = strips[id.z];
  let x = id.x * 4u;
  if (x >= strip.geometry.x) { return; }
  var address = strip.neighborAddress;
  if (id.y < 4u) { address = strip.rowAddresses[id.y]; }
  let lastRow = select(4u, strip.availableRows - 1u, strip.availableRows != 0u);
  let firstPixel = strip.geometry.y + min(id.y, lastRow) * strip.geometry.z + x * strip.geometry.w;
  let step = strip.geometry.w;
  var packed = vec4u(stripPixel(firstPixel), stripPixel(firstPixel + step), stripPixel(firstPixel + 2u * step), stripPixel(firstPixel + 3u * step));
  if (classifyOnImport && id.y < 4u && x + 4u < strip.geometry.x) {
    let next = strip.geometry.y + min(id.y + 1u, lastRow) * strip.geometry.z + x * step;
    for (var lane = 0u; lane < 4u; lane++) {
      packed[lane] = classifyPixel(packed[lane], stripPixel(firstPixel + (lane + 1u) * step), stripPixel(next + lane * step));
    }
  }
  states[id.z].ls[(address >> 4u) + id.x] = vec4u(swapBytes(packed.x), swapBytes(packed.y), swapBytes(packed.z), swapBytes(packed.w));
  if (id.x == 0u) {
    states[id.z].gpr[3u + id.y] = vec4u(address, 0u, 0u, 0u);
    if (id.y == 0u) {
      states[id.z].gpr[0u] = vec4u(strip.returnPc, 0u, 0u, 0u);
      states[id.z].gpr[8u] = vec4u(strip.geometry.x, 0u, 0u, 0u);
      if (classifyOnImport) {
        states[id.z].pc = strip.returnPc;
        states[id.z].status = 0u;
      }
    }
  }
}
`;

export async function createMlaaSpuStripInputPass(device, { classifyOnImport = false, edgeThreshold = 256, edgeThresholdScale = 0 } = {}) {
  if (!Number.isInteger(edgeThreshold) || edgeThreshold < 0 || edgeThreshold > 256 ||
    !Number.isInteger(edgeThresholdScale) || edgeThresholdScale < 0 || edgeThresholdScale > 256) {
    throw new RangeError("Invalid MLAA edge threshold parameters");
  }
  const pipeline = await device.createComputePipelineAsync({
    layout: "auto",
    compute: { module: device.createShaderModule({ code: MLAA_PREPARE_SPU_STRIP_WGSL }), entryPoint: "prepareSpuStrip",
      constants: { classifyOnImport: Number(classifyOnImport), edgeThreshold, edgeThresholdScale } },
    label: "prepareSpuStrip",
  });
  return (encoder, { width, pixels, state, strips, colors = pixels }) => {
    if (!Number.isInteger(width) || width < 4 || width % 4 !== 0) {
      throw new RangeError("SPU MLAA strip width must be a positive multiple of four");
    }
    const count = state.size / SPU_LEAF_STATE_BYTES;
    if (!Number.isSafeInteger(count) || count < 1 || count > device.limits.maxComputeWorkgroupsPerDimension || strips.size !== count * 48) {
      throw new RangeError("SPU MLAA strip batch requires one input record per state");
    }
    encodeMlaaPass(device, encoder, pipeline, [pixels, state, strips, colors], [Math.ceil(width / 256), 5, count]);
  };
}

const MLAA_RUN_INPUT_WGSL = /* wgsl */ `
struct RunInput {
  distanceRows: vec4u,
  candidateLists: vec4u,
  colorRows: vec4u,
  // Width, edge mask, and return PC.
  options: vec4u,
}
`;

const MLAA_PREPARE_SPU_RUNS_WGSL = /* wgsl */ `
${SPU_LEAF_STATE_WGSL}
${MLAA_RUN_INPUT_WGSL}

@group(0) @binding(0) var<storage, read_write> states: array<SpuContext>;
@group(0) @binding(1) var<storage, read> inputs: array<RunInput>;

@compute @workgroup_size(1)
fn prepareSpuRuns(@builtin(workgroup_id) id: vec3u) {
  let input = inputs[id.x];
  states[id.x].gpr[0u] = vec4u(input.options.z, 0u, 0u, 0u);
  for (var i = 0u; i < 4u; i++) {
    states[id.x].gpr[3u + i] = vec4u(input.distanceRows[i], 0u, 0u, 0u);
    states[id.x].gpr[7u + i] = vec4u(input.candidateLists[i], 0u, 0u, 0u);
    states[id.x].gpr[11u + i] = vec4u(input.colorRows[i], 0u, 0u, 0u);
  }
  states[id.x].gpr[15u] = vec4u(input.options.x, 0u, 0u, 0u);
  states[id.x].gpr[16u] = vec4u(input.options.y);
}
`;

export function createMlaaSpuRunInputPass(device) {
  return createSpuInputBatch(device, MLAA_PREPARE_SPU_RUNS_WGSL, "prepareSpuRuns", 64);
}

const MLAA_SCAN_SPU_RUNS_WGSL = /* wgsl */ `
${SPU_LEAF_STATE_WGSL}
@group(0) @binding(0) var<storage, read_write> states: array<SpuContext>;

@compute @workgroup_size(4)
fn scanSpuRuns(@builtin(local_invocation_index) row: u32, @builtin(workgroup_id) id: vec3u) {
  let distanceRow = states[id.x].gpr[3u + row].x / 16u;
  let start = states[id.x].gpr[7u + row].x;
  let colorRow = states[id.x].gpr[11u + row].x / 16u;
  let width = states[id.x].gpr[15u].x;
  let mask = states[id.x].gpr[16u].x;
  var runStart = 0u;
  var runs = 0u;
  for (var quad = 0u; quad < width / 4u; quad++) {
    let colors = states[id.x].ls[distanceRow + quad];
    var distances = colors & vec4u(0xffff0000u);
    var next = 0u;
    if (quad + 1u < width / 4u) { next = states[id.x].ls[distanceRow + quad + 1u].x; }
    for (var lane = 0u; lane < 4u; lane++) {
      let x = quad * 4u + lane;
      if ((colors[lane] & mask) == 0u) {
        distances[lane] |= 0xffffu;
        runStart = x + 1u;
      } else {
        let distance = x - runStart;
        distances[lane] |= distance;
        let successor = select(colors[(lane + 1u) & 3u], next, lane == 3u);
        if ((successor & mask) == 0u) {
          states[id.x].ls[start / 16u + runs][row] = ((runStart * 4u) << 16u) | distance;
          runs++;
        }
      }
    }
    states[id.x].ls[distanceRow + quad] = distances;
    states[id.x].ls[colorRow + quad] = colors;
  }
  states[id.x].gpr[3u + row].x = start + runs * 16u;
  if (row == 0u) { states[id.x].status = 0u; }
}
`;

const MLAA_REUSE_BOUNDARY_RUNS_WGSL = /* wgsl */ `
${SPU_LEAF_STATE_WGSL}
${MLAA_RUN_INPUT_WGSL}
@group(0) @binding(0) var<storage, read> source: array<SpuContext>;
@group(0) @binding(1) var<storage, read_write> boundary: array<SpuContext>;
@group(0) @binding(2) var<storage, read> sourceInputs: array<RunInput>;
@group(0) @binding(3) var<storage, read> boundaryInputs: array<RunInput>;
override firstSlot: u32;
override lastRow: u32;

@compute @workgroup_size(64)
fn reuseBoundaryRuns(@builtin(workgroup_id) group: vec3u, @builtin(local_invocation_index) lane: u32) {
  let context = group.x;
  let row = group.y;
  let physicalRow = min(firstSlot - 1u + context * 4u + row, lastRow);
  let sourceContext = physicalRow / 4u;
  let sourceRow = physicalRow % 4u;
  let input = sourceInputs[sourceContext];
  let output = boundaryInputs[context];
  let quads = output.options.x / 4u;
  let sourceColor = input.colorRows[sourceRow] / 16u;
  if (row == 4u) {
    for (var quad = lane; quad < quads; quad += 64u) {
      boundary[context].ls[0x11080u / 16u + quad] = source[sourceContext].ls[sourceColor + quad];
    }
    return;
  }

  let sourceDistance = input.distanceRows[sourceRow] / 16u;
  let boundaryDistance = output.distanceRows[row] / 16u;
  let boundaryColor = output.colorRows[row] / 16u;
  for (var quad = lane; quad < quads; quad += 64u) {
    boundary[context].ls[boundaryDistance + quad] = source[sourceContext].ls[sourceDistance + quad];
    boundary[context].ls[boundaryColor + quad] = source[sourceContext].ls[sourceColor + quad];
  }

  let sourceList = input.candidateLists[sourceRow] / 16u;
  let boundaryList = output.candidateLists[row] / 16u;
  let runCount = source[sourceContext].gpr[3u + sourceRow].x / 16u - sourceList;
  for (var run = lane; run < runCount; run += 64u) {
    boundary[context].ls[boundaryList + run][row] = source[sourceContext].ls[sourceList + run][sourceRow];
  }
  if (lane == 0u) {
    boundary[context].gpr[3u + row].x = output.candidateLists[row] + runCount * 16u;
    if (row == 0u) { boundary[context].status = 0u; }
  }
}
`;

const MLAA_PREPARE_SPU_SHAPE_WGSL = /* wgsl */ `
${SPU_LEAF_STATE_WGSL}

struct ShapeInput {
  rows: vec4u,
  lists: vec4u,
  counts: vec4u,
  neighbor: vec4u,
  orientation: u32,
  returnPc: u32,
}

@group(0) @binding(0) var<storage, read_write> states: array<SpuContext>;
@group(0) @binding(1) var<storage, read> inputs: array<ShapeInput>;
override runEndsInSeparateRegisters: bool = false;

@compute @workgroup_size(1)
fn prepareSpuShape(@builtin(workgroup_id) id: vec3u) {
  let input = inputs[id.x];
  // The run scan returns four list end offsets in the same order as its
  // list bases. Save them before assigning the shaper's first argument.
  states[id.x].gpr[17u] = states[id.x].gpr[3u];
  if (runEndsInSeparateRegisters) {
    states[id.x].gpr[17u] = vec4u(states[id.x].gpr[3u].x, states[id.x].gpr[4u].x,
      states[id.x].gpr[5u].x, states[id.x].gpr[6u].x);
  }
  states[id.x].gpr[0u] = vec4u(input.returnPc, 0u, 0u, 0u);
  for (var i = 0u; i < 4u; i++) {
    states[id.x].gpr[3u + i] = vec4u(input.rows[i], 0u, 0u, 0u);
    states[id.x].gpr[8u + i] = vec4u(input.lists[i], 0u, 0u, 0u);
    states[id.x].gpr[12u + i] = vec4u(input.counts[i], 0u, 0u, 0u);
  }
  states[id.x].gpr[7u] = input.neighbor;
  states[id.x].gpr[16u] = vec4u(input.orientation);
}
`;

export function createMlaaSpuShapeInputPass(device, runEndsInSeparateRegisters = false) {
  return createSpuInputBatch(device, MLAA_PREPARE_SPU_SHAPE_WGSL, "prepareSpuShape", 80, { runEndsInSeparateRegisters: Number(runEndsInSeparateRegisters) });
}

async function createSpuInputBatch(device, code, entryPoint, inputStride, constants) {
  const pipeline = await device.createComputePipelineAsync({
    label: entryPoint, layout: "auto",
    compute: { module: device.createShaderModule({ code }), entryPoint, constants },
  });
  return (encoder, { state, input }) => {
    const count = state.size / SPU_LEAF_STATE_BYTES;
    if (!Number.isSafeInteger(count) || count < 1 || count > device.limits.maxComputeWorkgroupsPerDimension || input.size !== count * inputStride) {
      throw new RangeError("SPU MLAA input batch requires one argument record per state");
    }
    encodeMlaaPass(device, encoder, pipeline, [state, input], [count]);
  };
}

const MLAA_PREPARE_SPU_PAIRING_WGSL = /* wgsl */ `
${SPU_LEAF_STATE_WGSL}

struct PairingInput {
  distanceRows: vec4u,
  // Candidate list, pair output, count word, and leaf return byte addresses.
  addresses: vec4u,
  orientation: u32,
  width: u32,
}

@group(0) @binding(0) var<storage, read_write> states: array<SpuContext>;
@group(0) @binding(1) var<storage, read> inputs: array<PairingInput>;

@compute @workgroup_size(1)
fn prepareSpuPairing(@builtin(workgroup_id) id: vec3u) {
  if (states[id.x].status != 0u) { return; }
  let input = inputs[id.x];
  let countQword = states[id.x].ls[input.addresses.z >> 4u];
  let lane = (input.addresses.z >> 2u) & 3u;
  let counts = vec4u(countQword[lane], countQword[(lane + 1u) & 3u],
    countQword[(lane + 2u) & 3u], countQword[(lane + 3u) & 3u]);
  let hasCandidates = (counts.x & 0xffffffu) != 0u;
  states[id.x].gpr[0u] = vec4u(input.addresses.w, 0u, 0u, 0u);
  for (var i = 0u; i < 4u; i++) {
    states[id.x].gpr[3u + i] = vec4u(input.distanceRows[i], 0u, 0u, 0u);
  }
  states[id.x].gpr[7u] = vec4u(input.addresses.x, 0u, 0u, 0u);
  states[id.x].gpr[8u] = vec4u(input.addresses.y, 0u, 0u, 0u);
  states[id.x].gpr[9u] = vec4u(input.orientation);
  states[id.x].gpr[10u] = counts;
  states[id.x].gpr[11u] = vec4u(input.width * 4u, 0u, 0u, 0u);
  states[id.x].pc = select(input.addresses.w, 0u, hasCandidates);
  if (!hasCandidates) {
    states[id.x].gpr[3u] = states[id.x].gpr[8u];
    states[id.x].cycles = 0u;
  }
}
`;

export function createMlaaSpuPairingInputPass(device) {
  return createSpuInputBatch(device, MLAA_PREPARE_SPU_PAIRING_WGSL, "prepareSpuPairing", 48);
}

const MLAA_EXPORT_SPU_PAIRS_WGSL = /* wgsl */ `
${SPU_LEAF_STATE_WGSL}

@group(0) @binding(0) var<storage, read> states: array<SpuContext>;
@group(0) @binding(1) var<storage, read_write> pairs: array<vec4u>;
@group(0) @binding(2) var<storage, read_write> strips: array<vec4u>;
// Byte offset of the pair list, width, and the two framebuffer row indices.
@group(0) @binding(3) var<storage, read> inputs: array<vec4u>;
override listsPerState: u32 = 1u;
override listSlot: u32 = 0u;

@compute @workgroup_size(64)
fn exportPairs(@builtin(global_invocation_id) id: vec3u) {
  let input = inputs[id.y];
  let start = input.x;
  let end = states[id.y].gpr[3].x;
  let count = (end - start) / 16u;
  let capacity = arrayLength(&pairs) / (arrayLength(&states) * listsPerState);
  let slot = id.y * listsPerState + listSlot;
  let valid = states[id.y].status == 0u && states[id.y].pc == (states[id.y].gpr[0].x & 0x3fffcu)
    && end >= start && end <= 0x40000u && ((start | end) & 15u) == 0u && count <= capacity;
  if (id.x == 0u) {
    strips[slot] = vec4u(input.y, select(0u, count, valid), input.zw);
  }
  if (valid && id.x < count) {
    pairs[slot * capacity + id.x] = states[id.y].ls[start / 16u + id.x];
  }
}
`;

export async function createMlaaSpuPairExportPass(device, { listsPerState = 1, listSlot = 0 } = {}) {
  if (!Number.isSafeInteger(listsPerState) || listsPerState < 1 ||
    !Number.isSafeInteger(listSlot) || listSlot < 0 || listSlot >= listsPerState) {
    throw new RangeError("Invalid SPU MLAA pair export slot");
  }
  const pipeline = await device.createComputePipelineAsync({
    label: "exportPairs", layout: "auto",
    compute: { module: device.createShaderModule({ code: MLAA_EXPORT_SPU_PAIRS_WGSL }), entryPoint: "exportPairs", constants: { listsPerState, listSlot } },
  });
  return (encoder, { state, pairs, strip, input }) => {
    const count = state.size / SPU_LEAF_STATE_BYTES;
    const capacity = pairs.size / (count * listsPerState * 16);
    if (!Number.isSafeInteger(count) || count < 1 || count > device.limits.maxComputeWorkgroupsPerDimension ||
      !Number.isSafeInteger(capacity) || capacity < 1 || input.size !== count * 16 || strip.size !== count * listsPerState * 16) {
      throw new RangeError("SPU MLAA pair export requires one input, strip record and pair range per state");
    }
    encodeMlaaPass(device, encoder, pipeline, [state, pairs, strip, input], [Math.ceil(capacity / 64), count]);
  };
}

export async function createMlaaSpanBlendBatch(device, { pixelRowStride = 0, pixelColumnStride = 1, jobRows = 0, tileColumns = 0,
  seamBuffers, seamStride = pixelRowStride === 1 ? tileColumns : 0, partitionBlend = false } = {}) {
  if (![pixelRowStride, pixelColumnStride].every(Number.isSafeInteger) || pixelRowStride < 0 || pixelColumnStride < 1) {
    throw new RangeError("MLAA blend strides must be valid word counts");
  }
  if (!Number.isInteger(jobRows) || jobRows < 0 || jobRows > 0xffffffff) {
    throw new RangeError("MLAA blend job height must be an unsigned row count");
  }
  const [compact, compactSeams, blend] = await Promise.all([
    createMlaaSpanCompactionPass(device),
    seamBuffers && createMlaaSpanCompactionPass(device, { stripStride: seamStride }),
    device.createComputePipelineAsync({
      label: "blendSpanBatch", layout: "auto",
      compute: {
        module: device.createShaderModule({ code: MLAA_BLEND_SPAN_BATCH_WGSL }),
        entryPoint: "blendSpanBatch",
        constants: { pixelRowStride, pixelColumnStride, jobRows, seamStride,
          separateSeamOwners: Number(Boolean(seamBuffers)), blendWorkgroupSize: partitionBlend ? 16 : 64 },
      },
    }),
  ]);
  return (encoder, buffers, prepareFirstOwner) => {
    const { width, pixels, primary, secondary, primaryParams, secondaryParams, seamHaloOrder } = buffers;
    if (!Number.isInteger(width) || width < 1 || width > 2048) throw new RangeError("MLAA blend width must be between 1 and 2048");
    if (seamBuffers) {
      compactSeams(encoder, buffers);
      const spanBytes = primary.size / (primaryParams.size / 8);
      for (let slot = seamStride - 1, seam = 0; slot + 1 < primaryParams.size / 8; slot += seamStride, seam++) {
        const firstList = 2 * seam;
        encoder.copyBufferToBuffer(primary, slot * spanBytes, seamBuffers.spans, firstList * spanBytes, spanBytes);
        encoder.copyBufferToBuffer(secondary, slot * spanBytes, seamBuffers.spans, (firstList + 1) * spanBytes, spanBytes);
        encoder.copyBufferToBuffer(primaryParams, slot * 8, seamBuffers.params, firstList * 8, 8);
        encoder.copyBufferToBuffer(secondaryParams, slot * 8, seamBuffers.params, (firstList + 1) * 8, 8);
      }
      prepareFirstOwner();
    }
    compact(encoder, buffers);
    encodeMlaaPass(device, encoder, blend, [pixels, primary, secondary, primaryParams, secondaryParams,
      seamBuffers?.spans ?? primary, seamBuffers?.params ?? primaryParams, seamHaloOrder ?? primaryParams],
      [partitionBlend ? 4 : 1]);
  };
}

export async function loadMlaaFramebufferKernels(url) {
  const response = await fetch(url);
  if (!response.ok) throw new Error(`MLAA framebuffer bundle request failed (${response.status})`);
  return parseMlaaFramebufferKernels(await response.json());
}

export async function createMlaaFramebufferProgram(device, { width, height, bundle, bufferUsage = globalThis.GPUBufferUsage }) {
  const directions = await createMlaaFramebufferDirections(device, { width, height, bundle, bufferUsage });
  let boundaryPairContexts = [];
  try {
    boundaryPairContexts = await createMlaaBoundaryPairContexts(device, {
      bundle, width, height, directions, bufferUsage, axes: bundle.boundaryPairAxes,
    });
    const pass = await createMlaaFramebufferPass(device, {
      width, height, kernels: bundle.kernels, directions, bufferUsage,
      edgeThreshold: 10, edgeThresholdScale: 89, outputAlpha: 0, boundaryPairContexts,
    });
    return {
      encode: pass.encode,
      destroy() {
        pass.destroy();
        for (const direction of directions) direction.destroy();
        for (const { context } of boundaryPairContexts) context.destroy();
      },
    };
  } catch (error) {
    for (const direction of directions) direction.destroy();
    for (const { context } of boundaryPairContexts) context.destroy();
    throw error;
  }
}

export async function startMlaaVerificationFrame(device, source, program) {
  const { width, height, format } = source;
  const size = { width, height };
  const texture = device.createTexture({ size, format, usage: GPUTextureUsage.COPY_DST | GPUTextureUsage.COPY_SRC });
  const bytesPerRow = Math.ceil(width * 4 / 256) * 256;
  const readback = device.createBuffer({ size: bytesPerRow * height, usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ });
  const release = () => {
    readback.destroy();
    texture.destroy();
  };
  try {
    const encoder = device.createCommandEncoder();
    program.encode(encoder, { texture: source }, { texture });
    encoder.copyTextureToBuffer({ texture }, { buffer: readback, bytesPerRow }, size);
    device.queue.submit([encoder.finish()]);
    const result = readback.mapAsync(GPUMapMode.READ).then(() => {
      const padded = new Uint32Array(readback.getMappedRange());
      const pixels = new Uint32Array(width * height);
      for (let row = 0; row < height; row++) {
        const offset = row * bytesPerRow / 4;
        pixels.set(padded.subarray(offset, offset + width), row * width);
      }
      return pixels;
    }).finally(release);
    return { result };
  } catch (error) {
    release();
    throw error;
  }
}

export function parseMlaaFramebufferKernels(bundle) {
  const pairWorkgroupSize = bundle?.kernels?.parallelPair?.workgroupSize ?? 1;
  const boundaryPairAxes = bundle?.boundaryPairAxes ?? [];
  if (bundle?.version !== 1 || bundle.kind !== "mlaa-framebuffer" ||
    !Array.isArray(boundaryPairAxes) || boundaryPairAxes.some(axis => axis !== 0 && axis !== 1) ||
    new Set(boundaryPairAxes).size !== boundaryPairAxes.length ||
    !Number.isInteger(pairWorkgroupSize) || pairWorkgroupSize < 1 || pairWorkgroupSize > 256 ||
    !/^[0-9a-f]{64}$/.test(bundle.programHash) ||
    !["edges", "runs", "shape", "pair"].every(stage => {
      const kernel = bundle.kernels?.[stage];
      return kernel?.batched === true && typeof kernel.wgsl === "string" && /^spu_leaf_[0-9a-f]+_batch$/.test(kernel.entryFnName);
    }) ||
    !Number.isSafeInteger(bundle.constantsAddress) || bundle.constantsAddress < 0 ||
    bundle.constantsAddress % 16 !== 0 || !Array.isArray(bundle.constants) ||
    !bundle.constants.length || bundle.constants.length % 4 !== 0 ||
    bundle.constantsAddress + bundle.constants.length * 4 > 0x40000 ||
    !bundle.constants.every(word => Number.isInteger(word) && word >= 0 && word <= 0xffffffff)) {
    throw new Error("Invalid offline MLAA framebuffer bundle");
  }
  return { kernels: bundle.kernels, programHash: bundle.programHash, constantsAddress: bundle.constantsAddress,
    constants: Uint32Array.from(bundle.constants), boundaryPairAxes };
}

export async function createMlaaFramebufferStateBuffer(device, { bundle, stripCount, bufferUsage = globalThis.GPUBufferUsage }) {
  const size = stripCount * SPU_LEAF_STATE_BYTES;
  if (!Number.isSafeInteger(stripCount) || stripCount < 1 || stripCount > device.limits.maxComputeWorkgroupsPerDimension ||
    size > device.limits.maxStorageBufferBindingSize || size > device.limits.maxBufferSize) {
    throw new RangeError("MLAA framebuffer state batch exceeds device limits");
  }
  const pipeline = await device.createComputePipelineAsync({ layout: "auto", compute: {
    entryPoint: "seedConstants",
    module: device.createShaderModule({ code: /* wgsl */ `
${SPU_LEAF_STATE_WGSL}
@group(0) @binding(0) var<storage, read_write> states: array<SpuContext>;
@group(0) @binding(1) var<storage, read> constants: array<vec4u>;
override constantsAddress: u32;

@compute @workgroup_size(64)
fn seedConstants(@builtin(global_invocation_id) id: vec3u) {
  if (id.x < arrayLength(&constants)) {
    states[id.y].ls[constantsAddress / 16u + id.x] = constants[id.x];
  }
}
` }),
    constants: { constantsAddress: bundle.constantsAddress },
  } });
  const { STORAGE, COPY_SRC, COPY_DST } = bufferUsage;
  const state = device.createBuffer({ size, usage: STORAGE | COPY_SRC });
  const constants = device.createBuffer({ size: bundle.constants.byteLength, usage: STORAGE | COPY_DST });
  device.queue.writeBuffer(constants, 0, bundle.constants);
  const encoder = device.createCommandEncoder();
  encodeMlaaPass(device, encoder, pipeline, [state, constants], [Math.ceil(bundle.constants.length / 256), stripCount]);
  device.queue.submit([encoder.finish()]);
  constants.destroy();
  return state;
}

// One direction uses four scan rows plus a neighbor row per SPU context.
// The local-store regions mirror the SDK ABI and are reused by each strip.
export async function createMlaaFramebufferDirection(device, {
  bundle, width, firstPixels, pixelRows, pixelRowStride, pixelColumnStride,
  candidateLists, availableRows, edgeMask, orientation, jobRows = 0, tileColumns = 0, readSeamSpans = false,
  bufferUsage = globalThis.GPUBufferUsage,
}) {
  const stripCount = firstPixels.length;
  const listsPerState = candidateLists ? 1 : 4;
  if (pixelRows.length !== stripCount || pixelRows.some(rows => rows.length !== listsPerState + 1) ||
    !Number.isSafeInteger(width) || width < 4 || width > 1280 || width % 4 !== 0 ||
    (candidateLists && (candidateLists.length !== stripCount || candidateLists.some(index => !Number.isSafeInteger(index) || index < 0 || index > 3))) ||
    (availableRows && (availableRows.length !== stripCount || availableRows.some(count => !Number.isSafeInteger(count) || count < 1 || count > 5)))) {
    throw new RangeError("Invalid MLAA framebuffer direction geometry");
  }
  const state = await createMlaaFramebufferStateBuffer(device, { bundle, stripCount, bufferUsage });
  const { STORAGE, COPY_SRC, COPY_DST } = bufferUsage;
  const owned = [state];
  const storage = (size, extraUsage = 0) => {
    const buffer = device.createBuffer({ size, usage: STORAGE | COPY_DST | extraUsage });
    owned.push(buffer);
    return buffer;
  };
  const records = (words, record, count = stripCount) => {
    const data = new Uint32Array(count * words);
    for (let i = 0; i < count; i++) data.set(record(i), i * words);
    const buffer = storage(data.byteLength);
    device.queue.writeBuffer(buffer, 0, data);
    return buffer;
  };

  const rows = [0xc080, 0xd480, 0xe880, 0xfc80, 0x11080];
  const colorRows = [0x1c480, 0x1d880, 0x1ec80, 0x20080];
  const lists = [0x2a0b0, 0x22880, 0x25090, 0x278a0];
  const counts = [0x2c8cc, 0x2c8d0, 0x2c8d4, 0x2c8d8];
  const pairsAddress = 0x2c8e0;
  const capacity = 640;
  const slots = stripCount * listsPerState;
  const preparePairNeighbors = bundle.kernels.parallelPair?.preparedPairNeighbors === true;
  const seamStride = preparePairNeighbors ? tileColumns || (jobRows % 4 === 0 ? jobRows : 0) : 0;
  const seams = seamStride ? Math.floor((slots - 1) / seamStride) : 0;
  const seamUsage = readSeamSpans ? COPY_SRC : 0;
  const seamBuffers = seams ? { spans: storage(seams * capacity * 96, seamUsage), params: storage(seams * 16, seamUsage) } : undefined;
  const pairOrder = bundle.kernels.parallelPair?.orderedJobs ? storage(slots * (MLAA_PAIR_JOB_BUCKETS + 1) * 4) : undefined;
  const pairInput = (strip, slot) => {
    const list = candidateLists?.[strip] ?? slot;
    const wrapRight = bundle.kernels.parallelPair?.wrapRightPairing && pixelRowStride === 1 && stripCount > 1 && strip + 1 === stripCount && slot === 3;
    const seamEdge = seamStride && slot === 3 && ((strip + 1) * 4) % seamStride === 0;
    const distanceRows = bundle.kernels.parallelPair?.crossStripPairing && slot === 3 && (strip + 1 < stripCount || wrapRight)
      ? [seamEdge ? 0x16080 : rows[2], rows[3], 0x13880, 0x14c80] : rows.slice(0, 4);
    return [...distanceRows, lists[list], pairsAddress, counts[list], 0x4f00,
      orientation, width, pixelRows[strip][slot], wrapRight ? 0xffffffff : pixelRows[strip][slot + 1]];
  };
  const pairJobs = Array.from({ length: listsPerState }, (_, slot) => ({
    pair: records(12, i => pairInput(i, slot)),
    export: records(4, i => [pairsAddress, ...pairInput(i, slot).slice(9)]),
  }));
  return {
    width, state, pixelRowStride, pixelColumnStride, pairJobs, jobRows, tileColumns, seamStride, preparePairNeighbors, seamBuffers, pairOrder,
    pairs: storage(slots * capacity * 16, COPY_SRC),
    strip: storage(slots * 16, COPY_SRC),
    primary: storage(slots * capacity * 48, COPY_SRC),
    secondary: storage(slots * capacity * 48, COPY_SRC),
    primaryParams: storage(slots * 8, COPY_SRC),
    secondaryParams: storage(slots * 8, COPY_SRC),
    arguments: {
      edges: records(12, i => [width, firstPixels[i], pixelRowStride, pixelColumnStride, ...rows, 0x43f0, availableRows?.[i] ?? 5, 0]),
      runs: records(16, () => [...rows.slice(0, 4), ...lists, ...colorRows, width, edgeMask, 0x4050, 0]),
      shape: records(20, () => [...colorRows, ...lists, ...counts, rows[3], 0, 0, 0, orientation, 0x58c0, 0, 0]),
      pairBatch: records(12, index => pairInput(Math.floor(index / listsPerState), index % listsPerState), slots),
    },
    destroy() {
      for (const buffer of owned) buffer.destroy();
    },
  };
}

export async function createMlaaFramebufferDirections(device, { bundle, width, height, bufferUsage, sharedEdges = true,
  horizontalJobRows = width === 1280 && height === 720 ? 144 : 0, readSeamSpans = false }) {
  return Promise.all([
    { scanWidth: height, rowCount: width, pixelRowStride: 1, pixelColumnStride: width, edgeMask: 0x80000000, orientation: 1 },
    { scanWidth: width, rowCount: height, pixelRowStride: width, pixelColumnStride: 1,
      edgeMask: sharedEdges ? 0x40000000 : 0x80000000, orientation: sharedEdges ? 0 : 1, jobRows: horizontalJobRows },
  ].map(({ scanWidth, rowCount, pixelRowStride, pixelColumnStride, edgeMask, orientation, jobRows }) => {
    const starts = Array.from({ length: Math.ceil(rowCount / 4) }, (_, index) => index * 4);
    return createMlaaFramebufferDirection(device, {
      bundle, width: scanWidth, pixelRowStride, pixelColumnStride, edgeMask, orientation, jobRows, bufferUsage, readSeamSpans,
      tileColumns: sharedEdges && pixelRowStride === 1 && width === 1280 && height === 720 ? 512 : 0,
      firstPixels: starts.map(row => row * pixelRowStride),
      pixelRows: starts.map(row => Array.from({ length: 5 }, (_, offset) => Math.min(row + offset, rowCount - 1))),
      availableRows: starts.map(row => Math.min(5, rowCount - row)),
    });
  }));
}

export async function createMlaaBoundaryPairContexts(device, {
  bundle, width, height, directions, bufferUsage, axes = [], sharedEdges = true,
}) {
  const contexts = [];
  try {
    for (const axis of axes) {
      const vertical = axis === 0;
      const rowCount = vertical ? width : height;
      const firstSlot = vertical ? 2 : 4;
      const direction = directions[axis];
      if (!direction) throw new Error("MLAA boundary context requires its scan direction");
      const rows = Array.from({ length: Math.floor((rowCount - firstSlot + 2) / 4) }, (_, index) => firstSlot + index * 4);
      if (!rows.length) continue;
      const context = await createMlaaFramebufferDirection(device, {
        bundle, width: direction.width, pixelRowStride: direction.pixelRowStride, pixelColumnStride: direction.pixelColumnStride,
        edgeMask: vertical || !sharedEdges ? 0x80000000 : 0x40000000, orientation: Number(vertical || !sharedEdges), bufferUsage,
        firstPixels: rows.map(row => (row - 1) * direction.pixelRowStride), pixelRows: rows.map(row => [row, row + 1]),
        candidateLists: rows.map(() => 1), availableRows: rows.map(row => Math.min(5, rowCount - row + 1)),
      });
      contexts.push({ direction, context, firstSlot, rowCount });
    }
    return contexts;
  } catch (error) {
    for (const { context } of contexts) context.destroy();
    throw error;
  }
}

// The renderer supplies the offline leaf shaders, strip arguments and
// persistent scratch buffers. All stages share its device and command stream.
const MLAA_PREPARE_PAIR_NEIGHBORS_WGSL = /* wgsl */ `
${SPU_LEAF_STATE_WGSL}
${MLAA_BYTE_SWAP_WGSL}
@group(0) @binding(0) var<storage, read_write> states: array<SpuContext>;
@group(0) @binding(1) var<storage, read> classified: array<u32>;
override width: u32;
override wrapRight: bool;
override tileColumns: u32;
override jobRows: u32;
override secondOwner: bool = false;

@compute @workgroup_size(64)
fn preparePairNeighbors(@builtin(global_invocation_id) id: vec3u) {
  let quad = id.x;
  let strip = id.y;
  if (quad >= width / 4u) { return; }
  let horizontalSeam = jobRows != 0u && ((strip + 1u) * 4u) % max(jobRows, 1u) == 0u && strip + 1u < arrayLength(&states);
  if (horizontalSeam) {
    let color = states[strip].ls[0x20080u / 16u + quad];
    let distance = states[strip].ls[0xe880u / 16u + quad];
    let next = states[strip + 1u].ls[0xc080u / 16u + quad];
    let following = states[strip + 1u].ls[0xd480u / 16u + quad];
    // The following job uses the preceding row's saved colors. The preceding
    // job reads the next rows before their edge flags and runs are ready.
    states[strip].ls[0x16080u / 16u + quad] = select(color, distance, secondOwner);
    states[strip].ls[0x13880u / 16u + quad] = select(next, (next & vec4u(0x00ff0000u)) | vec4u(0xffffu), secondOwner);
    states[strip].ls[0x14c80u / 16u + quad] = select(following, (following & vec4u(0x00ff0000u)) | vec4u(0xffffu), secondOwner);
    return;
  }
  if (secondOwner) {
    if (tileColumns == 0u || (strip + 1u) % max(tileColumns / 4u, 1u) != 0u ||
        strip + 1u >= arrayLength(&states)) { return; }
    let source = (quad * 4u) * 1280u + (strip + 1u) * 4u;
    let right = vec4u(classified[source], classified[source + 1280u], classified[source + 2560u], classified[source + 3840u]);
    let left = states[strip].ls[0xfc80u / 16u + quad];
    states[strip].ls[0x16080u / 16u + quad] = (left & vec4u(0x7fff0000u)) | vec4u(0xffffu);
    states[strip].ls[0x14c80u / 16u + quad] = vec4u(swapBytes(right.x), swapBytes(right.y), swapBytes(right.z), swapBytes(right.w));
    return;
  }
  if (tileColumns != 0u && ((strip + 1u) * 4u) % max(tileColumns, 1u) == 0u) {
    let x = (strip + 1u) * 4u - 1u;
    let source = quad * 4u * 1280u + x;
    let pixel = vec4u(classified[source], classified[source + 1280u], classified[source + 2560u], classified[source + 3840u]);
    // At an SDK tile boundary the preceding input is the unshaped column.
    states[strip].ls[0x16080u / 16u + quad] = vec4u(swapBytes(pixel.x), swapBytes(pixel.y), swapBytes(pixel.z), swapBytes(pixel.w));
  }
  if (strip + 1u < arrayLength(&states)) {
    states[strip].ls[0x13880u / 16u + quad] = states[strip + 1u].ls[0xc080u / 16u + quad];
    states[strip].ls[0x14c80u / 16u + quad] = states[strip + 1u].ls[0xd480u / 16u + quad];
  } else if (wrapRight && strip > 0u) {
    // The captured final vertical strip borrows colors from the left edge
    // and keeps the distance row from six columns earlier in local store.
    let left = states[0u].ls[0xc080u / 16u + quad];
    let positions = vec4u(quad * 4u) + vec4u(0u, 1u, 2u, 3u);
    states[strip].ls[0x13880u / 16u + quad] = (left & vec4u(0x7fff0000u)) | vec4u(0x80000000u) | positions;
    let previous = states[strip - 1u].ls[0xd480u / 16u + quad];
    // The guest revisits this local-store row after the distances have
    // overwritten its low color bytes.
    let intensity = ((previous & vec4u(255u)) + ((previous >> vec4u(8u)) & vec4u(255u))
      + ((previous >> vec4u(16u)) & vec4u(255u))) >> vec4u(4u);
    states[strip].ls[0x14c80u / 16u + quad] = (previous & vec4u(0xc0ffffffu)) | (intensity << vec4u(24u));
  }
}
`;

export async function createMlaaFramebufferPass(device, { width, height, kernels, directions, bufferUsage = globalThis.GPUBufferUsage,
  edgeThreshold, edgeThresholdScale, outputAlpha, classifyBeforeBlend = false, sharedEdges = true, refreshStripColors = true,
  partitionBlend = true, boundaryPairContexts = [], copyBoundaryPairBuffers = false, rescanBoundaryRows = false,
  publishedSeamHalos = 0,
  hleRunScan = kernels.parallelPair?.preparedPairNeighbors === true && directions.every(direction => direction.arguments.pairBatch) }) {
  if (!directions.length || directions.some(({ width }) => !Number.isSafeInteger(width) || width < 4 || width % 4 !== 0)) {
    throw new RangeError("MLAA framebuffer pass requires aligned strip widths");
  }
  const serialDirections = directions.filter(direction => !kernels.parallelPair || !direction.arguments.pairBatch);
  const needsSerialPairing = serialDirections.length > 0;
  const [transfer, prepareEdges, prepareRuns, prepareShapes, preparePairs, runs, shape, pair] = await Promise.all([
    createMlaaSurfaceTransfer(device, { width, height, bufferUsage, outputAlpha }),
    createMlaaSpuStripInputPass(device, sharedEdges ? {} : { classifyOnImport: true, edgeThreshold, edgeThresholdScale }),
    createMlaaSpuRunInputPass(device),
    createMlaaSpuShapeInputPass(device, hleRunScan),
    needsSerialPairing && createMlaaSpuPairingInputPass(device),
    hleRunScan ? device.createComputePipelineAsync({ label: "scanSpuRuns", layout: "auto", compute: {
      module: device.createShaderModule({ code: MLAA_SCAN_SPU_RUNS_WGSL }), entryPoint: "scanSpuRuns",
    } }) : createMlaaSpuLeafPass(device, kernels.runs),
    createMlaaSpuLeafPass(device, kernels.shape),
    needsSerialPairing && createMlaaSpuLeafPass(device, kernels.pair),
  ]);
  const classifier = sharedEdges && await createMlaaFrameClassifier(device, { width, height, edgeThreshold, edgeThresholdScale, bufferUsage });
  const blends = await Promise.all(directions.map(direction => createMlaaSpanBlendBatch(device, { ...direction, partitionBlend })));
  const pairShader = serialDirections.length < directions.length &&
    device.createShaderModule({ code: kernels.parallelPair.wgsl });
  if (boundaryPairContexts.length && (!pairShader || kernels.parallelPair.diagnostics)) {
    throw new Error("Boundary pair contexts require the parallel pairing pipeline");
  }
  const boundaryByDirection = new Map(boundaryPairContexts.map(config => [config.direction, config]));
  const pairPipeline = constants => device.createComputePipelineAsync({
    label: "mlaa_pair_jobs", layout: "auto",
    compute: { module: pairShader, entryPoint: kernels.parallelPair.entryFnName, constants },
  });
  const uniformPair = pairShader && kernels.parallelPair.dispatchUniform;
  // A single pipeline can serve the full dispatch, ordered jobs and sparse seam
  // jobs. The parameter buffers are immutable for the lifetime of the pass.
  const sharedPairPipeline = uniformPair && pairPipeline();
  const pairParameters = [];
  const pairDispatch = async (constants = {}) => {
    if (!sharedPairPipeline) return { pipeline: await pairPipeline(constants) };
    const pipeline = await sharedPairPipeline;
    const { jobOffset = 0, jobStride = 1, jobCount = 0xffffffff, orderedDispatch = 0 } = constants;
    const parameters = device.createBuffer({ size: 16, usage: bufferUsage.UNIFORM | bufferUsage.COPY_DST });
    device.queue.writeBuffer(parameters, 0, Uint32Array.of(jobOffset, jobStride, jobCount, orderedDispatch));
    pairParameters.push(parameters);
    return { pipeline, parameters };
  };
  const encodePairDispatch = (encoder, { pipeline, parameters }, bindings, groups) => {
    if (parameters) bindings.push(parameters);
    encodeMlaaPass(device, encoder, pipeline, bindings, groups);
  };
  const canOrderPairs = pairShader && kernels.parallelPair.orderedJobs && directions.some(direction => direction.pairOrder);
  const mergeModule = boundaryPairContexts.length && !copyBoundaryPairBuffers &&
    device.createShaderModule({ code: MLAA_MERGE_BOUNDARY_PAIRS_WGSL });
  const reuseModule = boundaryPairContexts.length && hleRunScan && sharedEdges && !rescanBoundaryRows &&
    device.createShaderModule({ code: MLAA_REUSE_BOUNDARY_RUNS_WGSL });
  const [parallelPair, seamPair, orderedPair, orderPairs, boundaryMerges, boundaryReuse] = await Promise.all([
    pairShader && pairDispatch(),
    Promise.all(directions.map(direction => direction.seamBuffers && kernels.parallelPair?.sparseJobs &&
      pairDispatch({ jobOffset: direction.seamStride - 1, jobStride: direction.seamStride,
        jobCount: direction.seamBuffers.params.size / 16 }))),
    canOrderPairs && pairDispatch({ orderedDispatch: 1 }),
    canOrderPairs && device.createComputePipelineAsync({
      label: "orderPairJobs", layout: "auto",
      compute: { module: device.createShaderModule({ code: MLAA_PAIR_JOB_ORDER_WGSL }), entryPoint: "orderPairJobs" },
    }),
    Promise.all(directions.map(direction => {
      const boundary = boundaryByDirection.get(direction);
      return boundary && mergeModule && device.createComputePipelineAsync({
        label: "mergeBoundaryPairs", layout: "auto",
        compute: { module: mergeModule, entryPoint: "mergeBoundaryPairs", constants: { firstSlot: boundary.firstSlot } },
      });
    })),
    Promise.all(directions.map(direction => {
      const boundary = boundaryByDirection.get(direction);
      return boundary && reuseModule && device.createComputePipelineAsync({
        label: "reuseBoundaryRuns", layout: "auto",
        compute: { module: reuseModule, entryPoint: "reuseBoundaryRuns",
          constants: { firstSlot: boundary.firstSlot, lastRow: boundary.rowCount - 1 } },
      });
    })),
  ]);
  const pairNeighbors = (direction, secondOwner) =>
    device.createComputePipelineAsync({
      label: "preparePairNeighbors", layout: "auto", compute: {
        module: device.createShaderModule({ code: MLAA_PREPARE_PAIR_NEIGHBORS_WGSL }), entryPoint: "preparePairNeighbors",
        constants: { width: direction.width, wrapRight: Number(direction.pixelRowStride === 1), tileColumns: direction.tileColumns ?? 0,
          jobRows: direction.tileColumns ? 0 : direction.seamStride,
          secondOwner: Number(secondOwner) },
      },
    });
  const [firstOwnerNeighbors, secondOwnerNeighbors] = await Promise.all([
    Promise.all(directions.map(direction => direction.preparePairNeighbors && pairNeighbors(direction, false))),
    Promise.all(directions.map(direction => direction.seamBuffers && pairNeighbors(direction, true))),
  ]);
  const exportPasses = new Map();
  for (const count of new Set(serialDirections.map(direction => direction.pairJobs?.length ?? 1))) {
    exportPasses.set(count, await Promise.all(Array.from({ length: count }, (_, listSlot) =>
      createMlaaSpuPairExportPass(device, { listsPerState: count, listSlot }))));
  }
  let defaultSeamHaloOrder;
  if (directions.some(direction => direction.seamBuffers)) {
    defaultSeamHaloOrder = device.createBuffer({ size: 4, usage: bufferUsage.STORAGE | bufferUsage.COPY_DST });
    device.queue.writeBuffer(defaultSeamHaloOrder, 0, Uint32Array.of(publishedSeamHalos));
  }
  const pairDiagnostics = directions.map(({ arguments: { pairBatch } }) => {
    if (!kernels.parallelPair?.diagnostics || !pairBatch) return null;
    const jobs = pairBatch.size / 48;
    return device.createBuffer({ size: jobs * 16,
      usage: bufferUsage.STORAGE | bufferUsage.COPY_SRC | bufferUsage.COPY_DST });
  });
  return {
    pairDiagnostics,
    encode(encoder, source, destination, { seamHaloOrder = defaultSeamHaloOrder } = {}) {
      transfer.read(encoder, source);
      if (classifier) classifier.encode(encoder, transfer.pixels);
      const classify = direction => prepareEdges(encoder, {
        width: direction.width, pixels: classifier ? classifier.classified : transfer.pixels, state: direction.state, strips: direction.arguments.edges,
        colors: refreshStripColors ? transfer.pixels : undefined,
      });
      const scanRuns = direction => {
        const { state, arguments: args } = direction;
        prepareRuns(encoder, { state, input: args.runs });
        if (hleRunScan) encodeMlaaPass(device, encoder, runs, [state], [state.size / SPU_LEAF_STATE_BYTES]);
        else runs(encoder, state);
      };
      const shapeCandidates = direction => {
        const { state, arguments: args } = direction;
        prepareShapes(encoder, { state, input: args.shape });
        shape(encoder, state);
      };
      if (classifyBeforeBlend) {
        directions.forEach(classify);
        if (!reuseModule) {
          for (const { context } of boundaryPairContexts) classify(context);
        }
      }
      for (const [index, direction] of directions.entries()) {
        const { state, arguments: args, pairs, strip } = direction;
        if (!classifyBeforeBlend) classify(direction);
        scanRuns(direction);
        const boundary = boundaryByDirection.get(direction);
        if (boundaryReuse[index]) {
          const { context } = boundary;
          encodeMlaaPass(device, encoder, boundaryReuse[index], [state, context.state, args.runs, context.arguments.runs],
            [context.strip.size / 16, 5]);
        }
        shapeCandidates(direction);
        const prepareNeighbors = pipeline => {
          if (pipeline) encodeMlaaPass(device, encoder, pipeline, [state, classifier ? classifier.classified : transfer.pixels],
            [Math.ceil(direction.width / 256), state.size / SPU_LEAF_STATE_BYTES]);
        };
        if (pairDiagnostics[index]) encoder.clearBuffer(pairDiagnostics[index]);
        const encodePairs = seamOnly => {
          if (parallelPair && args.pairBatch) {
            const sparseDispatch = seamOnly && seamPair[index];
            const jobs = sparseDispatch ? direction.seamBuffers.params.size / 16 : args.pairBatch.size / 48;
            const workgroupSize = kernels.parallelPair.workgroupSize ?? 1;
            const reorder = !sparseDispatch && orderPairs && direction.pairOrder;
            if (reorder) encodeMlaaPass(device, encoder, orderPairs, [state, args.pairBatch, direction.pairOrder], [1]);
            const bindings = [state, args.pairBatch, pairs, strip];
            if (kernels.parallelPair.orderedJobs) bindings.push(direction.pairOrder ?? args.pairBatch);
            if (pairDiagnostics[index]) bindings.push(pairDiagnostics[index]);
            encodePairDispatch(encoder, sparseDispatch || (reorder ? orderedPair : parallelPair), bindings,
              [Math.ceil(jobs / workgroupSize)]);
            return;
          }
          const jobs = direction.pairJobs ?? [args];
          const exports = exportPasses.get(jobs.length);
          for (const [slot, job] of jobs.entries()) {
            preparePairs(encoder, { state, input: job.pair });
            pair(encoder, state);
            exports[slot](encoder, { state, pairs, strip, input: job.export });
          }
        };
        if (boundary) {
          const { context } = boundary;
          if (!boundaryReuse[index]) {
            if (!classifyBeforeBlend) classify(context);
            scanRuns(context);
          }
          shapeCandidates(context);
          const bindings = [context.state, context.arguments.pairBatch, context.pairs, context.strip];
          if (kernels.parallelPair.orderedJobs) bindings.push(context.arguments.pairBatch);
          const jobs = context.strip.size / 16;
          encodePairDispatch(encoder, parallelPair, bindings, [Math.ceil(jobs / (kernels.parallelPair.workgroupSize ?? 1))]);
        }
        const mergeBoundary = () => {
          if (!boundary) return;
          const { context, firstSlot } = boundary;
          const jobs = context.strip.size / 16;
          if (boundaryMerges[index]) {
            encodeMlaaPass(device, encoder, boundaryMerges[index], [context.pairs, context.strip, pairs, strip], [jobs]);
          } else {
            const pairBytes = context.pairs.size / jobs;
            for (let job = 0; job < jobs; job++) {
              const slot = firstSlot + job * 4;
              encoder.copyBufferToBuffer(context.pairs, job * pairBytes, pairs, slot * pairBytes, pairBytes);
              encoder.copyBufferToBuffer(context.strip, job * 16, strip, slot * 16, 16);
            }
          }
        };
        const prepareFirstOwner = () => {
          prepareNeighbors(firstOwnerNeighbors[index]);
          encodePairs(false);
          mergeBoundary();
        };
        prepareNeighbors(firstOwnerNeighbors[index]);
        prepareNeighbors(secondOwnerNeighbors[index]);
        encodePairs(Boolean(secondOwnerNeighbors[index]));
        mergeBoundary();
        blends[index](encoder, { ...direction, pixels: transfer.pixels, seamHaloOrder }, prepareFirstOwner);
      }
      transfer.write(encoder, destination);
    },
    destroy() {
      transfer.destroy();
      if (classifier) classifier.classified.destroy();
      defaultSeamHaloOrder?.destroy();
      for (const buffer of pairParameters) buffer.destroy();
      for (const buffer of pairDiagnostics) buffer?.destroy();
    },
  };
}
