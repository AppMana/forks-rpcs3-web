import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { mkdtempSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { fileURLToPath } from "node:url";
import { test } from "node:test";

test("reservation wait summaries count only overlap with selected RSX stalls", (testContext) => {
  const directory = mkdtempSync(join(tmpdir(), "rpcs3-reservation-waits-"));
  testContext.after(() => rmSync(directory, { recursive: true }));
  const report = join(directory, "report.json");
  const log = join(directory, "replay.log");
  const address = 0x20300580;
  writeFileSync(report, JSON.stringify({ result: { flipTimings: [
    { emuFlipId: 10, hostTimeMs: 100, monotonicUs: 100000 },
    { emuFlipId: 11, hostTimeMs: 170, monotonicUs: 170000,
      longestSemaphore: { address, startedUs: 130000, durationUs: 10000 } },
    { emuFlipId: 12, hostTimeMs: 200, monotonicUs: 200000,
      longestSemaphore: { address, startedUs: 180000, durationUs: 5000 } },
  ] } }));
  const wait = (event, kind, startUs, waitUs, ownerLine) =>
    `[error] RPCS3 Web SPU reservation wait: event=${event} direction=get kind=${kind} pc=0x006e8 lr=0x00080 ea=0x01234560 owner_pc=0x00a00 owner_line=${ownerLine} start_us=${startUs} wait_us=${waitUs} completed_flip=10`;
  writeFileSync(log, [
    wait(0, "aliased-line", 129600, 500, "0x01244500"),
    wait(1, "same-line", 139900, 300, "0x01234500"),
    wait(2, "unknown", 180500, 800, "0x00000000"),
    wait(3, "aliased-line", 130050, 100, "0x01244500"),
  ].join("\n"));
  const query = fileURLToPath(new URL("./query-profile.mjs", import.meta.url));
  const summary = JSON.parse(execFileSync(process.execPath, [query, report, "--reservation-waits", log,
    "--semaphore-address", "0x20300580", "--gameplay-start-flip", "11", "--gameplay-end-flip", "12",
    "--min-flip-ms", "60"], { encoding: "utf8" }));
  assert.equal(summary.events, 4);
  assert.equal(summary.windows, 1);
  assert.equal(summary.selected, 3);
  assert.deepEqual(summary.byOwner, { "aliased-line": { count: 2, overlapUs: 200, wallOverlapUs: 150 },
    "same-line": { count: 1, overlapUs: 100, wallOverlapUs: 100 } });
  assert.equal(summary.wallOverlapUs, 250);
  assert.equal(summary.top[0].overlapUs, 300);
});
