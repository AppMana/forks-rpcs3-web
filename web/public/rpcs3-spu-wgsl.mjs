/**
 * SPU-to-WebGPU Compute Shader (WGSL) AOT Compiler & High-Level SPU Shader Library
 *
 * Translates Cell Broadband Engine SPU 128-bit SIMD instruction blocks into
 * WebGPU Compute Shaders (WGSL) backed by a reusable WGSL SPU intrinsic and
 * HLE library (SPU_SHADER_LIBRARY_WGSL).
 */

export const SPU_RECIPROCAL_WGSL = /* wgsl */ `
const SPU_RECIPROCAL_FRACTIONS = array<u32, 32>(
  0x7ffbe0u, 0x7f87a6u, 0x70ef72u, 0x708b40u, 0x638b12u, 0x633aeau, 0x5792c4u, 0x574aa0u,
  0x4cca7eu, 0x4c9262u, 0x430a44u, 0x42d62au, 0x3a2e12u, 0x39fdfau, 0x3215e4u, 0x31f1d2u,
  0x2aa9beu, 0x2a85acu, 0x23d59au, 0x23bd8eu, 0x1d8576u, 0x1d8576u, 0x17ad5au, 0x17ad5au,
  0x124543u, 0x124543u, 0x0d392du, 0x0d392du, 0x08851au, 0x08851au, 0x041d07u, 0x041d07u,
);

fn spu_frest_lane(word: u32) -> u32 {
  let exponent = (word >> 23u) & 255u;
  let estimate = select(253u - min(exponent, 253u), 255u, exponent == 0u);
  return (word & 0x80000000u) | (estimate << 23u) | SPU_RECIPROCAL_FRACTIONS[(word >> 18u) & 31u];
}

fn spu_fi_lane(word: u32, estimate: u32) -> u32 {
  // Match the Wasm SPU lifter's fixed-point interpolation and exponent clamp.
  let base = (estimate & 0x7ffc00u) << 9u;
  let product = (estimate & 0x3ffu) * (word & 0x7ffffu);
  let adjustExponent = product > base;
  let fraction = ((base - product) >> select(9u, 8u, adjustExponent)) & 0x7fffffu;
  let exponent = (estimate & 0xff800000u) - select(0u, 0x800000u, adjustExponent);
  return (exponent & 0x80000000u) | min(exponent & 0x7fffffffu, 0x7f7fffffu) | fraction;
}
`;

export const SPU_LEAF_STATE_WGSL = /* wgsl */ `
struct SpuContext {
  gpr: array<vec4<u32>, 128>,
  ls: array<vec4<u32>, 16384>,
  pc: u32,
  status: u32,
  hle_calls: u32,
  cycles: u32,
};
`;
export const SPU_LEAF_STATE_BYTES = 128 * 16 + 256 * 1024 + 16;
const SPU_CONTEXT_BINDING_WGSL = "@group(0) @binding(0) var<storage, read_write> ctx: SpuContext;";

