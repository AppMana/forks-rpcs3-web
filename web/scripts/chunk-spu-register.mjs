#!/usr/bin/env node
// Splits a giant k_pairs[] array inside spu_static_register.cpp into
// noinline chunk functions (<= 8,192 entries each) to stay well under V8's
// 7,654,321-byte maximum Wasm function size limit.
import { readFileSync, writeFileSync } from "node:fs";

const path = process.argv[2];
if (!path) throw new Error("usage: chunk-spu-register.mjs PATH/TO/spu_static_register.cpp");

const chunkSize = 8192;
const src = readFileSync(path, "utf8");
const startMarker = "uint32_t rpcs3_web_register_static_spu_blocks() {";
const startIdx = src.indexOf(startMarker);
if (startIdx < 0) throw new Error("rpcs3_web_register_static_spu_blocks() not found");

const pairsStart = src.indexOf("  static const uint32_t k_pairs[] = {", startIdx);
const pairsEnd = src.indexOf("  };", pairsStart);
const regCallEnd = src.indexOf("  spu_web_aot_register(k_pairs, k_count);", pairsEnd);
if (pairsStart < 0 || pairsEnd < 0 || regCallEnd < 0) {
  throw new Error("already chunked or unexpected format");
}

const body = src.slice(pairsStart + "  static const uint32_t k_pairs[] = {\n".length, pairsEnd);
const pairLines = body.split("\n").map((l) => l.trim()).filter((l) => l.length > 0);
const entryRe = /0x[0-9a-f]+u,\s*static_cast<uint32_t>\(reinterpret_cast<uintptr_t>\(&spu_static_fn_\d+\)\)/gi;
const entries = pairLines.flatMap((l) => l.match(entryRe) || []);
if (!entries.length) throw new Error("no entries parsed from k_pairs[]");

const chunks = [];
for (let i = 0; i < entries.length; i += chunkSize) {
  chunks.push(entries.slice(i, i + chunkSize));
}

const chunkDefs = chunks.map((slice, c) => {
  const rows = [];
  for (let i = 0; i < slice.length; i += 2) {
    rows.push(`    ${slice.slice(i, i + 2).join(", ")},`);
  }
  return [
    `static __attribute__((noinline)) void rpcs3_register_spu_chunk_${c}() {`,
    `  static const uint32_t k_pairs[] = {`,
    ...rows,
    `  };`,
    `  spu_web_aot_register(k_pairs, ${slice.length}u);`,
    `}`,
  ].join("\n");
}).join("\n");

const calls = chunks.map((_, c) => `  rpcs3_register_spu_chunk_${c}();`).join("\n");
const updated =
  src.slice(0, startIdx) +
  chunkDefs + "\n" +
  startMarker + "\n" +
  `  constexpr uint32_t k_count = ${entries.length}u;\n` +
  calls +
  src.slice(regCallEnd + "  spu_web_aot_register(k_pairs, k_count);".length);

writeFileSync(path, updated);
console.log(`Chunked ${entries.length} entries into ${chunks.length} noinline functions in ${path}`);
