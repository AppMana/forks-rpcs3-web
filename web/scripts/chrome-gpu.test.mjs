import assert from "node:assert/strict";
import test from "node:test";
import { useChromeShm } from "./chrome-gpu.mjs";

const linux = { platform: "linux", checkpoint: true };
const ample = () => ({ bsize: 4096, bavail: 2 ** 21 });

test("only Linux checkpoint launches opt in automatically", () => {
  assert.equal(useChromeShm({ ...linux, statfs: ample }), true);
  assert.equal(useChromeShm({ ...linux, checkpoint: false, statfs: ample }), false);
  assert.equal(useChromeShm({ ...linux, platform: "darwin", statfs: ample }), false);
});

test("small containers and inaccessible mounts retain Playwright defaults", () => {
  assert.equal(useChromeShm({ ...linux, statfs: () => ({ bsize: 4096, bavail: 16384 }) }), false);
  assert.equal(useChromeShm({ ...linux, statfs: () => { throw new Error("missing"); } }), false);
});

test("explicit Chrome shared memory overrides only affect Linux", () => {
  assert.equal(useChromeShm({ ...linux, override: "0", statfs: ample }), false);
  assert.equal(useChromeShm({ ...linux, override: "1", checkpoint: false }), true);
  assert.equal(useChromeShm({ ...linux, override: "1", platform: "win32" }), false);
});