export const SPU_SHADER_LIBRARY_WGSL = /* wgsl */ `
${SPU_LEAF_STATE_WGSL}
${SPU_CONTEXT_BINDING_WGSL}

fn spu_splat_u32(val: u32) -> vec4<u32> {
  return vec4<u32>(val, val, val, val);
}

fn spu_add_u32(ra: vec4<u32>, rb: vec4<u32>) -> vec4<u32> {
  return ra + rb;
}

fn spu_sub_u32(ra: vec4<u32>, rb: vec4<u32>) -> vec4<u32> {
  return rb - ra;
}

fn spu_mpyu(ra: vec4<u32>, rb: vec4<u32>) -> vec4<u32> {
  return (ra & vec4<u32>(0xffffu)) * (rb & vec4<u32>(0xffffu));
}

fn spu_mpya(ra: vec4<u32>, rb: vec4<u32>, rc: vec4<u32>) -> vec4<u32> {
  let a_lo = (vec4<i32>(ra) << vec4<u32>(16u)) >> vec4<u32>(16u);
  let b_lo = (vec4<i32>(rb) << vec4<u32>(16u)) >> vec4<u32>(16u);
  return vec4<u32>(a_lo * b_lo) + rc;
}

fn spu_selb(ra: vec4<u32>, rb: vec4<u32>, mask: vec4<u32>) -> vec4<u32> {
  return (ra & (~mask)) | (rb & mask);
}

fn spu_eqv(ra: vec4<u32>, rb: vec4<u32>) -> vec4<u32> {
  return ~(ra ^ rb);
}

fn spu_nand(ra: vec4<u32>, rb: vec4<u32>) -> vec4<u32> {
  return ~(ra & rb);
}

fn spu_nor(ra: vec4<u32>, rb: vec4<u32>) -> vec4<u32> {
  return ~(ra | rb);
}

fn spu_andc(ra: vec4<u32>, rb: vec4<u32>) -> vec4<u32> {
  return ra & (~rb);
}

fn spu_orc(ra: vec4<u32>, rb: vec4<u32>) -> vec4<u32> {
  return ra | (~rb);
}

fn spu_clz(ra: vec4<u32>) -> vec4<u32> {
  return countLeadingZeros(ra);
}

fn spu_cntb(ra: vec4<u32>) -> vec4<u32> {
  let b0 = countOneBits((ra >> vec4<u32>(24u)) & vec4<u32>(0xffu));
  let b1 = countOneBits((ra >> vec4<u32>(16u)) & vec4<u32>(0xffu));
  let b2 = countOneBits((ra >> vec4<u32>(8u)) & vec4<u32>(0xffu));
  let b3 = countOneBits(ra & vec4<u32>(0xffu));
  return (b0 << vec4<u32>(24u)) | (b1 << vec4<u32>(16u)) | (b2 << vec4<u32>(8u)) | b3;
}

fn spu_fsm(mask4: u32) -> vec4<u32> {
  return vec4<u32>(
    select(0u, 0xffffffffu, (mask4 & 8u) != 0u),
    select(0u, 0xffffffffu, (mask4 & 4u) != 0u),
    select(0u, 0xffffffffu, (mask4 & 2u) != 0u),
    select(0u, 0xffffffffu, (mask4 & 1u) != 0u)
  );
}

fn spu_ceq(ra: vec4<u32>, rb: vec4<u32>) -> vec4<u32> {
  return select(vec4<u32>(0u), vec4<u32>(0xffffffffu), ra == rb);
}

fn spu_ceqbi(value: vec4<u32>, immediate: u32) -> vec4<u32> {
  let difference = value ^ vec4<u32>(immediate * 0x01010101u);
  let low = vec4<u32>(0x7f7f7f7fu);
  // Adding 127 to the low seven bits cannot carry into the next byte.
  let equal = ~(difference | ((difference & low) + low)) & vec4<u32>(0x80808080u);
  return (equal >> vec4<u32>(7u)) * vec4<u32>(255u);
}

fn spu_cgt(ra: vec4<u32>, rb: vec4<u32>) -> vec4<u32> {
  return select(vec4<u32>(0u), vec4<u32>(0xffffffffu), vec4<i32>(ra) > vec4<i32>(rb));
}

fn spu_clgt(ra: vec4<u32>, rb: vec4<u32>) -> vec4<u32> {
  return select(vec4<u32>(0u), vec4<u32>(0xffffffffu), ra > rb);
}

fn spu_absdb(ra: vec4<u32>, rb: vec4<u32>) -> vec4<u32> {
  var result = vec4<u32>(0u);
  for (var shift = 0u; shift < 32u; shift += 8u) {
    let a = (ra >> vec4<u32>(shift)) & vec4<u32>(0xffu);
    let b = (rb >> vec4<u32>(shift)) & vec4<u32>(0xffu);
    result |= (max(a, b) - min(a, b)) << vec4<u32>(shift);
  }
  return result;
}

fn spu_clgtb(ra: vec4<u32>, rb: vec4<u32>) -> vec4<u32> {
  var result = vec4<u32>(0u);
  for (var shift = 0u; shift < 32u; shift += 8u) {
    let mask = vec4<u32>(0xffu << shift);
    result |= select(vec4<u32>(0u), mask, (ra & mask) > (rb & mask));
  }
  return result;
}

fn spu_sum_bytes(value: vec4<u32>) -> vec4<u32> {
  let mask = vec4<u32>(0xffu);
  return (value & mask) + ((value >> vec4<u32>(8u)) & mask)
    + ((value >> vec4<u32>(16u)) & mask) + (value >> vec4<u32>(24u));
}

fn spu_sumb(ra: vec4<u32>, rb: vec4<u32>) -> vec4<u32> {
  return spu_sum_bytes(ra) | (spu_sum_bytes(rb) << vec4<u32>(16u));
}

fn spu_fa(ra: vec4<u32>, rb: vec4<u32>) -> vec4<u32> {
  return bitcast<vec4<u32>>(bitcast<vec4<f32>>(ra) + bitcast<vec4<f32>>(rb));
}

fn spu_fs(ra: vec4<u32>, rb: vec4<u32>) -> vec4<u32> {
  return bitcast<vec4<u32>>(bitcast<vec4<f32>>(ra) - bitcast<vec4<f32>>(rb));
}

fn spu_fm(ra: vec4<u32>, rb: vec4<u32>) -> vec4<u32> {
  let a = bitcast<vec4f>(ra);
  let b = bitcast<vec4f>(rb);
  let zero = ((ra & vec4u(0x7fffffffu)) == vec4u(0u)) | ((rb & vec4u(0x7fffffffu)) == vec4u(0u));
  let special = ((ra & vec4u(0x7f800000u)) == vec4u(0x7f800000u)) | ((rb & vec4u(0x7f800000u)) == vec4u(0x7f800000u));
  // SPU approximate mode masks a zero multiplier even for a non-finite operand.
  return select(bitcast<vec4u>(a * b), vec4u(0u), zero & special);
}

fn spu_fma(ra: vec4<u32>, rb: vec4<u32>, rc: vec4<u32>) -> vec4<u32> {
  return bitcast<vec4<u32>>(fma(bitcast<vec4<f32>>(ra), bitcast<vec4<f32>>(rb), bitcast<vec4<f32>>(rc)));
}

fn spu_fms(ra: vec4<u32>, rb: vec4<u32>, rc: vec4<u32>) -> vec4<u32> {
  return bitcast<vec4<u32>>(fma(bitcast<vec4<f32>>(ra), bitcast<vec4<f32>>(rb), -bitcast<vec4<f32>>(rc)));
}

fn spu_fnms(ra: vec4<u32>, rb: vec4<u32>, rc: vec4<u32>) -> vec4<u32> {
  return bitcast<vec4<u32>>(bitcast<vec4<f32>>(rc) - (bitcast<vec4<f32>>(ra) * bitcast<vec4<f32>>(rb)));
}

${SPU_RECIPROCAL_WGSL}

fn spu_frest(ra: vec4<u32>) -> vec4<u32> {
  return vec4u(spu_frest_lane(ra.x), spu_frest_lane(ra.y), spu_frest_lane(ra.z), spu_frest_lane(ra.w));
}

fn spu_fi(ra: vec4<u32>, rb: vec4<u32>) -> vec4<u32> {
  return vec4u(spu_fi_lane(ra.x, rb.x), spu_fi_lane(ra.y, rb.y), spu_fi_lane(ra.z, rb.z), spu_fi_lane(ra.w, rb.w));
}

fn spu_frsqest(ra: vec4<u32>) -> vec4<u32> {
  return bitcast<vec4<u32>>(inverseSqrt(max(abs(bitcast<vec4<f32>>(ra)), vec4<f32>(1e-30))));
}

fn spu_fcgt(ra: vec4<u32>, rb: vec4<u32>) -> vec4<u32> {
  return select(vec4<u32>(0u), vec4<u32>(0xffffffffu), bitcast<vec4<f32>>(ra) > bitcast<vec4<f32>>(rb));
}

fn spu_fcmgt(ra: vec4<u32>, rb: vec4<u32>) -> vec4<u32> {
  return select(vec4<u32>(0u), vec4<u32>(0xffffffffu), abs(bitcast<vec4<f32>>(ra)) > abs(bitcast<vec4<f32>>(rb)));
}

fn spu_fceq(ra: vec4<u32>, rb: vec4<u32>) -> vec4<u32> {
  return select(vec4<u32>(0u), vec4<u32>(0xffffffffu), bitcast<vec4<f32>>(ra) == bitcast<vec4<f32>>(rb));
}

fn spu_cflts(ra: vec4<u32>, scale_exp: u32) -> vec4<u32> {
  let scale = exp2(f32(i32(173u - (scale_exp & 0xffu))));
  return vec4<u32>(vec4<i32>(bitcast<vec4<f32>>(ra) * scale));
}

fn spu_cfltu(ra: vec4<u32>, scale_exp: u32) -> vec4<u32> {
  let exponent = vec4<i32>((ra >> vec4<u32>(23u)) & vec4<u32>(255u));
  let significand = (ra & vec4<u32>(0x7fffffu)) | vec4<u32>(0x800000u);
  // Decode the SPU format directly. The adjusted shift includes the exponent
  // bias, the binary point of the significand, and the instruction scale.
  let shift = exponent + vec4<i32>(23 - i32(scale_exp));
  let left = vec4<u32>(clamp(shift, vec4<i32>(0), vec4<i32>(8)));
  let right = vec4<u32>(clamp(-shift, vec4<i32>(0), vec4<i32>(31)));
  let integer = (significand >> right) << left;
  let saturated = select(integer, vec4<u32>(0xffffffffu), shift > vec4<i32>(8));
  return select(saturated, vec4<u32>(0u), (bitcast<vec4<i32>>(ra) < vec4<i32>(0)) | (exponent == vec4<i32>(0)));
}

fn spu_csflt(ra: vec4<u32>, scale_exp: u32) -> vec4<u32> {
  let scale = exp2(f32(i32((scale_exp & 0xffu) - 155u)));
  return bitcast<vec4<u32>>(vec4<f32>(vec4<i32>(ra)) * scale);
}

fn spu_cuflt(ra: vec4<u32>, scale_exp: u32) -> vec4<u32> {
  let scale = exp2(f32(i32((scale_exp & 0xffu) - 155u)));
  return bitcast<vec4<u32>>(vec4<f32>(ra) * scale);
}

fn spu_get_byte(ra: vec4<u32>, rb: vec4<u32>, idx: u32) -> u32 {
  let b = idx & 31u;
  let w_vec = select(ra, rb, b >= 16u);
  let w_idx = (b >> 2u) & 3u;
  let shift = (3u - (b & 3u)) * 8u;
  return (w_vec[w_idx] >> shift) & 0xffu;
}

fn spu_shufb_bytes(ra: vec4u, rb: vec4u, c: vec4u) -> vec4u {
  let odd = (c & vec4u(4u)) != vec4u(0u);
  let high = (c & vec4u(8u)) != vec4u(0u);
  let a = select(select(ra.xxxx, ra.yyyy, odd), select(ra.zzzz, ra.wwww, odd), high);
  let b = select(select(rb.xxxx, rb.yyyy, odd), select(rb.zzzz, rb.wwww, odd), high);
  let word = select(a, b, (c & vec4u(16u)) != vec4u(0u));
  let shift = (vec4u(3u) - (c & vec4u(3u))) * vec4u(8u);
  let byte = (word >> shift) & vec4u(255u);
  let fill = select(vec4u(255u), vec4u(128u), (c & vec4u(32u)) != vec4u(0u));
  let special = select(vec4u(0u), fill, (c & vec4u(64u)) != vec4u(0u));
  return select(byte, special, (c & vec4u(128u)) != vec4u(0u));
}

fn spu_shufb(ra: vec4<u32>, rb: vec4<u32>, rc: vec4<u32>) -> vec4<u32> {
  let b0 = spu_shufb_bytes(ra, rb, rc >> vec4u(24u));
  let b1 = spu_shufb_bytes(ra, rb, rc >> vec4u(16u));
  let b2 = spu_shufb_bytes(ra, rb, rc >> vec4u(8u));
  let b3 = spu_shufb_bytes(ra, rb, rc);
  return (b0 << vec4u(24u)) | (b1 << vec4u(16u)) | (b2 << vec4u(8u)) | b3;
}

fn spu_rotqby(ra: vec4<u32>, count: u32) -> vec4<u32> {
  let s = count & 15u;
  if (s == 0u) { return ra; }
  let w_shift = s >> 2u;
  let bits = (s & 3u) * 8u;
  let rotated = vec4<u32>(ra[w_shift], ra[(w_shift + 1u) & 3u],
    ra[(w_shift + 2u) & 3u], ra[(w_shift + 3u) & 3u]);
  if (bits == 0u) { return rotated; }
  return (rotated << vec4<u32>(bits)) | (rotated.yzwx >> vec4<u32>(32u - bits));
}

fn spu_get_byte_vec_shl(ra: vec4<u32>, s: u32) -> vec4<u32> {
  let z = vec4<u32>(0u);
  var res = vec4<u32>(0u);
  for (var w = 0u; w < 4u; w = w + 1u) {
    let b0 = spu_get_byte(ra, z, w * 4u + 0u + s);
    let b1 = spu_get_byte(ra, z, w * 4u + 1u + s);
    let b2 = spu_get_byte(ra, z, w * 4u + 2u + s);
    let b3 = spu_get_byte(ra, z, w * 4u + 3u + s);
    res[w] = (b0 << 24u) | (b1 << 16u) | (b2 << 8u) | b3;
  }
  return res;
}

fn spu_shlqby(ra: vec4<u32>, count: u32) -> vec4<u32> {
  let s = count & 31u;
  if (s == 0u) { return ra; }
  if (s >= 16u) { return vec4<u32>(0u); }
  return spu_get_byte_vec_shl(ra, s);
}

fn spu_rotqmby(ra: vec4<u32>, count: i32) -> vec4<u32> {
  let s = u32((-count) & 31);
  if (s == 0u) { return ra; }
  if (s >= 16u) { return vec4<u32>(0u); }
  let z = vec4<u32>(0u);
  var res = vec4<u32>(0u);
  for (var w = 0u; w < 4u; w = w + 1u) {
    let b0 = spu_get_byte(z, ra, 16u - s + w * 4u + 0u);
    let b1 = spu_get_byte(z, ra, 16u - s + w * 4u + 1u);
    let b2 = spu_get_byte(z, ra, 16u - s + w * 4u + 2u);
    let b3 = spu_get_byte(z, ra, 16u - s + w * 4u + 3u);
    res[w] = (b0 << 24u) | (b1 << 16u) | (b2 << 8u) | b3;
  }
  return res;
}

fn spu_cbd(offset: u32) -> vec4<u32> {
  var base = vec4<u32>(0x10111213u, 0x14151617u, 0x18191a1bu, 0x1c1d1e1fu);
  let pos = offset & 15u;
  let w = pos >> 2u;
  let shift = (3u - (pos & 3u)) * 8u;
  base[w] = (base[w] & ~(0xffu << shift)) | (0x03u << shift);
  return base;
}

fn spu_chd(offset: u32) -> vec4<u32> {
  var base = vec4<u32>(0x10111213u, 0x14151617u, 0x18191a1bu, 0x1c1d1e1fu);
  let pos = offset & 14u;
  let w = pos >> 2u;
  let shift = (2u - (pos & 2u)) * 8u;
  base[w] = (base[w] & ~(0xffffu << shift)) | (0x0203u << shift);
  return base;
}

fn spu_cwd(offset: u32) -> vec4<u32> {
  var base = vec4<u32>(0x10111213u, 0x14151617u, 0x18191a1bu, 0x1c1d1e1fu);
  let w = (offset >> 2u) & 3u;
  base[w] = 0x00010203u;
  return base;
}

fn spu_cdd(offset: u32) -> vec4<u32> {
  var base = vec4<u32>(0x10111213u, 0x14151617u, 0x18191a1bu, 0x1c1d1e1fu);
  if ((offset & 8u) == 0u) {
    base.x = 0x00010203u;
    base.y = 0x04050607u;
  } else {
    base.z = 0x00010203u;
    base.w = 0x04050607u;
  }
  return base;
}

fn spu_lqd(lsa: u32) -> vec4<u32> {
  return ctx.ls[(lsa & 0x3fff0u) >> 4u];
}

fn spu_stqd(lsa: u32, val: vec4<u32>) {
  ctx.ls[(lsa & 0x3fff0u) >> 4u] = val;
}

// High-Level Emulated (HLE) SPU Shader Library Kernels
fn spu_hle_memcpy_ls(dst_lsa: u32, src_lsa: u32, byte_count: u32) {
  let qwords = min((byte_count + 15u) >> 4u, 256u);
  let dst_q = (dst_lsa & 0x3fff0u) >> 4u;
  let src_q = (src_lsa & 0x3fff0u) >> 4u;
  for (var i = 0u; i < qwords; i = i + 1u) {
    ctx.ls[(dst_q + i) & 0x3fffu] = ctx.ls[(src_q + i) & 0x3fffu];
  }
  ctx.hle_calls = ctx.hle_calls + 1u;
}

fn spu_hle_memset_ls(dst_lsa: u32, pattern: vec4<u32>, byte_count: u32) {
  let qwords = min((byte_count + 15u) >> 4u, 256u);
  let dst_q = (dst_lsa & 0x3fff0u) >> 4u;
  for (var i = 0u; i < qwords; i = i + 1u) {
    ctx.ls[(dst_q + i) & 0x3fffu] = pattern;
  }
  ctx.hle_calls = ctx.hle_calls + 1u;
}

fn spu_hle_mat4_transform(m0: vec4<u32>, m1: vec4<u32>, m2: vec4<u32>, m3: vec4<u32>, v: vec4<u32>) -> vec4<u32> {
  let vf = bitcast<vec4<f32>>(v);
  let r0 = bitcast<vec4<f32>>(m0) * vf.xxxx;
  let r1 = fma(bitcast<vec4<f32>>(m1), vf.yyyy, r0);
  let r2 = fma(bitcast<vec4<f32>>(m2), vf.zzzz, r1);
  let r3 = fma(bitcast<vec4<f32>>(m3), vf.wwww, r2);
  ctx.hle_calls = ctx.hle_calls + 1u;
  return bitcast<vec4<u32>>(r3);
}
`;

function signExtend(val, bits) {
  const shift = 32 - bits;
  return (val << shift) >> shift;
}

function u32Hex(val) {
  return `0x${(val >>> 0).toString(16)}u`;
}


// The runtime catalog admits instructions whose effects the GPU dispatch can commit.
// Reciprocal estimate and interpolation use the SPU encoding. Other SPU
// floating-point operations require additional semantic validation.
const registerOps = new Set([
  0x001, 0x040, 0x041, 0x049, 0x053, 0x05b, 0x078, 0x079, 0x07b,
  0x0c0, 0x0c1, 0x0c9, 0x1b8, 0x1d6, 0x1dc, 0x1f8, 0x1f9, 0x1fb, 0x1fc, 0x201, 0x240, 0x241, 0x249,
  0x253, 0x2a5, 0x2b4, 0x2c0, 0x2c1, 0x2c9, 0x2d0, 0x3c0, 0x3c4, 0x3cc, 0x3d4,
]);
const immediateRegisterOps = new Set([0x04, 0x0c, 0x14, 0x1c, 0x44, 0x4c, 0x5c, 0x74, 0x75, 0x7c, 0x7e]);
const directBranches = new Set([0x060, 0x062, 0x064, 0x066]);
const isBranchHint = word => (word >>> 21) === 0x1ac || (word >>> 25) === 0x8 || (word >>> 25) === 0x9;

