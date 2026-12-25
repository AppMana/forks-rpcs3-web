#pragma once

#include "util/types.hpp"
#include <array>
#include <string>

inline constexpr u32 spu_descriptor_span_bytes = 64;

struct spu_descriptor_sample
{
	u32 word = 0;
	// A zero value means the probe could not sample the containing 64-byte span.
	u64 fingerprint = 0;
	std::array<u8, spu_descriptor_span_bytes> span{};
};

bool spu_sample_descriptor(u32 address, spu_descriptor_sample& sample);
std::string spu_descriptor_span_hex(const std::array<u8, spu_descriptor_span_bytes>& bytes);
