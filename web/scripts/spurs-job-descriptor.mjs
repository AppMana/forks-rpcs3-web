// Host-side parser for SPURS job descriptors (the stream the guest
// jobmanager kernel consumes at LS 0x4200-0x4900). This is the first
// piece of the inline-execution walker: before the host can execute a
// submitted job chain itself, it must parse the same descriptor bytes
// the kernel would DMA, and it must refuse generations that are not
// descriptors at all.
//
// Descriptor facts established from captures (see web/RUNBOOK.md,
// "SPURS descriptor race and the inline-execution direction"):
// - Kernels grab one job descriptor per DMA GET; LBP2 uses
//   sizeJobDescriptor = 240 bytes.
// - The kernel copies the first 192 bytes of its own LS work struct,
//   sums a u16 size array at struct+0xAE (9 entries), then issues
//   chunked DMA fetches (routine at kernel LS 0x4850, caller at
//   0x4510) per segment EA. Verified against the fault-LS
//   disassembly: copy loop at 0x4228-0x423c (192 bytes to sp+0x20),
//   size-array pointer at 0x4240 (sp+0xCE = struct+0xAE), u16 sum
//   loop at 0x4258-0x4274 (9 entries, ends at struct+0xC0).
//   Caution: +0xAE is relative to the kernel's LS struct, not to
//   the guest descriptor. Timeline spans (descriptor grabs at SPU
//   pc 0x8bd8, transfer base = descriptor EA, watched slot at
//   base+0x98) show EA-like words from base+0x98, and reading a
//   size array at guest base+0xAE yields implausible sums. The
//   guest-side size location is not yet established, so the sizes
//   parsed here follow the kernel-struct layout and must not be
//   trusted for guest buffers until that mapping is pinned.
// - Descriptor slots cycle between a descriptor generation (leading
//   segment EA list, then small counters) and a job-data generation
//   (float payload written by a job output PUT). Interpreting the
//   job-data generation as a descriptor is the observed fault: the
//   kernel fetches EA 0 or float bits (0x3f800000) as an address.
//
// Fields beyond the segment list and the +0xAE size array are not
// yet verified; the segment fetch order and the size-unit scaling
// (the kernel shifts the summed size left by 3 before allocating LS
// space at 0x4350) still need the fetch-loop port, so parsed sizes
// are reported in the descriptor's own units, unscaled.

export const JOB_DESCRIPTOR_SIZE = 240;
export const DESCRIPTOR_HEADER_SIZE = 192;
export const SIZE_ARRAY_OFFSET = 0xae;
export const SIZE_ARRAY_ENTRIES = 9;
// SPU local store is 256 KiB; a job binary plus its segments cannot
// exceed it. Sums above this cannot be a real descriptor.
export const MAX_JOB_TOTAL_SIZE = 0x40000;

function u32be(bytes, offset) {
  return ((bytes[offset] << 24) | (bytes[offset + 1] << 16) |
    (bytes[offset + 2] << 8) | bytes[offset + 3]) >>> 0;
}

function u16be(bytes, offset) {
  return (bytes[offset] << 8) | bytes[offset + 1];
}

// A plausible guest effective address for a job segment: inside the
// main-memory ranges games actually use, 16-byte aligned (DMA
// requirement), and never a small integer or float bit pattern.
// The float band is excluded explicitly: the observed job-data
// generation is a float payload (1.0f = 0x3f800000 and neighbours),
// and those bit patterns are exactly what the kernel faulted on when
// it interpreted one as an EA.
export function isPlausibleSegmentEa(word) {
  if (word < 0x00010000 || word >= 0x40000000 || (word & 0xf) !== 0) return false;
  if (word >= 0x3d000000 && word < 0x41000000) return false;
  return true;
}

