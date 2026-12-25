import test from "node:test";
import assert from "node:assert/strict";
import fs from "node:fs";
import path from "node:path";

const root = path.resolve(import.meta.dirname, "..", "..");
const read = (rel) => fs.readFileSync(path.join(root, rel), "utf8");

test("Flip-3378 fix: exec_task_slice syncs PPU hot table when count grows", () => {
  const ppu = read("rpcs3/Emu/Cell/PPUThread.cpp");
  const idx = ppu.indexOf("NEVER_INLINE bool ppu_thread::exec_task_slice()");
  assert.ok(idx >= 0, "exec_task_slice not found");
  const block = ppu.slice(idx, idx + 900);
  assert.match(block, /rpcs3_web_ppu_hot_sync\(\)/, "exec_task_slice must sync PRX hot table across workers");
  assert.match(block, /tl_ppu_web_hot_count/, "exec_task_slice must cache hot count in thread-local");

  const pre = read("web/host/rpcs3_web_pre.js");
  const fnIdx = pre.indexOf("function rpcs3ReserveHotRegion(table)");
  assert.ok(fnIdx >= 0, "rpcs3ReserveHotRegion not found");
  const fnBlock = pre.slice(fnIdx, fnIdx + 500);
  assert.match(fnBlock, /(?:table\.length|len)\s*>=\s*limit/, "rpcs3ReserveHotRegion must re-grow when limit increases");
});

test("Win #1: do_list_transfer notifies writers unconditionally after spu_web_copy_dma<false>", () => {
  const spu = read("rpcs3/Emu/Cell/SPUThread.cpp");
  const putlIdx = spu.indexOf("spu_web_copy_dma<false>(this, addr, lsa, host_ptr, ls + lsa, size);");
  assert.ok(putlIdx >= 0, "MFC_PUTL copy_dma call not found");
  const putlBlock = spu.slice(putlIdx, putlIdx + 160);
  assert.doesNotMatch(putlBlock, /web_page_rsrv_pages/, "vm::note_write after spu_web_copy_dma<false> must not be skipped for < 1 GiB");
  assert.match(putlBlock, /vm::note_write\(addr, size\)/, "do_list_transfer must call vm::note_write after PUTL");
});

test("Win #3: SPU chain skips wgsl_runner when GPU MLAA handles MLAA and no WGSL entries exist", () => {
  const spu = read("rpcs3/Emu/Cell/SPUThread.cpp");
  const idx = spu.indexOf("if (span.wgsl_runner &&");
  assert.ok(idx >= 0, "wgsl_runner condition not found");
  const line = spu.slice(idx, idx + 160);
  assert.match(line, /mlaa_needs_wgsl_breakout/, "wgsl_runner must only activate when verify-mode MLAA or WGSL entries require breakout (static HLE uses Priority-0 MLAA AOT hooks)");
});

test("Win #4: Rank 1 page-epoch table covers 1 GiB (0x40000 pages)", () => {
  const vm = read("rpcs3/Emu/Memory/vm.h");
  assert.match(vm, /web_page_rsrv_pages\s*=\s*0x40000/, "web_page_rsrv_pages should cover 1 GiB (0x40000 4 KiB pages)");
});

test("Win #6: ppu_web_direct_hle_fnid uses relaxed atomic loads for diagnostic flags", () => {
  const ppu = read("rpcs3/Emu/Cell/PPUThread.cpp");
  const idx = ppu.indexOf("const bool trace_details =");
  assert.ok(idx >= 0, "trace_details line not found");
  const line = ppu.slice(idx, idx + 180);
  assert.match(line, /memory_order_relaxed|__ATOMIC_RELAXED/, "trace_details should use relaxed atomic loads");
});

test("Win #1/#4/#5: reservation-sound batched PUTL/GETL and single-fence do_putllc", () => {
  const spu = read("rpcs3/Emu/Cell/SPUThread.cpp");

  const putlIdx = spu.indexOf("const auto web_batch_put =");
  assert.ok(putlIdx >= 0, "web_batch_put not found");
  const putlBlock = spu.slice(putlIdx, putlIdx + 2600);
  assert.match(putlBlock, /g_web_page_rsrv_state\[page\]/, "web_batch_put must coalesce unreserved same-page PUTL elements");
  assert.match(putlBlock, /vm::note_write\(ea0, element_size\)/, "web_batch_put fallback must notify waiters/RSX via vm::note_write");

  const getlIdx = spu.indexOf("const auto web_batch_get_fixed =");
  assert.ok(getlIdx >= 0, "web_batch_get_fixed not found");
  const getlBlock = spu.slice(getlIdx, getlIdx + 2500);
  assert.match(getlBlock, /g_web_page_rsrv_state\[ea >> 12\]/, "web_batch_get_fixed must cross-verify g_web_page_rsrv_state against concurrent Rank-1 PUTs");
  assert.match(getlBlock, /vm::reservation_acquire\(ea\)\.load\(\)/, "web_batch_get_fixed must verify 128-byte reservation stamps");

  const putllcIdx = spu.indexOf("Single SEQ_CST fence orders all Pass 2 CASes");
  assert.ok(putllcIdx >= 0, "do_putllc single-fence optimization not found");
  const putllcBlock = spu.slice(putllcIdx, putllcIdx + 400);
  assert.match(putllcBlock, /__atomic_thread_fence\(__ATOMIC_SEQ_CST\)/, "do_putllc must use single SEQ_CST fence");
  assert.match(putllcBlock, /__ATOMIC_ACQUIRE/, "do_putllc Pass 3 must use ACQUIRE loads after SEQ_CST fence");
});
