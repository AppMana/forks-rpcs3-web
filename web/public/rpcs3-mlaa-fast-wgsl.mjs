// Fast, game-agnostic 2-pass WebGPU MLAA (Edge Detect compute + Neighborhood Blend fragment).
// Matches Sony's cellMlaa edge threshold and blend alpha conventions without lifting
// sequential SPU strip-pairing loops onto the GPU.

const MLAA_EDGE_DETECT_WGSL = /* wgsl */ `
@group(0) @binding(0) var sourceTex: texture_2d<f32>;
@group(0) @binding(1) var<storage, read_write> edges: array<u32>;

override width: u32;
override height: u32;
override edgeThreshold: u32 = 10u;
override edgeThresholdScale: u32 = 89u;

fn loadRgb(coord: vec2<i32>) -> vec3<u32> {
  let clamped = clamp(coord, vec2<i32>(0), vec2<i32>(i32(width) - 1, i32(height) - 1));
  let c = textureLoad(sourceTex, clamped, 0);
  // WebGPU BGRA8Unorm textureLoad returns RGBA in [0, 1].
  return vec3<u32>(round(clamp(c.rgb, vec3<f32>(0.0), vec3<f32>(1.0)) * 255.0));
}

fn pixelThreshold(color: vec3<u32>) -> u32 {
  let peak = max(color.r, max(color.g, color.b));
  return max(edgeThreshold, (peak * edgeThresholdScale) >> 8u);
}

fn isEdge(a: vec3<u32>, ta: u32, b: vec3<u32>, tb: u32) -> bool {
  let delta = max(a, b) - min(a, b);
  return any(delta >= vec3<u32>(min(ta, tb)));
}

@compute @workgroup_size(16, 8)
fn edgeDetect(@builtin(global_invocation_id) id: vec3u) {
  if (id.x >= width || id.y >= height) { return; }
  let index = id.y * width + id.x;
  if (id.y + 4u >= height) {
    edges[index] = 0u;
    return;
  }
  let p = vec2<i32>(i32(id.x), i32(id.y));
  let c = loadRgb(p);
  let tc = pixelThreshold(c);
  let down = loadRgb(p + vec2<i32>(0, 1));
  let td = pixelThreshold(down);
  let right = loadRgb(vec2<i32>(i32((id.x + 1u) % width), i32(id.y)));
  let tr = pixelThreshold(right);
  // bit 0: horizontal edge between (x, y) and (x, y + 1)
  // bit 1: vertical edge between (x, y) and (x + 1, y)
  let hEdge = select(0u, 1u, isEdge(c, tc, down, td));
  let vEdge = select(0u, 2u, isEdge(c, tc, right, tr));
  edges[index] = hEdge | vEdge;
}
`;

