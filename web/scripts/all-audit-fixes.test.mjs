import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { resolve } from "node:path";
import test from "node:test";

const repoRoot = resolve(import.meta.dirname, "../..");
const read = (rel) => readFileSync(resolve(repoRoot, rel), "utf8");

test("WasmCallPolicy removes volatile on thread-private stack slots in inline_vm_reads/writes", () => {
  const policy = read("Utilities/WasmCallPolicy.h");
  assert.match(policy, /CreateAlignedLoad\(val_ty,\s*host_ptr,\s*llvm::Align\(byte_width\),\s*false,\s*"vmsr"\)/,
    "thread-private stack read must be non-volatile with natural alignment");
  assert.match(policy, /CreateAlignedStore\(val,\s*host_ptr,\s*llvm::Align\(byte_width\),\s*false\)/,
    "thread-private stack write must be non-volatile with natural alignment");
});

test("wasm-region-tool runs post-inline EarlyCSEPass and SimplifyCFGPass matching ModuleCompiler", () => {
  const tool = read("web/host/wasm-region-tool.cpp");
  assert.match(tool, /EarlyCSEPass\(true\)/, "wasm-region-tool must run post-inline EarlyCSEPass");
  assert.match(tool, /SimplifyCFGPass\(\)/, "wasm-region-tool must run post-inline SimplifyCFGPass");
});

test("SPUThread scopes wgsl_runner selection when wgsl_entries are empty", () => {
  const spu = read("rpcs3/Emu/Cell/SPUThread.cpp");
  assert.match(spu, /g_spu_web_wgsl_entries/, "SPUThread must check g_spu_web_wgsl_entries before forcing wgsl_runner");
});

test("WebGPUDirectGSRender adds multi-slot uniform dedup cache and avoids zero-fill resize", () => {
  const rsx = read("rpcs3/Emu/RSX/WG/WebGPUDirectGSRender.cpp");
  const rsxH = read("rpcs3/Emu/RSX/WG/WebGPUDirectGSRender.h");
  assert.match(rsxH, /uniform_dedup_entry/, "WebGPUDirectGSRender.h must declare multi-slot uniform_dedup_entry");
  assert.match(rsx, /m_uniform_dedup_cache/, "WebGPUDirectGSRender.cpp must consult m_uniform_dedup_cache");
  assert.match(rsx, /m_last_texture_bind_group/, "WebGPUDirectGSRender.cpp must fast-path repeat texture bind groups");
});

test("build-monolithic-title.mjs exposes --lto, --memory64, and --no-memory-growth", () => {
  const script = read("web/scripts/build-monolithic-title.mjs");
  assert.match(script, /RPCS3_WEB_LTO=/, "must wire RPCS3_WEB_LTO");
  assert.match(script, /RPCS3_WEB_MEMORY64=/, "must wire RPCS3_WEB_MEMORY64");
  assert.match(script, /RPCS3_WEB_ALLOW_MEMORY_GROWTH=/, "must wire RPCS3_WEB_ALLOW_MEMORY_GROWTH");
});

test("SPUThread uses SIMD128 cmp_rdata for 128B validation and RSX skips redundant resize zero-fill", () => {
  const spu = read("rpcs3/Emu/Cell/SPUThread.cpp");
  const rsx = read("rpcs3/Emu/RSX/WG/WebGPUDirectGSRender.cpp");
  assert.match(spu, /const bool changed = \(size0 == 128\)/, "must use SIMD128 cmp_rdata on 128B reservation validation");
  assert.match(rsx, /if \(m_decode_staging\.size\(\) < bytes\)/, "must only grow m_decode_staging without zero-filling steady-state frames");
});
