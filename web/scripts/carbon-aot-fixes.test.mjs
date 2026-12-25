import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { resolve } from "node:path";
import test from "node:test";

const repoRoot = resolve(import.meta.dirname, "../..");
const read = (rel) => readFileSync(resolve(repoRoot, rel), "utf8");

test("WasmMaskedStore16 uses __rpcs3_guest_write_pages v128 fast path when inline writes enabled", () => {
  const src = read("rpcs3/Emu/Cell/PPUTranslator.cpp");
  const start = src.indexOf("void PPUTranslator::WasmMaskedStore16(");
  assert.ok(start >= 0, "missing WasmMaskedStore16");
  const body = src.slice(start, start + 2600);
  assert.match(body, /if \(m_wasm_inline_writes\)/, "must gate fast path on m_wasm_inline_writes");
  assert.match(body, /__rpcs3_guest_write_pages/, "must use soft write-watch page table");
  assert.match(body, /CreateSelect\(mask,\s*data,\s*old_v\)/, "must emit masked v128 select");
  assert.match(body, /rpcs3_web_vm_write8_raw/, "must keep byte-lane slow-path fallback");
});

test("vm active-waiter table is declared alongside 4096-slot hash filter", () => {
  const vmH = read("rpcs3/Emu/Memory/vm.h");
  const vmCpp = read("rpcs3/Emu/Memory/vm.cpp");
  const spuCpp = read("rpcs3/Emu/Cell/SPUThread.cpp");
  assert.match(vmH, /g_web_spu_active_waiters/, "vm.h must declare g_web_spu_active_waiters");
  assert.match(vmCpp, /web_register_spu_active_waiter/, "vm.cpp must define register helper");
  assert.match(vmCpp, /web_unregister_spu_active_waiter/, "vm.cpp must define unregister helper");
  assert.match(spuCpp, /web_register_spu_active_waiter\(addr\)/, "SPUThread must register active waiter");
  assert.match(spuCpp, /web_unregister_spu_active_waiter\(addr\)/, "SPUThread must unregister active waiter");
});

test("WasmCallPolicy attaches disjoint TBAA metadata and ModuleCompiler runs post-inline EarlyCSE", () => {
  const policy = read("Utilities/WasmCallPolicy.h");
  const compiler = read("tools/recomp/ModuleCompiler.cpp");
  assert.match(policy, /"rpcs3\.page_table"/, "must define disjoint page_table TBAA node");
  assert.match(policy, /"rpcs3\.guest_ram"/, "must define disjoint guest_ram TBAA node");
  assert.match(policy, /CreateAlignedLoad\(i32_ty,\s*page_ptr,\s*llvm::Align\(4\),\s*false,\s*"vmhwpv"\)/,
    "write page_table load must be non-volatile so EarlyCSE can merge adjacent lookups");
  assert.match(policy, /CreateAlignedLoad\(i32_ty,\s*page_ptr,\s*llvm::Align\(4\),\s*false,\s*"vmrpv"\)/,
    "read page_table load must be non-volatile so EarlyCSE can merge adjacent lookups");
  assert.match(compiler, /fpm\.addPass\(llvm::EarlyCSEPass\(true\)\);/, "must run post-inline EarlyCSE");
  assert.match(compiler, /fpm\.addPass\(llvm::SimplifyCFGPass\(\)\);/, "must run post-inline SimplifyCFG");
});

test("WasmRegion only marks LS loads volatile when a function can call an external/DMA helper", () => {
  const region = read("Utilities/WasmRegion.h");
  assert.match(region, /may_mutate_ls_externally/, "must guard volatile LS loads on external/DMA calls");
  assert.match(region, /if \(!may_mutate_ls_externally\)\s*continue;/, "must skip volatile on pure-compute SPU functions");
});

test("SPU bulk GET DMA coalescing is active in spu_web_copy_dma_lines", () => {
  const spuCpp = read("rpcs3/Emu/Cell/SPUThread.cpp");
  assert.match(spuCpp, /const u32 batch_lines = std::min<u32>\(size >> 7,\s*page_rem >> 7\);/,
    "must coalesce aligned bulk GET DMAs across up to a 4 KiB page");
});

