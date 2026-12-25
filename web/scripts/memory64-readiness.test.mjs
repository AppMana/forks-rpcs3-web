import test from "node:test";
import assert from "node:assert/strict";
import fs from "node:fs";
import path from "node:path";

const root = path.resolve(import.meta.dirname, "..", "..");
const read = (rel) => fs.readFileSync(path.join(root, rel), "utf8");

test("Memory64: types.hpp defines ARCH_WASM64 on __wasm64__", () => {
  const src = read("rpcs3/util/types.hpp");
  assert.match(src, /defined\(__wasm64__\)/, "types.hpp must check __wasm64__");
  assert.match(src, /#define ARCH_WASM64 1/, "types.hpp must define ARCH_WASM64");
});

test("Memory64: PPUThread.cpp asserts page_seg0 offset 0x80000 on __wasm64__", () => {
  const src = read("rpcs3/Emu/Cell/PPUThread.cpp");
  assert.match(src, /#elif defined\(__wasm64__\)/, "PPUThread.cpp must handle __wasm64__ page_seg0 offset");
  assert.match(src, /offsetof\(ppu_web_dispatch_directory,\s*page_seg0\)\s*==\s*0x80000/, "page_seg0 offset on wasm64 is 0x80000");
});

test("Memory64: WasmCallPolicy.h drops volatile on flat reads and adds isArch64Bit() flat path to inline_vm_writes", () => {
  const src = read("Utilities/WasmCallPolicy.h");
  const readsStart = src.indexOf("inline unsigned inline_vm_reads(");
  const readsBlock = src.slice(readsStart, readsStart + 4200);
  assert.match(readsBlock, /CreateAlignedLoad\(call->getType\(\),\s*ptr,\s*llvm::Align\(1\),\s*false,\s*"vmflatv"\)/, "flat reads should be non-volatile so CSE/LICM can hoist them");
  assert.match(readsBlock, /CreateAlignedLoad\(vec_cast->getType\(\),\s*ptr,\s*llvm::Align\(1\),\s*false,\s*"vmflatv128"\)/, "flat lvx reads should fuse into v128.load");

  const writesStart = src.indexOf("inline unsigned inline_vm_writes(");
  const writesBlock = src.slice(writesStart, writesStart + 2400);
  assert.match(writesBlock, /isArch64Bit\(\)/, "inline_vm_writes must have an isArch64Bit() flat-base fast path");
  assert.match(writesBlock, /__rpcs3_guest_flat_base/, "inline_vm_writes flat path must load __rpcs3_guest_flat_base");
});

test("Memory64: build-title-aot.mjs accepts wasm64 target manifests", () => {
  const src = read("web/scripts/build-title-aot.mjs");
  assert.match(src, /wasm64/, "build-title-aot.mjs must accept wasm64 manifests");
});

test("Memory64: build-monolithic-title.mjs forwards --memory64 to build-title-aot.mjs", () => {
  const src = read("web/scripts/build-monolithic-title.mjs");
  const spuArgsIdx = src.indexOf("const spuArgs = [");
  const spuArgsBlock = src.slice(spuArgsIdx, spuArgsIdx + 600);
  assert.match(spuArgsBlock, /memory64/, "build-monolithic-title.mjs must forward --memory64 to build-title-aot.mjs");
});

test("Memory64: build-spu-aot-bundle.mjs parameterizes target triple for --memory64", () => {
  const src = read("web/scripts/build-spu-aot-bundle.mjs");
  assert.match(src, /memory64/, "build-spu-aot-bundle.mjs must accept --memory64");
  assert.match(src, /wasm64-unknown-unknown/, "build-spu-aot-bundle.mjs must emit wasm64-unknown-unknown under --memory64");
});
