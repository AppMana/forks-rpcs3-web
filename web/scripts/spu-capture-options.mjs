export function parseSpuCallLsFilter(value) {
  const filter = value.split(":").map(field => field.trim() ? Number(field) : NaN);
  const [register, offset, word, mask = 0xffffffff, indirectOffset = 0] = filter;
  if (![3, 4, 5].includes(filter.length) || !filter.every(Number.isInteger) ||
    register < 0 || register > 127 || Math.abs(offset) >= 0x40000 || offset % 4 || word < 0 || word > 0xffffffff ||
    mask <= 0 || mask > 0xffffffff || Math.abs(indirectOffset) >= 0x40000 || indirectOffset % 4) {
    throw new Error("SPU local-store call filter requires REGISTER:OFFSET:WORD[:MASK[:INDIRECT_OFFSET]]");
  }
  return filter;
}
