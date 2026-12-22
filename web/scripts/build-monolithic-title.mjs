// Reusable, title-agnostic monolithic builder:
// builds P1 direct-call EBOOT.BIN static archive + pruned SPU static archive
// (using --spu-prune-unused and --spu-lift-cache by default) and links them into
// a single rpcs3-<name>.wasm binary. Pass --fast-link for rapid C++ iteration
// (skips whole-module Binaryen wasm-opt -O3).
//
// Usage:
//   node web/scripts/build-monolithic-title.mjs --disc=ISO --firmware=DEV_FLASH --out=DIR --name=TITLE [--spu-lift-cache=DIR] [--fast-link] [--jobs=N]
import { execFileSync } from "node:child_process";
import { mkdirSync } from "node:fs";
import { resolve, join } from "node:path";
import { fileURLToPath } from "node:url";

const args = process.argv.slice(2);
const opt = (name) => args.find((a) => a.startsWith(`--${name}=`))?.slice(name.length + 3);
const disc = opt("disc");
const firmware = opt("firmware");
const outDir = opt("out");
const name = opt("name") || "title";
const jobs = opt("jobs") || "16";
const fastLink = args.includes("--fast-link");
const lto = args.includes("--lto");
const memory64 = args.includes("--memory64");
const noMemoryGrowth = args.includes("--no-memory-growth");
const returnDispatch = args.includes("--return-dispatch");
const prxLibs = opt("prx-libs") || "";
const spuLiftCache = opt("spu-lift-cache") || join(outDir || "/tmp", "spu-lift-cache");
const pruneUnused = !args.includes("--no-spu-prune-unused");

if (!disc || !firmware || !outDir) {
  throw new Error("usage: build-monolithic-title.mjs --disc=ISO --firmware=DEV_FLASH --out=DIR [--name=TITLE] [--spu-lift-cache=DIR] [--fast-link] [--jobs=N]");
}

const repoRoot = fileURLToPath(new URL("../..", import.meta.url));
const buildRoot = resolve(outDir);
const spuOut = join(buildRoot, "spu");
const ppuOut = join(buildRoot, "ppu");
const wasmBuildDir = join(repoRoot, `build-rpcs3-web-static-${name}`);
mkdirSync(spuOut, { recursive: true });
mkdirSync(ppuOut, { recursive: true });

// 1. Build pruned SPU static archive with persistent lift cache.
const spuArgs = [
  join(repoRoot, "web/scripts/build-title-aot.mjs"),
  `--firmware=${resolve(firmware)}`,
  `--disc=${resolve(disc)}`,
  `--out=${spuOut}`,
  "--spu-only",
  "--spu-static-lib",
  "--spu-chain",
  "--spu-shard-by-image",
  `--spu-lift-cache=${resolve(spuLiftCache)}`,
  `--jobs=${jobs}`,
  ...(pruneUnused ? ["--spu-prune-unused"] : []),
  ...(memory64 ? ["--memory64"] : []),
];
execFileSync(process.execPath, spuArgs, { cwd: repoRoot, stdio: "inherit" });

// 2. Configure and link single monolithic rpcs3-<name>.wasm.
const cmakeArgs = [
  "-S", repoRoot,
  "-B", wasmBuildDir,
  "-G", "Ninja",
  "-DRPCS3_WEB=ON",
  "-DRPCS3_WEB_PROFILE=OFF",
  "-DRPCS3_WEB_RUNTIME_ASSERTIONS=OFF",
  "-DRPCS3_WEB_JSPI=ON",
  "-DRPCS3_WEB_SIMD=ON",
  `-DRPCS3_WEB_FAST_LINK=${fastLink ? "ON" : "OFF"}`,
  `-DRPCS3_WEB_LTO=${lto ? "ON" : "OFF"}`,
  `-DRPCS3_WEB_MEMORY64=${memory64 ? "ON" : "OFF"}`,
  `-DRPCS3_WEB_ALLOW_MEMORY_GROWTH=${noMemoryGrowth ? "OFF" : "ON"}`,
  `-DRPCS3_STATIC_TITLE_LIB=${join(ppuOut, "libEBOOT_BIN_static.a")}`,
  `-DRPCS3_STATIC_TITLE_REGISTER_CPP=${join(ppuOut, "EBOOT_BIN_static_register.cpp")}`,
  `-DRPCS3_STATIC_SPU_LIB=${join(spuOut, "spu/libspu_static.a")}`,
  `-DRPCS3_STATIC_SPU_REGISTER_CPP=${join(spuOut, "spu/spu_static_register.cpp")}`,
  ...(prxLibs ? [`-DRPCS3_STATIC_PRX_LIBS=${prxLibs}`] : []),
  `-DRPCS3_STATIC_OUTPUT_NAME=rpcs3-${name}`,
  "-DCMAKE_CXX_SCAN_FOR_MODULES=OFF",
  "-DCMAKE_BUILD_TYPE=Release",
];
execFileSync("emcmake", ["cmake", ...cmakeArgs], { cwd: repoRoot, stdio: "inherit" });
execFileSync("cmake", ["--build", wasmBuildDir, "--target", "rpcs3_web_runtime", "-j", jobs], {
  cwd: repoRoot,
  stdio: "inherit",
});
