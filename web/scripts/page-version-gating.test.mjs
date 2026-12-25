import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { resolve } from "node:path";
import test from "node:test";

const repoRoot = resolve(import.meta.dirname, "../..");
const read = (rel) => readFileSync(resolve(repoRoot, rel), "utf8");

test("write paths bump page versions only for tracked pages", () => {
  const vmH = read("rpcs3/Emu/Memory/vm.h");
  assert.match(vmH, /g_web_version_tracked/, "tracked bitmap must be declared");
  assert.match(
    vmH,
    /g_web_version_tracked\[page >> 5\]\.load\(std::memory_order_relaxed\) & \(1u << \(page & 31\)\)/,
    "web_note_write_page must gate the version fetch_add on the tracked bit",
  );
  assert.match(
    vmH,
    /web_note_write_page\(page\);\s*\n\t\tif \(!notify_waiters\)/,
    "web_note_write_addr must funnel through the gated web_note_write_page",
  );
});

test("every web_page_version_sum consumer tracks its pages first", () => {
  const rsx = read("rpcs3/Emu/RSX/WG/WebGPUDirectGSRender.cpp");
  const sums = [...rsx.matchAll(/web_page_version_sum\(/g)].length;
  const tracks = [...rsx.matchAll(/web_track_page_versions\(/g)].length;
  assert.ok(sums >= 3, `expected at least 3 version-sum consumers, got ${sums}`);
  assert.ok(tracks >= sums, `each consumer must track before summing (tracks=${tracks}, sums=${sums})`);
  // Tracking must precede the sum at each site: check local ordering for the
  // texture and shader-program sites.
  for (const needle of ["const u64 version = vm::web_page_version_sum(address, size);",
                        "const u64 version = vm::web_page_version_sum(address, fl);"]) {
    const at = rsx.indexOf(needle);
    assert.ok(at > 0, `missing consumer: ${needle}`);
    assert.match(rsx.slice(Math.max(0, at - 200), at), /web_track_page_versions/,
      `consumer must track before reading: ${needle}`);
  }
});

test("unmap clears the tracked bit so remapped pages do not pay for stale tracking", () => {
  const vmCpp = read("rpcs3/Emu/Memory/vm.cpp");
  assert.match(vmCpp, /g_web_version_tracked\[guest_page >> 5\]\.fetch_and\(~\(1u << \(guest_page & 31\)\)/,
    "web_unmap must clear the tracked bit");
  assert.match(vmCpp, /void web_track_page_versions\(u32 addr, u32 size\) noexcept/,
    "tracking entry point must exist");
});
