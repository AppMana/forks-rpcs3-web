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
  assert.match(fnBlock, /table\.length\s*>=\s*limit/, "rpcs3ReserveHotRegion must re-grow when limit increases");
});

test("Win #1: do_list_transfer drops redundant unconditional vm::note_write after spu_web_copy_dma<false>", () => {
  const spu = read("rpcs3/Emu/Cell/SPUThread.cpp");
  const putlIdx = spu.indexOf("spu_web_copy_dma<false>(this, addr, lsa, host_ptr, ls + lsa, size);");
  assert.ok(putlIdx >= 0, "MFC_PUTL copy_dma call not found");
  const putlBlock = spu.slice(putlIdx, putlIdx + 240);
  assert.match(putlBlock, /web_page_rsrv_pages/, "vm::note_write after spu_web_copy_dma<false> must be guarded by web_page_rsrv_pages");
});

test("Win #3: SPU chain skips wgsl_runner when GPU MLAA handles MLAA and no WGSL entries exist", () => {
  const spu = read("rpcs3/Emu/Cell/SPUThread.cpp");
  const idx = spu.indexOf("if (span.wgsl_runner &&");
  assert.ok(idx >= 0, "wgsl_runner condition not found");
  const line = spu.slice(idx, idx + 160);
  assert.match(line, /!rpcs3_web_gpu_mlaa_active\(\)/, "wgsl_runner must be skipped when GPU MLAA is active and no WGSL entries exist");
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
