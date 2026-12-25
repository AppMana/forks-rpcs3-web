// Lower a directory of RPCS3 wasm32 SPU program IR (RPCS3_SPU_WASM_AOT_IR=1
// dumps, one .wasm.ll per compiled spu_program) into a bundle the runtime loads
// through rpcs3-spu-aot-table.mjs: a few --shared modules plus manifest.json.
// Programs are exported by name (`__spu-0x<entry>-<hash>`); a module stays
// under V8's 100,000-export limit by capping programs per part.
//
//   node scripts/build-spu-aot-bundle.mjs IR_DIR OUT_DIR [--jobs=N] [--per-part=N] [--chain] [--shard-by-image --program-catalog=PATH] [--base-manifest=PATH] [--overlay-catalog=PATH]
import { execFileSync } from "node:child_process";
import { createHash } from "node:crypto";
import { mkdirSync, readdirSync, readFileSync, statSync, writeFileSync } from "node:fs";
import { basename, dirname, join, relative, resolve, sep } from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";
import { availableParallelism } from "node:os";
import { spuProgramCatalog } from "./spu-program-catalog.mjs";
import { selectSpuRegions, emitSpuRegion } from "./spu-regions.mjs";

const [inputArg, outputArg, ...options] = process.argv.slice(2);
if (!inputArg || !outputArg) {
  throw new Error("usage: build-spu-aot-bundle.mjs IR_DIR OUT_DIR [--jobs=N] [--per-part=N] [--chain] [--shard-by-image --program-catalog=PATH] [--base-manifest=PATH] [--overlay-catalog=PATH] [--plan-regions --edge-profile=PATH --program-catalog=PATH --region-members=N --region-limit=N]");
}
const option = (name, fallback) => {
  const found = options.find((entry) => entry.startsWith(`--${name}=`));
  return found ? Number(found.slice(name.length + 3)) : fallback;
};
const jobs = Math.max(1, option("jobs", availableParallelism()));
// One SPU source can lower to several imports. Leave headroom under V8's
// 100,000-import module limit when linking a full title.
const perPart = Math.max(1, Math.min(90_000, option("per-part", 16_000)));
const inputDirectory = resolve(inputArg);
const outputDirectory = resolve(outputArg);
const compiler = join(dirname(fileURLToPath(import.meta.url)), "compile-ppu-ir-to-wasm.mjs");

const sources = readdirSync(inputDirectory).filter((name) => name.endsWith(".wasm.ll")).sort();
if (!sources.length) throw new Error(`no .wasm.ll programs under ${inputDirectory}`);

