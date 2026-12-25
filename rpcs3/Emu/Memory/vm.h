#pragma once

#include <memory>
#include <map>
#include "util/types.hpp"
#include "util/atomic.hpp"
#include "util/auto_typemap.hpp"

#include "util/to_endian.hpp"

class ppu_thread;

#ifdef RPCS3_HAS_MEMORY_BREAKPOINTS
#include "rpcs3qt/breakpoint_handler.h"
#include "util/logs.hpp"

LOG_CHANNEL(debugbp_log, "DebugBP");

void ppubreak(ppu_thread& ppu);
#endif

namespace utils
{
	class shm;

	template <typename T> class address_range;
	using address_range32 = address_range<u32>;
}

namespace vm
{
	extern u8* const g_base_addr;
	extern u8* const g_sudo_addr;
	extern u8* const g_exec_addr;
	extern u8* const g_stat_addr;
	extern u8* const g_free_addr;
#ifdef RPCS3_WEB
	// Use a 1 MiB reservation window (8192 slots) in the browser to cut 64 KiB
	// false-aliasing lock contention across SPU DMA and PPU workers.
	constexpr u32 rsrv_window_bytes = 1048576;
	constexpr u32 rsrv_addr_mask = rsrv_window_bytes - 128;
	extern u8 g_reservations[rsrv_window_bytes / 128 * 64];
#else
	constexpr u32 rsrv_window_bytes = 65536;
	constexpr u32 rsrv_addr_mask = 0xff80;
	extern u8 g_reservations[65536 / 128 * 64];
#endif

#ifdef RPCS3_WEB
	extern std::array<atomic_t<u8>, 0x100000000 / 4096> g_pages;
	// Browser Wasm32 cannot reserve RPCS3's native 4/8 GiB host aliases.
	// Translate the PS3's u32 address space through 4 KiB forward/reverse page
	// tables into compact, demand-allocated WebAssembly linear memory.
	extern std::array<u8*, 0x100000> g_web_pages;
#ifdef RPCS3_WEB_MEMORY64
	// Under Memory64 (i64 linear memory, Safari 27.3+ / Chrome), guest reads can
	// address a flat sparse 4 GiB window directly with zero 4 KiB page-table lookup.
	extern u8* g_web_flat_guest_base;
#endif
	// Soft write-watch page table mirroring g_web_pages. Non-null only for writable,
	// non-executable pages with no active RSX cache watch or SPU/RSX reservation waiter.
	extern std::array<u8*, 0x100000> g_web_write_pages;
	extern std::array<std::atomic<u16>, 0x100000> g_web_write_page_watches;
	void web_watch_write_pages(u32 addr, u32 size) noexcept;
	void web_set_write_page_waiter(u32 addr, bool add) noexcept;
	void web_refresh_write_page(u32 page) noexcept;
	extern std::array<u32, 0x100000> g_web_reverse_pages;
	void web_map(u32 addr, u32 size, u8* host_ptr);
	void web_unmap(u32 addr, u32 size);
	u32 web_mapped_pages() noexcept;
	bool web_is_contiguous_slow(u32 addr, u32 size) noexcept;
	inline bool web_is_contiguous(u32 addr, u32 size) noexcept
	{
		if (!size) [[unlikely]] return true;
		const u32 last_addr = addr + size - 1;
		if (last_addr < addr) [[unlikely]] return false;
		const u32 first_page = addr >> 12;
		const u32 last_page = last_addr >> 12;
		if (first_page == last_page) [[likely]]
		{
			return g_web_pages[first_page] != nullptr;
		}
		if (last_page == first_page + 1) [[likely]]
		{
			u8* const p0 = g_web_pages[first_page];
			return p0 && g_web_pages[last_page] == p0 + 0x1000;
		}
		return web_is_contiguous_slow(addr, size);
	}
	bool web_copy_range(u32 addr, void* buffer, u32 size, bool is_write) noexcept;

