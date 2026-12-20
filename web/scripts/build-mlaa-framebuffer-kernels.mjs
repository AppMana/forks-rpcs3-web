import { createHash } from "node:crypto";
import { readFile, writeFile } from "node:fs/promises";
import { compileMlaaParallelPairingToWgsl, compileSpuLeafToWgsl } from "../public/rpcs3-spu-wgsl.mjs";

const args = process.argv.slice(2);
const collapseSelfLoops = !args.includes("--dispatch-loops");
const diagnostics = args.includes("--pair-diagnostics");
const deferTrialRecords = args.includes("--defer-trial-records");
const boundaryContexts = args.includes("--boundary-contexts");
const hashPrefix = "--expect-program-hash=";
const expectedHash = args.find(arg => arg.startsWith(hashPrefix))?.slice(hashPrefix.length);
const [imagePath, output, pairWorkgroupSize] = args.filter(arg =>
  arg !== "--dispatch-loops" && arg !== "--pair-diagnostics" && arg !== "--boundary-contexts" &&
  arg !== "--defer-trial-records" && !arg.startsWith(hashPrefix));
if (!imagePath || !output) {
  throw new Error("usage: build-mlaa-framebuffer-kernels.mjs LOCAL_STORE OUTPUT.json [PAIR_WORKGROUP_SIZE] [--dispatch-loops] [--pair-diagnostics] [--boundary-contexts] [--defer-trial-records] [--expect-program-hash=SHA256]");
}
if (diagnostics && boundaryContexts) throw new Error("Boundary contexts are incompatible with pair diagnostic buffers");
if (expectedHash !== undefined && !/^[a-f\d]{64}$/i.test(expectedHash)) {
  throw new Error("Expected a 64-digit SDK program hash");
}
const capture = await readFile(imagePath);
if (capture.length !== 0x40000 && capture.length !== 0x80000) {
  throw new Error("expected a 256 KiB offline SPU image or paired entry/return capture");
}
const image = capture.subarray(0, 0x40000);
// Read-only SDK masks and indexed shuffle tables. Pixel and candidate storage
// are supplied by the renderer at dispatch time.
const constantsAddress = 0xb400;
const constantsEnd = 0xbb00;
const programHash = createHash("sha256")
  .update(image.subarray(0x6f00, 0x9070))
  .update(image.subarray(constantsAddress, constantsEnd))
  .digest("hex");
if (expectedHash !== undefined && programHash !== expectedHash.toLowerCase()) {
  throw new Error(`MLAA SDK program hash mismatch: expected ${expectedHash}, got ${programHash}`);
}
const words = Uint32Array.from({ length: image.length / 4 }, (_, index) => image.readUInt32BE(index * 4));
const entries = { edges: 0x6f00, runs: 0x7820, shape: 0x7c00, pair: 0x8610 };
// Each stage receives SDK argument registers. Later stages consume local-store
// output and, for the run scan and pairer, the returned end pointers in r3.
const lastArgument = { edges: 8, runs: 16, shape: 17, pair: 11 };
const kernels = Object.fromEntries(Object.entries(entries).map(([stage, pc]) => [
  stage, compileSpuLeafToWgsl(pc, words, {
    batched: true,
    skipCompleted: stage === "pair",
    registerInputs: [0, ...Array.from({ length: lastArgument[stage] - 2 }, (_, index) => index + 3)],
    registerOutputs: stage === "runs" || stage === "pair" ? [3] : [],
  }),
]));
kernels.parallelPair = compileMlaaParallelPairingToWgsl(words, {
  workgroupSize: pairWorkgroupSize === undefined ? undefined : Number(pairWorkgroupSize),
  collapseSelfLoops,
  diagnostics,
  deferTrialRecords,
});
if (deferTrialRecords) {
  const { deferred } = kernels.parallelPair;
  if (deferred.length === 0) throw new Error("No pairing record loop matched");
  console.log(`Deferred trial records: ${deferred.map(({ pc, trialAssignments }) =>
    `0x${pc.toString(16)} (${trialAssignments} assignments)`).join(", ")}`);
}
const constants = [...words.subarray(constantsAddress / 4, constantsEnd / 4)];
await writeFile(output, JSON.stringify({
  version: 1, kind: "mlaa-framebuffer", programHash, kernels, constantsAddress, constants,
  ...(boundaryContexts && { boundaryPairAxes: [0, 1] }),
}) + "\n");
console.log(`MLAA framebuffer bundle: ${Object.keys(kernels).length} kernels, ${constants.length} constant words, SDK program ${programHash}`);
