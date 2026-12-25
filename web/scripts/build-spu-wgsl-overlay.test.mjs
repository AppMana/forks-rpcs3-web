import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { test } from "node:test";
import { fileURLToPath } from "node:url";

test("deduplicates identical images while retaining different code guards for the same shader", () => {
  const directory = mkdtempSync(join(tmpdir(), "rpcs3-wgsl-overlay-test-"));
  try {
    const base = join(directory, "base.json");
    const catalog = join(directory, "catalog.json");
    const first = join(directory, "first.ls");
    const second = join(directory, "second.ls");
    const output = join(directory, "overlay");
    writeFileSync(base, JSON.stringify({ kind: "spu", version: 1, parts: [{ url: "base.wasm" }] }));
    writeFileSync(catalog, JSON.stringify([{ pc: 0 }]));

    const image = Buffer.alloc(256 * 1024);
    const nop = 0x201 << 21;
    for (let offset = 0; offset < 28; offset += 4) image.writeUInt32BE(nop, offset);
    image.writeUInt32BE((0x060 << 23) | (0x40 << 7), 28);
    writeFileSync(first, image);
    image.writeUInt32BE(nop | 1, 0);
    writeFileSync(second, image);

    const builder = fileURLToPath(new URL("./build-spu-wgsl-overlay.mjs", import.meta.url));
    execFileSync(process.execPath, [builder, base, first, catalog, output, `--image=${first}`, `--image=${second}`]);
    const overlay = JSON.parse(readFileSync(join(output, "manifest.json"), "utf8"));
    assert.equal(overlay.parts[0].url, "../base.wasm");
    assert.equal(overlay.wgsl.length, 2);
    assert.equal(overlay.wgsl[0].url, overlay.wgsl[1].url);
    assert.deepEqual(overlay.wgsl.map(kernel => kernel.inputWords[0]), [nop, nop | 1]);
  } finally {
    rmSync(directory, { recursive: true, force: true });
  }
});