	// Guest page write versions. The web build has no page protection, so every guest write
	// path bumps the version of the pages it touches; consumers that cache guest contents
	// (the RSX texture cache) compare the versions of their pages instead of trapping writes.
	extern std::array<std::atomic<u32>, 0x100000> g_web_page_versions;
	// Pages whose write versions a consumer actually reads (RSX texture, shader and
	// vertex-stream caches). Consumers set these bits before reading
	// web_page_version_sum; write paths bump the version only for tracked pages, so
	// the common guest store pays a read-mostly bitmap load instead of an atomic
	// RMW on a version line shared by every writer thread.
	extern std::array<std::atomic<u32>, 0x8000> g_web_version_tracked;
	void web_track_page_versions(u32 addr, u32 size) noexcept;
	// Two-level per-4 KiB page-epoch / active-reservation bypass table covering the hot
	// 512 MiB guest range (0x00000000..0x20000000). Bit layout:
	//   [63:24] epoch (40 bits)
	//   [23:12] active_ll_or_waiter refcount (12 bits)
	//   [11:0]  active_dma_writers refcount (12 bits)
	static constexpr u32 web_page_rsrv_pages = 0x40000;
	static constexpr u64 web_page_rsrv_writer_mask = 0xfffull;
	static constexpr u64 web_page_rsrv_waiter_inc = 1ull << 12;
	static constexpr u64 web_page_rsrv_waiter_mask = 0xfffull << 12;
	static constexpr u64 web_page_rsrv_epoch_inc = 1ull << 24;
	extern std::array<std::atomic<u64>, web_page_rsrv_pages> g_web_page_rsrv_state;
	// 8 KiB summary bitmap for Memory64 flat 4 GiB guest DMA fast path:
	// 1 bit per 64 KiB block across 4 GiB (0x10000 blocks / 64 = 1024 words).
	// Bit is 1 iff all 16 4 KiB pages are mapped contiguously RW at g_web_flat_guest_base + (p << 12).
	extern std::array<std::atomic<u64>, 1024> g_web_flat_rw_64k;
	// 128 KiB L2-resident 1-bit-per-4 KiB-page fast-write bitmap for Memory64
	// flat inline PPU stores. Bit p is 1 iff page p is mapped RW in the flat
	// guest arena, non-executable, untracked by RSX caches, non-MMIO, and has
	// zero active SPU/RSX write watches.
	extern std::array<std::atomic<u64>, 16384> g_web_flat_fast_write_4k;
	void web_update_flat_rw_64k(u32 addr, u32 size) noexcept;
	extern std::array<std::atomic<u32>, 4096> g_web_spu_waiter_addr;
	// Exact active-waiter table alongside the 4096-slot hash filter so unrelated
	// writes colliding on a slot skip reservation_notifier_notify in O(1).
	static constexpr u32 web_spu_active_waiter_cap = 8;
	extern std::array<std::atomic<u32>, web_spu_active_waiter_cap> g_web_spu_active_waiters;
	extern std::atomic<u32> g_web_spu_active_waiter_overflow;
	void web_register_spu_active_waiter(u32 addr) noexcept;
	void web_unregister_spu_active_waiter(u32 addr) noexcept;
	extern std::atomic<u32> g_web_rsx_wait_raddr;
	extern std::atomic<s32*> g_web_rsx_wait_ptr;
	inline constexpr u32 web_spu_waiter_slot(u32 addr) noexcept
	{
		return ((addr >> 7) ^ (addr >> 16) ^ (addr >> 24)) & 0xfffu;
	}
	void web_notify_spu_waiter(u32 raddr) noexcept;
	void web_notify_rsx_waiter() noexcept;
#ifdef RPCS3_WEB
	// Implemented by the PPU runtime tier. Called only for writes that touch a
	// page marked executable, so generated/self-modified guest code cannot keep
	// dispatching to stale compiled blocks.
	void ppu_web_code_invalidate(u32 addr, u32 size) noexcept;
#endif
	inline void web_note_write_page(u32 page) noexcept
	{
		if (page < 0x100000) [[likely]]
		{
			if (g_web_version_tracked[page >> 5].load(std::memory_order_relaxed) & (1u << (page & 31))) [[unlikely]]
			{
				g_web_page_versions[page].fetch_add(1, std::memory_order_relaxed);
			}
		}
	}
	inline void web_note_write_addr(u32 addr, u32 size = 1, bool notify_waiters = true) noexcept
	{
		__atomic_signal_fence(__ATOMIC_ACQ_REL);
		const u32 page = addr >> 12;
#ifdef RPCS3_WEB
		if (g_pages[page].load() & (1u << 2)) [[unlikely]]
		{
			ppu_web_code_invalidate(addr, size);
		}
#endif
		web_note_write_page(page);
		if (!notify_waiters)
		{
			return;
		}
		const u32 raddr = addr & -128u;
		const bool spu_waiting = g_web_spu_waiter_addr[web_spu_waiter_slot(addr)].load(std::memory_order_relaxed) != 0;
		const bool rsx_waiting = g_web_rsx_wait_raddr.load(std::memory_order_relaxed) == raddr;
		if (spu_waiting | rsx_waiting) [[unlikely]]
		{
			web_notify_spu_waiter(raddr);
		}
	}
	void web_note_write_slow(u32 addr, u32 size) noexcept;
	inline void web_note_write(u32 addr, u32 size) noexcept
	{
		if (!size) [[unlikely]] return;
		const u32 end = addr + size - 1;
		if ((addr ^ end) < 0x80) [[likely]]
		{
			web_note_write_addr(addr, size);
			return;
		}
		web_note_write_slow(addr, size);
	}
	u64 web_page_version_sum(u32 addr, u32 size) noexcept;

