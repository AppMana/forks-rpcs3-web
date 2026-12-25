#pragma once

#include <cstdint>

// Bind resource lookups to the loaded PRX which supplied this import.
// Nested HLE calls get their own provider, including unbound calls.
class ppu_firmware_scope
{
	static inline thread_local std::uint32_t current = 0;
	const std::uint32_t previous = current;

public:
	explicit ppu_firmware_scope(std::uint32_t provider)
	{
		current = provider;
	}

	ppu_firmware_scope(const ppu_firmware_scope&) = delete;
	ppu_firmware_scope& operator=(const ppu_firmware_scope&) = delete;

	~ppu_firmware_scope()
	{
		current = previous;
	}

	static std::uint32_t spurs_export(std::uint32_t requested)
	{
		return requested ? requested : current;
	}
};