const startedAt = Date.now();
const pathOption = name => options.find(x => x.startsWith(`--${name}=`))?.slice(name.length + 3);
const baseManifestPath = pathOption("base-manifest");
const overlayCatalog = pathOption("overlay-catalog");
const baseManifest = baseManifestPath && JSON.parse(readFileSync(baseManifestPath, "utf8"));
if (baseManifest && (baseManifest.version !== 1 || baseManifest.kind !== "spu" || !Array.isArray(baseManifest.parts))) {
  throw new Error("unsupported base SPU AOT manifest");
}
const baseParts = baseManifest?.parts.map(part => {
  const path = fileURLToPath(new URL(part.url, pathToFileURL(resolve(baseManifestPath))));
  const url = relative(outputDirectory, path).split(sep).map(encodeURIComponent).join("/");
  return { path, part: { ...part, url } };
}) ?? [];
if (baseManifestPath && resolve(baseManifestPath) === join(outputDirectory, "manifest.json")) {
  throw new Error("base SPU AOT manifest must differ from the output manifest");
}
const edgeProfilePath = pathOption("edge-profile");
const regionMembers = pathOption("region-members");
const regionLimit = pathOption("region-limit");
const regionSymbol = pathOption("region-symbol");
const planRegions = options.includes("--plan-regions");
if (planRegions && !edgeProfilePath) throw new Error("--plan-regions requires --edge-profile");
if (regionMembers !== undefined && !edgeProfilePath) throw new Error("--region-members requires --edge-profile");
if (regionLimit !== undefined && (!edgeProfilePath || !/^\d+$/.test(regionLimit) || !Number.isSafeInteger(Number(regionLimit)))) {
  throw new Error("--region-limit requires a nonnegative integer and --edge-profile");
}
if (regionSymbol !== undefined && (!regionSymbol || !edgeProfilePath)) {
  throw new Error("--region-symbol requires a nonempty pattern and --edge-profile");
}
const regionPattern = regionSymbol && new RegExp(regionSymbol, "i");
const sourceHash = createHash("sha256");
for (const source of sources) sourceHash.update(source).update("\0").update(readFileSync(join(inputDirectory, source)));
const sourceSha256 = sourceHash.digest("hex");
const shardByImage = options.includes("--shard-by-image");
const programCatalogPath = pathOption("program-catalog");
if (shardByImage) {
  if (!programCatalogPath) throw new Error("--shard-by-image requires --program-catalog");
  const images = new Map(JSON.parse(readFileSync(programCatalogPath, "utf8"))
    .filter(program => typeof program.source === "string" && program.source.length)
    .map(program => [program.symbol + ".wasm.ll", program.source]));
  if (!sources.some(source => images.has(source))) throw new Error("SPU program catalog has no matching image provenance");
  // Keep the source hash independent of layout so sampled edges can be reused.
  sources.sort((a, b) => {
    const imageA = images.get(a) ?? "\uffff";
    const imageB = images.get(b) ?? "\uffff";
    return imageA < imageB ? -1 : imageA > imageB ? 1 : 0;
  });
}
let selectedRegions = [];
let regionProfileSha256;
const sourceBySymbol = new Map();
if (edgeProfilePath) {
  const profileBytes = readFileSync(edgeProfilePath);
  regionProfileSha256 = createHash("sha256").update(profileBytes).digest("hex");
  const profile = JSON.parse(profileBytes);
  if (profile.schemaVersion !== 1 || !Array.isArray(profile.edges)) throw new Error("unsupported SPU edge profile");
  if (profile.sourceSha256 !== sourceSha256) throw new Error("SPU edge profile source hash mismatch");
  const cachePath = pathOption("spu-cache");
  if (!programCatalogPath && !cachePath) throw new Error("--edge-profile requires --program-catalog or --spu-cache");
  const catalog = programCatalogPath
    ? new Map(JSON.parse(readFileSync(programCatalogPath, "utf8")).map(program => [program.symbol, program]))
    : spuProgramCatalog(readFileSync(cachePath));
  const observedSymbols = new Set();
  for (const { from, to } of profile.edges) {
    observedSymbols.add(from.symbol);
    observedSymbols.add(to.symbol);
  }
  for (const source of sources) {
    const filenameSymbol = source.slice(0, -".wasm.ll".length);
    if (/^__spu-0x[\da-f]+-[\w-]+$/i.test(filenameSymbol) && !observedSymbols.has(filenameSymbol)) continue;
    const ir = readFileSync(join(inputDirectory, source), "utf8");
    const [ , symbol, pcHex] = ir.match(/define[^\n]*@(__spu-0x([\da-f]+)-[\w-]+)/i) ?? [];
    if (!observedSymbols.has(symbol)) continue;
    const program = catalog.get(symbol);
    if (!program || program.pc !== Number.parseInt(pcHex, 16)
        || !Number.isSafeInteger(program.instructions) || program.instructions < 1 || program.instructions > 65_536) {
      throw new Error(`SPU program catalog does not identify ${source}`);
    }
    program.blocks = (ir.match(/^b-0x[^\n]*:/gm) || []).length || 1;
    sourceBySymbol.set(program.symbol, source);
  }
  // Each region must live in one instance. Do not reorder normal program exports.
  const partBySource = new Map(sources.map((name, index) => [name, Math.floor(index / perPart)]));
  const eligible = { ...profile, edges: profile.edges.filter(edge => sourceBySymbol.has(edge.from.symbol)
    && sourceBySymbol.has(edge.to.symbol)
    && partBySource.get(sourceBySymbol.get(edge.from.symbol)) === partBySource.get(sourceBySymbol.get(edge.to.symbol))) };
  const candidates = regionPattern ? { edges: eligible.edges.filter(({ from, to }) =>
    regionPattern.test(from.symbol) || regionPattern.test(to.symbol)) } : eligible;
  selectedRegions = selectSpuRegions(candidates, catalog, {
    ...(regionMembers === undefined ? {} : { maxMembers: Number(regionMembers) }),
    ...(regionLimit === undefined ? {} : { maxRegions: Math.max(32, Number(regionLimit)) }),
  });
  if (regionPattern && !selectedRegions.length) throw new Error(`No eligible SPU regions matched ${regionSymbol}`);
  const regionByProgram = new Map(selectedRegions.flatMap(region => region.members.map(member => [member.symbol, region.id])));
  const coverageByRegion = new Map();
  for (const { from, to, samples } of eligible.edges) {
    const region = regionByProgram.get(from.symbol);
    if (region && region === regionByProgram.get(to.symbol)) {
      coverageByRegion.set(region, (coverageByRegion.get(region) ?? 0) + samples);
    }
  }
  const topRegions = [...selectedRegions].sort((a, b) => (coverageByRegion.get(b.id) ?? 0) - (coverageByRegion.get(a.id) ?? 0));
  if (regionLimit !== undefined) selectedRegions = topRegions.slice(0, Number(regionLimit));
  const coveredSamples = selectedRegions.reduce((sum, { id }) => sum + (coverageByRegion.get(id) ?? 0), 0);
  console.log(`SPU regions: ${selectedRegions.length} covering ${coveredSamples} of ${profile.samples} sampled transitions`);
  for (const { id, members } of topRegions.slice(0, Math.min(selectedRegions.length, 5))) {
    console.log(`SPU region: ${members.map(member => member.symbol).join(" + ")} (${coverageByRegion.get(id)} internal transitions)`);
  }
}
if (planRegions) process.exit(0);
mkdirSync(outputDirectory, { recursive: true });

