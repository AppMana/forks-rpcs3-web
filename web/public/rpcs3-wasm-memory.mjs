// Single source of truth for the shared Wasm memory contract.
//
// Every module that shares the emulator's linear memory — the core runtime,
// AOT side modules from both recompilers, and the JS hosts that instantiate
// them — must declare the same maximum, or instantiation fails with a
// memory-import mismatch. Change the numbers here only; CMake parses this
// file at configure time, the recompilers receive them as compile
// definitions, and the JS tooling imports them directly.

export const WASM32_MAXIMUM_MEMORY_BYTES = 2147483648;
export const WASM64_MAXIMUM_MEMORY_BYTES = 6442450944;

export const WASM_PAGE_BYTES = 65536;

export const wasmMaximumMemoryBytes = (memory64) =>
  memory64 ? WASM64_MAXIMUM_MEMORY_BYTES : WASM32_MAXIMUM_MEMORY_BYTES;

export const wasmMaximumMemoryPages = (memory64) =>
  wasmMaximumMemoryBytes(memory64) / WASM_PAGE_BYTES;
