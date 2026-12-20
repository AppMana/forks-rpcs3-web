import { readFile } from "node:fs/promises";
import { checkpointInputs } from "./replay-checkpoint.mjs";

const [coldPath, restoredPath] = process.argv.slice(2);
if (!coldPath || !restoredPath) {
  throw new Error("Usage: compare-checkpoint-presentation.mjs COLD_SUMMARY RESTORED_SUMMARY");
}
const [cold, restored] = await Promise.all([coldPath, restoredPath].map(async file =>
  JSON.parse(await readFile(file, "utf8"))));

if (cold.checkpointDiagnostic || !restored.checkpointDiagnostic ||
    !Number.isSafeInteger(restored.checkpointFlip) || restored.checkpointFlip < 1) {
  throw new Error("Expected a cold run and a replay with a known checkpoint flip");
}
for (const [label, replay] of [["cold", cold], ["restored", restored]]) {
  if (!replay.runtimeOk || !replay.stoppedCleanly ||
      replay.ppuInstructions !== 0 || replay.spuInstructions !== 0 ||
      !replay.replayInputVerified) {
    throw new Error(`The ${label} summary must show a clean replay with all due inputs and zero interpretation`);
  }
  const capture = replay.presentationHash;
  if (!Number.isSafeInteger(capture?.frame) || capture.frame < 1 ||
      !Number.isSafeInteger(replay.finalFlip) || capture.frame > replay.finalFlip ||
      !Number.isSafeInteger(capture.width) || capture.width < 1 ||
      !Number.isSafeInteger(capture.height) || capture.height < 1 ||
      !/^[a-f0-9]{64}$/.test(capture.sha256)) {
    throw new Error(`The ${label} summary has no presentation hash within the completed guest flips`);
  }
}
const expected = cold.presentationHash;
const actual = restored.presentationHash;
if (expected.frame !== restored.checkpointFlip + actual.frame ||
    expected.width !== actual.width || expected.height !== actual.height) {
  throw new Error("The captures must have the same absolute guest flip and dimensions");
}

const [coldInputs, restoredInputs] = await Promise.all([cold, restored].map(async replay =>
  JSON.parse(await readFile(replay.inputTrace, "utf8")).entries));
const eventKey = ({ frame, digital1 = 0, digital2 = 0, leftX = 128, leftY = 128, rightX = 128, rightY = 128 }) =>
  JSON.stringify([frame, digital1, digital2, leftX, leftY, rightX, rightY]);
const expectedInputs = checkpointInputs(coldInputs, restored.checkpointFlip)
  .filter(({ frame }) => frame < actual.frame).map(eventKey);
const actualInputs = restoredInputs.filter(({ frame }) => frame < actual.frame).map(eventKey);
if (cold.inputEntriesDue !== coldInputs.filter(({ frame }) => frame < cold.finalFlip).length ||
    restored.inputEntriesDue !== restoredInputs.filter(({ frame }) => frame < restored.finalFlip).length) {
  throw new Error("The saved input trace no longer agrees with its replay summary");
}
const inputScheduleMatches = expectedInputs.length === actualInputs.length &&
  expectedInputs.every((event, index) => event === actualInputs[index]);
const presentationMatches = expected.sha256 === actual.sha256;

function observedPackets(replay, origin) {
  return replay.padDelivery.flatMap(({ requested, firstReport }) => {
    const scheduledFlip = origin + requested.frame;
    // The checkpoint's initial pad state carries input from before the save.
    if (scheduledFlip <= restored.checkpointFlip || scheduledFlip >= expected.frame) return [];
    const deliveredFlip = firstReport && origin + firstReport.frame;
    return [{ requested: { ...requested, frame: scheduledFlip },
      packet: firstReport && deliveredFlip < expected.frame
        ? { ...firstReport, frame: deliveredFlip } : null }];
  });
}

let padDelivery;
if (Array.isArray(cold.padDelivery) && Array.isArray(restored.padDelivery)) {
  const coldPackets = observedPackets(cold, 0);
  const restoredPackets = observedPackets(restored, restored.checkpointFlip);
  const packetKey = packet => packet ? eventKey(packet) : null;
  let matched = 0;
  let unobserved = 0;
  let mismatched = 0;
  let firstDifference;
  for (let index = 0; index < Math.max(coldPackets.length, restoredPackets.length); ++index) {
    const before = coldPackets[index];
    const after = restoredPackets[index];
    if (packetKey(before?.requested) !== packetKey(after?.requested) ||
        packetKey(before?.packet) !== packetKey(after?.packet)) {
      mismatched++;
      firstDifference ??= { cold: before ?? null, restored: after ?? null };
    } else if (before.packet === null) {
      unobserved++;
    } else {
      matched++;
    }
  }
  padDelivery = { matched, unobserved, mismatched, firstDifference };
}
console.log(JSON.stringify({
  flip: expected.frame,
  checkpointFlip: restored.checkpointFlip,
  relativeFlip: actual.frame,
  expectedInputs: expectedInputs.length,
  restoredInputs: actualInputs.length,
  inputScheduleMatches,
  padDelivery,
  presentationMatches,
  coldSha256: expected.sha256,
  restoredSha256: actual.sha256,
}, null, 2));
if (!inputScheduleMatches || !presentationMatches || padDelivery?.mismatched) process.exitCode = 1;
