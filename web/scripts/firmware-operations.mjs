// An import binding describes only the PPU call. Track downstream execution
// separately. This metadata is diagnostic and never authorizes a substitution.
const operations = new Map();
function register(module, operation, dependency, names) {
  for (const name of names) operations.set(module + "/" + name, { operation, dependency });
}

register("cellSpurs", "SubmitJobChain", "spurs.jobPolicy", [
  "cellSpursCreateJobChainWithAttribute", "cellSpursRunJobChain", "cellSpursAddUrgentCommand",
]);
register("cellSpurs", "RetireJobChain", "spurs.jobPolicy", [
  "cellSpursJoinJobChain", "cellSpursShutdownJobChain",
]);
register("cellSpurs", "ScheduleWorkload", "spurs.kernel", [
  "cellSpursInitializeWithAttribute2", "cellSpursAddWorkloadWithAttribute",
  "cellSpursReadyCountStore", "cellSpursRequestIdleSpu", "cellSpursSetPriorities",
]);
register("cellSpurs", "ShutdownWorkload", "spurs.systemService", [
  "cellSpursFinalize", "cellSpursWaitForWorkloadShutdown", "cellSpursShutdownWorkload",
]);
register("cellSpurs", "ScheduleTask", "spurs.tasksetPolicy", [
  "cellSpursCreateTaskset", "cellSpursCreateTasksetWithAttribute", "cellSpursCreateTask",
  "cellSpursCreateTaskWithAttribute", "_cellSpursSendSignal",
]);
register("cellFiber", "ResumeFiber", "fiber.scheduler", [
  "cellFiberPpuRunFibers", "cellFiberPpuYield", "cellFiberPpuExit",
  "cellFiberPpuWaitFlag", "cellFiberPpuWaitSignal",
]);
register("cellFiber", "CreateFiber", "fiber.scheduler", ["cellFiberPpuCreateFiber"]);
register("cellFiber", "JoinFiber", "fiber.scheduler", ["cellFiberPpuJoinFiber"]);
register("cellGcmSys", "InitializeGraphics", "gcm.sharedState", [
  "_cellGcmInitBody", "_cellGcmFunc15", "cellGcmSetDefaultFifoSize",
  "cellGcmGetDefaultCommandWordSize", "cellGcmGetDefaultSegmentWordSize",
]);

const incomplete = new Set(["cellGcmSys/_cellGcmFunc15", "cellGcmSys/cellGcmSetDefaultFifoSize"]);

export function firmwareOperation({ module, name, policy, providers }) {
  const key = module + "/" + name;
  const operation = operations.get(key);
  const stub = incomplete.has(key);
  let coverage = "unverified";
  if (policy === "guest-aot") {
    const sources = new Set(providers?.map(({ executable }) =>
      executable.startsWith("firmware/") ? "firmware-aot" : "game-aot"));
    coverage = sources.size === 1 ? [...sources][0] : "unknown-aot";
  } else if (policy === "hle" || policy === "hle-with-firmware-resources") {
    if (stub) coverage = "incomplete-hle";
    else if (operation) coverage = "partial-hle";
  } else {
    coverage = policy;
  }
  return { coverage, ...operation, ...(stub && { incompleteImplementation: true }) };
}

// Counters are process-wide. Never attribute one NID's calls to every
// importing executable or guess between modules that share a symbol.
export function rankImportCalls(modules, profile, { search, top }) {
  if (!Array.isArray(profile?.calls)) throw new Error("Missing importProfile, collect RPCS3_SPU_PROFILE_START_FLIP");
  const symbols = new Map();
  for (const { imports } of modules) {
    for (const entry of imports) {
      const candidates = symbols.get(entry.fnid) ?? new Map();
      candidates.set(entry.module, entry);
      symbols.set(entry.fnid, candidates);
    }
  }
  const rows = profile.calls.map(call => {
    const operation = fiberContextOperations.get(call.fnid);
    if (operation) {
      return { ...call, candidates: ["cellFiber." + operation], audit: { operation, coverage: "hle" } };
    }
    if (call.provider) {
      const { module, fnid } = call.provider;
      const entry = symbols.get(fnid)?.get(module);
      const name = entry?.name ?? `0x${fnid.toString(16).padStart(8, "0")}`;
      return {
        ...call, candidates: [`${module}.${name}`],
        ...(entry && { staticLinkPolicy: entry.policy }),
        audit: firmwareOperation({ module, name, policy: "hle" }),
      };
    }
    const entries = [...(symbols.get(call.fnid)?.values() ?? [])];
    const candidates = entries.map(({ module, name }) => [module, name].filter(Boolean).join("."));
    return { ...call, candidates, ...(entries.length === 1 && { audit: firmwareOperation(entries[0]) }) };
  }).filter(row => !search || search.test([row.fnid, ...row.candidates, row.audit?.dependency].join(" ")));
  rows.sort((a, b) => (b.guest + b.hle) - (a.guest + a.hle) || a.fnid - b.fnid);
  const sum = key => rows.reduce((n, row) => n + row[key], 0);
  return { type: "rpcs3-observed-imports", dropped: profile.dropped, symbols: rows.length,
    unmatched: rows.filter(row => !row.candidates.length).length,
    ambiguous: rows.filter(row => row.candidates.length > 1).length,
    hle: sum("hle"), guest: sum("guest"), transfers: sum("transfers"), calls: rows.slice(0, top) };
}

const fiberContextOperations = new Map([
  [0xf1be0001, "SaveFiberContext"],
  [0xf1be0002, "RestoreFiberContext"],
  [0xf1be0003, "CallOnFiberStack"],
]);

// Only join explicit resource images. The resident kernel and shared
// fragments can also appear under another image in the symbol catalog.
export function summarizeSpuPolicies(modules, comparison) {
  if (comparison.type !== "rpcs3-spu-edge-comparison" || !Array.isArray(comparison.sources))
    throw new Error("Expected an edge comparison with --spu-catalog");
  for (const key of ["baselineSamples", "currentSamples"]) {
    if (comparison.sources.reduce((sum, row) => sum + row[key], 0) !== comparison[key])
      throw new Error("Incomplete source list, remove --search and increase --top for the edge comparison");
  }
  const policies = [];
  for (const { kind, file, firmwareResources: resources } of modules) {
    if (kind !== "firmware" || !resources) continue;
    for (const [policy, image] of [
      ["spurs.systemService", resources.spursInitialization?.systemWorkload],
      ["spurs.tasksetPolicy", resources.spursTaskset?.policyModule],
      ["spurs.exitCode", resources.spursTaskset?.exitCodeProgram],
      ["spurs.jobPolicy", resources.spursJobChain?.policyModule],
    ]) {
      if (image?.segment !== 0 || !Number.isInteger(image.offset)) continue;
      const source = kind + "/" + file + " overlay 0x" + image.offset.toString(16);
      const attributed = comparison.sources.filter(row => row.source.startsWith(source + "/"));
      const sum = key => attributed.reduce((count, row) => count + row[key], 0);
      policies.push({ policy, source, baselineSamples: sum("baselineSamples"), currentSamples: sum("currentSamples") });
    }
  }
  const { baselineSamples, currentSamples, baselineDropped, currentDropped } = comparison;
  return { baselineSamples, currentSamples, baselineDropped, currentDropped, policies };
}
