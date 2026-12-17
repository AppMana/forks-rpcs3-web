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