	inline u8* web_base(u32 addr) noexcept
	{
		if (u8* page = g_web_pages[addr >> 12])
		{
			return page + (addr & 0xfff);
		}

		return nullptr;
	}

	// Host pointer for guest accesses. An unmapped guest page aliases a sink page: native RPCS3
	// faults on such an access and recovers, wasm cannot, so the access lands in scratch memory
	// instead of at wasm address 0 (Emscripten's heap sentinel). The first accesses are logged.
	extern u8 g_web_sink_page[0x100000];
	void web_note_unmapped(u32 addr) noexcept;
	inline u8* web_ptr(u32 addr) noexcept
	{
		if (u8* page = g_web_pages[addr >> 12]) [[likely]]
		{
			return page + (addr & 0xfff);
		}

		web_note_unmapped(addr);
		return g_web_sink_page + (addr & 0xfff);
	}
#endif

	static constexpr u64 g_exec_addr_seg_offset = 0x2'0000'0000ULL;

	struct writer_lock;

	enum memory_location_t : uint
	{
		main,
		user64k,
		user1m,
		rsx_context,
		video,
		stack,
		spu,

		memory_location_max,
		any = 0xffffffff,
	};

	enum page_info_t : u8
	{
		page_readable           = (1 << 0),
		page_writable           = (1 << 1),
		page_executable         = (1 << 2),

		page_fault_notification = (1 << 3),
		page_no_reservations    = (1 << 4),
		page_64k_size           = (1 << 5),
		page_1m_size            = (1 << 6),

		page_allocated          = (1 << 7),
	};

	// Address type
	enum addr_t : u32 {};

	// Page information
	using memory_page = atomic_t<u8>;

	// Change memory protection of specified memory region
	bool page_protect(u32 addr, u32 size, u8 flags_test = 0, u8 flags_set = 0, u8 flags_clear = 0);

	// Check flags for specified memory range (unsafe)
	bool check_addr(u64 addr, u8 flags, u32 size);

	template <u32 Size = 1>
	inline bool check_addr(u64 addr, u8 flags = page_readable)
	{
		extern std::array<memory_page, 0x100000000 / 4096> g_pages;

		if (Size - 1 >= 4095u || Size & (Size - 1) || addr % Size)
		{
			// TODO
			return check_addr(addr, flags, Size);
		}

		return !(~g_pages[addr / 4096] & (flags | page_allocated));
	}

	// Like check_addr but should only be used in lock-free context with care
	inline std::pair<bool, u8> get_addr_flags(u32 addr) noexcept
	{
		extern std::array<memory_page, 0x100000000 / 4096> g_pages;

		const u8 flags = g_pages[addr / 4096].load();

		return std::make_pair(!!(flags & page_allocated), flags);
	}

	// Read string in a safe manner (page aware) (bool true = if null-termination)
	bool read_string(u32 addr, u32 max_size, std::string& out_string, bool check_pages = true) noexcept;

