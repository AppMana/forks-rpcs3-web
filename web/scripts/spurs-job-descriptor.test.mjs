import assert from "node:assert/strict";
import test from "node:test";
import {
  JOB_DESCRIPTOR_SIZE, SIZE_ARRAY_OFFSET,
  classifyDescriptorGeneration, parseJobDescriptor, planSegmentFetches,
} from "./spurs-job-descriptor.mjs";

// Real captured descriptor-generation words from guest slot
// 0x135d0b98, flip 5298 (web/scripts/query-profile.mjs
// /tmp/desc-cap1/report.json --debug-words). Decimal u32s as sampled.
// The capture covers the first 27 words; the +0xAE size array is
// beyond it, so the fixture installs a synthetic array there (three
// 0x1080 segments, matching the observed descending-EA step) and the
// test names that part as synthetic rather than captured.
const capturedWords = [
  337939344, 13875504, 324863616, 349388416, 349392640, 349396864,
  13876096, 366045440, 366111104, 366242432, 13874688, 324864256,
  13874944, 324865024, 5299, 0, 387, 393227, 6, 55,
  926365495, 926365495, 1048397401, 1028635376, 2147483647, 0,
  1260421722,
];

function descriptorGeneration() {
  const bytes = new Uint8Array(JOB_DESCRIPTOR_SIZE);
  const view = new DataView(bytes.buffer);
  // Guest memory is big-endian, which is DataView's default.
  capturedWords.forEach((word, i) => view.setUint32(i * 4, word));
  [0x1080, 0x1080, 0x1080].forEach((size, i) =>
    view.setUint16(SIZE_ARRAY_OFFSET + i * 2, size));
  return bytes;
}

// The job-data generation seen in the same slots: a float payload
// (1.0f = 0x3f800000 and friends) written by a job output PUT.
function jobDataGeneration() {
  const bytes = new Uint8Array(JOB_DESCRIPTOR_SIZE);
  const view = new DataView(bytes.buffer);
  for (let i = 0; i < 16; i++) view.setUint32(i * 4, 0x3f800000 + i * 0x100);
  return bytes;
}

test("classifies the captured descriptor generation as a descriptor", () => {
  assert.equal(classifyDescriptorGeneration(descriptorGeneration()), "descriptor");
});

test("parses segment EAs and the summed size from a descriptor", () => {
  const parsed = parseJobDescriptor(descriptorGeneration());
  assert.ok(parsed.segmentEas.length >= 2);
  assert.equal(parsed.segmentEas[2], 0x135d0680);
  assert.equal(parsed.totalSize, 0x1080 * 3);
});

test("refuses the float-payload generation instead of interpreting it", () => {
  assert.equal(classifyDescriptorGeneration(jobDataGeneration()), "job-data");
  assert.throws(() => parseJobDescriptor(jobDataGeneration()), /refusing to parse/);
});

test("plans kernel-style fetches: 8-byte units, 16 KiB chunks, in order", () => {
  const parsed = parseJobDescriptor(descriptorGeneration());
  assert.equal(parsed.totalBytes, 0x3180 * 8);
  const fetches = planSegmentFetches(parsed, 0x1000);
  // Three 0x1080-unit (0x8400-byte) segments, each split 16K+16K+1K.
  assert.equal(fetches.length, 9);
  assert.deepEqual(fetches[0], { ea: parsed.segmentEas[0], lsOffset: 0x1000, sizeBytes: 0x4000 });
  assert.equal(fetches[1].ea, parsed.segmentEas[0] + 0x4000);
  assert.equal(fetches[1].lsOffset, 0x5000);
  assert.equal(fetches[3].ea, parsed.segmentEas[1]);
  assert.equal(fetches[3].lsOffset, 0x1000 + 0x8400);
  const fetched = fetches.reduce((sum, f) => sum + f.sizeBytes, 0);
  assert.equal(fetched, parsed.totalBytes);
});

test("classifies empty and truncated buffers without parsing them", () => {
  assert.equal(classifyDescriptorGeneration(new Uint8Array(JOB_DESCRIPTOR_SIZE)), "empty");
  assert.equal(classifyDescriptorGeneration(new Uint8Array(64)), "unknown");
  assert.throws(() => parseJobDescriptor(new Uint8Array(JOB_DESCRIPTOR_SIZE)), /refusing to parse/);
});
