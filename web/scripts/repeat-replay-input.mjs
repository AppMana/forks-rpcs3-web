import { readFile, writeFile } from "node:fs/promises";

const [input, output, firstArg, lastArg, periodArg, endArg] = process.argv.slice(2);
const [first, last, period, end] = [firstArg, lastArg, periodArg, endArg].map(Number);
if (!input || !output || input === output ||
    ![first, last, period, end].every(Number.isSafeInteger) ||
    first < 0 || last <= first || period <= last - first || end < last) {
  throw new Error("Usage: repeat-replay-input.mjs INPUT OUTPUT FIRST LAST PERIOD END");
}

const trace = JSON.parse(await readFile(input, "utf8"));
const entries = trace.entries;
if (!Array.isArray(entries) || !entries.every(({ frame }, index) =>
  Number.isSafeInteger(frame) && frame >= 0 && (index === 0 || entries[index - 1].frame < frame))) {
  throw new Error("Expected an input trace with strictly increasing integer frames");
}

const segment = entries.filter(({ frame }) => frame >= first && frame <= last);
if (segment[0]?.frame !== first || segment.at(-1)?.frame !== last ||
    !entries.length || entries.at(-1).frame >= first + period || last + period > end) {
  throw new Error("The segment must have both endpoints and the first full repeat must follow the source trace");
}

for (let shift = period; last + shift <= end; shift += period) {
  entries.push(...segment.map((entry) => ({ ...entry, frame: entry.frame + shift })));
}

await writeFile(output, JSON.stringify(trace) + "\n");