// Conservative work before the first possible handoff, including the branch.
export function spuWgslEntryPrefixLength(inputWords) {
  const firstBranch = inputWords.findIndex((word) => {
    const op9 = word >>> 23;
    const op11 = word >>> 21;
    return directBranches.has(op9) || op9 === 0x040 || op9 === 0x042
      || op11 === 0x128 || op11 === 0x129 || op11 === 0x1a8 || op11 === 0x1a9;
  });
  return firstBranch < 0 ? inputWords.length : firstBranch + 1;
}

function supportsGpuInstruction(word) {
  const op9 = word >>> 23;
  const op11 = word >>> 21;
  const op4 = word >>> 28;
  // Scaled xfloat encodings still need differential coverage against the
  // approximate Wasm multiply. Admit only the unscaled conversion here.
  if ((word >>> 22) === 0x1d9) return ((word >>> 14) & 0xff) === 173;
  return op4 === 0x8 || op4 === 0xb || op4 === 0xc || (word >>> 25) === 0x21 || isBranchHint(word)
    || immediateRegisterOps.has(word >>> 24) || registerOps.has(op11)
    || (op9 >= 0x081 && op9 <= 0x083) || op9 === 0x0c1
    || directBranches.has(op9) || op9 === 0x040 || op9 === 0x042 || op9 === 0x061 || op9 === 0x067
    || op9 === 0x041 || op9 === 0x047
    || (!(word & (3 << 18)) && (op11 === 0x128 || op11 === 0x129 || op11 === 0x1a8 || op11 === 0x1a9));
}

export function spuWgslWritesCode(localWrites, blocks) {
  const writes = localWrites instanceof Set ? localWrites : new Set(localWrites);
  return writes.size !== 0 && blocks.some(({ entryPc, inputWords }) =>
    inputWords.some((_, index) => writes.has((entryPc + index * 4) & 0x3fff0)));
}

