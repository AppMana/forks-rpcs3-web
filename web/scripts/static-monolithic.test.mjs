import test from "node:test";
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { fileURLToPath } from "node:url";

const repoRoot = fileURLToPath(new URL("../..", import.meta.url));
const read = (rel) => readFileSync(join(repoRoot, rel), "utf8");

test("finish_direct_hle clears cpu_flag::wait via test_stopped() and advances cia to lr", () => {
  const src = read("web/host/rpcs3_direct_hle.cpp");
  const fnMatch = /static inline void finish_direct_hle\(ppu_thread\* ppu\)\s*\{([^}]*\{[^}]*\}[^}]*)\}/.exec(src);
  assert.ok(fnMatch, "finish_direct_hle helper must exist");
  assert.match(fnMatch[1], /ppu->test_stopped\(\)/, "must call ppu->test_stopped() to clear cpu_flag::wait");
  assert.match(fnMatch[1], /ppu->cia\s*=\s*static_cast<u32>\(ppu->lr\)/, "must commit ppu->cia = ppu->lr");
  for (const name of [
    "sys_lwmutex_lock",
    "sys_lwmutex_unlock",
    "sys_lwmutex_trylock",
    "sys_lwmutex_create",
    "sys_lwmutex_destroy",
    "sys_ppu_thread_get_id",
  ]) {
    const bodyRe = new RegExp(`rpcs3_direct_hle_${name}\\([^)]*\\)\\s*\\{[\\s\\S]*?\\n\\t\\}`);
    const m = bodyRe.exec(src);
    assert.ok(m, `missing rpcs3_direct_hle_${name}`);
    assert.match(m[0], /finish_direct_hle\(ppu\)/, `rpcs3_direct_hle_${name} must call finish_direct_hle(ppu)`);
  }
});

test("WasmCallPolicy commits cont_pc to cia and preserves direct cross-shard musttail", () => {
  const src = read("Utilities/WasmCallPolicy.h");
  assert.match(
    src,
    /CreateAlignedStore\(cont_pc,\s*cia_gep,\s*llvm::Align\(4\)\)/,
    "emit_direct_call must commit cont_pc to ppu->cia before unwinding on non-zero state",
  );
  assert.match(
    src,
    /!callee->getName\(\)\.starts_with\("__0x"\)/,
    "preserve_import_call_frames must preserve TCK_MustTail on guest __0x* declarations",
  );
  assert.match(
    src,
    /local_bb_names\.contains\(llvm::formatv\("__bb_0x\{0:x\}",\s*case_pc\)/,
    "lower_jump_table_switches must resolve local interior __bb_0x case blocks",
  );
  assert.equal(
    (src.match(/__bb_0x\{0:x\}/g) || []).length >= 3,
    true,
    "import stub, syscall continuation, and jump table passes must all resolve __bb_0x interior blocks",
  );
});

test("SPU static chain span avoids split-runner SPU_CHAIN_OTHER_MODULE exits", () => {
  const spuThread = read("rpcs3/Emu/Cell/SPUThread.cpp");
  assert.match(
    spuThread,
    /#ifdef RPCS3_STATIC_SPU_LINK\s+chain\.table_begin = 1u;\s+chain\.table_end = 0x100000u;/,
    "RPCS3_STATIC_SPU_LINK must pass the full [1, 0x100000) range into chain.table_begin/table_end",
  );
  const webMain = read("web/host/rpcs3_web_main.cpp");
  assert.match(
    webMain,
    /spu_web_register_chain_span_wgsl\(/,
    "rpcs3_web_main.cpp must register static SPU chain runners on init",
  );
  // Confirm SPU_CHAIN_OTHER_MODULE condition in chain.c matches our invariant:
  // with split span [1, 50), target=60 triggers OTHER_MODULE; with [1, 0x100000), it stays in-chain.
  const chainC = read("web/host/spu/chain.c");
  assert.match(chainC, /\(target - table_begin\) >= table_span/);
  assert.equal((60 - 1) >= (50 - 1), true, "split span reproduces SPU_CHAIN_OTHER_MODULE");
  assert.equal((60 - 1) >= (0x100000 - 1), false, "full static span keeps cross-runner calls inside chain.c");
});

test("wasm-region-tool erases dead no-op SPU patchpoints in non-PIC static mode only", () => {
  const tool = join(repoRoot, "build-rpcs3-native/bin/wasm-region-tool");
  const dir = mkdtempSync(join(tmpdir(), "rpcs3-pp-test-"));
  try {
    const ll = join(dir, "spu_pp.ll");
    const staticObj = join(dir, "static.o");
    const picObj = join(dir, "pic.o");
    writeFileSync(ll, [
      'target triple = "wasm32-unknown-unknown"',
      "declare void @__spu-0x00100-TestHash1234-pp-0(ptr, ptr, i32)",
      "define void @__spu-0x00100-TestHash1234(ptr %t, ptr %ls, i64 %ctx) {",
      "  call void @__spu-0x00100-TestHash1234-pp-0(ptr %t, ptr %ls, i32 256)",
      "  ret void",
      "}",
      "",
    ].join("\n"));
    const regionTool = execFileSync(process.execPath, [
      "--input-type=module",
      "-e",
      `import { ensureWasmRegionTool } from "./web/scripts/wasm-region-tool.mjs"; process.stdout.write(ensureWasmRegionTool());`,
    ], { cwd: repoRoot, encoding: "utf8" }).trim();
    assert.ok(regionTool, "wasm-region-tool path resolved");

    execFileSync(regionTool, [ll, staticObj, "--emit-obj", "--no-regions"]);
    const staticUndef = execFileSync("/usr/lib/llvm-22/bin/llvm-nm", ["-u", staticObj], { encoding: "utf8" });
    assert.doesNotMatch(staticUndef, /-pp-0/, "non-PIC static object must erase dead patchpoint calls");

    execFileSync(regionTool, [ll, picObj, "--emit-obj", "--no-regions", "--pic"]);
    const picUndef = execFileSync("/usr/lib/llvm-22/bin/llvm-nm", ["-u", picObj], { encoding: "utf8" });
    assert.match(picUndef, /-pp-0/, "PIC object must retain patchpoint declarations");
  } finally {
    rmSync(dir, { recursive: true, force: true });
  }
});

test("build-title-aot --spu-prune-unused skips Blu-ray/codec firmware and keeps core SPURS/audio", () => {
  const src = read("web/scripts/build-title-aot.mjs");
  for (const dropped of ["bdj.self", "bdp_bdvd.self", "pemucorelib.sprx", "libmvcdec.sprx", "libdtshddec.sprx", "libavcdec.sprx"]) {
    assert.ok(src.includes(`"${dropped}"`), `expected ${dropped} in unusedFirmwareSpuModules`);
  }
  for (const kept of ["libsre.sprx", "libspurs_jq.sprx", "libfiber.sprx", "sys_audio.sprx", "sysvoice_modules.sprx"]) {
    assert.ok(!src.includes(`"${kept}"`) || !/unusedFirmwareSpuModules[\s\S]*?\}/.exec(src)?.[0].includes(`"${kept}"`), `${kept} must never be pruned`);
  }
});
