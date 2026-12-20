import assert from "node:assert/strict";
import { mkdtemp, readFile, rm } from "node:fs/promises";
import { tmpdir } from "node:os";
import { join } from "node:path";
import test from "node:test";
import { writeReplayReport } from "./replay-report.mjs";

test("retains a long replay and its descriptor history in one compact report", async t => {
  const directory = await mkdtemp(join(tmpdir(), "rpcs3-report-"));
  t.after(() => rm(directory, { recursive: true, force: true }));
  const output = join(directory, "report.json");
  const report = {
    target: "/opfs/games/test.iso",
    browserConsole: ["progress"],
    result: {
      frames: Array.from({ length: 10_600 }, (_, flip) => ({ emuFlipId: flip + 1, spuInstructions: 0 })),
      events: [],
      shutdown: { stoppedCleanly: true, descriptorTimeline: [{ seq: 1, span: "12".repeat(64) }] },
      missing: undefined,
    },
  };
  await writeReplayReport(output, report);
  assert.equal(await readFile(output, "utf8"), JSON.stringify(report) + "\n");
});
