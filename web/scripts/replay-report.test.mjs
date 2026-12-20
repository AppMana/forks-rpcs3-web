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
    render: false, descriptorWatchStartFlip: 80, timeoutMs: 2_000,
  });
  const rejected = assert.rejects(replay, error => {
    assert.equal(error.message, "test stall");
    assert.deepEqual(error.partial.descriptorTimeline, descriptorTimeline);
    return true;
  });
  const options = await Promise.race([boot, rejected.then(() => assert.fail("Worker did not boot"))]);
  assert.equal(options.descriptorWatchStartFlip, 80);
  await window.__rpcs3Runtime.abort("test stall");
  await rejected;
});