const profileEdges = options.includes("--profile-edges");
const chain = options.includes("--chain") || profileEdges || !!edgeProfilePath;
const regionHandoff = !!edgeProfilePath || (profileEdges && baseManifest?.chainAbi === 5);
const staticLib = options.includes("--static-lib");
const regions = staticLib || options.includes("--regions") || !!edgeProfilePath;
const unarySwizzles = staticLib || options.includes("--unary-swizzles");
const memory64 = options.includes("--memory64") || process.env.RPCS3_WASM64 === "1";
const wasmTarget = memory64 ? "wasm64-unknown-unknown" : "wasm32-unknown-unknown";
const directExits = chain || staticLib || options.includes("--direct-exits") || !!edgeProfilePath || (regionHandoff && baseManifest?.dispatchMarkerAbi === 1);
const companion = [];
if (chain) {
  const source = fileURLToPath(new URL("../host/spu/chain.c", import.meta.url));
  const ir = join(outputDirectory, "spu-chain.ll");
  execFileSync(process.env.RPCS3_CLANG || "/usr/lib/llvm-22/bin/clang", [
    `--target=${wasmTarget}`, "-O3", "-ffreestanding", "-matomics", "-mbulk-memory",
    ...(staticLib ? [] : ["-fPIC"]), "-S", "-emit-llvm", source, "-o", ir,
    "-DRPCS3_SPU_CHAIN_WGSL_HANDOFF=1",
    ...(profileEdges ? ["-DRPCS3_SPU_CHAIN_PROFILE=1"] : []),
    ...(regionHandoff ? ["-DRPCS3_SPU_CHAIN_REGION_HANDOFF=1"] : []),
  ], { stdio: "inherit" });
  companion.push(ir);
}
if (staticLib) {
  const archivePath = join(outputDirectory, "libspu_static.a");
  // Win #6: deduplicate identical SPU program hashes (e.g. relocated 0x22140..0x2c168 copies).
  const uniqueByHash = new Map();
  const dedupSources = [];
  const entries = [];
  for (const name of sources) {
    const m = /^__spu-0x([0-9a-f]+)-(.+)\.wasm\.ll$/i.exec(name);
    if (!m) {
      dedupSources.push(name);
      continue;
    }
    const pc = parseInt(m[1], 16) >>> 0;
    const hash = m[2];
    const symbol = `__spu-0x${m[1]}-${hash}`;
    let canonical = uniqueByHash.get(hash);
    if (!canonical) {
      canonical = symbol;
      uniqueByHash.set(hash, canonical);
      dedupSources.push(name);
    }
    entries.push({ pc, symbol, canonical });
  }
  const allInputs = [...dedupSources.map((member) => join(inputDirectory, member)), ...companion];
  const lowering = JSON.parse(execFileSync(process.execPath, [
    compiler, "--inputs-from-stdin", archivePath, "--static-lib", `--jobs=${jobs}`,
    ...(regions ? ["--regions"] : []), ...(directExits ? ["--direct-exits"] : []),
    ...(unarySwizzles ? ["--unary-swizzles"] : []),
  ], { encoding: "utf8", input: JSON.stringify(allInputs), maxBuffer: 1 << 26, stdio: ["pipe", "pipe", "inherit"] }));
  const lines = [
    "// Generated by build-spu-aot-bundle.mjs --static-lib",
    "// IL2CPP-style direct static registration for SPU programs (zero side-module load).",
    "#include <cstdint>",
    "#include <vector>",
    "extern void spu_web_aot_register(const uint32_t* pairs, uint32_t count);",
    "extern bool spu_web_aot_register_overlay(const uint32_t* words, uint32_t count);",
    'extern "C" {',
  ];
  const canonicalIndex = new Map();
  const canonicalSymbols = [];
  for (const e of entries) {
    if (!canonicalIndex.has(e.canonical)) {
      canonicalIndex.set(e.canonical, canonicalSymbols.length);
      canonicalSymbols.push(e.canonical);
      lines.push(`void spu_static_fn_${canonicalSymbols.length - 1}(void*, void*, uint64_t) __asm__("${e.canonical}");`);
    }
  }
  const symIndex = new Map();
  for (const e of entries) {
    symIndex.set(e.symbol, canonicalIndex.get(e.canonical));
  }
  const overlays = [...(overlayCatalog ? JSON.parse(readFileSync(overlayCatalog, "utf8")) : []), ...(baseManifest?.overlays ?? [])];
  const chunkSize = 8192;
  const numChunks = Math.ceil(entries.length / chunkSize);
  for (let c = 0; c < numChunks; ++c) {
    const slice = entries.slice(c * chunkSize, (c + 1) * chunkSize);
    lines.push(`static __attribute__((noinline)) void rpcs3_register_spu_chunk_${c}() {`);
    lines.push(`  static const uint32_t k_pairs[] = {`);
    for (let i = 0; i < slice.length; i += 2) {
      lines.push(`    ${slice.slice(i, i + 2).map((e) => `0x${e.pc.toString(16)}u, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&spu_static_fn_${canonicalIndex.get(e.canonical)}))`).join(", ")},`);
    }
    lines.push("  };");
    lines.push(`  spu_web_aot_register(k_pairs, ${slice.length}u);`);
    lines.push("}");
  }
  lines.push("uint32_t rpcs3_web_register_static_spu_blocks() {");
  lines.push(`  constexpr uint32_t k_count = ${entries.length}u;`);
  for (let c = 0; c < numChunks; ++c) {
    lines.push(`  rpcs3_register_spu_chunk_${c}();`);
  }
  for (let oi = 0; oi < overlays.length; ++oi) {
    const ov = overlays[oi];
    const validEntries = (ov.entries ?? []).filter(([, opcode, name]) => symIndex.has(name) && opcode);
    if (!validEntries.length || !Array.isArray(ov.signature) || ov.signature.length !== 4) continue;
    lines.push(`  { static const uint32_t ov_${oi}[] = {`);
    lines.push(`    ${ov.signature.map((w) => `0x${(w >>> 0).toString(16)}u`).join(", ")}, 0x${(ov.extent >>> 0).toString(16)}u,`);
    for (const [offset, opcode, name] of validEntries) {
      const idx = symIndex.get(name);
      lines.push(`    0x${(offset >>> 0).toString(16)}u, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&spu_static_fn_${idx})), 0x${(opcode >>> 0).toString(16)}u,`);
    }
    lines.push("  };");
    lines.push(`  spu_web_aot_register_overlay(ov_${oi}, ${validEntries.length}u); }`);
  }
  lines.push("  return k_count;");
  lines.push("}");
  lines.push('} // extern "C"');
  const regCppPath = join(outputDirectory, "spu_static_register.cpp");
  writeFileSync(regCppPath, `${lines.join("\n")}\n`);
  const staticManifest = {
    version: 2,
    kind: "spu",
    mode: "static-lib",
    archive: "libspu_static.a",
    registerCpp: "spu_static_register.cpp",
    programs: entries.length,
    bytes: lowering.bytes,
    ...(chain ? { chainAbi: regionHandoff ? 5 : profileEdges ? 2 : 1 } : {}),
    generatedAt: new Date().toISOString(),
    source: basename(inputDirectory),
    sourceSha256,
  };
  writeFileSync(join(outputDirectory, "manifest.json"), `${JSON.stringify(staticManifest, null, 2)}\n`);
  process.stdout.write(`${JSON.stringify({ ...staticManifest, seconds: (Date.now() - startedAt) / 1000, manifest: join(outputDirectory, "manifest.json") })}\n`);
  process.exit(0);
}
const parts = [];
for (let start = 0, index = 0; start < sources.length; start += perPart, index += 1) {
  const members = sources.slice(start, start + perPart);
  const wasmPath = join(outputDirectory, `spu-${String(index).padStart(2, "0")}.wasm`);
  if (baseParts.some(({ path }) => path === wasmPath)) throw new Error("SPU AOT part path collision");
  const partRegions = selectedRegions.filter(region => members.includes(sourceBySymbol.get(region.members[0].symbol)));
  const grouped = new Set(), groupInputs = [];
  for (const region of partRegions) {
    const stem = join(outputDirectory, `region-${region.id}`);
    writeFileSync(`${stem}.c`, emitSpuRegion(region, { handoff: true }));
    execFileSync(process.env.RPCS3_CLANG || "/usr/lib/llvm-22/bin/clang", [
      "--target=wasm32-unknown-unknown", "-O3", "-ffreestanding", "-matomics", "-mbulk-memory", "-fPIC", "-S", "-emit-llvm",
      "-I", fileURLToPath(new URL("../host/spu", import.meta.url)), `${stem}.c`, "-o", `${stem}.wrapper.ll`,
    ], { stdio: "inherit" });
    const regionSources = region.members.map(member => sourceBySymbol.get(member.symbol));
    for (const source of regionSources) grouped.add(source);
    execFileSync(process.env.RPCS3_LLVM_LINK || "/usr/lib/llvm-22/bin/llvm-link", [
      ...regionSources.map(source => join(inputDirectory, source)), `${stem}.wrapper.ll`, "-S", "-o", `${stem}.ll`,
    ], { stdio: "inherit" });
    groupInputs.push(`${stem}.ll`);
  }
  const inputs = [...members.filter(member => !grouped.has(member)).map(member => join(inputDirectory, member)), ...groupInputs, ...companion];
  const lowering = JSON.parse(execFileSync(process.execPath, [
    compiler, "--inputs-from-stdin", wasmPath, "--pic", "--export-all", `--jobs=${jobs}`,
    ...(regions ? ["--regions"] : []), ...(directExits ? ["--direct-exits"] : []),
    ...(unarySwizzles ? ["--unary-swizzles"] : []),
  ], { encoding: "utf8", input: JSON.stringify(inputs), maxBuffer: 1 << 26, stdio: ["pipe", "pipe", "inherit"] }));
  const bytes = readFileSync(wasmPath);
  const compiled = await WebAssembly.compile(bytes);
  const exportsList = WebAssembly.Module.exports(compiled);
  const programs = exportsList.filter((entry) => entry.kind === "function" && /^__spu-0x[0-9a-f]+-/i.test(entry.name)).length;
  const imports = WebAssembly.Module.imports(compiled).filter((entry) => entry.kind === "function").map((entry) => entry.name);
  parts.push({
    url: basename(wasmPath),
    ...(partRegions.length ? { linkedRegions: partRegions.map(region => ({ symbol: region.symbol, aliases: region.aliases,
      programs: region.members.map(member => member.symbol) })) } : {}),
    programs,
    sources: members.length,
    bytes: bytes.byteLength,
    irBytes: members.reduce((sum, member) => sum + statSync(join(inputDirectory, member)).size, 0),
    exports: exportsList.length,
    functionImports: [...new Set(imports.map((name) => (/^__spu-0x[0-9a-f]+-.+-(?:pp|chunkpp)-/i.test(name) ? "<patchpoint>" : name)))].sort(),
    sha256: createHash("sha256").update(bytes).digest("hex"),
    ...((regions || directExits || unarySwizzles) ? { regions: lowering.regions.reduce((total, row) => {
      for (const key of ["functions", "linkedCalls", "budgetExits", "directExits", "unarySwizzles"]) total[key] += row[key];
      return total;
    }, { functions: 0, linkedCalls: 0, budgetExits: 0, directExits: 0, unarySwizzles: 0 }) } : {}),
  });
}