/** Lift instructions from a 256 KiB local-store image into a WGSL compute entry point. */
export function compileSpuBlockToWgsl(entryPc, lsWords, maxInstructions = 128, { splitConditionalBranches = false } = {}) {
  const startPc = entryPc & 0x3fffc;
  const lines = [];
  const inputWords = [];
  const localReads = new Set();
  const localWrites = new Set();
  const entryLocalReads = new Map();
  const entryLocalWrites = new Map();
  const knownRegisters = new Map();
  const addressExpressions = new Map();
  const writtenRegisters = new Set();
  let entryRegistersKnown = true;
  const addressExpression = register => {
    if (knownRegisters.has(register)) return { registers: [], scales: [], offset: knownRegisters.get(register) };
    if (addressExpressions.has(register)) return addressExpressions.get(register);
    if (entryRegistersKnown && !writtenRegisters.has(register)) return { registers: [register], scales: [1], offset: 0 };
    return undefined;
  };
  const stagedLocalOps = new Set();
  let pc = startPc;
  let instructionsLowered = 0;
  let requiresHost = false;

  for (let step = 0; step < maxInstructions; step++, pc = (pc + 4) & 0x3fffc) {
    const op = lsWords[pc >>> 2] >>> 0;
    inputWords.push(op);
    if ((op >>> 21) === 0x000 || (op >>> 21) === 0x140) {
      // stop / stopd
      lines.push(`  ctx.pc = ${u32Hex(pc)}; ctx.status = 1u; return;`);
      requiresHost = true;
      break;
    }
    const progressLine = lines.length;
    lines.push(`  ctx.pc = ${u32Hex((pc + 4) & 0x3fffc)}; ctx.cycles += 1u;`);

    const op4 = op >>> 28;
    const op7 = op >>> 25;
    const op8 = op >>> 24;
    const op9 = op >>> 23;
    const op10 = op >>> 22;
    const op11 = op >>> 21;

    const rt = op & 0x7f;
    const ra = (op >>> 7) & 0x7f;
    const rb = (op >>> 14) & 0x7f;
    const rt4 = (op >>> 21) & 0x7f;
    const rc4 = rt;

    const i7 = signExtend((op >>> 14) & 0x7f, 7);
    const i10 = signExtend((op >>> 14) & 0x3ff, 10);
    const i16 = signExtend((op >>> 7) & 0xffff, 16);
    const u16 = (op >>> 7) & 0xffff;
    const u18 = (op >>> 7) & 0x3ffff;

    // Stage addresses that can be resolved from constants or the entry registers.
    let staticLocalAddress;
    let writtenRegister = rt;
    const localLoad = op11 === 0x1c4 || op8 === 0x34;
    const localStore = op11 === 0x144 || op8 === 0x24;
    let nextAddressExpression;
    if (localLoad || localStore) {
      const indexed = op11 === 0x1c4 || op11 === 0x144;
      if (knownRegisters.has(ra) && (!indexed || knownRegisters.has(rb))) {
        const offset = indexed ? knownRegisters.get(rb) : i10 << 4;
        staticLocalAddress = (knownRegisters.get(ra) + offset) & 0x3fff0;
        stagedLocalOps.add(step);
        (localLoad ? localReads : localWrites).add(staticLocalAddress);
      } else if (entryRegistersKnown) {
        let offset = indexed ? 0 : i10 << 4;
        const operands = (indexed ? [ra, rb] : [ra]).map(addressExpression);
        if (operands.every(Boolean)) {
          const registers = operands.flatMap(operand => operand.registers);
          const scales = operands.flatMap(operand => operand.scales);
          for (const operand of operands) offset += operand.offset;
          const access = { registers, offset: offset & 0x3ffff };
          if (scales.some(scale => scale !== 1)) access.scales = scales;
          (localLoad ? entryLocalReads : entryLocalWrites).set(JSON.stringify(access), access);
          stagedLocalOps.add(step);
        }
      }
      if (localLoad) knownRegisters.delete(rt);
      else writtenRegister = -1;
    } else if (op7 === 0x21) {
      knownRegisters.set(rt, u18);
    } else if (op9 === 0x083) {
      knownRegisters.set(rt, (u16 << 16) | u16);
    } else if (op9 === 0x082) {
      knownRegisters.set(rt, u16 << 16);
    } else if (op9 === 0x081) {
      knownRegisters.set(rt, i16);
    } else if (op9 === 0x0c1 && knownRegisters.has(rt)) {
      knownRegisters.set(rt, knownRegisters.get(rt) | u16);
    } else if (op8 === 0x1c && knownRegisters.has(ra)) {
      knownRegisters.set(rt, knownRegisters.get(ra) + i10);
    } else if (op8 === 0x1c || op11 === 0x07b) {
      const operand = addressExpression(ra);
      if (operand) {
        const shift = op11 === 0x07b ? i7 & 63 : 0;
        const scale = shift < 32 ? 2 ** shift : 0;
        const offset = (Math.imul(operand.offset, scale) + (op8 === 0x1c ? i10 : 0)) | 0;
        if (scale === 0 || operand.registers.length === 0) {
          knownRegisters.set(rt, offset);
        } else {
          nextAddressExpression = { registers: operand.registers, scales: operand.scales.map(value => Math.imul(value, scale)), offset };
          knownRegisters.delete(rt);
        }
      } else {
        knownRegisters.delete(rt);
      }
    } else if (op4 === 0x8 || op4 >= 0xb) {
      knownRegisters.delete(rt4);
      writtenRegister = rt4;
    } else if (op11 === 0x001 || op11 === 0x201 || op9 === 0x041 || op9 === 0x047
      || op9 === 0x040 || op9 === 0x042 || op9 === 0x060 || op9 === 0x064
      || op11 === 0x128 || op11 === 0x129 || op11 === 0x1a8 || isBranchHint(op)) {
      // These instructions preserve registers on the fallthrough path.
      writtenRegister = -1;
    } else if (registerOps.has(op11) || immediateRegisterOps.has(op8)
      || op9 === 0x061 || op9 === 0x067 || op9 === 0x0c1
      || op9 === 0x062 || op9 === 0x066 || op11 === 0x1a9) {
      knownRegisters.delete(rt);
    } else {
      knownRegisters.clear();
      addressExpressions.clear();
      entryRegistersKnown = false;
    }
    if (writtenRegister >= 0) {
      writtenRegisters.add(writtenRegister);
      if (nextAddressExpression) addressExpressions.set(writtenRegister, nextAddressExpression);
      else addressExpressions.delete(writtenRegister);
    }

    if (isBranchHint(op)) {
      instructionsLowered++;
      continue;
    }

    // RRR-format (4-bit opcode)
    if (op4 === 0x8) {
      // selb rt4, ra, rb, rc4
      lines.push(`  ctx.gpr[${rt4}u] = spu_selb(ctx.gpr[${ra}u], ctx.gpr[${rb}u], ctx.gpr[${rc4}u]);`);
      instructionsLowered++;
      continue;
    }
    if (op4 === 0xb) {
      // shufb rt4, ra, rb, rc4
      lines.push(`  ctx.gpr[${rt4}u] = spu_shufb(ctx.gpr[${ra}u], ctx.gpr[${rb}u], ctx.gpr[${rc4}u]);`);
      instructionsLowered++;
      continue;
    }
    if (op4 === 0xc) {
      // mpya rt4, ra, rb, rc4
      lines.push(`  ctx.gpr[${rt4}u] = spu_mpya(ctx.gpr[${ra}u], ctx.gpr[${rb}u], ctx.gpr[${rc4}u]);`);
      instructionsLowered++;
      continue;
    }
    if (op4 === 0xd) {
      // fnms rt4, ra, rb, rc4
      lines.push(`  ctx.gpr[${rt4}u] = spu_fnms(ctx.gpr[${ra}u], ctx.gpr[${rb}u], ctx.gpr[${rc4}u]);`);
      instructionsLowered++;
      continue;
    }
    if (op4 === 0xe) {
      // fma rt4, ra, rb, rc4
      lines.push(`  ctx.gpr[${rt4}u] = spu_fma(ctx.gpr[${ra}u], ctx.gpr[${rb}u], ctx.gpr[${rc4}u]);`);
      instructionsLowered++;
      continue;
    }
    if (op4 === 0xf) {
      // fms rt4, ra, rb, rc4
      lines.push(`  ctx.gpr[${rt4}u] = spu_fms(ctx.gpr[${ra}u], ctx.gpr[${rb}u], ctx.gpr[${rc4}u]);`);
      instructionsLowered++;
      continue;
    }

    // RI18-format: ila
    if (op7 === 0x21) {
      lines.push(`  ctx.gpr[${rt}u] = spu_splat_u32(${u32Hex(u18)});`);
      instructionsLowered++;
      continue;
    }

    // RI16-format: ilh, ilhu, il, iohl, fsmbi, lqa, lqr, stqa, stqr, br, brasl, brsl, brnz, brz
    if (op9 === 0x083) {
      // ilh
      const val = ((u16 << 16) | u16) >>> 0;
      lines.push(`  ctx.gpr[${rt}u] = spu_splat_u32(${u32Hex(val)});`);
      instructionsLowered++;
      continue;
    }
    if (op9 === 0x082) {
      // ilhu
      const val = (u16 << 16) >>> 0;
      lines.push(`  ctx.gpr[${rt}u] = spu_splat_u32(${u32Hex(val)});`);
      instructionsLowered++;
      continue;
    }
    if (op9 === 0x081) {
      // il
      lines.push(`  ctx.gpr[${rt}u] = spu_splat_u32(${u32Hex(i16 >>> 0)});`);
      instructionsLowered++;
      continue;
    }
    if (op9 === 0x0c1) {
      // iohl
      lines.push(`  ctx.gpr[${rt}u] = ctx.gpr[${rt}u] | spu_splat_u32(${u32Hex(u16)});`);
      instructionsLowered++;
      continue;
    }
    if (op9 === 0x065) {
      // FSMBI maps immediate bit 15 to the first byte of the preferred word.
      const lanes = Array.from({ length: 4 }, (_, lane) => {
        let word = 0;
        for (let byte = 0; byte < 4; byte++) {
          word = (word << 8) | (((u16 >>> (15 - lane * 4 - byte)) & 1) * 255);
        }
        return u32Hex(word >>> 0);
      });
      lines.push(`  ctx.gpr[${rt}u] = vec4<u32>(${lanes.join(", ")});`);
      instructionsLowered++;
      continue;
    }
    if (op9 === 0x061) {
      // lqa
      const lsa = (u16 << 2) & 0x3fff0;
      localReads.add(lsa);
      lines.push(`  ctx.gpr[${rt}u] = spu_lqd(${u32Hex(lsa)});`);
      instructionsLowered++;
      continue;
    }
    if (op9 === 0x067) {
      // lqr
      const lsa = (pc + (i16 << 2)) & 0x3fff0;
      localReads.add(lsa);
      lines.push(`  ctx.gpr[${rt}u] = spu_lqd(${u32Hex(lsa)});`);
      instructionsLowered++;
      continue;
    }
    if (op9 === 0x041) {
      // stqa
      const lsa = (u16 << 2) & 0x3fff0;
      localWrites.add(lsa);
      lines.push(`  spu_stqd(${u32Hex(lsa)}, ctx.gpr[${rt}u]);`);
      instructionsLowered++;
      continue;
    }
    if (op9 === 0x047) {
      // stqr
      const lsa = (pc + (i16 << 2)) & 0x3fff0;
      localWrites.add(lsa);
      lines.push(`  spu_stqd(${u32Hex(lsa)}, ctx.gpr[${rt}u]);`);
      instructionsLowered++;
      continue;
    }
    if (op9 === 0x064 || op9 === 0x060 || op9 === 0x066 || op9 === 0x062) {
      // br / bra / brsl / brasl
      const branchTarget = (op9 === 0x060 || op9 === 0x062)
        ? ((i16 << 2) & 0x3fffc)
        : ((pc + (i16 << 2)) & 0x3fffc);
      if (op9 === 0x066 || op9 === 0x062) {
        lines.push(`  ctx.gpr[${rt}u] = vec4<u32>(${u32Hex((pc + 4) & 0x3fffc)}, 0u, 0u, 0u);`);
      }
      lines.push(`  ctx.pc = ${u32Hex(branchTarget)}; return;`);
      instructionsLowered++;
      break;
    }
    if (op9 === 0x042 || op9 === 0x040) {
      // brnz / brz
      const branchTarget = (pc + (i16 << 2)) & 0x3fffc;
      const cond = op9 === 0x042 ? `ctx.gpr[${rt}u].x != 0u` : `ctx.gpr[${rt}u].x == 0u`;
      lines.push(`  if (${cond}) { ctx.pc = ${u32Hex(branchTarget)}; return; }`);
      instructionsLowered++;
      if (splitConditionalBranches) break;
      continue;
    }

    // RI10-format: lqd, stqd, ai, sf, andi, ori, xori, mpyi, mpyui, ceqi, cgti, clgti
    if (op8 === 0x74 || op8 === 0x75) {
      const immediate = `spu_splat_u32(${u32Hex(i10 & 0xffff)})`;
      const args = `ctx.gpr[${ra}u], ${immediate}`;
      const product = op8 === 0x74 ? `spu_mpya(${args}, vec4<u32>(0u))` : `spu_mpyu(${args})`;
      lines.push(`  ctx.gpr[${rt}u] = ${product};`);
      instructionsLowered++;
      continue;
    }
    if (op8 === 0x7f) {
      // The host still handles a taken halt. A false condition stays on GPU.
      lines.push(`  if (ctx.gpr[${ra}u].x == ${u32Hex(i10 >>> 0)}) { ctx.pc = ${u32Hex(pc)}; ctx.status = 2u; return; }`);
      instructionsLowered++;
      continue;
    }
    if (op8 === 0x34) {
      // lqd rt, i10(ra)
      const disp = (i10 << 4) >>> 0;
      const address = staticLocalAddress === undefined ? `ctx.gpr[${ra}u].x + ${u32Hex(disp)}` : u32Hex(staticLocalAddress);
      lines.push(`  ctx.gpr[${rt}u] = spu_lqd(${address});`);
      instructionsLowered++;
      continue;
    }
    if (op8 === 0x24) {
      // stqd rt, i10(ra)
      const disp = (i10 << 4) >>> 0;
      const address = staticLocalAddress === undefined ? `ctx.gpr[${ra}u].x + ${u32Hex(disp)}` : u32Hex(staticLocalAddress);
      lines.push(`  spu_stqd(${address}, ctx.gpr[${rt}u]);`);
      instructionsLowered++;
      continue;
    }
    if (op8 === 0x1c) {
      // ai rt, ra, i10
      lines.push(`  ctx.gpr[${rt}u] = spu_add_u32(ctx.gpr[${ra}u], spu_splat_u32(${u32Hex(i10 >>> 0)}));`);
      instructionsLowered++;
      continue;
    }
    if (op8 === 0x0c) {
      // sfi rt, ra, i10
      lines.push(`  ctx.gpr[${rt}u] = spu_sub_u32(ctx.gpr[${ra}u], spu_splat_u32(${u32Hex(i10 >>> 0)}));`);
      instructionsLowered++;
      continue;
    }
    if (op8 === 0x14) {
      // andi rt, ra, i10
      lines.push(`  ctx.gpr[${rt}u] = ctx.gpr[${ra}u] & spu_splat_u32(${u32Hex(i10 >>> 0)});`);
      instructionsLowered++;
      continue;
    }
    if (op8 === 0x04) {
      // ori rt, ra, i10
      lines.push(`  ctx.gpr[${rt}u] = ctx.gpr[${ra}u] | spu_splat_u32(${u32Hex(i10 >>> 0)});`);
      instructionsLowered++;
      continue;
    }
    if (op8 === 0x44) {
      // xori rt, ra, i10
      lines.push(`  ctx.gpr[${rt}u] = ctx.gpr[${ra}u] ^ spu_splat_u32(${u32Hex(i10 >>> 0)});`);
      instructionsLowered++;
      continue;
    }
    if (op8 === 0x7c) {
      // ceqi
      lines.push(`  ctx.gpr[${rt}u] = spu_ceq(ctx.gpr[${ra}u], spu_splat_u32(${u32Hex(i10 >>> 0)}));`);
      instructionsLowered++;
      continue;
    }
    if (op8 === 0x7e) {
      // ceqbi uses the low eight bits of the encoded immediate.
      lines.push(`  ctx.gpr[${rt}u] = spu_ceqbi(ctx.gpr[${ra}u], ${u32Hex(i10 & 0xff)});`);
      instructionsLowered++;
      continue;
    }
    if (op8 === 0x4c) {
      // cgti
      lines.push(`  ctx.gpr[${rt}u] = spu_cgt(ctx.gpr[${ra}u], spu_splat_u32(${u32Hex(i10 >>> 0)}));`);
      instructionsLowered++;
      continue;
    }
    if (op8 === 0x5c) {
      // clgti
      lines.push(`  ctx.gpr[${rt}u] = spu_clgt(ctx.gpr[${ra}u], spu_splat_u32(${u32Hex(i10 >>> 0)}));`);
      instructionsLowered++;
      continue;
    }

    // RI8-format: cflts, cfltu, csflt, cuflt
    if (op10 === 0x1d8) {
      const scale = (op >>> 14) & 0xff;
      lines.push(`  ctx.gpr[${rt}u] = spu_cflts(ctx.gpr[${ra}u], ${u32Hex(scale)});`);
      instructionsLowered++;
      continue;
    }
    if (op10 === 0x1d9) {
      const scale = (op >>> 14) & 0xff;
      lines.push(`  ctx.gpr[${rt}u] = spu_cfltu(ctx.gpr[${ra}u], ${u32Hex(scale)});`);
      instructionsLowered++;
      continue;
    }
    if (op10 === 0x1da) {
      const scale = (op >>> 14) & 0xff;
      lines.push(`  ctx.gpr[${rt}u] = spu_csflt(ctx.gpr[${ra}u], ${u32Hex(scale)});`);
      instructionsLowered++;
      continue;
    }
    if (op10 === 0x1db) {
      const scale = (op >>> 14) & 0xff;
      lines.push(`  ctx.gpr[${rt}u] = spu_cuflt(ctx.gpr[${ra}u], ${u32Hex(scale)});`);
      instructionsLowered++;
      continue;
    }

    // RR / RI7-format (11-bit opcode)
    switch (op11) {
      case 0x0c0: // a
        lines.push(`  ctx.gpr[${rt}u] = spu_add_u32(ctx.gpr[${ra}u], ctx.gpr[${rb}u]);`);
        instructionsLowered++;
        break;
      case 0x040: // sf
        lines.push(`  ctx.gpr[${rt}u] = spu_sub_u32(ctx.gpr[${ra}u], ctx.gpr[${rb}u]);`);
        instructionsLowered++;
        break;
      case 0x0c1: // and
        lines.push(`  ctx.gpr[${rt}u] = ctx.gpr[${ra}u] & ctx.gpr[${rb}u];`);
        instructionsLowered++;
        break;
      case 0x2c1: // andc
        lines.push(`  ctx.gpr[${rt}u] = spu_andc(ctx.gpr[${ra}u], ctx.gpr[${rb}u]);`);
        instructionsLowered++;
        break;
      case 0x041: // or
        lines.push(`  ctx.gpr[${rt}u] = ctx.gpr[${ra}u] | ctx.gpr[${rb}u];`);
        instructionsLowered++;
        break;
      case 0x2c9: // orc
        lines.push(`  ctx.gpr[${rt}u] = spu_orc(ctx.gpr[${ra}u], ctx.gpr[${rb}u]);`);
        instructionsLowered++;
        break;
      case 0x241: // xor
        lines.push(`  ctx.gpr[${rt}u] = ctx.gpr[${ra}u] ^ ctx.gpr[${rb}u];`);
        instructionsLowered++;
        break;
      case 0x0c9: // nand
        lines.push(`  ctx.gpr[${rt}u] = spu_nand(ctx.gpr[${ra}u], ctx.gpr[${rb}u]);`);
        instructionsLowered++;
        break;
      case 0x049: // nor
        lines.push(`  ctx.gpr[${rt}u] = spu_nor(ctx.gpr[${ra}u], ctx.gpr[${rb}u]);`);
        instructionsLowered++;
        break;
      case 0x249: // eqv
        lines.push(`  ctx.gpr[${rt}u] = spu_eqv(ctx.gpr[${ra}u], ctx.gpr[${rb}u]);`);
        instructionsLowered++;
        break;
      case 0x2a5: // clz
        lines.push(`  ctx.gpr[${rt}u] = spu_clz(ctx.gpr[${ra}u]);`);
        instructionsLowered++;
        break;
      case 0x2b4: // cntb
        lines.push(`  ctx.gpr[${rt}u] = spu_cntb(ctx.gpr[${ra}u]);`);
        instructionsLowered++;
        break;
      case 0x1b4: // fsm
        lines.push(`  ctx.gpr[${rt}u] = spu_fsm(ctx.gpr[${ra}u].x);`);
        instructionsLowered++;
        break;
      case 0x3c0: // ceq
        lines.push(`  ctx.gpr[${rt}u] = spu_ceq(ctx.gpr[${ra}u], ctx.gpr[${rb}u]);`);
        instructionsLowered++;
        break;
      case 0x240: // cgt
        lines.push(`  ctx.gpr[${rt}u] = spu_cgt(ctx.gpr[${ra}u], ctx.gpr[${rb}u]);`);
        instructionsLowered++;
        break;
      case 0x2c0: // clgt
        lines.push(`  ctx.gpr[${rt}u] = spu_clgt(ctx.gpr[${ra}u], ctx.gpr[${rb}u]);`);
        instructionsLowered++;
        break;
      case 0x053: // absdb
        lines.push(`  ctx.gpr[${rt}u] = spu_absdb(ctx.gpr[${ra}u], ctx.gpr[${rb}u]);`);
        instructionsLowered++;
        break;
      case 0x253: // sumb
        lines.push(`  ctx.gpr[${rt}u] = spu_sumb(ctx.gpr[${ra}u], ctx.gpr[${rb}u]);`);
        instructionsLowered++;
        break;
      case 0x2d0: // clgtb
        lines.push(`  ctx.gpr[${rt}u] = spu_clgtb(ctx.gpr[${ra}u], ctx.gpr[${rb}u]);`);
        instructionsLowered++;
        break;
      case 0x2c4: // fa
        lines.push(`  ctx.gpr[${rt}u] = spu_fa(ctx.gpr[${ra}u], ctx.gpr[${rb}u]);`);
        instructionsLowered++;
        break;
      case 0x2c5: // fs
        lines.push(`  ctx.gpr[${rt}u] = spu_fs(ctx.gpr[${ra}u], ctx.gpr[${rb}u]);`);
        instructionsLowered++;
        break;
      case 0x2c6: // fm
        lines.push(`  ctx.gpr[${rt}u] = spu_fm(ctx.gpr[${ra}u], ctx.gpr[${rb}u]);`);
        instructionsLowered++;
        break;
      case 0x1b8: // frest
        lines.push(`  ctx.gpr[${rt}u] = spu_frest(ctx.gpr[${ra}u]);`);
        instructionsLowered++;
        break;
      case 0x3d4: // fi
        lines.push(`  ctx.gpr[${rt}u] = spu_fi(ctx.gpr[${ra}u], ctx.gpr[${rb}u]);`);
        instructionsLowered++;
        break;
      case 0x1f8: // rotqbii
      case 0x1f9: // rotqmbii
      case 0x1fb: // shlqbii
      {
        const source = `ctx.gpr[${ra}u]`;
        const right = op11 === 0x1f9;
        const shift = (right ? -i7 : i7) & 7;
        let result = source;
        if (shift !== 0) {
          const carry = right ? `vec4u(0u, ${source}.xyz)`
            : op11 === 0x1fb ? `vec4u(${source}.yzw, 0u)` : `${source}.yzwx`;
          result = `(${source} ${right ? ">>" : "<<"} vec4u(${shift}u)) | (${carry} ${right ? "<<" : ">>"} vec4u(${32 - shift}u))`;
        }
        lines.push(`  ctx.gpr[${rt}u] = ${result};`);
        instructionsLowered++;
        break;
      }
      case 0x1b9: // frsqest
        lines.push(`  ctx.gpr[${rt}u] = spu_frsqest(ctx.gpr[${ra}u]);`);
        instructionsLowered++;
        break;
      case 0x2c2: // fcgt
        lines.push(`  ctx.gpr[${rt}u] = spu_fcgt(ctx.gpr[${ra}u], ctx.gpr[${rb}u]);`);
        instructionsLowered++;
        break;
      case 0x2ca: // fcmgt
        lines.push(`  ctx.gpr[${rt}u] = spu_fcmgt(ctx.gpr[${ra}u], ctx.gpr[${rb}u]);`);
        instructionsLowered++;
        break;
      case 0x3c2: // fceq
        lines.push(`  ctx.gpr[${rt}u] = spu_fceq(ctx.gpr[${ra}u], ctx.gpr[${rb}u]);`);
        instructionsLowered++;
        break;
      case 0x3cc: // mpyu
        lines.push(`  ctx.gpr[${rt}u] = spu_mpyu(ctx.gpr[${ra}u], ctx.gpr[${rb}u]);`);
        instructionsLowered++;
        break;
      case 0x3c4: // mpy
        lines.push(`  ctx.gpr[${rt}u] = bitcast<vec4u>((bitcast<vec4i>(ctx.gpr[${ra}u] << vec4u(16u)) >> vec4u(16u)) * (bitcast<vec4i>(ctx.gpr[${rb}u] << vec4u(16u)) >> vec4u(16u)));`);
        instructionsLowered++;
        break;
      case 0x3c5: // mpyh
        lines.push(`  ctx.gpr[${rt}u] = ((ctx.gpr[${ra}u] >> vec4u(16u)) * (ctx.gpr[${rb}u] & vec4u(65535u))) << vec4u(16u);`);
        instructionsLowered++;
        break;
      case 0x3ce: // mpyhhu
        lines.push(`  ctx.gpr[${rt}u] = (ctx.gpr[${ra}u] >> vec4u(16u)) * (ctx.gpr[${rb}u] >> vec4u(16u));`);
        instructionsLowered++;
        break;
      case 0x1dc: // rotqby
        lines.push(`  ctx.gpr[${rt}u] = spu_rotqby(ctx.gpr[${ra}u], ctx.gpr[${rb}u].x);`);
        instructionsLowered++;
        break;
      case 0x1fc: // rotqbyi
        lines.push(`  ctx.gpr[${rt}u] = spu_rotqby(ctx.gpr[${ra}u], ${u32Hex(i7 & 15)});`);
        instructionsLowered++;
        break;
      case 0x1df: // shlqby
        lines.push(`  ctx.gpr[${rt}u] = spu_shlqby(ctx.gpr[${ra}u], ctx.gpr[${rb}u].x);`);
        instructionsLowered++;
        break;
      case 0x1ff: // shlqbyi
        lines.push(`  ctx.gpr[${rt}u] = spu_shlqby(ctx.gpr[${ra}u], ${u32Hex(i7 & 31)});`);
        instructionsLowered++;
        break;
      case 0x1dd: // rotqmby
        lines.push(`  ctx.gpr[${rt}u] = spu_rotqmby(ctx.gpr[${ra}u], i32(ctx.gpr[${rb}u].x));`);
        instructionsLowered++;
        break;
      case 0x1fd: // rotqmbyi
        lines.push(`  ctx.gpr[${rt}u] = spu_rotqmby(ctx.gpr[${ra}u], ${i7}i);`);
        instructionsLowered++;
        break;
      case 0x1f4: // cbd
        lines.push(`  ctx.gpr[${rt}u] = spu_cbd(ctx.gpr[${ra}u].x + ${u32Hex(i7 >>> 0)});`);
        instructionsLowered++;
        break;
      case 0x1f5: // chd
        lines.push(`  ctx.gpr[${rt}u] = spu_chd(ctx.gpr[${ra}u].x + ${u32Hex(i7 >>> 0)});`);
        instructionsLowered++;
        break;
      case 0x1f6: // cwd
        lines.push(`  ctx.gpr[${rt}u] = spu_cwd(ctx.gpr[${ra}u].x + ${u32Hex(i7 >>> 0)});`);
        instructionsLowered++;
        break;
      case 0x1d6: // cwx
        if (ra === 1) {
          lines.push(`  if ((ctx.gpr[1u].x & 15u) != 0u) { ctx.pc = ${u32Hex(pc)}; ctx.status = 2u; return; }`);
        }
        lines.push(`  ctx.gpr[${rt}u] = spu_cwd(ctx.gpr[${ra}u].x + ctx.gpr[${rb}u].x);`);
        instructionsLowered++;
        break;
      case 0x1f7: // cdd
        lines.push(`  ctx.gpr[${rt}u] = spu_cdd(ctx.gpr[${ra}u].x + ${u32Hex(i7 >>> 0)});`);
        instructionsLowered++;
        break;
      case 0x1c4: // lqx
        lines.push(`  ctx.gpr[${rt}u] = spu_lqd(${staticLocalAddress === undefined
          ? `ctx.gpr[${ra}u].x + ctx.gpr[${rb}u].x` : u32Hex(staticLocalAddress)});`);
        instructionsLowered++;
        break;
      case 0x144: // stqx
        lines.push(`  spu_stqd(${staticLocalAddress === undefined
          ? `ctx.gpr[${ra}u].x + ctx.gpr[${rb}u].x` : u32Hex(staticLocalAddress)}, ctx.gpr[${rt}u]);`);
        instructionsLowered++;
        break;
      case 0x0c2: // cg
      {
        const left = `ctx.gpr[${ra}u]`;
        const right = `ctx.gpr[${rb}u]`;
        lines.push(`  ctx.gpr[${rt}u] = select(vec4u(0u), vec4u(1u), (${left} + ${right}) < ${left});`);
        instructionsLowered++;
        break;
      }
      case 0x340: // addx
        lines.push(`  ctx.gpr[${rt}u] = ctx.gpr[${ra}u] + ctx.gpr[${rb}u] + (ctx.gpr[${rt}u] & vec4u(1u));`);
        instructionsLowered++;
        break;
      case 0x05b: // shl
      {
        const shift = `(ctx.gpr[${rb}u] & vec4u(63u))`;
        lines.push(`  ctx.gpr[${rt}u] = select(vec4u(0u), ctx.gpr[${ra}u] << (${shift} & vec4u(31u)), ${shift} < vec4u(32u));`);
        instructionsLowered++;
        break;
      }
      case 0x07b: // shli
      {
        const shift = i7 & 63;
        const result = shift < 32 ? `ctx.gpr[${ra}u] << vec4<u32>(${u32Hex(shift)})` : "vec4<u32>(0u)";
        lines.push(`  ctx.gpr[${rt}u] = ${result};`);
        instructionsLowered++;
        break;
      }
      case 0x079: // rotmi
      {
        const shift = (-i7) & 63;
        const result = shift < 32 ? `ctx.gpr[${ra}u] >> vec4<u32>(${u32Hex(shift)})` : "vec4<u32>(0u)";
        lines.push(`  ctx.gpr[${rt}u] = ${result};`);
        instructionsLowered++;
        break;
      }
      case 0x078: // roti
      {
        const s = i7 & 31;
        lines.push(`  ctx.gpr[${rt}u] = (ctx.gpr[${ra}u] << vec4<u32>(${u32Hex(s)})) | (ctx.gpr[${ra}u] >> vec4<u32>(${u32Hex((32 - s) & 31)}));`);
        instructionsLowered++;
        break;
      }
      case 0x1a8: // bi (branch indirect)
      case 0x1a9: // bisl (branch indirect and set link)
      case 0x128: // biz
      case 0x129: // binz
      {
        if (op & (3 << 18)) {
          lines.length = progressLine;
          lines.push(`  ctx.pc = ${u32Hex(pc)}; ctx.status = 2u; return;`);
          requiresHost = true;
          step = maxInstructions;
          break;
        }
        if (op11 === 0x128 || op11 === 0x129) {
          const condition = op11 === 0x128 ? "==" : "!=";
          lines.push(`  if (ctx.gpr[${rt}u].x ${condition} 0u) { ctx.pc = ctx.gpr[${ra}u].x & 0x3fffcu; return; }`);
        } else {
          lines.push(`  ctx.pc = ctx.gpr[${ra}u].x & 0x3fffcu;`);
          if (op11 === 0x1a9) lines.push(`  ctx.gpr[${rt}u] = vec4<u32>(${u32Hex((pc + 4) & 0x3fffc)}, 0u, 0u, 0u);`);
          lines.push("  return;");
          step = maxInstructions;
        }
        instructionsLowered++;
        break;
      }
      default:
        // Channel / special instruction (rdch, wrch, nop, lnop): return to host channel handler
        if (op11 === 0x001 || op11 === 0x201) {
          // nop / lnop
          instructionsLowered++;
          break;
        }
        lines.length = progressLine;
        lines.push(`  ctx.pc = ${u32Hex(pc)}; ctx.status = 2u; return;`);
        requiresHost = true;
        step = maxInstructions;
        break;
    }
  }

  const entryFnName = `spu_block_${startPc.toString(16)}`;
  const body = lines.join("\n");
  const wgsl = `${SPU_SHADER_LIBRARY_WGSL}

@compute @workgroup_size(1)
fn ${entryFnName}() {
  ctx.pc = ${u32Hex(startPc)};
  ctx.status = 0u;
  ctx.hle_calls = 0u;
  ctx.cycles = 0u;
${body}
}
`;

  const lastWord = inputWords.at(-1);
  const endedAtBranch = directBranches.has(lastWord >>> 23) || (lastWord >>> 21) === 0x1a8 || (lastWord >>> 21) === 0x1a9;
  const gpuUnsupportedInstructions = inputWords.flatMap((word, index) =>
    stagedLocalOps.has(index) || supportsGpuInstruction(word) ? [] : [{ pc: (startPc + index * 4) & 0x3fffc, word }]);
  const supportsGpuDispatch = !requiresHost && endedAtBranch
    && !spuWgslWritesCode(localWrites, [{ entryPc: startPc, inputWords }])
    && gpuUnsupportedInstructions.length === 0;
  return {
    entryPc: startPc,
    entryFnName,
    wgsl,
    body,
    inputWords,
    gpuUnsupportedInstructions,
    instructionsLowered,
    requiresHost,
    registerKernel: supportsGpuDispatch && localReads.size === 0 && localWrites.size === 0
      && entryLocalReads.size === 0 && entryLocalWrites.size === 0,
    supportsGpuDispatch,
    initializesCounters: true,
    localReads: [...localReads],
    localWrites: [...localWrites],
    entryLocalReads: [...entryLocalReads.values()],
    entryLocalWrites: [...entryLocalWrites.values()],
    writtenRegisters: [...writtenRegisters],
    hleLibraryCalls: 0,
  };
}