	// Search and map memory in specified memory location (min alignment is 0x10000)
	u32 alloc(u32 size, memory_location_t location, u32 align = 0x10000);

	// Map memory at specified address (in optionally specified memory location)
	bool falloc(u32 addr, u32 size, memory_location_t location = any, const std::shared_ptr<utils::shm>* src = nullptr);

	// Unmap memory at specified address (in optionally specified memory location), return size
	u32 dealloc(u32 addr, memory_location_t location = any, const std::shared_ptr<utils::shm>* src = nullptr);

	// utils::memory_lock wrapper for locking sudo memory
	void lock_sudo(u32 addr, u32 size);

	enum block_flags_3
	{
		page_size_4k   = 0x100, // SYS_MEMORY_PAGE_SIZE_4K
		page_size_64k  = 0x200, // SYS_MEMORY_PAGE_SIZE_64K
		page_size_1m   = 0x400, // SYS_MEMORY_PAGE_SIZE_1M
		page_size_mask = 0xF00, // SYS_MEMORY_PAGE_SIZE_MASK

		stack_guarded  = 0x10,
		preallocated   = 0x20, // nonshareable

		bf0_0x1 = 0x1, // TODO: document
		bf0_0x2 = 0x2, // TODO: document

		bf0_mask = bf0_0x1 | bf0_0x2,
	};

	enum alloc_flags
	{
		alloc_hidden = 0x1000,
		alloc_unwritable = 0x2000,
		alloc_executable = 0x4000,

		alloc_prot_mask = alloc_hidden | alloc_unwritable | alloc_executable,
	};

	// Object that handles memory allocations inside specific constant bounds ("location")
	class block_t final
	{
		auto_typemap<block_t> m;

		// Common mapped region for special cases
		std::shared_ptr<utils::shm> m_common;

		atomic_t<u64> m_id = 0;

		bool try_alloc(u32 addr, u64 bflags, u32 size, std::shared_ptr<utils::shm>&&) const;

		// Unmap block
		bool unmap(std::vector<std::pair<u64, u64>>* unmapped = nullptr);
		friend bool _unmap_block(const std::shared_ptr<block_t>&, std::vector<std::pair<u64, u64>>* unmapped);

	public:
		block_t(u32 addr, u32 size, u64 flags);

		~block_t();

	public:
		const u32 addr; // Start address
		const u32 size; // Total size
		const u64 flags; // Byte 0xF000: block_flags_3
						 // Byte 0x0F00: block_flags_2_page_size (SYS_MEMORY_PAGE_SIZE_*)
						 // Byte 0x00F0: block_flags_1
						 // Byte 0x000F: block_flags_0

		// Search and map memory (min alignment is 0x10000)
		u32 alloc(u32 size, const std::shared_ptr<utils::shm>* = nullptr, u32 align = 0x10000, u64 flags = 0);

		// Try to map memory at fixed location
		bool falloc(u32 addr, u32 size, const std::shared_ptr<utils::shm>* = nullptr, u64 flags = 0);

		// Unmap memory at specified location previously returned by alloc(), return size
		u32 dealloc(u32 addr, const std::shared_ptr<utils::shm>* = nullptr) const;

		// Get memory at specified address (if size = 0, addr assumed exact)
		std::pair<u32, std::shared_ptr<utils::shm>> peek(u32 addr, u32 size = 0) const;

		// Get allocated memory count
		u32 used();

		// Internal
		u32 imp_used(const vm::writer_lock&) const;

		// Returns 0 if invalid, none-zero unique id if valid
		u64 is_valid() const
		{
			return m_id;
		}

		// Serialization helper for shared memory
		void get_shared_memory(std::vector<std::pair<utils::shm*, u32>>& shared);

		// Returns sample address for shared memory, 0 on failure
		u32 get_shm_addr(const std::shared_ptr<utils::shm>& shared);

		// Serialization
		void save(utils::serial& ar, std::map<utils::shm*, usz>& shared);
		block_t(utils::serial& ar, std::vector<std::shared_ptr<utils::shm>>& shared);
	};