const manifest = { version: 1, kind: "spu", ...(unarySwizzles ? { unarySwizzles: 1 } : {}), ...(regionProfileSha256 ? { regionProfileSha256 } : {}), ...(directExits ? { dispatchMarkerAbi: 1 } : {}), ...(chain ? { chainAbi: regionHandoff ? 5 : profileEdges ? 2 : 1 } : {}), ...(regions ? { regionLowering: 1 } : {}), ...(shardByImage ? { shardOrder: "image" } : {}), generatedAt: new Date().toISOString(), source: basename(inputDirectory), sourceSha256, parts };
const overlays = [...(overlayCatalog ? JSON.parse(readFileSync(overlayCatalog, "utf8")) : []), ...(baseManifest?.overlays ?? [])];
if (overlays.length) manifest.overlays = overlays;
if (baseManifest) {
  for (const key of ["dispatchMarkerAbi", "chainAbi"]) {
    if (baseManifest[key] === undefined) continue;
    if (manifest[key] !== undefined && manifest[key] !== baseManifest[key]) throw new Error(`incompatible base SPU AOT ${key}`);
    manifest[key] = baseManifest[key];
  }
  manifest.parts.push(...baseParts.map(({ part }) => part));
}
writeFileSync(join(outputDirectory, "manifest.json"), `${JSON.stringify(manifest, null, 2)}\n`);
process.stdout.write(`${JSON.stringify({
  parts: parts.length,
  programs: parts.reduce((sum, part) => sum + part.programs, 0),
  bytes: parts.reduce((sum, part) => sum + part.bytes, 0),
  wasmSha256: createHash("sha256").update(parts.map(part => part.sha256).join("")).digest("hex"),
  ...(unarySwizzles ? { unarySwizzles: parts.reduce((sum, part) => sum + (part.regions?.unarySwizzles ?? 0), 0) } : {}),
  functionImports: [...new Set(parts.flatMap((part) => part.functionImports))].sort(),
  seconds: (Date.now() - startedAt) / 1000,
  manifest: join(outputDirectory, "manifest.json"),
})}\n`);
