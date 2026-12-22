#pragma once
#include <stdint.h>

// wasm32 ABI for a runner linked into the same module as the SPU programs.
// All addresses refer to the runtime's shared memory. The owner supplies a
// worker-private context/cache; only the immutable list publication is shared.
enum spu_chain_exit
{
	SPU_CHAIN_BUDGET,
	SPU_CHAIN_REJECTED,
	SPU_CHAIN_INTERPRET,
	SPU_CHAIN_STATE,
	SPU_CHAIN_MISS,
	SPU_CHAIN_OTHER_MODULE,
	SPU_CHAIN_RESUME,
	SPU_CHAIN_WGSL,
};

struct spu_chain_context
{
	uintptr_t pc, failure, state;
	uintptr_t lists, cache;
	uint32_t table_begin, table_end;
	uint32_t target, budget;
	uint32_t completed, reason;
	// ABI 2 diagnostic extension. ABI 1 runners access only the prefix above.
	uintptr_t edge_slots;
	uint32_t profile_clock;
	// New region runners report local blocks separately from nested chain work.
	uint32_t fused_blocks;
	// ABI 5: table-indexed region entry points used during a generic chain.
	uintptr_t region_runners;
	// Optional bitmap of local-store entry PCs offered to the GPU dispatcher.
	uintptr_t wgsl_entries;
};

#define SPU_CHAIN_CACHE_SLOTS 65536
static inline uint32_t spu_chain_cache_slot(uint32_t pc)
{
	const uint32_t word = (pc & 0x3fffc) >> 2;
	return (word ^ (word >> 8)) & (SPU_CHAIN_CACHE_SLOTS - 1);
}

static inline void spu_ls_read_wrapped(uint8_t* destination, const uint8_t* ls, uint32_t addr, uint32_t size)
{
	const uint32_t offset = addr & 0x3ffff;
	const uint32_t remaining = 0x40000 - offset;
	if (size <= remaining)
	{
		__builtin_memcpy(destination, ls + offset, size);
	}
	else
	{
		__builtin_memcpy(destination, ls + offset, remaining);
		__builtin_memcpy(destination + remaining, ls, size - remaining);
	}
}

static inline uint64_t spu_chain_read_ls_pair(const uint8_t* ls, uint32_t addr)
{
	const uint32_t offset = addr & 0x3fffc;
	uint64_t pair;
	if (offset == 0x3fffc)
	{
		// The second instruction wraps to the beginning of local store.
		uint8_t bytes[sizeof(pair)];
		__builtin_memcpy(bytes, ls + offset, 4);
		__builtin_memcpy(bytes + 4, ls, 4);
		__builtin_memcpy(&pair, bytes, sizeof(pair));
	}
	else
	{
		__builtin_memcpy(&pair, ls + offset, sizeof(pair));
	}
	return pair;
}

static inline uint64_t spu_chain_hash_ls(const uint8_t* ls, uint32_t pc)
{
	const uint32_t base = pc & 0x3fffc;
	uint64_t h0 = 0x9e3779b97f4a7c15ull ^ base;
	uint64_t h1 = 0xc2b2ae3d27d4eb4full;
	const uint32_t offsets[] = {0, 16, 64, 160};
	for (unsigned i = 0; i < 4; ++i)
	{
		h0 = (h0 ^ spu_chain_read_ls_pair(ls, base + offsets[i])) * 0xbf58476d1ce4e5b9ull;
		h1 = (h1 ^ spu_chain_read_ls_pair(ls, base + offsets[i] + 8)) * 0x94d049bb133111ebull;
	}
	const uint64_t hash = h0 ^ (h1 >> 31) ^ (h1 << 33);
	return hash ? hash : 1ull;
}

#define SPU_CHAIN_EDGE_SLOTS 4096
#define SPU_CHAIN_EDGE_STORAGE (SPU_CHAIN_EDGE_SLOTS + 1)
struct spu_chain_edge { uint64_t key, count; };

void rpcs3_spu_run_chain(uintptr_t thread, uintptr_t ls, uint64_t context);
void rpcs3_spu_run_chain_profile(uintptr_t thread, uintptr_t ls, uint64_t context);
