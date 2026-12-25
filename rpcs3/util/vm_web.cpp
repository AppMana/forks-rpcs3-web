#include "stdafx.h"
#include "util/vm.hpp"

#include <cstdlib>
#include <cstring>
#include <limits>

// WebAssembly has one compact linear-memory address space. It cannot provide
// the fixed-address sparse mappings and protection aliases used by RPCS3's
// desktop VM backend. Guest mapping and permissions therefore live in
// Emu/Memory/vm.cpp; this file supplies demand-allocated host storage only.
namespace utils
{
	long get_page_size()
	{
		return 4096;
	}

	// Bytes currently held by demand-allocated guest backing (shm and
	// reservations). Reported to the browser so iPad working-set decisions
	// rest on measurements.
	static atomic_t<u64> g_web_backing_bytes{0};

	u64 web_backing_bytes() noexcept
	{
		return g_web_backing_bytes;
	}

	static usz aligned_backing_size(usz size)
	{
		return (size + 0xffff) & ~usz{0xffff};
	}

	static void free_aligned(void* ptr, usz size)
	{
		if (ptr)
		{
			g_web_backing_bytes -= aligned_backing_size(size);
			std::free(ptr);
		}
	}

	static void* alloc_aligned(usz size)
	{
		if (!size)
		{
			return nullptr;
		}

		if (size > std::numeric_limits<usz>::max() - 0xffff)
		{
			return nullptr;
		}

		const usz aligned_size = aligned_backing_size(size);
		void* ptr = std::aligned_alloc(0x10000, aligned_size);

		if (ptr)
		{
			std::memset(ptr, 0, aligned_size);
			g_web_backing_bytes += aligned_size;
		}

		return ptr;
	}

	void* memory_reserve(usz size, void* use_addr, bool, bool)
	{
		// Fixed host addresses have no meaning in Wasm linear memory.
		if (use_addr)
		{
			return nullptr;
		}

		return alloc_aligned(size);
	}

	void memory_commit(void*, usz, protection)
	{
		// malloc-backed WebAssembly memory is already committed.
	}

	void memory_decommit(void* pointer, usz size, bool)
	{
		if (pointer && size)
		{
			std::memset(pointer, 0, size);
		}
	}

	void memory_reset(void* pointer, usz size, protection, bool)
	{
		if (pointer && size)
		{
			std::memset(pointer, 0, size);
		}
	}

	void memory_release(void* pointer, usz size)
	{
		free_aligned(pointer, size);
	}

	void memory_protect(void*, usz, protection)
	{
		// Enforced by vm::g_pages and explicit interpreter accesses on Web.
	}

	bool memory_lock(void*, usz)
	{
		return true;
	}

	void* memory_map_fd(native_handle, usz, protection)
	{
		return nullptr;
	}

	shm::shm(u64 size, u32 flags)
		: m_file(-1)
		, m_flags(flags)
		, m_size((size + 0xffff) & ~u64{0xffff})
	{
	}

	shm::shm(u64 size, const std::string& storage)
		: m_file(-1)
		, m_size((size + 0xffff) & ~u64{0xffff})
		, m_storage(storage)
	{
	}

	shm::~shm()
	{
		unmap_self();
	}

	u8* shm::map(void*, protection prot, bool cow) const
	{
		auto* self = const_cast<shm*>(this);
		u8* backing = self->map_self(prot);

		if (!cow || !backing)
		{
			return backing;
		}

		ensure(m_size <= std::numeric_limits<usz>::max());
		u8* copy = static_cast<u8*>(alloc_aligned(static_cast<usz>(m_size)));

		if (copy)
		{
			std::memcpy(copy, backing, static_cast<usz>(m_size));
		}
		else
		{
			return nullptr;
		}

		return copy;
	}

	u8* shm::try_map(void* ptr, protection prot, bool cow) const
	{
		return map(ptr, prot, cow);
	}

	std::pair<u8*, std::string> shm::map_critical(void* ptr, protection prot, bool cow)
	{
		return {map(ptr, prot, cow), {}};
	}

	u8* shm::map_self(protection)
	{
		void* ptr = m_ptr;

		while (!ptr)
		{
			if (m_size > std::numeric_limits<usz>::max())
			{
				return nullptr;
			}

			void* allocated = alloc_aligned(static_cast<usz>(m_size));

			if (!allocated)
			{
				return nullptr;
			}

			if (m_ptr.compare_exchange(ptr, allocated))
			{
				ptr = allocated;
			}
			else
			{
				free_aligned(allocated, static_cast<usz>(m_size));
			}
		}

		return static_cast<u8*>(ptr);
	}

	void shm::unmap(void* ptr) const
	{
		if (ptr && ptr != +m_ptr)
		{
			free_aligned(ptr, static_cast<usz>(m_size));
		}
	}

	void shm::unmap_critical(void*)
	{
		// Guest aliases are removed from vm's software page table.
	}

#ifdef RPCS3_WEB_MEMORY64
	void shm::bind_external_web(u8* ptr) noexcept
	{
		if (ptr && !m_ptr.load())
		{
			m_external_web = true;
			m_ptr.store(ptr);
		}
	}
#endif

	void shm::unmap_self()
	{
#ifdef RPCS3_WEB_MEMORY64
		if (m_external_web)
		{
			m_ptr.exchange(nullptr);
			m_external_web = false;
			return;
		}
#endif
		free_aligned(m_ptr.exchange(nullptr), static_cast<usz>(m_size));
	}
}
