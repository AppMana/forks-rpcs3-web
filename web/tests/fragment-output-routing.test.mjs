import { expect, it } from "vitest";
import { translateRsxProgram } from "../public/rpcs3-webgpu-renderer.mjs";

function translate(control, outputs, words = [1, 0, 0, 0]) {
  const fragmentProgram = new Uint8Array(16);
  const view = new DataView(fragmentProgram.buffer);
  // RSX fragment bytecode swaps adjacent bytes in each 32-bit word.
  for (const [index, word] of words.entries()) {
    view.setUint32(index * 4, ((word & 0x00ff00ff) << 8) | ((word & 0xff00ff00) >>> 8), true);
  }
  return translateRsxProgram({ vertexProgram: new Uint8Array(0), vertexProgramEntry: 0,
    fragmentProgram, fragmentProgramControl: control,
    colorTargetCount: outputs.length, colorOutputIndices: outputs }).code;
}

it("preserves a lone nonzero MRT export when earlier attachments are disabled", () => {
  expect(translate(0x40, [1])).toContain("return r32[2];");
  expect(translate(0, [1])).toContain("return r16[4];");
});

it("routes sparse MRT exports in attachment order for full and half precision", () => {
  expect(translate(0x40, [0, 2, 3])).toContain("return FragmentOut(r32[0], r32[3], r32[4]);");
  expect(translate(0, [0, 2, 3])).toContain("return FragmentOut(r16[0], r16[6], r16[8]);");
});

it("rejects invalid output indices instead of generating an incorrect shader", () => {
  expect(() => translate(0x40, [4])).toThrow("invalid RSX color output mapping");
  expect(() => translate(0x40, [-1])).toThrow("invalid RSX color output mapping");
});

it.each([[0, "r32"], [1, "r16"]])("covers all six-bit fragment register indices (half precision %d)", (half, file) => {
  const move = (1 << 24) | (0xf << 9) | (half << 7) | (62 << 1) | 1;
  const source = (7 << 18) | (half << 8) | (63 << 2);
  const shader = translate(0x40, [0], [move, source, 0, 0]);
  expect(shader).toContain(`var ${file}: array<vec4f, 64>;`);
  expect(shader).toContain(`${file}[63]`);
  expect(shader).toContain(`${file}[62].x = instructionValue0.x;`);
});
