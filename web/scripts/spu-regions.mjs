import { createHash } from 'node:crypto';

// Keep regions disjoint and small so the browser optimizes them as ordinary functions.
const maxSupportedMembers = 6;

export function selectSpuRegions(profile, catalog, { maxRegions = 32, minSamples = 32, maxMembers = 3 } = {}) {
  if (!Array.isArray(profile?.edges) || !Number.isSafeInteger(maxRegions) || maxRegions < 0
    || !Number.isSafeInteger(minSamples) || minSamples < 1
    || !Number.isSafeInteger(maxMembers) || maxMembers < 3 || maxMembers > maxSupportedMembers)
    throw new Error('invalid SPU region selection policy');
  const validProgram = p => p && Number.isInteger(p.pc) && p.pc >= 0 && p.pc < 262144 && !(p.pc & 3)
    && Number.isSafeInteger(p.instructions) && p.instructions > 0 && Number.isSafeInteger(p.blocks) && p.blocks > 0;
  const usableEdge = (edge, minShare) => Number.isSafeInteger(edge.samples) && edge.samples >= minSamples
    && Number.isFinite(edge.observedSourceShare) && edge.observedSourceShare >= minShare && edge.observedSourceShare <= 1;
  const fits = programs => programs.reduce((sum, p) => sum + p.instructions, 0) <= 512
    && programs.reduce((sum, p) => sum + p.blocks, 0) <= 32;
  const successors = new Map();
  for (const edge of profile.edges) {
    if (!usableEdge(edge, 0.8)) continue;
    const outgoing = successors.get(edge.from?.symbol) ?? [];
    outgoing.push(edge);
    successors.set(edge.from?.symbol, outgoing);
  }
  const used = new Set(), regions = [];
  for (const edge of profile.edges) {
    if (regions.length >= maxRegions) break;
    const a = catalog.get(edge.from?.symbol), b = catalog.get(edge.to?.symbol);
    if (!validProgram(a) || !validProgram(b) || a.symbol === b.symbol || a.pc === b.pc || used.has(a.symbol) || used.has(b.symbol)) continue;
    if (!usableEdge(edge, 0.9) || !fits([a, b])) continue;
    const members = [a, b];
    let third;
    for (const next of successors.get(b.symbol) ?? []) {
      const c = catalog.get(next.to?.symbol);
      if (!validProgram(c) || used.has(c.symbol) || c.pc === a.pc || c.pc === b.pc || !fits([a, b, c])) continue;
      if ((successors.get(c.symbol) ?? []).some(exit => exit.to?.symbol === a.symbol)) {
        third = c;
        break;
      }
      if (!third && usableEdge(next, 0.9)) third = c;
    }
    if (third) members.push(third);
    while (members.length >= 3 && members.length < maxMembers) {
      const outgoing = successors.get(members.at(-1).symbol) ?? [];
      if (outgoing.some(exit => members.some(member => member.symbol === exit.to?.symbol))) break;
      const next = outgoing.filter(edge => usableEdge(edge, 0.9)).map(edge => catalog.get(edge.to?.symbol))
        .find(candidate => validProgram(candidate) && !used.has(candidate.symbol)
          && members.every(member => member.pc !== candidate.pc) && fits([...members, candidate]));
      if (!next) break;
      members.push(next);
    }
    members.sort((x, y) => x.symbol.localeCompare(y.symbol, 'en'));
    const id = createHash('sha256').update(members.map(x => x.symbol).join('\0')).digest('hex').slice(0, 16);
    regions.push({ id, symbol: `__spu-rx${id}`, aliases: `rpcs3_spu_region_aliases_${id}`, members, samples: edge.samples });
    for (const member of members) used.add(member.symbol);
  }
  return regions;
}

