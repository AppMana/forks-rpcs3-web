import { execFileSync } from "node:child_process";
import { mkdtempSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import path from "node:path";
import { fileURLToPath } from "node:url";
import { describe, expect, it } from "vitest";
import { windowed, selfTime, workSampleCount, activeWorkSampleCount, classifyWorkerProfile } from "../scripts/worker-profiler.mjs";
import { frameCount } from "../public/rpcs3-runtime-session.mjs";

const profile = (endTime = 1000) => ({
  startTime: 100, endTime,
  nodes: ["guest", "(idle)", "(garbage collector)", "(program)"].map((functionName, index) => ({ id: index + 1, callFrame: { functionName } })),
  samples: [1, 2, 3, 4, 1], timeDeltas: [100, 100, 200, 100, 200],
});

describe("benchmark accounting", () => {
  it("aligns SPU writes with RSX frames using the shared clock", () => {
    const directory = mkdtempSync(path.join(tmpdir(), "rpcs3-writer-flips-"));
    try {
      const trace = path.join(directory, "writers.log");
      const report = path.join(directory, "report.json");
      const write = (time, received) => `SPU DMA memory watch: direction=PUT thread=0x1 pc=0x10 watch=0x100 monotonicUs=${time} receivedMs=${received}`;
      writeFileSync(trace, [write(78000, 500), write(20000, 501), write(36000, 502)].join("\n"));
      writeFileSync(report, JSON.stringify({ result: { flipTimings: [
        { emuFlipId: 1, monotonicUs: 1000 },
        { emuFlipId: 2, monotonicUs: 31000 },
        { emuFlipId: 3, monotonicUs: 81000, phasesUs: { semaphoreWait: 21000 } },
      ] } }));
      const indexer = fileURLToPath(new URL("../scripts/query-profile.mjs", import.meta.url));
      const summary = execFileSync(process.execPath, [indexer, trace, "--watch-writers",
        "--flip-report", report, "--gameplay-start-flip", "3"], { encoding: "utf8" });
      expect(JSON.parse(summary).flipPublications).toEqual({
        measuredFlips: 1, flipsWithWrites: 1,
        slowest: [{ flip: 3, durationMs: 50, waitMs: 21, writes: 2, firstWriteMs: 5, lastWriteMs: 47 }],
      });
    } finally {
      rmSync(directory, { recursive: true, force: true });
    }
  });

  it("measures write-event gaps independently for each guest address", () => {
    const directory = mkdtempSync(path.join(tmpdir(), "rpcs3-writer-gaps-"));
    try {
      const trace = path.join(directory, "writers.log");
      const write = (address, receivedMs) => `PPU memory watch write: address=${address} old=0x0 thread=0x1 pc=0x10 instruction=0x0 receivedMs=${receivedMs}`;
      writeFileSync(trace, [
        write("0x100", 100), write("0x200", 101), write("0x100", 102),
        write("0x200", 102), write("0x100", 119), write("0x100", 124),
        "SPU DMA memory watch: direction=GET thread=0x1 pc=0x10 watch=0x100 receivedMs=130",
      ].join("\n"));
      const indexer = fileURLToPath(new URL("../scripts/query-profile.mjs", import.meta.url));
      const summary = execFileSync(process.execPath, [indexer, trace, "--watch-writers"], { encoding: "utf8" });
      expect(JSON.parse(summary)).toMatchObject({
        writers: [{ address: "0x100", writes: 4 }, { address: "0x200", writes: 2 }],
        receivedGaps: [
          { address: "0x100", samples: 3, p50Ms: 5, p95Ms: 17, maxMs: 17 },
          { address: "0x200", samples: 1, p50Ms: 1, p95Ms: 1, maxMs: 1 },
        ],
      });
    } finally {
      rmSync(directory, { recursive: true, force: true });
    }
  });

  it("pools function samples across workers before ranking them", () => {
    const directory = mkdtempSync(path.join(tmpdir(), "rpcs3-worker-profiles-"));
    try {
      const profiles = [[1, 1, 2, 2, 2, 4], [1, 1, 3, 3, 3, 4]].map((samples, index) => {
        const profilePath = path.join(directory, `worker-${index}.cpuprofile`);
        const nodes = ["spu_thread::shared", "spu_thread::left", "spu_thread::right", ""].map((functionName, i) => ({
          id: i + 1, callFrame: { functionName },
        }));
        writeFileSync(profilePath, JSON.stringify({ ...profile(), nodes, samples }));
        return { profilePath, activeWorkSamples: samples.length };
      });
      const input = profiles[0].profilePath;
      writeFileSync(`${input}.targets.json`, JSON.stringify({ targets: profiles, clock: { offsetUs: -1_000_000, uncertaintyUs: 5 } }));
      const indexer = fileURLToPath(new URL("../scripts/query-profile.mjs", import.meta.url));
      const summary = execFileSync(process.execPath, [indexer, input, "--combine-workers", "--top", "1"], { encoding: "utf8" });
      expect(JSON.parse(summary)).toMatchObject([{
        role: "SPU", workers: 2, activeWorkSamples: 12,
        topFunctions: [{ name: "spu_thread::shared", samples: 4, pct: 33.33 }],
      }]);
      const report = path.join(directory, "report.json");
      writeFileSync(report, JSON.stringify({ result: { frames: [
        { emuFlipId: 12, hostTimeMs: 1000.19 },
        { emuFlipId: 13, hostTimeMs: 1000.29 },
      ] } }));
      const windowedSummary = execFileSync(process.execPath, [
        indexer, input, "--combine-workers", "--top", "1", "--cpu-report", report,
        "--gameplay-start-flip", "13", "--gameplay-end-flip", "13",
      ], { encoding: "utf8" });
      expect(JSON.parse(windowedSummary)).toMatchObject([{
        role: "SPU", workers: 2, activeWorkSamples: 2,
        activeSamplesPerFlip: 2, window: { firstFlip: 13, lastFlip: 13, flips: 1, clockUncertaintyUs: 5 },
        topFunctions: [{ name: "spu_thread::shared", samples: 2, pct: 100 }],
      }]);
    } finally {
      rmSync(directory, { recursive: true, force: true });
    }
  });

  it("compares captured state words at the exact reference flip", () => {
    const directory = mkdtempSync(path.join(tmpdir(), "rpcs3-state-reference-"));
    try {
      const indexer = fileURLToPath(new URL("../scripts/query-profile.mjs", import.meta.url));
      const report = path.join(directory, "report.json");
      const reference = path.join(directory, "native-flips.json");
      writeFileSync(reference, JSON.stringify({ stateProbe: { emuFlipId: 5, debugWords: { "0x10": 8, "0x20": 0 } } }));
      writeFileSync(report, JSON.stringify({ result: { frames: [
        { emuFlipId: 4, debugWords: { "0x10": 4 } },
        { emuFlipId: 5, debugWords: { "0x10": 8, "0x20": 0 } },
      ] } }));
      const args = [indexer, report, "--state-reference", reference];
      expect(JSON.parse(execFileSync(process.execPath, args, { encoding: "utf8" }))).toMatchObject({ flip: 5, compared: 2, differences: 0 });
      writeFileSync(report, JSON.stringify({ result: { emuFlipId: 4, debugWords: { "0x10": 8, "0x20": 0 } } }));
      expect(() => execFileSync(process.execPath, args, { stdio: "pipe" })).toThrow();
    } finally {
      rmSync(directory, { recursive: true, force: true });
    }
  });

  it("recovers the descriptor timeline from a faulting replay", () => {
    const directory = mkdtempSync(path.join(tmpdir(), "rpcs3-descriptor-report-"));
    try {
      const report = path.join(directory, "report.json");
      const indexer = fileURLToPath(new URL("../scripts/query-profile.mjs", import.meta.url));
      const put = "RPCS3 Web SPU watched EA history: seq=12 direction=PUT thread=0x2000003 pc=0x7f28 ea=0x135d0a18 word=0x3f800000 fingerprint=bbbbbbbbbbbbbbbb";
      writeFileSync(report, JSON.stringify({ browserConsole: [put,
        "RPCS3 Web PPU descriptor publish history: seq=11 thread=0x1000000 pc=0x00613d1c ea=0x135d0a18 word=0x14248b90 source_ea=0x135d0798 source_word=0x14248b90 fingerprint=aaaaaaaaaaaaaaaa",
        put,
        "RPCS3 Web SPU watched EA history: seq=13 direction=GET thread=0x2000000 pc=0x8bd8 ea=0x135d0a18 word=0x3f800000 code=21a00a5121a00ad333000082 transfer_ea=0x135d0980 lsa=0x3de90 size=0xf0 fingerprint=bbbbbbbbbbbbbbbb completed_flip=2",
      ] }));
      const output = execFileSync(process.execPath, [indexer, report, "--descriptor-timeline", "--top", "3"], { encoding: "utf8" });
      expect(JSON.parse(output)).toMatchObject({ records: 3, matches: 3, events: [
        { seq: 11, kind: "publish", sourceEa: "0x135d0798", sourceWord: "0x14248b90" },
        { seq: 12, kind: "put", word: "0x3f800000" },
        { seq: 13, kind: "get", word: "0x3f800000" },
      ] });
      const paired = execFileSync(process.execPath, [indexer, report, "--descriptor-get-pc", "0x8bd8"], { encoding: "utf8" });
      expect(JSON.parse(paired)).toMatchObject({ records: 3, matches: 1,
        observations: { publishedWord: 0, overwrittenWord: 1 }, reads: [{
        seq: 13, completedFlip: 2, word: "0x3f800000", code: "21a00a5121a00ad333000082", publicationsObserved: 1,
        transferEa: "0x135d0980", lsa: "0x0003de90", size: 0xf0, offset: 0x98,
        priorWrite: { seq: 12, kind: "put", word: "0x3f800000" },
        priorPublication: { seq: 11, kind: "publish", word: "0x14248b90" },
        priorPut: { seq: 12, kind: "put" },
        fingerprintMatchesPublication: false,
        fingerprintMatchesPut: true,
        putRelativeToPublication: "after",
      }] });
      const selected = execFileSync(process.execPath, [indexer, report, "--descriptor-get-pc", "0x8bd8",
        "--gameplay-start-flip", "3", "--gameplay-end-flip", "3"], { encoding: "utf8" });
      expect(JSON.parse(selected)).toMatchObject({ matches: 1 });
    } finally {
      rmSync(directory, { recursive: true, force: true });
    }
  });

  it("pairs native reads with publications outside the selected flip window", () => {
    const directory = mkdtempSync(path.join(tmpdir(), "rpcs3-native-descriptor-"));
    try {
      const log = path.join(directory, "native.log");
      const reference = path.join(directory, "flips.json");
      const indexer = fileURLToPath(new URL("../scripts/query-profile.mjs", import.meta.url));
      writeFileSync(reference, JSON.stringify({ frames: [
        { emuFlipId: 1, monotonicUs: 100 }, { emuFlipId: 2, monotonicUs: 200 },
      ] }));
      const addr = "ea=0x335d0a18";
      writeFileSync(log, [
        `RPCS3 native PPU publish probe: pc=0x613d1c ${addr} monotonicUs=80 word=0x34248b90 fingerprint=aaaaaaaaaaaaaaaa`,
        `RPCS3 native SPU DMA probe: direction=PUT thread=0x2000002 pc=0x7f48 ${addr} ls=0x13f80 size=0xd80 offset=0xa18 monotonicUs=75 word=0x3f800000`,
        `RPCS3 native SPU DMA probe: direction=GET thread=0x2000000 pc=0x8bd8 ${addr} ls=0x3de90 size=0xf0 offset=0x98 monotonicUs=120 word=0x34248b90 code=21a00a5121a00ad333000082 fingerprint=bbbbbbbbbbbbbbbb`,
      ].join("\n"));
      const summary = execFileSync(process.execPath, [indexer, log, "--native-dma-timeline",
        "--state-reference", reference, "--gameplay-start-flip", "2", "--gameplay-end-flip", "2",
        "--descriptor-get-pc", "0x8bd8"], { encoding: "utf8" });
      expect(JSON.parse(summary)).toMatchObject({ records: 3, matches: 1,
        observations: { publishedWord: 1, overwrittenWord: 0, noPublication: 0 },
        reads: [{ endingFlip: 2, code: "21a00a5121a00ad333000082", publicationsObserved: 1, priorPublication: { endingFlip: 1 },
          priorWrite: { direction: "PUBLISH", endingFlip: 1 },
          priorPut: { direction: "PUT", endingFlip: 1, word: "0x3f800000" },
          fingerprintMatchesPublication: false, fingerprintMatchesPut: null, putRelativeToPublication: "before" }],
      });
    } finally {
      rmSync(directory, { recursive: true, force: true });
    }
  });

  it("charges low-draw stalls and counts coalesced flips after gameplay starts", () => {
    const directory = mkdtempSync(path.join(tmpdir(), "rpcs3-gameplay-report-"));
    try {
      const report = path.join(directory, "report.json");
      const frames = [
        [0, 0, 0],
        [1, 20, 300],
        [2, 120, 300],
        [5, 200, 1200],
      ].map(([emuFlipId, hostTimeMs, draws]) => ({
        emuFlipId, hostTimeMs,
        directStats: { draws, ringUploadBytes: 16 * emuFlipId, streamUploadBytes: 8 * emuFlipId, streamReuseHits: emuFlipId,
          indexUploadBytes: 4 * emuFlipId, uniformRingGrows: Number(emuFlipId >= 2) },
        ppuAotDispatches: 10 + 5 * emuFlipId,
        spuAotTable: { dispatches: 20 + 7 * emuFlipId, wgslDispatches: 3 + emuFlipId,
          wgslRegions: 2 + emuFlipId, wgslInstructions: 256 + 32 * emuFlipId },
      }));
      const flipTimings = [
        { emuFlipId: 0, hostTimeMs: 100, vblankCount: 20, phasesUs: { draw: 999 } },
        { emuFlipId: 1, hostTimeMs: 140, vblankCount: 22, phasesUs: { draw: 100 } },
        { emuFlipId: 5, hostTimeMs: 300, vblankCount: 33, phasesUs: { draw: 300 } },
      ];
      writeFileSync(report, JSON.stringify({ result: { ok: true, frames, flipTimings, timingDrops: 2 } }));
      const indexer = fileURLToPath(new URL("../scripts/query-profile.mjs", import.meta.url));
      const summary = execFileSync(process.execPath, [indexer, report, "--gameplay-anchor-dpf", "300"], { encoding: "utf8" });
      expect(JSON.parse(summary)).toMatchObject({
        gameplayFlips: 5, meanMsPerFrame: 40, gameplayFps: 25,
        rsxTiming: { timedFlips: 2, dropped: 2, intervalCount: 1, intervalMs: { p50: 40, p95: 40 },
          vblanksBetweenFlips: { 2: 1 }, meanUs: { draw: 200 } },
      });
      const replayWindow = [indexer, report, "--replay-window", "--gameplay-start-flip", "2", "--gameplay-end-flip"];
      const exactSummary = execFileSync(process.execPath, [...replayWindow, "5"], { encoding: "utf8" });
      expect(JSON.parse(exactSummary)).toMatchObject({
        openingFlip: 1, closingFlip: 5, flips: 4, drawCount: 900, ringUploadBytes: 64,
        streamUploadBytes: 32, indexUploadBytes: 16, streamReuseHits: 4,
        ppuAotDispatches: 20, spuAotDispatches: 28,
        spuWgslDispatches: 4, spuWgslRegions: 4, spuWgslInstructions: 128,
      });
      expect(() => execFileSync(process.execPath, [...replayWindow, "6"], {
        encoding: "utf8", stdio: "pipe",
      })).toThrow(/Missing closing counter sample at flip 6/);
      const laterSummary = execFileSync(process.execPath, [
        indexer, report, "--gameplay-anchor-dpf", "300", "--gameplay-start-flip", "2",
      ], { encoding: "utf8" });
      expect(JSON.parse(laterSummary)).toMatchObject({
        gameplayFlips: 3, gameplayFps: 37.5,
        gameplayRingUploadBytes: 48, gameplayStreamUploadBytes: 24, gameplayIndexUploadBytes: 12,
        gameplayUniformUploadBytes: 12, gameplayStreamReuseHits: 3, uniformRingGrows: 1,
        gameplayPpuAotDispatches: 15, gameplaySpuAotDispatches: 21,
        rsxTiming: { timedFlips: 1, dropped: 2, meanUs: { draw: 300 } },
      });
    } finally {
      rmSync(directory, { recursive: true, force: true });
    }
  });

  it("selects the same absolute samples despite staggered profiler stops", () => {
    expect(windowed(profile(), 0, 0, 300, 600)).toEqual([2, 3, 4]);
    expect(windowed(profile(9000), 0, 0, 300, 600)).toEqual([2, 3, 4]);
  });
  it("selects call stacks from disjoint slow flip intervals", () => {
    const directory = mkdtempSync(path.join(tmpdir(), "rpcs3-flip-profile-"));
    try {
      const target = path.join(directory, "run.cpuprofile");
      const report = path.join(directory, "report.json");
      writeFileSync(target, JSON.stringify({
        startTime: 0, endTime: 150000,
        nodes: [
          { id: 1, callFrame: { functionName: "host" }, children: [2] },
          { id: 2, callFrame: { functionName: "guest" } },
        ],
        samples: [2, 2, 2, 2, 2, 2], timeDeltas: [15000, 25000, 30000, 25000, 20000, 30000],
      }));
      writeFileSync(`${target}.targets.json`, JSON.stringify({ clock: { offsetUs: 0, uncertaintyUs: 0 } }));
      writeFileSync(report, JSON.stringify({ result: {
        flipTimings: [0, 30, 80, 105, 150].map((hostTimeMs, emuFlipId) => ({
          hostTimeMs, emuFlipId, monotonicUs: hostTimeMs * 1000 + 1000,
          ...(emuFlipId === 2 ? { longestSemaphore: { address: 0x20300580, durationUs: 10000, startedUs: 36000 } } : {}),
          ...(emuFlipId === 4 ? { longestSemaphore: { address: 0x20300590, durationUs: 10000, startedUs: 140000 } } : {}),
        })),
      } }));
      const indexer = fileURLToPath(new URL("../scripts/query-profile.mjs", import.meta.url));
      const summary = execFileSync(process.execPath, [indexer, target, "--cpu-report", report,
        "--gameplay-start-flip", "1", "--gameplay-end-flip", "4", "--min-flip-ms", "33", "--callers", "guest"],
      { encoding: "utf8" });
      expect(JSON.parse(summary)).toMatchObject({
        window: { flips: 2, elapsedMs: 95, minFlipMs: 33 },
        totalSamples: 4,
        callers: [{ caller: "host", samples: 4 }],
      });
      const ranking = execFileSync(process.execPath, [indexer, target, "--cpu-report", report,
        "--gameplay-start-flip", "1", "--gameplay-end-flip", "4", "--min-flip-ms", "33"],
      { encoding: "utf8" });
      expect(JSON.parse(ranking)).toMatchObject({
        totalSamples: 4,
        topFunctions: [{ name: "guest", samples: 4, pct: 100 }],
      });
      const semaphore = [indexer, target, "--cpu-report", report, "--gameplay-start-flip", "1",
        "--gameplay-end-flip", "4", "--semaphore-address", "0x20300580"];
      expect(JSON.parse(execFileSync(process.execPath, semaphore, { encoding: "utf8" }))).toMatchObject({
        window: { flips: 1, elapsedMs: 50, semaphoreAddress: 0x20300580 },
        totalSamples: 2,
      });
      expect(JSON.parse(execFileSync(process.execPath, [...semaphore, "--semaphore-span"], { encoding: "utf8" }))).toMatchObject({
        window: { flips: 1, elapsedMs: 10, semaphoreSpan: true },
        totalSamples: 1,
      });
    } finally {
      rmSync(directory, { recursive: true, force: true });
    }
  });
  it("retains GC and unknown program time, excluding only known waits", () => {
    expect(workSampleCount(profile())).toBe(3);
    expect(selfTime(profile()).map((row) => row.name)).toContain("(garbage collector)");
    expect(selfTime(profile(), 25, { includeUnknown: true }).map((row) => row.name)).toContain("(program)");
  });
  it("counts coalesced guest flips rather than telemetry messages", () => {
    expect(frameCount({ emuFlipId: 105, frameSequence: 70 })).toBe(105);
    expect(frameCount({ workingSet: { flipCounter: 83 }, frameSequence: 70 })).toBe(83);
    expect(frameCount({ emuFlipId: 0, frameSequence: 70 })).toBe(0);
  });
  it("separates spin-wait frames from active work and classifies worker roles", () => {
    const spinProfile = {
      startTime: 0, endTime: 500,
      nodes: [
        { id: 1, callFrame: { functionName: "semaphore_acquire" } },
        { id: 2, callFrame: { functionName: "spin_on_cacheline_once" } },
        { id: 3, callFrame: { functionName: "WebGPUDirectGSRender::do_local_task" } },
      ],
      samples: [1, 2, 1, 3], timeDeltas: [100, 100, 100, 100],
    };
    expect(workSampleCount(spinProfile)).toBe(4);
    expect(activeWorkSampleCount(spinProfile)).toBe(1);
    expect(classifyWorkerProfile(spinProfile)).toBe("RSX");
    expect(selfTime(spinProfile, 10, { excludeSpinWaits: true }).map((r) => r.name)).toEqual(["WebGPUDirectGSRender::do_local_task"]);
  });
});