	// Create new memory block with specified parameters and return it
	std::shared_ptr<block_t> map(u32 addr, u32 size, u64 flags = 0);

	// Create new memory block with at arbitrary position with specified alignment
	std::shared_ptr<block_t> find_map(u32 size, u32 align, u64 flags = 0);

	// Delete existing memory block with specified start address, .first=its ptr, .second=success
	std::pair<std::shared_ptr<block_t>, bool> unmap(u32 addr, bool must_be_empty = false, const std::shared_ptr<block_t>* ptr = nullptr);

	// Get memory block associated with optionally specified memory location or optionally specified address
	std::shared_ptr<block_t> get(memory_location_t location, u32 addr = 0);

	// Allocate segment at specified location, does nothing if exists already
	std::shared_ptr<block_t> reserve_map(memory_location_t location, u32 addr, u32 area_size, u64 flags = page_size_64k);

	// Get PS3 virtual memory address from the provided pointer (nullptr or pointer from outside is always converted to 0)
	// Super memory is allowed as well
	inline std::pair<vm::addr_t, bool> try_get_addr(const void* real_ptr)
	{
#ifdef RPCS3_WEB
		const uptr ptr = reinterpret_cast<uptr>(real_ptr);
#ifdef RPCS3_WEB_MEMORY64
		if (g_web_flat_guest_base)
		{
			const uptr base = reinterpret_cast<uptr>(g_web_flat_guest_base);
			if (ptr >= base && ptr - base < 0x100000000ULL)
			{
				const u32 guest_addr = static_cast<u32>(ptr - base);
				if (g_web_pages[guest_addr >> 12] == reinterpret_cast<const u8*>(ptr & ~uptr{0xfff}))
				{
					return {vm::addr_t{guest_addr}, true};
				}
			}
		}
#endif
		const uptr host_page_index = ptr >> 12;
		if (host_page_index < g_web_reverse_pages.size())
		{
			const u32 page = g_web_reverse_pages[host_page_index];

			if (page)
			{
				return {vm::addr_t{static_cast<u32>(((page - 1) << 12) | (ptr & 0xfff))}, true};
			}
		}

		return {};
#else
		const std::make_unsigned_t<std::ptrdiff_t> diff = static_cast<const u8*>(real_ptr) - g_base_addr;

		if (diff <= u64{u32{umax}} * 2 + 1)
		{
			return {vm::addr_t{static_cast<u32>(diff)}, true};
		}

		return {};
#endif
	}

	// Unsafe convert host ptr to PS3 VM address (clamp with 4GiB alignment assumption)
	inline vm::addr_t get_addr(const void* ptr)
	{
#ifdef RPCS3_WEB
		return try_get_addr(ptr).first;
#else
		return vm::addr_t{static_cast<u32>(uptr(ptr))};
#endif
	}

	template<typename T> requires (std::is_integral_v<decltype(+T{})> && (sizeof(+T{}) > 4 || std::is_signed_v<decltype(+T{})>))
	vm::addr_t cast(const T& addr, std::source_location src_loc = std::source_location::current())
	{
		return vm::addr_t{::narrow<u32>(+addr, src_loc)};
	}

	template<typename T> requires (std::is_integral_v<decltype(+T{})> && (sizeof(+T{}) <= 4 && !std::is_signed_v<decltype(+T{})>))
	vm::addr_t cast(const T& addr, u32 = 0, u32 = 0, const char* = nullptr, const char* = nullptr)
	{
		return vm::addr_t{static_cast<u32>(+addr)};
	}

	// Convert specified PS3/PSV virtual memory address to a pointer for common access
	template <typename T> requires (std::is_integral_v<decltype(+T{})>)
	inline void* base(T addr)
	{
#ifdef RPCS3_WEB
		return web_ptr(static_cast<u32>(vm::cast(addr)));
#else
		return g_base_addr + static_cast<u32>(vm::cast(addr));
#endif
	}

