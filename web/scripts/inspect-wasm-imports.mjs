#!/usr/bin/env node
// Print the imports and selected exports of one or more wasm modules.
// Usage: node web/scripts/inspect-wasm-imports.mjs <file.wasm> [--filter <substring>]
import { readFileSync } from "node:fs";

const args = process.argv.slice(2);
const filterAt = args.indexOf("--filter");
const filter = filterAt >= 0 ? args[filterAt + 1] : null;
const files = args.filter((arg, index) => !arg.startsWith("--") && index !== filterAt + 1);

for (const file of files) {
  const bytes = readFileSync(file);
  const mod = new WebAssembly.Module(bytes);
  const imports = WebAssembly.Module.imports(mod);
  const exportsList = WebAssembly.Module.exports(mod);
  console.log(`${file}: ${imports.length} imports, ${exportsList.length} exports`);
  for (const entry of imports) {
    if (filter && !`${entry.module}.${entry.name}`.includes(filter)) continue;
    console.log(`  import ${entry.module}.${entry.name} (${entry.kind})`);
  }
  for (const entry of exportsList) {
    if (filter && !entry.name.includes(filter)) continue;
    if (entry.kind === "global") console.log(`  export global ${entry.name}`);
  }
}
