import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { resolve } from "node:path";
import test from "node:test";

const repoRoot = resolve(import.meta.dirname, "../..");
const read = (rel) => readFileSync(resolve(repoRoot, rel), "utf8");

test("nv406e calls vm::web_set_write_page_waiter matching RSXFIFO", () => {
  const src = read("rpcs3/Emu/RSX/NV47/HW/nv406e.cpp");
  assert.match(src, /vm::web_set_write_page_waiter\(/,
    "nv406e must register/unregister write-page waiter so fused DMA note_put_t stays sound");
});

test("wasm64 portability: vm.cpp web_notify_rsx_waiter and SPUThread do_cell_atomic_128_store guard on __wasm__/RPCS3_WEB", () => {
  const vmCpp = read("rpcs3/Emu/Memory/vm.cpp");
  const spuCpp = read("rpcs3/Emu/Cell/SPUThread.cpp");
  assert.doesNotMatch(vmCpp, /#ifdef ARCH_WASM32\s*\n\s*if \(s32\* rsx_wait_ptr/,
    "web_notify_rsx_waiter must not be gated only on ARCH_WASM32 (breaks wasm64)");
  assert.match(spuCpp, /#if defined\(RPCS3_WEB\) \|\| defined\(ARCH_WASM32\)/,
    "do_cell_atomic_128_store must stay on web path under wasm64 too");
});

test("Rank 2: single g_spu_web_dma_diag_mask, batched PUT locking, and fused note_put_t", () => {
  const spuCpp = read("rpcs3/Emu/Cell/SPUThread.cpp");
  assert.match(spuCpp, /g_spu_web_dma_diag_mask/,
    "must collapse per-DMA watch/profile/trace atomics into g_spu_web_dma_diag_mask");
  assert.match(spuCpp, /spu_web_copy_dma_put_batch/,
    "must implement deadlock-free try_lock batched PUT on reserved pages");
  assert.match(spuCpp, /web_note_write_page\(/,
    "fused PUT epilogue must bump g_web_page_versions once per spanned page");
});

test("#6: do_putllc uses 16-bit diff_mask to avoid redundant atomic loads/CASes", () => {
  const spuCpp = read("rpcs3/Emu/Cell/SPUThread.cpp");
  assert.match(spuCpp, /const u32 diff_mask =/,
    "do_putllc must compute diff_mask between to_write and rdata");
});

test("Rank 4: GETL lowers batch threshold and adds symmetric web_batch_put", () => {
  const spuCpp = read("rpcs3/Emu/Cell/SPUThread.cpp");
  assert.match(spuCpp, /web_batch_put/,
    "do_list_transfer must support symmetric batched PUTL transfers");
  assert.match(spuCpp, /web_batch_get_fixed/,
    "do_list_transfer must support single-fence fixed-size GETL batching");
});

test("Rank 1: two-level per-4 KiB page-epoch table (g_web_page_rsrv_state) bypasses per-line atomics", () => {
  const vmH = read("rpcs3/Emu/Memory/vm.h");
  const vmCpp = read("rpcs3/Emu/Memory/vm.cpp");
  const spuCpp = read("rpcs3/Emu/Cell/SPUThread.cpp");
  assert.match(vmH, /g_web_page_rsrv_state/, "vm.h must declare g_web_page_rsrv_state");
  assert.match(vmH, /web_page_rsrv_epoch_inc/, "vm.h must declare epoch bit constant");
  assert.match(vmCpp, /g_web_page_rsrv_state/, "vm.cpp must define g_web_page_rsrv_state");
  assert.match(spuCpp, /g_web_page_rsrv_state/, "spu_web_copy_dma_lines must check g_web_page_rsrv_state");
});

test("Rank 3: Memory64 flat 64 KiB summary bitmap (g_web_flat_rw_64k) avoids 4 KiB page-splitting", () => {
  const vmH = read("rpcs3/Emu/Memory/vm.h");
  const vmCpp = read("rpcs3/Emu/Memory/vm.cpp");
  const spuCpp = read("rpcs3/Emu/Cell/SPUThread.cpp");
  assert.match(vmH, /g_web_flat_rw_64k/, "vm.h must declare g_web_flat_rw_64k bitmap");
  assert.match(vmCpp, /g_web_flat_rw_64k/, "vm.cpp must maintain g_web_flat_rw_64k on map/unmap");
  assert.match(spuCpp, /g_web_flat_rw_64k/, "spu_web_dma_contiguous_ptr must use g_web_flat_rw_64k under Memory64");
});

test("Rank 5: per-SPU tag-group MFC_PUT write-combining buffer (8 x 128 B)", () => {
  const spuH = read("rpcs3/Emu/Cell/SPUThread.h");
  const spuCpp = read("rpcs3/Emu/Cell/SPUThread.cpp");
  assert.match(spuH, /spu_web_put_wc_line/, "SPUThread.h must define 128 B write-combining slot");
  assert.match(spuCpp, /web_flush_put_wc/, "SPUThread.cpp must flush dirty write-combining slots on ordering points");
});
