import test from "node:test";
import assert from "node:assert/strict";
import fs from "node:fs";
import path from "node:path";

const root = path.resolve(import.meta.dirname, "..", "..");
const read = (rel) => fs.readFileSync(path.join(root, rel), "utf8");

test("fma32x4 emits baseline Wasm SIMD128 f32x4 mul+add on m_wasm_aot (no scalarized f64 demote)", () => {
  const src = read("rpcs3/Emu/Cell/SPULLVMRecompiler.cpp");
  const start = src.indexOf("value_t<f32[4]> fma32x4(");
  assert.ok(start >= 0, "fma32x4 not found");
  const block = src.slice(start, start + 1400);
  assert.match(block, /if\s*\(\s*m_wasm_aot\s*\)/, "fma32x4 must branch on m_wasm_aot");
  assert.match(block, /return\s+eval\(\s*a\s*\*\s*b\s*\+\s*c\s*\);/, "fma32x4 must emit f32x4.mul + f32x4.add on m_wasm_aot");
  assert.doesNotMatch(block, /CreateFPTrunc\(/, "fma32x4 must not emit scalarized f64->f32 CreateFPTrunc on m_wasm_aot");
});

test("spu_re and spu_rsqrte emit baseline Wasm SIMD128 div/sqrt under m_wasm_aot", () => {
  const src = read("rpcs3/Emu/Cell/SPULLVMRecompiler.cpp");
  const reIdx = src.indexOf('register_intrinsic("spu_re",');
  assert.ok(reIdx >= 0, "spu_re intrinsic not found");
  const reBlock = src.slice(reIdx, reIdx + 500);
  assert.match(reBlock, /if\s*\(\s*m_wasm_aot\s*\)\s*return\s+eval\(fsplat<f32\[4\]>\(1\.0f\)\s*\/\s*a_f32\);/, "spu_re must emit 1.0f / a_f32 on m_wasm_aot");

  const rsqIdx = src.indexOf('register_intrinsic("spu_rsqrte",');
  assert.ok(rsqIdx >= 0, "spu_rsqrte intrinsic not found");
  const rsqBlock = src.slice(rsqIdx, rsqIdx + 500);
  assert.match(rsqBlock, /if\s*\(\s*m_wasm_aot\s*\)\s*return\s+eval\(fsplat<f32\[4\]>\(1\.0f\)\s*\/\s*fsqrt\(a_f32\)\);/, "spu_rsqrte must emit 1.0f / fsqrt(a_f32) on m_wasm_aot");
});

test("chain.c guards pc_word computation inside wgsl_entries check", () => {
  const src = read("web/host/spu/chain.c");
  const idx = src.indexOf("if (wgsl_entries && n)");
  assert.ok(idx >= 0, "chain.c should guard pc_word inside if (wgsl_entries && n)");
});
