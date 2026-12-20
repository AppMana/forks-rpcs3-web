import assert from "node:assert/strict";
import test from "node:test";
import { matchesSpuCallCapture, parsePpuDescriptorPublish, parseSpuCallReturnFilters, parseSpuPutTransition } from "./spu-capture-options.mjs";

test("a PUT transition can select a particular writer instruction", () => {
  assert.deepEqual(parseSpuPutTransition("0xd3b930:0x3f800000"), [0xd3b930, 0x3f800000]);
  assert.deepEqual(parseSpuPutTransition("0xd3b930:0x3f800000:0x7f48"), [0xd3b930, 0x3f800000, 0x7f48]);
  for (const invalid of ["1:1:0x7f48", "1:2:", "1:2:0x7f49", "1:2:0x40000"]) {
    assert.throws(() => parseSpuPutTransition(invalid), /PUT transition/);
  }
});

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

test("publication tracing requires an enabled descriptor trace and watched addresses", () => {
  const filter = "0x613d1c:3:0x9c:0x100";
  assert.deepEqual(parsePpuDescriptorPublish(filter, true, [0x135d0b9c]), [0x613d1c, 3, 0x9c, 0x100]);
  assert.throws(() => parsePpuDescriptorPublish(filter, false, [0x135d0b9c]), /requires descriptor history/);
  assert.throws(() => parsePpuDescriptorPublish(filter, true, []), /watched addresses/);
});
