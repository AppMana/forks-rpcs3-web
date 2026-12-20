import assert from "node:assert/strict";
import test from "node:test";
import { parseSpuCallReturnFilters } from "./spu-capture-options.mjs";

test("SPU return filters retain the original format and optionally require masked changes", () => {
  assert.deepEqual(parseSpuCallReturnFilters("0x100:0x42,0x200:0x43:0xff"), [[0x100, 0x42], [0x200, 0x43, 0xff]]);
  assert.deepEqual(parseSpuCallReturnFilters("0x100:0x42:changed,0x200:0x43:0xff:changed"),
    [[0x100, 0x42, 0xffffffff, true], [0x200, 0x43, 0xff, true]]);
  assert.throws(() => parseSpuCallReturnFilters("0x101:0x42:changed"), /return capture/);
  assert.throws(() => parseSpuCallReturnFilters("0x100:0x42:changed:0xff"), /return capture/);
});