	inline const u8& read8(u32 addr)
	{
#ifdef RPCS3_WEB
		return *web_ptr(addr);
#else
		return g_base_addr[addr];
#endif
	}

#ifdef RPCS3_HAS_MEMORY_BREAKPOINTS
	inline void write8(u32 addr, u8 value, ppu_thread* ppu = nullptr)
#else
	inline void write8(u32 addr, u8 value)
#endif
	{
#ifdef RPCS3_WEB
		*web_ptr(addr) = value;
		web_note_write(addr, 1);
#else
		g_base_addr[addr] = value;
#endif

#ifdef RPCS3_HAS_MEMORY_BREAKPOINTS
		if (ppu && g_breakpoint_handler.HasBreakpoint(addr, breakpoint_types::bp_write))
		{
			debugbp_log.success("BPMW: breakpoint writing(8) 0x%x at 0x%x", value, addr);
			ppubreak(*ppu);
		}
#endif
	}

	// Read or write virtual memory in a safe manner, returns false on failure
	bool try_access(u32 addr, void* ptr, u32 size, bool is_write);

	inline namespace ps3_
	{
		// Convert specified PS3 address to a pointer of specified (possibly converted to BE) type
		template <typename T, typename U> inline to_be_t<T>* _ptr(const U& addr)
		{
			return static_cast<to_be_t<T>*>(base(addr));
		}

		// Convert specified PS3 address to a reference of specified (possibly converted to BE) type
		// Const lvalue: prevent abused writes
		template <typename T, typename U> inline const to_be_t<T>& _ref(const U& addr)
		{
			return *static_cast<const to_be_t<T>*>(base(addr));
		}

		// Access memory bypassing memory protection
		template <typename T = u8>
		inline to_be_t<T>* get_super_ptr(u32 addr)
		{
#ifdef RPCS3_WEB
			return reinterpret_cast<to_be_t<T>*>(web_ptr(addr));
#else
			return reinterpret_cast<to_be_t<T>*>(g_sudo_addr + addr);
#endif
		}

		inline const be_t<u16>& read16(u32 addr)
		{
			return _ref<u16>(addr);
		}

#ifdef RPCS3_HAS_MEMORY_BREAKPOINTS
		template <typename T, typename U = T>
		inline void write(u32 addr, U value, ppu_thread* ppu = nullptr)
#else
		template <typename T, typename U = T>
		inline void write(u32 addr, U value, ppu_thread* = nullptr)
#endif
		{
			using dest_t = std::conditional_t<std::is_void_v<T>, U, T>;

			if constexpr (!std::is_void_v<T>)
			{
				*_ptr<dest_t>(addr) = value;
#ifdef RPCS3_WEB
				web_note_write(addr, sizeof(dest_t));
#endif
			}

#ifdef RPCS3_HAS_MEMORY_BREAKPOINTS
			if (ppu && g_breakpoint_handler.HasBreakpoint(addr, breakpoint_types::bp_write))
			{
				debugbp_log.success("BPMW: breakpoint writing(%d) 0x%x at 0x%x",
					sizeof(dest_t) * CHAR_BIT, value, addr);
				ppubreak(*ppu);
			}
#endif
		}

		inline void write16(u32 addr, be_t<u16> value, ppu_thread* ppu = nullptr)
		{
			write<be_t<u16>>(addr, value, ppu);
		}

		inline const be_t<u32>& read32(u32 addr)
		{
			return _ref<u32>(addr);
		}

		inline void write32(u32 addr, be_t<u32> value, ppu_thread* ppu = nullptr)
		{
			write<be_t<u32>>(addr, value, ppu);
		}

		inline const be_t<u64>& read64(u32 addr)
		{
			return _ref<u64>(addr);
		}

		inline void write64(u32 addr, be_t<u64> value, ppu_thread* ppu = nullptr)
		{
			write<be_t<u64>>(addr, value, ppu);
		}

		void init();
	}

	void close();

	// Records a guest write for the page write versions (no-op outside the web build)
	inline void note_write(u32 addr, u32 size) noexcept
	{
#ifdef RPCS3_WEB
		web_note_write(addr, size);
#else
		(void)addr; (void)size;
#endif
	}

	void load(utils::serial& ar);
	void save(utils::serial& ar);

	// Returns sample address for shared memory, 0 on failure (wraps block_t::get_shm_addr)
	u32 get_shm_addr(const std::shared_ptr<utils::shm>& shared);

	template <typename T, typename AT>
	class _ptr_base;
}
