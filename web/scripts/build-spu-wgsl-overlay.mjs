#!/usr/bin/env node
import { execFileSync } from "node:child_process";
import { createHash } from "node:crypto";
import { mkdirSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join, relative, resolve, sep } from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";
import {
  compileSpuBlockToWgsl, compileSpuRegionToWgsl, packSpuWgslRegisters, spuWgslDirectTargets, spuWgslEntryPrefixLength,
} from "../public/rpcs3-spu-wgsl.mjs";

const [basePath, imagePath, catalogPath, outputPath, ...options] = process.argv.slice(2);
const imageOption = "--image=";
const entryOption = "--entry=";
if (!outputPath || options.some(option => option !== "--legacy-counters" && option !== "--link-direct-exits"
  && !(option.startsWith(imageOption) && option.length > imageOption.length)
  && !(option.startsWith(entryOption) && option.length > entryOption.length))) {
  throw new Error("usage: build-spu-wgsl-overlay.mjs BASE_MANIFEST LOCAL_STORE PROGRAM_CATALOG OUTPUT_DIRECTORY [--legacy-counters] [--image=LOCAL_STORE ...] [--entry=PC ...] [--link-direct-exits]");
}
const linkDirectExits = options.includes("--link-direct-exits");
const imagePaths = [imagePath, ...options.filter(option => option.startsWith(imageOption)).map(option => option.slice(imageOption.length))];
const output = resolve(outputPath);
const manifestPath = join(output, "manifest.json");
if (manifestPath === resolve(basePath)) throw new Error("output must differ from the base manifest");
let baseUrl = pathToFileURL(resolve(basePath));
let manifest = JSON.parse(readFileSync(baseUrl, "utf8"));
if (manifest.kind !== "spu" || manifest.version !== 1 || !manifest.parts?.length) {
  throw new Error("expected a prebuilt SPU bundle");
}
const rebase = url => {
  const path = new URL(url, baseUrl);
  return relative(output, fileURLToPath(path)).split(sep).map(encodeURIComponent).join("/") + path.search + path.hash;
};

const catalog = JSON.parse(readFileSync(catalogPath, "utf8"));
const entries = [...new Set(catalog.map(program => program.pc))];
const requestedEntries = new Set(options.filter(option => option.startsWith(entryOption)).map(option => Number(option.slice(entryOption.length))));
const localStoreBytes = 256 * 1024;
if (!entries.length || entries.some(pc => !Number.isInteger(pc) || pc < 0 || pc >= localStoreBytes || (pc & 3))) {
  throw new Error("expected aligned SPU program entries");
}
const roots = requestedEntries.size ? entries.filter(pc => requestedEntries.has(pc)) : entries;
if (requestedEntries.size && roots.length !== requestedEntries.size) throw new Error("requested SPU entry is not in the program catalog");

const shaders = new Map();
const kernels = new Map();
const exitsByImage = new Map();
for (const sourcePath of imagePaths) {
  const image = readFileSync(sourcePath);
  if (image.length !== localStoreBytes) throw new Error(`expected a 256 KiB SPU local-store image: ${sourcePath}`);
  const words = new Uint32Array(image.length / 4);
  for (let i = 0; i < words.length; i++) words[i] = image.readUInt32BE(i * 4);
  const blocks = new Map(entries.map(pc => [pc, null]));
  const exits = new Set();
  const lift = pc => {
    if (!blocks.has(pc)) return undefined;
    if (!blocks.get(pc)) blocks.set(pc, compileSpuBlockToWgsl(pc, words));
    return blocks.get(pc);
  };

  for (const entryPc of roots) {
    const block = lift(entryPc);
    if (!block.supportsGpuDispatch) continue;
    const region = compileSpuRegionToWgsl(block, lift);
    if ((region.minCycles ?? spuWgslEntryPrefixLength(region.inputWords)) < 8) continue;
    const shader = packSpuWgslRegisters(region, { compactCounters: !options.includes("--legacy-counters") });
    const hash = createHash("sha256").update(shader.wgsl).digest("hex");
    const url = `wgsl/${hash}.wgsl`;
    const kernel = {
      entryPc, inputWords: shader.inputWords, registers: shader.registers, packedCounters: shader.packedCounters,
      localReads: shader.localReads, localWrites: shader.localWrites, continuations: shader.continuations, minCycles: shader.minCycles,
      entryLocalReads: shader.entryLocalReads, entryLocalWrites: shader.entryLocalWrites,
      maxCycles: shader.maxCycles, initializesCounters: shader.initializesCounters, entryPoint: shader.entryFnName, url,
    };
    shaders.set(url, shader.wgsl);
    // Identical shaders can match different original instruction words.
    kernels.set(JSON.stringify(kernel), kernel);
    if (linkDirectExits) {
      for (const block of [kernel, ...(kernel.continuations ?? [])]) {
        for (const target of spuWgslDirectTargets(block)) exits.add(target);
      }
    }
  }
  if (exits.size) exitsByImage.set(sourcePath, exits);
}
const wgsl = [...kernels.values()];
if (!wgsl.length) throw new Error("no WGSL kernels matched the local-store image");
if (exitsByImage.size) {
  const compiler = process.env.RPCS3_PS3RECOMP
    ?? fileURLToPath(new URL("../../build-rpcs3-native/bin/ps3recomp", import.meta.url));
  const bundler = fileURLToPath(new URL("./build-spu-aot-bundle.mjs", import.meta.url));
  const continuationDirectory = join(output, "continuations");
  const ir = mkdtempSync(join(tmpdir(), "rpcs3-wgsl-continuations-"));
  try {
    for (const [sourcePath, exits] of exitsByImage) {
      execFileSync(compiler, [
        "spu-ir", sourcePath, "-o", ir, ...[...exits].flatMap(pc => ["--entry", `0x${pc.toString(16)}`]),
      ], { stdio: "inherit" });
    }
    execFileSync(process.execPath, [
      bundler, ir, continuationDirectory, `--base-manifest=${resolve(basePath)}`,
    ], { stdio: "inherit" });
    baseUrl = pathToFileURL(join(continuationDirectory, "manifest.json"));
    manifest = JSON.parse(readFileSync(baseUrl, "utf8"));
  } finally {
    rmSync(ir, { recursive: true, force: true });
  }
}
mkdirSync(join(output, "wgsl"), { recursive: true });
for (const [url, source] of shaders) writeFileSync(join(output, url), source);
const parts = manifest.parts.map(part => ({ ...part, url: rebase(part.url) }));
writeFileSync(manifestPath, `${JSON.stringify({ ...manifest, parts, wgsl }, null, 2)}\n`);
console.log(`SPU WGSL overlay: ${wgsl.length} kernels from ${imagePaths.length} images, ${wgsl.filter(kernel => kernel.packedCounters).length} with packed counters, ${wgsl.filter(kernel => kernel.localWrites.length || kernel.entryLocalWrites.length).length} with local-store writes`);
