import { test } from "node:test";
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { fileURLToPath } from "node:url";
import path from "node:path";

const root = path.join(path.dirname(fileURLToPath(import.meta.url)), "..", "..");
const read = (rel) => readFileSync(path.join(root, rel), "utf8");

// Raw SPU problem state (MFC proxy registers, SPU mailboxes, RunCntl) is
// MMIO: SotC's launcher enqueues proxy DMA and polls MFC_CMDStatus through
// 0xE0043xxx. Those pages are never backed in the web page table, so guest
// accesses must route from the vm fallback helpers to the same
// spu_thread::read_reg/write_reg the desktop uses, or they sink silently
// and the guest polls a zero page forever.
test("web vm 32-bit fallback routes raw SPU problem state to read_reg/write_reg", () => {
  const host = read("web/host/rpcs3_web_main.cpp");
  assert.match(host, /bool read_raw_spu_problem_state\(u32 addr, u32& value\)/,
    "host must dispatch raw SPU problem-state reads");
  assert.match(host, /bool write_raw_spu_problem_state\(u32 addr, u32 value\)/,
    "host must dispatch raw SPU problem-state writes");
  assert.match(host, /spu_thread::find_raw_spu\(\(addr - RAW_SPU_BASE_ADDR\) \/ RAW_SPU_OFFSET\)/,
    "dispatch must resolve the raw SPU thread by slot index");
  assert.match(host, /thread->read_reg\(addr, reg\)/, "reads must go through spu_thread::read_reg");
  assert.match(host, /thread->write_reg\(addr, std::byteswap\(value\)\)/,
    "writes must go through spu_thread::write_reg with guest byte order restored");
  assert.match(host, /value = std::byteswap\(reg\);/,
    "read results must match the mapped-memory byte order of read_guest_raw");
  assert.match(host, /\(addr - RAW_SPU_BASE_ADDR\) % RAW_SPU_OFFSET < RAW_SPU_PROB_OFFSET/,
    "the LS range below the problem state must stay on the normal mapped path");
  assert.match(host, /EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_vm_read32_raw\(u32 addr\)\s*\{\s*if \(u32 value; read_raw_spu_problem_state\(addr, value\)\)/,
    "the 32-bit read fallback must try MMIO before the sink path");
  assert.match(host, /EMSCRIPTEN_KEEPALIVE void rpcs3_web_vm_write32_raw\(u32 addr, u32 value\)\s*\{\s*if \(write_raw_spu_problem_state\(addr, value\)\)/,
    "the 32-bit write fallback must try MMIO before the sink path");
});

// Compiled guest code must not rely on the page-table fallback to notice
// MMIO: the translator mirrors the desktop path and emits direct MMIO
// calls for functions matching the problem-state patterns, so the access
// reaches the host regardless of how the pages array is bound.
test("wasm translator routes MMIO-pattern functions through host MMIO calls", () => {
  const translator = read("rpcs3/Emu/Cell/PPUTranslator.cpp");
  assert.match(translator, /Call\(GetType<u32>\(\), "__read_maybe_mmio32", m_base, guest_addr\)/,
    "32-bit reads in MMIO-pattern functions must call the host MMIO read");
  assert.match(translator, /Call\(GetType<void>\(\), "__write_maybe_mmio32", m_base, guest_addr, bitcast\(value, GetType<u32>\(\)\)\)/,
    "32-bit writes in MMIO-pattern functions must call the host MMIO write");
  const bindings = read("web/public/rpcs3-ppu-aot-table.mjs");
  assert.match(bindings, /__read_maybe_mmio32: "rpcs3_web_vm_mmio_read32"/,
    "AOT parts must bind the MMIO read import to the core export");
  assert.match(bindings, /__write_maybe_mmio32: "rpcs3_web_vm_mmio_write32"/,
    "AOT parts must bind the MMIO write import to the core export");
  const host = read("web/host/rpcs3_web_main.cpp");
  assert.match(host, /EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_vm_mmio_read32/,
    "core must export the MMIO read");
  assert.match(host, /EMSCRIPTEN_KEEPALIVE void rpcs3_web_vm_mmio_write32/,
    "core must export the MMIO write");
});