const regionBlockLimit = 12;
const regionExecutionLimit = 32;

export function spuWgslDirectTargets({ entryPc, inputWords }) {
  const targets = new Set();
  for (const [i, word] of inputWords.entries()) {
    const opcode = word >>> 23;
    if (!directBranches.has(opcode) && opcode !== 0x040 && opcode !== 0x042) continue;
    const pc = entryPc + i * 4;
    const base = opcode === 0x060 || opcode === 0x062 ? 0 : pc;
    targets.add((base + (signExtend((word >>> 7) & 0xffff, 16) << 2)) & 0x3fffc);
    if (opcode === 0x062 || opcode === 0x066) targets.add((pc + 4) & 0x3fffc);
  }
  return targets;
}

// GPU-owned local store lets an offline leaf kernel issue indexed reads and
// writes without the host dispatcher staging every individual address.
function liftSpuLeafBlocks(entryPc, lsWords) {
  const pending = new Set([entryPc]);
  const helpers = new Map();
  const cases = [];
  const blocks = [];
  for (const pc of pending) {
    if (helpers.size === 256) throw new RangeError("SPU leaf exceeds 256 compiled blocks");
    const block = compileSpuBlockToWgsl(pc, lsWords, 128, { splitConditionalBranches: true });
    const last = block.inputWords.at(-1);
    const lastPc = pc + (block.inputWords.length - 1) * 4;
    if (block.requiresHost) throw new Error(`SPU leaf requires a host operation at 0x${lastPc.toString(16)}`);
    const body = block.body.replace(/^  ctx\.pc = 0x[0-9a-f]+u; ctx\.cycles \+= 1u;\n/gm, "");
    helpers.set(pc, `fn ${block.entryFnName}() {
  ctx.pc = ${u32Hex((lastPc + 4) & 0x3fffc)};
  ctx.cycles += ${block.inputWords.length}u;
${body}
}`);
    const targets = spuWgslDirectTargets(block);
    const returns = (last >>> 21) === 0x1a8 && ((last >>> 7) & 127) === 0;
    const successors = new Set(targets);
    if (!returns && !directBranches.has(last >>> 23)) successors.add((lastPc + 4) & 0x3fffc);
    blocks.push({ pc, fn: block.entryFnName, selfLoop: targets.has(pc), successors, returns,
      body, fallthrough: (lastPc + 4) & 0x3fffc });
    cases.push(`      case ${u32Hex(pc)}: { ${block.entryFnName}(); }`);
    if (returns) continue;
    if ([0x1a8, 0x1a9, 0x128, 0x129].includes(last >>> 21)) {
      throw new Error(`SPU leaf has an unsupported indirect branch at 0x${lastPc.toString(16)}`);
    }
    for (const target of targets) pending.add(target);
    if (!directBranches.has(last >>> 23)) pending.add((lastPc + 4) & 0x3fffc);
  }
  return { helperSource: [...helpers.values()].join("\n"), helpers, cases: cases.join("\n"), blockCount: helpers.size, blocks };
}