// Classify one grabbed descriptor-sized buffer. Returns:
// - "descriptor": leading words form a segment EA list and the size
//   array sums to a plausible job size.
// - "job-data": the buffer is a job output payload (floats / small
//   values), not a descriptor. Callers must never interpret it.
// - "empty": all zero (unpublished slot).
// - "unknown": neither shape; treat like "job-data" (refuse).
export function classifyDescriptorGeneration(bytes) {
  if (bytes.length < JOB_DESCRIPTOR_SIZE) return "unknown";
  let allZero = true;
  for (let i = 0; i < JOB_DESCRIPTOR_SIZE; i++) {
    if (bytes[i] !== 0) { allZero = false; break; }
  }
  if (allZero) return "empty";

  const first = u32be(bytes, 0);
  if (!isPlausibleSegmentEa(first)) return "job-data";

  // Count the leading run of plausible segment EAs. A descriptor
  // generation starts with at least two; job payloads that happen to
  // start with one pointer-like float do not form a run.
  let segments = 0;
  while (segments < 16 && isPlausibleSegmentEa(u32be(bytes, segments * 4))) {
    segments++;
  }
  if (segments < 2) return "job-data";

  let total = 0;
  for (let i = 0; i < SIZE_ARRAY_ENTRIES; i++) {
    total += u16be(bytes, SIZE_ARRAY_OFFSET + i * 2);
  }
  if (total === 0 || total * SIZE_UNIT_BYTES > MAX_JOB_TOTAL_SIZE) return "unknown";
  return "descriptor";
}

// Descriptor sizes are in 8-byte units: the kernel shifts chunk
// counts left by 3 to form MFC_Size (fault LS 0x44a8), and caps one
// MFC transfer at 0x800 units = 16 KiB (limit registers at 0x4374).
export const SIZE_UNIT_BYTES = 8;
export const MAX_CHUNK_UNITS = 0x800;

// Parse a buffer already classified as "descriptor". Returns the
// segment EA list, the per-segment size array, and the summed job
// size the kernel would fetch. Throws on non-descriptor input so a
// job-data generation can never be walked by accident.
export function parseJobDescriptor(bytes) {
  const kind = classifyDescriptorGeneration(bytes);
  if (kind !== "descriptor") {
    throw new Error(`refusing to parse ${kind} generation as a job descriptor`);
  }
  const segmentEas = [];
  while (segmentEas.length < 16 &&
      isPlausibleSegmentEa(u32be(bytes, segmentEas.length * 4))) {
    segmentEas.push(u32be(bytes, segmentEas.length * 4));
  }
  const segmentSizes = [];
  let totalSize = 0;
  for (let i = 0; i < SIZE_ARRAY_ENTRIES; i++) {
    const size = u16be(bytes, SIZE_ARRAY_OFFSET + i * 2);
    segmentSizes.push(size);
    totalSize += size;
  }
  return {
    segmentEas, segmentSizes, totalSize,
    totalBytes: totalSize * SIZE_UNIT_BYTES,
    headerSize: DESCRIPTOR_HEADER_SIZE,
  };
}

// Plan the MFC GET sequence the kernel would issue for a parsed
// descriptor: segments in index order (the kernel advances its EA
// and size pointers in lockstep over the 9 entries, fault LS
// 0x4550-0x4570), each split into <=16 KiB chunks, LS offsets
// accumulating in fetch order. Zero-sized segments fetch nothing.
// Note: the kernel reads segment EAs from an offset inside its own
// LS work struct (+0x54 at 0x443c) whose relationship to the guest
// descriptor's leading EA run is not yet established; this plan
// follows the guest layout the captures show.
export function planSegmentFetches(parsed, lsBase = 0) {
  const fetches = [];
  let lsOffset = lsBase;
  parsed.segmentEas.forEach((ea, i) => {
    let remaining = (parsed.segmentSizes[i] ?? 0) * SIZE_UNIT_BYTES;
    let segmentEa = ea;
    while (remaining > 0) {
      const sizeBytes = Math.min(remaining, MAX_CHUNK_UNITS * SIZE_UNIT_BYTES);
      fetches.push({ ea: segmentEa, lsOffset, sizeBytes });
      segmentEa += sizeBytes;
      lsOffset += sizeBytes;
      remaining -= sizeBytes;
    }
  });
  return fetches;
}