const MLAA_BLEND_WGSL = /* wgsl */ `
@group(0) @binding(0) var sourceTex: texture_2d<f32>;
@group(0) @binding(1) var<storage, read> edges: array<u32>;

override width: u32;
override height: u32;
override maxSearchSteps: i32 = 32;
override outputAlpha: f32 = 0.0;

struct VsOut {
  @builtin(position) pos: vec4<f32>,
};

@vertex
fn vsMain(@builtin(vertex_index) vid: u32) -> VsOut {
  let xy = vec2<f32>(
    f32((vid << 1u) & 2u) * 2.0 - 1.0,
    1.0 - f32(vid & 2u) * 2.0
  );
  return VsOut(vec4<f32>(xy, 0.0, 1.0));
}

fn edgeAt(x: i32, y: i32) -> u32 {
  if (x < 0 || x >= i32(width) || y < 0 || y >= i32(height)) { return 0u; }
  return edges[u32(y) * width + u32(x)];
}

fn loadColor(x: i32, y: i32) -> vec3<f32> {
  let clamped = clamp(vec2<i32>(x, y), vec2<i32>(0), vec2<i32>(i32(width) - 1, i32(height) - 1));
  return textureLoad(sourceTex, clamped, 0).rgb;
}

// Compute the fractional pixel area covered by the opposite side of a span edge.
fn areaWeight(dLeft: f32, dRight: f32, crossLeft: u32, crossRight: u32) -> f32 {
  // No crossing edges on either end -> no silhouette ramp.
  if (crossLeft == 0u && crossRight == 0u) { return 0.0; }
  let len = dLeft + dRight + 1.0;
  let mid = len * 0.5;
  let dist = min(dLeft, dRight);
  if (crossLeft == crossRight) {
    // U-shape: both ends turn the same way; blend strongest near ends or zero at center.
    let a = max(0.0, 0.5 - (dist + 0.5) / max(len, 1.0));
    return a;
  }
  // L-shape / Z-shape: blend on the closer half toward the active crossing edge.
  let onLeft = dLeft < dRight;
  let hasCross = select(crossRight != 0u, crossLeft != 0u, onLeft);
  if (!hasCross) { return 0.0; }
  if (dist >= mid) { return 0.0; }
  return max(0.0, 0.5 - (dist + 0.5) / max(len, 1.0));
}

// Horizontal edge sits between row y and row y+1.
// Returns the blend weight in [0, 0.5] toward the opposite row.
fn horizontalEdgeWeight(x: i32, y: i32, blendDown: bool) -> f32 {
  let eRow = select(y - 1, y, blendDown);
  if ((edgeAt(x, eRow) & 1u) == 0u) { return 0.0; }

  // Walk left along the horizontal edge.
  var dl = 0;
  for (var i = 1; i <= maxSearchSteps; i++) {
    if ((edgeAt(x - i, eRow) & 1u) == 0u) { break; }
    dl = i;
  }
  let lx = x - dl;
  // Vertical edges at the left boundary (column lx - 1).
  let lUp = select(0u, 1u, (edgeAt(lx - 1, eRow) & 2u) != 0u);
  let lDn = select(0u, 2u, (edgeAt(lx - 1, eRow + 1) & 2u) != 0u);

  // Walk right along the horizontal edge.
  var dr = 0;
  for (var i = 1; i <= maxSearchSteps; i++) {
    if ((edgeAt(x + i, eRow) & 1u) == 0u) { break; }
    dr = i;
  }
  let rx = x + dr;
  // Vertical edges at the right boundary (column rx).
  let rUp = select(0u, 1u, (edgeAt(rx, eRow) & 2u) != 0u);
  let rDn = select(0u, 2u, (edgeAt(rx, eRow + 1) & 2u) != 0u);

  let want = select(2u, 1u, blendDown);
  let cl = select(0u, 1u, (lUp | lDn) == want || ((lUp & 1u) != 0u && (lDn & 2u) != 0u));
  let cr = select(0u, 1u, (rUp | rDn) == want || ((rUp & 1u) != 0u && (rDn & 2u) != 0u));
  return areaWeight(f32(dl), f32(dr), cl, cr);
}

// Vertical edge sits between column x and column x+1.
// Returns the blend weight in [0, 0.5] toward the opposite column.
fn verticalEdgeWeight(x: i32, y: i32, blendRight: bool) -> f32 {
  let eCol = select(x - 1, x, blendRight);
  if ((edgeAt(eCol, y) & 2u) == 0u) { return 0.0; }

  var du = 0;
  for (var i = 1; i <= maxSearchSteps; i++) {
    if ((edgeAt(eCol, y - i) & 2u) == 0u) { break; }
    du = i;
  }
  let uy = y - du;
  let uL = select(0u, 1u, (edgeAt(eCol, uy - 1) & 1u) != 0u);
  let uR = select(0u, 2u, (edgeAt(eCol + 1, uy - 1) & 1u) != 0u);

  var dd = 0;
  for (var i = 1; i <= maxSearchSteps; i++) {
    if ((edgeAt(eCol, y + i) & 2u) == 0u) { break; }
    dd = i;
  }
  let dy = y + dd;
  let dL = select(0u, 1u, (edgeAt(eCol, dy) & 1u) != 0u);
  let dR = select(0u, 2u, (edgeAt(eCol + 1, dy) & 1u) != 0u);

  let want = select(2u, 1u, blendRight);
  let cu = select(0u, 1u, (uL | uR) == want || ((uL & 1u) != 0u && (uR & 2u) != 0u));
  let cd = select(0u, 1u, (dL | dR) == want || ((dL & 1u) != 0u && (dR & 2u) != 0u));
  return areaWeight(f32(du), f32(dd), cu, cd);
}

@fragment
fn fsMain(in: VsOut) -> @location(0) vec4<f32> {
  let x = i32(in.pos.x);
  let y = i32(in.pos.y);
  let center = loadColor(x, y);
  let centerAlpha = textureLoad(sourceTex, clamp(vec2<i32>(x, y), vec2<i32>(0), vec2<i32>(i32(width) - 1, i32(height) - 1)), 0).a;

  let eC = edgeAt(x, y);
  let eUp = edgeAt(x, y - 1);
  let eLt = edgeAt(x - 1, y);
  let hasAny = ((eC | (eUp & 1u) | (eLt & 2u)) != 0u);
  if (!hasAny) {
    return vec4<f32>(center, select(centerAlpha, outputAlpha, outputAlpha >= 0.0));
  }

  let wD = select(0.0, horizontalEdgeWeight(x, y, true), (eC & 1u) != 0u);
  let wU = select(0.0, horizontalEdgeWeight(x, y, false), (eUp & 1u) != 0u);
  let wR = select(0.0, verticalEdgeWeight(x, y, true), (eC & 2u) != 0u);
  let wL = select(0.0, verticalEdgeWeight(x, y, false), (eLt & 2u) != 0u);

  let sumW = wD + wU + wR + wL;
  if (sumW <= 0.0) {
    return vec4<f32>(center, select(centerAlpha, outputAlpha, outputAlpha >= 0.0));
  }

  // Combine directional neighbor blends proportionally without exceeding weight 1.
  let scale = select(1.0, 1.0 / sumW, sumW > 1.0);
  var outColor = center * max(0.0, 1.0 - sumW * scale);
  if (wD > 0.0) { outColor += loadColor(x, y + 1) * (wD * scale); }
  if (wU > 0.0) { outColor += loadColor(x, y - 1) * (wU * scale); }
  if (wR > 0.0) { outColor += loadColor(x + 1, y) * (wR * scale); }
  if (wL > 0.0) { outColor += loadColor(x - 1, y) * (wL * scale); }
  return vec4<f32>(clamp(outColor, vec3<f32>(0.0), vec3<f32>(1.0)), select(centerAlpha, outputAlpha, outputAlpha >= 0.0));
}
`;