export function analyzeSpuLeafRegisterFlow(blocks) {
  const flow = new Map(blocks.map(block => {
    const definitions = new Set();
    const writes = new Set();
    const liveIn = new Set();
    for (const line of block.body.split("\n")) {
      const assignment = /^(\s*)ctx\.gpr\[(\d+)u\] = /.exec(line);
      const argumentsText = assignment ? line.slice(assignment[0].length) : line;
      for (const [, register] of argumentsText.matchAll(/ctx\.gpr\[(\d+)u\]/g)) {
        if (!definitions.has(+register)) liveIn.add(+register);
      }
      if (assignment) {
        writes.add(+assignment[2]);
        if (assignment[1] === "  ") definitions.add(+assignment[2]);
      }
    }
    // r3 is the SPU ABI integer return value.
    if (block.returns && !definitions.has(3)) liveIn.add(3);
    return [block.pc, { definitions, writes, liveIn, liveOut: new Set() }];
  }));
  let changed;
  do {
    changed = false;
    for (const block of blocks) {
      const { definitions, liveIn, liveOut } = flow.get(block.pc);
      for (const target of block.successors) {
        for (const register of flow.get(target).liveIn) {
          liveOut.add(register);
          if (liveIn.has(register) || definitions.has(register)) continue;
          liveIn.add(register);
          changed = true;
        }
      }
    }
  } while (changed);
  return flow;
}

function lowerMlaaPairRecordLoop(block, liveOut) {
  const versions = new Map();
  const nodes = [];
  let record;
  let repeats;
  const value = expression => {
    const inputs = new Set();
    const text = expression.replace(/ctx\.gpr\[(\d+)u\]/g, (reference, register) => {
      const node = versions.get(+register);
      if (!node) return reference;
      inputs.add(node);
      return node.name;
    });
    return { text, inputs };
  };
  for (const line of block.body.trimEnd().split("\n")) {
    if (repeats) return undefined;
    const setRegister = /^  ctx\.gpr\[(\d+)u\] = (.*);$/.exec(line);
    if (setRegister) {
      const node = { ...value(setRegister[2]), name: `v${nodes.length}` };
      versions.set(+setRegister[1], node);
      nodes.push(node);
      continue;
    }
    const store = /^  spu_stqd\((.*), (ctx\.gpr\[\d+u\])\);$/.exec(line);
    if (store && !record && !versions.has(3) && /^ctx\.gpr\[3u\]\.x(?: \+ 0x0+u)?$/.test(store[1])) {
      record = value(store[2]);
      continue;
    }
    const branch = /^  if \((.*)\) \{ ctx\.pc = (0x[\da-f]+)u; return; \}$/.exec(line);
    if (!branch || Number(branch[2]) !== block.pc) return undefined;
    repeats = value(branch[1]);
  }
  const cursor = versions.get(3);
  if (!record || !repeats || !cursor) return undefined;

  // Local-store loads read the immutable input buffer. Within this loop the
  // one detached record store has no reader until the kernel publishes its count.
  const closure = roots => {
    const dependencies = new Set(roots);
    for (const node of dependencies) for (const input of node.inputs) dependencies.add(input);
    return dependencies;
  };
  const updates = [...versions].filter(([register]) => register === 3 || liveOut.has(register));
  const always = closure([cursor, ...repeats.inputs, ...updates.map(([, node]) => node)]);
  const forRecord = closure(record.inputs);
  const trial = nodes.filter(node => forRecord.has(node) && !always.has(node));
  const emit = (instructions, indent) => instructions.map(node => `${indent}let ${node.name} = ${node.text};`).join("\n");

  return { trialAssignments: trial.length,
    source: `fn ${block.fn}() {
${emit(nodes.filter(node => always.has(node)), "  ")}
  let repeatBlock = ${repeats.text};
  let address = ctx.gpr[3u].x;
  let aligned = address & 0x3fff0u;
  let invalid = aligned < pairStart || (aligned - pairStart) / 16u >= pairCapacity;
  if (invalid || !repeatBlock || ctx.gpr[0u].x == ${u32Hex(block.pc)} || ${cursor.name}.x != address) {
${emit(trial, "    ")}
    spu_stqd(address, ${record.text});
  }
${updates.map(([register, node]) => `  ctx.gpr[${register}u] = ${node.name};`).join("\n")}
  ctx.pc = select(${u32Hex(block.fallthrough)}, ${u32Hex(block.pc)}, repeatBlock);
}` };
}

export function compileSpuLeafToWgsl(entryPc, lsWords, {
  blockBudget = 4096, batched = false, skipCompleted = false, registerInputs, registerOutputs,
} = {}) {
  const { helperSource, cases, blockCount } = liftSpuLeafBlocks(entryPc, lsWords);
  const entryFnName = `spu_leaf_${entryPc.toString(16)}${batched ? "_batch" : ""}`;
  const dispatchArgument = batched ? "@builtin(workgroup_id) id: vec3u" : "";
  const registerPattern = /\bctx\.gpr\[(\d+)u\]/g;
  const registers = batched ? [...new Set([...helperSource.matchAll(registerPattern)].map(match => Number(match[1])))] : [];
  const prepareDispatch = batched ? `
  if (id.x >= arrayLength(&states)) { return; }
  invocation = id.x;` : "";
  const loadRegisters = registers.filter(register => !registerInputs || registerInputs.includes(register))
    .map(register => `  leaf_r${register} = states[invocation].gpr[${register}u];`).join("\n");
  const saveRegisters = registers.filter(register => !registerOutputs || registerOutputs.includes(register))
    .map(register => `  states[invocation].gpr[${register}u] = leaf_r${register};`).join("\n");
  const exit = batched ? "break;" : "return;";
  const returnRegister = batched ? "states[invocation].gpr[0].x" : "ctx.gpr[0].x";
  let wgsl = `${SPU_SHADER_LIBRARY_WGSL}
${registers.map(register => `var<private> leaf_r${register}: vec4u;`).join("\n")}
${helperSource}
@compute @workgroup_size(1)
fn ${entryFnName}(${dispatchArgument}) {${prepareDispatch}
  let returnPc = ${returnRegister} & 0x3fffcu;${skipCompleted ? "\n  if (ctx.status != 0u || (returnPc != 0u && ctx.pc == returnPc)) { return; }" : ""}
${loadRegisters}
  ctx.pc = ${u32Hex(entryPc)};
  ctx.status = 0u;
  ctx.hle_calls = 0u;
  ctx.cycles = 0u;
  for (var block = 0u; block < ${u32Hex(blockBudget)}; block++) {
    switch ctx.pc {
${cases}
      default: { ctx.status = 2u; }
    }
    if (ctx.status != 0u || ctx.pc == returnPc) { ${exit} }
  }
  if (ctx.pc != returnPc && ctx.status == 0u) { ctx.status = 2u; }
${saveRegisters}
}
`;
  if (batched) {
    wgsl = wgsl.replace(SPU_CONTEXT_BINDING_WGSL,
      "@group(0) @binding(0) var<storage, read_write> states: array<SpuContext>;\nvar<private> invocation: u32;")
      .replace(registerPattern, "leaf_r$1")
      .replace(/\bctx\./g, "states[invocation].");
  }
  return { entryFnName, wgsl, blockCount, batched };
}

