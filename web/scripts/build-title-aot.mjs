#!/usr/bin/env node
import { firmwareOperation } from "./firmware-operations.mjs";
import { execFileSync, spawnSync } from "node:child_process";
import { createHash } from "node:crypto";
import { closeSync, mkdirSync, mkdtempSync, openSync, readFileSync, readdirSync, renameSync, rmSync, statSync, symlinkSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { basename, dirname, join, relative, resolve, sep } from "node:path";
import { fileURLToPath } from "node:url";
import { compileSpuBlockToWgsl, compileSpuRegionToWgsl, packSpuWgslRegisters, spuWgslDirectTargets, spuWgslEntryPrefixLength } from "../public/rpcs3-spu-wgsl.mjs";

const args = process.argv.slice(2);
const option = (name) => args.find((arg) => arg.startsWith(`--${name}=`))?.slice(name.length + 3);
const firmwareArg = option("firmware");
const discArg = option("disc");
const outputArg = option("out");
const relinkHle = args.includes("--relink-hle");
const linkReportOnly = relinkHle || args.includes("--link-report-only");
const spuCatalogOnly = args.includes("--spu-catalog-only");
const spuCatalogSource = option("spu-catalog-source");
const spuOnly = spuCatalogOnly || args.includes("--spu-only");
const spuLiftCache = option("spu-lift-cache");
const ppuOnly = args.includes("--ppu-only");
const adoptExistingPpu = args.includes("--adopt-existing-ppu");
const spuChain = args.includes("--spu-chain");
const spuStaticLib = args.includes("--spu-static-lib");
const memory64 = args.includes("--memory64") || process.env.RPCS3_WASM64 === "1";
// ps3recomp picks its IR target triple from this variable; the bundler and the
// lift cache below key on the same mode so wasm32 and wasm64 lifts never mix.
if (memory64) process.env.RPCS3_WASM64 = "1";
const spuPruneUnused = args.includes("--spu-prune-unused");
// Firmware SPU modules never used by PS3 game gameplay (Blu-ray players, PS2/PSP
// emulators, video/audio encoders, and HLE-replaced media decoders).
const unusedFirmwareSpuModules = new Set([
  "bdj.self", "bdp_bdmv.self", "bdp_bdvd.self", "pemucorelib.sprx",
  "libmvcdec.sprx", "libdtshddec.sprx", "libavcdec.sprx", "libavcenc.sprx",
  "libavcenc_small.sprx", "libsjvtd.sprx", "libm4aacdec.sprx",
  "libm4aacdec2ch.sprx", "libm2aacdec.sprx", "libddpdec.sprx",
  "libsmvd4.sprx", "libsmvd2.sprx", "libm4venc.sprx", "libwmadec.sprx",
  "libtiffdec.sprx", "libtrhddec.sprx", "libat3enc.sprx", "libvpost.sprx",
  "libapostsrc.sprx", "libapostsrc_eqalc.sprx", "libapostsrc_mini.sprx",
]);
const gameRuntimeFirmware = args.includes("--game-runtime-firmware");
const profileSpuEdges = args.includes("--spu-profile-edges");
const spuEdgeProfile = option("spu-edge-profile");
const spuRegionSymbol = option("spu-region-symbol");
const keepSpuLinkInputs = args.includes("--keep-spu-link-inputs");
const shardSpuByImage = args.includes("--spu-shard-by-image");
const collectSpuPrograms = Boolean(spuEdgeProfile || spuCatalogOnly || keepSpuLinkInputs || shardSpuByImage);
const packWgslRegisters = args.includes("--pack-spu-wgsl-registers");
if (!firmwareArg || !discArg || !outputArg) {
  throw new Error("usage: build-title-aot.mjs --firmware=DEV_FLASH --disc=ISO --out=DIR [--game-data=DIR] [--game-runtime-firmware] [--link-report-only | --relink-hle | --spu-only | --spu-catalog-only [--spu-catalog-source=firmware|disc|game-data] | --ppu-only] [--spu-overlays=JSON] [--compiler=PATH] [--jobs=N] [--no-ppu-regions] [--inline-ppu-writes] [--adopt-existing-ppu] [--spu-lift-cache=DIR] [--pack-spu-wgsl-registers] [--spu-chain] [--spu-profile-edges | --spu-edge-profile=JSON [--spu-region-symbol=REGEX]] [--spu-shard-by-image] [--keep-spu-link-inputs]");
}
if (profileSpuEdges && spuEdgeProfile) throw new Error("choose either SPU edge sampling or a recorded SPU edge profile");
if (spuCatalogSource !== undefined && (!spuCatalogOnly || !["firmware", "disc", "game-data"].includes(spuCatalogSource))) {
  throw new Error("--spu-catalog-source requires --spu-catalog-only and firmware, disc, or game-data");
}
if (spuCatalogSource === "game-data" && !option("game-data")) throw new Error("game-data catalog requires --game-data");
if (spuRegionSymbol !== undefined && (!spuRegionSymbol || !spuEdgeProfile)) {
  throw new Error("--spu-region-symbol requires a nonempty pattern and --spu-edge-profile");
}
if (spuOnly && linkReportOnly) throw new Error("--spu-only cannot be combined with PPU link reporting");
if (ppuOnly && (spuOnly || linkReportOnly || profileSpuEdges || spuEdgeProfile)) throw new Error("--ppu-only requires a PPU build without SPU profiling");
if (keepSpuLinkInputs && (linkReportOnly || ppuOnly)) {
  throw new Error("--keep-spu-link-inputs requires an SPU build");
}
const jobs = Number(option("jobs") ?? 8);
if (!Number.isSafeInteger(jobs) || jobs < 1) throw new Error("--jobs must be a positive integer");
const compiler = resolve(option("compiler") ?? fileURLToPath(new URL("../../build-rpcs3-native/bin/ps3recomp", import.meta.url)));
const spuBundler = fileURLToPath(new URL("./build-spu-aot-bundle.mjs", import.meta.url));
const output = resolve(outputArg);
const ppuRegions = args.includes("--no-ppu-regions") ? ["--no-regions"] : [];
const ppuStores = args.includes("--inline-ppu-writes") ? ["--inline-writes"] : [];
// The web core only registers bundles built with return dispatch
// (the worker rejects returnDispatch=false), so it is the default;
// RPCS3_RETURN_DISPATCH=0 opts out for non-web experiments.
const ppuReturnDispatch = process.env.RPCS3_RETURN_DISPATCH === "0" && !args.includes("--return-dispatch")
  ? [] : ["--return-dispatch"];
const ppuCodegenEnvironment = Object.fromEntries([
  "RPCS3_PPU_BACKEND", "RPCS3_PPU_LLVM_OPT", "RPCS3_PPU_WASM_INLINE_READS",
  "RPCS3_PPU_WASM_INLINE_WRITES", "RPCS3_PPU_WASM_TRACE_WRITE_PC",
].filter(key => Object.hasOwn(process.env, key)).map(key => [key, process.env[key]]));
const executable = /(?:\.(?:elf|self|spu|s?prx)|^eboot\.bin)$/i;
const prxExecutable = /\.s?prx$/i;
const standaloneFirmwareApps = new Set(["bdplayer", "ps1emu", "ps2emu", "pspemu", "vsh"]);
const libsreSha256 = "71bd866d0bb6fec74800cfb16bd6c7da55661c49a2aabdfd40b05f0e61d46bb0";
const lbp2DiscEbootSha256 = "69b1b38d8b1445cfb7427a55b0fc2b8f2724f3aabdea3b6d436bc474b5dbb538";
const lbp2EbootHashes = [
  lbp2DiscEbootSha256,
  "3cee0fa3e0867405c31df2d9e9f9f3921ec6712b864c47070f19f9aad922cc99",
];
// The SPURS ABI exposes the taskset policy module's main and syscall entries.
const spursTasksetEntries = [0xa00, 0xa70];
const lbp2JobArchive = {
  sha256: "9845ba2d4c96f1fe643ba9d3be9387422baa33be8c67868f39e1c4d06e9eb4f9",
  archiveFile: "PS3_GAME/USRDIR/DATA.SDAT",
  kernelSha256: libsreSha256,
  offset: 0,
};
// SPURS DMA-loads these raw workloads over the resident kernel's local store.
// Match exact executables before using their source addresses.
const spuOverlays = [
  { sha256: libsreSha256, kernelSha256: libsreSha256, spursResource: "spursInitialization", resourceImage: "systemWorkload", loadAddress: 0xa00, entries: [0xa00, 0xcc8], required: true },
  { sha256: libsreSha256, kernelSha256: libsreSha256, spursResource: "spursTaskset", resourceImage: "policyModule", loadAddress: spursTasksetEntries[0], entries: spursTasksetEntries, required: true },
  { sha256: libsreSha256, kernelSha256: libsreSha256, spursResource: "spursTaskset", resourceImage: "exitCodeProgram", loadAddress: 0x10000, entries: [0x10000], required: true },
  { sha256: libsreSha256, kernelSha256: libsreSha256, spursResource: "spursJobChain", resourceImage: "policyModule", loadAddress: 0xa00, entries: [0xa00], required: true },
  ...lbp2EbootHashes.flatMap(sha256 => [
    { sha256, kernelSha256: libsreSha256, offset: 0xc46200, size: 0x2f80, loadAddress: 0xa00, entries: [0xa00, 0x2310] },
    ...(sha256 === lbp2DiscEbootSha256 ? [
      { sha256, kernelSha256: libsreSha256, offset: 0xbfc780, size: 0x14000, loadAddress: 0x3000, entries: [0xbf18, 0xcdf8] },
      { sha256, kernelSha256: libsreSha256, offset: 0xc43e80, size: 0x1df0, loadAddress: 0x21ea0, entries: [] },
      { sha256, kernelSha256: libsreSha256, offset: 0xc3fc80, size: 0x3bc0, loadAddress: 0x32d40, entries: [] },
      { sha256, kernelSha256: libsreSha256, offset: 0xc23880, size: 0x860, loadAddress: 0x22070, entries: [] },
      { sha256, kernelSha256: libsreSha256, offset: 0xc3a480, size: 0x3190, loadAddress: 0x29f20, entries: [] },
      { sha256, kernelSha256: libsreSha256, offset: 0xc32780, size: 0x1100, loadAddress: 0x220a0, entries: [] },
    ] : [
      { sha256, kernelSha256: libsreSha256, offset: 0xc04780, size: 0x4000, loadAddress: 0xb000, entries: [0xbf18, 0xcdf8] },
    ]),
  ]),
  { ...lbp2JobArchive, zlibOffset: 0x12ab4a, size: 0x2a90, loadAddress: 0xc000, entries: [0xdd40] },
  { ...lbp2JobArchive, discoverJobs: true },
];
const overlayPath = option("spu-overlays");
const spuMissPaths = args.filter((a) => a.startsWith("--spu-misses=")).map((a) => a.slice("--spu-misses=".length)).filter(Boolean);
if (overlayPath) {
  const config = JSON.parse(readFileSync(overlayPath, "utf8"));
  if (config?.version !== 1 || !Array.isArray(config.overlays)) throw new Error("Unsupported SPU overlay configuration");
  const alignedAddress = (value, limit) => Number.isSafeInteger(value) && value >= 0 && value < limit && value % 4 === 0;
  for (const overlay of config.overlays) {
    const { sha256, kernelSha256, offset, size, loadAddress, entries, file } = overlay;
    if (![sha256, kernelSha256].every(hash => typeof hash === "string" && /^[0-9a-f]{64}$/.test(hash))
      || !alignedAddress(offset, 0x1_0000_0000) || !alignedAddress(size, 0x40004) || size === 0
      || !alignedAddress(loadAddress, 0x40000) || size + loadAddress > 0x40000
      || (file !== undefined && (typeof file !== "string" || !file))
      || !Array.isArray(entries) || !entries.length
      || !entries.every(pc => alignedAddress(pc, 0x40000))) {
      throw new Error(`Invalid SPU overlay in ${overlayPath}`);
    }
    const rawFile = file === undefined ? undefined : resolve(dirname(overlayPath), file);
    if (rawFile) {
      const bytes = readFileSync(rawFile);
      if (offset + size > bytes.length || createHash("sha256").update(bytes).digest("hex") !== sha256) {
        throw new Error(`SPU overlay hash or source range does not match ${rawFile}`);
      }
    }
    spuOverlays.push({ sha256, kernelSha256, offset, size, loadAddress, entries, rawFile, required: true });
  }
}
const overlayInputs = new Set(spuOverlays.flatMap(({ sha256, kernelSha256 }) => [sha256, kernelSha256]));
const overlayArchives = new Set(spuOverlays.map(({ archiveFile }) => archiveFile).filter(Boolean));

function run(command, parameters, label, stdout = "ignore") {
  const result = spawnSync(command, parameters, { stdio: ["ignore", stdout, "inherit"] });
  if (result.error) throw result.error;
  if (result.status !== 0) throw new Error(`${label} failed (${result.signal ?? result.status})`);
}

function extractDisc(iso, directory) {
  const readListing = (options) => execFileSync("isoinfo", [...options, "-f", "-i", iso], {
    encoding: "utf8",
    maxBuffer: 16 * 1024 * 1024,
  }).split("\n").filter(Boolean);
  let options = ["-J"];
  let names = readListing(options);
  if (!names.length) {
    options = [];
    names = readListing(options);
  }
  mkdirSync(directory);
  const archives = new Map();
  for (const name of names) {
    const file = name.replace(/^\//, "").replace(/;\d+$/, "");
    const archive = !linkReportOnly && !ppuOnly && overlayArchives.has(file.toUpperCase());
    if (!archive && !executable.test(basename(file))) continue;
    if (file.split("/").some((part) => !part || part === "." || part === "..")) {
      throw new Error(`Invalid disc file name: ${name}`);
    }
    const path = join(directory, file);
    mkdirSync(dirname(path), { recursive: true });
    const fd = openSync(path, "wx");
    try {
      run("isoinfo", [...options, "-i", iso, "-x", name], `Extract disc file ${name}`, fd);
    } finally {
      closeSync(fd);
    }
    if (archive) archives.set(file.toUpperCase(), path);
  }
  return archives;
}

function discover(directory) {
  const files = [];
  for (const entry of readdirSync(directory, { withFileTypes: true })) {
    const path = join(directory, entry.name);
    if (entry.isDirectory()) files.push(...discover(path));
    else if (entry.isFile() && executable.test(entry.name)) files.push(path);
  }
  return files.sort();
}

function writeLinkReport(modules, registeredHle, guestProviders) {
  const requiredHle = new Set();
  const firmwareProviders = new Map(modules
    .filter(({ firmwareResources }) => firmwareResources)
    .map(({ kind, file, firmwareResources }) => [`${kind}/${file}`, firmwareResources]));
  const supportsFirmwareHle = (eligibility, providers) => providers?.some(({ executable }) => {
    const resources = firmwareProviders.get(executable);
    if (eligibility === 2) return Boolean(resources?.spursTaskset);
    if (eligibility === 3) return Boolean(resources?.spursTaskset?.exitCodeProgram);
    if (eligibility === 4) return Boolean(resources?.spursJobChain);
    if (eligibility === 5) return Boolean(resources?.spursInitialization);
    if (eligibility === 6) return Boolean(resources?.spursInitialization?.stopDefaultSystemWorkload);
    return eligibility === 7 && Boolean(resources?.fiberScheduler?.tlsOffsetWord);
  });
  for (const executable of modules) {
    for (const entry of executable.imports) {
      const symbol = `${entry.module}\t${entry.fnid}`;
      const providers = guestProviders.get(symbol);
      const eligibility = registeredHle.get(symbol);
      if (eligibility === 1) {
        requiredHle.add(symbol);
        entry.policy = "hle";
      } else if (supportsFirmwareHle(eligibility, providers)) {
        entry.policy = "hle-with-firmware-resources";
        entry.providers = providers;
      } else if (providers) {
        entry.policy = "guest-aot";
        entry.providers = providers;
      } else {
        entry.policy = registeredHle.has(symbol) ? "runtime-binding" : "unresolved";
      }
      entry.audit = firmwareOperation(entry);
    }
  }
  mkdirSync(output, { recursive: true });
  writeLinkJson(join(output, "link-report.json"), { version: 1, modules });
  return [...requiredHle].sort();
}

function existingBootManifest(executables) {
  const inventory = JSON.parse(readFileSync(join(output, "inventory.json"), "utf8"));
  if (inventory.version !== 1 || !Array.isArray(inventory.executables)
      || typeof inventory.ppu !== "string" || !/^ppu\/module-\d+\/manifest\.json$/.test(inventory.ppu)
      || !inventory.executables.some(({ manifest }) => manifest === inventory.ppu)) {
    throw new Error("Invalid title AOT inventory");
  }
  const sourceKeys = (entries) => entries.map(({ kind, file, sha256 }) => JSON.stringify([kind, file, sha256])).sort();
  const previous = sourceKeys(inventory.executables);
  const current = sourceKeys(executables);
  if (current.length !== previous.length || current.some((key, i) => key !== previous[i])) {
    throw new Error("Title or firmware executables changed. Build the AOT package before relinking HLE.");
  }
  const path = join(output, inventory.ppu);
  const manifest = JSON.parse(readFileSync(path, "utf8"));
  if (manifest.schema !== "ppu-codegen-v2" || (manifest.target !== "wasm32" && manifest.target !== "wasm64") || !Array.isArray(manifest.parts) || !manifest.parts.length) {
    throw new Error("Invalid title PPU AOT manifest");
  }
  return { path, manifest };
}

function writeLinkJson(path, value) {
  const directory = mkdtempSync(join(dirname(path), ".link-"));
  try {
    const next = join(directory, basename(path));
    writeFileSync(next, `${JSON.stringify(value, null, 2)}\n`);
    renameSync(next, path);
  } finally {
    rmSync(directory, { recursive: true, force: true });
  }
}

function readCachedPpu(moduleDir, sha1, relocatable, sourceHash, expectReturnDispatch) {
  try {
    try {
      const stamp = JSON.parse(readFileSync(join(moduleDir, "build-input.json"), "utf8"));
      if (stamp?.sourceHash !== sourceHash) return;
    } catch (error) {
      if (error.code !== "ENOENT" || !adoptExistingPpu || Object.keys(ppuCodegenEnvironment).length) throw error;
    }
    const manifest = JSON.parse(readFileSync(join(moduleDir, "manifest.json"), "utf8"));
    const policy = manifest.codegen;
    if (manifest.version !== 2 || manifest.sha1 !== sha1 || policy?.returnDispatch !== expectReturnDispatch ||
      policy.inlineReads !== true || policy.inlineWrites !== Boolean(ppuStores.length) ||
      policy.wasmRegions !== !ppuRegions.length || (policy.inlineWrites && policy.inlineStoreAbi !== 1) ||
      !Array.isArray(manifest.parts) || !manifest.parts.length ||
      !manifest.parts.every(part => {
        if (part.relocatable !== relocatable || typeof part.url !== "string" ||
          basename(part.url) !== part.url || !part.url.endsWith(".wasm")) return false;
        const file = statSync(join(moduleDir, part.url));
        return file.isFile() && file.size > 0;
      })) return;
    return manifest;
  } catch (error) {
    if (error.code !== "ENOENT" && !(error instanceof SyntaxError)) throw error;
  }
}

function buildTitle(scratch) {
  if (spuCatalogOnly) mkdirSync(output, { recursive: true });
  const disc = join(scratch, "disc");
  const spuLinkInputs = keepSpuLinkInputs ? mkdtempSync(join(tmpdir(), "rpcs3-spu-link-")) : scratch;
  const spuIr = join(spuLinkInputs, "spu-ir");
  const inventory = [];
  const catalogPath = join(scratch, "hle-catalog.tsv");
  run(compiler, ["hle-catalog", catalogPath], "Export HLE catalog");
  const catalog = readFileSync(catalogPath, "utf8");
  const registeredHle = new Map(catalog.trimEnd().split("\n").map(line => {
    const [module, nid, eligible] = line.split("\t");
    if (!module || !/^\d+$/.test(nid) || !["0", "1", "2", "3", "4", "5", "6", "7"].includes(eligible)) {
      throw new Error("Invalid ps3recomp HLE catalog");
    }
    return [`${module}\t${nid}`, Number(eligible)];
  }));
  const linkReport = [];
  const guestProviders = new Map();
  const modules = new Map();
  const images = new Set();
  const shaderImages = new Set();
  const shaderKernels = new Set();
  const shaderFiles = new Set();
  const relocatableSpuImages = [];
  const shaders = [];
  const spuPrograms = new Map();
  const prxModules = {};
  const overlayModules = new Map();
  let ppuPolicy;
  const { size: compilerSize, mtimeMs: compilerModified } = statSync(compiler);

  function liftSpuImage(image, sha256, entries, mode, label, relocatable) {
    function paths(directory, programs) {
      return {
        programs,
        entryCatalog: join(directory, "spu-entries.json"),
        programCatalog: join(directory, "spu-image-programs.json"),
        overlayCatalog: join(directory, "spu-overlay.json"),
      };
    }
    function compile({ programs, entryCatalog, programCatalog, overlayCatalog }) {
      mkdirSync(programs, { recursive: true });
      run(compiler, ["spu-ir", image, "-o", programs, ...entries.flatMap(pc => ["--entry", String(pc)]),
        mode, "--entry-catalog", entryCatalog,
        ...(collectSpuPrograms ? ["--program-catalog", programCatalog] : []),
        ...(relocatable ? ["--overlay-catalog", overlayCatalog] : [])], label);
    }
    if (!spuLiftCache) {
      const artifacts = paths(scratch, spuIr);
      compile(artifacts);
      return artifacts;
    }

    const cacheRoot = resolve(spuLiftCache);
    const sourceHash = createHash("sha256").update(JSON.stringify({
      sha256, entries, mode, relocatable, collectSpuPrograms, compiler, compilerSize, compilerModified,
      noImportTails: process.env.RPCS3_SPU_WASM_NO_IMPORT_TAILS,
      targetAbi: memory64 ? "wasm64-abi2" : "wasm32",
    })).digest("hex");
    const cached = join(cacheRoot, sourceHash);
    const artifacts = paths(cached, join(cached, "programs"));
    let names;
    try {
      names = readdirSync(artifacts.programs);
      console.error(`[title AOT] reused SPU lift ${label}`);
    } catch (error) {
      if (error.code !== "ENOENT") throw error;
      mkdirSync(cacheRoot, { recursive: true });
      const stage = mkdtempSync(join(cacheRoot, ".lift-"));
      try {
        compile(paths(stage, join(stage, "programs")));
        try {
          renameSync(stage, cached);
        } catch (error) {
          // Another build may have published the same completed lift.
          if (error.code !== "EEXIST" && error.code !== "ENOTEMPTY") throw error;
        }
        names = readdirSync(artifacts.programs);
      } finally {
        rmSync(stage, { recursive: true, force: true });
      }
    }
    mkdirSync(spuIr, { recursive: true });
    for (const name of names) {
      if (!name.endsWith(".wasm.ll")) continue;
      const staged = join(spuIr, ".next-spu-ir");
      symlinkSync(join(artifacts.programs, name), staged);
      renameSync(staged, join(spuIr, name));
    }
    return artifacts;
  }

  function buildSpuImage(path, entries, label, relocatable = false) {
    const bytes = readFileSync(path);
    const sha256 = createHash("sha256").update(bytes).digest("hex");
    const discoveryKey = `auto:${sha256}`;
    const discoverEntries = entries.length === 0 && !images.has(discoveryKey);
    const pending = entries.filter(pc => !images.has(`${pc}:${sha256}`));
    if (!pending.length && !discoverEntries) return;
    const { entryCatalog, programCatalog, overlayCatalog } = liftSpuImage(
      path, sha256, pending, "--follow-direct", `SPU AOT ${label}`, relocatable);
    if (collectSpuPrograms) {
      for (const program of JSON.parse(readFileSync(programCatalog, "utf8"))) {
        if (!spuPrograms.has(program.symbol)) spuPrograms.set(program.symbol, { ...program, source: label });
      }
    }
    if (relocatable) {
      const catalog = JSON.parse(readFileSync(overlayCatalog, "utf8"));
      if (catalog) relocatableSpuImages.push(catalog);
    }
    if (discoverEntries) images.add(discoveryKey);
    for (const entryPc of pending) images.add(`${entryPc}:${sha256}`);
    if (spuCatalogOnly) return;
    const words = new Uint32Array(bytes.length / 4);
    for (let i = 0; i < words.length; i++) words[i] = bytes.readUInt32BE(i * 4);
    const blocks = new Map(JSON.parse(readFileSync(entryCatalog, "utf8")).map((pc) => [pc, null]));
    const lift = (pc) => {
      if (!blocks.has(pc)) return undefined;
      const previous = blocks.get(pc);
      if (previous) return previous;
      const block = compileSpuBlockToWgsl(pc, words);
      blocks.set(pc, block);
      return block;
    };
    const shaderExits = new Set();
    const shaderCandidates = [];
    for (const entryPc of blocks.keys()) {
      const key = `${entryPc}:${sha256}`;
      if (shaderImages.has(key)) continue;
      shaderImages.add(key);
      const block = lift(entryPc);
      if (block.supportsGpuDispatch) {
        const region = compileSpuRegionToWgsl(block, lift);
        if ((region.minCycles ?? spuWgslEntryPrefixLength(region.inputWords)) < 8) continue;
        const exits = new Set();
        for (const member of [region, ...(region.continuations ?? [])]) {
          for (const target of spuWgslDirectTargets(member)) {
            if (!words[target >>> 2]) continue;
            exits.add(target);
            if (!blocks.has(target)) shaderExits.add(target);
          }
        }
        const shader = packWgslRegisters ? packSpuWgslRegisters(region) : region;
        const shaderDir = join(output, "spu", "wgsl");
        const shaderHash = createHash("sha256").update(shader.wgsl).digest("hex");
        const shaderFile = join(shaderDir, `${shaderHash}.wgsl`);
        const kernel = {
          entryPc,
          inputWords: shader.inputWords,
          registers: shader.registers,
          packedCounters: shader.packedCounters,
          localReads: shader.localReads,
          localWrites: shader.localWrites,
          entryLocalReads: shader.entryLocalReads,
          entryLocalWrites: shader.entryLocalWrites,
          continuations: shader.continuations,
          minCycles: shader.minCycles,
          maxCycles: shader.maxCycles,
          initializesCounters: shader.initializesCounters,
          entryPoint: shader.entryFnName,
          file: relative(output, shaderFile),
        };
        shaderCandidates.push({ kernel, exits, shaderDir, shaderFile, source: shader.wgsl });
      }
    }
    if (shaderExits.size) {
      // The SPU analyzer can inline a branch target into its caller. A shader
      // may still return to that PC, so give its direct exits callable entries.
      const continuation = liftSpuImage(path, sha256, [...shaderExits],
        "--allow-uncompiled-entries", `SPU WGSL continuations ${label}`, relocatable);
      if (collectSpuPrograms) {
        for (const program of JSON.parse(readFileSync(continuation.programCatalog, "utf8"))) {
          if (!spuPrograms.has(program.symbol)) spuPrograms.set(program.symbol, { ...program, source: label });
        }
      }
      if (relocatable) {
        const catalog = JSON.parse(readFileSync(continuation.overlayCatalog, "utf8"));
        if (catalog) relocatableSpuImages.push(catalog);
      }
      for (const pc of JSON.parse(readFileSync(continuation.entryCatalog, "utf8"))) blocks.set(pc, null);
    }
    for (const { kernel, exits, shaderDir, shaderFile, source } of shaderCandidates) {
      if ([...exits].some(pc => !blocks.has(pc))) continue;
      // A runtime candidate is identified by its code and matching inputs.
      const signature = JSON.stringify(kernel);
      if (shaderKernels.has(signature)) continue;
      shaderKernels.add(signature);
      if (!shaderFiles.has(shaderFile)) {
        mkdirSync(shaderDir, { recursive: true });
        writeFileSync(shaderFile, source);
        shaderFiles.add(shaderFile);
      }
      shaders.push({ ...kernel, sha256 });
    }
  }

  const gameData = option("game-data");
  const discoverRequired = (kind, directory) => {
    const files = discover(directory);
    if (!files.length) throw new Error(`No executable files found in ${kind}: ${directory}`);
    return files;
  };
  const firmware = resolve(firmwareArg);
  const firmwareFiles = discoverRequired("firmware", firmware);
  const gameDirectory = gameData && resolve(gameData);
  const gameFiles = gameDirectory && discoverRequired("game-data", gameDirectory);
  const archives = extractDisc(resolve(discArg), disc);
  const roots = [["firmware", firmware, firmwareFiles], ["disc", disc, discoverRequired("disc", disc)]];
  if (gameFiles) roots.push(["game-data", gameDirectory, gameFiles]);
  for (const [kind, directory, files] of roots) {
    const catalogSourceSelected = !spuCatalogSource || kind === spuCatalogSource;
    for (const input of files) {
      const file = relative(directory, input);
      if (kind === "firmware" && gameRuntimeFirmware && /\.self$/i.test(file) && standaloneFirmwareApps.has(file.split(sep)[0])) {
        continue;
      }
      const source = readFileSync(input);
      if (kind === "firmware") {
        // The firmware ships empty placeholders and little-endian MIPS ELF
        // PSP modules alongside the Cell executables.
        const pspModule = source.length >= 20 && source.readUInt32BE(0) === 0x7f454c46 &&
          source[4] === 1 && source[5] === 1 && source.readUInt16LE(18) === 8;
        if (!source.length || pspModule) continue;
      }
      const hash = createHash("sha256").update(source).digest("hex");
      // An overlay still needs its original kernel image when cataloging one source.
      if (!catalogSourceSelected && !overlayInputs.has(hash)) continue;
      const relocatable = prxExecutable.test(input);
      const key = `${basename(input)}:${hash}:${relocatable}`;
      const previous = modules.get(key);
      if (previous) {
        inventory.push({ ...previous, kind, file });
        continue;
      }
      const moduleDir = join(output, "ppu", `module-${modules.size}`);
      const inputDir = join(scratch, `module-${modules.size}`);
      const imageDir = join(inputDir, "spu");
      mkdirSync(linkReportOnly ? inputDir : imageDir, { recursive: true });
      const label = `${kind}/${file}`;
      const relocation = relocatable ? ["--relocatable"] : [];
      const descriptor = join(inputDir, "module.ps3r");
      const summary = join(inputDir, "input.json");
      const spuImages = linkReportOnly || ppuOnly ||
        (spuPruneUnused && kind === "firmware" && unusedFirmwareSpuModules.has(basename(input).toLowerCase()))
        ? [] : ["--spu-ls-dir", imageDir];
      run(compiler, ["extract", input, "-o", descriptor, "--json", summary, ...spuImages, ...relocation], `Extract ${label}`);
      const { sha1, hasPpuCode, prxBaseAddr, stubs, functionExports, firmwareResources } = JSON.parse(readFileSync(summary, "utf8"));
      const hasFirmwareResources = kind === "firmware" && (firmwareResources?.spursTaskset || firmwareResources?.fiberScheduler);
      const taskset = kind === "firmware" && firmwareResources?.spursTaskset;
      if (kind === "firmware" && hash === libsreSha256 && (!taskset || !firmwareResources?.spursJobChain)) {
        throw new Error(`Could not resolve SPURS resources in ${label}`);
      }
      if (hasPpuCode && !spuOnly) {
        linkReport.push({
          kind, file, imports: stubs.map(({ module, fnid, name }) => ({ module, fnid, name })),
          ...(hasFirmwareResources && { firmwareResources }),
        });
        for (const { module, fnid, entryPc } of functionExports) {
          const symbol = `${module}\t${fnid}`;
          const providers = guestProviders.get(symbol) ?? [];
          providers.push({ executable: label, entryPc });
          guestProviders.set(symbol, providers);
        }
      }
      if (linkReportOnly) {
        const entry = { kind, file, sha256: hash };
        modules.set(key, entry);
        inventory.push(entry);
        continue;
      }
      const manifestPath = hasPpuCode && !spuOnly ? join(moduleDir, "manifest.json") : null;
      if (manifestPath) {
        const hleExports = kind === "firmware" && relocatable ? ["--link-hle-exports"] : [];
        const dispatchArgs = (kind === "firmware" && relocatable) ? ["--return-dispatch"] : ppuReturnDispatch;
        const codegenArgs = [...dispatchArgs, ...hleExports, ...ppuRegions, ...ppuStores];
        const sourceHash = createHash("sha256").update(JSON.stringify({
          hash, sha1, relocatable, compiler, compilerSize, compilerModified, codegenArgs,
          environment: Object.keys(ppuCodegenEnvironment).length ? ppuCodegenEnvironment : undefined,
        })).digest("hex");
        let manifest = readCachedPpu(moduleDir, sha1, relocatable, sourceHash, dispatchArgs.length > 0);
        if (!manifest) {
          mkdirSync(moduleDir, { recursive: true });
          writeLinkJson(join(moduleDir, "build-input.json"), { sourceHash: null });
          run(compiler, ["build", descriptor, "-o", moduleDir, ...codegenArgs, "-j", String(jobs)], `PPU AOT ${label}`);
          manifest = JSON.parse(readFileSync(manifestPath, "utf8"));
        } else {
          console.error(`[title AOT] reused PPU module ${label}`);
        }
        writeLinkJson(join(moduleDir, "build-input.json"), { sourceHash });
        ppuPolicy ??= manifest.codegen;
        if (relocatable) {
          prxModules[manifest.sha1] = {
            parts: manifest.parts.map((part) => ({ file: relative(output, join(moduleDir, part.url)) })),
            ...(hasFirmwareResources && { firmwareResources }),
          };
        }
      }
      const baseImages = ppuOnly ? [] : readdirSync(imageDir).sort();
      if (overlayInputs.has(hash)) {
        overlayModules.set(hash, { descriptor, prxBaseAddr, label, firmwareResources, baseImages: baseImages.map(name => join(imageDir, name)) });
      }
      for (const name of baseImages) {
        const match = /_pc_([a-f0-9]{5})\.ls$/i.exec(name);
        if (!match) throw new Error(`Invalid SPU image filename: ${name}`);
        const entryPc = Number.parseInt(match[1], 16);
        const entries = [entryPc];
        if (kind === "firmware" && hash === libsreSha256) {
          // SPURS policy modules return to the kernel exit/select-workload vectors via indirect branches.
          if (entryPc === 0x818) entries.push(0x808, 0x290);
          else if (entryPc === 0x848) entries.push(0x838, 0x290);
        }
        buildSpuImage(join(imageDir, name), entries, `${label}/${name}`, kind !== "firmware");
      }
      const entry = { kind, file, sha256: hash, manifest: manifestPath && relative(output, manifestPath) };
      modules.set(key, entry);
      inventory.push(entry);
    }
  }
  if (linkReportOnly) {
    const boot = relinkHle ? existingBootManifest(inventory) : null;
    const requiredHle = writeLinkReport(linkReport, registeredHle, guestProviders);
    if (boot) writeLinkJson(boot.path, { ...boot.manifest, hle: { version: 1, required: requiredHle } });
    console.log(`${boot ? "Relinked" : "Audited"} ${linkReport.length} PPU executables with ${requiredHle.length} required HLE symbols`);
    return;
  }
  for (const { sha256, kernelSha256, offset, size, spursResource, resourceImage, loadAddress, entries, rawFile, archiveFile, zlibOffset, required, discoverJobs } of ppuOnly ? [] : spuOverlays) {
    const archive = archives.get(archiveFile);
    const raw = rawFile ?? (archive && createHash("sha256").update(readFileSync(archive)).digest("hex") === sha256 ? archive : undefined);
    const source = raw ? { descriptor: raw, prxBaseAddr: 0, label: basename(raw) } : overlayModules.get(sha256);
    const kernel = overlayModules.get(kernelSha256);
    if (!source || !kernel?.baseImages.length) {
      if (required) throw new Error(`SPU overlay requires source ${sha256} and an embedded image in ${kernelSha256}`);
      continue;
    }
    const resources = spursResource && source.firmwareResources?.[spursResource];
    const resource = resources?.[resourceImage];
    const exitCode = resourceImage === "exitCodeProgram";
    const resourceSize = exitCode ? resources?.exitCodeSize : resources?.policySize;
    if (spursResource && (resource?.segment !== 0 || !Number.isInteger(resource.offset) || resource.offset < 0
        || !Number.isInteger(resourceSize) || resourceSize <= 0)) {
      throw new Error(`Invalid SPURS resource ${spursResource}.${resourceImage} in ${source.label}`);
    }
    const rangeOffset = spursResource ? resource.offset : offset;
    const rangeSize = exitCode ? Math.ceil(resourceSize / 128) * 128 : spursResource ? resourceSize : size;
    const begin = source.prxBaseAddr + rangeOffset;
    for (const path of kernel.baseImages) {
      if (discoverJobs) {
        const jobDir = mkdtempSync(join(scratch, "spu-jobs-"));
        run(compiler, ["spu-jobs", source.descriptor, "-o", jobDir, "--base-image", path, "--sdata"], source.label);
        const jobs = readdirSync(jobDir).sort();
        if (!jobs.length) throw new Error(`No SPURS job images found in ${source.label}`);
        for (const name of jobs) {
          const match = /_pc_([a-f0-9]{5})\.ls$/i.exec(name);
          if (!match) throw new Error(`Invalid SPU job image filename: ${name}`);
          buildSpuImage(join(jobDir, name), [Number.parseInt(match[1], 16)], `${source.label}/${name}`, true);
        }
        continue;
      }
      const overlay = join(scratch, "overlay.ls");
      const label = `${source.label} overlay 0x${rangeOffset.toString(16)}/${basename(path)}`;
      const decoding = zlibOffset === undefined ? [] : ["--sdata", "--zlib-offset", String(zlibOffset)];
      run(compiler, ["spu-overlay", source.descriptor, "-o", overlay, raw ? "--file-range" : "--range", `${begin}:${begin + rangeSize}`,
        "--load-at", String(loadAddress), "--base-image", path, ...decoding], label);
      // A captured local-store snapshot is relocatable: the runtime links its
      // programs only when the live LS matches the capture's signature.
      buildSpuImage(overlay, entries, label, Boolean(raw));
    }
  }
  for (const missPath of ppuOnly ? [] : spuMissPaths) {
    const missBuf = readFileSync(resolve(missPath));
    // Pack captured miss programs (SPU cache format: be32 size_crc, be32 addr, size*4 bytes)
    // into non-overlapping 256 KiB synthetic Local Store images and lift each entry PC via ps3recomp spu-ir.
    const bins = [];
    for (let off = 0; off + 8 <= missBuf.length;) {
      const sizeCrc = missBuf.readUInt32BE(off);
      const words = sizeCrc & 0xffff;
      const addr = missBuf.readUInt32BE(off + 4) & 0x3fffc;
      const byteLen = words * 4;
      if (!words || off + 8 + byteLen > missBuf.length) break;
      const payload = missBuf.subarray(off + 8, off + 8 + byteLen);
      off += 8 + byteLen;
      if (addr + byteLen > 0x40000) continue;
      let target = bins.find((bin) => {
        for (let w = 0; w < words; w++) {
          const idx = (addr >>> 2) + w;
          if (bin.used[idx] && bin.ls.readUInt32BE(idx * 4) !== payload.readUInt32BE(w * 4)) return false;
        }
        return true;
      });
      if (!target) {
        target = { ls: Buffer.alloc(0x40000), used: new Uint8Array(0x10000), entries: new Set() };
        bins.push(target);
      }
      payload.copy(target.ls, addr);
      for (let w = 0; w < words; w++) target.used[(addr >>> 2) + w] = 1;
      target.entries.add(addr);
    }
    for (let i = 0; i < bins.length; i++) {
      const imgPath = join(scratch, `spu-misses-${basename(missPath)}-${i}.ls`);
      writeFileSync(imgPath, bins[i].ls);
      buildSpuImage(imgPath, [...bins[i].entries], `spu-misses/${basename(missPath)}#${i}`, false);
    }
    console.error(`[title AOT] packed ${missPath} into ${bins.length} synthetic LS image(s) (${bins.reduce((s, b) => s + b.entries.size, 0)} entries)`);
  }
  const spu = images.size ? "spu/manifest.json" : null;
  const isBoot = ({ file, manifest }) => manifest && /(?:^|\/)USRDIR\/EBOOT\.BIN$/i.test(file);
  const boot = inventory.find((entry) => entry.kind === "game-data" && isBoot(entry))
    ?? inventory.find((entry) => entry.kind === "disc" && isBoot(entry));
  let requiredHle;
  if (spuOnly) {
    if (!spu) throw new Error("No SPU image entries found");
  } else {
    if (!ppuPolicy) throw new Error("No executable PPU code found");
    if (!boot) throw new Error("No compiled game EBOOT found");
    requiredHle = writeLinkReport(linkReport, registeredHle, guestProviders);
    const bootPath = join(output, boot.manifest);
    const bootManifest = JSON.parse(readFileSync(bootPath, "utf8"));
    writeLinkJson(bootPath, { ...bootManifest, hle: { version: 1, required: requiredHle } });
  }
  if (spuCatalogOnly && !spuPrograms.size) throw new Error("No SPU programs found for catalog");
  if (spu) {
    const overlayCatalog = join(spuLinkInputs, "spu-overlays.json");
    const programCatalog = join(spuLinkInputs, "spu-program-catalog.json");
    writeFileSync(overlayCatalog, JSON.stringify(relocatableSpuImages));
    if (collectSpuPrograms) writeFileSync(programCatalog, JSON.stringify([...spuPrograms.values()]));
    if (keepSpuLinkInputs) console.log(`Retained SPU link inputs under ${spuLinkInputs}`);
    if (spuCatalogOnly) {
      const catalog = join(output, "spu-program-catalog.json");
      writeFileSync(catalog, JSON.stringify([...spuPrograms.values()]));
      console.log(`Wrote SPU program provenance for ${spuPrograms.size} programs to ${catalog}`);
      return;
    }
    run(process.execPath, [
      spuBundler, spuIr, join(output, "spu"), "--regions", `--jobs=${jobs}`, `--overlay-catalog=${overlayCatalog}`,
      ...(spuChain ? ["--chain"] : []),
      ...(spuStaticLib ? ["--static-lib"] : []),
      ...(memory64 ? ["--memory64"] : []),
      ...(profileSpuEdges ? ["--profile-edges"] : []),
      ...(spuEdgeProfile || shardSpuByImage ? [`--program-catalog=${programCatalog}`] : []),
      ...(spuEdgeProfile ? [`--edge-profile=${resolve(spuEdgeProfile)}`] : []),
      ...(shardSpuByImage ? ["--shard-by-image"] : []),
      ...(spuRegionSymbol ? [`--region-symbol=${spuRegionSymbol}`] : []),
    ], "SPU Wasm linking", "inherit");
    if (shaders.length) {
      const manifestPath = join(output, spu);
      const manifest = JSON.parse(readFileSync(manifestPath, "utf8"));
      manifest.wgsl = shaders.map(({ sha256, file, ...kernel }) => ({
        ...kernel, url: relative(join(output, "spu"), join(output, file)),
      }));
      writeFileSync(manifestPath, `${JSON.stringify(manifest, null, 2)}\n`);
    }
  }
  if (spuOnly) {
    console.log(`Prebuilt ${images.size} SPU image entries and ${shaders.length} WGSL shaders`);
    return;
  }
  const prx = "prx.json";
  writeFileSync(join(output, prx), `${JSON.stringify({ version: 1, codegen: ppuPolicy, modules: prxModules }, null, 2)}\n`);
  writeLinkJson(join(output, "inventory.json"), { version: 1, gameRuntimeFirmware, executables: inventory, ppu: boot.manifest, spu, prx, shaders, links: "link-report.json" });
  console.log(`Prebuilt ${modules.size} PPU modules and ${images.size} SPU image entries with ${requiredHle.length} required HLE symbols`);
}

const scratch = mkdtempSync(join(tmpdir(), "rpcs3-title-aot-"));
try {
  buildTitle(scratch);
} finally {
  rmSync(scratch, { recursive: true, force: true });
}