export function emitSpuRegion(region, { handoff = false } = {}) {
  const { members, id } = region;
  if (members.length < 2 || members.length > maxSupportedMembers || !/^[a-f0-9]+$/.test(id)) throw new Error('unsupported SPU region shape');
  for (const member of members) if (!/^__spu-0x[0-9a-f]+-[a-z0-9]+$/i.test(member.symbol)
    || !Number.isInteger(member.pc) || (member.pc & 3) || member.pc < 0 || member.pc >= 262144) throw new Error('invalid region member');
  const declarations = members.map((member, i) => `extern void program_${i}(void*, void*, uint64_t) __asm__("${member.symbol}");`).join('\n');
  const snapshots = members.map((member, i) => {
    const word = member.pc >>> 2;
    return `
  const uint32_t alias_${i} = aliases[${i}];
  uint32_t generation_${i} = __atomic_load_n(lists + ${word}, __ATOMIC_ACQUIRE);
  const uint32_t* preferred_${i} = spu_chain_preferred_pair(cache, ${member.pc});
  if (alias_${i} < begin || alias_${i} >= end || !generation_${i} || preferred_${i}[0] != generation_${i}
      || preferred_${i}[1] >= *(const uint32_t*)(uintptr_t)generation_${i}
      || ((const uint32_t*)(uintptr_t)generation_${i})[1 + preferred_${i}[1]] != alias_${i}) generation_${i} = 0;`;
  }).join('\n');
  const nodes = members.map((_, i) => {
    const targets = members.map((member, j) => j === i ? '' : `
    if (next_pc == ${member.pc}) {
      outside_region = 0;
      if (generation_${j} && __atomic_load_n(lists + ${member.pc >>> 2}, __ATOMIC_ACQUIRE) == generation_${j}) {
        entry_pc = next_pc;
        goto node_${j};
      }
    }`).join('');
    return `
node_${i}: {
    if (*(const volatile uint32_t*)state) { c->reason = SPU_CHAIN_STATE; goto done; }
    program_${i}(thread, ls, 0);
    if (*failure != before_failure) { c->reason = SPU_CHAIN_REJECTED; goto done; }
    ++completed;
    const uint32_t next_pc = *pc;
    if (next_pc == entry_pc) { c->reason = SPU_CHAIN_INTERPRET; goto done; }
    if (completed == budget) goto done;
    int outside_region = 1;
    ${targets}
    uint32_t continuation;
    // Require a fresh ownership check when a region member's publication changed.
    if (!(outside_region && spu_chain_cached_target_fast(lists, cache, next_pc, &continuation))
        && !spu_chain_cached_target_pairs(lists, cache, next_pc, &continuation)) {
      const uint32_t address = __atomic_load_n(lists + ((next_pc & 0x3fffc) >> 2), __ATOMIC_ACQUIRE);
      const uint32_t* list = (const uint32_t*)(uintptr_t)address;
      if (!outside_region || !list || list[0] != 1) { c->reason = SPU_CHAIN_MISS; goto done; }
      continuation = list[1];
    }
    ${handoff ? `c->target = continuation;
    c->reason = SPU_CHAIN_RESUME;` : `// Leaving a small region must not shorten the original chain's scheduling
    // slice. Continue locally through its normal runner, then restore the ABI.
    c->target = continuation;
    c->budget = budget - completed;
    rpcs3_spu_run_chain((uint32_t)(uintptr_t)thread, (uint32_t)(uintptr_t)ls, (uint64_t)(uintptr_t)c);
    fallback_completed = c->completed;
    c->budget = budget;
    c->target = initial_target;`}
    goto done;
  }`;
  }).join('\n');
  return `#include "chain.h"
${declarations}
static uint32_t aliases[${members.length}];
uint32_t ${region.aliases}(void) { return (uint32_t)(uintptr_t)aliases; }
// The context's PC, state and failure pointers refer into the SPU thread.
// Keep that alias visible when the compiled programs inline into this runner.
static __attribute__((always_inline)) inline void execute_region(void* thread, void* ls, struct spu_chain_context* c) {
  const uint32_t budget = c->budget, begin = c->table_begin, end = c->table_end, initial_target = c->target;
  uint32_t completed = 0;
  uint32_t fallback_completed = 0;
  c->completed = 0;
  c->fused_blocks = 0;
  c->reason = SPU_CHAIN_BUDGET;
  if (!budget) return;
  if (c->target < begin || c->target >= end) { c->reason = SPU_CHAIN_OTHER_MODULE; return; }
  uint32_t* pc = (void*)(uintptr_t)c->pc;
  uint64_t* failure = (void*)(uintptr_t)c->failure;
  uint32_t* state = (void*)(uintptr_t)c->state;
  uint32_t* lists = (void*)(uintptr_t)c->lists;
  const uint32_t* cache = (void*)(uintptr_t)c->cache;
  const uint64_t before_failure = *failure;
  uint32_t entry_pc = *pc;
  ${snapshots}
  ${members.map((_, i) => `if (c->target == alias_${i}) goto node_${i};`).join('\n  ')}
  c->reason = SPU_CHAIN_OTHER_MODULE;
  goto done;
  ${nodes}
done:
  c->completed = completed + fallback_completed;
  c->fused_blocks = completed;
}
void run_region(uint32_t thread, uint32_t ls, uint64_t context) __asm__("${region.symbol}");
void run_region(uint32_t thread, uint32_t ls, uint64_t context) {
  execute_region((void*)(uintptr_t)thread, (void*)(uintptr_t)ls, (void*)(uintptr_t)context);
}
`;
}