export const MLAA_PAIR_JOB_WGSL = /* wgsl */ `
struct PairJob {
  distanceRows: vec4u,
  addresses: vec4u,
  output: vec4u,
}
`;

// Pair candidates carry a byte offset in the upper half and a run distance in
// the lower half of the orientation-selected word. Walk the distance row until it
// reaches that distance, then start at the next candidate's byte offset.
const MLAA_PAIR_SCAN_WGSL = /* wgsl */ `
fn advanceMlaaPairScan(distanceOffset: u32, candidateOffset: u32, row: u32, list: u32, word: u32) -> vec2u {
  let run = spu_lqd(row + distanceOffset)[(distanceOffset >> 2u) & 3u] & 0xffffu;
  let candidate = spu_lqd(list + candidateOffset)[word];
  if (run != (candidate & 0xffffu)) {
    return vec2u(distanceOffset + 4u, candidateOffset);
  }
  let nextCandidate = candidateOffset + 16u;
  return vec2u(spu_lqd(list + nextCandidate)[word] >> 16u, nextCandidate);
}

// Each candidate can search independently from its encoded byte offset.
// A zero result means the distance was absent within the iteration budget.
fn findMlaaPairRun(row: u32, start: u32, distance: u32, budget: u32) -> u32 {
  let lanes = vec4u(0u, 1u, 2u, 3u);
  for (var step = 0u; step < budget;) {
    let offset = start + step * 4u;
    let first = (offset >> 2u) & 3u;
    let count = min(4u - first, budget - step);
    let runs = spu_lqd(row + offset) & vec4u(0xffffu);
    let hits = (runs == vec4u(distance)) & (lanes >= vec4u(first)) & (lanes < vec4u(first + count));
    let mask = u32(hits.x) | (u32(hits.y) << 1u) | (u32(hits.z) << 2u) | (u32(hits.w) << 3u);
    if (mask != 0u) { return step + firstTrailingBit(mask) - first + 1u; }
    step += count;
  }
  return 0u;
}

`;

// Each MLAA pairing call reads the strip's distances and candidate list and
// writes only its own packed pair records. Detach that output so the four
// calls can run concurrently on a read-only strip local store.
export function compileMlaaParallelPairingToWgsl(lsWords, {
  workgroupSize = 32, collapseSelfLoops = true, diagnostics = false, traceScan = false, deferTrialRecords = false,
} = {}) {
  if (!Number.isInteger(workgroupSize) || workgroupSize < 1 || workgroupSize > 256) {
    throw new RangeError("MLAA pairing workgroup size must be an integer from 1 to 256");
  }
  if (traceScan && (diagnostics || !collapseSelfLoops)) throw new Error("Scan tracing requires collapsed loops without job diagnostics");
  const entryPc = 0x8610;
  const { helpers, blocks, blockCount } = liftSpuLeafBlocks(entryPc, lsWords);
  const deferred = [];
  if (deferTrialRecords) {
    const flow = analyzeSpuLeafRegisterFlow(blocks);
    for (const block of blocks.filter(block => block.selfLoop)) {
      const lowered = lowerMlaaPairRecordLoop(block, flow.get(block.pc).liveOut);
      if (!lowered) continue;
      helpers.set(block.pc, lowered.source);
      deferred.push({ pc: block.pc, trialAssignments: lowered.trialAssignments });
    }
  }
  const helperSource = [...helpers.values()].join("\n");
  const dispatchUniform = deferred.length > 0 && !traceScan && !diagnostics;
  const record = (status, blocks = "0u", count = "0u", pairs = "0u") =>
    diagnostics ? `recordPairJob(index, ${status}u, ${blocks}, ${count}, ${pairs}); ` : "";
  const cases = blocks.map(({ pc, fn, selfLoop }) => {
    if (!collapseSelfLoops || !selfLoop) return `      case ${u32Hex(pc)}: { ${fn}(); }`;
    // Keep the original block budget while staying in the static loop body.
    const trace = traceScan && (pc === 0x8a70 || pc === 0x8ea8);
    return `      case ${u32Hex(pc)}: {
        ${trace ? `let traceBase = index * 7u;
        let entry = vec3u(pair_r13.x, pair_r52.x, pair_r56.x);
        scanTrace[traceBase] = vec4u(entry, ${u32Hex(pc)});
        scanTrace[traceBase + 1u] = pair_r33;
        scanTrace[traceBase + 2u] = pair_r37;
        scanTrace[traceBase + 3u] = pair_r39;
        scanTrace[traceBase + 4u] = pair_r40;
        let candidateWord = select(0u, 2u, job.output.x != 0u);
        let shuffleOffset = candidateWord * 0x0404u;
        let scalarAbi = all(pair_r33 == vec4u(0x80800001u + shuffleOffset)) && all(pair_r37 == vec4u(0xfffffff0u)) &&
          all(pair_r39 == vec4u(0x80800203u)) && all(pair_r40 == vec4u(0x80800203u + shuffleOffset)) &&
          ((pair_r4.x | pair_r7.x) & 15u) == 0u;
        var scalarMismatches = 0u;
        var scanSteps = 0u;
        var scanMatches = 0u;` : ""}
        loop {
          ${trace ? `let previousCandidate = pair_r52.x;
          let previousDistance = pair_r13.x;
          let scalar = advanceMlaaPairScan(pair_r13.x, pair_r52.x, pair_r4.x, pair_r7.x, candidateWord);
          let aligned = (pair_r13.x & 3u) == 0u && (pair_r52.x & 15u) == 0u;` : ""}
          ${fn}();
          ${trace ? `scanSteps += 1u;
          if (pair_r52.x != previousCandidate) {
            let capacity = arrayLength(&matchPositions) / arrayLength(&jobs);
            if (scanMatches < capacity) { matchPositions[index * capacity + scanMatches] = previousDistance; }
            scanMatches += 1u;
          }
          scalarMismatches += u32(!aligned || any(scalar != vec2u(pair_r13.x, pair_r52.x)));` : ""}
          if (pairStatus != 0u || pairPc != ${u32Hex(pc)} || pairPc == job.addresses.w) { break; }
          block += 1u;
          if (block >= 4096u) { ${record(16, "block", "candidateCount")}return; }
        }
        ${trace ? `scanTrace[traceBase + 5u] = vec4u(pair_r13.x, pair_r52.x, scanSteps, scanMatches);
        scanTrace[traceBase + 6u] = vec4u(u32(scalarAbi), scalarMismatches, 0u, 0u);` : ""}
      }`;
  }).join("\n");
  const registerPattern = /\bctx\.gpr\[(\d+)u\]/g;
  const registers = [...new Set([...helperSource.matchAll(registerPattern)].map(match => Number(match[1])))];
  const library = SPU_SHADER_LIBRARY_WGSL.replace(SPU_CONTEXT_BINDING_WGSL, "")
    .replace(/fn spu_lqd\([\s\S]*?\n}\n/, "")
    .replace(/fn spu_stqd\([\s\S]*?\n}\n/, "")
    .replace(/\/\/ High-Level Emulated \(HLE\) SPU Shader Library Kernels[\s\S]*$/, "");
  const body = helperSource.replace(registerPattern, "pair_r$1")
    .replace(/ctx\.pc\b/g, "pairPc").replace(/ctx\.status\b/g, "pairStatus")
    .replace(/[ \t]*ctx\.cycles \+= \d+u;/g, "");
  const entryFnName = "mlaa_pair_jobs";
  const wgsl = `${library}
${MLAA_PAIR_JOB_WGSL}
@group(0) @binding(0) var<storage, read> states: array<SpuContext>;
@group(0) @binding(1) var<storage, read> jobs: array<PairJob>;
@group(0) @binding(2) var<storage, read_write> pairs: array<vec4u>;
@group(0) @binding(3) var<storage, read_write> strips: array<vec4u>;
@group(0) @binding(4) var<storage, read> jobOrder: array<u32>;
${traceScan ? "@group(0) @binding(5) var<storage, read_write> scanTrace: array<vec4u>;" : ""}
${traceScan ? "@group(0) @binding(6) var<storage, read_write> candidateSearches: array<vec2u>;" : ""}
${traceScan ? "@group(0) @binding(7) var<storage, read_write> matchPositions: array<u32>;" : ""}
${diagnostics ? `
@group(0) @binding(5) var<storage, read_write> pairJobDiagnostics: array<vec4u>;
fn recordPairJob(index: u32, status: u32, blocks: u32, candidates: u32, pairs: u32) {
  let earlier = pairJobDiagnostics[index];
  pairJobDiagnostics[index] = vec4u(earlier.x | status, max(earlier.y, blocks),
    max(earlier.z, candidates), max(earlier.w, pairs));
}
` : ""}
${dispatchUniform ? "@group(0) @binding(5) var<uniform> dispatch: vec4u;" : `override orderedDispatch: bool = false;
override jobOffset: u32 = 0u;
override jobStride: u32 = 1u;
override jobCount: u32 = 0xffffffffu;`}
var<private> stripIndex: u32;
var<private> pairPc: u32;
var<private> pairStatus: u32;
var<private> pairStart: u32;
var<private> pairBase: u32;
var<private> pairCapacity: u32;
${registers.map(register => `var<private> pair_r${register}: vec4u;`).join("\n")}

fn spu_lqd(address: u32) -> vec4u {
  return states[stripIndex].ls[(address & 0x3fff0u) >> 4u];
}

${traceScan ? MLAA_PAIR_SCAN_WGSL : ""}
${traceScan ? `@compute @workgroup_size(32)
fn mlaa_find_pair_runs(@builtin(global_invocation_id) id: vec3u) {
  if (id.y >= arrayLength(&jobs)) { return; }
  let stride = arrayLength(&candidateSearches) / arrayLength(&jobs);
  let start = scanTrace[id.y * 7u];
  let budget = start.z;
  if (id.x >= min(budget, stride)) { return; }
  let job = jobs[id.y];
  stripIndex = id.y / (arrayLength(&jobs) / arrayLength(&states));
  let word = select(0u, 2u, job.output.x != 0u);
  let descriptor = (job.addresses.x + start.y) + id.x * 16u;
  let candidate = spu_lqd(descriptor)[word];
  let offset = select(candidate >> 16u, start.x, id.x == 0u);
  let steps = findMlaaPairRun(job.distanceRows.y, offset, candidate & 0xffffu, budget);
  candidateSearches[id.y * stride + id.x] = vec2u(offset, steps);
}` : ""}
fn spu_stqd(address: u32, value: vec4u) {
  let aligned = address & 0x3fff0u;
  let slot = (aligned - pairStart) / 16u;
  if (aligned < pairStart || slot >= pairCapacity) {
    pairStatus = 2u;
    return;
  }
  pairs[pairBase + slot] = value;
}

${body}
@compute @workgroup_size(${workgroupSize})
fn ${entryFnName}(@builtin(global_invocation_id) id: vec3u) {
  ${dispatchUniform ? `let jobOffset = dispatch.x;
  let jobStride = dispatch.y;
  let jobCount = dispatch.z;
  let orderedDispatch = dispatch.w != 0u;` : ""}
  if (id.x >= jobCount || id.x >= arrayLength(&jobs)) { return; }
  var index = jobOffset + id.x * jobStride;
  if (orderedDispatch) { index = jobOrder[id.x]; }
  if (index >= arrayLength(&jobs)) { return; }
  let job = jobs[index];
  stripIndex = index / (arrayLength(&jobs) / arrayLength(&states));
  strips[index] = vec4u(job.output.y, 0u, job.output.zw);
  if (states[stripIndex].status != 0u) { ${record(1)}return; }
  let countQword = spu_lqd(job.addresses.z);
  let lane = (job.addresses.z >> 2u) & 3u;
  pair_r10 = vec4u(countQword[lane], countQword[(lane + 1u) & 3u], countQword[(lane + 2u) & 3u], countQword[(lane + 3u) & 3u]);
  let candidateCount = pair_r10.x & 0xffffffu;
  if (candidateCount == 0u) { ${record(2)}return; }

  pairStart = job.addresses.y;
  pairCapacity = arrayLength(&pairs) / arrayLength(&jobs);
  pairBase = index * pairCapacity;
  pair_r0 = vec4u(job.addresses.w, 0u, 0u, 0u);
  pair_r3 = vec4u(job.distanceRows.x, 0u, 0u, 0u);
  pair_r4 = vec4u(job.distanceRows.y, 0u, 0u, 0u);
  pair_r5 = vec4u(job.distanceRows.z, 0u, 0u, 0u);
  pair_r6 = vec4u(job.distanceRows.w, 0u, 0u, 0u);
  pair_r7 = vec4u(job.addresses.x, 0u, 0u, 0u);
  pair_r8 = vec4u(pairStart, 0u, 0u, 0u);
  pair_r9 = vec4u(job.output.x);
  // The guest's terminal edge check uses the strip width in bytes.
  pair_r11 = vec4u(job.output.y * 4u, 0u, 0u, 0u);
  pairPc = ${u32Hex(entryPc)};
  for (var block = 0u; block < 4096u; block++) {
    switch pairPc {
${cases}
      default: { ${record(4, "block", "candidateCount")}return; }
    }
    if (pairStatus != 0u) { ${record(8, "block + 1u", "candidateCount")}return; }
    if (pairPc == job.addresses.w) {
      let count = (pair_r3.x - pairStart) / 16u;
      if (pair_r3.x >= pairStart && count <= pairCapacity) {
        strips[index] = vec4u(job.output.y, count, job.output.zw);
        ${record(32, "block + 1u", "candidateCount", "count")}
      }
      ${diagnostics ? `else { ${record(64, "block + 1u", "candidateCount")}}` : ""}
      return;
    }
  }
  ${record(16, "4096u", "candidateCount")}
}
`;
  return { entryFnName, wgsl, blockCount, workgroupSize, crossStripPairing: true, wrapRightPairing: true,
    preparedPairNeighbors: true, sparseJobs: true, orderedJobs: true, ...(diagnostics && { diagnostics }),
    ...(deferTrialRecords && { deferred }), ...(dispatchUniform && { dispatchUniform }) };
}

