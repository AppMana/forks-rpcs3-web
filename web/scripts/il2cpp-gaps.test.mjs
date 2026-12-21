import test from "node:test";
import assert from "node:assert/strict";
import { readFileSync, existsSync } from "node:fs";
import { join } from "node:path";
import { fileURLToPath } from "node:url";

const repoRoot = fileURLToPath(new URL("../..", import.meta.url));
const read = (rel) => readFileSync(join(repoRoot, rel), "utf8");

test("GAP 1: static PPU and SPU registration avoid startup std::vector heap allocation", () => {
  const mc = read("tools/recomp/ModuleCompiler.cpp");
  const spuBundler = read("web/scripts/build-spu-aot-bundle.mjs");
  assert.doesNotMatch(
    mc,
    /pairs\.resize\(n \* 2\)/,
    "ModuleCompiler --static-lib should register from static .rodata without resizing a std::vector per shard",
  );
  assert.doesNotMatch(
    spuBundler,
    /std::vector<uint32_t> pairs\(k_count \* 2u\)/,
    "build-spu-aot-bundle --static-lib should register from static .rodata pairs without copying into a heap std::vector",
  );
});

test("GAP 2: Shadow-LR direct call ABI option exists in PPUTranslator, ModuleLifter, and PPUThread", () => {
  const translator = read("rpcs3/Emu/Cell/PPUTranslator.cpp");
  const lifter = read("tools/recomp/ModuleLifter.cpp");
  const thread = read("rpcs3/Emu/Cell/PPUThread.cpp");
  assert.match(translator, /m_wasm_expected_lr = Trunc\(RegLoad\(m_lr\)/, "PPUTranslator must capture expected_lr on entry");
  assert.match(translator, /shadow_lr_ret/, "BCLR must emit Shadow-LR host ret select");
  assert.match(lifter, /RPCS3_PPU_SHADOW_LR/, "ModuleLifter must support i32 return signature under RPCS3_PPU_SHADOW_LR=1");
  assert.match(thread, /RPCS3_STATIC_TITLE_SHADOW_LR/, "PPUThread must handle non-zero Shadow-LR redirect PC");
});

test("GAP 3: RSX vertex stream cache avoids unconditional memcmp when page version is unchanged", () => {
  const rsx = read("rpcs3/Emu/RSX/WG/WebGPUDirectGSRender.cpp");
  const hitIdx = rsx.lastIndexOf("vertex_stream_bytes_equal");
  assert.ok(hitIdx > 0, "expected vertex_stream_bytes_equal call site in WebGPUDirectGSRender.cpp");
  const window = rsx.slice(Math.max(0, hitIdx - 1200), hitIdx + 500);
  assert.match(
    window,
    /web_page_version_sum|page_version/,
    "stream cache hit path should check guest page_version before falling back to vertex_stream_bytes_equal memcmp",
  );
});

test("GAP 4: monolithic static CMake/helper supports RPCS3_STATIC_PRX_LIBS for folding .sprx modules", () => {
  const cmake = read("rpcs3/CMakeLists.txt");
  assert.match(
    cmake,
    /RPCS3_STATIC_PRX_LIBS/,
    "rpcs3/CMakeLists.txt should support linking static firmware .sprx archives alongside EBOOT.BIN",
  );
});

test("GAP 5: reusable monolithic build script defaults to --spu-prune-unused and supports --fast-link", () => {
  const scriptPath = join(repoRoot, "web/scripts/build-monolithic-title.mjs");
  assert.ok(existsSync(scriptPath), "web/scripts/build-monolithic-title.mjs should exist");
  const src = read("web/scripts/build-monolithic-title.mjs");
  assert.match(src, /--spu-prune-unused/, "must pass --spu-prune-unused by default");
  assert.match(src, /--spu-lift-cache/, "must support --spu-lift-cache for incremental builds");
  assert.match(src, /RPCS3_WEB_FAST_LINK/, "must wire --fast-link to RPCS3_WEB_FAST_LINK=ON");
});

test("GAP 6: WasmCallPolicy resolves __bb_0x interior blocks across import stubs, syscalls, and jump tables", () => {
  const src = read("Utilities/WasmCallPolicy.h");
  assert.ok(
    (src.match(/__bb_0x\{0:x\}/g) || []).length >= 3,
    "import stubs, syscall continuations, and jump tables must all resolve __bb_0x interior blocks",
  );
});
