export function matchesSpuCallCapture(capture, entryPc) {
  return capture?.watchedPc === entryPc && capture?.lsa === 0 && capture?.ea === 0 &&
    capture.bytes?.length === 0x80000 && capture.gprs?.length === 0x1000;
}

export function parseSpuPutTransition(value) {
  if (value === undefined) return undefined;
  const parts = value.split(":");
  const [before, after, pc] = parts.map(part => part.trim() ? Number(part) : NaN);
  if (![2, 3].includes(parts.length) || before === after ||
      ![before, after].every(word => Number.isInteger(word) && word >= 0 && word <= 0xffffffff) ||
      (pc !== undefined && (!Number.isInteger(pc) || pc < 0 || pc >= 0x40000 || pc % 4))) {
    throw new Error("SPU PUT transition requires distinct BEFORE:AFTER words and an optional aligned local-store PC");
  }
  return pc === undefined ? [before, after] : [before, after, pc];
}

export function parseSpuCallRegisterFilters(value) {
  const filters = value.split(",").map(filter => filter.split(":").map(Number));
  if (filters.length > 2 || filters.some(filter => ![2, 3].includes(filter.length) ||
    !filter.every(word => Number.isInteger(word) && word >= 0 && word <= 0xffffffff) ||
    filter[0] > 127 || filter[2] === 0)) {
    throw new Error("SPU call capture accepts up to two REGISTER:VALUE[:MASK] filters separated by a comma");
  }
  return filters;
}

export function parseSpuCallReturnFilters(value) {
  const filters = value.split(",");
  const invalid = () => new Error("SPU call return capture accepts up to two ADDRESS:WORD[:MASK][:changed] filters separated by a comma");
  if (filters.length > 2) throw invalid();
  return filters.map(filter => {
    const fields = filter.split(":");
    const changed = fields.at(-1) === "changed";
    if (changed) fields.pop();
    const words = fields.map(Number);
    const [address, word, mask = 0xffffffff] = words;
    if (![2, 3].includes(words.length) || !words.every(Number.isInteger) ||
      address < 0 || address >= 0x40000 || address % 4 || word < 0 || word > 0xffffffff || mask <= 0 || mask > 0xffffffff) {
      throw invalid();
    }
    return changed ? [address, word, mask, true] : words;
  });
}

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

export function parsePpuDescriptorPublish(value, descriptorTrace, watchedAddresses) {
  if (value === undefined) return undefined;
  const filter = value.split(":").map(field => field.trim() ? Number(field) : NaN);
  const [pc, register, offset, slot] = filter;
  if (!descriptorTrace || !watchedAddresses?.length || ![3, 4].includes(filter.length) ||
      !filter.every(Number.isInteger) || pc <= 0 || pc > 0xfffffffc || pc % 4 ||
      register < 0 || register > 31 || Math.abs(offset) >= 0x80000000 || offset % 4 ||
      (slot !== undefined && (Math.abs(slot) >= 0x80000000 || slot % 4))) {
    throw new Error("PPU descriptor publication tracing requires descriptor history or fault capture, watched addresses and an aligned PC:GPR:OFFSET[:SOURCE_STACK_OFFSET]");
  }
  return filter;
}

export function parseDescriptorWatchStartFlip(value, watchedAddresses) {
  if (value === undefined) return undefined;
  const flip = Number(value);
  if (!Number.isInteger(flip) || flip < 1 || flip > 0xffffffff || !watchedAddresses?.length) {
    throw new Error("A descriptor watch start flip requires a positive guest flip and watched SPU fault addresses");
  }
  return flip;
}