// Count the shortest possible execution of this bounded region. A conditional
// branch can take either edge, and an indirect branch can leave the region.
function minimumRegionCycles(blocks, entryPc) {
  let previous = new Map();
  for (let iteration = 0; iteration < regionExecutionLimit; iteration++) {
    const costs = new Map();
    for (const [pc, { inputWords }] of blocks) {
      let cost = 0;
      for (let i = inputWords.length - 1; i >= 0; i--) {
        const word = inputWords[i];
        const op9 = word >>> 23;
        const op11 = word >>> 21;
        const conditional = op9 === 0x040 || op9 === 0x042;
        if (conditional || directBranches.has(op9)) {
          const base = op9 === 0x060 || op9 === 0x062 ? 0 : pc + i * 4;
          const target = (base + (signExtend((word >>> 7) & 0xffff, 16) << 2)) & 0x3fffc;
          const taken = previous.get(target) ?? 0;
          cost = 1 + (conditional ? Math.min(taken, cost) : taken);
        } else if (op11 === 0x128 || op11 === 0x129 || op11 === 0x1a8 || op11 === 0x1a9) {
          cost = 1;
        } else {
          cost++;
        }
      }
      costs.set(pc, cost);
    }
    previous = costs;
  }
  return previous.get(entryPc);
}

/** Fuse verified successors into one shader invocation. */
export function compileSpuRegionToWgsl(root, liftEntry) {
  if (!root.supportsGpuDispatch) return root;
  const blocks = new Map([[root.entryPc, root]]);
  const entryLocalReads = new Map();
  const entryLocalWrites = new Map();
  const addressRegisters = new Set();
  const writtenRegisters = new Set();
  const reads = block => block.entryLocalReads ?? [];
  const writes = block => block.entryLocalWrites ?? [];
  const blockAddressRegisters = block => [...reads(block), ...writes(block)].flatMap(access => access.registers);
  const admit = block => {
    for (const access of reads(block)) entryLocalReads.set(JSON.stringify(access), access);
    for (const access of writes(block)) entryLocalWrites.set(JSON.stringify(access), access);
    for (const register of blockAddressRegisters(block)) addressRegisters.add(register);
    for (const register of block.writtenRegisters) writtenRegisters.add(register);
  };
  admit(root);
  // Address operands staged from the root register file must retain those
  // values along every path, including trips around a fused loop.
  if ([...addressRegisters].some(register => writtenRegisters.has(register))) return root;
  let hasInternalEdge = false;
  for (const block of blocks.values()) {
    for (const target of spuWgslDirectTargets(block)) {
      if (blocks.has(target)) {
        hasInternalEdge = true;
      } else if (blocks.size < regionBlockLimit) {
        const successor = liftEntry(target);
        if (successor?.supportsGpuDispatch
          && !successor.writtenRegisters.some(register => addressRegisters.has(register))
          && !blockAddressRegisters(successor).some(register => writtenRegisters.has(register) || successor.writtenRegisters.includes(register))) {
          blocks.set(target, successor);
          admit(successor);
          hasInternalEdge = true;
        }
      }
    }
  }
  if (!hasInternalEdge) return root;

  const helpers = [];
  const cases = [];
  const continuations = [];
  const localReads = new Set();
  const localWrites = new Set();
  let longestBlock = 0;
  for (const block of blocks.values()) {
    const { entryPc, inputWords, entryFnName, body } = block;
    helpers.push(`fn ${entryFnName}() {\n${body}\n}`);
    cases.push(`      case ${u32Hex(entryPc)}: { ${entryFnName}(); }`);
    longestBlock = Math.max(longestBlock, inputWords.length);
    for (const address of block.localReads) localReads.add(address);
    for (const address of block.localWrites) localWrites.add(address);
    if (block !== root) continuations.push({ entryPc, inputWords });
  }
  if (spuWgslWritesCode(localWrites, [...blocks.values()])) return root;
  const entryFnName = `spu_region_${root.entryPc.toString(16)}`;
  const wgsl = `${SPU_SHADER_LIBRARY_WGSL}
${helpers.join("\n")}
@compute @workgroup_size(1)
fn ${entryFnName}() {
  ctx.pc = ${u32Hex(root.entryPc)};
  ctx.status = 0u;
  ctx.hle_calls = 0u;
  ctx.cycles = 0u;
  for (var block = 0u; block < ${regionExecutionLimit}u; block++) {
    switch ctx.pc {
${cases.join("\n")}
      default: { return; }
    }
    if (ctx.status != 0u) { return; }
  }
}
`;
  return { ...root, entryFnName, wgsl, continuations, registerKernel: localReads.size === 0 && localWrites.size === 0
      && entryLocalReads.size === 0 && entryLocalWrites.size === 0,
    localReads: [...localReads], localWrites: [...localWrites],
    entryLocalReads: [...entryLocalReads.values()], entryLocalWrites: [...entryLocalWrites.values()],
    minCycles: minimumRegionCycles(blocks, root.entryPc), maxCycles: longestBlock * regionExecutionLimit };
}

export function packSpuWgslRegisters(kernel, { compactCounters = true } = {}) {
  if (!kernel.supportsGpuDispatch) return kernel;
  // The offline emitter names every register operand with a literal index.
  // An unrecognized access keeps the original full register file ABI.
  const operand = /\bctx\.gpr\b(?:\[(\d+)u\])?/g;
  const slots = new Map();
  for (const [, operandIndex] of kernel.wgsl.matchAll(operand)) {
    const index = Number(operandIndex);
    if (!Number.isInteger(index) || index < 0 || index >= 128) return kernel;
    if (!slots.has(index)) slots.set(index, slots.size);
  }
  let wgsl = kernel.wgsl.replace(operand, (_, index) => `ctx.gpr[${slots.get(Number(index))}u]`);
  const registers = [...slots.keys()];
  const fullRegistersAndLocalStore = "gpr: array<vec4<u32>, 128>,\n  ls: array<vec4<u32>, 16384>,";
  if (compactCounters && kernel.registerKernel && registers.length > 0 && registers.length < 128 && wgsl.includes(fullRegistersAndLocalStore)) {
    // Keep the readback span contiguous for kernels without local-store traffic.
    wgsl = wgsl.replace(fullRegistersAndLocalStore,
      `gpr: array<vec4<u32>, ${registers.length}>,`)
      .replace("cycles: u32,", "cycles: u32,\n  ls: array<vec4<u32>, 16384>,");
    return { ...kernel, wgsl, registers, packedCounters: true };
  }
  return { ...kernel, wgsl, registers };
}

/**
 * Manages AOT compilation of SPU blocks into WebGPU Compute Shaders (WGSL)
 * and GPUComputePipelines.
 */
export class SpuWgslCompiler {
  constructor() {
    this.shaders = new Map();
    this.devicePromise = null;
    this.stats = {
      shadersGenerated: 0,
      pipelinesCompiled: 0,
      instructionsLowered: 0,
      hleLibraryCallsEmitted: 0,
      validationErrors: 0,
    };
  }

  async ensureDevice() {
    if (this.devicePromise) return this.devicePromise;
    if (typeof globalThis.navigator !== 'undefined' && globalThis.navigator?.gpu?.requestAdapter) {
      this.devicePromise = (async () => {
        try {
          const adapter = await globalThis.navigator.gpu.requestAdapter();
          if (!adapter) return null;
          return await adapter.requestDevice();
        } catch {
          return null;
        }
      })();
      return this.devicePromise;
    }
    return null;
  }

  compileBlock(entryPc, lsWords) {
    const startPc = entryPc & 0x3fffc;
    const firstWord = lsWords[startPc >>> 2] >>> 0;
    const key = `${startPc}:${firstWord}`;
    const variants = this.shaders.get(key) ?? [];
    const existing = variants.find(({ inputWords }) => inputWords.every((word, i) =>
      word === (lsWords[((startPc >>> 2) + i) & 0xffff] >>> 0)));
    if (existing) return existing;

    const compiled = compileSpuBlockToWgsl(startPc, lsWords);
    variants.push(compiled);
    this.shaders.set(key, variants);
    this.stats.shadersGenerated++;
    this.stats.instructionsLowered += compiled.instructionsLowered;
    this.stats.hleLibraryCallsEmitted += compiled.hleLibraryCalls;

    // Asynchronously compile into a GPUComputePipeline when WebGPU is available in this context
    this.ensureDevice().then(async (device) => {
      if (!device) return;
      try {
        const shaderModule = device.createShaderModule({
          label: compiled.entryFnName,
          code: compiled.wgsl,
        });
        if ( typeof shaderModule.getCompilationInfo === 'function') {
          const info = await shaderModule.getCompilationInfo();
          for (const msg of info.messages || []) {
            if (msg.type === 'error') {
              this.stats.validationErrors++;
            }
          }
        }
        const pipeline = await device.createComputePipelineAsync({
          label: compiled.entryFnName,
          layout: 'auto',
          compute: {
            module: shaderModule,
            entryPoint: compiled.entryFnName,
          },
        });
        compiled.pipeline = pipeline;
        this.stats.pipelinesCompiled++;
      } catch {
        this.stats.validationErrors++;
      }
    });

    return compiled;
  }

  getStats() {
    return { ...this.stats };
  }
}
