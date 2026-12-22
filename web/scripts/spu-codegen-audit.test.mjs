import test from "node:test";
import assert from "node:assert/strict";
import fs from "node:fs";
import path from "node:path";

const root = path.resolve(import.meta.dirname, "..", "..");
const read = (rel) => fs.readFileSync(path.join(root, rel), "utf8");

test("Win #1A: fma32x4 splits to <2 x double> on Wasm AOT for f64x2.promote_low/demote_zero", () => {
  const src = read("rpcs3/Emu/Cell/SPULLVMRecompiler.cpp");
  const start = src.indexOf("value_t<f32[4]> fma32x4(");
  assert.ok(start >= 0, "fma32x4 not found");
  const block = src.slice(start, start + 2600);
  assert.match(block, /if\s*\(\s*m_wasm_aot\s*\)/, "fma32x4 must have an m_wasm_aot fast path");
  assert.match(block, /CreateFPTrunc\(/, "fma32x4 must use <2 x double> -> <2 x float> CreateFPTrunc");
  assert.match(block, /CreateShuffleVector\([^,]+,\s*[^,]+,\s*\{2,\s*3\}\)/, "fma32x4 must use unary <2, 3> shuffle for upper half");
});

test("Win #2: dynamic insert() in spu_emit_insertion_shuffle_mask and SHUFB avoids stack spills on Wasm", () => {
  const src = read("rpcs3/Emu/Cell/SPULLVMRecompiler.cpp");
  const maskStart = src.indexOf("spu_emit_insertion_shuffle_mask(");
  assert.ok(maskStart >= 0, "spu_emit_insertion_shuffle_mask not found");
  const maskBlock = src.slice(maskStart, maskStart + 1000);
  assert.match(maskBlock, /m_wasm_aot/, "spu_emit_insertion_shuffle_mask must handle dynamic index on m_wasm_aot");
  assert.match(maskBlock, /spu_wasm_insert_dynamic/, "spu_emit_insertion_shuffle_mask must lower dynamic insert with SIMD select");

  const shufStart = src.indexOf("void SHUFB(spu_opcode_t op)");
  assert.ok(shufStart >= 0, "SHUFB not found");
  const shufBlock = src.slice(shufStart, shufStart + 1400);
  assert.match(shufBlock, /m_wasm_aot/, "SHUFB CWD insert match must handle dynamic index on m_wasm_aot");
  assert.match(shufBlock, /spu_wasm_insert_dynamic/, "SHUFB CWD insert match must use SIMD select instead of dynamic insertelement");
});

test("Win #2 bonus: s_masks[29].i1 typo fixed (0x1011121314151617)", () => {
  const src = read("rpcs3/Emu/Cell/SPULLVMRecompiler.cpp");
  assert.doesNotMatch(src, /0x1011121303151617,\s*0x0001020304050607/, "s_masks[29].i1 typo must be fixed");
  assert.match(src, /0x1011121314151617,\s*0x0001020304050607/, "s_masks[29] should have 0x1011121314151617");
});

test("Win #3: SHUFB uses Wasm-native wasm_swizzle + OR instead of select_by_bit4", () => {
  const src = read("rpcs3/Emu/Cell/SPULLVMRecompiler.cpp");
  const idx = src.indexOf("select_by_bit4(c, a_shuf, b_shuf)");
  assert.ok(idx >= 0, "SHUFB select_by_bit4 site not found");
  const window = src.slice(Math.max(0, idx - 900), idx + 400);
  assert.match(window, /wasm_swizzle/, "SHUFB must emit llvm::Intrinsic::wasm_swizzle on m_wasm_aot");
  assert.match(window, /0x9f/, "SHUFB wasm_swizzle must mask control bytes with 0x9f");
  assert.match(window, /0x10/, "SHUFB wasm_swizzle must flip bit 4 with 0x10 for second source");
});

test("Win #4A: spu_re and frest use SIMD byte-plane wasm_swizzle LUT on m_wasm_aot", () => {
  const src = read("rpcs3/Emu/Cell/SPULLVMRecompiler.cpp");
  const helper = src.indexOf("spu_wasm_frest_lut(");
  assert.ok(helper >= 0, "expected spu_wasm_frest_lut SIMD helper in SPULLVMRecompiler.cpp");
  const block = src.slice(helper, helper + 2200);
  assert.match(block, /wasm_swizzle/, "spu_wasm_frest_lut must use wasm_swizzle");
  assert.match(block, /spu_frest_fraction_lut/, "spu_wasm_frest_lut must build byte planes from spu_frest_fraction_lut");
});

test("Win #5: LS verification prologue early-rejects first chunk on m_wasm_aot", () => {
  const src = read("rpcs3/Emu/Cell/SPULLVMRecompiler.cpp");
  const idx = src.indexOf("Several verified programs can share one entry PC");
  assert.ok(idx >= 0, "LS verification prologue not found");
  const block = src.slice(idx, idx + 2200);
  assert.match(block, /label_diff/, "LS verification prologue must branch to label_diff on first-chunk mismatch");
  assert.match(block, /first_chunk|early_reject|first_mismatch/, "LS verification prologue must early-reject chunk 0");
});

test("Win #6: build-spu-aot-bundle.mjs --static-lib deduplicates identical SPU hashes", () => {
  const src = read("web/scripts/build-spu-aot-bundle.mjs");
  const idx = src.indexOf("if (staticLib)");
  assert.ok(idx >= 0, "staticLib branch not found");
  const block = src.slice(idx, idx + 3200);
  assert.match(block, /uniqueByHash|hashToMember|dedup/i, "staticLib must deduplicate identical SPU hashes");
});

test("Win #7: FSM/FSMH/FSMB use SIMD mask-compare on m_wasm_aot", () => {
  const src = read("rpcs3/Emu/Cell/SPULLVMRecompiler.cpp");
  for (const fn of ["void FSM(spu_opcode_t op)", "void FSMH(spu_opcode_t op)", "void FSMB(spu_opcode_t op)"]) {
    const start = src.indexOf(fn);
    assert.ok(start >= 0, `${fn} not found`);
    const block = src.slice(start, start + 1100);
    assert.match(block, /m_wasm_aot|ARCH_ARM64/, `${fn} must enable SIMD path for Wasm AOT`);
    assert.match(block, /if\s*\(\s*m_wasm_aot\s*\)/, `${fn} must use runtime m_wasm_aot check for native ps3recomp cross-compile`);
  }
});

test("Win #8: SPULLVMRecompiler runs InstCombine/GVN and WasmRegion runs cleanup", () => {
  const spuSrc = read("rpcs3/Emu/Cell/SPULLVMRecompiler.cpp");
  const idx = spuSrc.indexOf("fpm.addPass(EarlyCSEPass(true));");
  assert.ok(idx >= 0, "SPU optimization pipeline not found");
  const block = spuSrc.slice(idx, idx + 500);
  assert.match(block, /InstCombinePass|GVNPass/, "SPU pipeline should include InstCombinePass or GVNPass");
});
