#pragma once

#include "util/types.hpp"

struct spu_descriptor_sample
{
	u32 word = 0;
	// A zero value means the probe could not sample the containing 64-byte span.
	u64 fingerprint = 0;
};

bool spu_sample_descriptor(u32 address, spu_descriptor_sample& sample);