test("vm::light_op preserves optional WebNotify flag", () => {
  const res = read("rpcs3/Emu/Memory/vm_reservation.h");
  assert.match(res, /template <bool Ack = false,\s*bool WebNotify = true/, "vm::light_op must support WebNotify flag");
});

test("atomic wait uses hybrid spin + inline Wasm memory.atomic.wait32", () => {
  const atomic = read("rpcs3/util/atomic.cpp");
  assert.match(atomic, /woke_by_spin/, "must spin briefly before entering browser futex sleep");
  assert.match(atomic, /__builtin_wasm_memory_atomic_wait32\(/,
    "must use inline Wasm memory.atomic.wait32 instead of emscripten_futex_wait wrapper");
});

test("network_thread sleeps instead of busy-spinning ::poll on Web when no active sockets", () => {
  const net = read("rpcs3/Emu/Cell/lv2/sys_net/network_context.cpp");
  assert.match(net, /has_active_fd/, "must check for active socket fds before calling ::poll on Web");
  assert.match(net, /sleep_for\(std::chrono::milliseconds\(10\)\)/,
    "must sleep instead of busy-spinning when no active sockets exist");
});

test("inline_vm_writes lowers rpcs3_web_vm_write128_parts through __rpcs3_guest_write_pages", () => {
  const policy = read("Utilities/WasmCallPolicy.h");
  assert.match(policy, /calls128\.push_back\(call\)/, "must collect rpcs3_web_vm_write128_parts calls");
  assert.match(policy, /vmhw128pv/, "must emit __rpcs3_guest_write_pages fast path for 128-bit stores");
});

test("Safari 27.3.1 baseline: opt-in RPCS3_WEB_MEMORY64 and no relaxed-simd in Wasm codegen", () => {
  const rootCmake = read("CMakeLists.txt");
  const cmake = read("rpcs3/CMakeLists.txt");
  const compiler = read("tools/recomp/ModuleCompiler.cpp");
  const caps = read("web/public/wasm-caps.html");
  const vmH = read("rpcs3/Emu/Memory/vm.h");
  const vmCpp = read("rpcs3/Emu/Memory/vm.cpp");
  const policy = read("Utilities/WasmCallPolicy.h");
  assert.match(rootCmake, /option\(RPCS3_WEB_MEMORY64/, "CMake must expose RPCS3_WEB_MEMORY64 at root scope");
  assert.match(read("web/public/rpcs3-wasm-memory.mjs"), /WASM64_MAXIMUM_MEMORY_BYTES = 6442450944/, "Memory64 must raise ceiling to 6 GiB in the single memory config source");
  assert.match(cmake, /RPCS3_WEB_MAXIMUM_MEMORY "\$\{RPCS3_WASM64_MAXIMUM_MEMORY\}"/, "CMake must derive the Memory64 ceiling from the single memory config source");
  assert.match(vmH, /g_web_flat_guest_base/, "vm.h must declare flat Memory64 guest base");
  assert.match(vmCpp, /__rpcs3_guest_flat_base/, "vm.cpp must alias __rpcs3_guest_flat_base");
  assert.match(policy, /isArch64Bit\(\)/, "inline_vm_reads must use flat-base fast path on wasm64");
  assert.doesNotMatch(cmake, /-mrelaxed-simd/, "must not require relaxed-simd (unsupported on Safari 27.3.1)");
  assert.doesNotMatch(compiler, /-mrelaxed-simd/, "ModuleCompiler must not emit relaxed-simd (unsupported on Safari 27.3.1)");
  assert.match(caps, /Worker Atomics\.wait\/notify/, "wasm-caps.html must test live multi-worker Atomics");
});

test("RSX BufferUtils uses Wasm SIMD128 upload_untouched and chain.c skips redundant per-iter bounds check", () => {
  const buf = read("rpcs3/Emu/RSX/Common/BufferUtils.cpp");
  const chain = read("web/host/spu/chain.c");
  assert.match(buf, /upload_untouched_wasm_u16/, "BufferUtils must accelerate u16 index upload with Wasm SIMD128");
  assert.match(buf, /upload_untouched_wasm_u32/, "BufferUtils must accelerate u32 index upload with Wasm SIMD128");
  assert.match(chain, /if \(!n && \(target - table_begin\) >= table_span\)/,
    "chain.c must only check table bounds on entry (all direct_targets writes are pre-validated)");
});
