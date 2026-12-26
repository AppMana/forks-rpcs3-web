import test from "node:test";
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";
import { translateRsxProgram } from "../public/rpcs3-webgpu-renderer.mjs";

const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "../..");

test("Tekken 6 regression: web host provides non-null MsgDialogBase handler so cellMsgDialogOpen2 never loops BUSY", () => {
  const src = readFileSync(path.join(repoRoot, "web/host/rpcs3_web_main.cpp"), "utf8");
  assert.match(src, /struct web_msg_dialog final : MsgDialogBase/);
  assert.match(src, /callbacks\.get_msg_dialog\s*=\s*\[\]\(\)\s*->\s*std::shared_ptr<MsgDialogBase>\s*\{\s*return std::make_shared<web_msg_dialog>\(\);/);
  assert.match(src, /CELL_MSGDIALOG_BUTTON_OK/);
  assert.match(src, /CELL_MSGDIALOG_BUTTON_YES/);
  assert.match(src, /CELL_MSGDIALOG_BUTTON_NONE/);
});

test("RSX WebGPU presentation handles overlapping RTTs, VRAM fallback, and local-to-local GPU blits", () => {
  const src = readFileSync(path.join(repoRoot, "rpcs3/Emu/RSX/WG/WebGPUDirectGSRender.cpp"), "utf8");
  assert.match(src, /display_mode = "overlap-rtt"/);
  assert.match(src, /display_mode = "local-blit"/);
  assert.match(src, /display_mode = "vram-upload"/);
  assert.match(src, /const bool local_to_local = src\.dma == CELL_GCM_CONTEXT_DMA_MEMORY_FRAME_BUFFER && dst\.dma == CELL_GCM_CONTEXT_DMA_MEMORY_FRAME_BUFFER/);
});

test("SotC regression: RSX scalar vertex opcode 9 (BRI) translates without throwing", () => {
  // Minimal 1-instruction RSX vertex program with scalarOpcode=9 (BRI), vectorOpcode=0, end=1
  const vp = new ArrayBuffer(16);
  const vpv = new DataView(vp);
  vpv.setUint32(0, 0, true);
  vpv.setUint32(4, 9 << 27, true); // scalarOpcode = 9 (BRI)
  vpv.setUint32(8, 0, true);
  vpv.setUint32(12, 1, true); // end = 1

  // Minimal 1-instruction RSX fragment program (NOP + end)
  const fp = new ArrayBuffer(16);
  const fpv = new DataView(fp);
  // Fragment words are halfword-swapped big-endian: bit 0 of word0 is end=1 -> 0x00010000
  fpv.setUint32(0, 0x00010000, false);

  const result = translateRsxProgram({
    vertexProgram: new Uint8Array(vp),
    vertexProgramEntry: 0,
    vertexProgramControl: 0,
    vertexAttribOutputMask: 0x1,
    fragmentProgram: new Uint8Array(fp),
    fragmentProgramControl: 0,
    textureDimensions: new Uint8Array(16).fill(0xff),
    textureSwizzles: "",
    colorTargetCount: 1,
    alphaFunc: 0,
    colorOutputMap: 0,
  });
  assert.ok(result && typeof result.code === "string" && result.code.includes("@vertex"), "expected valid WGSL vertex shader output");
});
