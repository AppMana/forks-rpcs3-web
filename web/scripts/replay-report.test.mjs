import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { mkdtemp, readFile, rm, writeFile } from "node:fs/promises";
import { tmpdir } from "node:os";
import { join } from "node:path";
import test from "node:test";
import { writeReplayReport } from "./replay-report.mjs";

test("queries descriptor history from a compact gameplay summary", async t => {
  const directory = await mkdtemp(join(tmpdir(), "rpcs3-descriptor-summary-"));
  t.after(() => rm(directory, { recursive: true, force: true }));
  const summary = join(directory, "gameplay-summary.json");
  const report = join(directory, "report.json");
  await writeFile(summary, JSON.stringify({ report: "report.json", descriptorRecords: 1 }));
  await writeReplayReport(report, { result: { descriptorTimeline: [{ seq: 1, kind: "get", thread: 1, ea: 0x1000, pc: 0x8bd8, word: 0 }] } });
  const query = new URL("./query-profile.mjs", import.meta.url);
  const result = JSON.parse(execFileSync(process.execPath, [query.pathname, summary, "--descriptor-timeline"], { encoding: "utf8" }));
  assert.equal(result.records, 1);
  assert.equal(result.events[0].kind, "get");
});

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

test("passes the descriptor start flip to the worker and preserves a stall snapshot", async t => {
  const previous = { window: globalThis.window, document: globalThis.document, Worker: globalThis.Worker };
  t.after(() => Object.assign(globalThis, previous));
  let onBoot;
  const boot = new Promise(resolve => { onBoot = resolve; });
  const descriptorTimeline = [{ seq: 1, completedFlip: 80 }];
  globalThis.window = {};
  globalThis.document = { querySelector: () => null };
  globalThis.Worker = class extends EventTarget {
    postMessage(message) {
      if (message.type === "boot") onBoot(message);
      if (message.type === "stall-snapshot") {
        this.dispatchEvent(new MessageEvent("message", {
          data: { type: "runtime-stall-snapshot", descriptorTimeline },
        }));
      }
    }

    terminate() {}
  };
  await import("../public/runtime-acceptance.mjs");
  const replay = window.__rpcs3Runtime.run("fixtures/test.elf", {
    render: false, descriptorWatchStartFlip: 80, captureDescriptorHistory: true,
    watchSpuFaultEas: [0x135d0b9c], captureSpuCall: true, captureSpuFault: false, timeoutMs: 2_000,
  });
  const rejected = assert.rejects(replay, error => {
    assert.equal(error.message, "test stall");
    assert.deepEqual(error.partial.descriptorTimeline, descriptorTimeline);
    return true;
  });
  const options = await Promise.race([boot, rejected.then(() => assert.fail("Worker did not boot"))]);
  assert.equal(options.descriptorWatchStartFlip, 80);
  assert.equal(options.captureDescriptorHistory, true);
  assert.deepEqual(options.watchSpuFaultEas, [0x135d0b9c]);
  assert.equal(options.captureSpuCall, true);
  assert.equal(options.captureSpuFault, false);
  await window.__rpcs3Runtime.abort("test stall");
  await rejected;
});
