import assert from "node:assert/strict";
import test from "node:test";
import { descriptorTimeline, pairDescriptorReads, parseDescriptorSpan } from "./descriptor-timeline.mjs";

const consumerPc = 0x8bd8;
const slot = 0x135d0b9c;
const options = { descriptorGetPc: consumerPc, top: 1 };
const event = (seq, kind, word, fingerprint, ea = slot) => ({
  seq, kind, word, fingerprint, ea, pc: kind === "get" ? consumerPc : 0,
});

test("keeps the first overwritten descriptor when later reads fill the output window", () => {
  const events = [
    event(1, "put", 0x3f800000, "tile"),
    event(2, "publish", 0xd3b930, "descriptor"),
    event(3, "get", 0xd3b930, "descriptor"),
    event(4, "put", 0x3f800000, "tile"),
    event(5, "get", 0x3f800000, "tile"),
    event(6, "publish", 0xd3b930, "descriptor"),
    event(7, "get", 0xd3b930, "descriptor"),
  ];
  const report = pairDescriptorReads(events, options, value => value, value => value.seq >= 3);
  assert.deepEqual(report.observations, { publishedWord: 2, overwrittenWord: 1, otherWord: 0, noPublication: 0 });
  assert.deepEqual(report.fingerprints, { matchingPublication: 2, differingPublication: 1, unavailable: 0 });
  assert.equal(report.firstDivergence.seq, 5);
  assert.equal(report.firstInterveningOverwrite.priorPut.seq, 4);
  assert.equal(report.firstDivergence.priorPublication.seq, 2);
  assert.equal(report.firstDivergence.publicationsObserved, 1);
  assert.equal(report.reads[0].seq, 7);
  assert.equal(report.reads[0].putRelativeToPublication, "before");
});

test("distinguishes a same-word span change from reads without a baseline", () => {
  const report = pairDescriptorReads([
    event(1, "get", 0, undefined, slot + 4),
    event(2, "publish", 10, "before"),
    event(3, "get", 10, "after"),
    event(4, "put", 10, "unrelated"),
    event(5, "get", 10, "after"),
  ], options, value => value);
  assert.equal(report.observations.noPublication, 1);
  assert.equal(report.observations.publishedWord, 2);
  assert.equal(report.fingerprints.differingPublication, 2);
  assert.equal(report.firstDivergence.seq, 3);
  assert.equal(report.firstInterveningOverwrite, null);
});

test("detects a descriptor already overwritten at the publication sample", () => {
  const report = pairDescriptorReads([
    event(1, "put", 0x3f800000, "tile"),
    { ...event(2, "publish", 0x3f800000, "tile"), sourceEa: 0x135d079c, sourceWord: 0xd3b930 },
    event(3, "get", 0x3f800000, "tile"),
  ], options, value => value);
  assert.equal(report.firstPublicationSourceMismatch.seq, 2);
  assert.equal(report.firstPublicationSourceMismatch.priorPut.seq, 1);
  assert.equal(report.firstDivergence.seq, 3);
  assert.equal(report.firstDivergence.matchesPublicationSource, false);
  assert.equal(report.observations.publishedWord, 0);
  assert.equal(report.firstInterveningOverwrite, null);
});

test("two-generation slot reuse: a delayed tile PUT must not overwrite the next publication", () => {
  // The flip-3545 fault shape: one tile PUT spans both descriptor slots.
  // Generation A completes only when its PUT lands; the PPU may publish
  // generation B after that, and the manager GET must observe B's word.
  const slotB = slot + 0x180;
  const ordered = [
    event(1, "put", 0x3f800000, "tile", slot),
    event(2, "publish", 0xd3b930, "descriptor", slot),
    event(3, "publish", 0xd3b930, "descriptor", slotB),
    event(4, "get", 0xd3b930, "descriptor", slot),
    { ...event(5, "get", 0xd3b930, "descriptor", slotB) },
  ];
  const orderedReport = pairDescriptorReads(ordered, options, value => value);
  assert.equal(orderedReport.observations.overwrittenWord, 0);
  assert.equal(orderedReport.observations.publishedWord, 2);
  assert.equal(orderedReport.firstDivergence, null);

  // If generation B is published before generation A's PUT lands, the GET
  // observes the tile word: that ordering is the fault and must be flagged.
  const raced = [
    event(1, "publish", 0xd3b930, "descriptor", slot),
    event(2, "put", 0x3f800000, "tile", slot),
    event(3, "get", 0x3f800000, "tile", slot),
  ];
  const racedReport = pairDescriptorReads(raced, options, value => value);
  assert.equal(racedReport.observations.overwrittenWord, 1);
  assert.equal(racedReport.firstDivergence.seq, 3);
  assert.equal(racedReport.firstInterveningOverwrite.priorPut.seq, 2);
  assert.equal(racedReport.firstDivergence.putRelativeToPublication, "after");
});

test("reports neighboring words separately when a DMA spans both descriptor fields", () => {
  const report = pairDescriptorReads([
    event(1, "publish", 0xd3b930, undefined, slot - 0x80),
    event(2, "publish", 0xd3b930, undefined),
    { ...event(3, "get", 0xbf2943dd, undefined, slot - 0x80), lsa: 0x3de90, offset: 0x1c },
    { ...event(4, "get", 0xd3b930, undefined), lsa: 0x3de90, offset: 0x9c },
  ], options, value => value);
  assert.equal(report.matches, 2);
  assert.equal(report.firstDivergence.localStoreAddress, "0x3deac");
  assert.equal(report.localStoreFields["0x3deac"].otherWord, 1);
  assert.equal(report.localStoreFields["0x3df2c"].publishedWord, 1);
});

test("extends sampled history with the fatal worker's ring snapshot", () => {
  const publication = event(14, "publish", 0xd3b930, "descriptor");
  const descriptorLogs = [
    "PPU descriptor publish history: seq=14 thread=0x1000000 pc=0x613d1c ea=0x135d0b9c word=0x00d3b930",
    "SPU watched EA history: seq=23 direction=PUT thread=0x2000002 pc=0x07f48 ea=0x135d0b9c word=0x3f800000",
    "SPU watched EA history: seq=24 direction=GET thread=0x2000002 pc=0x08bd8 ea=0x135d0b9c word=0x3f800000",
  ];
  const events = descriptorTimeline({ descriptorTimeline: [publication], descriptorLogs });
  assert.deepEqual(events.map(value => value.seq), [14, 23, 24]);
  assert.equal(events[0], publication);
  assert.equal(pairDescriptorReads(events, options, value => value).firstInterveningOverwrite.seq, 24);
});

test("reports the changed aligned words in the first differing span", () => {
  const before = "0".repeat(128);
  const after = `${before.slice(0, 56)}3f800000${before.slice(64)}`;
  assert.equal(parseDescriptorSpan(`descriptor span=${after.toUpperCase()}`), after);
  assert.equal(parseDescriptorSpan(`descriptor span=${after}0`), undefined);
  const events = [
    { ...event(1, "publish", 0, "before"), span: before },
    { ...event(2, "get", 0, "after"), span: after },
  ];
  assert.deepEqual(pairDescriptorReads(events, options, value => value).firstDivergence.changedWords, [
    { offset: 28, published: "0x00000000", read: "0x3f800000" },
  ]);
});
