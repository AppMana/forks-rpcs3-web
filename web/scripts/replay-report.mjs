import { writeFile } from "node:fs/promises";

function* reportChunks(report, depth = 0) {
  yield "{";
  let separator = "";
  for (const [key, value] of Object.entries(report)) {
    if (value === undefined) continue;
    yield separator + JSON.stringify(key) + ":";
    if (Array.isArray(value)) {
      yield "[";
      for (let index = 0; index < value.length; index++) {
        yield (index ? "," : "") + (JSON.stringify(value[index]) ?? "null");
      }
      yield "]";
    } else if (value && ((depth === 0 && key === "result") || (depth === 1 && key === "shutdown"))) {
      yield* reportChunks(value, depth + 1);
    } else {
      yield JSON.stringify(value);
    }
    separator = ",";
  }
  yield depth === 0 ? "}\n" : "}";
}

// Long replays can exceed V8's string length limit before they exceed the heap.
// Write each observation as compact JSON while keeping the report schema intact.
export async function writeReplayReport(outputPath, report) {
  await writeFile(outputPath, reportChunks(report));
}