export async function createFastMlaaPass(device, {
  width,
  height,
  format = "bgra8unorm",
  edgeThreshold = 10,
  edgeThresholdScale = 89,
  maxSearchSteps = 32,
  outputAlpha = 0,
  bufferUsage = globalThis.GPUBufferUsage,
} = {}) {
  const edges = device.createBuffer({
    label: "mlaa-fast-edges",
    size: width * height * 4,
    usage: bufferUsage.STORAGE,
  });

  const edgePipeline = await device.createComputePipelineAsync({
    label: "mlaa-fast-edge-detect",
    layout: "auto",
    compute: {
      module: device.createShaderModule({ code: MLAA_EDGE_DETECT_WGSL }),
      entryPoint: "edgeDetect",
      constants: { width, height, edgeThreshold, edgeThresholdScale },
    },
  });

  const blendModule = device.createShaderModule({ code: MLAA_BLEND_WGSL });
  const blendPipeline = await device.createRenderPipelineAsync({
    label: "mlaa-fast-blend",
    layout: "auto",
    vertex: { module: blendModule, entryPoint: "vsMain" },
    fragment: {
      module: blendModule,
      entryPoint: "fsMain",
      targets: [{ format }],
      constants: { width, height, maxSearchSteps, outputAlpha },
    },
    primitive: { topology: "triangle-list" },
  });

  const bindCache = new WeakMap();
  const getBindGroups = sourceView => {
    let cached = bindCache.get(sourceView);
    if (!cached) {
      cached = {
        edge: device.createBindGroup({
          layout: edgePipeline.getBindGroupLayout(0),
          entries: [
            { binding: 0, resource: sourceView },
            { binding: 1, resource: { buffer: edges } },
          ],
        }),
        blend: device.createBindGroup({
          layout: blendPipeline.getBindGroupLayout(0),
          entries: [
            { binding: 0, resource: sourceView },
            { binding: 1, resource: { buffer: edges } },
          ],
        }),
      };
      bindCache.set(sourceView, cached);
    }
    return cached;
  };

  return {
    encode(encoder, sourceView, targetView, timestampHooks = null) {
      const { edge, blend } = getBindGroups(sourceView);
      const computePass = encoder.beginComputePass(timestampHooks?.edgePassDescriptor ?? { label: "mlaa-fast-edge-detect" });
      computePass.setPipeline(edgePipeline);
      computePass.setBindGroup(0, edge);
      computePass.dispatchWorkgroups(Math.ceil(width / 16), Math.ceil(height / 8));
      computePass.end();

      const renderPass = encoder.beginRenderPass({
        ...(timestampHooks?.blendPassDescriptor ?? { label: "mlaa-fast-blend" }),
        colorAttachments: [{
          view: targetView,
          loadOp: "clear",
          storeOp: "store",
          clearValue: { r: 0, g: 0, b: 0, a: outputAlpha },
        }],
      });
      renderPass.setPipeline(blendPipeline);
      renderPass.setBindGroup(0, blend);
      renderPass.draw(3);
      renderPass.end();
    },
    destroy() {
      edges.destroy();
    },
  };
}
