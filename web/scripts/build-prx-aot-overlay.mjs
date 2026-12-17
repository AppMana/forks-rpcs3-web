#!/usr/bin/env node
// Recompile a firmware PRX and emit a separate, standard runtime index for
// paired replays. The original title package remains available as the control.
import { execFileSync } from "node:child_process";
import { existsSync, linkSync, mkdirSync, mkdtempSync, readFileSync, rmSync, statSync, symlinkSync, writeFileSync } from "node:fs";
import { basename, dirname, join, relative, resolve, sep } from "node:path";
import { fileURLToPath } from "node:url";

const [baseArg, prxArg, outputArg, compilerArg] = process.argv.slice(2);
if (!baseArg || !prxArg || !outputArg || process.argv.length > 6) {
  throw new Error("usage: build-prx-aot-overlay.mjs BASE_INDEX LIBRARY.sprx OUTPUT_DIR [PS3RECOMP]");
}
const publicDir = fileURLToPath(new URL("../public/", import.meta.url));
const baseIndex = resolve(baseArg);
const source = resolve(prxArg);
const output = resolve(outputArg);
const compiler = resolve(compilerArg ?? fileURLToPath(new URL("../../build-rpcs3-native/bin/ps3recomp", import.meta.url)));

function isPublic(path) {
  const name = relative(publicDir, path);
  return !!name && name !== ".." && !name.startsWith(".." + sep);
}

if (!isPublic(baseIndex) || !isPublic(output) || dirname(baseIndex) === output || !source.endsWith(".sprx")) {
  throw new Error("Use a public base index, a PS3 firmware SPRX and a separate public output directory");
}
const outputIndex = join(output, "prx.json");
if (existsSync(outputIndex)) throw new Error("Choose an output directory without an existing PRX index");
const base = JSON.parse(readFileSync(baseIndex, "utf8"));
const policy = base.codegen;
if (base.version !== 1 || !base.modules || Array.isArray(base.modules) || policy?.returnDispatch !== true ||
    typeof policy.inlineReads !== "boolean" || typeof policy.inlineWrites !== "boolean" || typeof policy.wasmRegions !== "boolean") {
  throw new Error("Base index must contain a relocatable return-dispatch PPU bundle");
}

function rebasePart(part, root) {
  if (typeof part.file !== "string" || !part.file.endsWith(".wasm")) throw new Error("Firmware index part has no Wasm file");
  const file = resolve(root, part.file);
  if (!isPublic(file)) throw new Error("Firmware part is outside the public directory");
  return { ...part, file: relative(output, file).split(sep).join("/") };
}

mkdirSync(output, { recursive: true });
const run = mkdtempSync(join(output, "prx-"));
const input = join(run, "input");
const bundle = join(run, "bundle");
try {
  mkdirSync(input);
  symlinkSync(source, join(input, basename(source)));
  execFileSync(compiler, ["firmware", input, "-o", bundle, "--return-dispatch", "--link-hle-exports",
    ...(policy.inlineReads ? [] : ["--no-inline-reads"]),
    ...(policy.inlineWrites ? ["--inline-writes"] : []),
    ...(policy.wasmRegions ? [] : ["--no-regions"]),
    "-j", "2"], { stdio: "inherit" });
  const rebuilt = JSON.parse(readFileSync(join(bundle, "index.json"), "utf8"));
  const [[, candidate] = []] = Object.entries(rebuilt.modules ?? {});
  if (Object.keys(rebuilt.modules ?? {}).length !== 1 || !/^[a-f0-9]{40}$/.test(candidate?.sha1 ?? "") ||
      !candidate.parts?.length || JSON.stringify(Object.entries(policy).sort()) !== JSON.stringify(Object.entries(rebuilt.codegen ?? {}).sort())) {
    throw new Error("Rebuilt firmware does not match the base PPU codegen policy");
  }
  const matches = Object.entries(base.modules).filter(([key, entry]) => (entry.sha1 ?? key) === candidate.sha1);
  if (matches.length !== 1) throw new Error("Expected exactly one base PRX with the same firmware SHA-1");
  const [[replacementKey, previous]] = matches;
  if (Object.keys(previous.firmwareResources ?? {}).some(key => !candidate.firmwareResources?.[key])) {
    throw new Error("Rebuilt firmware lost required resources");
  }

  const modules = Object.fromEntries(Object.entries(base.modules).map(([key, entry]) =>
    [key, { ...entry, parts: entry.parts.map(part => rebasePart(part, dirname(baseIndex))) }]));
  for (const part of candidate.parts) {
    if (!statSync(resolve(bundle, part.file)).isFile()) throw new Error("Missing rebuilt PRX part");
  }
  modules[replacementKey] = { ...candidate, parts: candidate.parts.map(part => rebasePart(part, bundle)) };
  const staged = join(input, "index.json");
  writeFileSync(staged, JSON.stringify({ ...base, modules }, null, 2) + "\n");
  linkSync(staged, outputIndex);
  console.log(`Rebuilt ${basename(source)} (${candidate.sha1}) in ${relative(process.cwd(), outputIndex)}`);
} catch (error) {
  rmSync(run, { recursive: true, force: true });
  throw error;
} finally {
  rmSync(input, { recursive: true, force: true });
}
