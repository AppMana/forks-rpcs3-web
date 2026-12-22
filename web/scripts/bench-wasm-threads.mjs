// Compiles and runs the standalone Wasm multithreading microbenchmark across
// dlmalloc, emmalloc, and mimalloc in Node/V8 without rebuilding RPCS3.
//
// Usage:
//   node web/scripts/bench-wasm-threads.mjs
import { execFileSync } from "node:child_process";
import { mkdirSync } from "node:fs";
import { homedir } from "node:os";
import { join, resolve } from "node:path";

const repoRoot = resolve(import.meta.dirname, "../..");
const src = join(repoRoot, "web/host/bench_wasm_threads.cpp");
const outDir = "/tmp/rpcs3-wasm-thread-bench";
mkdirSync(outDir, { recursive: true });

const empp = join(homedir(), ".cache/emsdk-6.0.8/upstream/emscripten/em++");
const allocators = ["dlmalloc", "emmalloc", "mimalloc"];

for (const alloc of allocators) {
  const out = join(outDir, `bench_${alloc}.cjs`);
  execFileSync(
    empp,
    [
      src,
      "-O3",
      "-std=c++20",
      "-pthread",
      "-sPTHREAD_POOL_SIZE=8",
      "-sALLOW_MEMORY_GROWTH=1",
      "-sEXIT_RUNTIME=1",
      `-sMALLOC=${alloc}`,
      `-DBENCH_ALLOC_LABEL="${alloc}"`,
      "-o",
      out,
    ],
    { stdio: "inherit" },
  );
  console.log(`\n=== ${alloc} ===`);
  execFileSync(process.execPath, [out], { stdio: "inherit" });
}
