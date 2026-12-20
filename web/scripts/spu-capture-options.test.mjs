import assert from "node:assert/strict";
import test from "node:test";
import { matchesSpuCallCapture, parseSpuCallReturnFilters } from "./spu-capture-options.mjs";

test("requires a paired call capture and rejects a fault snapshot", () => {
  const entryPc = 0xa4e8;
  const snapshot = { watchedPc: 0x90a4, lsa: 0, ea: 0x3f800000,
    bytes: new Uint8Array(0x40000), gprs: new Uint8Array(0x800) };
  const call = { watchedPc: entryPc, lsa: 0, ea: 0,
    bytes: new Uint8Array(0x80000), gprs: new Uint8Array(0x1000) };
  assert.equal(matchesSpuCallCapture(snapshot, entryPc), false);
  assert.equal(matchesSpuCallCapture({ ...call, gprs: snapshot.gprs }, entryPc), false);
  assert.equal(matchesSpuCallCapture(call, entryPc + 4), false);
  assert.equal(matchesSpuCallCapture(call, entryPc), true);
});

test("SPU return filters retain the original format and optionally require masked changes", () => {
  assert.deepEqual(parseSpuCallReturnFilters("0x100:0x42,0x200:0x43:0xff"), [[0x100, 0x42], [0x200, 0x43, 0xff]]);
  assert.deepEqual(parseSpuCallReturnFilters("0x100:0x42:changed,0x200:0x43:0xff:changed"),
    [[0x100, 0x42, 0xffffffff, true], [0x200, 0x43, 0xff, true]]);
  assert.throws(() => parseSpuCallReturnFilters("0x101:0x42:changed"), /return capture/);
  assert.throws(() => parseSpuCallReturnFilters("0x100:0x42:changed:0xff"), /return capture/);
});
