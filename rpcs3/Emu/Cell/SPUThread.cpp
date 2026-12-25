#include "stdafx.h"
#include <unordered_map>
#include "Utilities/JIT.h"
#include "Utilities/date_time.h"
#include "Utilities/FrameTiming.h"
#include "Emu/Memory/vm.h"
#include "Emu/Memory/vm_ptr.h"
#include "Emu/Memory/vm_reservation.h"

#include "Loader/ELF.h"
#include "Emu/VFS.h"
#include "Emu/IdManager.h"
#include "Emu/System.h"
#include "Emu/perf_meter.hpp"
#include "Emu/Cell/PPUThread.h"
#include "Emu/Cell/ErrorCodes.h"
#include "Emu/Cell/lv2/sys_spu.h"
#include "Emu/Cell/lv2/sys_event_flag.h"
#include "Emu/Cell/lv2/sys_event.h"
#include "Emu/Cell/lv2/sys_interrupt.h"

#include "Emu/Cell/SPUDisAsm.h"
#include "Emu/Cell/SPUDescriptorProbe.h"
#include "Emu/Cell/SPUAnalyser.h"
#include "Emu/Cell/SPUInterpreter.h"
#include "Emu/Cell/SPUThread.h"
#include "Emu/Cell/SPURecompiler.h"
#include "Emu/Cell/timers.hpp"

#include "Emu/RSX/Core/RSXReservationLock.hpp"

#include <cmath>
#include <cfenv>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <thread>
#include <shared_mutex>
#include <span>
#include "util/vm.hpp"
#include "util/asm.hpp"
#include "util/v128.hpp"
#include "util/simd.hpp"
#include "util/sysinfo.hpp"
#include "util/serialization.hpp"

#ifdef RPCS3_WEB_JSPI
#include <emscripten.h>
#include <unordered_set>
#endif
#ifdef RPCS3_WEB
#include "Emu/RSX/WG/WebGPUHost.h"
#endif

#if defined(ARCH_X64)
#ifdef _MSC_VER
#include <intrin.h>
#include <immintrin.h>
#else
#include <x86intrin.h>
#endif
#endif

// Hash the same aligned span for the PPU publication and the SPU transfer.
// A transfer that covers only part of the span still reports the watched word.
static u64 descriptor_fingerprint(const u8* bytes)
{
	u64 state = 14695981039346656037ull;
	for (u32 i = 0; i < spu_descriptor_span_bytes; ++i)
		state = (state ^ bytes[i]) * 1099511628211ull;
	return state;
}

std::string spu_descriptor_span_hex(const std::array<u8, spu_descriptor_span_bytes>& bytes)
{
	std::string result;
	result.reserve(bytes.size() * 2);
	for (const auto byte : bytes)
		fmt::append(result, "%02x", byte);
	return result;
}

bool spu_sample_descriptor(u32 address, spu_descriptor_sample& sample)
{
	const u32 offset = address % spu_descriptor_span_bytes;
	std::array<u8, spu_descriptor_span_bytes> bytes;
	be_t<u32> word;
	if (offset <= spu_descriptor_span_bytes - sizeof(word) &&
		vm::try_access(address - offset, bytes.data(), bytes.size(), false))
	{
		std::memcpy(&word, bytes.data() + offset, sizeof(word));
		sample = {+word, descriptor_fingerprint(bytes.data()), bytes};
		return true;
	}
	if (!vm::try_access(address, &word, sizeof(word), false))
		return false;
	sample = {+word, 0};
	return true;
}

static u64 descriptor_dma_span(u32 watched, u32 offset, u32 size, const u8* bytes,
	std::array<u8, spu_descriptor_span_bytes>& span)
{
	const u32 prefix = watched % spu_descriptor_span_bytes;
	if (offset < prefix || size < spu_descriptor_span_bytes || offset - prefix > size - spu_descriptor_span_bytes)
		return 0;
	std::memcpy(span.data(), bytes + offset - prefix, span.size());
	return descriptor_fingerprint(span.data());
}

// LUTs for SPU instructions

const u32 spu_frest_fraction_lut[32] =
{
	0x7FFBE0, 0x7F87A6, 0x70EF72, 0x708B40, 0x638B12, 0x633AEA, 0x5792C4, 0x574AA0,
	0x4CCA7E, 0x4C9262, 0x430A44, 0x42D62A, 0x3A2E12, 0x39FDFA, 0x3215E4, 0x31F1D2,
	0x2AA9BE, 0x2A85AC, 0x23D59A, 0x23BD8E, 0x1D8576, 0x1D8576, 0x17AD5A, 0x17AD5A,
	0x124543, 0x124543, 0x0D392D, 0x0D392D, 0x08851A, 0x08851A, 0x041D07, 0x041D07
};

#if defined(RPCS3_WEB_INTERPRETER_ONLY) || defined(RPCS3_PORTABLE_SPU_INTERPRETER)
extern void spu_web_set_escape_context(std::jmp_buf* context) noexcept;
#endif
#if defined(RPCS3_WEB_INTERPRETER_ONLY)
#include "Crypto/sha1.h"
#include "SPUWebDispatch.h"
#include "SPUWasmChain.h"
#ifdef RPCS3_WEB_JSPI
#include <wasm_simd128.h>
#endif
atomic_t<u64> g_spu_web_instruction_count{0};
atomic_t<u32> g_spu_web_last_pc[6]{};

#ifdef RPCS3_WEB_JSPI
bool rpcs3_web_gpu_mlaa_active();
enum class spu_web_mlaa_mode : u32
{
	disabled, verify, hle, hle_edges, hle_runs, hle_compact, verify_compact, verify_transpose, hle_transpose, hle_without_transpose
};
static atomic_t<spu_web_mlaa_mode> g_spu_web_mlaa_mode{spu_web_mlaa_mode::disabled};
enum class spu_web_mlaa_stage : u32 { edges, runs, compact, transpose, count };
static std::array<atomic_t<u32>, static_cast<u32>(spu_web_mlaa_stage::count)> g_spu_web_mlaa_verified{};
static atomic_t<u32> g_spu_web_mlaa_mismatches{0};
struct alignas(64) spu_web_mlaa_dispatch_count
{
	std::atomic<u32> value{0};
};
static std::array<spu_web_mlaa_dispatch_count, 8> g_spu_web_mlaa_dispatches{};
static void spu_web_refresh_dispatch_boundaries();

static void spu_web_note_mlaa_dispatch(const spu_thread& spu)
{
	g_spu_web_mlaa_dispatches[spu.index % g_spu_web_mlaa_dispatches.size()].value.fetch_add(1, std::memory_order_relaxed);
}

static void spu_web_note_mlaa_verified(spu_web_mlaa_stage stage)
{
	g_spu_web_mlaa_verified[static_cast<u32>(stage)]++;
}

extern "C" EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_spu_mlaa_mode(u32 mode)
{
	for (auto& count : g_spu_web_mlaa_verified)
		count = 0;
	g_spu_web_mlaa_mismatches = 0;
	for (auto& slot : g_spu_web_mlaa_dispatches)
		slot.value.store(0, std::memory_order_relaxed);
	g_spu_web_mlaa_mode = mode <= static_cast<u32>(spu_web_mlaa_mode::hle_without_transpose)
		? static_cast<spu_web_mlaa_mode>(mode) : spu_web_mlaa_mode::disabled;
	spu_web_refresh_dispatch_boundaries();
}

extern "C" EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_mlaa_verified()
{
	u32 total = 0;
	for (const auto& count : g_spu_web_mlaa_verified)
		total += count.load();
	return total;
}

extern "C" EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_mlaa_verified_stage(u32 stage)
{
	return stage < g_spu_web_mlaa_verified.size() ? g_spu_web_mlaa_verified[stage].load() : 0;
}
extern "C" EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_mlaa_mismatches() { return g_spu_web_mlaa_mismatches.load(); }
extern "C" EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_mlaa_dispatches()
{
	u32 total = 0;
	for (const auto& slot : g_spu_web_mlaa_dispatches)
		total += slot.value.load(std::memory_order_relaxed);
	return total;
}

static constexpr u32 spu_mlaa_entry = 0x6f00;
static constexpr u32 spu_mlaa_return = 0x43f0;
static constexpr u32 spu_mlaa_width = 720;
static constexpr u32 spu_mlaa_writable_width = spu_mlaa_width - 4;
using spu_mlaa_rows = std::array<u32, 5>;
using spu_mlaa_edges = std::array<std::array<u32, spu_mlaa_writable_width>, 4>;

template <u32 CodeStart, u32 CodeEnd, u32 CallerStart, u32 CallerEnd, u32 TableStart = 0, u32 TableSize = 0>
static bool spu_web_mlaa_matches_code(const spu_thread& spu, const std::array<u8, 20>& expected)
{
	constexpr u32 code_size = CodeEnd - CodeStart;
	constexpr u32 caller_size = CallerEnd - CallerStart;
	constexpr u32 caller_offset = code_size + TableSize;
	using image = std::array<u8, caller_offset + caller_size>;
	static thread_local image verified;
	static thread_local bool valid = false;
	const auto* code = spu._ptr<u8>(CodeStart);
	const auto* caller = spu._ptr<u8>(CallerStart);
	const auto* table = spu._ptr<u8>(TableStart);
	if (valid && std::memcmp(verified.data(), code, code_size) == 0 &&
		(!TableSize || std::memcmp(verified.data() + code_size, table, TableSize) == 0) &&
		std::memcmp(verified.data() + caller_offset, caller, caller_size) == 0)
		return true;

	// Hash a snapshot so the cached bytes are the exact image we verified.
	image candidate;
	std::memcpy(candidate.data(), code, code_size);
	if constexpr (TableSize)
		std::memcpy(candidate.data() + code_size, table, TableSize);
	std::memcpy(candidate.data() + caller_offset, caller, caller_size);
	sha1_context context;
	std::array<u8, 20> hash;
	sha1_starts(&context);
	sha1_update(&context, candidate.data(), candidate.size());
	sha1_finish(&context, hash.data());
	if (hash != expected)
		return false;
	verified = candidate;
	valid = true;
	return true;
}

static bool spu_web_mlaa_match(const spu_thread& spu, spu_mlaa_rows& rows)
{
	if (spu.gpr[0]._u32[3] != spu_mlaa_return || spu.gpr[8]._u32[3] != spu_mlaa_width ||
		+spu._ref<be_t<u32>>(spu_mlaa_entry) != 0x1cfc01a6)
		return false;

	constexpr u32 row_bytes = spu_mlaa_width * sizeof(u32);
	for (u32 i = 0; i < rows.size(); ++i)
	{
		const u32 row = spu.gpr[3 + i]._u32[3];
		// The captured SDK call uses separated, quadword-aligned strip buffers.
		if ((row & 15) || row < 0xc000 || row > 0x22000 - row_bytes)
			return false;
		for (u32 j = 0; j < i; ++j)
		{
			if (row < rows[j] + row_bytes && rows[j] < row + row_bytes)
				return false;
		}
		rows[i] = row;
	}

	// Identity of the offline-lifted leaf, its constants, and the incoming call
	// plus return sequence that only consumes the leaf's local-store writes.
	static constexpr std::array<u8, 20> expected{
		0xdd, 0xc9, 0x79, 0x28, 0xf9, 0x13, 0x86, 0xb4, 0xa8, 0x02,
		0x1f, 0x38, 0xa2, 0xb1, 0x46, 0xe6, 0xf3, 0x07, 0x5d, 0xe0,
	};
	return spu_web_mlaa_matches_code<spu_mlaa_entry, 0x734c, 0x43a8, 0x4454, 0xb650, 0x80>(spu, expected);
}

static const u32* spu_web_mlaa_pixels(const spu_thread& spu, u32 address)
{
	// Load raw little-endian words with the ARGB threshold byte in bits 0..7.
	return reinterpret_cast<const u32*>(spu._ptr<u8>(address));
}

static void spu_web_mlaa_classify(spu_thread& spu, const spu_mlaa_rows& rows, spu_mlaa_edges* prediction)
{
	const v128_t rgb_mask = wasm_i32x4_splat(-256);
	const v128_t byte_mask = wasm_i32x4_splat(255);
	const v128_t zero = wasm_i32x4_splat(0);
	const auto edge_mask = [&](v128_t a, v128_t b)
	{
		const v128_t minimum = wasm_u8x16_min(a, b);
		const v128_t threshold = wasm_i8x16_shuffle(minimum, minimum, 0, 0, 0, 0, 4, 4, 4, 4, 8, 8, 8, 8, 12, 12, 12, 12);
		const v128_t delta = wasm_i8x16_sub(wasm_u8x16_max(a, b), minimum);
		return wasm_i32x4_ne(wasm_v128_and(wasm_u8x16_ge(delta, threshold), rgb_mask), zero);
	};

	for (u32 row = 0; row + 1 < rows.size(); ++row)
	{
		const auto* pixels = spu_web_mlaa_pixels(spu, rows[row]);
		const auto* below = spu_web_mlaa_pixels(spu, rows[row + 1]);
		// The scan only reads the next pixel and the next row. Both still
		// contain the original thresholds when processing from the start.
		auto* output = prediction ? (*prediction)[row].data() : reinterpret_cast<u32*>(spu._ptr<u8>(rows[row]));
		for (u32 x = 0; x < spu_mlaa_writable_width; x += 4)
		{
			const v128_t pixel = wasm_v128_load(pixels + x);
			const v128_t red = wasm_u32x4_shr(pixel, 24);
			const v128_t green = wasm_v128_and(wasm_u32x4_shr(pixel, 16), byte_mask);
			const v128_t blue = wasm_v128_and(wasm_u32x4_shr(pixel, 8), byte_mask);
			const v128_t intensity = wasm_u32x4_shr(wasm_i32x4_add(wasm_i32x4_add(red, green), blue), 4);
			const v128_t horizontal = wasm_v128_and(edge_mask(pixel, wasm_v128_load(pixels + x + 1)), wasm_i32x4_splat(0x40));
			const v128_t vertical = wasm_v128_and(edge_mask(pixel, wasm_v128_load(below + x)), wasm_i32x4_splat(0x80));
			const v128_t flags = wasm_v128_or(intensity, wasm_v128_or(horizontal, vertical));
			wasm_v128_store(output + x, wasm_v128_or(wasm_v128_and(pixel, rgb_mask), flags));
		}
	}
}

static bool spu_web_mlaa_step(spu_thread& spu, spu_web_mlaa_mode mode)
{
	struct pending_verification
	{
		u32 id = 0;
		u32 sp = 0;
		spu_mlaa_rows rows;
		spu_mlaa_edges edges;
		std::array<std::array<u8, spu_mlaa_width>, 5> thresholds;
	};
	static thread_local pending_verification pending;

	if (mode == spu_web_mlaa_mode::verify && spu.pc == spu_mlaa_return &&
		pending.id == spu.id && pending.sp == spu.gpr[1]._u32[3])
	{
		pending.id = 0;
		for (u32 row = 0; row < pending.edges.size(); ++row)
		{
			const auto* pixels = spu_web_mlaa_pixels(spu, pending.rows[row]);
			const auto mismatch = std::mismatch(pending.edges[row].cbegin(), pending.edges[row].cend(), pixels).first;
			if (mismatch != pending.edges[row].cend())
			{
				if (g_spu_web_mlaa_mismatches++ < 4)
				{
					const usz x = mismatch - pending.edges[row].cbegin();
					std::fprintf(stderr, "RPCS3 Web MLAA edge HLE mismatch: row=%u x=%zu predicted=%08x actual=%08x pixels=%08x,%08x,%08x\n",
						row, x, *mismatch, pixels[x], (pixels[x] & 0xffffff00u) | pending.thresholds[row][x],
						(pixels[x + 1] & 0xffffff00u) | pending.thresholds[row][x + 1],
						(spu_web_mlaa_pixels(spu, pending.rows[row + 1])[x] & 0xffffff00u) | pending.thresholds[row + 1][x]);
				}
				return false;
			}
		}
		spu_web_note_mlaa_verified(spu_web_mlaa_stage::edges);
		return false;
	}
	if (spu.pc != spu_mlaa_entry || (mode != spu_web_mlaa_mode::verify && spu.interrupts_enabled) ||
		!spu_web_mlaa_match(spu, pending.rows))
		return false;

	if (mode == spu_web_mlaa_mode::verify)
	{
		spu_web_mlaa_classify(spu, pending.rows, &pending.edges);
		pending.id = spu.id;
		pending.sp = spu.gpr[1]._u32[3];
		for (u32 row = 0; row < pending.rows.size(); ++row)
		{
			const auto* pixels = spu_web_mlaa_pixels(spu, pending.rows[row]);
			for (u32 x = 0; x < spu_mlaa_width; ++x)
				pending.thresholds[row][x] = static_cast<u8>(pixels[x]);
		}
		return false;
	}

	if (!rpcs3_web_gpu_mlaa_active())
		spu_web_mlaa_classify(spu, pending.rows, nullptr);
	spu.pc = spu_mlaa_return;
	spu_web_note_mlaa_dispatch(spu);
	return true;
}

static constexpr u32 spu_mlaa_run_entry = 0x7820;
static constexpr u32 spu_mlaa_run_return = 0x4050;

struct spu_mlaa_run_args
{
	u32 width;
	u32 mask;
	std::array<u32, 4> rows;
	std::array<u32, 4> lists;
	std::array<u32, 4> copies;
};

static bool spu_web_mlaa_run_match(const spu_thread& spu, spu_mlaa_run_args& args)
{
	args.width = spu.gpr[15]._u32[3];
	args.mask = spu.gpr[16]._u32[3];
	if ((args.width != 720 && args.width != 1280) || (args.mask != 0x80000000u && args.mask != 0x40000000u) ||
		spu.gpr[0]._u32[3] != spu_mlaa_run_return)
		return false;

	std::array<std::pair<u32, u32>, 12> ranges;
	usz count = 0;
	const auto accept = [&](u32 address, u32 bytes)
	{
		if ((address & 15) || address < 0xc000 || address > 0x2c8c0 - bytes)
			return false;
		for (usz i = 0; i < count; ++i)
			if (address < ranges[i].second && ranges[i].first < address + bytes)
				return false;
		ranges[count++] = {address, address + bytes};
		return true;
	};
	for (u32 row = 0; row < 4; ++row)
	{
		args.rows[row] = spu.gpr[3 + row]._u32[3];
		args.lists[row] = spu.gpr[7 + row]._u32[3];
		args.copies[row] = spu.gpr[11 + row]._u32[3];
		if (!accept(args.rows[row], args.width * 4) || !accept(args.copies[row], args.width * 4) ||
			!accept(args.lists[row], args.width * 8))
			return false;
	}

	// Match the SDK scanner and the caller that consumes its returned list ends.
	static constexpr std::array<u8, 20> expected{
		0xbf, 0xae, 0x1a, 0xd4, 0x4d, 0x64, 0xe1, 0x52, 0x11, 0x35,
		0x50, 0xe2, 0x78, 0x17, 0xb5, 0x51, 0xeb, 0xa9, 0x91, 0x35,
	};
	return spu_web_mlaa_matches_code<spu_mlaa_run_entry, 0x7c00, 0x4000, 0x40c0>(spu, expected);
}

template <typename Write, typename WriteQuad>
static u32 spu_web_mlaa_scan_row(const spu_mlaa_run_args& args, u32 row, const u32* pixels, Write write, WriteQuad write_quad)
{
	u32 run_start = 0;
	u32 list = args.lists[row];
	const u32 pixel_mask = std::byteswap(args.mask);
	const auto mask = wasm_i32x4_splat(pixel_mask);
	for (u32 x = 0; x < args.width; x += 4)
	{
		const auto quad = wasm_v128_load(pixels + x);
		if (!wasm_v128_any_true(wasm_v128_and(quad, mask)))
		{
			write_quad(x, quad, wasm_v128_or(quad, wasm_i32x4_splat(-65536)));
			run_start = x + 4;
			continue;
		}
		for (u32 i = x; i < x + 4; ++i)
		{
			const u32 pixel = std::byteswap(pixels[i]);
			u32 distance = 0xffff;
			if (pixels[i] & pixel_mask)
			{
				distance = i - run_start;
				if (i + 1 == args.width || !(pixels[i + 1] & pixel_mask))
				{
					write(list + row * 4, (run_start << 18) | distance);
					list += 16;
				}
			}
			else
			{
				run_start = i + 1;
			}
			write(args.rows[row] + i * 4, (pixel & 0xffff0000u) | distance);
			write(args.copies[row] + i * 4, pixel);
		}
	}
	return list;
}

static bool spu_web_mlaa_run_step(spu_thread& spu, spu_web_mlaa_mode mode)
{
	struct prediction
	{
		u32 id = 0;
		u32 sp = 0;
		spu_mlaa_run_args args;
		std::array<std::array<u32, 1280>, 4> input;
	};
	static thread_local prediction pending;
	if (mode == spu_web_mlaa_mode::verify && spu.pc == spu_mlaa_run_return && pending.id == spu.id && pending.sp == spu.gpr[1]._u32[3])
	{
		pending.id = 0;
		bool matches = true;
		for (u32 row = 0; row < 4; ++row)
		{
			const auto check = [&](u32 address, u32 value) { matches &= (+spu._ref<be_t<u32>>(address) == value); };
			const auto check_quad = [&](u32 x, v128_t color, v128_t distance)
			{
				const auto actual_color = wasm_v128_load(spu._ptr<u8>(pending.args.copies[row] + x * 4));
				const auto actual_distance = wasm_v128_load(spu._ptr<u8>(pending.args.rows[row] + x * 4));
				matches &= !wasm_v128_any_true(wasm_v128_or(wasm_v128_xor(color, actual_color), wasm_v128_xor(distance, actual_distance)));
			};
			const u32 end = spu_web_mlaa_scan_row(pending.args, row, pending.input[row].data(), check, check_quad);
			matches &= (spu.gpr[3]._u32[3 - row] == end);
		}
		if (matches)
			spu_web_note_mlaa_verified(spu_web_mlaa_stage::runs);
		else if (g_spu_web_mlaa_mismatches++ < 4)
			std::fprintf(stderr, "RPCS3 Web MLAA run HLE mismatch: width=%u mask=%08x\n", pending.args.width, pending.args.mask);
		return false;
	}
	if (spu.pc != spu_mlaa_run_entry || (mode != spu_web_mlaa_mode::verify && spu.interrupts_enabled) ||
		!spu_web_mlaa_run_match(spu, pending.args))
		return false;

	if (mode != spu_web_mlaa_mode::verify && rpcs3_web_gpu_mlaa_active())
	{
		for (u32 row = 0; row < 4; ++row)
			spu.gpr[3]._u32[3 - row] = pending.args.lists[row];
		spu.pc = spu_mlaa_run_return;
		spu_web_note_mlaa_dispatch(spu);
		return true;
	}

	for (u32 row = 0; row < 4; ++row)
	{
		const auto* pixels = spu_web_mlaa_pixels(spu, pending.args.rows[row]);
		if (mode == spu_web_mlaa_mode::verify)
		{
			std::memcpy(pending.input[row].data(), pixels, pending.args.width * sizeof(u32));
		}
		else
		{
			const auto write = [&](u32 address, u32 value) { spu._ref<be_t<u32>>(address) = value; };
			const auto write_quad = [&](u32 x, v128_t color, v128_t distance)
			{
				wasm_v128_store(spu._ptr<u8>(pending.args.copies[row] + x * 4), color);
				wasm_v128_store(spu._ptr<u8>(pending.args.rows[row] + x * 4), distance);
			};
			spu.gpr[3]._u32[3 - row] = spu_web_mlaa_scan_row(pending.args, row, pixels, write, write_quad);
		}
	}
	if (mode == spu_web_mlaa_mode::verify)
	{
		pending.id = spu.id;
		pending.sp = spu.gpr[1]._u32[3];
		return false;
	}
	spu.pc = spu_mlaa_run_return;
	spu_web_note_mlaa_dispatch(spu);
	return true;
}

static constexpr u32 spu_mlaa_compact_entry = 0x76b0;
static constexpr u32 spu_mlaa_compact_return = 0x46a8;
static constexpr u32 spu_mlaa_pair_address = 0x2c8e0;
static constexpr u32 spu_mlaa_span_capacity = 1280;

// Pair records and the two interleaved span lists share a local-store area.
// Read input backwards and preserve the SDK's writes to uncommitted slots.
static v128 spu_web_mlaa_compact_spans(be_t<u32>* data, u32 count, u32 row_a, u32 row_b)
{
	u32 primary = 0;
	u32 secondary = 0;
	const auto swap_words = [](v128_t words)
	{
		return wasm_i8x16_shuffle(words, words, 3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
	};
	const auto write = [&](u32 slot, u32 offset, u32 first, u32 last, u32 first_weight, u32 last_weight, u32 a, u32 b)
	{
		auto* span = data + (spu_mlaa_span_capacity - 1 - slot) * 8 + offset;
		const auto words = wasm_i32x4_make((first << 16) | last, (first_weight << 16) | last_weight, a, b);
		wasm_v128_store(span, swap_words(words));
	};
	const auto valid = [](u32 first, u32 last) { return first <= last && last != 0xffff; };
	while (count)
	{
		const auto pair = swap_words(wasm_v128_load(data + (--count) * 4));
		const u32 ab = wasm_u32x4_extract_lane(pair, 0), cd = wasm_u32x4_extract_lane(pair, 1);
		const u32 weights_ab = wasm_u32x4_extract_lane(pair, 2), weights_cd = wasm_u32x4_extract_lane(pair, 3);
		const u32 a = ab >> 16, b = ab & 0xffff, c = cd >> 16, d = cd & 0xffff;
		const u32 wa = weights_ab >> 16, wb = weights_ab & 0xffff;
		const u32 wc = weights_cd >> 16, wd = weights_cd & 0xffff;
		const bool cross_a = valid(a, d), cross_b = valid(c, b);
		const bool single_row = !cross_a && !cross_b;
		write(primary, 0, a, d, wa, wd, row_a, row_b);
		write(secondary, 4, a, b, wa, wb, row_a, row_b);
		primary += cross_a;
		secondary += single_row && valid(a, b);
		write(primary, 0, c, b, wc, wb, row_b, row_a);
		write(secondary, 4, c, d, wc, wd, row_b, row_a);
		primary += cross_b;
		secondary += single_row && valid(c, d);
	}
	return v128::from32r(primary, secondary, 0, 0);
}

static bool spu_web_mlaa_compact_step(spu_thread& spu, bool verify)
{
	struct prediction
	{
		u32 id = 0;
		u32 sp = 0;
		v128 result;
		std::array<be_t<u32>, spu_mlaa_span_capacity * 8> data;
	};
	static thread_local prediction pending;
	if (verify && spu.pc == spu_mlaa_compact_return &&
		pending.id == spu.id && pending.sp == spu.gpr[1]._u32[3])
	{
		pending.id = 0;
		if (pending.result == spu.gpr[3] && std::memcmp(pending.data.data(), spu._ptr<u8>(spu_mlaa_pair_address), sizeof(pending.data)) == 0)
			spu_web_note_mlaa_verified(spu_web_mlaa_stage::compact);
		else if (g_spu_web_mlaa_mismatches++ < 4)
			std::fprintf(stderr, "RPCS3 Web MLAA span compaction HLE mismatch\n");
		return false;
	}
	if (spu.pc != spu_mlaa_compact_entry || (!verify && spu.interrupts_enabled) ||
		spu.gpr[0]._u32[3] != spu_mlaa_compact_return || spu.gpr[3]._u32[3] != spu_mlaa_pair_address ||
		spu.gpr[7]._u32[3] != spu_mlaa_span_capacity)
		return false;
	const u32 count = spu.gpr[4]._u32[3];
	if (!count || count > spu_mlaa_span_capacity / 2)
		return false;
	static constexpr std::array<u8, 20> expected{
		0x07, 0x04, 0x74, 0x83, 0xbf, 0x79, 0xd7, 0xbd, 0x24, 0x14,
		0xec, 0x53, 0xfb, 0xce, 0x20, 0xc1, 0xdc, 0x8c, 0x23, 0x1f,
	};
	if (!spu_web_mlaa_matches_code<spu_mlaa_compact_entry, 0x7814, 0x4634, 0x470c, 0xb5f0, 0x1f0>(spu, expected))
		return false;
	auto* data = spu._ptr<be_t<u32>>(spu_mlaa_pair_address);
	const u32 row_a = spu.gpr[5]._u32[3], row_b = spu.gpr[6]._u32[3];
	if (verify)
	{
		std::memcpy(pending.data.data(), data, sizeof(pending.data));
		pending.result = spu_web_mlaa_compact_spans(pending.data.data(), count, row_a, row_b);
		pending.id = spu.id;
		pending.sp = spu.gpr[1]._u32[3];
		return false;
	}
	spu.gpr[3] = rpcs3_web_gpu_mlaa_active()
		? v128::from32r(0, 0, 0, 0)
		: spu_web_mlaa_compact_spans(data, count, row_a, row_b);
	spu.pc = spu_mlaa_compact_return;
	spu_web_note_mlaa_dispatch(spu);
	return true;
}

static constexpr u32 spu_mlaa_transpose_entry = 0xa030;
static constexpr std::array<u32, 4> spu_mlaa_transpose_returns{0x9d00, 0x9db0, 0x9e98, 0x9f30};

static bool spu_web_mlaa_transpose_step(spu_thread& spu, bool verify)
{
	constexpr u32 size = 128;
	constexpr u32 stride = size * sizeof(u32);
	struct pending_verification
	{
		u32 id = 0;
		u32 sp = 0;
		u32 return_pc = 0;
		u32 destination = 0;
		std::array<u8, size * stride> tile;
	};
	static thread_local pending_verification pending;
	if (verify && spu.pc == pending.return_pc && pending.id == spu.id && pending.sp == spu.gpr[1]._u32[3])
	{
		pending.id = 0;
		if (std::memcmp(pending.tile.data(), spu._ptr<u8>(pending.destination), sizeof(pending.tile)) == 0)
			spu_web_note_mlaa_verified(spu_web_mlaa_stage::transpose);
		else if (g_spu_web_mlaa_mismatches++ < 4)
			std::fprintf(stderr, "RPCS3 Web MLAA transpose HLE mismatch\n");
		return false;
	}
	const u32 return_pc = spu.gpr[0]._u32[3];
	const u32 source = spu.gpr[3]._u32[3];
	const u32 destination = spu.gpr[4]._u32[3];
	const auto is_tile = [](u32 address) { return address == 0xc000 || address == 0x1c000 || address == 0x2c000; };
	if (spu.pc != spu_mlaa_transpose_entry || (!verify && spu.interrupts_enabled) ||
		std::ranges::find(spu_mlaa_transpose_returns, return_pc) == spu_mlaa_transpose_returns.end() ||
		!is_tile(source) || !is_tile(destination) || source == destination || spu.gpr[5]._u32[3] != size ||
		+spu._ref<be_t<u32>>(spu_mlaa_transpose_entry) != 0x0f608287)
		return false;
	static constexpr std::array<u8, 20> expected{
		0xbb, 0x6d, 0x29, 0x61, 0x30, 0xb2, 0xf4, 0x48, 0xcf, 0x82,
		0xf9, 0x50, 0xad, 0xbd, 0x7c, 0xb9, 0x79, 0xa0, 0x91, 0x11,
	};
	if (!spu_web_mlaa_matches_code<spu_mlaa_transpose_entry, 0xa12c, 0x95a8, 0xa030, 0xb7e0, 0x70>(spu, expected))
		return false;
	if (!verify && rpcs3_web_gpu_mlaa_active())
	{
		spu.pc = return_pc;
		spu_web_note_mlaa_dispatch(spu);
		return true;
	}
	const auto* src = spu._ptr<u8>(source);
	auto* dst = verify ? pending.tile.data() : spu._ptr<u8>(destination);
	for (u32 y = 0; y < size; y += 4)
	{
		for (u32 x = 0; x < size; x += 4)
		{
			const auto* rows = src + y * stride + x * sizeof(u32);
			const auto a = wasm_v128_load(rows);
			const auto b = wasm_v128_load(rows + stride);
			const auto c = wasm_v128_load(rows + 2 * stride);
			const auto d = wasm_v128_load(rows + 3 * stride);
			const auto ab01 = wasm_i32x4_shuffle(a, b, 0, 4, 1, 5);
			const auto ab23 = wasm_i32x4_shuffle(a, b, 2, 6, 3, 7);
			const auto cd01 = wasm_i32x4_shuffle(c, d, 0, 4, 1, 5);
			const auto cd23 = wasm_i32x4_shuffle(c, d, 2, 6, 3, 7);
			auto* columns = dst + x * stride + y * sizeof(u32);
			wasm_v128_store(columns, wasm_i32x4_shuffle(ab01, cd01, 0, 1, 4, 5));
			wasm_v128_store(columns + stride, wasm_i32x4_shuffle(ab01, cd01, 2, 3, 6, 7));
			wasm_v128_store(columns + 2 * stride, wasm_i32x4_shuffle(ab23, cd23, 0, 1, 4, 5));
			wasm_v128_store(columns + 3 * stride, wasm_i32x4_shuffle(ab23, cd23, 2, 3, 6, 7));
		}
	}
	if (verify)
	{
		pending.id = spu.id;
		pending.sp = spu.gpr[1]._u32[3];
		pending.return_pc = return_pc;
		pending.destination = destination;
		return false;
	}
	spu.pc = return_pc;
	spu_web_note_mlaa_dispatch(spu);
	return true;
}

static void spu_web_mlaa_aot_edges(spu_thread* spu, u8*, u64)
{
	const auto mode = g_spu_web_mlaa_mode.load();
	if ((mode == spu_web_mlaa_mode::hle || mode == spu_web_mlaa_mode::hle_edges || mode == spu_web_mlaa_mode::hle_without_transpose)
		&& spu_web_mlaa_step(*spu, mode))
	{
		return;
	}
	spu->block_failure++;
}

static void spu_web_mlaa_aot_runs(spu_thread* spu, u8*, u64)
{
	const auto mode = g_spu_web_mlaa_mode.load();
	if ((mode == spu_web_mlaa_mode::hle || mode == spu_web_mlaa_mode::hle_runs || mode == spu_web_mlaa_mode::hle_without_transpose)
		&& spu_web_mlaa_run_step(*spu, mode))
	{
		return;
	}
	spu->block_failure++;
}

static void spu_web_mlaa_aot_compact(spu_thread* spu, u8*, u64)
{
	const auto mode = g_spu_web_mlaa_mode.load();
	if ((mode == spu_web_mlaa_mode::hle || mode == spu_web_mlaa_mode::hle_compact || mode == spu_web_mlaa_mode::hle_without_transpose)
		&& spu_web_mlaa_compact_step(*spu, false))
	{
		return;
	}
	spu->block_failure++;
}

static void spu_web_mlaa_aot_transpose(spu_thread* spu, u8*, u64)
{
	const auto mode = g_spu_web_mlaa_mode.load();
	if ((mode == spu_web_mlaa_mode::hle || mode == spu_web_mlaa_mode::hle_transpose)
		&& spu_web_mlaa_transpose_step(*spu, false))
	{
		return;
	}
	spu->block_failure++;
}

extern void spu_web_aot_register_front(const u32* pairs, u32 count);

extern "C" void spu_web_register_mlaa_aot_hooks()
{
	const u32 pairs[8] = {
		spu_mlaa_entry, static_cast<u32>(reinterpret_cast<uptr>(&spu_web_mlaa_aot_edges)),
		spu_mlaa_run_entry, static_cast<u32>(reinterpret_cast<uptr>(&spu_web_mlaa_aot_runs)),
		spu_mlaa_compact_entry, static_cast<u32>(reinterpret_cast<uptr>(&spu_web_mlaa_aot_compact)),
		spu_mlaa_transpose_entry, static_cast<u32>(reinterpret_cast<uptr>(&spu_web_mlaa_aot_transpose)),
	};
	spu_web_aot_register_front(pairs, 4u);
}

static std::unordered_set<u64> g_spu_web_wgsl_entries;
static std::array<u32, SPU_CHAIN_CACHE_SLOTS / 32> g_spu_web_dispatch_boundaries{};
static atomic_t<u32> g_spu_web_wgsl_dispatches{0};
static atomic_t<u32> g_spu_web_wgsl_regions{0};
static atomic_t<u64> g_spu_web_wgsl_instructions{0};

static bool spu_web_is_dispatch_boundary(u32 pc)
{
	const u32 word = (pc & 0x3fffc) >> 2;
	return g_spu_web_dispatch_boundaries[word >> 5] & (1u << (word & 31));
}

static void spu_web_refresh_dispatch_boundaries()
{
	g_spu_web_dispatch_boundaries.fill(0);
	const auto mark = [](u32 pc)
	{
		const u32 word = pc >> 2;
		g_spu_web_dispatch_boundaries[word >> 5] |= 1u << (word & 31);
	};
	for (const u64 entry : g_spu_web_wgsl_entries)
		mark(static_cast<u32>(entry >> 32));

	const auto mode = g_spu_web_mlaa_mode.load();
	const bool combined_hle = mode == spu_web_mlaa_mode::hle || mode == spu_web_mlaa_mode::hle_without_transpose;
	if (combined_hle || mode == spu_web_mlaa_mode::hle_edges || mode == spu_web_mlaa_mode::verify)
		mark(spu_mlaa_entry);
	if (combined_hle || mode == spu_web_mlaa_mode::hle_runs || mode == spu_web_mlaa_mode::verify)
		mark(spu_mlaa_run_entry);
	if (combined_hle || mode == spu_web_mlaa_mode::hle_compact || mode == spu_web_mlaa_mode::verify || mode == spu_web_mlaa_mode::verify_compact)
		mark(spu_mlaa_compact_entry);
	if (mode == spu_web_mlaa_mode::verify)
	{
		mark(spu_mlaa_return);
		mark(spu_mlaa_run_return);
	}
	if (mode == spu_web_mlaa_mode::verify || mode == spu_web_mlaa_mode::verify_compact)
		mark(spu_mlaa_compact_return);
	if (mode == spu_web_mlaa_mode::hle || mode == spu_web_mlaa_mode::verify_transpose || mode == spu_web_mlaa_mode::hle_transpose)
		mark(spu_mlaa_transpose_entry);
	if (mode == spu_web_mlaa_mode::verify_transpose)
		for (const u32 pc : spu_mlaa_transpose_returns)
			mark(pc);
}

extern "C" EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_dispatch_boundaries()
{
	return static_cast<u32>(reinterpret_cast<uptr>(g_spu_web_dispatch_boundaries.data()));
}

extern void spu_web_wgsl_register(const u32* pairs, u32 count)
{
	g_spu_web_wgsl_entries.clear();
	g_spu_web_wgsl_dispatches = 0;
	g_spu_web_wgsl_regions = 0;
	g_spu_web_wgsl_instructions = 0;
	for (u32 i = 0; i < count; i++)
	{
		const u32 pc = pairs[i * 2];
		if (pc >= SPU_LS_SIZE || (pc & 3)) continue;
		g_spu_web_wgsl_entries.emplace((u64{pc} << 32) | pairs[i * 2 + 1]);
	}
	spu_web_refresh_dispatch_boundaries();
}

extern u32 spu_web_wgsl_dispatch_count()
{
	return +g_spu_web_wgsl_dispatches;
}

extern u32 spu_web_wgsl_region_count()
{
	return +g_spu_web_wgsl_regions;
}

extern u64 spu_web_wgsl_instruction_count()
{
	return +g_spu_web_wgsl_instructions;
}

EM_ASYNC_JS(u32, spu_web_wgsl_dispatch, (u32 pc, v128* gpr, const u8* ls, int verify_exit), {
	const load = self.__rpcs3SpuWgslLoad;
	if (!load) return 0xffffffff;
	try {
		const dispatch = await (self.__rpcs3SpuWgslDispatch ??= import(load.runtimeUrl)
			.then((runtime) => {
				const run = runtime.createSpuWgslDispatcher(load.entries);
				self.__rpcs3SpuWgslFinish = run.finish;
				return run;
			}));
		return await dispatch(() => wasmMemory, pc, gpr >>> 0, ls >>> 0, true, !!verify_exit);
	} catch (_) {
		return 0xffffffff;
	}
});

EM_JS(void, spu_web_wgsl_finish, (int accepted), {
	self.__rpcs3SpuWgslFinish?.(!!accepted);
});
#endif

// Compiled SPU blocks in the browser's wasm function table (the LLVM translator's entry signature).
// A block verifies its own program against local store at entry and returns through spu_dispatch
// when it does not match, so the browser needs only (entry address, table index) per program.
using spu_web_aot_func_t = void (*)(spu_thread*, u8*, u64);

struct spu_web_aot_list
{
	u32 count;
	u32 indices[1]; // count entries
};

// Per local-store word: immutable candidate lists published by the module thread, read by SPU threads
static std::array<atomic_t<spu_web_aot_list*>, SPU_LS_SIZE / 4> g_spu_web_aot_lists{};
static atomic_t<u32> g_spu_web_aot_list_epoch{1};
// Dispatch statistics are sharded by SPU ordinal and summed by the reporting thread.
struct alignas(128) spu_web_dispatch_stats
{
	atomic_t<u64> dispatches{0};
	atomic_t<u64> fallbacks{0};
	atomic_t<u64> attempts{0}, rejected{0}, table_syncs{0}, interpreted{0}, same_pc{0};
	atomic_t<u64> cache_cold{0}, cache_generation_misses{0}, cache_hits{0}, cache_rejections{0};
	atomic_t<u64> chain_calls{0}, chain_blocks{0}, region_calls{0}, region_blocks{0}, fused_blocks{0};
	std::atomic<u64> chain_peer_handoffs{0};
	std::atomic<u64> chain_peer_span_hits{0};
	std::array<std::atomic<u64>, SPU_CHAIN_WGSL + 1> chain_exits{};
	atomic_t<u64> wgsl_attempts{0}, wgsl_interrupt_skips{0};
	atomic_t<u64> wgsl_wait_us{0}, wgsl_rejected{0}, wgsl_rollbacks{0};
	// Diagnostic-only writers use atomic keys/counts. Slots never change identity,
	// so live readers cannot attribute a count to a recycled edge.
	struct edge { atomic_t<u64> key{0}, count{0}; };
	std::array<edge, SPU_CHAIN_EDGE_STORAGE> edges{};
	std::array<std::array<atomic_t<u64>, 5>, 2> dma_copy_sizes{};
	std::array<atomic_t<u64>, 2> dma_full_lines{};
	std::array<atomic_t<u64>, 2> dma_partial_lines{};
	std::array<atomic_t<u64>, 2> dma_reservation_slow_paths{};
	atomic_t<u64> dma_locked_list_batches{0};
};

static std::array<spu_web_dispatch_stats, 8> g_spu_web_stats{};
static thread_local u32 s_spu_web_pending_dispatches = 0;

static void spu_web_flush_dispatches(u32 index)
{
	if (s_spu_web_pending_dispatches)
	{
		g_spu_web_stats[index % g_spu_web_stats.size()].dispatches += std::exchange(s_spu_web_pending_dispatches, 0);
	}
}

static atomic_t<bool> g_spu_web_dispatch_profile{false};
static constexpr bool g_spu_web_cache_profile_enabled = false;
static atomic_t<bool> g_spu_web_dispatch_cache{true};
static atomic_t<bool> g_spu_web_execution_slices{true};
static atomic_t<bool> g_spu_web_single_block{false};
#ifdef RPCS3_WEB_JSPI
extern "C" EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_spu_single_block(u32 enabled)
{
	g_spu_web_single_block.release(enabled != 0);
}
#endif

struct spu_web_chain_span { u32 begin, end, runner, profile_runner, wgsl_runner; const u32* region_runners; bool region_handoff; };
static std::array<spu_web_chain_span, 64> g_spu_web_chain_spans{};
static atomic_t<u32> g_spu_web_chain_span_count{0};

// Called by the module thread before boot, after reserving all worker aliases.
// Published entries are immutable; workers never observe a partially written span.
static bool spu_web_register_chain_span_with_regions(u32 begin, u32 end, u32 runner, u32 profile_runner, const u32* region_runners, bool region_handoff, u32 wgsl_runner = 0)
{
	const u32 count = g_spu_web_chain_span_count.load();
	if (!begin || end <= begin || !runner || (runner >= begin && runner < end) || count >= g_spu_web_chain_spans.size()) return false;
	if (profile_runner && (profile_runner == runner || (profile_runner >= begin && profile_runner < end))) return false;
	if (wgsl_runner && (wgsl_runner == runner || wgsl_runner == profile_runner || (wgsl_runner >= begin && wgsl_runner < end))) return false;
	for (u32 i = 0; i < count; ++i)
		if (begin < g_spu_web_chain_spans[i].end && end > g_spu_web_chain_spans[i].begin) return false;
	g_spu_web_chain_spans[count] = {begin, end, runner, profile_runner, wgsl_runner, region_runners, region_handoff};
	g_spu_web_chain_span_count.release(count + 1);
	return true;
}

bool spu_web_register_chain_span_v3(u32 begin, u32 end, u32 runner, u32 profile_runner, const u32* region_runners)
{
	return spu_web_register_chain_span_with_regions(begin, end, runner, profile_runner, region_runners, false);
}

bool spu_web_register_chain_span_v5(u32 begin, u32 end, u32 runner, u32 profile_runner, const u32* region_runners)
{
	return spu_web_register_chain_span_with_regions(begin, end, runner, profile_runner, region_runners, true);
}

bool spu_web_register_chain_span_wgsl(u32 begin, u32 end, u32 runner, u32 profile_runner, const u32* region_runners, bool region_handoff, u32 wgsl_runner)
{
	return spu_web_register_chain_span_with_regions(begin, end, runner, profile_runner, region_runners, region_handoff, wgsl_runner);
}

bool spu_web_register_chain_span_v2(u32 begin, u32 end, u32 runner, u32 profile_runner)
{
	return spu_web_register_chain_span_v3(begin, end, runner, profile_runner, nullptr);
}

bool spu_web_register_chain_span(u32 begin, u32 end, u32 runner)
{
	return spu_web_register_chain_span_v2(begin, end, runner, 0);
}

std::string spu_web_chain_edge_report()
{
	std::string report = R"({"schemaVersion":1,"sampling":"LCG-selected chains, probability 1/1024; verified internal transitions only","spans":[)";
	for (u32 i = 0; i < g_spu_web_chain_span_count.load(); ++i)
	{
		const auto& span = g_spu_web_chain_spans[i];
		fmt::append(report, R"(%s{"begin":%u,"end":%u})", i ? "," : "", span.begin, span.end);
	}
	report += R"(],"edges":[)";
	bool first = true;
	u64 dropped = 0;
	for (const auto& stats : g_spu_web_stats)
	{
		for (u32 i = 0; i < SPU_CHAIN_EDGE_SLOTS; ++i)
		{
			const auto key = stats.edges[i].key.load();
			const auto count = stats.edges[i].count.load();
			if (!key || !count) continue;
			fmt::append(report, R"(%s[%u,%u,%u])", first ? "" : ",", key >> 32, key & 0xffffffffu, count);
			first = false;
		}
		dropped += stats.edges[SPU_CHAIN_EDGE_SLOTS].count.load();
	}
	fmt::append(report, R"(],"dropped":%u})", dropped);
	return report;
}

void spu_web_execution_slices_enable(bool enabled)
{
	g_spu_web_execution_slices.store(enabled);
}

void spu_web_dispatch_cache_enable(bool enabled)
{
	g_spu_web_dispatch_cache.store(enabled);
}

void spu_web_dispatch_profile_enable()
{
	extern void ppu_web_profile_imports_enable();
	ppu_web_profile_imports_enable();
	g_spu_web_dispatch_profile.store(true);
}

#ifdef RPCS3_WEB_JSPI
static void spu_web_append_descriptor_timeline(std::string& report);
#endif

std::string spu_web_dispatch_profile_report()
{
	u64 attempts = 0, rejected = 0, syncs = 0, interpreted = 0, same_pc = 0, chain_calls = 0, chain_blocks = 0, region_calls = 0, region_blocks = 0;
	u64 fused_blocks = 0, wgsl_attempts = 0, wgsl_interrupt_skips = 0;
	u64 chain_peer_handoffs = 0;
	u64 chain_peer_span_hits = 0;
	u64 wgsl_wait_us = 0, wgsl_rejected = 0, wgsl_rollbacks = 0;
	std::array<u64, SPU_CHAIN_WGSL + 1> chain_exits{};
	for (const auto& slot : g_spu_web_stats)
	{
		attempts += slot.attempts.load();
		rejected += slot.rejected.load();
		syncs += slot.table_syncs.load();
		interpreted += slot.interpreted.load();
		same_pc += slot.same_pc.load();
		chain_calls += slot.chain_calls.load();
		chain_blocks += slot.chain_blocks.load();
		chain_peer_handoffs += slot.chain_peer_handoffs.load(std::memory_order_relaxed);
		chain_peer_span_hits += slot.chain_peer_span_hits.load(std::memory_order_relaxed);
		for (usz reason = 0; reason < chain_exits.size(); ++reason)
			chain_exits[reason] += slot.chain_exits[reason].load(std::memory_order_relaxed);
		region_calls += slot.region_calls.load();
		region_blocks += slot.region_blocks.load();
		fused_blocks += slot.fused_blocks.load();
		wgsl_attempts += slot.wgsl_attempts.load();
		wgsl_interrupt_skips += slot.wgsl_interrupt_skips.load();
		wgsl_wait_us += slot.wgsl_wait_us.load();
		wgsl_rejected += slot.wgsl_rejected.load();
		wgsl_rollbacks += slot.wgsl_rollbacks.load();
	}
	std::string report = fmt::format(R"({"attempts":%u,"rejected":%u,"tableSyncs":%u,"interpreted":%u,"samePcReturns":%u,"publicationInterval":1024)",
		attempts, rejected, syncs, interpreted, same_pc);
	fmt::append(report, R"(,"chainCalls":%u,"chainBlocks":%u,"regionCalls":%u,"regionBlocks":%u,"fusedBlocks":%u)",
		chain_calls, chain_blocks, region_calls, region_blocks, fused_blocks);
	fmt::append(report, R"(,"chainPeerHandoffs":%u,"chainPeerSpanHits":%u)", chain_peer_handoffs, chain_peer_span_hits);
	fmt::append(report, R"(,"chainExits":{"budget":%u,"rejected":%u,"samePc":%u,"state":%u,"miss":%u,"otherModule":%u,"resume":%u,"wgsl":%u})",
		chain_exits[SPU_CHAIN_BUDGET], chain_exits[SPU_CHAIN_REJECTED], chain_exits[SPU_CHAIN_INTERPRET], chain_exits[SPU_CHAIN_STATE],
		chain_exits[SPU_CHAIN_MISS], chain_exits[SPU_CHAIN_OTHER_MODULE], chain_exits[SPU_CHAIN_RESUME], chain_exits[SPU_CHAIN_WGSL]);
	fmt::append(report, R"(,"wgslAttempts":%u,"wgslInterruptSkips":%u)", wgsl_attempts, wgsl_interrupt_skips);
	extern void ppu_web_append_import_profile(std::string&);
	ppu_web_append_import_profile(report);
	fmt::append(report, R"(,"wgslWaitUs":%u,"wgslRejected":%u,"wgslRollbacks":%u)", wgsl_wait_us, wgsl_rejected, wgsl_rollbacks);
	fmt::append(report, R"(,"dmaCopySizes":{"upperBytes":[16,128,512,4096,16384],"get":[)");
	for (u32 direction = 0; direction < 2; ++direction)
	{
		if (direction) report += R"(],"put":[)";
		for (u32 bucket = 0; bucket < 5; ++bucket)
		{
			u64 count = 0;
			for (const auto& slot : g_spu_web_stats) count += slot.dma_copy_sizes[direction][bucket].load();
			fmt::append(report, "%s%u", bucket ? "," : "", count);
		}
	}
	report += "]}";
	std::array<u64, 2> full_lines{}, partial_lines{}, slow_paths{};
	u64 locked_list_batches = 0;
	for (const auto& slot : g_spu_web_stats)
	{
		locked_list_batches += slot.dma_locked_list_batches.load();
		for (u32 direction = 0; direction < 2; ++direction)
		{
			full_lines[direction] += slot.dma_full_lines[direction].load();
			partial_lines[direction] += slot.dma_partial_lines[direction].load();
			slow_paths[direction] += slot.dma_reservation_slow_paths[direction].load();
		}
	}
	fmt::append(report, R"(,"dmaCopyLines":{"get":{"full":%u,"partial":%u},"put":{"full":%u,"partial":%u}})",
		full_lines[0], partial_lines[0], full_lines[1], partial_lines[1]);
	fmt::append(report, R"(,"dmaReservationSlowPaths":{"get":%u,"put":%u})", slow_paths[0], slow_paths[1]);
	fmt::append(report, R"(,"dmaLockedListBatches":%u)", locked_list_batches);
	if constexpr (g_spu_web_cache_profile_enabled)
	{
		u64 cold = 0, generation_misses = 0, hits = 0, cache_rejections = 0;
		for (const auto& slot : g_spu_web_stats)
		{
			cold += slot.cache_cold.load();
			generation_misses += slot.cache_generation_misses.load();
			hits += slot.cache_hits.load();
			cache_rejections += slot.cache_rejections.load();
		}
		fmt::append(report, R"(,"cacheCold":%u,"cacheGenerationMisses":%u,"cachePreferredHits":%u,"cachePreferredRejections":%u)",
			cold, generation_misses, hits, cache_rejections);
	}
#ifdef RPCS3_WEB_JSPI
	spu_web_append_descriptor_timeline(report);
#endif
	report += '}';
	return report;
}


u64 spu_web_aot_dispatch_count()
{
	u64 total = 0;
	for (const auto& slot : g_spu_web_stats) total += slot.dispatches.load();
	return total;
}

u64 spu_web_aot_fallback_count()
{
	u64 total = 0;
	for (const auto& slot : g_spu_web_stats) total += slot.fallbacks.load();
	return total;
}

// Misses at an unlisted block start before it is compiled (rpcs3_web_spu_set_hot_threshold).
// Default 1 = compile immediately before executing so SPU code never interprets while warming up.
atomic_t<u32> g_spu_web_hot_threshold{1};
atomic_t<bool> g_web_strict_aot{false};
atomic_t<bool> g_spu_web_allow_interp_fallback{false};
atomic_t<u32> g_spu_web_watch_ls_address{umax};
atomic_t<u32> g_spu_web_watch_dma_size{0};
static atomic_t<u32> g_spu_web_capture_dma_opcode{umax};
static atomic_t<u32> g_spu_web_capture_dma_state{0};
static atomic_t<u32> g_spu_web_capture_calls_to_skip{0};
static atomic_t<u32> g_spu_web_capture_call_owner{0};
static struct
{
	atomic_t<u32> address{umax};
	atomic_t<u32> value{0};
	atomic_t<u32> mask{umax};
	atomic_t<bool> changed{false};
} g_spu_web_capture_returns[2];

extern "C" EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_spu_capture_call_return_changed(u32 first, u32 second)
{
	g_spu_web_capture_returns[0].changed = first != 0;
	g_spu_web_capture_returns[1].changed = second != 0;
}

extern "C" EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_spu_capture_call_return(u32 address, u32 value, u32 mask)
{
	auto& filter = g_spu_web_capture_returns[0];
	filter.mask = mask;
	filter.value = value & mask;
	filter.address = address;
}

extern "C" EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_spu_capture_call_return2(u32 address, u32 value, u32 mask)
{
	auto& filter = g_spu_web_capture_returns[1];
	filter.mask = mask;
	filter.value = value & mask;
	filter.address = address;
}
struct spu_web_capture_call_filter
{
	atomic_t<u32> reg{umax};
	atomic_t<u32> value{0};
	atomic_t<u32> mask{umax};

	bool matches(const spu_thread& spu) const
	{
		const u32 index = reg.load();
		return index >= 128 || (spu.gpr[index]._u32[3] & mask.load()) == value.load();
	}

	void set(u32 index, u32 expected, u32 bits)
	{
		mask = bits;
		value = expected & bits;
		reg = index;
	}
};
static spu_web_capture_call_filter g_spu_web_capture_call_filters[2];
static atomic_t<u32> g_spu_web_capture_ls_register{umax};
static atomic_t<u32> g_spu_web_capture_ls_offset{0};
static atomic_t<u32> g_spu_web_capture_ls_word{0};
static atomic_t<u32> g_spu_web_capture_ls_mask{umax};
static atomic_t<u32> g_spu_web_capture_ls_indirect_offset{umax};
enum class spu_web_capture_mode : u32 { disabled, live, fault, entry, call, ls_write, event_wait };
static constexpr u32 spu_web_capture_waiting_for_return = 3;
static atomic_t<spu_web_capture_mode> g_spu_web_capture_mode{spu_web_capture_mode::disabled};
struct spu_web_dma_capture
{
	u32 lsa;
	u32 size;
	u32 ea;
	u32 watched_pc;
	std::array<u8, 2 * SPU_LS_SIZE> bytes;
	std::array<std::array<v128, 128>, 2> gprs;
	bool has_gprs;
	u32 thread_id;
	u32 return_pc;
	u32 entry_sp;
};
static spu_web_dma_capture g_spu_web_dma_capture{};

static bool spu_web_capture_local_store(const spu_thread& spu, u32 pc, u32 size, std::optional<u32> fault_ea = {})
{
	if (!g_spu_web_capture_dma_state.compare_and_swap_test(0, 1))
		return false;

	auto& capture = g_spu_web_dma_capture;
	capture.lsa = pc & ~(size - 1);
	capture.size = size;
	capture.ea = fault_ea.value_or(0);
	capture.watched_pc = pc;
	capture.thread_id = spu.id;
	std::memcpy(capture.bytes.data(), spu._ptr<u8>(capture.lsa), capture.size);
	capture.has_gprs = size == SPU_LS_SIZE;
	if (capture.has_gprs)
	{
		capture.gprs[0] = spu.gpr;
	}
	g_spu_web_capture_dma_state.release(2);
	return true;
}

bool rpcs3_web_mlaa_can_capture_spu();

bool spu_web_mlaa_capture_complete()
{
	// A call that has reached the upload without a matching return should
	// not claim this framebuffer or prevent the next attempt.
	while (true)
	{
		const u32 state = g_spu_web_capture_dma_state.load();
		if (state == 0 || state == 2)
			return state == 2;
		if (state == spu_web_capture_waiting_for_return &&
			g_spu_web_capture_dma_state.compare_and_swap_test(spu_web_capture_waiting_for_return, 0))
			return false;
		// Another worker is copying the entry or return snapshot.
		std::this_thread::yield();
	}
}

static void spu_web_capture_call(const spu_thread& spu, u32 pc)
{
	const auto state = g_spu_web_capture_dma_state.load();
	auto& capture = g_spu_web_dma_capture;
	if (state == spu_web_capture_waiting_for_return)
	{
		// Other SPUs must leave the pending capture available when its owner returns.
		if (g_spu_web_capture_call_owner.load() != spu.id)
			return;
		if (!g_spu_web_capture_dma_state.compare_and_swap_test(spu_web_capture_waiting_for_return, 1))
			return;
		if (capture.thread_id == spu.id && capture.return_pc == spu.pc && capture.entry_sp == spu.gpr[1]._u32[3])
		{
			for (const auto& filter : g_spu_web_capture_returns)
			{
				const u32 address = filter.address.load();
				if (address >= SPU_LS_SIZE)
					continue;
				const u32 mask = filter.mask.load();
				const u32 after = +spu._ref<be_t<u32>>(address) & mask;
				const bool changed = filter.changed.load();
				be_t<u32> before{};
				if (changed)
					std::memcpy(&before, capture.bytes.data() + address, sizeof(before));
				if (after != filter.value.load() || (changed && (+before & mask) == after))
				{
					g_spu_web_capture_dma_state.release(0);
					return;
				}
			}
			std::memcpy(capture.bytes.data() + SPU_LS_SIZE, spu._ptr<u8>(0), SPU_LS_SIZE);
			capture.gprs[1] = spu.gpr;
			g_spu_web_capture_dma_state.release(2);
		}
		else
		{
			g_spu_web_capture_dma_state.release(spu_web_capture_waiting_for_return);
		}
		return;
	}

	if (state != 0 || spu.pc != pc || !rpcs3_web_mlaa_can_capture_spu())
		return;

	const u32 opcode = g_spu_web_capture_dma_opcode.load();
	if (opcode == umax || +spu._ref<be_t<u32>>(pc) != opcode)
		return;
	if (!g_spu_web_capture_call_filters[0].matches(spu) || !g_spu_web_capture_call_filters[1].matches(spu))
		return;
	const u32 ls_reg = g_spu_web_capture_ls_register.load();
	if (ls_reg < 128)
	{
		u32 address = spu.gpr[ls_reg]._u32[3] + g_spu_web_capture_ls_offset.load();
		if (address >= SPU_LS_SIZE || (address & 3))
			return;
		const u32 indirect = g_spu_web_capture_ls_indirect_offset.load();
		if (indirect != umax)
		{
			const u32 pointer = +spu._ref<be_t<u32>>(address);
			if (pointer >= SPU_LS_SIZE)
				return;
			address = pointer + indirect;
			if (address >= SPU_LS_SIZE || (address & 3))
				return;
		}
		if ((+spu._ref<be_t<u32>>(address) & g_spu_web_capture_ls_mask.load()) != g_spu_web_capture_ls_word.load())
			return;
	}

	if (g_spu_web_capture_calls_to_skip.load() &&
		g_spu_web_capture_calls_to_skip.fetch_op([](u32& skip)
		{
			if (skip)
				--skip;
		}))
		return;

	const u32 return_pc = spu.gpr[0]._u32[3] & 0x3fffc;
	if (return_pc == pc || !g_spu_web_capture_dma_state.compare_and_swap_test(0, 1))
		return;

	capture.lsa = 0;
	capture.size = 2 * SPU_LS_SIZE;
	capture.ea = 0;
	capture.watched_pc = pc;
	capture.has_gprs = true;
	capture.thread_id = spu.id;
	capture.return_pc = return_pc;
	capture.entry_sp = spu.gpr[1]._u32[3];
	std::memcpy(capture.bytes.data(), spu._ptr<u8>(0), SPU_LS_SIZE);
	capture.gprs[0] = spu.gpr;
	g_spu_web_capture_call_owner = spu.id;
	g_spu_web_capture_dma_state.release(spu_web_capture_waiting_for_return);
}

extern "C" EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_spu_capture_call_register(u32 reg, u32 value, u32 mask)
{
	g_spu_web_capture_call_filters[0].set(reg, value, mask);
}

extern "C" EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_spu_capture_call_register2(u32 reg, u32 value, u32 mask)
{
	g_spu_web_capture_call_filters[1].set(reg, value, mask);
}

extern "C" EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_spu_capture_call_ls(u32 reg, u32 offset, u32 word)
{
	g_spu_web_capture_ls_offset = offset;
	g_spu_web_capture_ls_word = word;
	g_spu_web_capture_ls_mask = u32{umax};
	g_spu_web_capture_ls_indirect_offset = u32{umax};
	g_spu_web_capture_ls_register = reg;
}

extern "C" EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_spu_capture_call_ls_indirect(u32 reg, u32 offset, u32 word, u32 mask, u32 indirect_offset)
{
	g_spu_web_capture_ls_offset = offset;
	g_spu_web_capture_ls_word = word & mask;
	g_spu_web_capture_ls_mask = mask;
	g_spu_web_capture_ls_indirect_offset = indirect_offset;
	g_spu_web_capture_ls_register = reg;
}

void spu_web_set_dma_capture(u32 opcode, u32 mode)
{
	// The low byte is the capture mode. Call capture can skip matching invocations.
	g_spu_web_capture_calls_to_skip = mode >> 8;
	mode &= 0xff;
	g_spu_web_capture_dma_state = 0;
	g_spu_web_capture_mode = mode <= static_cast<u32>(spu_web_capture_mode::event_wait) ?
		static_cast<spu_web_capture_mode>(mode) : spu_web_capture_mode::disabled;
	g_spu_web_capture_dma_opcode = opcode;
}

u32 spu_web_dma_capture_address()
{
	static_assert(offsetof(spu_web_dma_capture, bytes) == 16);
	return g_spu_web_capture_dma_state.load() == 2 ? reinterpret_cast<uptr>(&g_spu_web_dma_capture) : 0;
}

extern "C" EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_spu_dma_capture_thread()
{
	return g_spu_web_capture_dma_state.load() == 2 ? g_spu_web_dma_capture.thread_id : 0;
}

u32 spu_web_dma_capture_gpr_address()
{
	if (g_spu_web_capture_dma_state.load() != 2 || !g_spu_web_dma_capture.has_gprs)
		return 0;
	return reinterpret_cast<uptr>(g_spu_web_dma_capture.gprs.data());
}

// Diagnosis: per-pc counts of dispatch attempts whose candidates all failed verification
// ("listed") and of interpreter iterations at pcs without compiled candidates ("unlisted").
atomic_t<u32> g_spu_web_fallback_histogram{0};
static atomic_t<u32> g_spu_web_fallback_listed[SPU_LS_SIZE / 4];
static atomic_t<u32> g_spu_web_fallback_unlisted[SPU_LS_SIZE / 4];
// First local-store words seen at a listed pc whose candidates all failed (diagnosis)
struct spu_web_fallback_sample { u32 pc; u32 words[8]; };
static shared_mutex g_spu_web_fallback_sample_mutex;
static std::vector<spu_web_fallback_sample> g_spu_web_fallback_samples;

static void spu_web_note_fallback_sample(spu_thread& spu)
{
	std::lock_guard lock(g_spu_web_fallback_sample_mutex);
	if (g_spu_web_fallback_samples.size() >= 4096) return;
	for (const auto& sample : g_spu_web_fallback_samples) if (sample.pc == spu.pc) return;
	spu_web_fallback_sample sample{spu.pc};
	for (u32 i = 0; i < 8; i++) sample.words[i] = spu._ref<be_t<u32>>((spu.pc + i * 4) & 0x3fffc);
	g_spu_web_fallback_samples.push_back(sample);
}

std::string spu_web_aot_fallback_report(u32 top)
{
	std::vector<std::pair<u32, u32>> listed, unlisted;
	for (u32 i = 0; i < SPU_LS_SIZE / 4; i++)
	{
		if (const u32 n = g_spu_web_fallback_listed[i].load()) listed.emplace_back(n, i * 4);
		if (const u32 n = g_spu_web_fallback_unlisted[i].load()) unlisted.emplace_back(n, i * 4);
	}
	const auto by_count = [](const auto& a, const auto& b) { return a.first > b.first; };
	std::sort(listed.begin(), listed.end(), by_count);
	std::sort(unlisted.begin(), unlisted.end(), by_count);
	std::string out;
	for (u32 i = 0; i < top && i < listed.size(); i++)
	{
		const auto list = g_spu_web_aot_lists[listed[i].second / 4].load();
		fmt::append(out, "listed pc=0x%05x count=%u candidates=%u ls=", listed[i].second, listed[i].first, list ? list->count : 0);
		{
			std::lock_guard lock(g_spu_web_fallback_sample_mutex);
			for (const auto& sample : g_spu_web_fallback_samples)
			{
				if (sample.pc != listed[i].second) continue;
				for (u32 w = 0; w < 8; w++) fmt::append(out, "%08x ", sample.words[w]);
			}
		}
		out += '\n';
	}
	for (u32 i = 0; i < top && i < unlisted.size(); i++)
	{
		fmt::append(out, "unlisted pc=0x%05x count=%u\n", unlisted[i].second, unlisted[i].first);
	}
	return out;
}
extern "C" int rpcs3_web_spu_aot_worker_ready();
extern void spu_web_record_miss(spu_thread& spu);
extern bool spu_web_try_compile(spu_thread& spu);
extern u32 spu_web_hot_count();
extern u32 spu_web_hot_table_base();
extern void spu_web_note_hot_dispatch(u32 slot, u32 thread_slot);
static atomic_t<u32> g_spu_web_hot_skipped{0};
extern "C" u32 rpcs3_web_spu_hot_sync();

static shared_mutex g_spu_web_aot_writer_mutex;

// (entry address, table index) pairs; several programs may start at one address
static void spu_web_aot_register_pairs(const u32* pairs, u32 count, bool front)
{
	std::lock_guard lock(g_spu_web_aot_writer_mutex);
	std::unordered_map<u32, std::vector<u32>> merged;

	for (u32 i = 0; i < count; i++)
	{
		const u32 addr = pairs[i * 2] & 0x3fffc;
		merged[addr].push_back(pairs[i * 2 + 1]);
	}

	for (auto& [addr, indices] : merged)
	{
		auto& slot = g_spu_web_aot_lists[addr / 4];

		if (const auto old = slot.load())
		{
			// New candidates go behind the existing ones, except optimizing-tier programs, which lead
			indices.insert(front ? indices.end() : indices.begin(), old->indices, old->indices + old->count);
		}

		const auto list = static_cast<spu_web_aot_list*>(std::malloc(sizeof(spu_web_aot_list) + indices.size() * sizeof(u32)));
		list->count = ::size32(indices);
		std::copy(indices.begin(), indices.end(), list->indices);
		slot.store(list); // copy-on-write; the old list stays valid for readers
	}
	g_spu_web_aot_list_epoch++;
}

extern void spu_web_aot_register(const u32* pairs, u32 count)
{
	spu_web_aot_register_pairs(pairs, count, false);
}

extern void spu_web_aot_register_front(const u32* pairs, u32 count)
{
	spu_web_aot_register_pairs(pairs, count, true);
}

extern void spu_web_aot_register_replace(u32 addr, u32 old_index, u32 new_index)
{
	std::lock_guard lock(g_spu_web_aot_writer_mutex);
	addr &= 0x3fffc;
	auto& slot = g_spu_web_aot_lists[addr / 4];
	std::vector<u32> indices;
	indices.push_back(new_index);
	if (const auto old = slot.load())
	{
		indices.reserve(old->count + 1);
		for (u32 i = 0; i < old->count; ++i)
		{
			const u32 idx = old->indices[i];
			if (idx != old_index && idx != new_index)
			{
				indices.push_back(idx);
			}
		}
	}
	const auto list = static_cast<spu_web_aot_list*>(std::malloc(sizeof(spu_web_aot_list) + indices.size() * sizeof(u32)));
	list->count = ::size32(indices);
	std::copy(indices.begin(), indices.end(), list->indices);
	slot.store(list);
	g_spu_web_aot_list_epoch++;
}

struct spu_web_aot_overlay
{
	std::array<u32, 4> signature;
	u32 extent;
	std::vector<std::pair<u32, u32>> entries;
	std::vector<u32> placements;
};

static shared_mutex g_spu_web_overlay_mutex;
static atomic_t<bool> g_spu_web_has_overlays{false};
static atomic_t<u32> g_spu_web_overlays_linked{0};
static std::vector<spu_web_aot_overlay> g_spu_web_overlays;
static std::unordered_map<u32, std::vector<std::pair<u32, u32>>> g_spu_web_overlay_candidates;

extern u32 spu_web_aot_overlays_linked()
{
	return g_spu_web_overlays_linked.load();
}

extern bool spu_web_aot_register_overlay(const u32* words, u32 count)
{
	if (!words || !count || count > SPU_LS_SIZE / 4 || words[4] < 16 || words[4] > SPU_LS_SIZE)
	{
		return false;
	}
	spu_web_aot_overlay image{{words[0], words[1], words[2], words[3]}, words[4], {}, {}};
	image.entries.reserve(count);
	for (u32 i = 0; i < count; ++i)
	{
		const u32* entry = words + 5 + i * 3;
		if ((entry[0] & 3) || entry[0] > image.extent - 4 || !entry[1] || !entry[2])
		{
			return false;
		}
		image.entries.emplace_back(entry[0], entry[1]);
	}
	std::lock_guard lock(g_spu_web_overlay_mutex);
	const u32 id = ::size32(g_spu_web_overlays);
	g_spu_web_overlays.push_back(std::move(image));
	for (u32 i = 0; i < count; ++i)
	{
		const u32* entry = words + 5 + i * 3;
		g_spu_web_overlay_candidates[entry[2]].emplace_back(id, entry[0]);
	}
	g_spu_web_has_overlays.release(true);
	return true;
}

static bool spu_web_link_aot_overlay(spu_thread& spu)
{
	if (!g_spu_web_has_overlays.load())
	{
		return false;
	}
	const u32 pc = spu.pc;
	const u32 opcode = spu._ref<be_t<u32>>(pc);
	std::lock_guard lock(g_spu_web_overlay_mutex);
	const auto candidates = g_spu_web_overlay_candidates.find(opcode);
	if (candidates == g_spu_web_overlay_candidates.end())
	{
		return false;
	}
	for (const auto& [id, offset] : candidates->second)
	{
		auto& image = g_spu_web_overlays[id];
		const u32 base = pc - offset;
		if ((base & 15) || base > SPU_LS_SIZE - image.extent ||
			std::find(image.placements.begin(), image.placements.end(), base) != image.placements.end())
		{
			continue;
		}
		const auto* identity = spu._ptr<be_t<u32>>(base);
		if (!std::equal(image.signature.begin(), image.signature.end(), identity))
		{
			continue;
		}
		std::vector<u32> pairs;
		pairs.reserve(image.entries.size() * 2);
		for (const auto& [relative, target] : image.entries)
		{
			pairs.push_back(base + relative);
			pairs.push_back(target);
		}
		spu_web_aot_register_pairs(pairs.data(), ::size32(image.entries), true);
		image.placements.push_back(base);
		g_spu_web_overlays_linked++;
		return true;
	}
	return false;
}
atomic_t<u64> g_spu_web_ls_boundary_count{0};
atomic_t<u64> g_spu_web_ls_boundary_last{0};
atomic_t<u64> g_spu_web_page_split_dma_count{0};
atomic_t<u32> g_spu_web_aot_hold{0};
atomic_t<u32> g_spu_web_aot_ready_mask{0};
atomic_t<spu_thread*> g_spu_web_aot_context[6]{};
atomic_t<u32> g_spu_web_aot_step_request[6]{};
atomic_t<u32> g_spu_web_aot_step_complete[6]{};
atomic_t<u32> g_spu_web_aot_step_result[6]{};

static void spu_web_note_ls_boundary(u32 lsa, u32 size)
{
	const u32 offset = lsa & (SPU_LS_SIZE - 1);

	if (lsa >= SPU_LS_SIZE || size > SPU_LS_SIZE - offset) [[unlikely]]
	{
		g_spu_web_ls_boundary_last = (u64{lsa} << 32) | size;
		g_spu_web_ls_boundary_count++;
	}
}
#endif

#ifdef RPCS3_WEB
extern atomic_t<u32> g_ppu_web_watch_address;
static atomic_t<u64> g_spu_web_dma_watch_address{0};
static atomic_t<u32> g_spu_web_capture_put_pc{umax};
static atomic_t<u64> g_spu_web_capture_put_word{0};

extern "C" EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_spu_capture_put_pc(u32 pc, u32 match_word, u32 word)
{
	g_spu_web_capture_put_word = match_word ? (1ull << 32) | word : 0;
	g_spu_web_capture_put_pc = pc < SPU_LS_SIZE && !(pc & 3) ? pc : umax;
}

extern "C" EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_spu_dma_watch_address(u32 address)
{
	g_spu_web_dma_watch_address = address;
}

extern "C" EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_spu_dma_watch_ls(u32 address)
{
	g_spu_web_dma_watch_address = address < SPU_LS_SIZE && !(address & 3) ? (1ull << 32) | address : 0;
}

static u64 spu_web_dma_watch_address()
{
	if (const u64 address = g_spu_web_dma_watch_address.load()) [[unlikely]]
		return address;
	return g_ppu_web_watch_address.load();
}
extern atomic_t<u64> g_ppu_web_watch_access_sequence;
namespace vm { void web_set_thread_rsrv_page(u32 new_raddr) noexcept; }

struct spu_web_reservation_waiter
{
	u32 slot = umax;
	u32 addr = 0;

	explicit spu_web_reservation_waiter(u32 addr_) noexcept
	{
		if (addr_)
		{
			addr = addr_;
			slot = vm::web_spu_waiter_slot(addr);
			if ((addr >> 12) < vm::web_page_rsrv_pages)
			{
				vm::g_web_page_rsrv_state[addr >> 12].fetch_add(vm::web_page_rsrv_waiter_inc | vm::web_page_rsrv_epoch_inc, std::memory_order_seq_cst);
			}
			vm::web_set_write_page_waiter(addr, true);
			vm::web_register_spu_active_waiter(addr);
			vm::g_web_spu_waiter_addr[slot].fetch_add(1, std::memory_order_seq_cst);
		}
	}

	~spu_web_reservation_waiter() noexcept
	{
		if (slot != umax)
		{
			vm::g_web_spu_waiter_addr[slot].fetch_sub(1, std::memory_order_release);
			vm::web_unregister_spu_active_waiter(addr);
			vm::web_set_write_page_waiter(addr, false);
			if ((addr >> 12) < vm::web_page_rsrv_pages)
			{
				vm::g_web_page_rsrv_state[addr >> 12].fetch_add(vm::web_page_rsrv_epoch_inc - vm::web_page_rsrv_waiter_inc, std::memory_order_release);
			}
		}
	}
};

struct spu_web_completed_dma
{
	u32 thread;
	u32 pc;
	u32 ea;
	u32 lsa;
	u32 size;
	u32 first_word;
	u32 watched_word;
	u32 watched_offset;
	bool is_get;
	u32 publish_source_ea = 0;
	u32 publish_source_word = 0;
	std::array<u32, 3> code{};
	u64 fingerprint = 0;
	u32 completed_flip = 0;
	std::array<u8, spu_descriptor_span_bytes> descriptor_span{};
};

static constexpr u32 spu_web_dma_history_size = 16;
static thread_local std::array<spu_web_completed_dma, spu_web_dma_history_size> s_spu_web_dma_history{};
static thread_local u32 s_spu_web_dma_history_cursor = 0;

struct spu_web_fault_ea_slot
{
	std::atomic_flag busy{};
	u64 sequence = 0;
	spu_web_completed_dma dma{};
	bool ppu_publish = false;
};

static std::array<std::atomic<u32>, 8> g_spu_web_fault_watch_eas{};
static std::atomic<u64> g_spu_web_put_transition{0};
static atomic_t<u32> g_spu_web_put_transition_pc{umax};
static std::atomic<u64> g_spu_web_fault_ea_sequence{0};
static std::array<spu_web_fault_ea_slot, 128> g_spu_web_fault_ea_history{};

static void spu_web_record_fault_ea_event(u64 sequence, const spu_web_completed_dma& dma, bool ppu_publish = false)
{
	auto& slot = g_spu_web_fault_ea_history[sequence % g_spu_web_fault_ea_history.size()];
	if (slot.busy.test_and_set(std::memory_order_acquire))
		return;
	if (slot.sequence < sequence)
	{
		slot.dma = dma;
#ifdef RPCS3_WEB_JSPI
		slot.dma.completed_flip = rpcs3_webgpu_frame_counter();
#endif
		slot.ppu_publish = ppu_publish;
		slot.sequence = sequence;
	}
	slot.busy.clear(std::memory_order_release);
}

static bool spu_web_read_fault_ea_event(u64 sequence, spu_web_completed_dma& transfer, bool& ppu_publish)
{
	auto& slot = g_spu_web_fault_ea_history[sequence % g_spu_web_fault_ea_history.size()];
	if (slot.busy.test_and_set(std::memory_order_acquire))
		return false;
	const bool matches = slot.sequence == sequence;
	transfer = slot.dma;
	ppu_publish = slot.ppu_publish;
	slot.busy.clear(std::memory_order_release);
	return matches;
}

#ifdef RPCS3_WEB_JSPI
static void spu_web_append_descriptor_timeline(std::string& report)
{
	const u64 end = g_spu_web_fault_ea_sequence.load(std::memory_order_relaxed);
	if (!end)
		return;
	report += R"(,"descriptorTimeline":[)";
	const u64 depth = std::min<u64>(end, g_spu_web_fault_ea_history.size());
	bool first = true;
	for (u64 sequence = end - depth + 1; sequence <= end; ++sequence)
	{
		spu_web_completed_dma transfer{};
		bool ppu_publish = false;
		if (!spu_web_read_fault_ea_event(sequence, transfer, ppu_publish))
			continue;
		const char* kind = ppu_publish ? "publish" : (transfer.is_get ? "get" : "put");
		fmt::append(report, R"(%s{"seq":%u,"kind":"%s","thread":%u,"pc":%u,"ea":%u,"word":%u)",
			first ? "" : ",", sequence, kind, transfer.thread, transfer.pc,
			transfer.ea + transfer.watched_offset, transfer.watched_word);
		if (transfer.publish_source_ea)
			fmt::append(report, R"(,"sourceEa":%u,"sourceWord":%u)", transfer.publish_source_ea, transfer.publish_source_word);
		if (transfer.fingerprint)
			fmt::append(report, R"(,"fingerprint":"%016x","span":"%s")", transfer.fingerprint,
				spu_descriptor_span_hex(transfer.descriptor_span));
		fmt::append(report, R"(,"completedFlip":%u)", transfer.completed_flip);
		if (!ppu_publish)
			fmt::append(report, R"(,"code":"%08x%08x%08x","transferEa":%u,"lsa":%u,"size":%u)",
				transfer.code[0], transfer.code[1], transfer.code[2], transfer.ea, transfer.lsa, transfer.size);
		report += '}';
		first = false;
	}
	report += ']';
}
#endif
struct spu_web_descriptor_publish
{
	std::atomic_flag busy{};
	u64 sequence = 0;
	u32 thread = 0;
	u32 pc = 0;
	u32 value = 0;
};
static std::array<spu_web_descriptor_publish, g_spu_web_fault_watch_eas.size()> g_spu_web_descriptor_publishes{};

void spu_web_record_descriptor_publish(u32 address, u32 pc, u32 thread_id, u32 source_pointer_slot, u32 source_offset)
{
	for (usz i = 0; i < g_spu_web_fault_watch_eas.size(); ++i)
	{
		const u32 watch = g_spu_web_fault_watch_eas[i].load(std::memory_order_relaxed);
		if (!watch)
			return;
		if (watch != address)
			continue;
		spu_descriptor_sample sample;
		if (!spu_sample_descriptor(address, sample))
			return;
		be_t<u32> source_pointer{}, source_word{};
		u32 source_address = 0;
		if (source_pointer_slot && vm::try_access(source_pointer_slot, &source_pointer, sizeof(source_pointer), false) && source_pointer)
		{
			const u32 candidate = source_pointer + source_offset;
			if (vm::try_access(candidate, &source_word, sizeof(source_word), false))
				source_address = candidate;
		}
		auto& publish = g_spu_web_descriptor_publishes[i];
		if (publish.busy.test_and_set(std::memory_order_acquire))
			return;
		const bool first_publish = publish.sequence == 0;
		const u64 sequence = g_spu_web_fault_ea_sequence.fetch_add(1, std::memory_order_relaxed) + 1;
		publish.sequence = sequence;
		publish.thread = thread_id;
		publish.pc = pc;
		publish.value = sample.word;
		publish.busy.clear(std::memory_order_release);
		spu_web_completed_dma publication{thread_id, pc, address, 0, sizeof(u32), sample.word, sample.word, 0, false,
			source_address, +source_word, {}, sample.fingerprint};
		publication.descriptor_span = sample.span;
		spu_web_record_fault_ea_event(sequence, publication, true);
		if (first_publish)
			std::fprintf(stderr, "RPCS3 Web PPU descriptor watch active: pc=0x%08x ea=0x%08x word=0x%08x\n", pc, address, sample.word);
		return;
	}
}
static std::atomic<u32> g_spu_web_dma_trace_begin{0};
static std::atomic<u32> g_spu_web_dma_trace_end{0};
static std::atomic<u32> g_spu_web_dma_trace_size{0};
static std::atomic<u32> g_spu_web_dma_trace_lr{0};
static std::atomic<u32> g_spu_web_dma_trace_count{0};

extern "C" EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_spu_dma_trace_range(u32 begin, u32 end, u32 size, u32 lr)
{
	g_spu_web_dma_trace_count.store(0, std::memory_order_relaxed);
	g_spu_web_dma_trace_begin.store(begin, std::memory_order_relaxed);
	g_spu_web_dma_trace_size.store(size, std::memory_order_relaxed);
	g_spu_web_dma_trace_lr.store(lr, std::memory_order_relaxed);
	g_spu_web_dma_trace_end.store(end, std::memory_order_release);
}

extern "C" EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_spu_fault_watch_ea(u32 ea)
{
	g_spu_web_fault_watch_eas[0].store(ea, std::memory_order_relaxed);
}

extern "C" EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_spu_fault_watch_ea_slot(u32 slot, u32 ea)
{
	if (slot < g_spu_web_fault_watch_eas.size())
		g_spu_web_fault_watch_eas[slot].store(ea, std::memory_order_relaxed);
}

extern "C" EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_spu_put_transition(u32 before, u32 after)
{
	g_spu_web_put_transition.store(before == after ? 0 : (u64{before} << 32) | after, std::memory_order_relaxed);
}

extern "C" EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_spu_put_transition_pc(u32 pc)
{
	g_spu_web_put_transition_pc = pc < SPU_LS_SIZE && !(pc & 3) ? pc : umax;
}
#ifdef RPCS3_WEB_JSPI
struct spu_web_completed_wgsl
{
	u32 thread;
	u32 entry;
	u32 exit;
};
static constexpr u32 spu_web_wgsl_history_size = 8;
static thread_local std::array<spu_web_completed_wgsl, spu_web_wgsl_history_size> s_spu_web_wgsl_history{};
static thread_local u32 s_spu_web_wgsl_history_cursor = 0;
#endif

static void spu_web_dump_dma_history(const spu_thread& spu, const char* reason)
{
	std::fprintf(stderr, "RPCS3 Web SPU DMA %s context: thread=0x%x pc=0x%05x lr=0x%05x sp=0x%05x\n",
		reason, spu.id, spu.pc, spu.gpr[0]._u32[3], spu.gpr[1]._u32[3]);
	const auto callers = spu.dump_callstack_list();
	for (usz i = 0; i < std::min<usz>(callers.size(), 3); i++)
	{
		const auto [return_pc, stack] = callers[i];
		std::fprintf(stderr, "RPCS3 Web SPU DMA caller: thread=0x%x return=0x%05x sp=0x%05x\n", spu.id, return_pc, stack);
	}

	const u32 end = s_spu_web_dma_history_cursor;
	for (u32 i = end - std::min(end, spu_web_dma_history_size); i < end; ++i)
	{
		const auto& transfer = s_spu_web_dma_history[i % spu_web_dma_history_size];
		if (transfer.thread != spu.id)
		{
			continue;
		}
		std::fprintf(stderr, "RPCS3 Web SPU recent DMA: thread=0x%x direction=%s pc=0x%05x ea=0x%08x ls=0x%05x size=0x%x first=0x%08x watched=0x%08x\n",
			transfer.thread, transfer.is_get ? "GET" : "PUT", transfer.pc, transfer.ea, transfer.lsa,
			transfer.size, transfer.first_word, transfer.watched_word);
		if (transfer.watched_offset != umax)
		{
			const u32 address = transfer.ea + transfer.watched_offset;
			be_t<u32> current{};
			if (vm::try_access(address, &current, sizeof(current), false))
				std::fprintf(stderr, "RPCS3 Web SPU watched DMA source: ea=0x%08x ls=0x%05x copied=0x%08x current=0x%08x\n",
					address, transfer.lsa + transfer.watched_offset, transfer.watched_word, +current);
		}
	}
	if (g_spu_web_fault_watch_eas[0].load(std::memory_order_relaxed) && std::strcmp(reason, "fault") == 0)
	{
		for (usz i = 0; i < g_spu_web_descriptor_publishes.size(); ++i)
		{
			auto& publish = g_spu_web_descriptor_publishes[i];
			if (publish.busy.test_and_set(std::memory_order_acquire))
				continue;
			const auto sequence = publish.sequence;
			const auto thread = publish.thread;
			const auto pc = publish.pc;
			const auto value = publish.value;
			publish.busy.clear(std::memory_order_release);
			if (sequence)
				std::fprintf(stderr, "RPCS3 Web PPU descriptor publish: seq=%llu thread=0x%x pc=0x%08x ea=0x%08x word=0x%08x\n",
					static_cast<unsigned long long>(sequence), thread, pc, g_spu_web_fault_watch_eas[i].load(), value);
		}
		const u64 end = g_spu_web_fault_ea_sequence.load(std::memory_order_relaxed);
		const u64 depth = std::min<u64>(end, g_spu_web_fault_ea_history.size());
		for (u64 sequence = end - depth + 1; sequence <= end; ++sequence)
		{
			spu_web_completed_dma transfer{};
			bool ppu_publish = false;
			if (spu_web_read_fault_ea_event(sequence, transfer, ppu_publish))
			{
				const auto span = transfer.fingerprint ? spu_descriptor_span_hex(transfer.descriptor_span) : std::string{};
				if (ppu_publish)
				{
					std::fprintf(stderr, "RPCS3 Web PPU descriptor publish history: seq=%llu thread=0x%x pc=0x%08x ea=0x%08x word=0x%08x source_ea=0x%08x source_word=0x%08x fingerprint=%016llx completed_flip=%u span=%s\n",
						static_cast<unsigned long long>(sequence), transfer.thread, transfer.pc, transfer.ea, transfer.watched_word,
						transfer.publish_source_ea, transfer.publish_source_word, static_cast<unsigned long long>(transfer.fingerprint), transfer.completed_flip, span.c_str());
					continue;
				}
				std::fprintf(stderr, "RPCS3 Web SPU watched EA history: seq=%llu direction=%s thread=0x%x pc=0x%05x ea=0x%08x word=0x%08x code=%08x%08x%08x transfer_ea=0x%08x lsa=0x%05x size=0x%x fingerprint=%016llx completed_flip=%u span=%s\n",
					static_cast<unsigned long long>(sequence), transfer.is_get ? "GET" : "PUT", transfer.thread,
					transfer.pc, transfer.ea + transfer.watched_offset, transfer.watched_word,
					transfer.code[0], transfer.code[1], transfer.code[2], transfer.ea, transfer.lsa, transfer.size,
					static_cast<unsigned long long>(transfer.fingerprint), transfer.completed_flip, span.c_str());
			}
		}
	}
#ifdef RPCS3_WEB_JSPI
	const u32 wgsl_end = s_spu_web_wgsl_history_cursor;
	for (u32 i = wgsl_end - std::min(wgsl_end, spu_web_wgsl_history_size); i < wgsl_end; ++i)
	{
		const auto& kernel = s_spu_web_wgsl_history[i % spu_web_wgsl_history_size];
		if (kernel.thread == spu.id)
			std::fprintf(stderr, "RPCS3 Web SPU recent WGSL: thread=0x%x entry=0x%05x exit=0x%05x\n", kernel.thread, kernel.entry, kernel.exit);
	}
#endif
}

// A watched word in a multi-line DMA is visible when its reservation line is
// released. The next line may still be copying when the CPU uses that word.
static u64 spu_web_record_descriptor_dma(const spu_thread& spu, u32 ea, u32 lsa, u32 size, const u8* local_store,
	bool is_get, u32 recorded_ea, u32 recorded_size, u32 capture_ea = 0)
{
	if (recorded_size < sizeof(u32))
		return 0;
	u64 captured_sequence = 0;
	for (const auto& watch : g_spu_web_fault_watch_eas)
	{
		const u32 watched_ea = watch.load(std::memory_order_relaxed);
		if (!watched_ea)
			break;
		if (watched_ea - recorded_ea > recorded_size - sizeof(u32))
			continue;
		const u32 offset = watched_ea - ea;
		const u64 sequence = g_spu_web_fault_ea_sequence.fetch_add(1, std::memory_order_relaxed) + 1;
		be_t<u32> word;
		std::memcpy(&word, local_store + offset, sizeof(word));
		spu_web_completed_dma transfer{spu.id, spu.pc, ea, lsa, size, 0, word, offset, is_get};
		const u32 contiguous = std::min<u32>(size, SPU_LS_SIZE - (lsa & (SPU_LS_SIZE - 1)));
		transfer.fingerprint = descriptor_dma_span(watched_ea, offset, contiguous, local_store, transfer.descriptor_span);
		for (u32 i = 0; i < transfer.code.size(); ++i)
			transfer.code[i] = +spu._ref<be_t<u32>>((spu.pc - 4 + i * 4) & 0x3fffc);
		spu_web_record_fault_ea_event(sequence, transfer);
		if (watched_ea == capture_ea)
			captured_sequence = sequence;
	}
	return captured_sequence;
}

[[gnu::noinline]] static void spu_web_trace_dma_watch_slow(const spu_thread* spu, u32 ea, u32 lsa, u32 size, const u8* local_store, bool is_get, bool record_history,
	spu_web_capture_mode capture_mode, u64 watch, bool descriptors_recorded)
{
	if (capture_mode == spu_web_capture_mode::live && spu)
	{
		const u32 end = g_spu_web_dma_trace_end.load(std::memory_order_acquire);
		const u32 trace_size = g_spu_web_dma_trace_size.load(std::memory_order_relaxed);
		const u32 trace_lr = g_spu_web_dma_trace_lr.load(std::memory_order_relaxed);
		if (end && ea < end && u64{ea} + size > g_spu_web_dma_trace_begin.load(std::memory_order_relaxed) &&
			(!trace_size || size == trace_size) && (!trace_lr || spu->gpr[0]._u32[3] == trace_lr))
		{
			const u32 index = g_spu_web_dma_trace_count.fetch_add(1, std::memory_order_relaxed);
			if (index < 256)
			{
				std::fprintf(stderr, "RPCS3 Web SPU DMA range: index=%u direction=%s thread=0x%x pc=0x%05x lr=0x%05x ea=0x%08x ls=0x%05x size=0x%x\n",
					index, is_get ? "GET" : "PUT", spu->id, spu->pc, spu->gpr[0]._u32[3], ea, lsa, size);
			}
		}
	}
	if (record_history && spu && size >= 4 && capture_mode != spu_web_capture_mode::disabled) [[unlikely]]
	{
		const u32 watched_address = g_spu_web_watch_ls_address;
		u32 watch_offset = watched_address - lsa;
		if (is_get && watched_address == umax && g_spu_web_put_transition.load(std::memory_order_relaxed))
		{
			for (const auto& watch : g_spu_web_fault_watch_eas)
			{
				const u32 address = watch.load(std::memory_order_relaxed);
				if (!address)
					break;
				if (address - ea <= size - sizeof(u32))
				{
					watch_offset = address - ea;
					break;
				}
			}
		}
		const bool covers_watch = is_get && watch_offset <= size - sizeof(u32);
		const bool unfiltered_fault_history = capture_mode == spu_web_capture_mode::fault && watched_address == umax;
		if (capture_mode == spu_web_capture_mode::live || unfiltered_fault_history || covers_watch)
		{
			be_t<u32> first_word{};
			std::memcpy(&first_word, local_store, sizeof(first_word));
			be_t<u32> watched_word{};
			if (covers_watch)
				std::memcpy(&watched_word, local_store + watch_offset, sizeof(watched_word));
			auto& transfer = s_spu_web_dma_history[s_spu_web_dma_history_cursor++ % spu_web_dma_history_size];
			transfer = {spu->id, spu->pc, ea, lsa, size, first_word, watched_word, covers_watch ? watch_offset : umax, is_get};
		}
	}
	if (record_history && spu && !descriptors_recorded && g_spu_web_fault_watch_eas.front().load(std::memory_order_relaxed))
		spu_web_record_descriptor_dma(*spu, ea, lsa, size, local_store, is_get, ea, size);

	const bool watch_ls = (watch >> 32) != 0;
	const u32 offset = static_cast<u32>(watch) - (watch_ls ? lsa : ea);
	if (!watch || size < 4 || offset > size - 4) [[likely]]
		return;

	be_t<u32> copied_word{};
	std::memcpy(&copied_word, local_store + offset, sizeof(copied_word));
	if (!is_get && spu && capture_mode == spu_web_capture_mode::live && g_spu_web_watch_ls_address == umax && g_spu_web_capture_dma_opcode == umax)
	{
		// A watched effective address can identify the producer without
		// knowing which local-store image happens to be running there.
		const u32 capture_pc = g_spu_web_capture_put_pc.load();
		const u64 capture_word = g_spu_web_capture_put_word.load();
		if ((capture_pc == umax || (spu->pc == capture_pc && (!capture_word || +copied_word == static_cast<u32>(capture_word))
			&& rpcs3_web_mlaa_can_capture_spu()))
			&& spu_web_capture_local_store(*spu, spu->pc, SPU_LS_SIZE))
			spu_web_dump_dma_history(*spu, "watch");
	}

	std::fprintf(stderr,
		"RPCS3 Web SPU DMA memory watch: access=%llu direction=%s thread=0x%x pc=0x%05x ea=0x%08x ls=0x%05x size=0x%x watch=0x%08x word=0x%08x lr=0x%05x sp=0x%05x monotonicUs=%.3f\n",
		static_cast<unsigned long long>(g_ppu_web_watch_access_sequence.fetch_add(1)), is_get ? "GET" : "PUT",
		spu ? spu->id : 0, spu ? spu->pc : 0, ea, lsa, size, ea + offset, +copied_word,
		spu ? spu->gpr[0]._u32[3] : 0, spu ? spu->gpr[1]._u32[3] : 0, utils::frame_timing::now_us());
}

static inline void spu_web_trace_dma_watch(const spu_thread* spu, u32 ea, u32 lsa, u32 size, const u8* local_store, bool is_get,
	bool record_history = true, bool descriptors_recorded = false)
{
	const auto capture_mode = g_spu_web_capture_mode.load();
	const u64 watch = spu_web_dma_watch_address();
	if (capture_mode != spu_web_capture_mode::disabled || watch ||
		(!descriptors_recorded && g_spu_web_fault_watch_eas.front().load(std::memory_order_relaxed))) [[unlikely]]
	{
		spu_web_trace_dma_watch_slow(spu, ea, lsa, size, local_store, is_get, record_history, capture_mode, watch, descriptors_recorded);
	}
}

static u32 spu_web_find_put_transition(u32 ea, const u8* destination, const u8* source, u32 size, u64 rule)
{
	if (size < sizeof(u32) || g_spu_web_capture_dma_state.load() != 0)
		return 0;
	for (const auto& watch : g_spu_web_fault_watch_eas)
	{
		const u32 address = watch.load(std::memory_order_relaxed);
		if (!address)
			break;
		const u32 offset = address - ea;
		if (offset > size - sizeof(u32))
			continue;
		be_t<u32> before, after;
		std::memcpy(&before, destination + offset, sizeof(before));
		std::memcpy(&after, source + offset, sizeof(after));
		if (+before == static_cast<u32>(rule >> 32) && +after == static_cast<u32>(rule))
			return address;
	}
	return 0;
}

static std::atomic<u32> g_spu_web_reservation_trace_us{0};
static std::atomic<u32> g_spu_web_reservation_trace_events{0};
static std::array<std::atomic<u64>, vm::rsrv_window_bytes / 128> g_spu_web_dma_reservation_owners{};

extern "C" EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_spu_reservation_trace_us(u32 minimum_us)
{
	g_spu_web_reservation_trace_events = 0;
	g_spu_web_reservation_trace_us = minimum_us;
}

// Single diagnostic mask collapsing all 7 per-DMA watch/profile/trace atomics into 1 relaxed load.
static std::atomic<u32> g_spu_web_dma_diag_mask{0};

// Rank-1 single-4K-page wasm64 main-RAM GET/PUT fast path for direct spu_exec_mfc_cmd.
// Falls through to process_mfc_cmd() for queued/multi-page/reserved/RSX/MMIO/diagnostic transfers.
extern "C" bool spu_web_fast_mfc_cmd(spu_thread& spu) noexcept
{
#ifdef RPCS3_WEB_MEMORY64
	if (spu.mfc_size != 0 || g_spu_web_dma_diag_mask.load(std::memory_order_relaxed) != 0) [[unlikely]]
		return false;
	if (g_spu_web_capture_mode.load() != spu_web_capture_mode::disabled
		|| g_spu_web_watch_ls_address.load() < SPU_LS_SIZE || spu_web_dma_watch_address()
		|| g_spu_web_fault_watch_eas.front().load(std::memory_order_relaxed)) [[unlikely]]
		return false;
	const u32 cmd_base = spu.ch_mfc_cmd.cmd & ~(MFC_BARRIER_MASK | MFC_FENCE_MASK);
	if (cmd_base != MFC_GET_CMD && cmd_base != MFC_PUT_CMD)
		return false;
	const u32 sz = spu.ch_mfc_cmd.size;
	if (!sz) return true;
	const u32 eal = spu.ch_mfc_cmd.eal;
	if (sz > 0x4000u)
		return false;
	const bool is_main_ram = (eal < 0x40000000u && eal + sz <= 0x40000000u);
	const bool is_vram = (eal >= 0xc0000000u && eal < 0xd0000000u && eal + sz <= 0xd0000000u);
	if (!is_main_ram && !is_vram)
		return false;
	const u32 lsa = spu.ch_mfc_cmd.lsa & (SPU_LS_SIZE - 1u);
	if (lsa + sz > SPU_LS_SIZE || !vm::g_web_flat_guest_base)
		return false;
	const u32 b0 = eal >> 16;
	const u32 b1 = (eal + sz - 1u) >> 16;
	if (!((vm::g_web_flat_rw_64k[b0 >> 6].load(std::memory_order_relaxed) >> (b0 & 63u)) & 1ull))
		return false;
	if (b1 != b0 && !((vm::g_web_flat_rw_64k[b1 >> 6].load(std::memory_order_relaxed) >> (b1 & 63u)) & 1ull))
		return false;
	const u32 p0 = eal >> 12;
	const u32 p1 = (eal + sz - 1u) >> 12;
	u8* const guest_ptr = vm::g_web_flat_guest_base + eal;
	if (is_vram)
	{
		if (cmd_base == MFC_GET_CMD)
		{
			std::memcpy(spu.ls + lsa, guest_ptr, sz);
			return true;
		}
		for (u32 p = p0; p <= p1; ++p)
		{
			if (!((vm::g_web_flat_fast_write_4k[p >> 6].load(std::memory_order_acquire) >> (p & 63u)) & 1ull))
				return false;
		}
		std::memcpy(guest_ptr, spu.ls + lsa, sz);
		return true;
	}
	u64 rsrv[5];
	const u32 pcount = p1 - p0 + 1u;
	if (pcount > 5u)
		return false;
	if (cmd_base == MFC_GET_CMD)
	{
		for (u32 i = 0; i < pcount; ++i)
		{
			rsrv[i] = vm::g_web_page_rsrv_state[p0 + i].load(std::memory_order_acquire);
			if ((rsrv[i] & (vm::web_page_rsrv_waiter_mask | vm::web_page_rsrv_writer_mask)) != 0)
				return false;
		}
		std::memcpy(spu.ls + lsa, guest_ptr, sz);
		std::atomic_thread_fence(std::memory_order_acquire);
		for (u32 i = 0; i < pcount; ++i)
		{
			if (vm::g_web_page_rsrv_state[p0 + i].load(std::memory_order_acquire) != rsrv[i]) [[unlikely]]
				return false;
		}
		return true;
	}
	for (u32 i = 0; i < pcount; ++i)
	{
		const u32 p = p0 + i;
		if (!((vm::g_web_flat_fast_write_4k[p >> 6].load(std::memory_order_acquire) >> (p & 63u)) & 1ull))
			return false;
	}
	for (u32 i = 0; i < pcount; ++i)
	{
		const u64 prev = vm::g_web_page_rsrv_state[p0 + i].fetch_add(1u, std::memory_order_acq_rel);
		if ((prev & vm::web_page_rsrv_waiter_mask) != 0)
		{
			for (u32 j = 0; j <= i; ++j)
				vm::g_web_page_rsrv_state[p0 + j].fetch_sub(1u, std::memory_order_release);
			return false;
		}
	}
	std::memcpy(guest_ptr, spu.ls + lsa, sz);
	for (u32 i = 0; i < pcount; ++i)
	{
		vm::g_web_page_rsrv_state[p0 + i].fetch_add(vm::web_page_rsrv_epoch_inc - 1u, std::memory_order_release);
	}
	return true;
#else
	(void)spu;
#endif
	return false;
}

// Rank 2: Deadlock-free batched PUT locking for reserved pages (up to 32 lines / 4 KiB).
// Acquires line 0 with reservation_lock, then try_locks lines 1..count-1.
// If any try_lock fails, releases 0..j-1 with unchanged stamps and returns false.
static bool spu_web_copy_dma_put_batch(u32 ea, u8* destination, const u8* source, u32 batch_lines, u32* slow_paths)
{
	if (batch_lines < 2 || batch_lines > 32)
		return false;
	const u32 batch_bytes = batch_lines << 7;
	auto [res0, stamp0] = vm::reservation_lock(ea, vm::page_writable, slow_paths);
	if (stamp0 == umax) [[unlikely]]
		return false;
	std::array<u64, 32> stamps{};
	stamps[0] = stamp0;
	u32 locked_count = 1;
	for (u32 i = 1; i < batch_lines; ++i)
	{
		auto& ri = vm::reservation_acquire(ea + (i << 7));
		u64 expected = ri.load();
		if ((expected & vm::rsrv_lock_mask)
			|| !ri.compare_and_swap_test(expected, expected | vm::rsrv_unique_lock))
		{
			for (u32 j = locked_count; j > 1; --j)
				vm::reservation_acquire(ea + ((j - 1) << 7)).release(stamps[j - 1]);
			res0.release(stamp0);
			return false;
		}
		stamps[i] = expected;
		++locked_count;
	}
	std::memcpy(destination, source, batch_bytes);
	for (u32 i = batch_lines; i > 1; --i)
		vm::reservation_acquire(ea + ((i - 1) << 7)).release(stamps[i - 1] + 128);
	res0.release(stamp0 + 128);
	return true;
}

template <bool IsGet, bool Profile, bool CaptureTransition = false>
static u32 spu_web_copy_dma_lines(const spu_thread* spu, u32 ea, u32 lsa, u8* destination, const u8* source, u32 size,
	bool watch_descriptor, u64 rule = 0)
{
	u32 slow_paths = 0;
	const u32 transfer_ea = ea;
	const u32 transfer_size = size;
	const u8* const transfer_source = source;
	const u8* const local_store = IsGet ? destination : source;
	const bool notify_waiters = !IsGet && size > 512;
	const u32 trace_us = Profile && spu ? g_spu_web_reservation_trace_us.load(std::memory_order_relaxed) : 0;

	// Sound Rank 1: Two-level per-4 KiB page-epoch / active-reservation bypass.
	// Safe because every active GETLLAR, LWARX, LDARX, sleeping SPU waiter,
	// RSX write watch, and executable code page forces fallback to 128-byte
	// vm::reservation_acquire locking.
	if constexpr (!CaptureTransition)
	{
		if (!watch_descriptor && !trace_us && size && ea < (vm::web_page_rsrv_pages << 12))
		{
			const u32 first_page = ea >> 12;
			const u32 last_page = (ea + size - 1) >> 12;
			if (first_page == last_page && last_page < vm::web_page_rsrv_pages)
			{
				auto& page_state = vm::g_web_page_rsrv_state[first_page];
				if constexpr (IsGet)
				{
					const u64 e0 = page_state.load(std::memory_order_acquire);
					if ((e0 & (vm::web_page_rsrv_waiter_mask | vm::web_page_rsrv_writer_mask)) == 0
						&& vm::g_web_write_page_watches[first_page].load(std::memory_order_acquire) == 0) [[likely]]
					{
						std::memcpy(destination, source, size);
						std::atomic_thread_fence(std::memory_order_acquire);
						if (page_state.load(std::memory_order_acquire) == e0) [[likely]]
						{
							return 0;
						}
					}
				}
				else
				{
					const u64 prev = page_state.fetch_add(1, std::memory_order_acq_rel);
					if ((prev & vm::web_page_rsrv_waiter_mask) == 0
						&& vm::g_web_write_page_watches[first_page].load(std::memory_order_acquire) == 0
						&& !(vm::g_pages[first_page].load() & (1u << 2))) [[likely]]
					{
						std::memcpy(destination, source, size);
						page_state.fetch_add(vm::web_page_rsrv_epoch_inc - 1, std::memory_order_release);
						vm::web_note_write_page(first_page);
						return 0;
					}
					page_state.fetch_sub(1, std::memory_order_release);
				}
			}
			else if (last_page < vm::web_page_rsrv_pages)
			{
				if constexpr (IsGet)
				{
					const u32 page_count = last_page - first_page + 1;
					if (page_count <= 16)
					{
						std::array<u64, 16> epochs{};
						bool all_unreserved = true;
						for (u32 i = 0; i < page_count; ++i)
						{
							const u32 p = first_page + i;
							const u64 e0 = vm::g_web_page_rsrv_state[p].load(std::memory_order_acquire);
							if ((e0 & (vm::web_page_rsrv_waiter_mask | vm::web_page_rsrv_writer_mask))
								|| vm::g_web_write_page_watches[p].load(std::memory_order_acquire) != 0)
							{
								all_unreserved = false;
								break;
							}
							epochs[i] = e0;
						}
						if (all_unreserved) [[likely]]
						{
							std::memcpy(destination, source, size);
							std::atomic_thread_fence(std::memory_order_acquire);
							bool all_ok = true;
							for (u32 i = 0; i < page_count; ++i)
							{
								if (vm::g_web_page_rsrv_state[first_page + i].load(std::memory_order_acquire) != epochs[i])
								{
									all_ok = false;
									break;
								}
							}
							if (all_ok) [[likely]]
							{
								return 0;
							}
						}
					}
				}
				else
				{
					while (size)
					{
						const u32 page = ea >> 12;
						const u32 chunk = std::min<u32>(size, 0x1000u - (ea & 0xfffu));
						auto& page_state = vm::g_web_page_rsrv_state[page];
						const u64 prev = page_state.fetch_add(1, std::memory_order_acq_rel);
						if ((prev & vm::web_page_rsrv_waiter_mask) != 0
							|| vm::g_web_write_page_watches[page].load(std::memory_order_acquire) != 0
							|| (vm::g_pages[page].load() & (1u << 2))) [[unlikely]]
						{
							page_state.fetch_sub(1, std::memory_order_release);
							break;
						}
						std::memcpy(destination, source, chunk);
						page_state.fetch_add(vm::web_page_rsrv_epoch_inc - 1, std::memory_order_release);
						vm::web_note_write_page(page);
						ea += chunk;
						destination += chunk;
						source += chunk;
						size -= chunk;
					}
					if (!size) [[likely]]
					{
						return 0;
					}
				}
			}
		}
	}

	const auto copy_line = [&]<u32 FixedSize>(u32 partial_size = 0)
	{
		const u32 chunk = FixedSize ? FixedSize : partial_size;
		constexpr u8 required = IsGet ? vm::page_readable : vm::page_writable;
		// The reservation table shares a slot between lines vm::rsrv_window_bytes apart.
		auto* owner = trace_us ? &g_spu_web_dma_reservation_owners[(ea & vm::rsrv_addr_mask) >> 7] : nullptr;
		double started = 0;
		u64 observed_owner = 0;
		if constexpr (IsGet)
		{
			// Match vanilla RPCS3's accurate DMA GET: read optimistically against the
			// reservation stamp instead of taking an exclusive lock on every 128-byte line.
			auto& res = vm::reservation_acquire(ea);
			u64 spin = 0;
			u64 stamp = 0;
			while (true)
			{
				stamp = res.load();
				if (!(stamp & vm::rsrv_lock_mask)) [[likely]]
				{
					std::memcpy(destination, source, chunk);
					std::atomic_thread_fence(std::memory_order_acquire);
					if (res.load() == stamp) [[likely]]
						break;
				}
				if constexpr (Profile)
					++slow_paths;
				if (!started && owner)
				{
					started = utils::frame_timing::now_us();
					observed_owner = owner->load(std::memory_order_relaxed);
				}
				if (spu && spu->state)
				{
					const_cast<spu_thread*>(spu)->check_state();
				}
				else if (++spin < 15) [[likely]]
				{
					busy_wait(300);
				}
				else
				{
					if ((vm::g_pages[ea / 4096] & required) != required) [[unlikely]]
						fmt::throw_exception("SPU DMA could not reserve guest memory: eal=0x%x size=0x%x", ea, chunk);
					std::this_thread::yield();
				}
			}
			const double wait_us = started ? utils::frame_timing::now_us() - started : 0;
			if (watch_descriptor) [[unlikely]]
				spu_web_record_descriptor_dma(*spu, transfer_ea, lsa, transfer_size, local_store, true, ea, chunk, 0);
			if (owner && wait_us >= trace_us) [[unlikely]]
			{
				const u32 event = g_spu_web_reservation_trace_events.fetch_add(1);
				if (event < 4096)
				{
					const char* kind = !observed_owner ? "unknown" : static_cast<u32>(observed_owner) == (ea & -128u) ? "same-line" : "aliased-line";
					std::fprintf(stderr, "RPCS3 Web SPU reservation wait: event=%u direction=get kind=%s pc=0x%05x lr=0x%05x ea=0x%08x owner_pc=0x%05x owner_line=0x%08x start_us=%.0f wait_us=%.0f completed_flip=%u\n",
						event, kind, spu->pc, spu->gpr[0]._u32[3], ea, static_cast<u32>((observed_owner >> 32) & 0x3ffff),
						static_cast<u32>(observed_owner), started, wait_us, rpcs3_webgpu_frame_counter());
				}
				else if (event == 4096)
					std::fprintf(stderr, "RPCS3 Web SPU reservation wait trace reached its 4096-event limit\n");
			}
		}
		else
		{
			auto [reservation, stamp] = owner
				? vm::reservation_lock(ea, required, &slow_paths, [&]
				{
					started = utils::frame_timing::now_us();
					observed_owner = owner->load(std::memory_order_relaxed);
				})
				: vm::reservation_lock(ea, required, Profile ? &slow_paths : nullptr);
			const double wait_us = started ? utils::frame_timing::now_us() - started : 0;
			if (stamp == umax) [[unlikely]]
			{
				fmt::throw_exception("SPU DMA could not reserve guest memory: eal=0x%x size=0x%x", ea, chunk);
			}
			if (owner)
				owner->store((u64{1} << 63) | (u64{spu->pc} << 32) | (ea & -128u), std::memory_order_relaxed);
			u32 transition = 0;
			if constexpr (CaptureTransition)
				transition = spu_web_find_put_transition(ea, destination, source, chunk, rule);
			std::memcpy(destination, source, chunk);
			u64 transition_sequence = 0;
			if (watch_descriptor) [[unlikely]]
				transition_sequence = spu_web_record_descriptor_dma(*spu, transfer_ea, lsa, transfer_size, local_store, false, ea, chunk, transition);
			if (owner)
				owner->store(0, std::memory_order_relaxed);
			reservation.release(stamp + 128);
			if (owner && wait_us >= trace_us) [[unlikely]]
			{
				const u32 event = g_spu_web_reservation_trace_events.fetch_add(1);
				if (event < 4096)
				{
					const char* kind = !observed_owner ? "unknown" : static_cast<u32>(observed_owner) == (ea & -128u) ? "same-line" : "aliased-line";
					std::fprintf(stderr, "RPCS3 Web SPU reservation wait: event=%u direction=put kind=%s pc=0x%05x lr=0x%05x ea=0x%08x owner_pc=0x%05x owner_line=0x%08x start_us=%.0f wait_us=%.0f completed_flip=%u\n",
						event, kind, spu->pc, spu->gpr[0]._u32[3], ea, static_cast<u32>((observed_owner >> 32) & 0x3ffff),
						static_cast<u32>(observed_owner), started, wait_us, rpcs3_webgpu_frame_counter());
				}
				else if (event == 4096)
					std::fprintf(stderr, "RPCS3 Web SPU reservation wait trace reached its 4096-event limit\n");
			}
			if constexpr (CaptureTransition)
			{
				if (transition && spu_web_capture_local_store(*spu, spu->pc, SPU_LS_SIZE))
				{
					const uptr source_offset = reinterpret_cast<uptr>(transfer_source) - reinterpret_cast<uptr>(spu->_ptr<u8>(0));
					const u32 transfer_lsa = source_offset < SPU_LS_SIZE ? static_cast<u32>(source_offset) : umax;
					std::fprintf(stderr, "RPCS3 Web SPU PUT transition: thread=0x%x pc=0x%05x lr=0x%05x ea=0x%08x before=0x%08x after=0x%08x transfer_ea=0x%08x lsa=0x%05x size=0x%x seq=%llu\n",
						spu->id, spu->pc, spu->gpr[0]._u32[3], transition, static_cast<u32>(rule >> 32), static_cast<u32>(rule),
						transfer_ea, transfer_lsa, transfer_size, static_cast<unsigned long long>(transition_sequence));
					const u32 end = s_spu_web_dma_history_cursor;
					const u32 source_word = transfer_lsa + (transition - transfer_ea);
					for (u32 i = 0; transfer_lsa != umax && i < std::min(end, spu_web_dma_history_size); ++i)
					{
						const auto& transfer = s_spu_web_dma_history[(end - 1 - i) % spu_web_dma_history_size];
						if (!transfer.is_get || transfer.thread != spu->id || transfer.size < sizeof(u32) ||
							source_word - transfer.lsa > transfer.size - sizeof(u32))
							continue;
						const u32 offset = source_word - transfer.lsa;
						std::fprintf(stderr, "RPCS3 Web SPU PUT preceding GET: pc=0x%05x ea=0x%08x lsa=0x%05x size=0x%x source_word_ea=0x%08x value_recorded=%d fetched_word=0x%08x\n",
							transfer.pc, transfer.ea, transfer.lsa, transfer.size, transfer.ea + offset,
							transfer.watched_offset == offset, transfer.watched_offset == offset ? transfer.watched_word : 0);
						break;
					}
				}
			}
			if (notify_waiters && vm::g_web_spu_waiter_addr[vm::web_spu_waiter_slot(ea)].load(std::memory_order_relaxed) != 0) [[unlikely]]
			{
				vm::web_notify_spu_waiter(ea & -128u);
			}
		}
		ea += chunk;
		destination += chunk;
		source += chunk;
		size -= chunk;
	};
	// Common aligned strips can copy fixed-size reservation lines without
	// recalculating the boundary or branching on the copy size for each line.
	if (u32 leading = ea & 127; leading && size)
		copy_line.template operator()<0>(std::min(size, 128u - leading));
	if constexpr (!IsGet && !CaptureTransition)
	{
		if (!watch_descriptor && !trace_us)
		{
			while (size >= 256)
			{
				const u32 page_rem = 0x1000u - (ea & 0xfffu);
				const u32 batch_lines = std::min<u32>(size >> 7, page_rem >> 7);
				if (batch_lines < 2 || !spu_web_copy_dma_put_batch(ea, destination, source, batch_lines, Profile ? &slow_paths : nullptr))
					break;
				const u32 batch_bytes = batch_lines << 7;
				vm::web_note_write_page(ea >> 12);
				ea += batch_bytes;
				destination += batch_bytes;
				source += batch_bytes;
				size -= batch_bytes;
			}
		}
	}
	if constexpr (IsGet && !CaptureTransition)
	{
		if (!watch_descriptor && !trace_us)
		{
			while (size >= 256)
			{
				const u32 page_rem = 0x1000u - (ea & 0xfffu);
				const u32 batch_lines = std::min<u32>(size >> 7, page_rem >> 7);
				if (batch_lines < 2)
					break;
				u64 stamps[32];
				bool locked = false;
				for (u32 i = 0; i < batch_lines; ++i)
				{
					const u64 s = vm::reservation_acquire(ea + (i << 7)).load();
					if (s & vm::rsrv_lock_mask) [[unlikely]]
					{
						locked = true;
						break;
					}
					stamps[i] = s;
				}
				if (locked) [[unlikely]]
					break;
				const u32 batch_bytes = batch_lines << 7;
				std::memcpy(destination, source, batch_bytes);
				std::atomic_thread_fence(std::memory_order_acquire);
				bool valid = true;
				for (u32 i = 0; i < batch_lines; ++i)
				{
					if (vm::reservation_acquire(ea + (i << 7)).load() != stamps[i]) [[unlikely]]
					{
						valid = false;
						break;
					}
				}
				if (!valid) [[unlikely]]
					break;
				ea += batch_bytes;
				destination += batch_bytes;
				source += batch_bytes;
				size -= batch_bytes;
			}
		}
	}
	while (size >= 128)
		copy_line.template operator()<128>();
	if (size == 32)
		copy_line.template operator()<32>();
	else if (size == 16)
		copy_line.template operator()<16>();
	else if (size)
		copy_line.template operator()<0>(size);
	return slow_paths;
}

template <bool IsGet>
static void spu_web_copy_dma(const spu_thread* spu, u32 ea, u32 lsa, u8* destination, const u8* source, u32 size)
{
	bool watch_descriptor = false;
	if (spu && size >= sizeof(u32))
	{
		for (const auto& watch : g_spu_web_fault_watch_eas)
		{
			const u32 address = watch.load(std::memory_order_relaxed);
			if (!address)
				break;
			if (address - ea <= size - sizeof(u32))
			{
				watch_descriptor = true;
				break;
			}
		}
	}
	if constexpr (!IsGet)
	{
		if (const u64 rule = g_spu_web_put_transition.load(std::memory_order_relaxed); rule && watch_descriptor) [[unlikely]]
		{
			const u32 capture_pc = g_spu_web_put_transition_pc.load();
			if (capture_pc == umax || capture_pc == spu->pc)
			{
				spu_web_copy_dma_lines<false, false, true>(spu, ea, lsa, destination, source, size, true, rule);
				return;
			}
		}
	}
	if (size && g_spu_web_dispatch_profile.load()) [[unlikely]]
	{
		constexpr u32 direction = IsGet ? 0 : 1;
		const u32 index = spu ? spu->index : 0;
		auto& stats = g_spu_web_stats[index % g_spu_web_stats.size()];
		const u32 bucket = size <= 16 ? 0 : size <= 128 ? 1 : size <= 512 ? 2 : size <= 4096 ? 3 : 4;
		stats.dma_copy_sizes[direction][bucket]++;
		const u32 leading = std::min(size, (0u - ea) & 127);
		const u32 remaining = size - leading;
		stats.dma_full_lines[direction] += remaining / 128;
		stats.dma_partial_lines[direction] += static_cast<u64>((leading != 0) + ((remaining & 127) != 0));
		const u32 slow_paths = spu_web_copy_dma_lines<IsGet, true>(spu, ea, lsa, destination, source, size, watch_descriptor);
		if (slow_paths)
		{
			stats.dma_reservation_slow_paths[direction] += slow_paths;
		}
		return;
	}

	spu_web_copy_dma_lines<IsGet, false>(spu, ea, lsa, destination, source, size, watch_descriptor);
}

static inline u8* spu_web_dma_contiguous_ptr(u32 ea, u16 size) noexcept
{
	if (!size || ea >= RAW_SPU_BASE_ADDR)
		return nullptr;

#ifdef RPCS3_WEB_MEMORY64
	// Rank 3: 8 KiB 64 KiB-block summary bitmap avoids 4 KiB page-table walk & slow splitting.
	if (vm::g_web_flat_guest_base) [[likely]]
	{
		const u32 first_blk = ea >> 16;
		const u32 last_blk = (ea + size - 1) >> 16;
		if ((vm::g_web_flat_rw_64k[first_blk >> 6].load(std::memory_order_relaxed) & (1ull << (first_blk & 63)))
			&& (first_blk == last_blk || (vm::g_web_flat_rw_64k[last_blk >> 6].load(std::memory_order_relaxed) & (1ull << (last_blk & 63))))) [[likely]]
		{
			return vm::g_web_flat_guest_base + ea;
		}
	}
#endif
	const u32 first_page = ea >> 12;
	u8* const page = vm::g_web_pages[first_page];
	if (!page) [[unlikely]]
		return nullptr;

	const u32 offset = ea & 0xfff;
	const u32 extra_pages = (offset + size - 1) >> 12;
	if (extra_pages == 1)
	{
		if (vm::g_web_pages[first_page + 1] != page + 0x1000)
			return nullptr;
	}
	else if (extra_pages && !vm::web_is_contiguous_slow(ea, size))
	{
		return nullptr;
	}
	return page + offset;
}

static bool spu_web_dma_is_contiguous(u32 ea, u16 size)
{
	if (!size || ea >= RAW_SPU_BASE_ADDR)
	{
		return true;
	}
	if (spu_web_dma_contiguous_ptr(ea, size))
	{
		return true;
	}

	g_spu_web_page_split_dma_count++;
	return false;
}
#endif

// Diagnosis: channel traffic is logged for pcs in [lo, hi) (rpcs3_web_set_spu_trace_range)
u32 g_spu_web_trace_lo = 0;
u32 g_spu_web_trace_hi = 0;

const u32 spu_frest_exponent_lut[256] =
{
	0x7F800000, 0x7E000000, 0x7D800000, 0x7D000000, 0x7C800000, 0x7C000000, 0x7B800000, 0x7B000000, 0x7A800000, 0x7A000000, 0x79800000, 0x79000000, 0x78800000, 0x78000000, 0x77800000, 0x77000000,
	0x76800000, 0x76000000, 0x75800000, 0x75000000, 0x74800000, 0x74000000, 0x73800000, 0x73000000, 0x72800000, 0x72000000, 0x71800000, 0x71000000, 0x70800000, 0x70000000, 0x6F800000, 0x6F000000,
	0x6E800000, 0x6E000000, 0x6D800000, 0x6D000000, 0x6C800000, 0x6C000000, 0x6B800000, 0x6B000000, 0x6A800000, 0x6A000000, 0x69800000, 0x69000000, 0x68800000, 0x68000000, 0x67800000, 0x67000000,
	0x66800000, 0x66000000, 0x65800000, 0x65000000, 0x64800000, 0x64000000, 0x63800000, 0x63000000, 0x62800000, 0x62000000, 0x61800000, 0x61000000, 0x60800000, 0x60000000, 0x5F800000, 0x5F000000,
	0x5E800000, 0x5E000000, 0x5D800000, 0x5D000000, 0x5C800000, 0x5C000000, 0x5B800000, 0x5B000000, 0x5A800000, 0x5A000000, 0x59800000, 0x59000000, 0x58800000, 0x58000000, 0x57800000, 0x57000000,
	0x56800000, 0x56000000, 0x55800000, 0x55000000, 0x54800000, 0x54000000, 0x53800000, 0x53000000, 0x52800000, 0x52000000, 0x51800000, 0x51000000, 0x50800000, 0x50000000, 0x4F800000, 0x4F000000,
	0x4E800000, 0x4E000000, 0x4D800000, 0x4D000000, 0x4C800000, 0x4C000000, 0x4B800000, 0x4B000000, 0x4A800000, 0x4A000000, 0x49800000, 0x49000000, 0x48800000, 0x48000000, 0x47800000, 0x47000000,
	0x46800000, 0x46000000, 0x45800000, 0x45000000, 0x44800000, 0x44000000, 0x43800000, 0x43000000, 0x42800000, 0x42000000, 0x41800000, 0x41000000, 0x40800000, 0x40000000, 0x3F800000, 0x3F000000,
	0x3E800000, 0x3E000000, 0x3D800000, 0x3D000000, 0x3C800000, 0x3C000000, 0x3B800000, 0x3B000000, 0x3A800000, 0x3A000000, 0x39800000, 0x39000000, 0x38800000, 0x38000000, 0x37800000, 0x37000000,
	0x36800000, 0x36000000, 0x35800000, 0x35000000, 0x34800000, 0x34000000, 0x33800000, 0x33000000, 0x32800000, 0x32000000, 0x31800000, 0x31000000, 0x30800000, 0x30000000, 0x2F800000, 0x2F000000,
	0x2E800000, 0x2E000000, 0x2D800000, 0x2D000000, 0x2C800000, 0x2C000000, 0x2B800000, 0x2B000000, 0x2A800000, 0x2A000000, 0x29800000, 0x29000000, 0x28800000, 0x28000000, 0x27800000, 0x27000000,
	0x26800000, 0x26000000, 0x25800000, 0x25000000, 0x24800000, 0x24000000, 0x23800000, 0x23000000, 0x22800000, 0x22000000, 0x21800000, 0x21000000, 0x20800000, 0x20000000, 0x1F800000, 0x1F000000,
	0x1E800000, 0x1E000000, 0x1D800000, 0x1D000000, 0x1C800000, 0x1C000000, 0x1B800000, 0x1B000000, 0x1A800000, 0x1A000000, 0x19800000, 0x19000000, 0x18800000, 0x18000000, 0x17800000, 0x17000000,
	0x16800000, 0x16000000, 0x15800000, 0x15000000, 0x14800000, 0x14000000, 0x13800000, 0x13000000, 0x12800000, 0x12000000, 0x11800000, 0x11000000, 0x10800000, 0x10000000, 0x0F800000, 0x0F000000,
	0x0E800000, 0x0E000000, 0x0D800000, 0x0D000000, 0x0C800000, 0x0C000000, 0x0B800000, 0x0B000000, 0x0A800000, 0x0A000000, 0x09800000, 0x09000000, 0x08800000, 0x08000000, 0x07800000, 0x07000000,
	0x06800000, 0x06000000, 0x05800000, 0x05000000, 0x04800000, 0x04000000, 0x03800000, 0x03000000, 0x02800000, 0x02000000, 0x01800000, 0x01000000, 0x00800000, 0x00000000, 0x00000000, 0x00000000
};

const u32 spu_frsqest_fraction_lut[64] =
{
	0x350160, 0x34E954, 0x2F993D, 0x2F993D, 0x2AA523, 0x2AA523, 0x26190D, 0x26190D, 0x21E4F9, 0x21E4F9, 0x1E00E9, 0x1E00E9, 0x1A5CD9, 0x1A5CD9, 0x16F8CB, 0x16F8CB,
	0x13CCC0, 0x13CCC0, 0x10CCB3, 0x10CCB3, 0x0E00AA, 0x0E00AA, 0x0B58A1, 0x0B58A1, 0x08D498, 0x08D498, 0x067491, 0x067491, 0x043089, 0x043089, 0x020C83, 0x020C83,
	0x7FFDF4, 0x7FD1DE, 0x7859C8, 0x783DBA, 0x71559C, 0x71559C, 0x6AE57C, 0x6AE57C, 0x64F561, 0x64F561, 0x5F7149, 0x5F7149, 0x5A4D33, 0x5A4D33, 0x55811F, 0x55811F,
	0x51050F, 0x51050F, 0x4CC8FE, 0x4CC8FE, 0x48D0F0, 0x48D0F0, 0x4510E4, 0x4510E4, 0x4180D7, 0x4180D7, 0x3E24CC, 0x3E24CC, 0x3AF4C3, 0x3AF4C3, 0x37E8BA, 0x37E8BA
};

const u32 spu_frsqest_exponent_lut[256] =
{
	0x7F800000, 0x5E800000, 0x5E800000, 0x5E000000, 0x5E000000, 0x5D800000, 0x5D800000, 0x5D000000, 0x5D000000, 0x5C800000, 0x5C800000, 0x5C000000, 0x5C000000, 0x5B800000, 0x5B800000, 0x5B000000,
	0x5B000000, 0x5A800000, 0x5A800000, 0x5A000000, 0x5A000000, 0x59800000, 0x59800000, 0x59000000, 0x59000000, 0x58800000, 0x58800000, 0x58000000, 0x58000000, 0x57800000, 0x57800000, 0x57000000,
	0x57000000, 0x56800000, 0x56800000, 0x56000000, 0x56000000, 0x55800000, 0x55800000, 0x55000000, 0x55000000, 0x54800000, 0x54800000, 0x54000000, 0x54000000, 0x53800000, 0x53800000, 0x53000000,
	0x53000000, 0x52800000, 0x52800000, 0x52000000, 0x52000000, 0x51800000, 0x51800000, 0x51000000, 0x51000000, 0x50800000, 0x50800000, 0x50000000, 0x50000000, 0x4F800000, 0x4F800000, 0x4F000000,
	0x4F000000, 0x4E800000, 0x4E800000, 0x4E000000, 0x4E000000, 0x4D800000, 0x4D800000, 0x4D000000, 0x4D000000, 0x4C800000, 0x4C800000, 0x4C000000, 0x4C000000, 0x4B800000, 0x4B800000, 0x4B000000,
	0x4B000000, 0x4A800000, 0x4A800000, 0x4A000000, 0x4A000000, 0x49800000, 0x49800000, 0x49000000, 0x49000000, 0x48800000, 0x48800000, 0x48000000, 0x48000000, 0x47800000, 0x47800000, 0x47000000,
	0x47000000, 0x46800000, 0x46800000, 0x46000000, 0x46000000, 0x45800000, 0x45800000, 0x45000000, 0x45000000, 0x44800000, 0x44800000, 0x44000000, 0x44000000, 0x43800000, 0x43800000, 0x43000000,
	0x43000000, 0x42800000, 0x42800000, 0x42000000, 0x42000000, 0x41800000, 0x41800000, 0x41000000, 0x41000000, 0x40800000, 0x40800000, 0x40000000, 0x40000000, 0x3F800000, 0x3F800000, 0x3F000000,
	0x3F000000, 0x3E800000, 0x3E800000, 0x3E000000, 0x3E000000, 0x3D800000, 0x3D800000, 0x3D000000, 0x3D000000, 0x3C800000, 0x3C800000, 0x3C000000, 0x3C000000, 0x3B800000, 0x3B800000, 0x3B000000,
	0x3B000000, 0x3A800000, 0x3A800000, 0x3A000000, 0x3A000000, 0x39800000, 0x39800000, 0x39000000, 0x39000000, 0x38800000, 0x38800000, 0x38000000, 0x38000000, 0x37800000, 0x37800000, 0x37000000,
	0x37000000, 0x36800000, 0x36800000, 0x36000000, 0x36000000, 0x35800000, 0x35800000, 0x35000000, 0x35000000, 0x34800000, 0x34800000, 0x34000000, 0x34000000, 0x33800000, 0x33800000, 0x33000000,
	0x33000000, 0x32800000, 0x32800000, 0x32000000, 0x32000000, 0x31800000, 0x31800000, 0x31000000, 0x31000000, 0x30800000, 0x30800000, 0x30000000, 0x30000000, 0x2F800000, 0x2F800000, 0x2F000000,
	0x2F000000, 0x2E800000, 0x2E800000, 0x2E000000, 0x2E000000, 0x2D800000, 0x2D800000, 0x2D000000, 0x2D000000, 0x2C800000, 0x2C800000, 0x2C000000, 0x2C000000, 0x2B800000, 0x2B800000, 0x2B000000,
	0x2B000000, 0x2A800000, 0x2A800000, 0x2A000000, 0x2A000000, 0x29800000, 0x29800000, 0x29000000, 0x29000000, 0x28800000, 0x28800000, 0x28000000, 0x28000000, 0x27800000, 0x27800000, 0x27000000,
	0x27000000, 0x26800000, 0x26800000, 0x26000000, 0x26000000, 0x25800000, 0x25800000, 0x25000000, 0x25000000, 0x24800000, 0x24800000, 0x24000000, 0x24000000, 0x23800000, 0x23800000, 0x23000000,
	0x23000000, 0x22800000, 0x22800000, 0x22000000, 0x22000000, 0x21800000, 0x21800000, 0x21000000, 0x21000000, 0x20800000, 0x20800000, 0x20000000, 0x20000000, 0x1F800000, 0x1F800000, 0x1F000000
};

using spu_rdata_t = decltype(spu_thread::rdata);

template <>
void fmt_class_string<mfc_atomic_status>::format(std::string& out, u64 arg)
{
	format_enum(out, arg, [](mfc_atomic_status arg)
	{
		switch (arg)
		{
		case MFC_PUTLLC_SUCCESS: return "PUTLLC";
		case MFC_PUTLLC_FAILURE: return "PUTLLC-FAIL";
		case MFC_PUTLLUC_SUCCESS: return "PUTLLUC";
		case MFC_GETLLAR_SUCCESS: return "GETLLAR";
		}

		return unknown;
	});
}

template <>
void fmt_class_string<mfc_tag_update>::format(std::string& out, u64 arg)
{
	format_enum(out, arg, [](mfc_tag_update arg)
	{
		switch (arg)
		{
		case MFC_TAG_UPDATE_IMMEDIATE: return "empty";
		case MFC_TAG_UPDATE_ANY: return "ANY";
		case MFC_TAG_UPDATE_ALL: return "ALL";
		}

		return unknown;
	});
}

template <>
void fmt_class_string<spu_type>::format(std::string& out, u64 arg)
{
	format_enum(out, arg, [](spu_type arg)
	{
		switch (arg)
		{
		case spu_type::threaded: return "Threaded";
		case spu_type::raw: return "Raw";
		case spu_type::isolated: return "Isolated";
		}

		return unknown;
	});
}

template <>
void fmt_class_string<spu_block_hash>::format(std::string& out, u64 arg)
{
	fmt::append(out, "%s", fmt::base57(be_t<u64>{arg}));

	// Print only 7 hash characters out of 11 (which covers roughly 48 bits)
	out.resize(out.size() - 4);

	// Print chunk address from lowest 16 bits
	fmt::append(out, "-0x%05x", (arg & 0xffff) * 4);
}

enum class spu_block_hash_short : u64{};

template <>
void fmt_class_string<spu_block_hash_short>::format(std::string& out, u64 arg)
{
	fmt::append(out, "%s", fmt::base57(be_t<u64>{arg}));

	// Print only 7 hash characters out of 11 (which covers roughly 48 bits)
	out.resize(out.size() - 4);
}

// Verify AVX availability for TSX transactions
static const bool s_tsx_avx = utils::has_avx();

// Threshold for when rep mosvb is expected to outperform simd copies
// The threshold will be 0xFFFFFFFF when the performance of rep movsb is expected to be bad
static const u32 s_rep_movsb_threshold = utils::get_rep_movsb_threshold();

#if defined(_M_X64)
extern "C" void __movsb(uchar*, const uchar*, size_t);
#elif defined(ARCH_X64)
static FORCE_INLINE void __movsb(unsigned char * Dst, const unsigned char * Src, size_t Size)
{
	__asm__ __volatile__
	(
		"rep; movsb" :
		[Dst] "=D" (Dst), [Src] "=S" (Src), [Size] "=c" (Size) :
		"[Dst]" (Dst), "[Src]" (Src), "[Size]" (Size)
	);
}
#elif defined(__wasm__)
#define s_rep_movsb_threshold 1024u
#define __movsb std::memcpy
#else
#define s_rep_movsb_threshold umax
#define __movsb std::memcpy
#endif

#if defined(ARCH_X64)
static FORCE_INLINE bool cmp_rdata_avx(const __m256i* lhs, const __m256i* rhs)
{
#if defined(_MSC_VER) || defined(__AVX__)
	// Interleave 2 cache line accesses (optimization)
	const __m256 x0 = _mm256_xor_ps(_mm256_castsi256_ps(_mm256_loadu_si256(lhs + 0)), _mm256_castsi256_ps(_mm256_loadu_si256(rhs + 0)));
	const __m256 x2 = _mm256_xor_ps(_mm256_castsi256_ps(_mm256_loadu_si256(lhs + 2)), _mm256_castsi256_ps(_mm256_loadu_si256(rhs + 2)));
	const __m256 x1 = _mm256_xor_ps(_mm256_castsi256_ps(_mm256_loadu_si256(lhs + 1)), _mm256_castsi256_ps(_mm256_loadu_si256(rhs + 1)));
	const __m256 x3 = _mm256_xor_ps(_mm256_castsi256_ps(_mm256_loadu_si256(lhs + 3)), _mm256_castsi256_ps(_mm256_loadu_si256(rhs + 3)));
	const __m256 c0 = _mm256_or_ps(x0, x1);
	const __m256 c1 = _mm256_or_ps(x2, x3);
	const __m256 c2 = _mm256_or_ps(c0, c1);
	return _mm256_testz_si256(_mm256_castps_si256(c2), _mm256_castps_si256(c2)) != 0;
#else
	bool result = 0;
	__asm__(
		"vmovups 0*32(%[lhs]), %%ymm0;" // load
		"vmovups 2*32(%[lhs]), %%ymm2;"
		"vmovups 1*32(%[lhs]), %%ymm1;"
		"vmovups 3*32(%[lhs]), %%ymm3;"
		"vxorps 0*32(%[rhs]), %%ymm0, %%ymm0;" // compare
		"vxorps 2*32(%[rhs]), %%ymm2, %%ymm2;"
		"vxorps 1*32(%[rhs]), %%ymm1, %%ymm1;"
		"vxorps 3*32(%[rhs]), %%ymm3, %%ymm3;"
		"vorps %%ymm0, %%ymm1, %%ymm0;" // merge
		"vorps %%ymm2, %%ymm3, %%ymm2;"
		"vorps %%ymm0, %%ymm2, %%ymm0;"
		"vptest %%ymm0, %%ymm0;" // test
		"vzeroupper"
		: "=@ccz" (result)
		: [lhs] "r" (lhs)
		, [rhs] "r" (rhs)
		: "cc" // Clobber flags
		, "xmm0" // Clobber registers ymm0-ymm3 (see mov_rdata_avx)
		, "xmm1"
		, "xmm2"
		, "xmm3"
	);
	return result;
#endif
}
#endif

// Insane idea to accelerate comparisons on Neon with a fixed length
// Common ARM chips like the a78 and a715 can Perform 3 128b loads/clock
// But only execute 2 128b instructions on the ALU per clock
// To consume data any faster, we need to use ALU instructions that take 3 inputs
// Idea: compare data, filling each lane with either -1 or 0
// Then multiply each pair of comparisons together, resulting in 1 if both pairs were -1
// Accummulate those results, and compare the accumulated value to the expected count
// Benchmarks showed this to be faster even on arm machines that aren't capable of more loads than ALU operations
// Tested on Tensor G1, Snapdragon 8 gen 2, and the Snapdragon 8 Elite gen 5
#if defined(ARCH_ARM64)
static FORCE_INLINE int16x8_t cmp16_pair_accum_arm64(
	int16x8_t acc, const v128& lhs0, const v128& rhs0, const v128& lhs1, const v128& rhs1)
{
	const int16x8_t eq0 = vreinterpretq_s16_u16(vceqq_u16(static_cast<uint16x8_t>(lhs0), static_cast<uint16x8_t>(rhs0)));
	const int16x8_t eq1 = vreinterpretq_s16_u16(vceqq_u16(static_cast<uint16x8_t>(lhs1), static_cast<uint16x8_t>(rhs1)));
	return vmlaq_s16(acc, eq0, eq1);
}

#endif

#ifdef _MSC_VER
__forceinline
#elif defined(__clang__)
__attribute__((always_inline))
#else
inline
#endif
extern bool cmp_rdata(const spu_rdata_t& _lhs, const spu_rdata_t& _rhs)
{
#if defined(ARCH_X64)
#ifndef __AVX__
	if (s_tsx_avx) [[likely]]
#endif
	{
		return cmp_rdata_avx(reinterpret_cast<const __m256i*>(_lhs), reinterpret_cast<const __m256i*>(_rhs));
	}
#endif

	const auto lhs = reinterpret_cast<const v128*>(_lhs);
	const auto rhs = reinterpret_cast<const v128*>(_rhs);
#if defined(ARCH_ARM64)
	int16x8_t hits = vdupq_n_s16(0);
	hits = cmp16_pair_accum_arm64(hits, lhs[0], rhs[0], lhs[1], rhs[1]);
	hits = cmp16_pair_accum_arm64(hits, lhs[2], rhs[2], lhs[3], rhs[3]);
	hits = cmp16_pair_accum_arm64(hits, lhs[4], rhs[4], lhs[5], rhs[5]);
	hits = cmp16_pair_accum_arm64(hits, lhs[6], rhs[6], lhs[7], rhs[7]);

	return vaddvq_s16(hits) == 32;
#else
	const v128 a = (lhs[0] ^ rhs[0]) | (lhs[1] ^ rhs[1]);
	const v128 c = (lhs[4] ^ rhs[4]) | (lhs[5] ^ rhs[5]);
	const v128 b = (lhs[2] ^ rhs[2]) | (lhs[3] ^ rhs[3]);
	const v128 d = (lhs[6] ^ rhs[6]) | (lhs[7] ^ rhs[7]);
	const v128 r = (a | b) | (c | d);
	return gv_testz(r);
#endif
}

#if defined(ARCH_X64)
static FORCE_INLINE void mov_rdata_avx(__m256i* dst, const __m256i* src)
{
#ifdef _MSC_VER
	_mm256_storeu_si256(dst + 0, _mm256_loadu_si256(src + 0));
	_mm256_storeu_si256(dst + 2, _mm256_loadu_si256(src + 2));
	_mm256_storeu_si256(dst + 1, _mm256_loadu_si256(src + 1));
	_mm256_storeu_si256(dst + 3, _mm256_loadu_si256(src + 3));
#else
	__asm__(
		"vmovdqu 0*32(%[src]), %%ymm0;" // load
		"vmovdqu %%ymm0, 0*32(%[dst]);" // store
		"vmovdqu 2*32(%[src]), %%ymm0;"
		"vmovdqu %%ymm0, 2*32(%[dst]);"
		"vmovdqu 1*32(%[src]), %%ymm0;"
		"vmovdqu %%ymm0, 1*32(%[dst]);"
		"vmovdqu 3*32(%[src]), %%ymm0;"
		"vmovdqu %%ymm0, 3*32(%[dst]);"
#ifndef __AVX__
		"vzeroupper" // Don't need in AVX mode (should be emitted automatically)
#endif
		:
		: [src] "r" (src)
		, [dst] "r" (dst)
#ifdef __AVX__
		: "ymm0" // Clobber ymm0 register (acknowledge its modification)
#else
		: "xmm0" // ymm0 is "unknown" if not compiled in AVX mode, so clobber xmm0 only
#endif
	);
#endif
}
#endif

// Check if only a single 16-bytes block has changed
// Returning its position, or -1 if that is not the situation
static inline usz scan16_rdata(const decltype(spu_thread::rdata)& _lhs, const decltype(spu_thread::rdata)& _rhs)
{
	const auto lhs = reinterpret_cast<const v128*>(_lhs);
	const auto rhs = reinterpret_cast<const v128*>(_rhs);

	u32 mask = 0;

	for (usz i = 0; i < 8; i += 4)
	{
		const u32 a = (lhs[i + 0] != rhs[i + 0]) ? 1 : 0;
		const u32 b = (lhs[i + 1] != rhs[i + 1]) ? 1 : 0;
		const u32 c = (lhs[i + 2] != rhs[i + 2]) ? 1 : 0;
		const u32 d = (lhs[i + 3] != rhs[i + 3]) ? 1 : 0;

		mask |= ((a << 0) + (b << 1) + (c << 2) + (d << 3)) << i;
	}

	if (mask && (mask & (mask - 1)) == 0)
	{
		return std::countr_zero(mask);
	}

	return umax;
}

#ifdef _MSC_VER
__forceinline
#elif defined(__clang__)
__attribute__((always_inline))
#else
inline
#endif
extern void mov_rdata(spu_rdata_t& _dst, const spu_rdata_t& _src)
{
#if defined(ARCH_X64)
#ifndef __AVX__
	if (s_tsx_avx) [[likely]]
#endif
	{
		mov_rdata_avx(reinterpret_cast<__m256i*>(_dst), reinterpret_cast<const __m256i*>(_src));
		return;
	}

	{
		const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(_src + 0));
		const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(_src + 16));
		const __m128i v2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(_src + 32));
		const __m128i v3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(_src + 48));
		_mm_storeu_si128(reinterpret_cast<__m128i*>(_dst + 0), v0);
		_mm_storeu_si128(reinterpret_cast<__m128i*>(_dst + 16), v1);
		_mm_storeu_si128(reinterpret_cast<__m128i*>(_dst + 32), v2);
		_mm_storeu_si128(reinterpret_cast<__m128i*>(_dst + 48), v3);
	}

	const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(_src + 64));
	const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(_src + 80));
	const __m128i v2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(_src + 96));
	const __m128i v3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(_src + 112));
	_mm_storeu_si128(reinterpret_cast<__m128i*>(_dst + 64), v0);
	_mm_storeu_si128(reinterpret_cast<__m128i*>(_dst + 80), v1);
	_mm_storeu_si128(reinterpret_cast<__m128i*>(_dst + 96), v2);
	_mm_storeu_si128(reinterpret_cast<__m128i*>(_dst + 112), v3);
#else
	std::memcpy(_dst, _src, 128);
#endif
}

#ifdef _MSC_VER
__forceinline
#elif defined(__clang__)
__attribute__((always_inline))
#else
inline
#endif
extern u32 compute_rdata_hash32(const spu_rdata_t& _src)
{
	const auto rhs = reinterpret_cast<const v128*>(_src);
	const v128 a = gv_add32(rhs[0], rhs[1]);
	const v128 c = gv_add32(rhs[4], rhs[5]);
	const v128 b = gv_add32(rhs[2], rhs[3]);
	const v128 d = gv_add32(rhs[6], rhs[7]);
	const v128 r = gv_add32(gv_add32(a, b), gv_add32(c, d));
	const v128 r1 = gv_add32(r, gv_shuffle32<1, 0, 3, 2>(r));
	return r1._u32[0] + r1._u32[2];
}

#if defined(ARCH_X64)
static FORCE_INLINE void mov_rdata_nt_avx(__m256i* dst, const __m256i* src)
{
#ifdef _MSC_VER
	_mm256_stream_si256(dst + 0, _mm256_load_si256(src + 0));
	_mm256_stream_si256(dst + 2, _mm256_load_si256(src + 2));
	_mm256_stream_si256(dst + 1, _mm256_load_si256(src + 1));
	_mm256_stream_si256(dst + 3, _mm256_load_si256(src + 3));
#else
	__asm__(
		"vmovdqa 0*32(%[src]), %%ymm0;" // load
		"vmovntdq %%ymm0, 0*32(%[dst]);" // store
		"vmovdqa 2*32(%[src]), %%ymm0;"
		"vmovntdq %%ymm0, 2*32(%[dst]);"
		"vmovdqa 1*32(%[src]), %%ymm0;"
		"vmovntdq %%ymm0, 1*32(%[dst]);"
		"vmovdqa 3*32(%[src]), %%ymm0;"
		"vmovntdq %%ymm0, 3*32(%[dst]);"
#ifndef __AVX__
		"vzeroupper" // Don't need in AVX mode (should be emitted automatically)
#endif
		:
		: [src] "r" (src)
		, [dst] "r" (dst)
#ifdef __AVX__
		: "ymm0" // Clobber ymm0 register (acknowledge its modification)
#else
		: "xmm0" // ymm0 is "unknown" if not compiled in AVX mode, so clobber xmm0 only
#endif
	);
#endif
}
#endif

extern void mov_rdata_nt(spu_rdata_t& _dst, const spu_rdata_t& _src)
{
#if defined(ARCH_X64)
#ifndef __AVX__
	if (s_tsx_avx) [[likely]]
#endif
	{
		mov_rdata_nt_avx(reinterpret_cast<__m256i*>(_dst), reinterpret_cast<const __m256i*>(_src));
		return;
	}

	{
		const __m128i v0 = _mm_load_si128(reinterpret_cast<const __m128i*>(_src + 0));
		const __m128i v1 = _mm_load_si128(reinterpret_cast<const __m128i*>(_src + 16));
		const __m128i v2 = _mm_load_si128(reinterpret_cast<const __m128i*>(_src + 32));
		const __m128i v3 = _mm_load_si128(reinterpret_cast<const __m128i*>(_src + 48));
		_mm_stream_si128(reinterpret_cast<__m128i*>(_dst + 0), v0);
		_mm_stream_si128(reinterpret_cast<__m128i*>(_dst + 16), v1);
		_mm_stream_si128(reinterpret_cast<__m128i*>(_dst + 32), v2);
		_mm_stream_si128(reinterpret_cast<__m128i*>(_dst + 48), v3);
	}

	const __m128i v0 = _mm_load_si128(reinterpret_cast<const __m128i*>(_src + 64));
	const __m128i v1 = _mm_load_si128(reinterpret_cast<const __m128i*>(_src + 80));
	const __m128i v2 = _mm_load_si128(reinterpret_cast<const __m128i*>(_src + 96));
	const __m128i v3 = _mm_load_si128(reinterpret_cast<const __m128i*>(_src + 112));
	_mm_stream_si128(reinterpret_cast<__m128i*>(_dst + 64), v0);
	_mm_stream_si128(reinterpret_cast<__m128i*>(_dst + 80), v1);
	_mm_stream_si128(reinterpret_cast<__m128i*>(_dst + 96), v2);
	_mm_stream_si128(reinterpret_cast<__m128i*>(_dst + 112), v3);
#else
	std::memcpy(_dst, _src, 128);
#endif
}

#if defined(_MSC_VER)
#define mwaitx_func
#define waitpkg_func
#else
#define mwaitx_func __attribute__((__target__("mwaitx")))
#define waitpkg_func __attribute__((__target__("waitpkg")))
#endif

#if defined(ARCH_X64)
// Waits for a number of TSC clock cycles in power optimized state
// Cstate is represented in bits [7:4]+1 cstate. So C0 requires bits [7:4] to be set to 0xf, C1 requires bits [7:4] to be set to 0.
template <typename T, typename... Args>
mwaitx_func static void __mwaitx(u32 cycles, u32 cstate, const void* cline, const Args&... args)
{
	constexpr u32 timer_enable = 0x2;

	// monitorx will wake if the cache line is written to, use it for reservations which fits it almost perfectly
	_mm_monitorx(const_cast<void*>(cline), 0, 0);

	// Use static function to force inline
	if (T::needs_wait(args...))
	{
		_mm_mwaitx(timer_enable, cstate, cycles);
	}
}

// First bit indicates cstate, 0x0 for C.02 state (lower power) or 0x1 for C.01 state (higher power)
waitpkg_func static void __tpause(u32 cycles, u32 cstate)
{
	const u64 tsc = utils::get_tsc() + cycles;
	_tpause(cstate, tsc);
}
#endif

namespace vm
{
	std::array<atomic_t<reservation_waiter_t, 128>, 1024> g_resrv_waiters_count{};
}

void do_cell_atomic_128_store(u32 addr, const void* to_write);

extern thread_local u64 g_tls_fault_spu;

const extern spu_decoder<spu_itype> g_spu_itype;
const extern spu_decoder<spu_iflag> g_spu_iflag;

namespace vm
{
	extern atomic_t<u64, 128> g_range_lock_set[64];

	// Defined here for performance reasons
	writer_lock::~writer_lock() noexcept
	{
		if (range_lock)
		{
			g_range_lock_bits[1] &= ~(1ull << (range_lock - g_range_lock_set));
			range_lock->release(0);
			return;
		}

		g_range_lock_bits[1].release(0);
	}
}

namespace spu
{
	namespace scheduler
	{
		std::array<atomic_t<u8>, 65536> atomic_instruction_table = {};
		constexpr u32 native_jiffy_duration_us = 1500; //About 1ms resolution with a half offset

		void acquire_pc_address(spu_thread& spu, u32 pc, u32 timeout_ms, u32 max_concurrent_instructions)
		{
			const u32 pc_offset = pc >> 2;

			if (atomic_instruction_table[pc_offset].observe() >= max_concurrent_instructions)
			{
				spu.state += cpu_flag::wait + cpu_flag::temp;

				if (timeout_ms > 0)
				{
					const u64 timeout = timeout_ms * 1000u; //convert to microseconds
					const u64 start = get_system_time();
					auto remaining = timeout;

					while (atomic_instruction_table[pc_offset].observe() >= max_concurrent_instructions)
					{
						if (remaining >= native_jiffy_duration_us)
							std::this_thread::sleep_for(1ms);
						else
							std::this_thread::yield();

						const auto now = get_system_time();
						const auto elapsed = now - start;

						if (elapsed > timeout) break;
						remaining = timeout - elapsed;
					}
				}
				else
				{
					//Slight pause if function is overburdened
					const auto count = atomic_instruction_table[pc_offset].observe() * 100ull;
					busy_wait(count);
				}

				ensure(!spu.check_state());
			}

			atomic_instruction_table[pc_offset]++;
		}

		void release_pc_address(u32 pc)
		{
			const u32 pc_offset = pc >> 2;

			atomic_instruction_table[pc_offset]--;
		}

		struct concurrent_execution_watchdog
		{
			u32 pc = 0;
			bool active = false;

			concurrent_execution_watchdog([[maybe_unused]] spu_thread& spu)
				:pc(spu.pc)
			{
#ifndef RPCS3_WEB
				if (const u32 max_concurrent_instructions = g_cfg.core.preferred_spu_threads)
				{
					acquire_pc_address(spu, pc, g_cfg.core.spu_delay_penalty, max_concurrent_instructions);
					active = true;
				}
#endif
			}

			~concurrent_execution_watchdog()
			{
#ifndef RPCS3_WEB
				if (active)
					release_pc_address(pc);
#endif
			}
		};
	}
}

std::array<u32, 2> op_branch_targets(u32 pc, spu_opcode_t op)
{
	std::array<u32, 2> res{spu_branch_target(pc + 4), umax};

	switch (const auto type = g_spu_itype.decode(op.opcode))
	{
	case spu_itype::BR:
	case spu_itype::BRA:
	case spu_itype::BRNZ:
	case spu_itype::BRZ:
	case spu_itype::BRHNZ:
	case spu_itype::BRHZ:
	case spu_itype::BRSL:
	case spu_itype::BRASL:
	{
		const int index = (type == spu_itype::BR || type == spu_itype::BRA || type == spu_itype::BRSL || type == spu_itype::BRASL ? 0 : 1);
		res[index] = (spu_branch_target(type == spu_itype::BRASL || type == spu_itype::BRA ? 0 : pc, op.i16));

		if (res[0] == res[1])
		{
			res[1] = umax;
		}

		break;
	}
	case spu_itype::IRET:
	case spu_itype::BI:
	case spu_itype::BISLED:
	case spu_itype::BISL:
	case spu_itype::BIZ:
	case spu_itype::BINZ:
	case spu_itype::BIHZ:
	case spu_itype::BIHNZ: // TODO (detect constant address branches, such as for interrupts enable/disable pattern)

	case spu_itype::UNK:
	{
		res[0] = umax;
		break;
	}
	default: break;
	}

	return res;
}

std::tuple<u32, std::array<u32, 3>, u32> op_register_targets(u32 /*pc*/, spu_opcode_t op)
{
	std::tuple<u32, std::array<u32, 3>, u32> result{u32{umax}, std::array<u32, 3>{128, 128, 128}, op.opcode};

	const auto type = g_spu_itype.decode(op.opcode);

	if (type & spu_itype::zregmod)
	{
		std::get<2>(result) = 0;
		return result;
	}

	std::get<0>(result) = type & spu_itype::_quadrop ? op.rt4 : op.rt;

	spu_opcode_t op_masked = op;

	if (type & spu_itype::_quadrop)
	{
		op_masked.rt4 = 0;
	}
	else
	{
		op_masked.rt = 0;
	}

	std::get<2>(result) = op_masked.opcode;

	if (auto iflags = g_spu_iflag.decode(op.opcode))
	{
		if (+iflags & +spu_iflag::use_ra)
		{
			std::get<1>(result)[0] = op.ra;
		}

		if (+iflags & +spu_iflag::use_rb)
		{
			std::get<1>(result)[1] = op.rb;
		}

		if (+iflags & +spu_iflag::use_rc)
		{
			std::get<1>(result)[2] = op.rc;
		}
	}

	return result;
}

void spu_int_ctrl_t::set(u64 ints)
{
	// leave only enabled interrupts
	ints &= mask;

	// notify if at least 1 bit was set
	if (ints && ~stat.fetch_or(ints) & ints)
	{
		std::shared_lock rlock(id_manager::g_mutex);

		if (lv2_obj::check(tag))
		{
			if (auto handler = tag->handler; lv2_obj::check(handler))
			{
				rlock.unlock();
				thread_ctrl::notify(*handler->thread);
			}
		}
	}
}

const spu_imm_table_t g_spu_imm;

spu_imm_table_t::scale_table_t::scale_table_t()
{
	for (s32 i = -155; i < 174; i++)
	{
		m_data[i + 155] = v128::fromf32p(static_cast<float>(std::exp2(i)));
	}
}

spu_imm_table_t::spu_imm_table_t()
{
	for (u32 i = 0; i < std::size(sldq_pshufb); i++)
	{
		for (u32 j = 0; j < 16; j++)
		{
			sldq_pshufb[i]._u8[j] = static_cast<u8>(j - i);
		}
	}

	for (u32 i = 0; i < std::size(srdq_pshufb); i++)
	{
		const u32 im = (0u - i) & 0x1f;

		for (u32 j = 0; j < 16; j++)
		{
			srdq_pshufb[i]._u8[j] = (j + im > 15) ? 0xff : static_cast<u8>(j + im);
		}
	}

	for (u32 i = 0; i < std::size(rldq_pshufb); i++)
	{
		for (u32 j = 0; j < 16; j++)
		{
			rldq_pshufb[i]._u8[j] = static_cast<u8>((j - i) & 0xf);
		}
	}
}

void spu_thread::dump_regs(std::string& ret, std::any& /*custom_data*/) const
{
	const system_state emu_state = Emu.GetStatus(false);
	const bool is_stopped_or_frozen = state & cpu_flag::exit || emu_state == system_state::frozen || emu_state <= system_state::stopping;
	const spu_debugger_mode mode = debugger_mode.load();

	const bool floats_only = !is_stopped_or_frozen && mode == spu_debugger_mode::is_float;
	const bool is_decimal = !is_stopped_or_frozen && mode == spu_debugger_mode::is_decimal;

	SPUDisAsm dis_asm(cpu_disasm_mode::normal, ls);

	std::vector<v128> gpr_saved(128);
	be_t<u32> rdata_saved[32]{};
	be_t<u32> lsa_saved[32]{};
	spu_mfc_cmd mfc_regs_saved{};
	u32 saved_pc = umax;
	const u8* lsa_state_ptr = nullptr;

	// Load PC, GPRs and reservation data atomically
	// We may not load the entire context atomically, but there is importance their state being intact for debugging
	do
	{
		saved_pc = pc;

		// Account for list transfer: record EAL instead
		mfc_regs_saved = ch_mfc_cmd;
		lsa_state_ptr = _ptr<const u8>(mfc_regs_saved.eal < SPU_LS_SIZE && mfc_regs_saved.eal % 8 == 0 ? mfc_regs_saved.eal : mfc_regs_saved.lsa);

		std::memcpy(gpr_saved.data(), gpr.data(), sizeof(v128) * gpr.size());
		std::memcpy(rdata_saved, rdata, sizeof(rdata));
		std::memcpy(lsa_saved, lsa_state_ptr, std::min<usz>(128, SPU_LS_SIZE - (lsa_state_ptr - _ptr<u8>(0))));
		atomic_fence_acquire();
	}
	while (saved_pc != pc || std::memcmp(rdata_saved, rdata, sizeof(rdata)) != 0 || std::memcmp(gpr_saved.data(), gpr.data(), sizeof(v128) * gpr.size()) != 0
		|| std::memcmp(&mfc_regs_saved, &ch_mfc_cmd, sizeof(mfc_regs_saved)) != 0 || std::memcmp(lsa_saved, lsa_state_ptr, std::min<usz>(128, SPU_LS_SIZE - (lsa_state_ptr - _ptr<u8>(0)))) != 0);

	for (u32 i = 0; i < 128; i++, ret += '\n')
	{
		const auto r = gpr_saved[i];

		auto [is_const, const_value] = dis_asm.try_get_const_value(i, saved_pc & ~3);

		if (const_value != r)
		{
			// Expectation of predictable code path has not been met (such as a branch directly to the instruction)
			is_const = false;
		}

		fmt::append(ret, "%s%s ", spu_reg_name[i], is_const ? "©" : ":");

		if (auto [size, dst, src] = SPUDisAsm::try_get_insert_mask_info(r); size)
		{
			// Special: insertion masks

			const std::string_view type =
				size == 1 ? "byte" :
				size == 2 ? "half" :
				size == 4 ? "word" :
				size == 8 ? "dword" : "error";

			if ((size >= 4u && !src) || (size == 2u && src == 1u) || (size == 1u && src == 3u))
			{
				fmt::append(ret, "insert -> %s[%u]", type, dst);
				continue;
			}
		}

		auto to_f64 = [](u32 bits)
		{
			const u32 abs = bits & 0x7fff'ffff;
			constexpr u32 scale = (1 << 23);
			return std::copysign(abs < scale ? 0 : std::ldexp((scale + (abs % scale)) / f64{scale}, static_cast<int>(abs >> 23) - 127), bits >> 31 ? -1 : 1);
		};

		const double array[]{to_f64(r.u32r[0]), to_f64(r.u32r[1]), to_f64(r.u32r[2]), to_f64(r.u32r[3])};

		const u32 i3 = r._u32[3];
		const bool is_packed = v128::from32p(i3) == r;

		if (floats_only)
		{
			fmt::append(ret, "%g, %g, %g, %g", array[0], array[1], array[2], array[3]);
			continue;
		}

		if (is_packed)
		{
			bool printed_error = false;

			if (i3 >> 31)
			{
				const usz old_size = ret.size();

				fmt::append(ret, "%s (0x%x)", CellError{i3}, i3);

				// Test if failed to format (appended " 0x8".. in such case)
				if (ret[old_size] == '0')
				{
					// Failed
					ret.resize(old_size);
				}
				else
				{
					printed_error = true;
				}
			}

			if (!printed_error)
			{
				// Shortand formatting
				if (is_decimal)
				{
					fmt::append(ret, "%-11d", i3);
				}
				else
				{
					fmt::append(ret, "%08x", i3);
				}
			}
		}
		else
		{
			if (is_decimal)
			{
				fmt::append(ret, "%-11d %-11d %-11d %-11d", r.u32r[0], r.u32r[1], r.u32r[2], r.u32r[3]);
			}
			else
			{
				fmt::append(ret, "%08x %08x %08x %08x", r.u32r[0], r.u32r[1], r.u32r[2], r.u32r[3]);
			}
		}

		if (i3 >= 0x80 && is_exec_code(i3, { ls, SPU_LS_SIZE }))
		{
			dis_asm.disasm(i3);
			fmt::append(ret, " -> %s", dis_asm.last_opcode);
		}

		if (std::any_of(std::begin(array), std::end(array), [](f64 v){ return v != 0; }))
		{
			if (is_packed)
			{
				fmt::append(ret, " (%g)", array[0]);
			}
			else
			{
				fmt::append(ret, " (%g, %g, %g, %g)", array[0], array[1], array[2], array[3]);
			}
		}
	}

	const auto events = ch_events.load();

	fmt::append(ret, "\nEvent Stat: 0x%x\n", events.events);
	fmt::append(ret, "Event Mask: 0x%x\n", events.mask);
	fmt::append(ret, "Event Count: %u\n", events.count);
	fmt::append(ret, "SRR0: 0x%05x\n", srr0);
	fmt::append(ret, "Stall Stat: %s\n", ch_stall_stat);
	fmt::append(ret, "Stall Mask: 0x%x\n", ch_stall_mask);
	fmt::append(ret, "Tag Stat: %s\n", ch_tag_stat);
	fmt::append(ret, "Tag Update: %s\n", mfc_tag_update{ch_tag_upd});
	fmt::append(ret, "Atomic Stat: %s\n", ch_atomic_stat); // TODO: use mfc_atomic_status formatting
	fmt::append(ret, "Interrupts: %s\n", interrupts_enabled ? "Enabled" : "Disabled");
	fmt::append(ret, "Inbound Mailbox: %s\n", ch_in_mbox);
	fmt::append(ret, "Out Mailbox: %s\n", ch_out_mbox);
	fmt::append(ret, "Out Interrupts Mailbox: %s\n", ch_out_intr_mbox);
	fmt::append(ret, "SNR config: 0x%llx\n", snr_config);
	fmt::append(ret, "SNR1: %s\n", ch_snr1);
	fmt::append(ret, "SNR2: %s\n", ch_snr2);
	fmt::append(ret, "Last WrDec: %-9d (0x%08x) (%s)\n", ch_dec_value, ch_dec_value, is_dec_frozen ? "suspend" : "running");

	if (get_type() != spu_type::threaded)
	{
		for (usz i = 0; i < int_ctrl.size(); i++)
		{
			fmt::append(ret, "Int Ctrl[%u]: stat=0x%x, mask=0x%x\n", i, +int_ctrl[i].stat, +int_ctrl[i].mask);
		}

		fmt::append(ret, "MFC Prxy Cmd: [%s written: %x]\n", mfc_prxy_cmd, mfc_prxy_write_state.all);
		fmt::append(ret, "MFC Prxy Mask: 0x%x\n", +mfc_prxy_mask);
	}

	const u32 addr = raddr;
	const u64 rtime0 = rtime;

	if (vm::check_addr(addr))
	{
		fmt::append(ret, "Reservation Addr: 0x%x\n", addr);
		fmt::append(ret, "Reservation Time: 0x%x\n", rtime0 & 0xff'ff'ff);
	}
	else if (addr)
	{
		fmt::append(ret, "Reservation Addr: 0x%x (unmapped)\n", addr);
		fmt::append(ret, "Reservation Time: 0x%x\n", rtime0 & 0xff'ff'ff);
	}
	else
	{
		fmt::append(ret, "Reservation Addr: N/A\n");
		fmt::append(ret, "Reservation Time: N/A\n");
	}

	fmt::append(ret, "Reservation Data:\n");

	for (usz i = 0; i < std::size(rdata_saved); i += 4)
	{
		fmt::append(ret, "[0x%02x] %08x %08x %08x %08x\n", i * sizeof(rdata_saved[0])
			, rdata_saved[i + 0], rdata_saved[i + 1], rdata_saved[i + 2], rdata_saved[i + 3]);
	}

	fmt::append(ret, "\nLSA Data:\n");

	for (usz i = 0; i < std::size(lsa_saved); i += 4)
	{
		fmt::append(ret, "[0x%02x] %08x %08x %08x %08x\n", i * sizeof(lsa_saved[0])
			, lsa_saved[i + 0], lsa_saved[i + 1], lsa_saved[i + 2], lsa_saved[i + 3]);
	}
}

std::string spu_thread::dump_callstack() const
{
	std::string ret;

	fmt::append(ret, "Call stack:\n=========\n0x%08x (0x0) called\n", pc);

	for (const auto& sp : dump_callstack_list())
	{
		// TODO: function addresses too
		fmt::append(ret, "> from 0x%08x (sp=0x%08x)\n", sp.first, sp.second);
	}

	return ret;
}

std::vector<std::pair<u32, u32>> spu_thread::dump_callstack_list() const
{
	std::vector<std::pair<u32, u32>> call_stack_list;

	bool first = true;

	const v128 gpr0 = gpr[0];
	const u32 _pc = pc;

	// Declare first 128-bytes as invalid for stack (common values such as 0 do not make sense here)
	for (u32 sp = gpr[1]._u32[3]; (sp & 0xF) == 0u && sp >= 0x80u && sp <= 0x3FFE0u; first = false)
	{
		v128 lr = _ref<v128>(sp + 16);

		auto is_invalid = [this](v128 v)
		{
			const u32 addr = v._u32[3] & 0x3FFFC;

			if (v != v128::from32r(addr))
			{
				// 1) Non-zero lower words are invalid (because BRSL-like instructions generate only zeroes)
				// 2) Bits normally masked out by indirect branches are considered invalid
				return true;
			}

			return !addr || !is_exec_code(addr, { ls, SPU_LS_SIZE });
		};

		if (first && lr._u32[3] != gpr0._u32[3] && !is_invalid(gpr0))
		{
			// Detect functions with no stack or before LR has been stored
			std::vector<bool> passed(_pc / 4);

			// Start with PC
			std::vector<u32> start_points{_pc};

			bool is_ok = false;
			bool all_failed = false;

			for (usz start = 0; !all_failed && start < start_points.size(); start++)
			{
				for (u32 i = start_points[start]; i < SPU_LS_SIZE;)
				{
					if (i / 4 >= passed.size())
					{
						passed.resize(i / 4 + 1);
					}
					else if (passed[i / 4])
					{
						// Already passed
						break;
					}

					passed[i / 4] = true;

					const spu_opcode_t op{_ref<u32>(i)};
					const auto type = g_spu_itype.decode(op.opcode);

					if (start == 0 && type == spu_itype::STQD && op.ra == 1u && op.rt == 0u)
					{
						// Saving LR to stack: this is indeed a new function (ok because LR has not been saved yet)
						is_ok = true;
						break;
					}

					if (type == spu_itype::LQD && op.rt == 0u)
					{
						// Loading LR from stack: this is not a leaf function
						all_failed = true;
						break;
					}

					if (type == spu_itype::UNK)
					{
						// Ignore for now
						break;
					}

					if ((type == spu_itype::BRSL || type == spu_itype::BRASL || type == spu_itype::BISL) && op.rt == 0u)
					{
						// Gave up on link before saving
						all_failed = true;
						break;
					}

					if (type & spu_itype::branch && type >= spu_itype::BI && op.ra == 0u)
					{
						// Returned
						is_ok = true;
						break;
					}

					const auto results = op_branch_targets(i, op);

					bool proceeded = false;
					for (usz res_i = 0; res_i < results.size(); res_i++)
					{
						const u32 route_pc = results[res_i];

						if (route_pc >= SPU_LS_SIZE)
						{
							continue;
						}

						if (route_pc / 4 >= passed.size())
						{
							passed.resize(route_pc / 4 + 1);
						}

						if (!passed[route_pc / 4])
						{
							if (proceeded)
							{
								// Remember next route start point
								start_points.push_back(route_pc);
							}
							else
							{
								// Next PC
								i = route_pc;
								proceeded = true;
							}
						}
					}
				}
			}

			if (is_ok && !all_failed)
			{
				// Same stack as far as we know (for now)
				call_stack_list.emplace_back(gpr0._u32[3], sp);
			}
		}

		if (!is_invalid(lr))
		{
			// TODO: function addresses too
			call_stack_list.emplace_back(lr._u32[3], sp);
		}
		else if (!first)
		{
			break;
		}

		const u32 temp_sp = _ref<u32>(sp);

		if (temp_sp <= sp)
		{
			// Ensure ascending stack frame pointers
			break;
		}

		sp = temp_sp;
	}

	return call_stack_list;
}

void spu_thread::dump_misc(std::string& ret, std::any& custom_data) const
{
	cpu_thread::dump_misc(ret, custom_data);

	struct dump_misc_data_t
	{
		u32 cpu_id = umax;
		u64 last_read_time = umax;
		u64 last_block_counter = umax;
		u64 update_count = 0;

		std::pair<u64, u64> update(u64 current_block_counter, u64 current_timestamp = get_system_time())
		{
			const u64 diff_time = current_timestamp <= last_read_time ? 0 : current_timestamp - last_read_time;
			const u64 diff_block = current_block_counter <= last_block_counter ? 0 : current_block_counter - last_block_counter;

			if (last_read_time == umax || update_count >= 1000)
			{
				last_read_time = current_timestamp;
				last_block_counter = current_block_counter;
				update_count = 0;
			}
			else if (diff_time >= 100000 && diff_block >= 100)
			{
				// Update values to measure rate (but not fully so rate can be measured later)
				last_read_time += diff_time / 10 * 9;
				last_block_counter += diff_block / 10 * 9;
				update_count++;
			}

			return {diff_time, diff_block};
		}
	};

	dump_misc_data_t* func_data = std::any_cast<dump_misc_data_t>(&custom_data);

	if (!func_data)
	{
		custom_data.reset();
		custom_data = std::make_any<dump_misc_data_t>();
		func_data = ensure(std::any_cast<dump_misc_data_t>(&custom_data));
	}

	if (func_data->cpu_id != this->id)
	{
		*func_data = {};
		func_data->cpu_id = this->id;
	}

	const u64 current_block_counter = atomic_storage<u64>::load(block_counter);

	const auto [diff_time, diff_block] = func_data->update(current_block_counter);

	const u64 rate_of_diff = diff_block ? std::max<u64>(1, utils::rational_mul<u64>(diff_block, 1'000'000, std::max<u64>(diff_time, 1))) : 0;

	fmt::append(ret, "Block Weight: log10(%u/second): %.1f (Retreats: %u)", rate_of_diff, std::log10(std::max<u64>(rate_of_diff, 10)), block_failure);

	if (u64 hash = atomic_storage<u64>::load(block_hash))
	{
		// Get short function hash and position in chunk
		fmt::append(ret, "\nCurrent block: %s", spu_block_hash{hash});
	}
	else if (g_cfg.core.spu_prof || g_cfg.core.spu_debug)
	{
		fmt::append(ret, "\nCurrent block: N/A");
	}

	const u32 offset = group ? SPU_FAKE_BASE_ADDR + (id & 0xffffff) * SPU_LS_SIZE : RAW_SPU_BASE_ADDR + index * RAW_SPU_OFFSET;

	fmt::append(ret, "\n[%s]", ch_mfc_cmd);
	fmt::append(ret, "\nLocal Storage: 0x%08x..0x%08x", offset, offset + 0x3ffff);

	if (const u64 _time = start_time)
	{
		if (const auto func = current_func)
		{
			ret += "\nIn function: ";
			ret += func;
		}
		else
		{
			ret += '\n';
		}


		fmt::append(ret, "\nWaiting: %fs", (get_system_time() - _time) / 1000000.);
	}
	else
	{
		ret += "\n\n";
	}

	fmt::append(ret, "\nTag Mask: 0x%08x", ch_tag_mask);
	fmt::append(ret, "\nMFC Queue Size: %u", mfc_size);

	for (u32 i = 0; i < 16; i++)
	{
		if (i < mfc_size)
		{
			fmt::append(ret, "\n%s", mfc_queue[i]);
		}
		else
		{
			break;
		}
	}
}

void spu_thread::cpu_on_stop()
{
	if (current_func && is_stopped(state - cpu_flag::stop))
	{
		if (start_time)
		{
			ppu_log.warning("'%s' aborted (%fs)", current_func, (get_system_time() - start_time) / 1000000.);
		}
		else
		{
			ppu_log.warning("'%s' aborted", current_func);
		}

		current_func = {};
	}

	// TODO: More conditions
	if (Emu.IsStopped() && g_cfg.core.spu_debug)
	{
		std::string ret;
		dump_all(ret);
		spu_log.notice("thread context: %s", ret);
	}

	if (is_stopped(state - cpu_flag::stop))
	{
		if (stx == 0 && ftx == 0 && last_succ == 0 && last_fail == 0)
		{
			perf_log.notice("SPU thread perf stats are not available.");
		}
		else
		{
			perf_log.notice("Perf stats for transactions: success %u, failure %u", stx, ftx);
			perf_log.notice("Perf stats for PUTLLC reload: success %u, failure %u", last_succ, last_fail);
		}
	}
}

void spu_thread::cpu_init()
{
	std::memset(gpr.data(), 0, gpr.size() * sizeof(gpr[0]));
	fpscr.Reset();

	ch_mfc_cmd = {};

	srr0 = 0;
	mfc_size = 0;
	mfc_barrier = 0;
	mfc_fence = 0;
	ch_tag_upd = 0;
	ch_tag_mask = 0;
	ch_tag_stat.data.raw() = {};
	ch_stall_mask = 0;
	ch_stall_stat.data.raw() = {};
	ch_atomic_stat.data.raw() = {};

	ch_out_mbox.data.raw() = {};
	ch_out_intr_mbox.data.raw() = {};

	ch_events.raw() = {};
	interrupts_enabled = false;
	raddr = 0;

	ch_dec_start_timestamp = get_timebased_time();
	ch_dec_value = option & SYS_SPU_THREAD_OPTION_DEC_SYNC_TB_ENABLE ? ~static_cast<u32>(ch_dec_start_timestamp) : 0;
	is_dec_frozen = false;

	if (get_type() >= spu_type::raw)
	{
		ch_in_mbox.clear();
		ch_snr1.data.raw() = {};
		ch_snr2.data.raw() = {};

		snr_config = 0;

		mfc_prxy_mask.raw() = 0;
		mfc_prxy_write_state = {};
	}

	status_npc.raw() = {get_type() == spu_type::isolated ? SPU_STATUS_IS_ISOLATED : 0, 0};
	run_ctrl.raw() = 0;

	spurs_last_task_timestamp = 0;
	spurs_wait_duration_last = 0;
	spurs_average_task_duration = 0;
	spurs_waited = false;
	spurs_entered_wait = false;

	int_ctrl[0].clear();
	int_ctrl[1].clear();
	int_ctrl[2].clear();

	gpr[1]._u32[3] = 0x3FFF0; // initial stack frame pointer
}

void spu_thread::cpu_return()
{
	if (get_type() >= spu_type::raw)
	{
		if (status_npc.fetch_op([this](status_npc_sync_var& state)
		{
			if (state.status & SPU_STATUS_RUNNING)
			{
				// Save next PC and current SPU Interrupt Status
				// Used only by RunCtrl stop requests
				state.status &= ~SPU_STATUS_RUNNING;
				state.npc = pc | +interrupts_enabled;
				return true;
			}

			return false;
		}).second)
		{
			status_npc.notify_one();
		}
	}
	else if (is_stopped())
	{
		ch_in_mbox.clear();

		if (ensure(group->running)-- == 1)
		{
			u32 last_stop = 0;
			{
				lv2_obj::notify_all_t notify;
				std::lock_guard lock(group->mutex);
				group->run_state = SPU_THREAD_GROUP_STATUS_INITIALIZED;

				if (!group->join_state)
				{
					group->join_state = SYS_SPU_THREAD_GROUP_JOIN_ALL_THREADS_EXIT;
				}

				for (const auto& thread : group->threads)
				{
					if (thread && thread.get() != this && thread->status_npc.load().status >> 16 == SYS_SPU_THREAD_STOP_THREAD_EXIT)
					{
						// Wait for all threads to have error codes if exited by sys_spu_thread_exit
						for (u32 status; !thread->exit_status.try_read(status)
							|| status != thread->last_exit_status;)
						{
							utils::pause();
						}
					}
				}

				if (status_npc.load().status >> 16 == SYS_SPU_THREAD_STOP_THREAD_EXIT)
				{
					// Set exit status now, in conjunction with group state changes
					exit_status.set_value(last_exit_status);
				}

				last_stop = group->stop_count;

				if (last_stop == umax)
				{
					// Restart with some high count to preserve some meaning
					group->stop_count = 1000;
				}
				else
				{
					group->stop_count++;
				}

				if (const auto ppu = std::exchange(group->waiter, nullptr))
				{
					// Send exit status directly to the joining thread
					ppu->gpr[4] = group->join_state;
					ppu->gpr[5] = group->exit_status;
					group->join_state.release(0);
					lv2_obj::awake(ppu);
				}
			}

			// Notify on last thread stopped
			group->stop_count.notify_all();

			// Wait for terminators manually if needed (ensuring they quit before value-wrapping)
			while (last_stop == umax && group->wait_term_count)
			{
				std::this_thread::yield();
			}
		}
		else if (status_npc.load().status >> 16 == SYS_SPU_THREAD_STOP_THREAD_EXIT)
		{
			exit_status.set_value(last_exit_status);
		}
	}
}

extern thread_local std::string(*g_tls_log_prefix)();

#if defined(RPCS3_WEB_INTERPRETER_ONLY) || defined(RPCS3_PORTABLE_SPU_INTERPRETER)
// Returns true on a thread stop and false at a browser execution-slice boundary.
// Escapes longjmp out of here. Native portable-interpreter execution stays unbounded.
#if defined(RPCS3_WEB_INTERPRETER_ONLY)
using spu_web_candidate_cache = spu_web::verified_dispatch_cache<SPU_CHAIN_CACHE_SLOTS, g_spu_web_cache_profile_enabled, true>;
static NEVER_INLINE bool spu_web_interpreter_loop(spu_thread& spu, const spu_interpreter_rt& table, u32 index, spu_web_candidate_cache& candidate_cache, spu_chain_context& chain)
#else
static NEVER_INLINE bool spu_web_interpreter_loop(spu_thread& spu, const spu_interpreter_rt& table, [[maybe_unused]] u32 index)
#endif
{
#if defined(RPCS3_WEB_INTERPRETER_ONLY)
	u32 web_progress_batch = 0;
	// Keep preferences across slices; only the unpublished diagnostic batch resets.
	candidate_cache.observations = {};
	u32 web_slice_iterations = 0;
	const bool web_slice_enabled = g_spu_web_execution_slices.load();
#endif

	// True when the previous instruction branched: pc is then a block start, the only kind of
	// address a compiled program can begin at (the miss recorder analyses those)
	bool at_branch_target = true;
#if defined(RPCS3_WEB_INTERPRETER_ONLY)
	const u32 stats_slot = index % g_spu_web_stats.size();
	auto& stats = g_spu_web_stats[stats_slot];
	// Diagnostic counters stay local; publish once per 1024 loop iterations. Escapes may leave
	// an unpublished tail, so these are diagnostic lower bounds, not exact accounting.
	bool profile_dispatch = g_spu_web_dispatch_profile.load();
	const bool cache_dispatch = g_spu_web_dispatch_cache.load();
	// The worker sets the execution policy before boot. Keep the same policy
	// across this slice, including the AOT miss and interpreter fallback paths.
	const bool strict_aot = g_web_strict_aot.load();
	const u32 chain_spans = cache_dispatch ? g_spu_web_chain_span_count.load() : 0;
	std::array<const spu_web_chain_span*, 64> chain_span_cache{};
	const auto find_chain_span = [&](u32 index) -> const spu_web_chain_span*
	{
		const auto contains = [index](const spu_web_chain_span& span) { return index >= span.begin && index < span.end; };
		auto& cached = chain_span_cache[(index >> 12) % chain_span_cache.size()];
		if (cached && contains(*cached))
			return cached;
		const auto end = g_spu_web_chain_spans.begin() + chain_spans;
		const auto found = std::find_if(g_spu_web_chain_spans.begin(), end, contains);
		if (found == end)
			return nullptr;
		cached = &*found;
		return cached;
	};
	const spu_web_chain_span* last_chain_span = nullptr;
	const spu_web_chain_span* last_peer_chain_span = nullptr;
#ifdef __wasm32__
	static_assert(sizeof(spu.state) == 4 && sizeof(g_spu_web_aot_lists[0]) == 4);
	static_assert(sizeof(spu_chain_context) == 64 && offsetof(spu_chain_context, edge_slots) == 44 &&
		offsetof(spu_chain_context, fused_blocks) == 52 && offsetof(spu_chain_context, region_runners) == 56 &&
		offsetof(spu_chain_context, wgsl_entries) == 60);
#else
	static_assert(sizeof(spu.state) == 4 && sizeof(g_spu_web_aot_lists[0]) == sizeof(uptr));
#endif
	static_assert(sizeof(spu_web_dispatch_stats::edge) == sizeof(spu_chain_edge));
	chain.pc = reinterpret_cast<uptr>(&spu.pc);
	chain.failure = reinterpret_cast<uptr>(&spu.block_failure);
	chain.state = reinterpret_cast<uptr>(&spu.state);
	chain.lists = reinterpret_cast<uptr>(g_spu_web_aot_lists.data());
	chain.cache = reinterpret_cast<uptr>(candidate_cache.direct_chain_entries());
	chain.edge_slots = reinterpret_cast<uptr>(stats.edges.data());
	u32 profile_iterations = 0;
	u64 attempts = stats.attempts.load(), rejected = stats.rejected.load();
	u64 table_syncs = stats.table_syncs.load(), interpreted = stats.interpreted.load();
	u64 same_pc = stats.same_pc.load();
	const auto cache_before = [&]
	{
		spu_web_candidate_cache::counters counts{};
		if constexpr (g_spu_web_cache_profile_enabled)
		{
			counts.cold = stats.cache_cold.load();
			counts.generation_misses = stats.cache_generation_misses.load();
			counts.preferred_hits = stats.cache_hits.load();
			counts.preferred_rejections = stats.cache_rejections.load();
		}
		return counts;
	}();
	const auto publish_cache_observations = [&]
	{
		if constexpr (g_spu_web_cache_profile_enabled)
		{
			const auto& counts = candidate_cache.observations;
			stats.cache_cold.store(cache_before.cold + counts.cold);
			stats.cache_generation_misses.store(cache_before.generation_misses + counts.generation_misses);
			stats.cache_hits.store(cache_before.preferred_hits + counts.preferred_hits);
			stats.cache_rejections.store(cache_before.preferred_rejections + counts.preferred_rejections);
		}
	};
	// The host installs the registry's table base once, before any guest code runs, and the registry
	// only grows from there, so the dispatch path reads both of these outside its hot path
	const u32 registered_hot_base = spu_web_hot_table_base();
	// Strict AOT workers do not reserve a runtime-compilation table range.
	const u32 hot_base = registered_hot_base ? registered_hot_base : umax;
	// Compiled programs come from the offline bundle (placed on this worker) and from the recompilers'
	// registry (present once the host installed its table base); either makes the dispatch path live
#ifdef RPCS3_STATIC_SPU_LINK
	const bool aot_ready = true;
#else
	const bool aot_ready = rpcs3_web_spu_aot_worker_ready() != 0 || registered_hot_base != 0;
#endif
	// The highest function table index this worker holds; the registry is in index order, so a
	// published index at or below it is placed here
	u32 hot_placed = rpcs3_web_spu_hot_sync();
	u32 last_dispatch_entry = SPU_LS_SIZE;
	const bool single_block = g_spu_web_single_block.load();
	const bool capture_dispatch = g_spu_web_capture_mode.load() == spu_web_capture_mode::fault;
	struct
	{
		u32 opcode = 0;
		u32 exit = 0;
		u32 blocks = 0;
		u32 reason = umax;
	} last_dispatch;
	// Capture/watch state is used by dispatch code outside the JSPI-only block
	// below, so it must be declared in both configurations.
	const auto capture_mode = g_spu_web_capture_mode.load();
	const bool capture_live = capture_mode == spu_web_capture_mode::live;
	const bool capture_entry = capture_mode == spu_web_capture_mode::entry;
	const bool capture_call = capture_mode == spu_web_capture_mode::call;
	const bool capture_ls_write = capture_mode == spu_web_capture_mode::ls_write;
	const u32 watched_address = capture_live || capture_entry || capture_call || capture_ls_write ? +g_spu_web_watch_ls_address : umax;
	const u32 watched_word = capture_live || capture_entry || capture_ls_write ? +g_spu_web_capture_dma_opcode : umax;
	const bool valid_watch_address = watched_address < SPU_LS_SIZE && !(watched_address & 3);
	const bool watch_instruction = valid_watch_address && (capture_ls_write || watched_word != umax);
	bool watch_armed = false;
	u32 previous_word = 0;
	u32 watch_dma_cursor = s_spu_web_dma_history_cursor;
#ifdef RPCS3_WEB_JSPI
	// GPU-eligible kernels write only GPRs and the PC. Keep that result provisional
	// until the current local-store image passes a prebuilt Wasm continuation's verifier.
	std::array<v128, 128> wgsl_input;
	u32 wgsl_entry = 0;
	u32 pending_wgsl = umax;
	bool retry_wasm = false;
	const auto mlaa_mode = g_spu_web_mlaa_mode.load();
	const bool mlaa_compact_verify = mlaa_mode == spu_web_mlaa_mode::verify || mlaa_mode == spu_web_mlaa_mode::verify_compact;
	const bool mlaa_compact_enabled = mlaa_compact_verify || mlaa_mode == spu_web_mlaa_mode::hle ||
		mlaa_mode == spu_web_mlaa_mode::hle_without_transpose || mlaa_mode == spu_web_mlaa_mode::hle_compact;
	const bool mlaa_compact_only = mlaa_mode == spu_web_mlaa_mode::hle_compact || mlaa_mode == spu_web_mlaa_mode::verify_compact;
	const auto check_watched_instruction = [&](const char* phase, u32 entry)
	{
		if (!watch_instruction || (capture_ls_write && g_spu_web_capture_dma_state.load() == 2))
			return;

		const u32 word = spu._ref<be_t<u32>>(watched_address);
		if (capture_entry)
		{
			if (spu.pc == watched_address && word == watched_word)
				spu_web_capture_local_store(spu, spu.pc, SPU_LS_SIZE);
			return;
		}
		const u32 dma_end = s_spu_web_dma_history_cursor;
		const u32 dma_begin = std::exchange(watch_dma_cursor, dma_end);
		const u32 old_word = std::exchange(previous_word, word);
		const bool matches = word == watched_word;
		if (std::exchange(watch_armed, capture_ls_write ? !matches : matches) && matches == capture_ls_write)
		{
			// Normal workload switches replace the image with a DMA GET.
			// Log a change only if the last covering GET can't explain it.
			for (u32 i = 0; i < std::min(dma_end - dma_begin, spu_web_dma_history_size); ++i)
			{
				const auto& dma = s_spu_web_dma_history[(dma_end - 1 - i) % spu_web_dma_history_size];
				if (dma.thread != spu.id || !dma.is_get || dma.size < sizeof(u32) ||
					watched_address - dma.lsa > dma.size - sizeof(u32))
					continue;
				if (dma.watched_word == word)
					return;
				break;
			}
			std::fprintf(stderr, "RPCS3 Web SPU instruction changed: thread=0x%x phase=%s entry=0x%05x pc=0x%05x ls=0x%05x old=0x%08x new=0x%08x\n",
				spu.id, phase, entry, spu.pc, watched_address, old_word, word);
			spu_web_capture_local_store(spu, capture_ls_write ? entry : watched_address, SPU_LS_SIZE);
		}
	};
	const auto count_wgsl = [&](u32 result)
	{
		g_spu_web_wgsl_dispatches++;
		g_spu_web_wgsl_regions += result >> 31;
		g_spu_web_wgsl_instructions += (result >> 18) & 0x1fff;
		if (capture_live)
		{
			s_spu_web_wgsl_history[s_spu_web_wgsl_history_cursor++ % spu_web_wgsl_history_size] = {spu.id, wgsl_entry, result & 0x3fffc};
		}
	};
	const auto restore_wgsl_input = [&]
	{
		if (profile_dispatch) stats.wgsl_rollbacks++;
		spu_web_wgsl_finish(false);
		spu.gpr = wgsl_input;
		spu.pc = wgsl_entry;
		pending_wgsl = umax;
		retry_wasm = true;
	};
#endif
#endif

	// Re-entered after an escape longjmp as well, so restore the interpreter's setting here
	spu.allow_interrupts_in_cpu_work = true;

	while (true)
	{
		bool observe_call = false;
#if defined(RPCS3_WEB_INTERPRETER_ONLY)
#ifdef RPCS3_WEB_JSPI
		if (capture_call && valid_watch_address)
		{
			spu_web_capture_call(spu, watched_address);
			// Chaining can cross both the call and return before the capture sees either PC.
			observe_call = g_spu_web_capture_dma_state.load() != 2;
		}
		check_watched_instruction("between dispatches", last_dispatch_entry);
		if (pending_wgsl != umax && (spu.state || (web_slice_enabled && web_slice_iterations >= 65535)))
			restore_wgsl_input();
#endif
		// V8 cannot replace an active Liftoff invocation with optimized Wasm. Let this
		// hot function return periodically, at a compiled-block boundary, so its next
		// invocation can enter optimized code. Keep guest scheduling state unchanged.
		if (web_slice_enabled && ++web_slice_iterations >= 65536 && at_branch_target)
		{
			if (profile_dispatch)
			{
				stats.attempts.store(attempts);
				stats.rejected.store(rejected);
				stats.table_syncs.store(table_syncs);
				stats.interpreted.store(interpreted);
				stats.same_pc.store(same_pc);
			publish_cache_observations();
			}
			if (web_progress_batch)
			{
				g_spu_web_instruction_count += web_progress_batch;
				g_spu_web_last_pc[index % std::size(g_spu_web_last_pc)] = spu.pc;
			}
			return false;
		}
#endif
		if (spu.state) [[unlikely]]
		{
			if (spu.check_state())
				return true;
		}

#if defined(RPCS3_WEB_INTERPRETER_ONLY)
		// Only a block start can be the entry of a compiled program, and a pc is one exactly when the
		// previous instruction branched to it
#ifdef RPCS3_WEB_JSPI
		if (mlaa_mode != spu_web_mlaa_mode::disabled && pending_wgsl == umax && at_branch_target)
		{
			const u32 pc = spu.pc;
			const bool transpose_only = mlaa_mode == spu_web_mlaa_mode::verify_transpose || mlaa_mode == spu_web_mlaa_mode::hle_transpose;
			if (!transpose_only && mlaa_mode != spu_web_mlaa_mode::hle_runs && !mlaa_compact_only &&
				(pc == spu_mlaa_entry || (mlaa_mode == spu_web_mlaa_mode::verify && pc == spu_mlaa_return)) &&
				spu_web_mlaa_step(spu, mlaa_mode))
			{
				check_watched_instruction("native MLAA", pc);
				continue;
			}
			if (!transpose_only && mlaa_mode != spu_web_mlaa_mode::hle_edges && !mlaa_compact_only &&
				(pc == spu_mlaa_run_entry || (mlaa_mode == spu_web_mlaa_mode::verify && pc == spu_mlaa_run_return)) &&
				spu_web_mlaa_run_step(spu, mlaa_mode))
			{
				check_watched_instruction("native MLAA", pc);
				continue;
			}
			if (mlaa_compact_enabled && (pc == spu_mlaa_compact_entry || (mlaa_compact_verify && pc == spu_mlaa_compact_return)) &&
				spu_web_mlaa_compact_step(spu, mlaa_compact_verify))
			{
				check_watched_instruction("native MLAA", pc);
				continue;
			}
			const bool verify_transpose = mlaa_mode == spu_web_mlaa_mode::verify_transpose;
			if ((transpose_only || mlaa_mode == spu_web_mlaa_mode::hle) &&
				(pc == spu_mlaa_transpose_entry || (verify_transpose &&
					std::ranges::find(spu_mlaa_transpose_returns, pc) != spu_mlaa_transpose_returns.end())) &&
				spu_web_mlaa_transpose_step(spu, verify_transpose))
			{
				check_watched_instruction("native MLAA", pc);
				continue;
			}
		}

		// WGSL regions can fuse across indirect branches. Keep the SPU's
		// interrupt checks in prebuilt Wasm while interrupts are enabled.
		if (at_branch_target && pending_wgsl == umax && !std::exchange(retry_wasm, false) &&
			(!spu.interrupts_enabled || profile_dispatch) && !g_spu_web_wgsl_entries.empty()) [[unlikely]]
		{
			const u32 pc = spu.pc & 0x3fffc;
			const u64 key = (u64{pc} << 32) | +spu._ref<be_t<u32>>(pc);
			const bool matches = g_spu_web_wgsl_entries.contains(key);
			if (matches && spu.interrupts_enabled)
				stats.wgsl_interrupt_skips++;
			if (matches && !spu.interrupts_enabled)
			{
				if (profile_dispatch) stats.wgsl_attempts++;
				const bool verify_exit = g_web_strict_aot;
				if (verify_exit) wgsl_input = spu.gpr;
				const double dispatch_start = profile_dispatch ? emscripten_get_now() : 0.0;
				const u32 result = spu_web_wgsl_dispatch(pc, spu.gpr.data(), spu._ptr<u8>(0), verify_exit);
				if (profile_dispatch)
				{
					stats.wgsl_wait_us += static_cast<u64>((emscripten_get_now() - dispatch_start) * 1000.0);
					if (result == umax) stats.wgsl_rejected++;
				}
				check_watched_instruction("WGSL handoff", pc);
				if (result != umax)
				{
					// The result carries the local-store PC, the instruction count, and the region flag.
					spu.pc = result & 0x3fffc;
					wgsl_entry = pc;
					if (verify_exit)
					{
						pending_wgsl = result;
					}
					else count_wgsl(result);
					continue;
				}
			}
		}
#endif
		const u64 failures_before_dispatch = strict_aot ? +spu.block_failure : 0;
		const u32 aot_epoch = strict_aot ? +g_spu_web_aot_list_epoch : 0;
		u32 aot_candidates = 0;
		u32 aot_last_candidate = 0;
		bool aot_same_pc = false;
		if (profile_dispatch && ++profile_iterations == 1024)
		{
			profile_iterations = 0;
			stats.attempts.store(attempts);
			stats.rejected.store(rejected);
			stats.table_syncs.store(table_syncs);
			stats.interpreted.store(interpreted);
			stats.same_pc.store(same_pc);
			publish_cache_observations();
		}
		if (aot_ready && at_branch_target)
		{
			if (const auto list = g_spu_web_aot_lists[(spu.pc & 0x3fffc) / 4].load())
			{
				aot_candidates = list->count;
				// A program whose local-store verification fails increments block_failure and returns
				// through spu_dispatch; any other return means it ran, whatever it did to pc.
				const u32 pc_before = spu.pc;
				const u32 opcode_before = capture_dispatch ? +spu._ref<be_t<u32>>(pc_before) : 0;
				bool ran = false;
				bool chained = false;

				// Compiled code takes interrupts at its own spu_check_interrupts sites, as the native
				// recompiled path does; cpu_work must not redirect pc underneath it
				spu.allow_interrupts_in_cpu_work = false;
				candidate_cache.sync_epoch(g_spu_web_aot_list_epoch.load());
				u8* const ls_ptr = spu._ptr<u8>(0);

				const u32 selected = candidate_cache.find(pc_before, list, list->count, [&](u32 i)
				{
					const u32 index = list->indices[i];
					aot_last_candidate = index;
					if (index >= hot_base) [[unlikely]]
					{
						// A program one of the recompilers built: this worker must have placed its
						// registry entry, and the registry only ever grows
						if (index > hot_placed)
						{
							hot_placed = rpcs3_web_spu_hot_sync();
							if (profile_dispatch) table_syncs++;
						}
						if (index > hot_placed)
						{
							if (g_spu_web_hot_skipped++ < 16)
							{
								spu_log.error("SPU hot program at 0x%05x (table %u, base %u, placed up to %u, registry %u) not placed on this worker; skipped", spu.pc, index, hot_base, hot_placed, spu_web_hot_count());
							}
							return false;
						}
					}
					const u64 failures = spu.block_failure;
					chained = false;
					const auto contains_index = [index](const spu_web_chain_span& span)
					{
						return index >= span.begin && index < span.end;
					};
					if (!last_chain_span || !contains_index(*last_chain_span))
					{
						last_chain_span = find_chain_span(index);
					}
					// Once the watched value is present, identify the AOT block that changes it.
					const bool observe_store = watch_armed && g_spu_web_capture_dma_state.load() != 2;
					if (!single_block && last_chain_span && !observe_call && !observe_store)
					{
						const auto& span = *last_chain_span;
						candidate_cache.set_direct_target(pc_before, index);
#ifdef RPCS3_STATIC_SPU_LINK
						chain.table_begin = 1u;
						chain.table_end = 0x100000u;
#else
						chain.table_begin = span.begin;
						chain.table_end = span.end;
#endif
						chain.target = index;
						chain.budget = web_slice_enabled ? std::min<u32>(1024, 65536 - web_slice_iterations) : 16384;
						u32 chain_runner = span.runner;
#ifdef RPCS3_WEB_JSPI
						const bool mlaa_needs_wgsl_breakout =
#ifdef RPCS3_STATIC_SPU_LINK
							(mlaa_mode == spu_web_mlaa_mode::verify || mlaa_mode == spu_web_mlaa_mode::verify_compact || mlaa_mode == spu_web_mlaa_mode::verify_transpose);
#else
							(mlaa_mode != spu_web_mlaa_mode::disabled);
#endif
						if (span.wgsl_runner && (mlaa_needs_wgsl_breakout || !g_spu_web_wgsl_entries.empty()))
						{
							chain_runner = span.wgsl_runner;
							chain.wgsl_entries = reinterpret_cast<uptr>(g_spu_web_dispatch_boundaries.data());
						}
#endif
						u32 runner = span.region_runners ? span.region_runners[index - span.begin] : 0;
						if (!runner) runner = chain_runner;
						if (span.profile_runner)
						{
							chain.profile_clock = chain.profile_clock * 1664525u + 1013904223u;
							if (((chain.profile_clock >> 16) & 1023) == 0) runner = span.profile_runner;
						}
						chain.region_runners = span.region_handoff ? reinterpret_cast<uptr>(span.region_runners) : 0;
						const u32 budget = chain.budget;
						u32 completed = 0;
						const spu_web_chain_span* active_span = &span;
						if (profile_dispatch) stats.chain_calls.raw()++;
						do
						{
							chain.fused_blocks = 0;
							const bool profile_region = profile_dispatch && runner != chain_runner && runner != active_span->profile_runner;
							if (profile_region) stats.region_calls.raw()++;
							reinterpret_cast<spu_web_aot_func_t>(static_cast<uptr>(runner))(&spu, ls_ptr, reinterpret_cast<uptr>(&chain));
							completed += chain.completed;
							if (profile_region)
							{
								stats.region_blocks.raw() += chain.completed;
								stats.fused_blocks.raw() += chain.fused_blocks;
							}
#ifdef RPCS3_WEB_JSPI
							// Check before continuing a chain in this slice. Other exits already reach the dispatcher.
							if ((chain.reason == SPU_CHAIN_RESUME || chain.reason == SPU_CHAIN_OTHER_MODULE) &&
								chain.completed && spu_web_is_dispatch_boundary(spu.pc))
							{
								chain.reason = SPU_CHAIN_WGSL;
								break;
							}
#endif
							if (chain.reason == SPU_CHAIN_RESUME)
							{
								if (chain.target < active_span->begin || chain.target >= active_span->end)
								{
									chain.reason = SPU_CHAIN_OTHER_MODULE;
									break;
								}
								const u32 next_runner = active_span->region_runners[chain.target - active_span->begin];
								runner = next_runner ? next_runner : chain_runner;
							}
#ifdef RPCS3_WEB_JSPI
							else if (chain.reason == SPU_CHAIN_OTHER_MODULE && chain.completed && completed < budget && strict_aot &&
								!capture_live && !capture_entry && !capture_call && g_spu_web_wgsl_entries.empty() && !spu.state)
							{
								const u32 next_pc = spu.pc;
								const auto next_list = g_spu_web_aot_lists[(next_pc & 0x3fffc) / 4].load();
								u32 candidate = 0;
								if (!next_list || !next_list->count ||
									(next_list->count > 1 && !candidate_cache.cached_candidate(next_pc, next_list, next_list->count, candidate)))
									break;
								const u32 next_target = next_list->indices[candidate];
								const auto contains_target = [next_target](const spu_web_chain_span& peer)
								{
									return next_target >= peer.begin && next_target < peer.end;
								};
								const spu_web_chain_span* destination = last_peer_chain_span;
								const bool cached_peer = destination && contains_target(*destination);
								if (!cached_peer)
								{
									destination = find_chain_span(next_target);
								}
								if (!destination || destination == active_span || destination->profile_runner)
									break;
								last_peer_chain_span = active_span;
								active_span = destination;
								if (profile_dispatch)
								{
									stats.chain_peer_handoffs.fetch_add(1, std::memory_order_relaxed);
									if (cached_peer)
										stats.chain_peer_span_hits.fetch_add(1, std::memory_order_relaxed);
								}
								chain.table_begin = active_span->begin;
								chain.table_end = active_span->end;
								chain.target = next_target;
								chain_runner = active_span->runner;
								if (active_span->wgsl_runner && mlaa_mode != spu_web_mlaa_mode::disabled)
								{
									chain_runner = active_span->wgsl_runner;
									chain.wgsl_entries = reinterpret_cast<uptr>(g_spu_web_dispatch_boundaries.data());
								}
								const u32 next_runner = active_span->region_runners ? active_span->region_runners[next_target - active_span->begin] : 0;
								runner = next_runner ? next_runner : chain_runner;
								chain.region_runners = active_span->region_handoff ? reinterpret_cast<uptr>(active_span->region_runners) : 0;
							}
#endif
							else break;
							chain.budget = budget - completed;
						} while (completed < budget);
						chain.completed = completed;
						chain.budget = budget;
						chained = true;
						if (profile_dispatch)
						{
							stats.chain_blocks.raw() += chain.completed;
							if (chain.reason < stats.chain_exits.size())
								stats.chain_exits[chain.reason].fetch_add(1, std::memory_order_relaxed);
						}
					}
					if (!chained) reinterpret_cast<spu_web_aot_func_t>(static_cast<uptr>(index))(&spu, ls_ptr, 0);
#ifdef RPCS3_WEB_JSPI
					check_watched_instruction("prebuilt Wasm", pc_before);
#endif
					// A downstream rejection does not undo earlier completed blocks.
					ran = chained ? chain.completed != 0 : spu.block_failure == failures;
					if (cache_dispatch)
					{
						candidate_cache.set_direct_target(pc_before, ran ? index : 0);
					}
					if (profile_dispatch)
					{
						attempts += chained ? chain.completed + (chain.reason == SPU_CHAIN_REJECTED) : 1;
						rejected += chained ? chain.reason == SPU_CHAIN_REJECTED : !ran;
					}
					if (ran && index >= hot_base) spu_web_note_hot_dispatch(index - hot_base, stats_slot);
					return ran;
				}, cache_dispatch, ls_ptr);
				ran = selected < list->count;
#ifdef RPCS3_WEB_JSPI
				if (ran && pending_wgsl != umax)
				{
					spu_web_wgsl_finish(true);
					count_wgsl(std::exchange(pending_wgsl, umax));
				}
#endif
				if (chained && chain.completed != 0 && chain.reason == SPU_CHAIN_REJECTED && cache_dispatch)
				{
					if (const auto rejected_list = g_spu_web_aot_lists[(spu.pc & 0x3fffc) / 4].load())
					{
						candidate_cache.note_rejected(spu.pc, rejected_list, rejected_list->count);
					}
				}
				u32 completed_blocks = chained ? chain.completed : 1;
				bool interpret_tail = chained ? (chain.reason == SPU_CHAIN_INTERPRET) : (spu.pc == pc_before);
				if (ran && completed_blocks)
				{
					last_dispatch_entry = pc_before;
					if (capture_dispatch)
						last_dispatch = {opcode_before, spu.pc, completed_blocks, chained ? chain.reason : umax};
				}

				if (!single_block && !observe_call && (!chained || chain.reason == SPU_CHAIN_OTHER_MODULE) && ran && cache_dispatch && !interpret_tail)
				{
					const u32 budget = web_slice_enabled ? std::min<u32>(1024, 65536 - web_slice_iterations) : 1024;
					for (u32 n = completed_blocks; n < budget; ++n)
					{
						if (spu.state) [[unlikely]] break;
						const u32 step_pc = spu.pc;
#ifdef RPCS3_WEB_JSPI
						if (spu_web_is_dispatch_boundary(step_pc))
							break;
#endif
						const auto next_list = g_spu_web_aot_lists[(step_pc & 0x3fffc) / 4].load();
						u32 cand = 0;
						if (!next_list || !candidate_cache.cached_candidate(step_pc, next_list, next_list->count, cand)) break;
						const u32 next_index = next_list->indices[cand];
						if (chain_spans && next_index < hot_base) break;
						if (next_index >= hot_base && next_index > hot_placed) [[unlikely]] break;
						const u64 step_failures = spu.block_failure;
						const u32 step_opcode = capture_dispatch ? +spu._ref<be_t<u32>>(step_pc) : 0;
						reinterpret_cast<spu_web_aot_func_t>(static_cast<uptr>(next_index))(&spu, ls_ptr, 0);
#ifdef RPCS3_WEB_JSPI
						check_watched_instruction("prebuilt Wasm", step_pc);
#endif
						if (spu.block_failure != step_failures) [[unlikely]]
						{
							candidate_cache.note_rejected(step_pc, next_list, next_list->count);
							if (profile_dispatch) { attempts++; rejected++; }
							if constexpr (g_spu_web_cache_profile_enabled) ++candidate_cache.observations.preferred_rejections;
							break;
						}
						if constexpr (g_spu_web_cache_profile_enabled) ++candidate_cache.observations.preferred_hits;
						last_dispatch_entry = step_pc;
						if (capture_dispatch)
							last_dispatch = {step_opcode, spu.pc, 1, umax};
						completed_blocks++;
						if (profile_dispatch) attempts++;
						if (next_index >= hot_base) spu_web_note_hot_dispatch(next_index - hot_base, stats_slot);
						if (spu.pc == step_pc)
						{
							interpret_tail = true;
							break;
						}
					}
					if (!chained && profile_dispatch && completed_blocks > 1)
					{
						stats.chain_calls.raw()++;
						stats.chain_blocks.raw() += completed_blocks;
					}
				}

				spu.allow_interrupts_in_cpu_work = true;
				if (chained && chain.reason == SPU_CHAIN_STATE && !completed_blocks) continue;

				if (ran)
				{
					aot_same_pc = interpret_tail;
					const u32 blocks_ran = completed_blocks;
					s_spu_web_pending_dispatches += blocks_ran;
					if (s_spu_web_pending_dispatches >= 1024)
					{
						spu_web_flush_dispatches(index);
						// A replay can arm profiling after this worker has entered an unbounded slice.
						if (!profile_dispatch)
							profile_dispatch = g_spu_web_dispatch_profile.load();
					}
					if (blocks_ran > 1) web_slice_iterations += blocks_ran - 1;
					if (profile_dispatch) same_pc += chained ? (spu.pc == pc_before) : interpret_tail;
					// A program that returns at its own entry handed this instruction to the interpreter
					// (stop, halt, interrupt state change): execute exactly one instruction below
					if (!interpret_tail)
					{
						continue;
					}
				}
				else
				{

				stats.fallbacks.raw()++;
				const u32 old_epoch = g_spu_web_aot_list_epoch.load();
				if (!strict_aot && spu_web_try_compile(spu) && g_spu_web_aot_list_epoch.load() != old_epoch)
				{
					continue;
				}

				if (g_spu_web_fallback_histogram)
				{
					g_spu_web_fallback_listed[(spu.pc & 0x3fffc) / 4]++;
					spu_web_note_fallback_sample(spu);
					spu_web_record_miss(spu);
				}
				}
			}
			else
			{
				// A pc the bundle has no program for: compile immediately on first visit (default threshold = 1)
				// and re-dispatch straight into compiled Wasm without interpreting.
				auto& visits = g_spu_web_fallback_unlisted[(spu.pc & 0x3fffc) / 4];

				if (!strict_aot && visits.load() < g_spu_web_hot_threshold) [[unlikely]]
				{
					if (++visits == g_spu_web_hot_threshold.load())
					{
						if (spu_web_try_compile(spu))
						{
							continue;
						}
						if (g_spu_web_fallback_histogram) spu_web_record_miss(spu);
					}
				}
			}
		}
		extern bool spu_web_llvm_is_enabled();
		if (strict_aot && !spu_web_llvm_is_enabled() && !g_spu_web_allow_interp_fallback.load()) [[unlikely]]
		{
			if (aot_ready && at_branch_target && !aot_same_pc &&
				(spu_web_link_aot_overlay(spu) || aot_epoch != g_spu_web_aot_list_epoch.load()))
			{
				continue;
			}
#ifdef RPCS3_WEB_JSPI
			if (pending_wgsl != umax)
			{
				static atomic_t<u32> reported{0};
				if (reported++ < 16)
					std::fprintf(stderr, "RPCS3 Web SPU WGSL exit rejected: entry=0x%05x exit=0x%05x; retrying prebuilt Wasm\n", wgsl_entry, spu.pc);
				restore_wgsl_input();
				continue;
			}
#endif
			const u32 watch = g_spu_web_watch_ls_address;
			const u32 opcode = g_spu_web_capture_dma_opcode;
			const u32 live_word = spu._ref<be_t<u32>>(spu.pc);
			const auto capture_mode = g_spu_web_capture_mode.load();
			const bool fault_capture = capture_mode == spu_web_capture_mode::fault;
			const bool live_capture = capture_mode == spu_web_capture_mode::live &&
				(watch == umax || watch == spu.pc) && (opcode == umax || opcode == live_word);
			if (fault_capture || live_capture || (!capture_ls_write && capture_mode != spu_web_capture_mode::event_wait && spu.pc == watch && opcode == live_word))
			{
				if (fault_capture && last_dispatch_entry < SPU_LS_SIZE)
				{
					std::fprintf(stderr, "RPCS3 Web SPU preceding dispatch: thread=0x%x entry=0x%05x opcode_before=0x%08x opcode_now=0x%08x exit=0x%05x blocks=%u reason=%u\n",
						spu.id, last_dispatch_entry, last_dispatch.opcode, +spu._ref<be_t<u32>>(last_dispatch_entry),
						last_dispatch.exit, last_dispatch.blocks, last_dispatch.reason);
				}
				// An SPU can generate or relocate instructions after DMA. Preserve
				// the matching local-store window when no DMA source was observed.
				spu_web_capture_local_store(spu, spu.pc, fault_capture || live_capture ? SPU_LS_SIZE : 0x4000);
				if (fault_capture || live_capture)
				{
					spu_web_dump_dma_history(spu, fault_capture ? "continuation" : "live");
				}
			}
			const u32 entry = spu.group ? spu.group->imgs[spu.index].first : 0;
			u32 source = 0;
			u32 source_word = 0;
			if (spu.group)
			{
				for (const auto& segment : spu.group->imgs[spu.index].second)
				{
					const u32 offset = spu.pc - segment.ls;
					if (segment.type == SYS_SPU_SEGMENT_TYPE_COPY && segment.size >= 4 && offset <= segment.size - 4)
					{
						source = segment.addr + offset;
						if (vm::check_addr<4>(source)) source_word = vm::read32(source);
					}
				}
			}
			fmt::throw_exception("SPU AOT fail-closed: no compiled continuation for thread 0x%x '%s', image entry 0x%05x, LS PC 0x%05x (opcode 0x%08x, candidates %u, last table index %u, hot base %u, hot placed %u, verification failures %u, interpreter exit %u, last dispatch entry 0x%05x, image source 0x%08x word 0x%08x)",
				spu.id, *spu.spu_tname.load(), entry, spu.pc, +spu._ref<be_t<u32>>(spu.pc), aot_candidates,
				aot_last_candidate, hot_base, hot_placed,
				+spu.block_failure - failures_before_dispatch, aot_same_pc, last_dispatch_entry, source, source_word);
		}
#endif

		const u32 op = spu._ref<be_t<u32>>(spu.pc);
		at_branch_target = !table.decode(op)(spu, {op});
		if (!at_branch_target)
			spu.pc += 4;

#if defined(RPCS3_WEB_INTERPRETER_ONLY)
		if (profile_dispatch) interpreted++;
		if (++web_progress_batch == 256)
		{
			g_spu_web_instruction_count += web_progress_batch;
			g_spu_web_last_pc[index % std::size(g_spu_web_last_pc)] = spu.pc;
			web_progress_batch = 0;
			if (!profile_dispatch)
				profile_dispatch = g_spu_web_dispatch_profile.load();
		}
#endif
	}
}
#endif

void spu_thread::cpu_task()
{
#ifdef __APPLE__
	pthread_jit_write_protect_np(true);
#endif
	start_time = 0;

	// Get next PC and SPU Interrupt status
	pc = status_npc.load().npc;

	// Note: works both on RawSPU and threaded SPU!
	set_interrupt_status((pc & 1) != 0);

	pc &= 0x3fffc;

	std::fesetround(FE_TOWARDZERO);

	gv_set_zeroing_denormals();

	g_tls_log_prefix = []
	{
		const auto cpu = static_cast<spu_thread*>(get_current_cpu_thread());

		static thread_local shared_ptr<std::string> name_cache;

		if (!cpu->spu_tname.is_equal(name_cache)) [[unlikely]]
		{
			cpu->spu_tname.peek_op([&](const shared_ptr<std::string>& ptr)
			{
				if (ptr != name_cache)
				{
					name_cache = ptr;
				}
			});
		}

		const auto type = cpu->get_type();

		if (u64 hash = cpu->block_hash)
		{
			return fmt::format("%sSPU[0x%07x] Thread (%s) [0x%05x: %s]", type >= spu_type::raw ? type == spu_type::isolated ? "Iso" : "Raw" : "", cpu->lv2_id, *name_cache.get(), cpu->pc, spu_block_hash_short{atomic_storage<u64>::load(hash)});
		}

		return fmt::format("%sSPU[0x%07x] Thread (%s) [0x%05x]", type >= spu_type::raw ? type == spu_type::isolated ? "Iso" : "Raw" : "", cpu->lv2_id, *name_cache.get(), cpu->pc);
	};

	if (get_type() == spu_type::threaded)
	{
		// Update thread name (spu_thread::lv2_id update)
		thread_ctrl::set_name(*group->threads[group->threads_map[index]], thread_name);
	}

	constexpr u32 invalid_spurs = 0u - 0x80;

	if (spurs_addr == 0)
	{
		// Evaluate it
		if (!group)
		{
			spurs_addr = invalid_spurs; // Some invalid non-0 address
		}
		else
		{
			const u32 arg = static_cast<u32>(group->args[group->threads_map[index]][1]);

			if (group->name.ends_with("CellSpursKernelGroup"sv) && vm::check_addr(arg))
			{
				spurs_addr = arg;
				group->spurs_running++;
			}
			else
			{
				spurs_addr = invalid_spurs;
			}
		}
	}

#if defined(RPCS3_WEB_INTERPRETER_ONLY)
	// No native gateway: the interpreter loop below dispatches to the recompilers' wasm modules
	if (false)
#else
	if (jit)
#endif
	{
		while (true)
		{
			if (state) [[unlikely]]
			{
				if (check_state())
					break;
			}

			if (_ref<u32>(pc) == 0x0u)
			{
				if (spu_thread::stop_and_signal(0x0))
					pc += 4;
				continue;
			}

			spu_runtime::g_gateway(*this, _ptr<u8>(0), nullptr);
		}

		if (unsavable && is_stopped(state - cpu_flag::stop))
		{
			spu_log.warning("Aborting unsaveable state");
		}

		// Print some stats
		(!group || group->stop_count < 5 ? spu_log.notice : spu_log.trace)("Stats: Block Weight: %u (Retreats: %u);", block_counter, block_failure);
	}
	else
	{
#if defined(RPCS3_WEB_INTERPRETER_ONLY) || defined(RPCS3_PORTABLE_SPU_INTERPRETER)
		// Browser execution calls the existing static interpreter table directly;
		// no generated gateway, dispatcher mirror or executable memory is needed.
		const auto& table = g_fxo->get<spu_interpreter_rt>();

		allow_interrupts_in_cpu_work = true;
		std::jmp_buf escape_context;
		spu_web_set_escape_context(&escape_context);

#if defined(RPCS3_WEB_INTERPRETER_ONLY)
		const u32 web_aot_slot = index % std::size(g_spu_web_aot_context);
		const u32 web_aot_mask = 1u << web_aot_slot;
		if (g_spu_web_aot_hold & web_aot_mask)
		{
			if (state && check_state())
			{
				spu_web_set_escape_context(nullptr);
				allow_interrupts_in_cpu_work = false;
				return;
			}

			g_spu_web_aot_context[web_aot_slot].release(this);
			g_spu_web_aot_ready_mask.fetch_or(web_aot_mask);
			g_spu_web_aot_ready_mask.notify_all();

			while ((g_spu_web_aot_hold & web_aot_mask) && !Emu.IsStopped())
			{
				if (!g_spu_web_aot_step_request[web_aot_slot].exchange(0))
				{
					g_spu_web_aot_step_request[web_aot_slot].wait(0);
					continue;
				}

				bool suspend = false;
				if (!setjmp(escape_context))
				{
					if (state && check_state())
					{
						suspend = true;
					}
					else
					{
						if (_ref<u32>(pc) == 0x0u)
						{
							if (spu_thread::stop_and_signal(0x0))
								pc += 4;
						}
						else
						{
							const u32 op = _ref<be_t<u32>>(pc);
							if (table.decode(op)(*this, {op}))
								pc += 4;
						}
						g_spu_web_instruction_count++;
						g_spu_web_last_pc[web_aot_slot] = pc;
					}
				}

				g_spu_web_aot_step_result[web_aot_slot] = pc;
				if (suspend)
				{
					g_spu_web_aot_context[web_aot_slot] = nullptr;
					g_spu_web_aot_ready_mask.fetch_and(~web_aot_mask);
				}
				g_spu_web_aot_step_complete[web_aot_slot].release(1);
				g_spu_web_aot_step_complete[web_aot_slot].notify_one();
				if (suspend)
				{
					spu_web_set_escape_context(nullptr);
					allow_interrupts_in_cpu_work = false;
					return;
				}
			}

			g_spu_web_aot_context[web_aot_slot] = nullptr;
			g_spu_web_aot_ready_mask.fetch_and(~web_aot_mask);
		}
#endif


#if defined(RPCS3_WEB_INTERPRETER_ONLY)
		// The pointee survives execution slices and escapes. Owning it outside the
		// setjmp region avoids indeterminate modified automatic state after longjmp.
		const auto candidate_cache = std::make_unique<spu_web_candidate_cache>();
		const auto chain_context = std::make_unique<spu_chain_context>();
#endif

		// The interpreter loop lives in its own function: a function containing setjmp has every call
		// inside it routed through a JS invoke trampoline under Emscripten's setjmp/longjmp support,
		// and that used to include the per-instruction dispatch. longjmp still unwinds through it.
		while (true)
		{
			if (setjmp(escape_context))
			{
#if defined(RPCS3_WEB_INTERPRETER_ONLY)
				spu_web_flush_dispatches(index);
#endif
				continue;
			}

#if defined(RPCS3_WEB_INTERPRETER_ONLY)
			// LLVM noinline alone does not survive Binaryen's single-caller inlining.
			// A volatile function pointer keeps the slice as a real Wasm call boundary.
			static auto* volatile run_slice = &spu_web_interpreter_loop;
			const bool stopped = run_slice(*this, table, index, *candidate_cache, *chain_context);
			spu_web_flush_dispatches(index);
#else
			const bool stopped = spu_web_interpreter_loop(*this, table, index);
#endif
			if (stopped)
			{
				break;
			}
		}
		spu_web_set_escape_context(nullptr);
		allow_interrupts_in_cpu_work = false;
#else
		ensure(spu_runtime::g_interpreter);

		allow_interrupts_in_cpu_work = true;

		while (true)
		{
			if (state) [[unlikely]]
			{
				if (check_state())
					break;
			}

			spu_runtime::g_interpreter(*this, _ptr<u8>(0), nullptr);
		}

		allow_interrupts_in_cpu_work = false;
#endif
	}

	if (spurs_addr != invalid_spurs)
	{
		if (group->spurs_running.exchange(0))
		{
			group->spurs_running.notify_all();
		}
	}
}

void spu_thread::cpu_work()
{
	if (std::exchange(in_cpu_work, true))
	{
		return;
	}

	const u32 old_iter_count = cpu_work_iteration_count++;

	bool work_left = false;

	if (has_active_local_bps)
	{
		const u32 pos_at = pc / 4;
		const u32 pos_bit = 1u << (pos_at % 8);

		if (local_breakpoints[pos_at / 8] & pos_bit)
		{
			// Ignore repeatations until a different instruction is issued
			if (pc != current_bp_pc)
			{
				// Breakpoint hit
				state += cpu_flag::dbg_pause;
			}
		}

		current_bp_pc = pc;
		work_left = true;
	}
	else
	{
		current_bp_pc = umax;
	}

	const auto timeout = +g_cfg.core.mfc_transfers_timeout;

	if (u32 shuffle_count = g_cfg.core.mfc_transfers_shuffling)
	{
		// If either MFC size exceeds limit or timeout has been reached execute pending MFC commands
		if (mfc_size > shuffle_count || (timeout && get_system_time() - mfc_last_timestamp >= timeout))
		{
			work_left = do_mfc(false, false);
		}
		else
		{
			work_left = mfc_size != 0; // TODO: Optimize
		}
	}

	bool gen_interrupt = false;

	// Check interrupts every 16 iterations
	if (!(old_iter_count % 16) && allow_interrupts_in_cpu_work)
	{
		if (u32 mask = ch_events.load().mask & SPU_EVENT_INTR_BUSY_CHECK)
		{
			// LR check is expensive, do it once in a while
			if (old_iter_count /*% 256*/)
			{
				mask &= ~SPU_EVENT_LR;
			}

			get_events(mask);
		}

		gen_interrupt = check_mfc_interrupts(pc);
		work_left |= interrupts_enabled;
	}

	in_cpu_work = false;

	if (!work_left)
	{
		// No more pending work
		state.atomic_op([](bs_t<cpu_flag>& flags)
		{
			if (flags & cpu_flag::pending_recheck)
			{
				// Do not really remove ::pending because external thread may have pushed more pending work
				flags -= cpu_flag::pending_recheck;
			}
			else
			{
				flags -= cpu_flag::pending;
			}
		});
	}

	if (gen_interrupt)
	{
		// Interrupt! escape everything and restart execution
		spu_runtime::g_escape(this);
	}
}

struct raw_spu_cleanup
{
	raw_spu_cleanup() = default;

	raw_spu_cleanup(const raw_spu_cleanup&) = delete;

	raw_spu_cleanup& operator =(const raw_spu_cleanup&) = delete;

	~raw_spu_cleanup()
	{
		std::memset(spu_thread::g_raw_spu_id, 0, sizeof(spu_thread::g_raw_spu_id));
		spu_thread::g_raw_spu_ctr = 0;
		g_fxo->get<raw_spu_cleanup>(); // Register destructor
	}
};

void spu_thread::cleanup()
{
	// Deallocate local storage
	ensure(vm::dealloc(vm_offset(), vm::spu, &shm));

	// Deallocate RawSPU ID
	if (get_type() >= spu_type::raw)
	{
		g_raw_spu_id[index] = 0;
		g_raw_spu_ctr--;
	}

	// Free range lock (and signals cleanup was called to the destructor)
	vm::free_range_lock(range_lock);

	// Terminate and join thread
	static_cast<named_thread<spu_thread>&>(*this) = thread_state::finished;
}

enum : s64
{
	SIGNED_LS_SIZE = SPU_LS_SIZE
};

spu_thread::~spu_thread()
{
#ifdef RPCS3_WEB
	// Wasm32 cannot create five fixed aliases of the same local-store pages.
	// The static interpreter masks LS addresses explicitly and uses the shm's
	// single compact backing, which is released by shm itself.
	return;
#else
	// Unmap LS and its mirrors
	for (s64 ls_offs = 0 - SIGNED_LS_SIZE * 2; ls_offs <= SIGNED_LS_SIZE * 2; ls_offs += SIGNED_LS_SIZE)
	{
		shm->unmap(ls + ls_offs);
	}

	utils::memory_release(ls - SIGNED_LS_SIZE * 3, SIGNED_LS_SIZE * 7);
#endif
}

u8* spu_thread::map_ls(utils::shm& shm, void* ptr)
{
#ifdef RPCS3_WEB
	(void)ptr;
	return ensure(shm.map_self());
#else
	const auto ls = ptr ? static_cast<u8*>(ptr) : static_cast<u8*>(ensure(utils::memory_reserve(SIGNED_LS_SIZE * 7, nullptr, true))) + SIGNED_LS_SIZE * 3;

	vm::writer_lock mlock;

	for (s64 ls_offs = 0 - SIGNED_LS_SIZE * 2; ls_offs <= SIGNED_LS_SIZE * 2; ls_offs += SIGNED_LS_SIZE)
	{
		const auto [ptr_ret, str] = shm.map_critical(ls + ls_offs);

		if (!ptr_ret)
		{
			fmt::throw_exception("spu_thread::map_ls() failed: map_critical returned error (error=%s) [ls_offs=0x%x]", str, ls_offs);
		}

		if (ptr_ret != ls + ls_offs)
		{
			fmt::throw_exception("spu_thread::map_ls() failed: map_critical returned a different address: 0x%llx vs 0x%llx (error=%s) [ls_offs=0x%x]", ptr_ret, ls + ls_offs, str, ls_offs);
		}

		if (!str.empty())
		{
			fmt::throw_exception("spu_thread::map_ls() failed: map_critical returned unexpected error (error=%s) [ls_offs=0x%x]", str, ls_offs);
		}
	}

	return ls;
#endif
}

void spu_thread::init_spu_decoder()
{
	ensure(!jit);

#if defined(RPCS3_WEB_INTERPRETER_ONLY)
	// The interpreter runs every block first; asmjit and llvm add the SPU->wasm recompiler as the
	// fast tier at dispatch misses (spu_web_interpreter_loop), llvm also the SPU LLVM thread
	if (g_cfg.core.spu_decoder == spu_decoder_type::asmjit || g_cfg.core.spu_decoder == spu_decoder_type::llvm)
	{
		jit = spu_recompiler_base::make_asmjit_recompiler();
	}
	else if (g_cfg.core.spu_decoder != spu_decoder_type::_static)
	{
		fmt::throw_exception("Unsupported spu decoder '%s' in the browser", g_cfg.core.spu_decoder);
	}
#elif !defined(ARCH_X64) && !defined(ARCH_ARM64)
#error "Unimplemented"
#else
	const spu_decoder_type spu_decoder = g_cfg.core.spu_decoder;

#if defined(ARCH_X64)
	if (spu_decoder == spu_decoder_type::asmjit)
	{
		jit = spu_recompiler_base::make_asmjit_recompiler();
	}
	else
#endif
	if (spu_decoder == spu_decoder_type::llvm)
	{
#if defined(ARCH_X64)
		jit = spu_recompiler_base::make_fast_llvm_recompiler();
#elif defined(ARCH_ARM64)
		jit = spu_recompiler_base::make_llvm_recompiler();
#endif
	}
	else if (spu_decoder == spu_decoder_type::_static || spu_decoder == spu_decoder_type::dynamic)
	{
		//
	}
	else
	{
		fmt::throw_exception("Unsupported spu decoder '%s'", g_cfg.core.spu_decoder);
	}
#endif
}

spu_thread::spu_thread(lv2_spu_group* group, u32 index, std::string_view name, u32 lv2_id, bool is_isolated, u32 option)
	: cpu_thread(idm::last_id<spu_thread>())
	, group(group)
	, index(index)
	, thread_type(group ? spu_type::threaded : is_isolated ? spu_type::isolated : spu_type::raw)
	, shm(std::make_shared<utils::shm>(SPU_LS_SIZE))
#ifdef RPCS3_WEB
	, ls(ensure(shm->map_self()))
#else
	, ls(static_cast<u8*>(utils::memory_reserve(SPU_LS_SIZE * 7, nullptr, true)) + SPU_LS_SIZE * 3)
#endif
	, option(option)
	, lv2_id(lv2_id)
	, spu_tname(make_single<std::string>(name))
{
	init_spu_decoder();

	if (g_cfg.core.mfc_debug)
	{
#ifndef RPCS3_WEB
		utils::memory_commit(vm::g_stat_addr + vm_offset(), SPU_LS_SIZE);
#endif
		mfc_history.resize(max_mfc_dump_idx);
	}

	if (g_cfg.core.spu_decoder == spu_decoder_type::asmjit || g_cfg.core.spu_decoder == spu_decoder_type::llvm)
	{
		if (g_cfg.core.spu_block_size != spu_block_size_type::safe)
		{
			// Initialize stack mirror
			std::memset(stack_mirror.data(), 0xff, sizeof(stack_mirror));
		}
	}

	if (get_type() >= spu_type::raw)
	{
		cpu_init();
	}

	range_lock = vm::alloc_range_lock();

	memset(&hv_ctx, 0, sizeof(hv_ctx));
}

void spu_thread::serialize_common(utils::serial& ar)
{
	ar(gpr, pc, ch_mfc_cmd, mfc_size, mfc_barrier, mfc_fence, mfc_prxy_cmd, mfc_prxy_mask, mfc_prxy_write_state.all
		, srr0, ch_tag_upd, ch_tag_mask, ch_tag_stat.data, ch_stall_mask, ch_stall_stat.data, ch_atomic_stat.data
		, ch_out_mbox.data, ch_out_intr_mbox.data, snr_config, ch_snr1.data, ch_snr2.data, ch_events.raw().all, interrupts_enabled
		, run_ctrl, exit_status.data, status_npc.raw().status, ch_dec_start_timestamp, ch_dec_value, is_dec_frozen);

	ar(std::span(mfc_queue, mfc_size));

	u32 vals[4]{};

	if (ar.is_writing())
	{
		const u8 count = ch_in_mbox.try_read(vals);
		ar(count, std::span(vals, count));
	}
	else
	{
		const u8 count{ar};
		ar(std::span(vals, count));
		ch_in_mbox.set_values(count, vals[0], vals[1], vals[2], vals[3]);
	}
}

spu_thread::spu_thread(utils::serial& ar, lv2_spu_group* group)
	: cpu_thread(idm::last_id<spu_thread>())
	, group(group)
	, index(ar)
	, thread_type(group ? spu_type::threaded : ar.pop<u8>() ? spu_type::isolated : spu_type::raw)
	, shm(ensure(vm::get(vm::spu)->peek(vm_offset()).second))
	, ls(map_ls(*this->shm))
	, option(ar)
	, lv2_id(ar)
	, spu_tname(make_single<std::string>(ar.operator std::string()))
{
	init_spu_decoder();

	if (g_cfg.core.mfc_debug)
	{
#ifndef RPCS3_WEB
		utils::memory_commit(vm::g_stat_addr + vm_offset(), SPU_LS_SIZE);
#endif
		mfc_history.resize(max_mfc_dump_idx);
	}

	if (g_cfg.core.spu_decoder != spu_decoder_type::_static && g_cfg.core.spu_decoder != spu_decoder_type::dynamic)
	{
		if (g_cfg.core.spu_block_size != spu_block_size_type::safe)
		{
			// Initialize stack mirror
			std::memset(stack_mirror.data(), 0xff, sizeof(stack_mirror));
		}
	}

	range_lock = vm::alloc_range_lock();

	serialize_common(ar);

	raddr = ::narrow<u32>(ar.pop<u64>());

	if (raddr)
	{
		// Acquire reservation
		if (!vm::check_addr(raddr))
		{
			fmt::throw_exception("SPU Serialization: Reservation address is not accessible! (addr=0x%x)", raddr);
		}

		rtime = vm::reservation_acquire(raddr);
		mov_rdata(rdata, *vm::get_super_ptr<spu_rdata_t>(raddr));
	}

	status_npc.raw().npc = pc | u8{interrupts_enabled};

	if (get_type() == spu_type::threaded)
	{
		for (auto& pair : spuq)
		{
			ar(pair.first);
			pair.second = idm::get_unlocked<lv2_obj, lv2_event_queue>(ar.pop<u32>());
		}

		for (auto& q : spup)
		{
			q = idm::get_unlocked<lv2_obj, lv2_event_queue>(ar.pop<u32>());
		}
	}
	else
	{
		for (spu_int_ctrl_t& ctrl : int_ctrl)
		{
			ar(ctrl.mask, ctrl.stat);
			ctrl.tag = idm::get_unlocked<lv2_obj, lv2_int_tag>(ar.pop<u32>());
		}

		g_raw_spu_ctr++;
		g_raw_spu_id[index] = id;
	}

	ar(stop_flag_removal_protection);
}

void spu_thread::save(utils::serial& ar)
{
	USING_SERIALIZATION_VERSION(spu);

	if (raddr)
	{
		// Last check for reservation-lost event
		get_events(SPU_EVENT_LR);
	}

	ar(index);

	if (get_type() != spu_type::threaded)
	{
		ar(u8{get_type() == spu_type::isolated});
	}

	ar(option, lv2_id, *spu_tname.load());

	serialize_common(ar);

	// Let's save it as u64 for future proofing
	ar(u64{raddr});

	if (get_type() == spu_type::threaded)
	{
		for (const auto& [key, q] : spuq)
		{
			ar(key);
			ar(lv2_obj::check(q) ? q->id : 0);
		}

		for (auto& p : spup)
		{
			ar(lv2_obj::check(p) ? p->id : 0);
		}
	}
	else
	{
		for (const spu_int_ctrl_t& ctrl : int_ctrl)
		{
			ar(ctrl.mask, ctrl.stat, lv2_obj::check(ctrl.tag) ? ctrl.tag->id : 0);
		}
	}

	ar(!!(state & cpu_flag::stop));
}

void spu_thread::push_snr(u32 number, u32 value)
{
	// Get channel
	const auto channel = number & 1 ? &ch_snr2 : &ch_snr1;

	// Prepare some data
	const u32 event_bit = SPU_EVENT_S1 >> (number & 1);
	const bool bitor_bit = !!((snr_config >> number) & 1);

	// Lock event channel in case it needs event notification
	ch_events.atomic_op([](ch_events_t& ev)
	{
		ev.locks++;
	});

	// Check corresponding SNR register settings
	auto push_state = channel->push(value, bitor_bit);

	if (push_state.old_count < push_state.count)
	{
		set_events(event_bit);
	}
	else if (!push_state.op_done)
	{
		ensure(is_stopped());

		if (auto cpu = cpu_thread::get_current())
		{
			cpu->state += cpu_flag::again;
		}
	}

	ch_events.atomic_op([](ch_events_t& ev)
	{
		ev.locks--;
	});
}

#ifdef RPCS3_WEB
[[gnu::noinline]] static void spu_web_dma_transfer_slow(spu_thread* _this, const spu_mfc_cmd& args, u8* ls)
{
	if (!args.size)
	{
		return;
	}

	if (args.eal < RAW_SPU_BASE_ADDR)
	{
		g_spu_web_page_split_dma_count++;
		for (u32 offset = 0; offset < args.size;)
		{
			spu_mfc_cmd fragment = args;
			fragment.eal += offset;
			fragment.lsa += offset;
			fragment.size = std::min<u32>(args.size - offset, 0x1000 - (fragment.eal & 0xfff));

			if (!spu_web_dma_is_contiguous(fragment.eal, fragment.size))
			{
				const u32 pc = _this ? _this->pc & 0x3fffc : 0;
				if (_this && g_spu_web_capture_mode.load() != spu_web_capture_mode::disabled)
				{
					spu_web_dump_dma_history(*_this, "fault");
					spu_web_capture_local_store(*_this, pc, SPU_LS_SIZE, fragment.eal);
				}
				const u32 opcode = _this ? +_this->_ref<be_t<u32>>(pc) : 0;
				const u32 previous = _this ? +_this->_ref<be_t<u32>>((pc - 4) & 0x3fffc) : 0;
				const u32 following = _this ? +_this->_ref<be_t<u32>>((pc + 4) & 0x3fffc) : 0;
				const u32 entry = _this && _this->group ? _this->group->imgs[_this->index].first : 0;
				const std::string dispatch_profile = g_spu_web_dispatch_profile ? spu_web_dispatch_profile_report() : std::string{};
				fmt::throw_exception("SPU DMA to unmapped guest memory: cmd=0x%x eal=0x%x lsa=0x%x size=0x%x tag=%u pc=0x%x code=%08x%08x%08x thread=0x%x image=0x%05x fault=0x%x%s%s",
					args.cmd, args.eal, args.lsa, args.size, args.tag, pc, previous, opcode, following,
					_this ? _this->id : 0, entry, fragment.eal,
					dispatch_profile.empty() ? "" : " dispatch-profile=", dispatch_profile);
			}

			spu_thread::do_dma_transfer(_this, fragment, ls);
			offset += fragment.size;
		}
		return;
	}

	const bool is_get = (args.cmd & ~(MFC_BARRIER_MASK | MFC_FENCE_MASK | MFC_START_MASK)) == MFC_GET_CMD;
	struct note_put_t { u32 eal; u32 size; bool skip; ~note_put_t() { if (!skip) vm::note_write(eal, size); } } note_put{ args.eal, args.size, is_get };

	const u32 eal = args.eal;
	const u32 lsa = args.lsa & 0x3ffff;
	u8* dst = vm::_ptr<u8>(eal);
	const u8* src = ls + lsa;
	if (is_get)
	{
		std::swap(const_cast<u8*&>(src), dst);
	}

	if (_this)
	{
		const u32 index = (eal - SYS_SPU_THREAD_BASE_LOW) / SYS_SPU_THREAD_OFFSET;
		const u32 offset = (eal - SYS_SPU_THREAD_BASE_LOW) % SYS_SPU_THREAD_OFFSET;

		if (eal < SYS_SPU_THREAD_BASE_LOW)
		{
			auto thread = idm::get_unlocked<named_thread<spu_thread>>(spu_thread::find_raw_spu((eal - RAW_SPU_BASE_ADDR) / RAW_SPU_OFFSET));
			if (!thread)
			{
			}
			else if ((eal - RAW_SPU_BASE_ADDR) % RAW_SPU_OFFSET + args.size - 1 < SPU_LS_SIZE)
			{
			}
			else if (u32 value; args.size == 4 && is_get && thread->read_reg(eal, value))
			{
				_this->_ref<u32>(lsa) = value;
				return;
			}
			else if (args.size == 4 && !is_get && thread->write_reg(eal, args.cmd != MFC_SDCRZ_CMD ? +_this->_ref<u32>(lsa) : 0))
			{
				return;
			}
			else
			{
				fmt::throw_exception("Invalid RawSPU MMIO offset (cmd=[%s])", args);
			}
		}
		else if (_this->get_type() >= spu_type::raw)
		{
		}
		else if (_this->group && _this->group->threads_map[index] != -1)
		{
			auto& spu = static_cast<spu_thread&>(*_this->group->threads[_this->group->threads_map[index]]);
			if (offset + args.size <= SPU_LS_SIZE)
			{
				if (auto ptr = spu.ls + offset; is_get)
					src = ptr;
				else
					dst = ptr;
			}
			else if (!is_get && args.size == 4 && (offset == SYS_SPU_THREAD_SNR1 || offset == SYS_SPU_THREAD_SNR2))
			{
				spu.push_snr(SYS_SPU_THREAD_SNR2 == offset, args.cmd != MFC_SDCRZ_CMD ? +_this->_ref<u32>(lsa) : 0);
				return;
			}
			else
			{
				fmt::throw_exception("Invalid MMIO offset (cmd=[%s])", args);
			}
		}
		_this->last_faddr = 0;
	}

	alignas(64) static constexpr u8 zero_buf[0x10000]{};
	if (args.cmd == MFC_SDCRZ_CMD)
	{
		src = zero_buf;
	}
	std::memcpy(dst, src, args.size);
}
#endif

#ifdef RPCS3_WEB
[[gnu::noinline]] static void spu_web_capture_dma_source(const spu_thread& spu, const spu_mfc_cmd& args, u32 watch)
{
	const auto capture_mode = g_spu_web_capture_mode.load();
	if (capture_mode == spu_web_capture_mode::entry || capture_mode == spu_web_capture_mode::call ||
		capture_mode == spu_web_capture_mode::ls_write || capture_mode == spu_web_capture_mode::event_wait)
		return;

	const u32 offset = watch - (args.lsa & (SPU_LS_SIZE - 1));
	const u32 wanted_size = g_spu_web_watch_dma_size;
	if ((!wanted_size || args.size == wanted_size) && args.size >= 4 && offset <= args.size - 4)
	{
		const u32 source = args.eal + offset;
		const u32 word = vm::check_addr<4>(source) ? +vm::read32(source) : 0;
		std::array<be_t<u32>, 4> signature{};
		if (args.size >= sizeof(signature) && offset <= args.size - sizeof(signature))
		{
			vm::try_access(source, signature.data(), sizeof(signature), false);
		}
		std::fprintf(stderr, "RPCS3 Web SPU DMA watch: thread=0x%x pc=0x%05x ls=0x%05x size=0x%x ea=0x%08x watch=0x%05x word=0x%08x signature=%08x%08x%08x%08x\n",
			spu.id, spu.pc, +args.lsa, +args.size, +args.eal, watch, word, +signature[0], +signature[1], +signature[2], +signature[3]);
		const u32 capture_opcode = g_spu_web_capture_dma_opcode.load();
		if (capture_mode != spu_web_capture_mode::live && capture_opcode != umax && word == capture_opcode && args.size <= 0x4000
			&& g_spu_web_capture_dma_state.compare_and_swap_test(0, 1))
		{
			auto& capture = g_spu_web_dma_capture;
			capture.lsa = args.lsa & (SPU_LS_SIZE - 1);
			capture.size = args.size;
			capture.ea = args.eal;
			capture.watched_pc = watch;
			capture.thread_id = spu.id;
			capture.has_gprs = false;
			const bool copied = vm::try_access(capture.ea, capture.bytes.data(), capture.size, false);
			g_spu_web_capture_dma_state.release(copied ? 2 : 0);
		}
	}
}
#endif

void spu_thread::do_dma_transfer(spu_thread* _this, const spu_mfc_cmd& args, u8* ls)
{
	perf_meter<"DMA"_u32> perf_;
	const bool is_get = (args.cmd & ~(MFC_BARRIER_MASK | MFC_FENCE_MASK | MFC_START_MASK)) == MFC_GET_CMD;
#ifndef RPCS3_WEB
	// PC and offset identify a GET independently of the guest allocator.
	// An effective address pairs the reads and writes of a known word.
	static const auto probe = []
	{
		struct probe_settings
		{
			u32 pc = umax;
			u32 offset = 0;
			u32 ea = umax;
			u32 first_flip = 0;
			u32 transfer_lsa = umax;
			u32 transfer_size = 0;
			u32 code_offset = umax;
			u64 code = 0;
			bool watch_put = false;
		} result;
		if (const char* setting = std::getenv("RPCS3_NATIVE_SPU_DMA_PROBE"))
		{
			unsigned pc = 0, offset = 0, ea = 0;
			char extra;
			if (std::sscanf(setting, "ea:%x%c", &ea, &extra) == 1 && ea % 4 == 0)
				result.ea = ea;
			else
			{
				const bool watch_put = std::strncmp(setting, "put:", 4) == 0;
				if (std::sscanf(setting + (watch_put ? 4 : 0), "%x:%x%c", &pc, &offset, &extra) == 2 &&
					pc < SPU_LS_SIZE && offset < SPU_LS_SIZE && (pc | offset) % 4 == 0)
				{
					result.pc = pc;
					result.offset = offset;
					result.watch_put = watch_put;
				}
			}
		}
		if (const char* setting = std::getenv("RPCS3_NATIVE_SPU_DMA_PROBE_START_FLIP"))
		{
			unsigned flip = 0;
			char extra;
			if (std::sscanf(setting, "%u%c", &flip, &extra) == 1)
				result.first_flip = flip;
		}
		if (const char* setting = std::getenv("RPCS3_NATIVE_SPU_DMA_PROBE_SHAPE"))
		{
			unsigned lsa = 0, size = 0;
			char extra;
			if (std::sscanf(setting, "%x:%x%c", &lsa, &size, &extra) != 2 ||
				lsa >= SPU_LS_SIZE || !size || size > 0x4000)
			{
				fmt::throw_exception("Expected SPU DMA probe transfer shape as a local-store offset and DMA size in hexadecimal");
			}
			result.transfer_lsa = lsa;
			result.transfer_size = size;
		}
		if (const char* setting = std::getenv("RPCS3_NATIVE_SPU_DMA_PROBE_CODE"))
		{
			unsigned offset = 0;
			unsigned long long code = 0;
			char extra;
			if (std::sscanf(setting, "%x:%llx%c", &offset, &code, &extra) != 2 ||
				offset % 4 || offset > SPU_LS_SIZE - sizeof(be_t<u64>))
			{
				fmt::throw_exception("Expected SPU DMA probe code as a local-store offset and two big-endian instruction words");
			}
			result.code_offset = offset;
			result.code = code;
		}
		return result;
	}();
	const bool watch_ea = probe.ea != umax;
	const u32 watched_offset = watch_ea ? probe.ea - args.eal : probe.offset;
	const bool watched = _this && ls && args.cmd != MFC_SDCRZ_CMD &&
		(watch_ea ? probe.ea >= args.eal : is_get != probe.watch_put && _this->pc == probe.pc) &&
		(probe.transfer_lsa == umax || (probe.transfer_lsa == (args.lsa & (SPU_LS_SIZE - 1)) && probe.transfer_size == args.size)) &&
		args.size >= sizeof(u32) && watched_offset <= args.size - sizeof(u32) &&
		(probe.code_offset == umax || [&]
		{
			be_t<u64> code;
			std::memcpy(&code, ls + probe.code_offset, sizeof(code));
			return +code == probe.code;
		}()) &&
		(!probe.first_flip || utils::frame_timing::position() >= probe.first_flip);
	const u32 probe_lsa = (args.lsa & (SPU_LS_SIZE - 1)) + (watched ? watched_offset : 0);
	struct completed_dma_probe
	{
		const spu_thread* spu;
		u32 ea;
		u32 lsa;
		u32 offset;
		u16 size;
		const u8* word;
		bool is_get;
		int exception_depth = word ? std::uncaught_exceptions() : 0;

		~completed_dma_probe()
		{
			if (!word || std::uncaught_exceptions() != exception_depth)
				return;
			static atomic_t<u32> samples[2]{};
			if (samples[is_get].fetch_add(1) >= 1024)
				return;
			const auto completed_at = utils::frame_timing::now_us();
			be_t<u32> value;
			std::memcpy(&value, word, sizeof(value));
			const u32 pc = spu->pc;
			std::array<u8, spu_descriptor_span_bytes> bytes{};
			const u64 fingerprint = descriptor_dma_span(ea, offset, std::min<u32>(size, SPU_LS_SIZE - lsa), word - offset, bytes);
			const auto span = fingerprint ? spu_descriptor_span_hex(bytes) : std::string{};
			std::fprintf(stderr, "RPCS3 native SPU DMA probe: direction=%s thread=0x%x pc=0x%05x ea=0x%08x ls=0x%05x size=0x%x offset=0x%x monotonicUs=%.3f word=0x%08x code=%08x%08x%08x fingerprint=%016llx span=%s\n",
				is_get ? "GET" : "PUT", spu->id, pc, ea, lsa, size, offset, completed_at, +value,
				+spu->_ref<be_t<u32>>((pc - 4) & 0x3fffc), +spu->_ref<be_t<u32>>(pc & 0x3fffc), +spu->_ref<be_t<u32>>((pc + 4) & 0x3fffc),
				static_cast<unsigned long long>(fingerprint), span.c_str());
		}
	} dma_probe{_this, args.eal + watched_offset, args.lsa & (SPU_LS_SIZE - 1), watched_offset, args.size,
		watched && probe_lsa <= SPU_LS_SIZE - sizeof(u32) ? ls + probe_lsa : nullptr, is_get};
#endif
#ifdef RPCS3_WEB
	if (const u32 watch = g_spu_web_watch_ls_address; watch < SPU_LS_SIZE && is_get && _this && g_spu_web_capture_mode.load() != spu_web_capture_mode::fault) [[unlikely]]
	{
		spu_web_capture_dma_source(*_this, args, watch);
	}
	// Native local store has adjacent aliases. Wasm uses a single backing,
	// so a transfer crossing its end must explicitly wrap to offset zero.
	const u32 local_remaining = SPU_LS_SIZE - (args.lsa & (SPU_LS_SIZE - 1));
	if (args.size > local_remaining) [[unlikely]]
	{
		spu_mfc_cmd fragment = args;
		fragment.size = static_cast<u16>(local_remaining);
		do_dma_transfer(_this, fragment, ls);
		fragment.eal += local_remaining;
		fragment.lsa = 0;
		fragment.size = static_cast<u16>(args.size - local_remaining);
		do_dma_transfer(_this, fragment, ls);
		return;
	}
	u8* const guest_ptr = spu_web_dma_contiguous_ptr(args.eal, args.size);
	if (!guest_ptr) [[unlikely]]
	{
		spu_web_dma_transfer_slow(_this, args, ls);
		return;
	}
#endif

#if defined(RPCS3_WEB_INTERPRETER_ONLY)
	spu_web_note_ls_boundary(args.lsa, args.size);
#endif

	// Page write versions: a PUT changes its destination pages by the time this returns
	struct note_put_t { u32 eal; u32 size; bool skip; ~note_put_t() { if (!skip) vm::note_write(eal, size); } } note_put{ args.eal, args.size, is_get };

	u32 eal = args.eal;
	u32 lsa = args.lsa & 0x3ffff;

	// Keep src point to const
	u8* dst = nullptr;
	const u8* src = nullptr;

	std::tie(dst, src) = [&]() -> std::pair<u8*, const u8*>
	{
#ifdef RPCS3_WEB
		u8* dst = guest_ptr;
#else
		u8* dst = vm::_ptr<u8>(eal);
#endif
		u8* src = ls + lsa;

		if (is_get)
		{
			std::swap(src, dst);
		}

		return {dst, src};
	}();

#ifndef RPCS3_WEB
	// SPU Thread Group MMIO (LS and SNR) and RawSPU MMIO
	if (_this && eal >= RAW_SPU_BASE_ADDR)
	{
		if (g_cfg.core.mfc_debug && _this)
		{
			// TODO
		}

		const u32 index = (eal - SYS_SPU_THREAD_BASE_LOW) / SYS_SPU_THREAD_OFFSET; // thread number in group
		const u32 offset = (eal - SYS_SPU_THREAD_BASE_LOW) % SYS_SPU_THREAD_OFFSET; // LS offset or MMIO register

		if (eal < SYS_SPU_THREAD_BASE_LOW)
		{
			// RawSPU MMIO
			auto thread = idm::get_unlocked<named_thread<spu_thread>>(find_raw_spu((eal - RAW_SPU_BASE_ADDR) / RAW_SPU_OFFSET));

			if (!thread)
			{
				// Access Violation
			}
			else if ((eal - RAW_SPU_BASE_ADDR) % RAW_SPU_OFFSET + args.size - 1 < SPU_LS_SIZE) // LS access
			{
			}
			else if (u32 value; args.size == 4 && is_get && thread->read_reg(eal, value))
			{
				_this->_ref<u32>(lsa) = value;
				return;
			}
			else if (args.size == 4 && !is_get && thread->write_reg(eal, args.cmd != MFC_SDCRZ_CMD ? + _this->_ref<u32>(lsa) : 0))
			{
				return;
			}
			else
			{
				fmt::throw_exception("Invalid RawSPU MMIO offset (cmd=[%s])", args);
			}
		}
		else if (_this->get_type() >= spu_type::raw)
		{
			// Access Violation
		}
		else if (_this->group && _this->group->threads_map[index] != -1)
		{
			auto& spu = static_cast<spu_thread&>(*_this->group->threads[_this->group->threads_map[index]]);

			if (offset + args.size <= SPU_LS_SIZE) // LS access
			{
				// redirect access
				if (auto ptr = spu.ls + offset; is_get)
					src = ptr;
				else
					dst = ptr;
			}
			else if (!is_get && args.size == 4 && (offset == SYS_SPU_THREAD_SNR1 || offset == SYS_SPU_THREAD_SNR2))
			{
				spu.push_snr(SYS_SPU_THREAD_SNR2 == offset, args.cmd != MFC_SDCRZ_CMD ? +_this->_ref<u32>(lsa) : 0);
				return;
			}
			else
			{
				fmt::throw_exception("Invalid MMIO offset (cmd=[%s])", args);
			}
		}
		else
		{
			// Access Violation
		}
	}
#endif

	// Cleanup: if PUT or GET happens after PUTLLC failure, it's too complicated and it's easier to just give up
	if (_this)
	{
		_this->last_faddr = 0;
	}

	// It is so rare that optimizations are not implemented (TODO)
	alignas(64) static constexpr u8 zero_buf[0x10000]{};

	if (args.cmd == MFC_SDCRZ_CMD) [[unlikely]]
	{
		src = zero_buf;
	}

#ifdef RPCS3_WEB
	if (eal < rsx::constants::local_mem_base && (!is_get || g_cfg.core.spu_accurate_dma))
	{
		if (is_get)
			spu_web_copy_dma<true>(_this, eal, lsa, dst, src, args.size);
		else
			spu_web_copy_dma<false>(_this, eal, lsa, dst, src, args.size);
		spu_web_trace_dma_watch(_this, eal, lsa, args.size, is_get ? dst : src, is_get,
			/*record_history=*/true, /*descriptors_recorded=*/true);
		return;
	}
#endif

#ifndef RPCS3_WEB
	rsx::reservation_lock<false, 1> rsx_lock(eal, args.size, !is_get && (g_cfg.video.strict_rendering_mode || (g_cfg.core.rsx_fifo_accuracy && !g_cfg.core.spu_accurate_dma && eal < rsx::constants::local_mem_base)));
#endif

#ifdef RPCS3_WEB
	if constexpr (false)
#else
	if (!is_get || g_cfg.core.spu_accurate_dma)  [[unlikely]]
#endif
	{
		perf_meter<"ADMA_GET"_u64> perf_get = perf_;
		perf_meter<"ADMA_PUT"_u64> perf_put = perf_;

		cpu_thread* _cpu = _this ? _this : get_current_cpu_thread();

		atomic_t<u64, 128>* range_lock = nullptr;

		if (!_this) [[unlikely]]
		{
			if (_cpu->get_class() == thread_class::spu)
			{
				// Use range_lock of current SPU thread for range locks
				range_lock = static_cast<spu_thread*>(_cpu)->range_lock;
			}
			else
			{
				goto plain_access;
			}
		}
		else
		{
			range_lock = _this->range_lock;
		}

		utils::prefetch_write(range_lock);

		for (u32 size = args.size, size0; is_get; size -= size0, dst += size0, src += size0, eal += size0)
		{
			size0 = std::min<u32>(128 - (eal & 127), std::min<u32>(size, 128));

			for (u64 i = 0;; [&]()
			{
				if (_cpu->state)
				{
					_cpu->check_state();
				}
				else if (++i < 25) [[likely]]
				{
					busy_wait(300);
				}
				else
				{
					_cpu->state += cpu_flag::wait + cpu_flag::temp;
					std::this_thread::yield();
					_cpu->check_state();
				}
			}())
			{
				const u64 time0 = vm::reservation_acquire(eal);

				if (time0 & 127)
				{
					continue;
				}

				const auto cpu = get_current_cpu_thread<spu_thread>();

				alignas(64) u8 temp[128];
				u8* dst0 = cpu && (eal & -128) == cpu->raddr ? temp : dst;

				if (dst0 == +temp && time0 != cpu->rtime)
				{
					// Validate rtime for read data
					cpu->set_events(SPU_EVENT_LR);
					cpu->raddr = 0;
				}

				switch (size0)
				{
				case 1:
				{
					*reinterpret_cast<u8*>(dst0) = *reinterpret_cast<const u8*>(src);
					break;
				}
				case 2:
				{
					*reinterpret_cast<u16*>(dst0) = *reinterpret_cast<const u16*>(src);
					break;
				}
				case 4:
				{
					*reinterpret_cast<u32*>(dst0) = *reinterpret_cast<const u32*>(src);
					break;
				}
				case 8:
				{
					*reinterpret_cast<u64*>(dst0) = *reinterpret_cast<const u64*>(src);
					break;
				}
				case 128:
				{
					mov_rdata(*reinterpret_cast<spu_rdata_t*>(dst0), *reinterpret_cast<const spu_rdata_t*>(src));
					break;
				}
				default:
				{
					auto dst1 = dst0;
					auto src1 = src;
					auto size1 = size0;

					while (size1)
					{
						*reinterpret_cast<v128*>(dst1) = *reinterpret_cast<const v128*>(src1);

						dst1 += 16;
						src1 += 16;
						size1 -= 16;
					}

					break;
				}
				}

				if (time0 != vm::reservation_acquire(eal) || (size0 == 128 && !cmp_rdata(*reinterpret_cast<spu_rdata_t*>(dst0), *reinterpret_cast<const spu_rdata_t*>(src))))
				{
					continue;
				}

				if (dst0 == +temp)
				{
					// Write to LS
					std::memcpy(dst, dst0, size0);

					// Validate data (SIMD128 cmp_rdata fast path for full 128 B reservation lines)
					const bool changed = (size0 == 128)
						? !cmp_rdata(*reinterpret_cast<const spu_rdata_t*>(dst0), *reinterpret_cast<const spu_rdata_t*>(&cpu->rdata[eal & 127]))
						: (std::memcmp(dst0, &cpu->rdata[eal & 127], size0) != 0);
					if (changed)
					{
						cpu->set_events(SPU_EVENT_LR);
						cpu->raddr = 0;
					}
				}

				break;
			}

			if (size == size0)
			{
				if (g_cfg.core.mfc_debug && _this)
				{
					auto& dump = _this->mfc_history[_this->mfc_dump_idx++ % spu_thread::max_mfc_dump_idx];
					dump.cmd = args;
					dump.cmd.eah = _this->pc;
					dump.block_hash = _this->block_hash;
					std::memcpy(dump.data, is_get ? dst : src, std::min<u32>(args.size, 128));
				}

				return;
			}
		}

		if (g_cfg.core.spu_accurate_dma) [[unlikely]]
		{
			for (u32 size0, size = args.size;; size -= size0, dst += size0, src += size0, eal += size0)
			{
				size0 = std::min<u32>(128 - (eal & 127), std::min<u32>(size, 128));

				if (size0 == 128u && g_cfg.core.accurate_cache_line_stores)
				{
					// As atomic as PUTLLUC
					do_cell_atomic_128_store(eal, src);

					if (size == size0)
					{
						break;
					}

					continue;
				}

				// Lock each cache line
				auto& res = vm::reservation_acquire(eal);

				// Lock each bit corresponding to a byte being written, using some free space in reservation memory
				auto* bits = utils::bless<atomic_t<u128>>(vm::g_reservations + ((eal & vm::rsrv_addr_mask) / 2 + 16));

				// Get writing mask
				const u128 wmask = (~u128{} << (eal & 127)) & (~u128{} >> (127 - ((eal + size0 - 1) & 127)));
				//const u64 start = (eal & 127) / 2;
				//const u64 _end_ = ((eal + size0 - 1) & 127) / 2;
				//const u64 wmask = (UINT64_MAX << start) & (UINT64_MAX >> (63 - _end_));

				u128 old = 0;

				for (u64 i = 0; i != umax; [&]()
				{
					if (_cpu->state & cpu_flag::pause)
					{
						const bool ok = cpu_thread::if_suspended<0>(_cpu, {dst, dst + 64, &res}, [&]
						{
							std::memcpy(dst, src, size0);
							res += 128;
						});

						if (ok)
						{
							// Exit loop and function
							i = -1;
							bits = nullptr;
							return;
						}
					}

					if (true || ++i < 10)
					{
						busy_wait(500);
					}
					else
					{
						// Wait
						_cpu->state += cpu_flag::wait + cpu_flag::temp;
						// bits->wait(old, wmask);
						_cpu->check_state();
					}
				}())
				{
					// Completed in suspend_all()
					if (!bits)
					{
						break;
					}

					bool ok = false;

					std::tie(old, ok) = bits->fetch_op([&](u128& v)
					{
						if (v & wmask)
						{
							return false;
						}

						v |= wmask;
						return true;
					});

					if (ok) [[likely]]
					{
						break;
					}
				}

				if (!bits)
				{
					if (size == size0)
					{
						break;
					}

					continue;
				}

				// Lock reservation (shared)
				auto [_oldd, _ok] = res.fetch_op([&](u64& r)
				{
					if (r & vm::rsrv_unique_lock)
					{
						return false;
					}

					r += 1;
					return true;
				});

				if (!_ok)
				{
					vm::reservation_shared_lock_internal(res);
				}

				// Obtain range lock as normal store
				vm::range_lock(range_lock, eal, size0);

				switch (size0)
				{
				case 1:
				{
					*reinterpret_cast<u8*>(dst) = *reinterpret_cast<const u8*>(src);
					break;
				}
				case 2:
				{
					*reinterpret_cast<u16*>(dst) = *reinterpret_cast<const u16*>(src);
					break;
				}
				case 4:
				{
					*reinterpret_cast<u32*>(dst) = *reinterpret_cast<const u32*>(src);
					break;
				}
				case 8:
				{
					*reinterpret_cast<u64*>(dst) = *reinterpret_cast<const u64*>(src);
					break;
				}
				case 128:
				{
					mov_rdata(*reinterpret_cast<spu_rdata_t*>(dst), *reinterpret_cast<const spu_rdata_t*>(src));
					break;
				}
				default:
				{
					auto _dst = dst;
					auto _src = src;
					auto _size = size0;

					while (_size)
					{
						*reinterpret_cast<v128*>(_dst) = *reinterpret_cast<const v128*>(_src);

						_dst += 16;
						_src += 16;
						_size -= 16;
					}

					break;
				}
				}

				range_lock->release(0);

				res += 127;

				// Release bits and notify
				bits->atomic_op([&](u128& v)
				{
					v &= ~wmask;
				});

				// bits->notify_all(wmask);

				if (size == size0)
				{
					break;
				}
			}

			//atomic_fence_seq_cst();

			if (g_cfg.core.mfc_debug && _this)
			{
				auto& dump = _this->mfc_history[_this->mfc_dump_idx++ % spu_thread::max_mfc_dump_idx];
				dump.cmd = args;
				dump.cmd.eah = _this->pc;
				dump.block_hash = _this->block_hash;
				std::memcpy(dump.data, is_get ? dst : src, std::min<u32>(args.size, 128));
			}

			return;
		}
		else
		{
			perf_put.reset();
			perf_get.reset();
		}

		perf_meter<"DMA_PUT"_u64> perf2 = perf_;

		switch (u32 size = args.size)
		{
		case 1:
		{
			vm::range_lock<1>(range_lock, eal, 1);
			*reinterpret_cast<u8*>(dst) = *reinterpret_cast<const u8*>(src);
			range_lock->release(0);
			break;
		}
		case 2:
		{
			vm::range_lock<2>(range_lock, eal, 2);
			*reinterpret_cast<u16*>(dst) = *reinterpret_cast<const u16*>(src);
			range_lock->release(0);
			break;
		}
		case 4:
		{
			vm::range_lock<4>(range_lock, eal, 4);
			*reinterpret_cast<u32*>(dst) = *reinterpret_cast<const u32*>(src);
			range_lock->release(0);
			break;
		}
		case 8:
		{
			vm::range_lock<8>(range_lock, eal, 8);
			*reinterpret_cast<u64*>(dst) = *reinterpret_cast<const u64*>(src);
			range_lock->release(0);
			break;
		}
		default:
		{
			if (eal >> 28 == rsx::constants::local_mem_base >> 28)
			{
				if (size > s_rep_movsb_threshold)
				{
					__movsb(dst, src, size);
				}
				else
				{
					// Avoid unaligned stores in mov_rdata_avx
					if (reinterpret_cast<u64>(dst) & 0x10)
					{
						*reinterpret_cast<v128*>(dst) = *reinterpret_cast<const v128*>(src);

						dst += 16;
						src += 16;
						size -= 16;
					}

					while (size >= 128)
					{
						mov_rdata(*reinterpret_cast<spu_rdata_t*>(dst), *reinterpret_cast<const spu_rdata_t*>(src));

						dst += 128;
						src += 128;
						size -= 128;
					}

					while (size)
					{
						*reinterpret_cast<v128*>(dst) = *reinterpret_cast<const v128*>(src);

						dst += 16;
						src += 16;
						size -= 16;
					}
				}

				break;
			}

			if (((eal & 127) + size) <= 128)
			{
				vm::range_lock(range_lock, eal, size);

				while (size)
				{
					*reinterpret_cast<v128*>(dst) = *reinterpret_cast<const v128*>(src);

					dst += 16;
					src += 16;
					size -= 16;
				}

				range_lock->release(0);
				break;
			}

			u32 range_addr = eal & -128;
			u32 range_end = utils::align(eal + size, 128);

			// Handle the case of crossing 64K page borders (TODO: maybe split in 4K fragments?)
			if (range_addr >> 16 != (range_end - 1) >> 16)
			{
				u32 nexta = range_end & -65536;
				u32 size0 = nexta - eal;
				size -= size0;

				// Split locking + transfer in two parts (before 64K border, and after it)
				vm::range_lock(range_lock, range_addr, size0);

				if (size > s_rep_movsb_threshold)
				{
					__movsb(dst, src, size0);
					dst += size0;
					src += size0;
				}
				else
				{
					// Avoid unaligned stores in mov_rdata_avx
					if (reinterpret_cast<u64>(dst) & 0x10)
					{
						*reinterpret_cast<v128*>(dst) = *reinterpret_cast<const v128*>(src);

						dst += 16;
						src += 16;
						size0 -= 16;
					}

					while (size0 >= 128)
					{
						mov_rdata(*reinterpret_cast<spu_rdata_t*>(dst), *reinterpret_cast<const spu_rdata_t*>(src));

						dst += 128;
						src += 128;
						size0 -= 128;
					}

					while (size0)
					{
						*reinterpret_cast<v128*>(dst) = *reinterpret_cast<const v128*>(src);

						dst += 16;
						src += 16;
						size0 -= 16;
					}
				}

				range_lock->release(0);
				range_addr = nexta;
			}

			vm::range_lock(range_lock, range_addr, range_end - range_addr);

			if (size > s_rep_movsb_threshold)
			{
				__movsb(dst, src, size);
			}
			else
			{
				// Avoid unaligned stores in mov_rdata_avx
				if (reinterpret_cast<u64>(dst) & 0x10)
				{
					*reinterpret_cast<v128*>(dst) = *reinterpret_cast<const v128*>(src);

					dst += 16;
					src += 16;
					size -= 16;
				}

				while (size >= 128)
				{
					mov_rdata(*reinterpret_cast<spu_rdata_t*>(dst), *reinterpret_cast<const spu_rdata_t*>(src));

					dst += 128;
					src += 128;
					size -= 128;
				}

				while (size)
				{
					*reinterpret_cast<v128*>(dst) = *reinterpret_cast<const v128*>(src);

					dst += 16;
					src += 16;
					size -= 16;
				}
			}

			range_lock->release(0);
			break;
		}
		}

		if (g_cfg.core.mfc_debug && _this)
		{
			auto& dump = _this->mfc_history[_this->mfc_dump_idx++ % spu_thread::max_mfc_dump_idx];
			dump.cmd = args;
			dump.cmd.eah = _this->pc;
			dump.block_hash = _this->block_hash;
			std::memcpy(dump.data, is_get ? dst : src, std::min<u32>(args.size, 128));
		}

		return;
	}

plain_access:

	switch (u32 size = args.size)
	{
	case 1:
	{
		*reinterpret_cast<u8*>(dst) = *reinterpret_cast<const u8*>(src);
		break;
	}
	case 2:
	{
		*reinterpret_cast<u16*>(dst) = *reinterpret_cast<const u16*>(src);
		break;
	}
	case 4:
	{
		*reinterpret_cast<u32*>(dst) = *reinterpret_cast<const u32*>(src);
		break;
	}
	case 8:
	{
		*reinterpret_cast<u64*>(dst) = *reinterpret_cast<const u64*>(src);
		break;
	}
	case 16:
	{
		*reinterpret_cast<v128*>(dst) = *reinterpret_cast<const v128*>(src);
		break;
	}
	case 32:
	{
		reinterpret_cast<v128*>(dst)[0] = reinterpret_cast<const v128*>(src)[0];
		reinterpret_cast<v128*>(dst)[1] = reinterpret_cast<const v128*>(src)[1];
		break;
	}
	case 48:
	{
		reinterpret_cast<v128*>(dst)[0] = reinterpret_cast<const v128*>(src)[0];
		reinterpret_cast<v128*>(dst)[1] = reinterpret_cast<const v128*>(src)[1];
		reinterpret_cast<v128*>(dst)[2] = reinterpret_cast<const v128*>(src)[2];
		break;
	}
	case 64:
	{
		reinterpret_cast<v128*>(dst)[0] = reinterpret_cast<const v128*>(src)[0];
		reinterpret_cast<v128*>(dst)[1] = reinterpret_cast<const v128*>(src)[1];
		reinterpret_cast<v128*>(dst)[2] = reinterpret_cast<const v128*>(src)[2];
		reinterpret_cast<v128*>(dst)[3] = reinterpret_cast<const v128*>(src)[3];
		break;
	}
	case 128:
	{
		mov_rdata(*reinterpret_cast<spu_rdata_t*>(dst), *reinterpret_cast<const spu_rdata_t*>(src));
		break;
	}
	default:
	{
		if (size > s_rep_movsb_threshold)
		{
			__movsb(dst, src, size);
		}
		else
		{
			// Avoid unaligned stores in mov_rdata_avx
			if (reinterpret_cast<u64>(dst) & 0x10)
			{
				*reinterpret_cast<v128*>(dst) = *reinterpret_cast<const v128*>(src);

				dst += 16;
				src += 16;
				size -= 16;
			}

			while (size >= 128)
			{
				mov_rdata(*reinterpret_cast<spu_rdata_t*>(dst), *reinterpret_cast<const spu_rdata_t*>(src));

				dst += 128;
				src += 128;
				size -= 128;
			}

			while (size)
			{
				*reinterpret_cast<v128*>(dst) = *reinterpret_cast<const v128*>(src);

				dst += 16;
				src += 16;
				size -= 16;
			}
		}

		break;
	}
	}
#ifdef RPCS3_WEB
	spu_web_trace_dma_watch(_this, eal, lsa, args.size, args.cmd == MFC_SDCRZ_CMD ? zero_buf : ls + lsa, is_get);
#else
	if (g_cfg.core.mfc_debug && _this)
	{
		auto& dump = _this->mfc_history[_this->mfc_dump_idx++ % spu_thread::max_mfc_dump_idx];
		dump.cmd = args;
		dump.cmd.eah = _this->pc;
		dump.block_hash = _this->block_hash;
		std::memcpy(dump.data, is_get ? dst : src, std::min<u32>(args.size, 128));
	}
#endif
}

#ifdef __clang__
__attribute__((always_inline))
#else
inline
#endif
bool spu_thread::do_dma_check(const spu_mfc_cmd& args)
{
	const u32 mask = std::rotl<u32>(1, args.tag);

	if (mfc_barrier & mask || (args.cmd & (MFC_BARRIER_MASK | MFC_FENCE_MASK) && mfc_fence & mask)) [[unlikely]]
	{
		// Check for special value combination (normally impossible)
		if (false)
		{
			// Update barrier/fence masks if necessary
			mfc_barrier = 0;
			mfc_fence = 0;

			for (u32 i = 0; i < mfc_size; i++)
			{
				if ((mfc_queue[i].cmd & ~0xc) == MFC_BARRIER_CMD)
				{
					mfc_barrier |= -1;
					mfc_fence |= std::rotl<u32>(1, mfc_queue[i].tag);
					continue;
				}

				if (true)
				{
					const u32 _mask = std::rotl<u32>(1u, mfc_queue[i].tag);

					// A command with barrier hard blocks that tag until it's been dealt with
					if (mfc_queue[i].cmd & MFC_BARRIER_MASK)
					{
						mfc_barrier |= _mask;
					}

					// A new command that has a fence can't be executed until the stalled list has been dealt with
					mfc_fence |= _mask;
				}
			}

			if (mfc_barrier & mask || (args.cmd & MFC_FENCE_MASK && mfc_fence & mask))
			{
				return false;
			}

			return true;
		}

		return false;
	}

	return true;
}

bool spu_thread::do_list_transfer(spu_mfc_cmd& args)
{
	perf_meter<"MFC_LIST"_u64> perf0;

	// Amount of elements to fetch in one go
	constexpr u32 fetch_size = 6;

	struct alignas(8) list_element
	{
		u8 sb; // Stall-and-Notify bit (0x80)
		u8 pad;
		be_t<u16> ts; // List Transfer Size
		be_t<u32> ea; // External Address Low
	};

	alignas(16) list_element items[fetch_size];
	static_assert(sizeof(v128) % sizeof(list_element) == 0);

	spu_mfc_cmd transfer;
	transfer.eah  = 0;
	transfer.tag  = args.tag;
	transfer.cmd  = MFC{static_cast<u8>(args.cmd & ~0xf)};

	u32 index = fetch_size;

	u32 list_offset = args.eal & 0x3fff8;
	u32 arg_lsa = args.lsa & 0x3fff0;
	u32 arg_size = args.size;

	u8 optimization_compatible = transfer.cmd & (MFC_GET_CMD | MFC_PUT_CMD);

#ifdef RPCS3_WEB
	if (spu_log.trace) [[unlikely]]
	{
		optimization_compatible = 0;
	}
#else
	if (spu_log.trace || g_cfg.core.spu_accurate_dma || g_cfg.core.mfc_debug)
	{
		optimization_compatible = 0;
	}

	rsx::reservation_lock<false, 1> rsx_lock(0, 128, optimization_compatible == MFC_PUT_CMD && (g_cfg.video.strict_rendering_mode || (g_cfg.core.rsx_fifo_accuracy && !g_cfg.core.spu_accurate_dma)));
#endif

	constexpr u32 ts_mask = 0x7fff;

	// Assume called with size greater than 0
	while (true)
	{
		// Check if fetching is needed
		if (index == fetch_size)
		{
			const auto load_pair = [&](u32 offset)
			{
				offset &= SPU_LS_SIZE - 1;
#ifdef RPCS3_WEB
				if (offset == SPU_LS_SIZE - sizeof(list_element)) [[unlikely]]
				{
					v128 pair;
					spu_ls_read_wrapped(reinterpret_cast<u8*>(&pair), ls, offset, sizeof(pair));
					return pair;
				}
#endif
				return v128::loadu(ls + offset, 0);
			};
			const v128 data0 = load_pair(list_offset);
			const v128 data1 = load_pair(list_offset + 16);
			const v128 data2 = load_pair(list_offset + 32);

			// In a perfect world this would not be needed until after the if but relying on the compiler to keep the elements in SSE registers through it all is unrealistic
			std::memcpy(&items[sizeof(v128) / sizeof(list_element) * 0], &data0, sizeof(v128));
			std::memcpy(&items[sizeof(v128) / sizeof(list_element) * 1], &data1, sizeof(v128));
			std::memcpy(&items[sizeof(v128) / sizeof(list_element) * 2], &data2, sizeof(v128));

			u32 s_size = data0._u32[0];

			// We need to verify matching between odd and even elements (vector test is position independent)
			// 0-5 is the most unlikely couple match for many reasons so it skips the entire check very efficiently in most cases
			// Assumes padding bits should match
#ifdef RPCS3_WEB
			// Rank 4: Symmetric batched PUTL fast path (6 uniform-size elements, zero redundant note_write).
			if (optimization_compatible == MFC_PUT_CMD && s_size == data0._u32[2] && arg_size >= fetch_size * 8)
			{
				const v128 ored = (data0 | data1 | data2) & v128::from64p(std::bit_cast<be_t<u64>>(1ull << 63 | (u64{ts_mask} << 32) | 0xe000'0000));
				const v128 anded = (data0 & data1 & data2) & v128::from64p(std::bit_cast<be_t<u64>>(0xe000'0000 | (u64{ts_mask} << 32)));
				const auto web_batch_put = [&](u32 element_size) -> bool
				{
					if (!element_size) return true;
					if (element_size > 512 || (element_size < 16 ? !std::has_single_bit(element_size) : (element_size & 15) != 0))
						return false;
					if (g_spu_web_dma_diag_mask.load(std::memory_order_relaxed)) [[unlikely]]
						return false;
					const u32 stride = utils::align<u32>(element_size, 16);
					if (arg_lsa > SPU_LS_SIZE - fetch_size * stride)
						return false;
					std::array<u8*, fetch_size> dsts{};
					for (u32 i = 0; i < fetch_size; ++i)
					{
						const u32 ea = items[i].ea;
						if (ea >= RAW_SPU_BASE_ADDR || (ea & (std::min(element_size, 16u) - 1)))
							return false;
						u8* dst = spu_web_dma_contiguous_ptr(ea, static_cast<u16>(element_size));
						if (!dst) return false;
						dsts[i] = dst;
					}
					// Coalesce contiguous elements targeting the same unreserved 4 KiB page
					// (sound: active GETLLAR/LWARX/LDARX/waiters/watches/exec pages fall back).
					u32 i = 0;
					while (i < fetch_size)
					{
						const u32 ea0 = items[i].ea;
						const u32 page = ea0 >> 12;
						if (ea0 < (vm::web_page_rsrv_pages << 12) && ((ea0 + element_size - 1) >> 12) == page)
						{
							u32 end = i + 1;
							while (end < fetch_size)
							{
								const u32 ean = items[end].ea;
								if ((ean >> 12) != page || ((ean + element_size - 1) >> 12) != page)
									break;
								++end;
							}
							auto& page_state = vm::g_web_page_rsrv_state[page];
							const u64 prev = page_state.fetch_add(1, std::memory_order_acq_rel);
							if ((prev & vm::web_page_rsrv_waiter_mask) == 0
								&& vm::g_web_write_page_watches[page].load(std::memory_order_acquire) == 0
								&& !(vm::g_pages[page].load() & (1u << 2))) [[likely]]
							{
								for (u32 k = i; k < end; ++k)
								{
									const u32 lsa = arg_lsa + k * stride + (items[k].ea & 0xf);
									std::memcpy(dsts[k], ls + lsa, element_size);
								}
								page_state.fetch_add(vm::web_page_rsrv_epoch_inc - 1, std::memory_order_release);
								vm::web_note_write_page(page);
								i = end;
								continue;
							}
							page_state.fetch_sub(1, std::memory_order_release);
						}
						const u32 lsa = arg_lsa + i * stride + (ea0 & 0xf);
						spu_web_copy_dma<false>(this, ea0, lsa, dsts[i], ls + lsa, element_size);
						vm::note_write(ea0, element_size);
						++i;
					}
					return true;
				};
				const u32 elem_size = std::bit_cast<be_t<u32>>(s_size) & ts_mask;
				if (ored == anded && web_batch_put(elem_size))
				{
					const u32 stride = utils::align<u32>(elem_size, 16);
					arg_lsa += fetch_size * stride;
					list_offset += fetch_size * sizeof(list_element);
					arg_size -= fetch_size * 8;
					if (!arg_size)
						return true;
					continue;
				}
			}
#endif
			if (optimization_compatible == MFC_GET_CMD && s_size == data0._u32[2] && arg_size >= fetch_size * 8)
			{
				const v128 ored = (data0 | data1 | data2) & v128::from64p(std::bit_cast<be_t<u64>>(1ull << 63 | (u64{ts_mask} << 32) | 0xe000'0000));
				const v128 anded = (data0 & data1 & data2) & v128::from64p(std::bit_cast<be_t<u64>>(0xe000'0000 | (u64{ts_mask} << 32)));

				// Tests:
				// 1. Unset stall-and-notify bit on all 6 elements
				// 2. Equality of transfer size across all 6 elements
				// 3. Match the 512 MiB address region separately for even and odd entries. Check the first entry of each group for MMIO below.
#ifdef RPCS3_WEB
				const auto web_batch_get_fixed = [&](u32 element_size) -> bool
				{
					if (!element_size) return true;
					if (element_size > 512 || (element_size < 16 ? !std::has_single_bit(element_size) : (element_size & 15) != 0))
						return false;
					if (g_spu_web_dma_diag_mask.load(std::memory_order_relaxed)) [[unlikely]]
						return false;
					// Both batch copy paths bypass per-element diagnostics.
					if (g_spu_web_capture_mode.load() != spu_web_capture_mode::disabled
						|| g_spu_web_watch_ls_address.load() < SPU_LS_SIZE || spu_web_dma_watch_address()
						|| g_spu_web_fault_watch_eas.front().load(std::memory_order_relaxed)) [[unlikely]]
						return false;
					const u32 stride = utils::align<u32>(element_size, 16);
					if (arg_lsa > SPU_LS_SIZE - fetch_size * stride)
						return false;
					const bool accurate = g_cfg.core.spu_accurate_dma.get();
					std::array<const u8*, fetch_size> sources;
					std::array<u32, fetch_size> offsets;
					std::array<u64, fetch_size> stamps{};
					std::array<u64, fetch_size> page_stamps{};
					bool can_single_fence = accurate;
					for (u32 i = 0; i < fetch_size; ++i)
					{
						const u32 ea = items[i].ea;
						if (ea & (std::min(element_size, 16u) - 1))
							return false;
						sources[i] = spu_web_dma_contiguous_ptr(ea, static_cast<u16>(element_size));
						if (!sources[i]) return false;
						offsets[i] = ea & 0xf;
						if (can_single_fence && ea < (vm::web_page_rsrv_pages << 12) && ((ea >> 7) == ((ea + element_size - 1) >> 7)))
						{
							const u64 ps = vm::g_web_page_rsrv_state[ea >> 12].load(std::memory_order_acquire);
							const u64 s = vm::reservation_acquire(ea).load();
							if ((ps & (vm::web_page_rsrv_writer_mask | vm::web_page_rsrv_waiter_mask)) || (s & vm::rsrv_lock_mask))
								can_single_fence = false;
							else
							{
								page_stamps[i] = ps;
								stamps[i] = s;
							}
						}
						else
						{
							can_single_fence = false;
						}
					}
					if (can_single_fence)
					{
						for (u32 i = 0; i < fetch_size; ++i)
							std::memcpy(ls + arg_lsa + i * stride + offsets[i], sources[i], element_size);
						std::atomic_thread_fence(std::memory_order_acquire);
						bool all_ok = true;
						for (u32 i = 0; i < fetch_size; ++i)
						{
							if (vm::reservation_acquire(items[i].ea).load() != stamps[i]
								|| vm::g_web_page_rsrv_state[items[i].ea >> 12].load(std::memory_order_acquire) != page_stamps[i])
							{
								all_ok = false;
								break;
							}
						}
						if (all_ok)
							return true;
					}
					for (u32 i = 0; i < fetch_size; ++i)
					{
						const u32 element_lsa = arg_lsa + i * stride + offsets[i];
						u8* const destination = ls + element_lsa;
						if (accurate && items[i].ea < rsx::constants::local_mem_base)
							spu_web_copy_dma<true>(this, items[i].ea, element_lsa, destination, sources[i], element_size);
						else
							std::memcpy(destination, sources[i], element_size);
					}
					return true;
				};
#endif

				if (ored == anded && items[0].ea < RAW_SPU_BASE_ADDR && items[1].ea < RAW_SPU_BASE_ADDR
#ifdef RPCS3_WEB
					&& web_batch_get_fixed(std::bit_cast<be_t<u32>>(s_size) & ts_mask)
#endif
				)
				{
					// Execute the postponed byteswapping and masking
					s_size = std::bit_cast<be_t<u32>>(s_size) & ts_mask;

#if defined(RPCS3_WEB_INTERPRETER_ONLY)
					spu_web_note_ls_boundary(arg_lsa, fetch_size * utils::align<u32>(s_size, 16));
#endif

					// Assume success, prepare the next elements
#ifndef RPCS3_WEB
					u8* dst = this->ls + arg_lsa;
#endif
					arg_lsa += fetch_size * utils::align<u32>(s_size, 16);
					list_offset += fetch_size * sizeof(list_element);
					arg_size -= fetch_size * 8;

#ifdef RPCS3_WEB
					if (!arg_size) return true;
					continue;
#else
					u8* src = vm::_ptr<u8>(0);
#define SRC(ea) (src + (ea))
					// Type which is friendly for fused address calculations
					constexpr usz _128 = 128;

					// This whole function relies on many constraints to be met (crashes real MFC), we can a have minor optimization assuming EA alignment to be +16 with +16 byte transfers
#define MOV_T(type, index, _ea) { const usz ea = _ea; *reinterpret_cast<type*>(dst + index * utils::align<u32>(sizeof(type), 16) + ea % (sizeof(type) < 16 ? 16 : 1)) = *reinterpret_cast<const type*>(SRC(ea)); } void()
#define MOV_128(index, ea) mov_rdata(*reinterpret_cast<decltype(rdata)*>(dst + index * _128), *reinterpret_cast<const decltype(rdata)*>(SRC(ea)))

					switch (s_size)
					{
					case 0:
					{
						if (!arg_size)
						{
							return true;
						}

						continue;
					}
					case 1:
					{
						MOV_T(u8, 0, items[0].ea);
						MOV_T(u8, 1, items[1].ea);
						MOV_T(u8, 2, items[2].ea);
						MOV_T(u8, 3, items[3].ea);
						MOV_T(u8, 4, items[4].ea);
						MOV_T(u8, 5, items[5].ea);

						if (!arg_size)
						{
							return true;
						}

						continue;
					}
					case 2:
					{
						MOV_T(u16, 0, items[0].ea);
						MOV_T(u16, 1, items[1].ea);
						MOV_T(u16, 2, items[2].ea);
						MOV_T(u16, 3, items[3].ea);
						MOV_T(u16, 4, items[4].ea);
						MOV_T(u16, 5, items[5].ea);

						if (!arg_size)
						{
							return true;
						}

						continue;
					}
					case 4:
					{
						MOV_T(u32, 0, items[0].ea);
						MOV_T(u32, 1, items[1].ea);
						MOV_T(u32, 2, items[2].ea);
						MOV_T(u32, 3, items[3].ea);
						MOV_T(u32, 4, items[4].ea);
						MOV_T(u32, 5, items[5].ea);

						if (!arg_size)
						{
							return true;
						}

						continue;
					}
					case 8:
					{
						MOV_T(u64, 0, items[0].ea);
						MOV_T(u64, 1, items[1].ea);
						MOV_T(u64, 2, items[2].ea);
						MOV_T(u64, 3, items[3].ea);
						MOV_T(u64, 4, items[4].ea);
						MOV_T(u64, 5, items[5].ea);

						if (!arg_size)
						{
							return true;
						}

						continue;
					}
					case 16:
					{
						MOV_T(v128, 0, items[0].ea);
						MOV_T(v128, 1, items[1].ea);
						MOV_T(v128, 2, items[2].ea);
						MOV_T(v128, 3, items[3].ea);
						MOV_T(v128, 4, items[4].ea);
						MOV_T(v128, 5, items[5].ea);

						if (!arg_size)
						{
							return true;
						}

						continue;
					}
					case 32:
					{
						struct mem
						{
							v128 a[2];
						};

						MOV_T(mem, 0, items[0].ea);
						MOV_T(mem, 1, items[1].ea);
						MOV_T(mem, 2, items[2].ea);
						MOV_T(mem, 3, items[3].ea);
						MOV_T(mem, 4, items[4].ea);
						MOV_T(mem, 5, items[5].ea);

						if (!arg_size)
						{
							return true;
						}

						continue;
					}
					case 48:
					{
						struct mem
						{
							v128 a[3];
						};

						MOV_T(mem, 0, items[0].ea);
						MOV_T(mem, 1, items[1].ea);
						MOV_T(mem, 2, items[2].ea);
						MOV_T(mem, 3, items[3].ea);
						MOV_T(mem, 4, items[4].ea);
						MOV_T(mem, 5, items[5].ea);

						if (!arg_size)
						{
							return true;
						}

						continue;
					}
					case 64:
					{
						struct mem
						{
							v128 a[4];
						};

						// TODO: Optimize (4 16-bytes movings is bad)
						MOV_T(mem, 0, items[0].ea);
						MOV_T(mem, 1, items[1].ea);
						MOV_T(mem, 2, items[2].ea);
						MOV_T(mem, 3, items[3].ea);
						MOV_T(mem, 4, items[4].ea);
						MOV_T(mem, 5, items[5].ea);

						if (!arg_size)
						{
							return true;
						}

						continue;
					}
					case 128:
					{
						MOV_128(0, items[0].ea);
						MOV_128(1, items[1].ea);
						MOV_128(2, items[2].ea);
						MOV_128(3, items[3].ea);
						MOV_128(4, items[4].ea);
						MOV_128(5, items[5].ea);

						if (!arg_size)
						{
							return true;
						}

						continue;
					}
					case 256:
					{
						const usz ea0 = items[0].ea;
						MOV_128(0, ea0 + 0);
						MOV_128(1, ea0 + _128);
						const usz ea1 = items[1].ea;
						MOV_128(2, ea1 + 0);
						MOV_128(3, ea1 + _128);
						const usz ea2 = items[2].ea;
						MOV_128(4, ea2 + 0);
						MOV_128(5, ea2 + _128);
						const usz ea3 = items[3].ea;
						MOV_128(6, ea3 + 0);
						MOV_128(7, ea3 + _128);
						const usz ea4 = items[4].ea;
						MOV_128(8, ea4 + 0);
						MOV_128(9, ea4 + _128);
						const usz ea5 = items[5].ea;
						MOV_128(10, ea5 + 0);
						MOV_128(11, ea5 + _128);

						if (!arg_size)
						{
							return true;
						}

						continue;
					}
					case 512:
					{
						const usz ea0 = items[0].ea;
						MOV_128(0 , ea0 + _128 * 0);
						MOV_128(1 , ea0 + _128 * 1);
						MOV_128(2 , ea0 + _128 * 2);
						MOV_128(3 , ea0 + _128 * 3);
						const usz ea1 = items[1].ea;
						MOV_128(4 , ea1 + _128 * 0);
						MOV_128(5 , ea1 + _128 * 1);
						MOV_128(6 , ea1 + _128 * 2);
						MOV_128(7 , ea1 + _128 * 3);
						const usz ea2 = items[2].ea;
						MOV_128(8 , ea2 + _128 * 0);
						MOV_128(9 , ea2 + _128 * 1);
						MOV_128(10, ea2 + _128 * 2);
						MOV_128(11, ea2 + _128 * 3);
						const usz ea3 = items[3].ea;
						MOV_128(12, ea3 + _128 * 0);
						MOV_128(13, ea3 + _128 * 1);
						MOV_128(14, ea3 + _128 * 2);
						MOV_128(15, ea3 + _128 * 3);
						const usz ea4 = items[4].ea;
						MOV_128(16, ea4 + _128 * 0);
						MOV_128(17, ea4 + _128 * 1);
						MOV_128(18, ea4 + _128 * 2);
						MOV_128(19, ea4 + _128 * 3);
						const usz ea5 = items[5].ea;
						MOV_128(20, ea5 + _128 * 0);
						MOV_128(21, ea5 + _128 * 1);
						MOV_128(22, ea5 + _128 * 2);
						MOV_128(23, ea5 + _128 * 3);

						if (!arg_size)
						{
							return true;
						}

						continue;
					}
					default:
					{
						// TODO: Are more cases common enough? (in the range of less than 512 bytes because for more than that the optimization is doubtful)
						break;
					}
					}
#undef SRC
#undef MOV_T
#undef MOV_128
					// Optimization miss, revert changes
					arg_lsa -= fetch_size * utils::align<u32>(s_size, 16);
					list_offset -= fetch_size * sizeof(list_element);
					arg_size += fetch_size * 8;
#endif
				}
			}

			// Reset to elements array head
			index = 0;
		}

		const u32 size = items[index].ts & ts_mask;
		const u32 addr = items[index].ea;
#ifdef RPCS3_WEB
		arg_lsa &= SPU_LS_SIZE - 1;
		const bool inline_get = optimization_compatible == MFC_GET_CMD &&
			(!g_cfg.core.spu_accurate_dma || addr >= rsx::constants::local_mem_base);
		// Accurate main-memory GETs resolve the address in do_dma_transfer.
		u8* const host_ptr = (inline_get || optimization_compatible == MFC_PUT_CMD)
			? spu_web_dma_contiguous_ptr(addr, static_cast<u16>(size)) : nullptr;
		const bool local_contiguous = ((arg_lsa | (addr & 0xf)) + size) <= SPU_LS_SIZE;
		const bool host_contiguous = local_contiguous && (!size || addr >= RAW_SPU_BASE_ADDR || host_ptr != nullptr);
#else
		constexpr bool host_contiguous = true;
		constexpr bool inline_get = true;
#endif

		// Try to inline the transfer
		if (inline_get && addr < RAW_SPU_BASE_ADDR && size && host_contiguous && optimization_compatible == MFC_GET_CMD)
		{
#if defined(RPCS3_WEB_INTERPRETER_ONLY)
			spu_web_note_ls_boundary(arg_lsa + (addr & 0xf), size);
#endif
#ifdef RPCS3_WEB
			const u8* src = host_ptr;
#else
			const u8* src = vm::_ptr<u8>(addr);
#endif
			u8* dst = this->ls + arg_lsa + (addr & 0xf);

			switch (u32 _size = size)
			{
			case 1:
			{
				*reinterpret_cast<u8*>(dst) = *reinterpret_cast<const u8*>(src);
				break;
			}
			case 2:
			{
				*reinterpret_cast<u16*>(dst) = *reinterpret_cast<const u16*>(src);
				break;
			}
			case 4:
			{
				*reinterpret_cast<u32*>(dst) = *reinterpret_cast<const u32*>(src);
				break;
			}
			case 8:
			{
				*reinterpret_cast<u64*>(dst) = *reinterpret_cast<const u64*>(src);
				break;
			}
			case 16:
			{
				*reinterpret_cast<v128*>(dst) = *reinterpret_cast<const v128*>(src);
				break;
			}
			case 32:
			{
				reinterpret_cast<v128*>(dst)[0] = reinterpret_cast<const v128*>(src)[0];
				reinterpret_cast<v128*>(dst)[1] = reinterpret_cast<const v128*>(src)[1];
				break;
			}
			case 48:
			{
				reinterpret_cast<v128*>(dst)[0] = reinterpret_cast<const v128*>(src)[0];
				reinterpret_cast<v128*>(dst)[1] = reinterpret_cast<const v128*>(src)[1];
				reinterpret_cast<v128*>(dst)[2] = reinterpret_cast<const v128*>(src)[2];
				break;
			}
			case 64:
			{
				reinterpret_cast<v128*>(dst)[0] = reinterpret_cast<const v128*>(src)[0];
				reinterpret_cast<v128*>(dst)[1] = reinterpret_cast<const v128*>(src)[1];
				reinterpret_cast<v128*>(dst)[2] = reinterpret_cast<const v128*>(src)[2];
				reinterpret_cast<v128*>(dst)[3] = reinterpret_cast<const v128*>(src)[3];
				break;
			}
			case 128:
			{
				mov_rdata(*reinterpret_cast<spu_rdata_t*>(dst), *reinterpret_cast<const spu_rdata_t*>(src));
				break;
			}
			default:
			{
				if (_size > s_rep_movsb_threshold)
				{
					__movsb(dst, src, _size);
				}
				else
				{
					// Avoid unaligned stores in mov_rdata_avx
					if (reinterpret_cast<u64>(dst) & 0x10)
					{
						*reinterpret_cast<v128*>(dst) = *reinterpret_cast<const v128*>(src);

						dst += 16;
						src += 16;
						_size -= 16;
					}

					while (_size >= 128)
					{
						mov_rdata(*reinterpret_cast<spu_rdata_t*>(dst), *reinterpret_cast<const spu_rdata_t*>(src));

						dst += 128;
						src += 128;
						_size -= 128;
					}

					while (_size)
					{
						*reinterpret_cast<v128*>(dst) = *reinterpret_cast<const v128*>(src);

						dst += 16;
						src += 16;
						_size -= 16;
					}
				}

				break;
			}
			}

#ifdef RPCS3_WEB
			spu_web_trace_dma_watch(this, addr, arg_lsa | (addr & 0xf), size, ls + arg_lsa + (addr & 0xf), true);
#endif
			arg_lsa += utils::align<u32>(size, 16);
		}
#ifdef RPCS3_WEB
		else if (size && host_contiguous && optimization_compatible == MFC_PUT_CMD && addr < rsx::constants::local_mem_base)
		{
			const u32 lsa = arg_lsa | (addr & 0xf);
#if defined(RPCS3_WEB_INTERPRETER_ONLY)
			spu_web_note_ls_boundary(lsa, size);
#endif
			spu_web_copy_dma<false>(this, addr, lsa, host_ptr, ls + lsa, size);
			vm::note_write(addr, size);
			spu_web_trace_dma_watch(this, addr, lsa, size, ls + lsa, false,
				/*record_history=*/true, /*descriptors_recorded=*/true);
			arg_lsa += utils::align<u32>(size, 16);
		}
#endif
		// Avoid inlining huge transfers because it intentionally drops range lock unlock
		else if (host_contiguous && optimization_compatible == MFC_PUT_CMD && ((addr >> 28 == rsx::constants::local_mem_base >> 28) || (addr < RAW_SPU_BASE_ADDR && size - 1 <= 0x400 - 1 && (addr % 0x10000 + (size - 1)) < 0x10000)))
		{
#if defined(RPCS3_WEB_INTERPRETER_ONLY)
			spu_web_note_ls_boundary(arg_lsa + (addr & 0xf), size);
#endif
#ifdef RPCS3_WEB
			u8* dst = host_ptr;
#else
			if (addr >> 28 != rsx::constants::local_mem_base >> 28)
			{
				rsx_lock.update_if_enabled(addr, size, range_lock);

				vm::range_lock(range_lock, addr & -128, utils::align<u32>(addr + size, 128) - (addr & -128));
			}
			else
			{
				range_lock->release(0);
				rsx_lock.unlock();
			}

			u8* dst = vm::_ptr<u8>(addr);
#endif
			const u8* src = this->ls + arg_lsa + (addr & 0xf);

			switch (u32 _size = size)
			{
			case 1:
			{
				*reinterpret_cast<u8*>(dst) = *reinterpret_cast<const u8*>(src);
				break;
			}
			case 2:
			{
				*reinterpret_cast<u16*>(dst) = *reinterpret_cast<const u16*>(src);
				break;
			}
			case 4:
			{
				*reinterpret_cast<u32*>(dst) = *reinterpret_cast<const u32*>(src);
				break;
			}
			case 8:
			{
				*reinterpret_cast<u64*>(dst) = *reinterpret_cast<const u64*>(src);
				break;
			}
			case 16:
			{
				*reinterpret_cast<v128*>(dst) = *reinterpret_cast<const v128*>(src);
				break;
			}
			case 32:
			{
				reinterpret_cast<v128*>(dst)[0] = reinterpret_cast<const v128*>(src)[0];
				reinterpret_cast<v128*>(dst)[1] = reinterpret_cast<const v128*>(src)[1];
				break;
			}
			case 48:
			{
				reinterpret_cast<v128*>(dst)[0] = reinterpret_cast<const v128*>(src)[0];
				reinterpret_cast<v128*>(dst)[1] = reinterpret_cast<const v128*>(src)[1];
				reinterpret_cast<v128*>(dst)[2] = reinterpret_cast<const v128*>(src)[2];
				break;
			}
			case 64:
			{
				reinterpret_cast<v128*>(dst)[0] = reinterpret_cast<const v128*>(src)[0];
				reinterpret_cast<v128*>(dst)[1] = reinterpret_cast<const v128*>(src)[1];
				reinterpret_cast<v128*>(dst)[2] = reinterpret_cast<const v128*>(src)[2];
				reinterpret_cast<v128*>(dst)[3] = reinterpret_cast<const v128*>(src)[3];
				break;
			}
			case 128:
			{
				mov_rdata(*reinterpret_cast<spu_rdata_t*>(dst), *reinterpret_cast<const spu_rdata_t*>(src));
				break;
			}
			default:
			{
				if (_size > s_rep_movsb_threshold)
				{
					__movsb(dst, src, _size);
				}
				else
				{
					// Avoid unaligned stores in mov_rdata_avx
					if (reinterpret_cast<u64>(dst) & 0x10)
					{
						*reinterpret_cast<v128*>(dst) = *reinterpret_cast<const v128*>(src);

						dst += 16;
						src += 16;
						_size -= 16;
					}

					while (_size >= 128)
					{
						mov_rdata(*reinterpret_cast<spu_rdata_t*>(dst), *reinterpret_cast<const spu_rdata_t*>(src));

						dst += 128;
						src += 128;
						_size -= 128;
					}

					while (_size)
					{
						*reinterpret_cast<v128*>(dst) = *reinterpret_cast<const v128*>(src);

						dst += 16;
						src += 16;
						_size -= 16;
					}
				}

				break;
			}
			}

			vm::note_write(addr, size);
#ifdef RPCS3_WEB
			spu_web_trace_dma_watch(this, addr, arg_lsa | (addr & 0xf), size, ls + arg_lsa + (addr & 0xf), false);
#endif
			arg_lsa += utils::align<u32>(size, 16);
		}
		else if (size)
		{
#ifndef RPCS3_WEB
			range_lock->release(0);
			rsx_lock.unlock();
#endif

			spu_log.trace("LIST: item=0x%016x, lsa=0x%05x", std::bit_cast<be_t<u64>>(items[index]), arg_lsa | (addr & 0xf));

			transfer.eal  = addr;
			transfer.lsa  = arg_lsa | (addr & 0xf);
			transfer.size = size;

			arg_lsa += utils::align<u32>(size, 16);
			do_dma_transfer(this, transfer, ls);
		}

		arg_size -= 8;

		if (!arg_size)
		{
			// No more elements
			break;
		}

		list_offset += sizeof(list_element);

		if (items[index].sb & 0x80) [[unlikely]]
		{
#ifndef RPCS3_WEB
			range_lock->release(0);
#endif

			ch_stall_mask |= std::rotl<u32>(1, args.tag);

			if (!ch_stall_stat.get_count())
			{
				set_events(SPU_EVENT_SN);
			}

			ch_stall_stat.set_value(std::rotl<u32>(1, args.tag) | ch_stall_stat.get_value());

			args.tag |= 0x80; // Set stalled status
			args.eal = list_offset & (SPU_LS_SIZE - 1);
			args.lsa = arg_lsa;
			args.size = arg_size;
			return false;
		}

		index++;
	}

#ifndef RPCS3_WEB
	range_lock->release(0);
#endif
	return true;
}

bool spu_thread::do_putllc(const spu_mfc_cmd& args)
{
#ifndef RPCS3_WEB
	struct note_store_t { u32 addr; ~note_store_t() { vm::note_write(addr, 128); } } note_store{ args.eal & -128 };
#endif
	perf_meter<"PUTLLC-"_u64> perf0;
	perf_meter<"PUTLLC+"_u64> perf1 = perf0;

	// Store conditionally
	const u32 addr = args.eal & -128;

	if ([&]()
	{
		perf_meter<"PUTLLC."_u64> perf2 = perf0;

		if (raddr != addr)
		{
			return false;
		}

		const auto& to_write = _ref<spu_rdata_t>(args.lsa & 0x3ff80);
		auto& res = vm::reservation_acquire(addr);

		// TODO: Limit scope!!
		rsx::reservation_lock rsx_lock(addr, 128);

		if (rtime != res)
		{
#ifndef RPCS3_WEB
			if (!g_cfg.core.spu_accurate_reservations && cmp_rdata(to_write, rdata))
			{
				raddr = 0;
				return true;
			}
#endif

			return false;
		}

		if (cmp_rdata(to_write, rdata))
		{
#ifndef RPCS3_WEB
			if (!g_cfg.core.spu_accurate_reservations)
			{
				raddr = 0;
				return true;
			}
#endif

			// Writeback of unchanged data. Only check memory change
			// For the comparison, load twice for atomicity
#ifdef RPCS3_WEB
			const auto& cur_data = *reinterpret_cast<const spu_rdata_t*>(vm::g_web_pages[addr >> 12] + (addr & 0xf80));
			if (cmp_rdata(rdata, cur_data) && res == rtime && cmp_rdata(rdata, cur_data) && res.compare_and_swap_test(rtime, rtime + 128))
#else
			if (cmp_rdata(rdata, vm::_ref<spu_rdata_t>(addr)) && res == rtime && cmp_rdata(rdata, vm::_ref<spu_rdata_t>(addr)) && res.compare_and_swap_test(rtime, rtime + 128))
#endif
			{
				raddr = 0; // Disable notification
				return true;
			}

			return false;
		}

#ifndef RPCS3_WEB
		static const auto cast_as = [](void* ptr, usz pos){ return reinterpret_cast<u128*>(ptr) + pos; };
		static const auto cast_as_const = [](const void* ptr, usz pos){ return reinterpret_cast<const u128*>(ptr) + pos; };

		const usz diff16_pos = scan16_rdata(to_write, rdata);
#endif

		auto [_oldd, _ok] = res.fetch_op([&](u64& r)
		{
			if ((r & -128) != rtime || (r & 127))
			{
				return false;
			}

			r += vm::rsrv_unique_lock;
			return true;
		});

		if (!_ok)
		{
			// Already locked or updated: give up
			return false;
		}

#ifndef RPCS3_WEB
		if (!g_cfg.core.spu_accurate_reservations)
		{
			if (addr - spurs_addr <= 0x80)
			{
				mov_rdata(*vm::_ptr<spu_rdata_t>(addr), to_write);
				res += 64;
				return true;
			}
		}
		else
		{
			utils::trigger_write_page_fault(vm::base(addr));
		}
#endif

		auto& super_data = *vm::get_super_ptr<spu_rdata_t>(addr);
		const bool success = [&]()
		{
#ifdef RPCS3_WEB
			const auto* rdata64 = reinterpret_cast<const u64*>(&rdata);
			const auto* write64 = reinterpret_cast<const u64*>(&to_write);
			auto* super64 = reinterpret_cast<u64*>(&super_data);

			// #6: Compute 16-bit diff_mask so modified words skip redundant Pass 1 atomic loads
			// (the CAS in Pass 2 verifies them directly).
			const u32 diff_mask = [&]()
			{
				u32 mask = 0;
				for (usz i = 0; i < 16; ++i)
				{
					if (write64[i] != rdata64[i])
						mask |= (1u << i);
				}
				return mask;
			}();

			// Pass 1: fast relaxed pre-check on unchanged words (Pass 3 re-verifies after SEQ_CST fence).
			for (usz i = 0; i < 16; ++i)
			{
				if (diff_mask & (1u << i))
					continue;
				if (__atomic_load_n(&super64[i], __ATOMIC_RELAXED) != rdata64[i])
				{
					return false;
				}
			}

			if (diff_mask != 0)
			{
				usz committed = 0;
				bool cas_ok = true;
				for (usz i = 0; i < 16; ++i)
				{
					if (!(diff_mask & (1u << i)))
					{
						continue;
					}
					u64 expected = rdata64[i];
					if (!__atomic_compare_exchange_n(&super64[i], &expected, write64[i], false, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
					{
						cas_ok = false;
						break;
					}
					committed = i + 1;
				}

				if (!cas_ok)
				{
					for (usz i = 0; i < committed; ++i)
					{
						if (diff_mask & (1u << i))
						{
							u64 cur = write64[i];
							__atomic_compare_exchange_n(&super64[i], &cur, rdata64[i], false, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED);
						}
					}
					return false;
				}
			}

			// Single SEQ_CST fence orders all Pass 2 CASes before Pass 3 unchanged-word verification,
			// avoiding up to 14 redundant SEQ_CST barriers on every do_putllc.
			__atomic_thread_fence(__ATOMIC_SEQ_CST);
			for (usz i = 0; i < 16; ++i)
			{
				if (!(diff_mask & (1u << i)) && __atomic_load_n(&super64[i], __ATOMIC_ACQUIRE) != rdata64[i])
				{
					for (usz j = 0; j < 16; ++j)
					{
						if (diff_mask & (1u << j))
						{
							u64 cur = write64[j];
							__atomic_compare_exchange_n(&super64[j], &cur, rdata64[j], false, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED);
						}
					}
					return false;
				}
			}

			return true;
#else
			// Full lock (heavyweight)
			// TODO: vm::check_addr
			vm::writer_lock lock(addr, range_lock);

			if (cmp_rdata(rdata, super_data))
			{
				if (diff16_pos != umax)
				{
					// Do it with CMPXCHG16B if possible, this allows to improve accuracy whenever "RSX Accurate Reservations" is off 
					if (atomic_storage<u128>::compare_exchange(*cast_as(super_data, diff16_pos), *cast_as(rdata, diff16_pos), *cast_as_const(to_write, diff16_pos)))
					{
						return true;
					}
				}
				else
				{
					mov_rdata(super_data, to_write);
					return true;
				}
			}

			return false;
#endif
		}();

		res += success ? 64 : 0 - 64;
		return success;
	}())
	{
		if (raddr)
		{
#ifdef RPCS3_WEB
			vm::web_note_write_page(addr >> 12);
			if (vm::g_web_rsx_wait_raddr.load(std::memory_order_relaxed) == addr) [[unlikely]]
			{
				vm::web_notify_rsx_waiter();
			}
			if (spu_web_dma_watch_address()) [[unlikely]]
			{
				const u32 lsa = args.lsa & 0x3ff80;
				spu_web_trace_dma_watch(this, addr, lsa, 128, _ptr<u8>(lsa), false, false);
			}
#endif
			if (raddr != spurs_addr || pc != 0x11e4)
			{
				vm::reservation_notifier_notify(addr, rtime);
			}
			else
			{
				const u32 thread_bit_mask = (1u << index);
				constexpr usz SPU_IDLE = 0x73;

				const bool switched_from_running_to_idle = (static_cast<u8>(rdata[SPU_IDLE]) & thread_bit_mask) == 0 && (_ref<u8>(0x100 + SPU_IDLE) & thread_bit_mask) != 0;

				if (switched_from_running_to_idle)
				{
					vm::reservation_notifier_notify(addr, rtime);
				}
			}

			raddr = 0;
		}

		perf0.reset();
		return true;
	}
	else
	{
		if (raddr)
		{
			// Last check for event before we clear the reservation
			if (~ch_events.load().events & SPU_EVENT_LR)
			{
				if (raddr == addr)
				{
					set_events(SPU_EVENT_LR);
				}
				else
				{
					get_events(SPU_EVENT_LR);
				}
			}
		}

#ifndef RPCS3_WEB
		if (!vm::check_addr(addr, vm::page_writable))
		{
			utils::trigger_write_page_fault(vm::base(addr));
		}
#endif

		raddr = 0;
		perf1.reset();
		return false;
	}
}

void do_cell_atomic_128_store(u32 addr, const void* to_write)
{
#ifdef RPCS3_WEB
	struct note_store_t { u32 addr; ~note_store_t() { vm::web_note_write_addr(addr); } } note_store{ addr };
#else
	struct note_store_t { u32 addr; ~note_store_t() { vm::note_write(addr, 128); } } note_store{ addr };
#endif
	perf_meter<"STORE128"_u64> perf0;

	const auto cpu = get_current_cpu_thread();
	rsx::reservation_lock rsx_lock(addr, 128);

#if !defined(ARCH_WASM32) && !defined(ARCH_WASM64)
	u64 shared_mem = vm::g_shmem[addr >> 16];

	if (!shared_mem)
	{
		shared_mem = addr;
	}
#endif

	{
#ifdef RPCS3_WEB
		auto& sdata = *reinterpret_cast<spu_rdata_t*>(vm::g_web_pages[addr >> 12] + (addr & 0xf80));
#else
		auto& sdata = *vm::get_super_ptr<spu_rdata_t>(addr);
#endif
#if defined(RPCS3_WEB) || defined(ARCH_WASM32) || defined(ARCH_WASM64)
		auto& res = vm::reservation_acquire(addr);
#else
		auto& res = *utils::bless<atomic_t<u128>>(vm::g_reservations + (addr & 0xff80) / 2);
#endif

		if (std::memcmp(static_cast<const u8*>(to_write), &sdata, 16) == 0 && std::memcmp(static_cast<const u8*>(to_write) + 64, &sdata[64], 16) == 0)
		{
			const auto& write_data = *static_cast<const spu_rdata_t*>(to_write);
			const u64 at_read_time = vm::reservation_acquire(addr);

			if (!(at_read_time & 127))
			{
				if (cmp_rdata(sdata, write_data) && at_read_time ==  vm::reservation_acquire(addr) && cmp_rdata(sdata, write_data))
				{
					// Write of the same data (verified atomically)
					vm::try_reservation_update(addr);
					return;
				}
			}
		}

		for (u64 j = 0;; j++)
		{
#if defined(ARCH_WASM32) || defined(ARCH_WASM64)
			auto [_oldd, _ok] = res.fetch_op([&](u64& r)
			{
				if (r & 127)
				{
					return false;
				}

				r |= vm::rsrv_unique_lock | vm::rsrv_putunc_flag;
				return true;
			});

			if (_ok)
			{
				break;
			}
#else
			auto [_oldd, _ok] = res.fetch_op([&](u128& r)
			{
				if (r & 127)
				{
					return false;
				}

				r &= static_cast<u64>(r);
				r |= u128{shared_mem} << 64;
				r |= u128{vm::rsrv_unique_lock | vm::rsrv_putunc_flag};
				return true;
			});

			if (_ok)
			{
				break;
			}

			if (static_cast<u64>(_oldd) & vm::rsrv_putunc_flag && static_cast<u64>(_oldd >> 64) == shared_mem)
			{
				// Abandon store
				for (u64 k = 0;; k++)
				{
					if (res ^ _oldd)
					{
						break;
					}

					if (auto cpu = get_current_cpu_thread(); cpu && cpu->state)
					{
						cpu->check_state();
					}
					else if (k < 15)
					{
						busy_wait(500);
					}
					else
					{
						std::this_thread::yield();
					}
				}

				return static_cast<void>(cpu->test_stopped());
			}
#endif

			if (auto cpu = get_current_cpu_thread(); cpu && cpu->state)
			{
				cpu->check_state();
			}
			else if (j < 15)
			{
				busy_wait(500);
			}
			else
			{
				std::this_thread::yield();
			}
		}

		u64 result = 1;

		if (!g_cfg.core.spu_accurate_reservations)
		{
			mov_rdata(sdata, *static_cast<const spu_rdata_t*>(to_write));
			vm::reservation_acquire(addr) += 32;
		}
		else if (cpu->state & cpu_flag::pause)
		{
			result = 0;
		}
		else
		{
#ifndef RPCS3_WEB
			// Provoke page fault
			utils::trigger_write_page_fault(vm::base(addr));

			// Hard lock
			auto spu = cpu ? cpu->try_get<spu_thread>() : nullptr;

			if (!spu && cpu)
			{
				// For vm::writer_lock
				cpu->state += cpu_flag::wait;
			}

			vm::writer_lock lock(addr, spu ? spu->range_lock : nullptr);
#endif
			mov_rdata(sdata, *static_cast<const spu_rdata_t*>(to_write));
			vm::reservation_acquire(addr) += 32;
		}

		if (result == 0)
		{
			cpu_thread::suspend_all<+2>(cpu, {}, [&]
			{
				mov_rdata(sdata, *static_cast<const spu_rdata_t*>(to_write));
			});

			vm::reservation_acquire(addr) += 32;
			if (g_cfg.core.perf_report) [[unlikely]]
			{
				result = utils::get_tsc() - perf0.get();
			}
		}

		if (result > 20000 && g_cfg.core.perf_report) [[unlikely]]
		{
			perf_log.warning("STORE128: took too long: %.3fus (%u c) (addr=0x%x)", result / (utils::get_tsc_freq() / 1000'000.), result, addr);
		}

		static_cast<void>(cpu->test_stopped());
	}
}

void spu_thread::do_putlluc(const spu_mfc_cmd& args)
{
	perf_meter<"PUTLLUC"_u64> perf0;

	const u32 addr = args.eal & -128;
#ifdef RPCS3_WEB
	// Ensure Sound Rank 1 DMA GETs observe unconditional PUTLLUC writes.
	if ((addr >> 12) < vm::web_page_rsrv_pages)
	{
		vm::g_web_page_rsrv_state[addr >> 12].fetch_add(vm::web_page_rsrv_epoch_inc, std::memory_order_release);
	}
#endif

	if (raddr && addr == raddr && g_cfg.core.spu_accurate_reservations)
	{
		// Try to process PUTLLUC using PUTLLC when a reservation is active:
		// If it fails the reservation is cleared, LR event is set and we fallback to the main implementation
		// All of this is done atomically in PUTLLC
		if (!(ch_events.load().events & SPU_EVENT_LR) && do_putllc(args))
		{
			// Success, return as our job was done here
			return;
		}

		// Failure, fallback to the main implementation
		raddr = 0;
	}

	do_cell_atomic_128_store(addr, _ptr<spu_rdata_t>(args.lsa & 0x3ff80));
#ifdef RPCS3_WEB
	if (spu_web_dma_watch_address()) [[unlikely]]
	{
		const u32 lsa = args.lsa & 0x3ff80;
		spu_web_trace_dma_watch(this, addr, lsa, 128, _ptr<u8>(lsa), false, false);
	}
#endif

	// Cover all waiters (TODO: Get reservation time atomically)
	const u64 rtime = vm::reservation_acquire(addr);
	vm::reservation_notifier_notify(addr, rtime - 128);
	vm::reservation_notifier_notify(addr, rtime - 256);
}

bool spu_thread::do_mfc(bool can_escape, bool must_finish)
{
	u32 removed = 0;
	u32 barrier = 0;
	u32 fence = 0;
	u16 exec_mask = 0;
	bool pending = false;

	auto process_command = [&](spu_mfc_cmd& args)
	{
		// Select tag bit in the tag mask or the stall mask
		const u32 mask = std::rotl<u32>(1, args.tag);

		if ((args.cmd & ~0xc) == MFC_BARRIER_CMD)
		{
			if (static_cast<usz>(&args - mfc_queue) <= removed)
			{
				// Remove barrier-class command if it's the first in the queue
				atomic_fence_seq_cst();
				removed++;
				return true;
			}

			// Block all tags
			barrier |= -1;
			fence |= mask;
			return false;
		}

		if (barrier & mask)
		{
			fence |= mask;
			return false;
		}

		if (args.cmd & (MFC_BARRIER_MASK | MFC_FENCE_MASK) && fence & mask)
		{
			if (args.cmd & MFC_BARRIER_MASK)
			{
				barrier |= mask;
			}

			return false;
		}

		// If command is not enabled in execution mask, execute it later
		if (!(exec_mask & (1u << (&args - mfc_queue))))
		{
			if (args.cmd & MFC_BARRIER_MASK)
			{
				barrier |= mask;
			}

			// Fence is set for any command
			fence |= mask;
			pending = true;
			return false;
		}

		if (args.cmd & MFC_LIST_MASK)
		{
			if (!(args.tag & 0x80))
			{
				if (do_list_transfer(args))
				{
					removed++;
					return true;
				}
			}

			if (args.cmd & MFC_BARRIER_MASK)
			{
				barrier |= mask;
			}

			fence |= mask;
			return false;
		}

		if (args.cmd == MFC_PUTQLLUC_CMD)
		{
			if (fence & mask)
			{
				return false;
			}

			do_putlluc(args);
		}
		else if (args.size)
		{
			do_dma_transfer(this, args, ls);
		}

		removed++;
		return true;
	};

	auto get_exec_mask = [&size = mfc_size]
	{
		// Get commands' execution mask
		// Mask bits are always set when mfc_transfers_shuffling is 0
		return static_cast<u16>((0 - (1u << std::min<u32>(g_cfg.core.mfc_transfers_shuffling, size))) | utils::get_tsc());
	};

	// Process enqueued commands
	while (true)
	{
		removed = 0;
		barrier = 0;
		fence = 0;

		// Shuffle commands execution (if enabled), explicit barriers are obeyed
		pending = false;
		exec_mask = get_exec_mask();

		static_cast<void>(std::remove_if(mfc_queue + 0, mfc_queue + mfc_size, process_command));

		mfc_size -= removed;
		mfc_barrier = barrier;
		mfc_fence = fence;

		if (removed && ch_tag_upd)
		{
			const u32 completed = get_mfc_completed();

			if (completed && ch_tag_upd == MFC_TAG_UPDATE_ANY)
			{
				ch_tag_stat.set_value(completed);
				ch_tag_upd = MFC_TAG_UPDATE_IMMEDIATE;
			}
			else if (completed == ch_tag_mask && ch_tag_upd == MFC_TAG_UPDATE_ALL)
			{
				ch_tag_stat.set_value(completed);
				ch_tag_upd = MFC_TAG_UPDATE_IMMEDIATE;
			}
		}

		if (can_escape && check_mfc_interrupts(pc + 4))
		{
			spu_runtime::g_escape(this);
		}

		if (!pending)
		{
			break;
		}

		if (!must_finish && g_cfg.core.mfc_shuffling_in_steps)
		{
			// Exit early, not all pending commands have to be executed at a single iteration
			// Update last timestamp so the next MFC timeout check will use the current time
			mfc_last_timestamp = get_system_time();
			return true;
		}
	}

	return false;
}

bool spu_thread::check_mfc_interrupts(u32 next_pc)
{
	if (ch_events.load().count && std::exchange(interrupts_enabled, false))
	{
		srr0 = next_pc;

		// Test for BR/BRA instructions (they are equivalent at zero pc)
		const u32 br = _ref<u32>(0);
		pc = (br & 0xfd80007f) == 0x30000000 ? (br >> 5) & 0x3fffc : 0;
		return true;
	}

	return false;
}

bool spu_thread::is_exec_code(u32 addr, std::span<const u8> ls_ptr, u32 base_addr, bool avoid_dead_code, bool is_range_limited)
{
	bool had_conditional = false;

	for (u32 i = 0; i < 40; i++)
	{
		if (addr & ~0x3FFFC)
		{
			return is_range_limited;
		}

		if (addr < base_addr || addr >= base_addr + ls_ptr.size())
		{
			return is_range_limited;
		}

		const u32 addr0 = spu_branch_target(addr);
		const spu_opcode_t op{read_from_ptr<be_t<u32>>(ls_ptr, addr0 - base_addr)};
		const auto type = g_spu_itype.decode(op.opcode);

		if (type == spu_itype::UNK || !op.opcode)
		{
			return false;
		}

		if (type == spu_itype::STOP)
		{
			if (op.rb)
			{
				return false;
			}

			if (avoid_dead_code)
			{
				switch (op.opcode)
				{
				case SYS_SPU_THREAD_STOP_YIELD:
				case SYS_SPU_THREAD_STOP_GROUP_EXIT:
				case SYS_SPU_THREAD_STOP_THREAD_EXIT:
				case SYS_SPU_THREAD_STOP_RECEIVE_EVENT:
				case SYS_SPU_THREAD_STOP_TRY_RECEIVE_EVENT:
				case SYS_SPU_THREAD_STOP_SWITCH_SYSTEM_MODULE:
				{
					break;
				}
				default:
				{
					return false;
				}
				}
			}
		}

		if (type == spu_itype::STOPD && !had_conditional)
		{
			return !avoid_dead_code;
		}

		if (i != 0 && type == spu_itype::STOPD)
		{
			return true;
		}
		if (type & spu_itype::branch)
		{
			if (type == spu_itype::BR && op.rt && op.rt != 127u)
			{
				return false;
			}

			auto results = op_branch_targets(addr, op);

			if (results[0] == umax)
			{
				switch (type)
				{
				case spu_itype::BIZ:
				case spu_itype::BINZ:
				case spu_itype::BIHZ:
				case spu_itype::BIHNZ:
				{
					results[0] = addr + 4;
					break;
				}
				default:
				{
					break;
				}
				}

				if (results[0] == umax)
				{
					break;
				}
			}
			else
			{
				switch (type)
				{
				case spu_itype::BR:
				case spu_itype::BRNZ:
				case spu_itype::BRZ:
				case spu_itype::BRHNZ:
				case spu_itype::BRHZ:
				case spu_itype::BRSL:
				{
					const s32 rel = bf_t<s32, 0, 18>::extract(static_cast<s32>(u32{op.i16} << 2));

					if (rel == 0 && !had_conditional && avoid_dead_code)
					{
						// Infinite loop 100%, detect that as invalid code
						return false;
					}

					// Detect "invalid" relative branches
					// Branch offsets that, although are the only way to get X code address using relative address
					// Rely on overflow/underflow of SPU memory bounds
					// Thus they would behave differently if SPU LS memory size was to increase (evolving the CELL architecture was the original plan)
					// Making them highly unlikely to be valid code

					if (rel < 0)
					{
						if (addr < 0u - rel)
						{
							return is_range_limited;
						}
					}
					else if (SPU_LS_SIZE - addr <= rel + 0u)
					{
						return is_range_limited;
					}

					if (type == spu_itype::BRSL && op.rt == 0)
					{
						// Insert a virtual return-to-next, because it is usually a call
						results[1] = addr + 4;
						std::swap(results[1], results[0]);
					}

					break;
				}
				default:
				{
					break;
				}
				}
			}

			for (usz res_i = 1; res_i < results.size(); res_i++)
			{
				const u32 route_pc = results[res_i];

				if (route_pc >= SPU_LS_SIZE)
				{
					continue;
				}

				if (route_pc < base_addr || route_pc >= base_addr + ls_ptr.size())
				{
					return is_range_limited;
				}

				// Test the validity of a single instruction of the optional target
				// This function can't be too slow and is unlikely to improve results by a great deal
				const u32 op0 = read_from_ptr<be_t<u32>>(ls_ptr, route_pc - base_addr);
				const spu_itype::type type0 = g_spu_itype.decode(op0);

				if (type0 == spu_itype::UNK || !op0)
				{
					return false;
				}

				had_conditional = true;
			}

			addr = spu_branch_target(results[0]);
			continue;
		}

		addr += 4;
	}

	return true;
}

u32 spu_thread::get_mfc_completed() const
{
	return ch_tag_mask & ~mfc_fence;
}

u32 evaluate_spin_optimization(std::span<u8> stats, u64 evaluate_time, const cfg::uint<0, 100>& wait_percent, bool inclined_for_responsiveness = false)
{
	ensure(stats.size() >= 2 && stats.size() <= 16);

	const u32 percent = wait_percent;

	// Predict whether or not to use operating system sleep based on history

	std::array<u8, 16> old_stats{};
	std::copy_n(stats.data(), stats.size(), old_stats.data());

	// Rotate history (prepare newest entry)
	stats[0] = 0;
	std::copy_n(old_stats.data(), stats.size() - 1, stats.data() + 1);

	u32 total_wait = 0;
	u32 zero_count = 0; // Try to ignore major inconsistencies
	u32 consecutive_zero = 0;
	u32 consecutive_zero_or_one = 0;
	u32 consecutive_zero_or_one_tally = 0;

	usz index = umax;

	for (u8 val : old_stats)
	{
		index++;

		if (index == stats.size())
		{
			break;
		}

		total_wait += val;

		if (val == 0)
		{
			if (consecutive_zero == index)
			{
				consecutive_zero++;
				consecutive_zero_or_one++;
				//consecutive_zero_or_one_tally += 0;
			}

			++zero_count;
		}

		if (val == 1)
		{
			if (consecutive_zero_or_one == index)
			{
				consecutive_zero_or_one++;
				consecutive_zero_or_one_tally++;
			}
		}
	}

	if (inclined_for_responsiveness)
	{
		total_wait /= 2;
	}

	// Add to chance if previous wait was long enough
	u32 add_count = 0;

	if (stats.size() == 4)
	{
		add_count = zero_count == 3 && total_wait >= 9 ? (total_wait - 8) * 40
			: zero_count == 2 && total_wait >= 8 ? (total_wait - 7) * 40 
			: zero_count == 1 && total_wait >= 7 ? (total_wait - 6) * 40
			: zero_count == 0 && total_wait >= 4 ? (total_wait - 3) * 40
			: 0;
	}
	else
	{
		add_count = zero_count >= 12 && total_wait >= 80 ? (total_wait - 80) * 30
			: zero_count >= 7 && total_wait >= 30 ? (total_wait - 30) * 10 
			: zero_count >= 4 && total_wait >= 20 ? (total_wait - 20) * 10
			: zero_count >= 0 && total_wait >= 10 ? (total_wait - 10) * 10
			: 0;
	}

	if (stats.size() == 16 && (consecutive_zero >= 2 || (consecutive_zero_or_one >= 3 && consecutive_zero_or_one_tally < consecutive_zero_or_one * 2 / 3)))
	{
		// Thread is back to action after some sleep
		add_count = 0;
	}

	if (stats.size() == 16 && inclined_for_responsiveness && std::count(old_stats.data(), old_stats.data() + 3, 0) >= 2)
	{
		add_count = 0;
	}

	// Evalute its value (shift-right to ensure its randomness with different CPUs)
	const u32 busy_waiting_switch = ((evaluate_time >> 8) % 100 + add_count < percent) ? 1 : 0;

	thread_local usz g_system_wait = 0, g_busy_wait = 0;

	if (busy_waiting_switch)
	{
		g_busy_wait++;
	}
	else
	{
		g_system_wait++;
	}

	if ((g_system_wait + g_busy_wait) && (g_system_wait + g_busy_wait) % 200 == 0)
	{
		spu_log.trace("SPU wait: count=%d. switch=%d, spin=%d, busy=%d, system=%d, {%d, %d, %d, %d}", total_wait, busy_waiting_switch, !"TODO: Spin", +g_busy_wait, +g_system_wait, old_stats[0], old_stats[1], old_stats[2], old_stats[3]);
	}

	if ((g_system_wait + g_busy_wait) % 5000 == 0)
	{
		g_system_wait = 0;
		g_busy_wait = 0;
	}

	return busy_waiting_switch;
}

void spu_thread::web_flush_put_wc(u32 match_ea_line) noexcept
{
#ifdef RPCS3_WEB
	for (auto& slot : web_put_wc)
	{
		if (!slot.valid || (match_ea_line && slot.ea_line != match_ea_line))
			continue;
		if (u8* dst = spu_web_dma_contiguous_ptr(slot.ea_line, 128))
		{
			auto [reservation, stamp] = vm::reservation_lock(slot.ea_line, vm::page_writable, nullptr);
			if (stamp != umax)
			{
				for (u32 b = 0; b < 128; ++b)
				{
					if (slot.dirty[b >> 6] & (1ull << (b & 63)))
						dst[b] = slot.data[b];
				}
				reservation.release(stamp + 128);
				vm::web_note_write_page(slot.ea_line >> 12);
			}
		}
		slot.valid = false;
		slot.dirty[0] = 0;
		slot.dirty[1] = 0;
	}
#else
	(void)match_ea_line;
#endif
}

bool spu_thread::process_mfc_cmd()
{
	// Stall infinitely if MFC queue is full
	while (mfc_size >= 16) [[unlikely]]
	{
		// Reset MFC timestamp in the case of full queue
		mfc_last_timestamp = 0;

		if (test_stopped())
		{
			return false;
		}

		// Process MFC commands
		do_mfc();

		if (mfc_size < 16)
		{
			break;
		}

		auto old = state.add_fetch(cpu_flag::wait);

		if (is_stopped(old))
		{
			return false;
		}

		thread_ctrl::wait_on(state, old);
	}

	spu::scheduler::concurrent_execution_watchdog watchdog(*this);
#ifndef RPCS3_WEB
	spu_log.trace("DMAC: (%s)", ch_mfc_cmd);
#endif

	switch (ch_mfc_cmd.cmd)
	{
	case MFC_SDCRT_CMD:
	case MFC_SDCRTST_CMD:
		return true;
	case MFC_GETLLAR_CMD:
	{
		perf_meter<"GETLLAR"_u64> perf0;

		const u32 addr = ch_mfc_cmd.eal & -128;
#ifdef RPCS3_WEB
		const auto& data = *reinterpret_cast<const spu_rdata_t*>(vm::g_web_pages[addr >> 12] + (addr & 0xf80));
#else
		const auto& data = vm::_ref<spu_rdata_t>(addr);

		if (addr == last_faddr)
		{
			// TODO: make this configurable and possible to disable
			spu_log.trace(u8"GETLLAR after fail: addr=0x%x, time=%u c", last_faddr, (perf0.get() - last_ftsc));
		}

		if (addr == last_faddr && perf0.get() - last_ftsc < 1000 && (vm::reservation_acquire(addr) & -128) == last_ftime)
		{
			rtime = last_ftime;
			raddr = last_faddr;
			last_ftime = 0;
			mov_rdata(_ref<spu_rdata_t>(ch_mfc_cmd.lsa & 0x3ff80), rdata);

			ch_atomic_stat.set_value(MFC_GETLLAR_SUCCESS);
			return true;
		}
		else
		{
			// Silent failure
			last_faddr = 0;
		}
#endif

		if (raddr)
		{
			if (raddr != addr)
			{
				// Last check for event before we replace the reservation with a new one
				if (~ch_events.load().events & SPU_EVENT_LR && reservation_check(raddr, rdata, addr))
				{
					set_events(SPU_EVENT_LR);
				}
			}
			else
			{
				// Check if we can reuse our existing reservation
				auto& res = vm::reservation_acquire(addr);
				const u64 this_time = res;

				if (this_time % 128 == 0 && cmp_rdata(rdata, data))
				{
					mov_rdata(_ref<spu_rdata_t>(ch_mfc_cmd.lsa & 0x3ff80), rdata);
					ch_atomic_stat.set_value(MFC_GETLLAR_SUCCESS);

					// Need to check twice for it to be accurate, the code is before and not after this check for:
					// 1. Reduce time between reservation accesses so TSX panelty would be lowered
					// 2. Increase the chance of change detection: if GETLLAR has been called again new data is probably wanted
					if (this_time == res && cmp_rdata(rdata, data))
					{
						if (this_time != rtime)
						{
							// Reservation was lost but the data itself remains unchanged so try to ignore it
							set_events(SPU_EVENT_LR);
							rtime = this_time;
						}

						if ([&]() -> bool
						{
							// Validation that it is indeed GETLLAR spinning (large time window is intentional)
							if (last_getllar != pc || last_getllar_lsa != ch_mfc_cmd.lsa || last_getllar_addr != addr || last_getllar_gpr1 != gpr[1]._u32[3] || (interrupts_enabled && ch_events.load().mask))
							{
								// Seemingly not
								getllar_busy_waiting_switch = umax;
								getllar_spin_count = 0;
								return true;
							}

#ifdef RPCS3_WEB
							if (block_counter - last_gtsc >= 64)
							{
								getllar_busy_waiting_switch = umax;
								getllar_spin_count = 0;
								return true;
							}
#else
#ifdef __EMSCRIPTEN__
							constexpr u64 getllar_spin_window = 500'000;
#else
							constexpr u64 getllar_spin_window = 5'000;
#endif
							if (perf0.get() - last_gtsc >= getllar_spin_window)
							{
								// Seemingly not
								getllar_busy_waiting_switch = umax;
								getllar_spin_count = 0;
								return true;
							}
#endif

							// Check if LSA points to an OUT buffer on the stack from a caller - unlikely to be a loop
							if (last_getllar_lsa >= SPU_LS_SIZE - 0x10000 && last_getllar_lsa > last_getllar_gpr1)
							{
								auto cs = dump_callstack_list();

								if (!cs.empty() && last_getllar_lsa > cs[0].second)
								{
									getllar_busy_waiting_switch = umax;
									getllar_spin_count = 0;
									return true;
								}
							}

							getllar_spin_count = std::min<u32>(getllar_spin_count + 1, u16{umax});

							if (getllar_busy_waiting_switch == umax && getllar_spin_count == 4)
							{
#ifdef __EMSCRIPTEN__
								// In browser workers, busy-spinning 6 SPURS SPU threads for 400us starves
								// PPU and RSX workers; sleep on the reservation notifier after 4 spins.
								getllar_busy_waiting_switch = g_cfg.core.spu_getllar_spin_optimization_disabled ? 1 : 0;
#else
								// Hidden value to force busy waiting (100 to 1 are dynamically adjusted, 0 is not)
								if (!g_cfg.core.spu_getllar_spin_optimization_disabled)
								{
									getllar_evaluate_time = perf0.get();
									auto& history = getllar_wait_time[(addr % SPU_LS_SIZE) / 128];

									getllar_busy_waiting_switch =
										evaluate_spin_optimization({ history.data(), history.size() }, getllar_evaluate_time, g_cfg.core.spu_getllar_busy_waiting_percentage);
								}
								else
								{
									getllar_busy_waiting_switch = 1;
								}
#endif
							}
#ifndef __EMSCRIPTEN__
							// Don't be stubborn, force operating sleep if too much time has passed
							else if (getllar_busy_waiting_switch == 1 && perf0.get() > getllar_evaluate_time && perf0.get() - getllar_evaluate_time >= 400'000)
							{
								// Hidden value to force busy waiting
								if (!g_cfg.core.spu_getllar_spin_optimization_disabled)
								{
									spu_log.trace("SPU wait for 0x%x", addr);
									getllar_wait_time[(addr % SPU_LS_SIZE) / 128].front() = 1;
									getllar_busy_waiting_switch = 0;
								}
							}
#endif

							// Either 1 or umax
							return getllar_busy_waiting_switch != 0;
						}())
						{
							if (g_cfg.core.mfc_debug)
							{
								auto& dump = mfc_history[mfc_dump_idx++ % spu_thread::max_mfc_dump_idx];
								dump.cmd = ch_mfc_cmd;
								dump.cmd.eah = pc;
								dump.block_hash = block_hash;
								std::memcpy(dump.data, rdata, 128);
							}

							last_getllar = pc;
							last_getllar_gpr1 = gpr[1]._u32[3];
							last_getllar_lsa = ch_mfc_cmd.lsa;

							if (getllar_busy_waiting_switch == 1)
							{
								getllar_wait_time[(addr % SPU_LS_SIZE) / 128].front() = 0;

#if defined(ARCH_X64)
								if (utils::has_um_wait())
								{
									if (utils::has_waitpkg())
									{
										__tpause(std::min<u32>(getllar_spin_count, 10) * 500, 0x1);
									}
									else
									{
										struct check_wait_t
										{
											static FORCE_INLINE bool needs_wait(u64 rtime, const atomic_t<u64>& mem_rtime) noexcept
											{
												return rtime == mem_rtime;
											}
										};

										// Provide the first X64 cache line of the reservation to be tracked
										__mwaitx<check_wait_t>(std::min<u32>(getllar_spin_count, 17) * 500, 0xf0, std::addressof(data), +rtime, vm::reservation_acquire(addr));
									}
								}
								else
#endif
								{
									busy_wait(300);
								}

								if (getllar_spin_count == 3)
								{
									// Check other reservations in other threads
									lv2_obj::notify_all();
								}

								// Reset perf
								perf0.restart();
							}

#ifdef RPCS3_WEB
							last_gtsc = block_counter;
#else
							last_gtsc = perf0.get();
#endif
							return true;
						}

						// Spinning, might as well yield cpu resources
						state += cpu_flag::wait;

						usz cache_line_waiter_index = umax;

#ifdef RPCS3_WEB
						const spu_web_reservation_waiter web_waiter{addr};
#endif
						if (auto [wait_var, flag_val] = vm::reservation_notifier_begin_wait(addr, rtime); wait_var)
						{
							cache_line_waiter_index = register_cache_line_waiter(addr);
							utils::bless<atomic_t<u32>>(&wait_var->raw().wait_flag)->wait(flag_val, atomic_wait_timeout{100'000});
							vm::reservation_notifier_end_wait(*wait_var);
						}

						deregister_cache_line_waiter(cache_line_waiter_index);

						static_cast<void>(test_stopped());

						// Quick check if there were reservation changes
						const u64 new_time = res;

						if (new_time % 128 == 0 && cmp_rdata(rdata, data) && res == new_time && cmp_rdata(rdata, data))
						{
							if (g_cfg.core.mfc_debug)
							{
								auto& dump = mfc_history[mfc_dump_idx++ % spu_thread::max_mfc_dump_idx];
								dump.cmd = ch_mfc_cmd;
								dump.cmd.eah = pc;
								dump.block_hash = block_hash;
								std::memcpy(dump.data, rdata, 128);
							}

							if (new_time != rtime)
							{
								// Reservation was lost but the data itself remains unchanged so try to ignore it
								set_events(SPU_EVENT_LR);
								rtime = new_time;
							}

							u8& val = getllar_wait_time[(addr % SPU_LS_SIZE) / 128].front();
							val = static_cast<u8>(std::min<u32>(val + 1, u8{umax}));

							// Reset perf
							perf0.restart();
#ifdef RPCS3_WEB
							last_gtsc = block_counter;
#else
							last_gtsc = perf0.get();
#endif
							return true;
						}

						static atomic_t<u32> g_changed, g_unchanged;

						if (new_time == this_time && res == this_time)
						{
							spu_log.trace("RTIME unchanged on address 0x%x", addr);

							g_unchanged++;

							// Notify threads manually, memory data has likely changed and broke the reservation for others
							if (vm::reservation_notifier_count(addr, new_time) && res == new_time)
							{
								vm::reservation_notifier_notify(addr, new_time);
							}
						}
						else
						{
							g_changed++;
						}

						if ((g_changed + g_unchanged) % 200 == 0)
						{
							spu_log.trace("SPU GETLLAR wait on RTIME stats: unchanged=%d, changed=%d", +g_unchanged, +g_changed);
						}
					}
				}

				if (this_time == rtime)
				{
					// Notify threads manually, memory data has likely changed and broke the reservation for others
					if (vm::reservation_notifier_count(addr, this_time) && res == this_time)
					{
						vm::reservation_notifier_notify(addr, this_time);
					}
				}

				// We can't, LR needs to be set now
				set_events(SPU_EVENT_LR);
				static_cast<void>(test_stopped());

				// Reset perf
				perf0.restart();
			}

			last_getllar = pc;
#ifdef RPCS3_WEB
			last_gtsc = block_counter;
#else
			last_gtsc = perf0.get();
#endif
		}

		last_getllar_addr = addr;
		getllar_spin_count = 0;
		getllar_busy_waiting_switch = umax;

		u64 ntime = 0;
#ifdef RPCS3_WEB
		vm::web_set_thread_rsrv_page(addr);
#endif
		rsx::reservation_lock rsx_lock(addr, 128);

		for (u64 i = 0; i != umax; [&]()
		{
			if (state & cpu_flag::pause)
			{
				auto& sdata = *vm::get_super_ptr<spu_rdata_t>(addr);

				const bool ok = cpu_thread::if_suspended<0>(this, {&ntime}, [&]
				{
					// Guaranteed success
					ntime = vm::reservation_acquire(addr);
					mov_rdata_nt(rdata, sdata);
				});

				// Exit loop
				if (ok && (ntime & 127) == 0)
				{
					atomic_fence_seq_cst();
					i = -1;
					return;
				}
			}

#ifdef __EMSCRIPTEN__
			if (i < 2) [[likely]]
#else
			if (i < 24) [[likely]]
#endif
			{
				i++;
				busy_wait(300);
			}
			else
			{
				state += cpu_flag::wait + cpu_flag::temp;
				std::this_thread::yield();
				static_cast<void>(check_state());
			}
		}())
		{
			ntime = vm::reservation_acquire(addr);

			if (ntime & 127)
			{
				// There's an on-going reservation store, wait
				continue;
			}

			mov_rdata(rdata, data);

			if (u64 time0 = vm::reservation_acquire(addr); ntime != time0)
			{
				// Reservation data has been modified recently
				if (time0 & vm::rsrv_unique_lock) i += 12;
				continue;
			}

			if (!cmp_rdata(rdata, data))
			{
				i += 2;
				continue;
			}

			if (i >= 15 && g_cfg.core.perf_report) [[unlikely]]
			{
				perf_log.warning("GETLLAR: took too long: %u", i);
			}

			break;
		}

		raddr = addr;
		rtime = ntime;
		mov_rdata(_ref<spu_rdata_t>(ch_mfc_cmd.lsa & 0x3ff80), rdata);

		ch_atomic_stat.set_value(MFC_GETLLAR_SUCCESS);

		if (g_cfg.core.mfc_debug)
		{
			auto& dump = mfc_history[mfc_dump_idx++ % spu_thread::max_mfc_dump_idx];
			dump.cmd = ch_mfc_cmd;
			dump.cmd.eah = pc;
			dump.block_hash = block_hash;
			std::memcpy(dump.data, rdata, 128);
		}

		return true;
	}

	case MFC_PUTLLC_CMD:
	{
		// Avoid logging useless commands if there is no reservation
		const bool dump = g_cfg.core.mfc_debug && raddr;

		const bool is_spurs_task_wait = pc == 0x11e4 && spurs_addr != 0u - 0x80u;

		if (!is_spurs_task_wait || spurs_addr != raddr || spurs_waited)
		{
			//
		}
		else if ((_ref<u8>(0x100 + 0x73) & (1u << index)) == 0 && (static_cast<u8>(rdata[0x73]) & (1u << index)) != 0)
		{
			// Wait for other threads to complete their tasks (temporarily)
			u32 max_run = group->max_run;

			auto [prev_running, ok] = spurs_entered_wait ? std::make_pair(+group->spurs_running, false) :
				group->spurs_running.fetch_op([max_run, num = group->max_num](u32& x)
			{
				if (x >= max_run && max_run < num)
				{
					x--;
					return true;
				}

				return false;
			});

			if (ok || spurs_entered_wait)
			{
				lv2_obj::prepare_for_sleep(*this);

				if (ok)
				{
					if (prev_running == max_run)
					{
						group->spurs_running.notify_one();

						if (group->spurs_running == max_run - 1)
						{
							// Try to let another thread slip in and take over execution
							thread_ctrl::wait_for(300);

							// Update value
							prev_running = group->spurs_running + 1;
						}
					}

					// Restore state
					prev_running--;
				}

				const u64 before = get_system_time();
				u64 current = before;

				spurs_waited = true;
				spurs_entered_wait = true;

				// Wait the duration of one and a half tasks
				const u64 spurs_wait_time = std::clamp<u64>(spurs_average_task_duration / spurs_task_count_to_calculate * 3 / 2, 10'000, 100'000);
				spurs_wait_duration_last = spurs_wait_time;

				if (spurs_last_task_timestamp)
				{
					const u64 avg_entry = spurs_average_task_duration / spurs_task_count_to_calculate;
					spurs_average_task_duration -= avg_entry;
					spurs_average_task_duration += std::min<u64>(45'000, current - spurs_last_task_timestamp);
					spu_log.trace("duration: %d, avg=%d", current - spurs_last_task_timestamp, spurs_average_task_duration / spurs_task_count_to_calculate);
					spurs_last_task_timestamp = 0;
				}

				while (true)
				{
					if (is_stopped() || current - before >= spurs_wait_time)
					{
						// Timed-out
						group->spurs_running++;
						break;
					}

					if (prev_running >= max_run)
					{
						thread_ctrl::wait_on(group->spurs_running, prev_running, spurs_wait_time - (current - before));
					}

					max_run = group->max_run;

					prev_running = group->spurs_running.fetch_op([max_run](u32& x)
					{
						if (x < max_run)
						{
							x++;
							return true;
						}

						return false;
					}).first;

					if (prev_running < max_run)
					{
						break;
					}

					current = get_system_time();
				}

				state += cpu_flag::temp;
				static_cast<void>(test_stopped());
			}
		}

		if (do_putllc(ch_mfc_cmd))
		{
			ch_atomic_stat.set_value(MFC_PUTLLC_SUCCESS);

			if (is_spurs_task_wait)
			{
				const bool is_idle = (_ref<u8>(0x100 + 0x73) & (1u << index)) != 0;
				const bool was_idle = (static_cast<u8>(rdata[0x73]) & (1u << index)) != 0;

				if (!was_idle && is_idle)
				{
					const u32 prev_running = group->spurs_running.fetch_op([](u32& x)
					{
						if (x)
						{
							x--;
							return true;
						}

						return false;
					}).first;

					if (prev_running)
					{
						spurs_entered_wait = true;
					}

					if (prev_running == group->max_run && prev_running < group->max_num)
					{
						group->spurs_running.notify_one();
					}
				}
				else if (was_idle && !is_idle)
				{
					// Cleanup
#ifndef RPCS3_WEB
					const u64 current = get_system_time();

					if (spurs_last_task_timestamp)
					{
						const u64 avg_entry = spurs_average_task_duration / spurs_task_count_to_calculate;
						spurs_average_task_duration -= avg_entry;
						spurs_average_task_duration += std::min<u64>(45'000, current - spurs_last_task_timestamp);
						spu_log.trace("duration: %d, avg=%d", current - spurs_last_task_timestamp, spurs_average_task_duration / spurs_task_count_to_calculate);
						spurs_last_task_timestamp = 0;
					}

					spurs_last_task_timestamp = current;
#endif
					spurs_waited = false;
					spurs_entered_wait = false;
				}
			}
		}
		else
		{
			ch_atomic_stat.set_value(MFC_PUTLLC_FAILURE);
		}

		if (dump)
		{
			auto& dump = mfc_history[mfc_dump_idx++ % max_mfc_dump_idx];
			dump.cmd = ch_mfc_cmd;
			dump.cmd.eah = pc;
			dump.cmd.tag = static_cast<u32>(ch_atomic_stat.get_value()); // Use tag as atomic status
			dump.block_hash = block_hash;
			std::memcpy(dump.data, _ptr<u8>(ch_mfc_cmd.lsa & 0x3ff80), 128);
		}

		static_cast<void>(test_stopped());
		return true;
	}
	case MFC_PUTLLUC_CMD:
	{
		if (g_cfg.core.mfc_debug)
		{
			auto& dump = mfc_history[mfc_dump_idx++ % max_mfc_dump_idx];
			dump.cmd = ch_mfc_cmd;
			dump.cmd.eah = pc;
			dump.block_hash = block_hash;
			std::memcpy(dump.data, _ptr<u8>(ch_mfc_cmd.lsa & 0x3ff80), 128);
		}

		do_putlluc(ch_mfc_cmd);
		ch_atomic_stat.set_value(MFC_PUTLLUC_SUCCESS);
		static_cast<void>(test_stopped());
		return true;
	}
	case MFC_PUTQLLUC_CMD:
	{
		if (g_cfg.core.mfc_debug)
		{
			auto& dump = mfc_history[mfc_dump_idx++ % max_mfc_dump_idx];
			dump.cmd = ch_mfc_cmd;
			dump.cmd.eah = pc;
			dump.block_hash = block_hash;
			std::memcpy(dump.data, _ptr<u8>(ch_mfc_cmd.lsa & 0x3ff80), 128);
		}

		const u32 mask = std::rotl<u32>(1, ch_mfc_cmd.tag);

		if ((mfc_barrier | mfc_fence) & mask) [[unlikely]]
		{
			mfc_queue[mfc_size++] = ch_mfc_cmd;
			mfc_fence |= mask;
		}
		else
		{
			do_putlluc(ch_mfc_cmd);
		}

		return true;
	}
	case MFC_SNDSIG_CMD:
	case MFC_SNDSIGB_CMD:
	case MFC_SNDSIGF_CMD:
	{
		if (ch_mfc_cmd.size != 4)
		{
			break;
		}

		[[fallthrough]];
	}
	case MFC_PUT_CMD:
	case MFC_PUTB_CMD:
	case MFC_PUTF_CMD:
	case MFC_PUTR_CMD:
	case MFC_PUTRB_CMD:
	case MFC_PUTRF_CMD:
	case MFC_GET_CMD:
	case MFC_GETB_CMD:
	case MFC_GETF_CMD:
	case MFC_SDCRZ_CMD:
	{
		if (ch_mfc_cmd.size <= 0x4000) [[likely]]
		{
			if (do_dma_check(ch_mfc_cmd)) [[likely]]
			{
				if (!g_cfg.core.mfc_transfers_shuffling)
				{
					if (ch_mfc_cmd.size)
					{
						do_dma_transfer(this, ch_mfc_cmd, ls);
					}

					return true;
				}

				if (!state.test_and_set(cpu_flag::pending))
					mfc_last_timestamp = get_system_time();
			}

			mfc_queue[mfc_size++] = ch_mfc_cmd;
			mfc_fence |= std::rotl<u32>(1, ch_mfc_cmd.tag);

			if (ch_mfc_cmd.cmd & MFC_BARRIER_MASK)
			{
				mfc_barrier |= std::rotl<u32>(1, ch_mfc_cmd.tag);
			}

			return true;
		}

		break;
	}
	case MFC_PUTL_CMD:
	case MFC_PUTLB_CMD:
	case MFC_PUTLF_CMD:
	case MFC_PUTRL_CMD:
	case MFC_PUTRLB_CMD:
	case MFC_PUTRLF_CMD:
	case MFC_GETL_CMD:
	case MFC_GETLB_CMD:
	case MFC_GETLF_CMD:
	{
		if (ch_mfc_cmd.size <= 0x4000) [[likely]]
		{
			auto& cmd = mfc_queue[mfc_size];
			cmd = ch_mfc_cmd;

			//if (g_cfg.core.mfc_debug)
			//{
			//  TODO: This needs a disambiguator with list elements dumping
			//	auto& dump = mfc_history[mfc_dump_idx++ % max_mfc_dump_idx];
			//	dump.cmd = ch_mfc_cmd;
			//	dump.cmd.eah = pc;
			//	std::memcpy(dump.data, _ptr<u8>(ch_mfc_cmd.eah & 0x3fff0), std::min<u32>(ch_mfc_cmd.size, 128));
			//}

			if (do_dma_check(cmd)) [[likely]]
			{
				if (!g_cfg.core.mfc_transfers_shuffling)
				{
					if (!cmd.size || do_list_transfer(cmd)) [[likely]]
					{
						return true;
					}
				}
				else
				{
					if (!state.test_and_set(cpu_flag::pending))
						mfc_last_timestamp = get_system_time();
				}
			}

			mfc_size++;
			mfc_fence |= std::rotl<u32>(1, cmd.tag);

			if (cmd.cmd & MFC_BARRIER_MASK)
			{
				mfc_barrier |= std::rotl<u32>(1, cmd.tag);
			}

			if (check_mfc_interrupts(pc + 4))
			{
				do_mfc(false);
				spu_runtime::g_escape(this);
			}

			return true;
		}

		break;
	}
	case MFC_BARRIER_CMD:
	case MFC_EIEIO_CMD:
	case MFC_SYNC_CMD:
	{
		if (mfc_size == 0)
		{
			atomic_fence_seq_cst();
		}
		else
		{
			mfc_queue[mfc_size++] = ch_mfc_cmd;
			mfc_barrier |= -1;
			mfc_fence |= std::rotl<u32>(1, ch_mfc_cmd.tag);
		}

		return true;
	}
	default:
	{
		break;
	}
	}

	fmt::throw_exception("Unknown command (cmd=%s, lsa=0x%x, ea=0x%llx, tag=0x%x, size=0x%x)",
		ch_mfc_cmd.cmd, ch_mfc_cmd.lsa, ch_mfc_cmd.eal, ch_mfc_cmd.tag, ch_mfc_cmd.size);
}

bool spu_thread::reservation_check(u32 addr, const decltype(rdata)& data, u32 current_eal) const
{
	if (!addr)
	{
		// No reservation to be lost in the first place
		return false;
	}

	if ((vm::reservation_acquire(addr) & -128) != rtime)
	{
		return true;
	}

#ifdef RPCS3_WEB
	(void)current_eal;
	if (u8* page = vm::g_web_pages[addr >> 12]) [[likely]]
	{
		return !cmp_rdata(data, *reinterpret_cast<const decltype(rdata)*>(page + (addr & 0xfff)));
	}
	return true;
#else
	if ((addr >> 28) < 2 || (addr >> 28) == 0xd)
	{
		// Always-allocated memory does not need strict checking (vm::main or vm::stack)
		return !cmp_rdata(data, *vm::get_super_ptr<decltype(rdata)>(addr));
	}

	if ((addr >> 20) == (current_eal >> 20))
	{
		if (vm::check_addr(addr, vm::page_1m_size))
		{
			// Same random-access-memory page as the current MFC command, assume allocated
			return !cmp_rdata(data, vm::_ref<decltype(rdata)>(addr));
		}

		if ((addr >> 16) == (current_eal >> 16) && vm::check_addr(addr, vm::page_64k_size))
		{
			// Same random-access-memory page as the current MFC command, assume allocated
			return !cmp_rdata(data, vm::_ref<decltype(rdata)>(addr));
		}
	}

	// Ensure data is allocated (HACK: would raise LR event if not)
	// Set range_lock first optimistically
	range_lock->store(u64{128} << 32 | addr | vm::range_readable);

	u64 lock_val = *std::prev(std::end(vm::g_range_lock_set));
	u64 old_lock = 0;

	while (lock_val != old_lock)
	{
		// Since we want to read data, let's check readability first
		if (!(lock_val & vm::range_readable))
		{
			// Only one abnormal operation is "unreadable"
			if ((lock_val >> vm::range_pos) == (vm::range_locked >> vm::range_pos))
			{
				// All page flags are untouched and can be read safely
				if (!vm::check_addr(addr))
				{
					// Assume our memory is being (de)allocated
					range_lock->release(0);
					break;
				}

				// g_shmem values are unchanged too
				const u64 is_shmem = vm::g_shmem[addr >> 16];

				const u64 test_addr = is_shmem ? (is_shmem | static_cast<u16>(addr)) / 128 : u64{addr} / 128;
				const u64 lock_addr = lock_val / 128;

				if (test_addr == lock_addr)
				{
					// Our reservation is locked
					range_lock->release(0);
					break;
				}

				break;
			}
		}

		// Fallback to normal range check
		const u64 lock_addr = static_cast<u32>(lock_val);
		const u32 lock_size = static_cast<u32>(lock_val << 3 >> 35);

		if (lock_addr + lock_size <= addr || lock_addr >= addr + 128)
		{
			// We are outside locked range, so page flags are unaffected
			if (!vm::check_addr(addr))
			{
				range_lock->release(0);
				break;
			}
		}
		else if (!(lock_val & vm::range_readable))
		{
			range_lock->release(0);
			break;
		}

		old_lock = std::exchange(lock_val, *std::prev(std::end(vm::g_range_lock_set)));
	}

	if (!range_lock->load()) [[unlikely]]
	{
		return true;
	}

	const bool res = cmp_rdata(data, vm::_ref<decltype(rdata)>(addr));

	range_lock->release(0);
	return !res;
#endif
}

bool spu_thread::reservation_check(u32 addr, u32 hash, atomic_t<u64, 128>* range_lock)
{
#ifdef RPCS3_WEB
	(void)range_lock;
	if (u8* page = vm::g_web_pages[addr >> 12]) [[likely]]
	{
		return compute_rdata_hash32(*reinterpret_cast<const decltype(rdata)*>(page + (addr & 0xfff))) != hash;
	}
	return true;
#else
	if ((addr >> 28) < 2 || (addr >> 28) == 0xd)
	{
		// Always-allocated memory does not need strict checking (vm::main or vm::stack)
		return compute_rdata_hash32(*vm::get_super_ptr<decltype(rdata)>(addr)) != hash;
	}

	// Ensure data is allocated (HACK: would raise LR event if not)
	// Set range_lock first optimistically
	range_lock->store(u64{128} << 32 | addr | vm::range_readable);

	u64 lock_val = *std::prev(std::end(vm::g_range_lock_set));
	u64 old_lock = 0;

	while (lock_val != old_lock)
	{
		// Since we want to read data, let's check readability first
		if (!(lock_val & vm::range_readable))
		{
			// Only one abnormal operation is "unreadable"
			if ((lock_val >> vm::range_pos) == (vm::range_locked >> vm::range_pos))
			{
				// All page flags are untouched and can be read safely
				if (!vm::check_addr(addr))
				{
					// Assume our memory is being (de)allocated
					range_lock->release(0);
					break;
				}

				// g_shmem values are unchanged too
				const u64 is_shmem = vm::g_shmem[addr >> 16];

				const u64 test_addr = is_shmem ? (is_shmem | static_cast<u16>(addr)) / 128 : u64{addr} / 128;
				const u64 lock_addr = lock_val / 128;

				if (test_addr == lock_addr)
				{
					// Our reservation is locked
					range_lock->release(0);
					break;
				}

				break;
			}
		}

		// Fallback to normal range check
		const u64 lock_addr = static_cast<u32>(lock_val);
		const u32 lock_size = static_cast<u32>(lock_val << 3 >> 35);

		if (lock_addr + lock_size <= addr || lock_addr >= addr + 128)
		{
			// We are outside locked range, so page flags are unaffected
			if (!vm::check_addr(addr))
			{
				range_lock->release(0);
				break;
			}
		}
		else if (!(lock_val & vm::range_readable))
		{
			range_lock->release(0);
			break;
		}

		old_lock = std::exchange(lock_val, *std::prev(std::end(vm::g_range_lock_set)));
	}

	if (!range_lock->load()) [[unlikely]]
	{
		return true;
	}

	const bool res = compute_rdata_hash32(*vm::get_super_ptr<decltype(rdata)>(addr)) == hash;

	range_lock->release(0);
	return !res;
#endif
}

usz spu_thread::register_cache_line_waiter(u32 addr)
{
	const u64 value = u64{compute_rdata_hash32(rdata)} << 32 | addr;

	for (usz attempts = 0; attempts < 2; attempts++)
	{
		// First, scan for a matching address waiter
		// Remembering a potentially empty spot
		usz empty_it = umax;

		for (usz i = 0; i < std::size(g_spu_waiters_by_value); i++)
		{
			auto [old, ok] = g_spu_waiters_by_value[i].fetch_op([&](u64& x)
			{
				if (x == 0)
				{
					empty_it = i;
					return false;
				}

				if ((x & -128) == value)
				{
					x++;
					return true;
				}

				return false;
			});

			if (ok)
			{
				return i;
			}
		}

		if (empty_it == umax)
		{
			continue;
		}

		// If we did not find existing an waiter, try to occupy an empty spot
		if (g_spu_waiters_by_value[empty_it].compare_and_swap_test(0, value + 1))
		{
			return empty_it;
		}
	}

	return umax;
}


void spu_thread::deregister_cache_line_waiter(usz index)
{
	if (index == umax)
	{
		return;
	}

	ensure(index < std::size(g_spu_waiters_by_value));

	g_spu_waiters_by_value[index].atomic_op([](u64& x)
	{
		x--;

		if ((x & 127) == 0)
		{
			x = 0;
		}
	});
}

std::pair<u32, u32> spu_thread::read_dec() const
{
	const u64 res = ch_dec_value - (is_dec_frozen ? 0 : (get_timebased_time() - ch_dec_start_timestamp));
	return {static_cast<u32>(res), static_cast<u32>(res >> 32)};
}

spu_thread::ch_events_t spu_thread::get_events(u64 mask_hint, bool waiting, bool reading)
{
	if (auto mask1 = ch_events.load().mask; mask1 & ~SPU_EVENT_IMPLEMENTED)
	{
		fmt::throw_exception("SPU Events not implemented (mask=0x%x)", mask1);
	}

retry:
	u32 collect = 0;

	// Check reservation status and set SPU_EVENT_LR if lost
	if (mask_hint & SPU_EVENT_LR)
	{
		if (reservation_check(raddr, rdata))
		{
			collect |= SPU_EVENT_LR;
			raddr = 0;
		}
	}

	// SPU Decrementer Event on underflow (use the upper 32-bits to determine it)
	if (mask_hint & SPU_EVENT_TM)
	{
		if (const u64 res = read_dec().second)
		{
			// Set next event to the next time the decrementer underflows
			ch_dec_start_timestamp -= res << 32;
			collect |= SPU_EVENT_TM;
		}
	}

	if (collect)
	{
		set_events(collect);
	}

	auto [res, ok] = ch_events.fetch_op([&](ch_events_t& events)
	{
		if (!reading)
			return false;
		if (waiting)
			events.waiting = !events.count;

		events.count = false;
		return true;
	});

	if (reading && res.locks && mask_hint & (SPU_EVENT_S1 | SPU_EVENT_S2))
	{
		busy_wait(100);
		goto retry;
	}

	return res;
}

void spu_thread::set_events(u32 bits)
{
	if (ch_events.atomic_op([&](ch_events_t& events)
	{
		events.events |= bits;

		// If one masked event was fired, set the channel count (even if the event bit was already 1)
		if (events.mask & bits)
		{
			events.count = true;
			return !!events.waiting && (bits & (SPU_EVENT_S1 | SPU_EVENT_S2));
		}

		return false;
	}))
	{
		notify();
	}
}

void spu_thread::set_interrupt_status(bool enable)
{
	if (enable)
	{
		// Detect enabling interrupts with events masked
		if (auto mask = ch_events.load().mask; mask & SPU_EVENT_INTR_BUSY_CHECK)
		{
#ifndef RPCS3_WEB_INTERPRETER_ONLY
			// The browser runs every block through the interpreter loop's cpu_work checking whatever the
			// decoder (compiled blocks take interrupts at their own check sites), so it keeps this mode
			if (g_cfg.core.spu_decoder != spu_decoder_type::_static && g_cfg.core.spu_decoder != spu_decoder_type::dynamic)
			{
				fmt::throw_exception("SPU Interrupts not implemented (mask=0x%x): Use [%s] SPU decoder", mask, spu_decoder_type::dynamic);
			}
#endif

			spu_log.trace("SPU Interrupts (mask=0x%x) are using CPU busy checking mode", mask);

			// Process interrupts in cpu_work()
			if (state.none_of(cpu_flag::pending))
			{
				state += cpu_flag::pending;
			}
		}
	}

	interrupts_enabled = enable;
}

u32 spu_thread::get_ch_count(u32 ch)
{
	if (g_spu_web_trace_lo <= pc && pc < g_spu_web_trace_hi)
	{
		const u32 r = get_ch_count_impl(ch);
		spu_log.warning("web-trace[%u] pc=0x%05x rchcnt(%u) -> %u", index, pc, ch, r);
		return r;
	}

	return get_ch_count_impl(ch);
}

u32 spu_thread::get_ch_count_impl(u32 ch)
{
	if (ch < 128) spu_log.trace("get_ch_count(ch=%s)", spu_ch_name[ch]);

	switch (ch)
	{
	case SPU_WrOutMbox:       return ch_out_mbox.get_count() ^ 1;
	case SPU_WrOutIntrMbox:   return ch_out_intr_mbox.get_count() ^ 1;
	case SPU_RdInMbox:        return ch_in_mbox.get_count();
	case MFC_RdTagStat:       return ch_tag_stat.get_count();
	case MFC_RdListStallStat: return ch_stall_stat.get_count();
	case MFC_WrTagUpdate:     return 1;
	case SPU_RdSigNotify1:    return ch_snr1.get_count();
	case SPU_RdSigNotify2:    return ch_snr2.get_count();
	case MFC_RdAtomicStat:    return ch_atomic_stat.get_count();
	case SPU_RdEventStat:     return static_cast<u32>(get_events().count);
	case MFC_Cmd:             return 16 - mfc_size;

	// Channels with a constant count of 1:
	case SPU_WrEventMask:
	case SPU_WrEventAck:
	case SPU_WrDec:
	case SPU_RdDec:
	case SPU_RdEventMask:
	case SPU_RdMachStat:
	case SPU_WrSRR0:
	case SPU_RdSRR0:
	case SPU_Set_Bkmk_Tag:
	case SPU_PM_Start_Ev:
	case SPU_PM_Stop_Ev:
	case MFC_RdTagMask:
	case MFC_LSA:
	case MFC_EAH:
	case MFC_EAL:
	case MFC_Size:
	case MFC_TagID:
	case MFC_WrTagMask:
	case MFC_WrListStallAck:
		return 1;
	default: break;
	}

	ensure(ch < 128u);
	spu_log.error("Unknown/illegal channel in RCHCNT (ch=%s)", spu_ch_name[ch]);
	return 0; // Default count
}

s64 spu_thread::get_ch_value(u32 ch)
{
	if (g_spu_web_trace_lo <= pc && pc < g_spu_web_trace_hi)
	{
		const s64 r = get_ch_value_impl(ch);
		spu_log.warning("web-trace[%u] pc=0x%05x rdch(%u) -> 0x%llx st=0x%x", index, pc, ch, r, +state);
		return r;
	}

	return get_ch_value_impl(ch);
}

s64 spu_thread::get_ch_value_impl(u32 ch)
{
	if (ch < 128) spu_log.trace("get_ch_value(ch=%s)", spu_ch_name[ch]);

	auto read_channel = [&](spu_channel& channel) -> s64
	{
		if (channel.get_count() == 0)
		{
			state += cpu_flag::wait + cpu_flag::temp;
		}

		if (state & cpu_flag::pending)
		{
			do_mfc();
		}

		// Reset GETLLAR metadata
		last_getllar_addr = umax;

		const s64 out = channel.pop_wait(*this);

		if (state & cpu_flag::wait)
		{
			wakeup_delay();
		}

		static_cast<void>(test_stopped());
		return out;
	};

	switch (ch)
	{
	case SPU_RdSRR0:
	{
		return srr0;
	}
	case SPU_RdInMbox:
	{
		if (ch_in_mbox.get_count() == 0)
		{
			state += cpu_flag::wait;
		}

		while (true)
		{
			if (state & cpu_flag::pending)
			{
				do_mfc();
			}

			const auto [old_count, out] = ch_in_mbox.pop_wait(*this);

			if (old_count)
			{
				if (old_count == 4 /* SPU_IN_MBOX_THRESHOLD */) // TODO: check this
				{
					int_ctrl[2].set(SPU_INT2_STAT_SPU_MAILBOX_THRESHOLD_INT);
				}

				check_state();
				return out;
			}

			auto old = +state;

			if (is_stopped(old))
			{
				return -1;
			}

			thread_ctrl::wait_on(state, old);
		}

		fmt::throw_exception("Unreachable"); // Fix unannotated fallthrough warning
	}

	case MFC_RdTagStat:
	{
		if (state & cpu_flag::pending)
		{
			do_mfc();
		}

		if (u32 out; ch_tag_stat.try_read(out))
		{
			ch_tag_stat.set_value(0, false);
			return out;
		}

		return read_channel(ch_tag_stat);
	}

	case MFC_RdTagMask:
	{
		return ch_tag_mask;
	}

	case SPU_RdSigNotify1:
	{
		return read_channel(ch_snr1);
	}

	case SPU_RdSigNotify2:
	{
		return read_channel(ch_snr2);
	}

	case MFC_RdAtomicStat:
	{
		if (u32 out; ch_atomic_stat.try_read(out))
		{
			ch_atomic_stat.set_value(0, false);
			return out;
		}

		// Will stall infinitely
		return read_channel(ch_atomic_stat);
	}

	case MFC_RdListStallStat:
	{
		if (u32 out; ch_stall_stat.try_read(out))
		{
			ch_stall_stat.set_value(0, false);
			return out;
		}

		// Will stall infinitely
		return read_channel(ch_stall_stat);
	}

	case SPU_RdDec:
	{
		u32 out = read_dec().first;

		//Polling: We might as well hint to the scheduler to slot in another thread since this one is counting down
		if (g_cfg.core.spu_loop_detection && out > spu::scheduler::native_jiffy_duration_us)
		{
			state += cpu_flag::wait;
			std::this_thread::yield();
		}

		return out;
	}

	case SPU_RdEventMask:
	{
		return ch_events.load().mask;
	}

	case SPU_RdEventStat:
	{
		const u32 mask1 = ch_events.load().mask;

		auto events = get_events(mask1, false, true);

		if (events.count)
		{
			return events.events & mask1;
		}

#ifdef RPCS3_WEB
		if (g_spu_web_capture_mode.load() == spu_web_capture_mode::event_wait &&
			pc == g_spu_web_watch_ls_address.load()) [[unlikely]]
		{
			spu_web_capture_local_store(*this, pc, SPU_LS_SIZE);
		}
#endif

		spu_function_logger logger(*this, "MFC Events read");

		lv2_obj::prepare_for_sleep(*this);

		using resrv_ptr = std::add_pointer_t<const decltype(rdata)>;

		resrv_mem = vm::get_super_ptr<decltype(rdata)>(raddr);
		std::shared_ptr<utils::shm> rdata_shm;

		const u32 old_raddr = raddr;

		// Does not need to safe-access reservation if LR is the only event masked
		// Because it's either an access violation or a live-lock if an invalid memory is passed
		if (raddr && mask1 > SPU_EVENT_LR)
		{
			auto area = vm::get(vm::any, raddr);

			if (area && (area->flags & vm::preallocated))
			{
				if (!vm::check_addr(raddr))
				{
					resrv_mem = nullptr;
				}
			}
			else if (area)
			{
				// Ensure possession over reservation memory so it won't be de-allocated
				auto [base_addr, shm_] = area->peek(raddr);

				if (shm_)
				{
					const u32 data_offs = raddr - base_addr;
					rdata_shm = std::move(shm_);
					resrv_mem = reinterpret_cast<resrv_ptr>(rdata_shm->get() + data_offs);
				}
			}

			if (!resrv_mem)
			{
				spu_log.error("A dangling reservation address has been found while reading SPU_RdEventStat channel. (addr=0x%x, events_mask=0x%x)", raddr, mask1);
				raddr = 0;
				set_events(SPU_EVENT_LR);
			}
		}

#ifdef RPCS3_WEB
		const usz seed = (block_counter >> 2) % 100;
#else
		const usz seed = (utils::get_tsc() >> 8) % 100;
#endif

		usz cache_line_waiter_index = umax;

		auto check_cache_line_waiter = [&]()
		{
			if (cache_line_waiter_index == umax)
			{
				return true;
			}

			if ((g_spu_waiters_by_value[cache_line_waiter_index] & -128) == 0)
			{
				deregister_cache_line_waiter(cache_line_waiter_index);
				cache_line_waiter_index = umax;
				return false;
			}

			return true;
		};

		static atomic_t<u8> s_is_reservation_data_checking_thread = false;
		bool is_reservation_data_checking_thread = false;

		const bool is_LR_wait = raddr && mask1 & SPU_EVENT_LR;

#ifdef RPCS3_WEB
		const spu_web_reservation_waiter web_waiter{is_LR_wait ? raddr : 0u};
#endif

		auto& history = eventstat_wait_time[(raddr % SPU_LS_SIZE) / 128];

		if (is_LR_wait)
		{
			const u32 spu_group_restart = group ? +group->stop_count : 0;

			// Check if waiting session changed
			if (eventstat_raddr != raddr || eventstat_block_counter != block_counter || last_getllar != eventstat_getllar || eventstat_spu_group_restart != spu_group_restart)
			{
				eventstat_raddr = raddr;
				eventstat_block_counter = block_counter;
				eventstat_getllar = last_getllar;
				eventstat_spu_group_restart = spu_group_restart;
				eventstat_spin_count = 0;
#ifndef RPCS3_WEB
				eventstat_evaluate_time = get_system_time();
#endif
				eventstat_busy_waiting_switch = umax;
			}
			else
			{
				u8& val = history.front();
				val = static_cast<u8>(std::min<u32>(val + 1, u8{umax}));
			}

#ifndef RPCS3_WEB
			if (!s_is_reservation_data_checking_thread && utils::get_thread_count() >= 12)// && std::find(raddr_busy_wait_addr.begin(), raddr_busy_wait_addr.end(), raddr) != raddr_busy_wait_addr.end())
			{
				if (s_is_reservation_data_checking_thread.compare_and_swap_test(0, 1))
				{
					eventstat_busy_waiting_switch = 1;
					is_reservation_data_checking_thread = true;
					eventstat_raddr = 1;
					eventstat_spin_count = 0;
				}
			}
#endif

			lv2_obj::notify_all();
		}
		else
		{
			eventstat_busy_waiting_switch = 0;
			eventstat_raddr = 0;
			eventstat_block_counter = 0;
		}

		if (eventstat_busy_waiting_switch == umax)
		{
			bool value = false;

#ifndef RPCS3_WEB
			if (is_LR_wait && g_cfg.core.spu_reservation_busy_waiting_enabled)
			{
				// Make single-threaded groups inclined for busy-waiting
				value = evaluate_spin_optimization({ history.data(), history.size() }, eventstat_evaluate_time, g_cfg.core.spu_reservation_busy_waiting_percentage, group && group->max_num == 1) != 0;
			}
#endif

			eventstat_busy_waiting_switch = value ? 1 : 0;
		}

		for (bool is_first = true; !events.count; events = get_events(mask1 & ~SPU_EVENT_LR, true, true), is_first = false)
		{
			const auto old = +state;

			if (is_stopped(old))
			{
				if (is_reservation_data_checking_thread)
				{
					s_is_reservation_data_checking_thread = 0;

					// Check again other reservations in other threads
					lv2_obj::notify_all();
				}

				deregister_cache_line_waiter(cache_line_waiter_index);
				return -1;
			}

			// Optimized check
			if (is_LR_wait)
			{
				if (cache_line_waiter_index == umax)
				{
					cache_line_waiter_index = register_cache_line_waiter(raddr);
				}

				bool set_lr = false;

				const u64 reservation = vm::reservation_acquire(raddr);
#ifdef RPCS3_WEB
				// Accurate DMA GETs temporarily lock the line without changing
				// its reservation stamp. A read must not raise SPU_EVENT_LR.
				const bool stamp_changed = (reservation & ~vm::rsrv_lock_mask) != rtime;
#else
				const bool stamp_changed = reservation != rtime;
#endif
				if (!vm::check_addr(raddr) || stamp_changed)
				{
					set_lr = true;
				}
				else if (!cmp_rdata(rdata, *resrv_mem))
				{
					if (vm::reservation_acquire(raddr) == rtime)
					{
						// Confirm change in data only, register address for busy waiting
						if (std::find(raddr_busy_wait_addr.begin(), raddr_busy_wait_addr.end(), raddr) == raddr_busy_wait_addr.end())
						{
							std::rotate(raddr_busy_wait_addr.rbegin(), raddr_busy_wait_addr.rbegin() + 1, raddr_busy_wait_addr.rend());
							raddr_busy_wait_addr[0] = raddr;
						}

						vm::reservation_update(raddr);
					}

					// Notify threads manually, memory data has likely changed and broke the reservation for others
					if (vm::reservation_notifier_count(raddr, rtime) && vm::reservation_acquire(raddr) == rtime)
					{
						vm::reservation_notifier_notify(raddr, rtime);
					}

					set_lr = true;
					spu_log.trace("SPU Reservation Wait: Did not encounter notification (raddr=0x%x)", raddr);
				}

				if (set_lr)
				{
					raddr = 0;
					set_events(SPU_EVENT_LR);
					continue;
				}

				if (!is_first && eventstat_busy_waiting_switch != 1)
				{
					u8& val = history.front();
					val = static_cast<u8>(std::min<u32>(val + 1, u8{umax}));
				}
			}

			if (eventstat_busy_waiting_switch == 1)
			{
				// Don't be stubborn, force operating sleep if too much time has passed
				const u64 time_since = get_system_time() - eventstat_evaluate_time;

				if (!is_reservation_data_checking_thread && time_since >= (utils::get_thread_count() >= 9 ? 50'000 : 3000))
				{
					spu_log.trace("SPU RdEventStat wait for 0x%x failed", raddr);
					history.front() = 2;
					eventstat_busy_waiting_switch = 0;
					continue;
				}

#if defined(ARCH_X64)
				if (utils::has_um_wait())
				{
					if (utils::has_waitpkg())
					{
						__tpause(static_cast<u32>(std::min<u64>(eventstat_spin_count, 10) * 500), 0x1);
					}
					else
					{
						struct check_wait_t
						{
							static FORCE_INLINE bool needs_wait(u64 rtime, const atomic_t<u64>& mem_rtime) noexcept
							{
								return rtime == mem_rtime;
							}
						};

						// Provide the first X64 cache line of the reservation to be tracked
						__mwaitx<check_wait_t>(static_cast<u32>(std::min<u64>(eventstat_spin_count, 17) * 500), 0xf0, std::addressof(*resrv_mem), +rtime, vm::reservation_acquire(raddr));
					}
				}
				else
#endif
				{
					busy_wait(300);
				}

				// Check other reservations in other threads
				lv2_obj::notify_all();

				eventstat_spin_count++;
				continue;
			}

			if (raddr && (mask1 & ~SPU_EVENT_TM) == SPU_EVENT_LR)
			{
				if (u32 max_threads = std::min<u32>(g_cfg.core.max_spurs_threads, group ? group->max_num : u32{umax}); group && group->max_run != max_threads)
				{
					constexpr std::string_view spurs_suffix = "CellSpursKernelGroup"sv;

					if (group->name.ends_with(spurs_suffix) && !group->name.substr(0, group->name.size() - spurs_suffix.size()).ends_with("_libsail"))
					{
						// Hack: don't run more SPURS threads than specified.
						if (u32 old = atomic_storage<u32>::exchange(group->max_run, max_threads); old > max_threads)
						{
							spu_log.success("HACK: '%s' (0x%x) limited to %u threads.", group->name, group->id, max_threads);
						}
						else if (u32 running = group->spurs_running; old < max_threads && running >= old && running < max_threads)
						{
							group->spurs_running.notify_all();
						}
					}
				}

				if (true)
				{
					if (u32 work_count = g_spu_work_count)
					{
						const u32 true_free = utils::sub_saturate<u32>(utils::get_thread_count(), 10);

						if (work_count > true_free)
						{
							// SPU thread count estimation
							const u32 thread_count = (group ? g_raw_spu_ctr + group->max_num : g_raw_spu_ctr + 3);

							if (thread_count && seed % thread_count < work_count - true_free)
							{
								// Make the SPU wait longer for other threads to do the work
								thread_ctrl::wait_for(200);
								continue;
							}
						}
					}

					// Check other reservations in other threads
					lv2_obj::notify_all();

					if (raddr - spurs_addr <= 0x80 && !g_cfg.core.spu_accurate_reservations && mask1 == SPU_EVENT_LR)
					{
						// Wait with extended timeout, in this situation we have notifications for nearly all writes making it possible
						// Abort notifications are handled specially for performance reasons
						if (auto [wait_var, flag_val] = vm::reservation_notifier_begin_wait(raddr, rtime); wait_var)
						{
							if (!cmp_rdata(rdata, *resrv_mem))
							{
								raddr = 0;
								set_events(SPU_EVENT_LR);
							}
							else if (check_cache_line_waiter())
							{
								utils::bless<atomic_t<u32>>(&wait_var->raw().wait_flag)->wait(flag_val, atomic_wait_timeout{200'000});
							}

							vm::reservation_notifier_end_wait(*wait_var);
						}

						continue;
					}

					const u32 _raddr = this->raddr;
#if defined(__linux__) || defined(RPCS3_WEB)
					if (auto [wait_var, flag_val] = vm::reservation_notifier_begin_wait(_raddr, rtime); wait_var)
					{
						if (!cmp_rdata(rdata, *resrv_mem))
						{
							raddr = 0;
							set_events(SPU_EVENT_LR);
						}
						else if (check_cache_line_waiter())
						{
#ifdef RPCS3_WEB
							utils::bless<atomic_t<u32>>(&wait_var->raw().wait_flag)->wait(flag_val, atomic_wait_timeout{500'000});
#else
							utils::bless<atomic_t<u32>>(&wait_var->raw().wait_flag)->wait(flag_val, atomic_wait_timeout{50'000});
#endif
						}

						vm::reservation_notifier_end_wait(*wait_var);
					}
#else
					static thread_local bool s_tls_try_notify = false;
					s_tls_try_notify = false;

					const auto wait_cb = mask1 != SPU_EVENT_LR ? nullptr : +[](u64 attempts) -> bool
					{
						const auto _this = static_cast<spu_thread*>(cpu_thread::get_current());
						AUDIT(_this->get_class() == thread_class::spu);

						const auto old = +_this->state;

						if (is_stopped(old))
						{
							return false;
						}

						if (!attempts)
						{
							// Skip checks which have been done already
							return true;
						}

						bool set_lr = false;
						const u32 raddr = _this->raddr;

						if (!raddr)
						{
							return true;
						}

						if (!vm::check_addr(raddr))
						{
							set_lr = true;
						}
						else if (!cmp_rdata(_this->rdata, *_this->resrv_mem))
						{
							auto& wait_addrs = _this->raddr_busy_wait_addr;

							if (vm::reservation_acquire(raddr) == _this->rtime && std::find(wait_addrs.begin(), wait_addrs.end(), raddr) == wait_addrs.end())
							{
								std::rotate(wait_addrs.rbegin(), wait_addrs.rbegin() + 1, wait_addrs.rend());
								wait_addrs[0] = raddr;
							}

							// Notify threads manually, memory data has likely changed and broke the reservation for others
							if (vm::reservation_notifier_count(raddr, _this->rtime) >= 2 && vm::reservation_acquire(raddr) == _this->rtime)
							{
								s_tls_try_notify = true;
							}

							set_lr = true;
						}

						if (set_lr)
						{
							_this->raddr = 0;
							_this->set_events(SPU_EVENT_LR);
							return false;
						}

						// Check other reservations in other threads
						lv2_obj::notify_all();

						return true;
					};

					if (auto [wait_var, flag_val] = vm::reservation_notifier_begin_wait(_raddr, rtime); wait_var)
					{
						if (!cmp_rdata(rdata, *resrv_mem))
						{
							raddr = 0;
							set_events(SPU_EVENT_LR);
						}
						else if (check_cache_line_waiter())
						{
							atomic_wait_engine::set_one_time_use_wait_callback(wait_cb);
							utils::bless<atomic_t<u32>>(&wait_var->raw().wait_flag)->wait(flag_val, atomic_wait_timeout{100'000});
						}

						vm::reservation_notifier_end_wait(*wait_var);
					}

					if (s_tls_try_notify && vm::reservation_notifier_count(_raddr, rtime) && vm::reservation_acquire(_raddr) == rtime)
					{
						vm::reservation_notifier_notify(_raddr, rtime);
					}
#endif
				}

				continue;
			}

			thread_ctrl::wait_on(state, old, 100);
		}

		if (is_reservation_data_checking_thread)
		{
			s_is_reservation_data_checking_thread = 0;

			// Check again other reservations in other threads
			lv2_obj::notify_all();
		}

		deregister_cache_line_waiter(cache_line_waiter_index);

		const auto old = +state;

		if (is_paused(old - cpu_flag::suspend))
		{
			if (!raddr && old_raddr)
			{
				// Restore reservation address temporarily for debugging use
				raddr = old_raddr;
				check_state();
				raddr = 0;
			}
		}
		else if (!is_stopped(old))
		{
			wakeup_delay();
		}

		check_state();
		return events.events & mask1;
	}

	case SPU_RdMachStat:
	{
		// Return SPU Interrupt status in LSB
		return u32{interrupts_enabled} | (u32{get_type() == spu_type::isolated} << 1);
	}
	}

	fmt::throw_exception("Unknown/illegal channel in RDCH (ch=%d [%s])", ch, ch < 128 ? spu_ch_name[ch] : "???");
}

bool spu_thread::set_ch_value(u32 ch, u32 value)
{
	if (g_spu_web_trace_lo <= pc && pc < g_spu_web_trace_hi)
	{
		const bool r = set_ch_value_impl(ch, value);
		spu_log.warning("web-trace[%u] pc=0x%05x wrch(%u, 0x%x) -> %d st=0x%x", index, pc, ch, value, r, +state);
		return r;
	}

#ifdef RPCS3_WEB
	// AOT programs use the channel bridge for dynamically selected MFC commands.
	// Route them to the same DMA implementation without the generic WRCH dispatcher.
	if (ch == MFC_Cmd && !spu_log.trace)
	{
		ch_mfc_cmd.cmd = MFC(value & 0xff);
		return process_mfc_cmd();
	}
#endif

	return set_ch_value_impl(ch, value);
}

bool spu_thread::set_ch_value_impl(u32 ch, u32 value)
{
	if (ch < 128) spu_log.trace("set_ch_value(ch=%s, value=0x%x)", spu_ch_name[ch], value);

	switch (ch)
	{
	case SPU_WrSRR0:
	{
		srr0 = value & 0x3fffc;
		return true;
	}

	case SPU_WrOutIntrMbox:
	{
		// Reset GETLLAR metadata
		last_getllar_addr = umax;

		if (get_type() >= spu_type::raw)
		{
			if (state & cpu_flag::pending)
			{
				do_mfc();
			}

			if (ch_out_intr_mbox.get_count())
			{
				state += cpu_flag::wait;
			}

			if (!ch_out_intr_mbox.push_wait(*this, value))
			{
				return false;
			}

			int_ctrl[2].set(SPU_INT2_STAT_MAILBOX_INT);
			wakeup_delay();
			check_state();
			return true;
		}

		state += cpu_flag::wait;

		lv2_obj::notify_all_t notify;

		const u32 code = value >> 24;
		{
			if (code < 64)
			{
				/* ===== sys_spu_thread_send_event (used by spu_printf) ===== */

				u32 spup = code & 63;
				u32 data = 0;

				if (!ch_out_mbox.try_pop(data))
				{
					fmt::throw_exception("sys_spu_thread_send_event(value=0x%x, spup=%d): Out_MBox is empty", value, spup);
				}

				spu_log.trace("sys_spu_thread_send_event(spup=%d, data0=0x%x, data1=0x%x)", spup, value & 0x00ffffff, data);

				spu_function_logger logger(*this, "sys_spu_thread_send_event");

				shared_ptr<lv2_event_queue> queue;
				{
					std::lock_guard lock(group->mutex);

					if (ch_in_mbox.get_count())
					{
						// TODO: Check this
						spu_log.error("sys_spu_thread_send_event(spup=%d, data0=0x%x, data1=0x%x): In_MBox is not empty (%d)", spup, (value & 0x00ffffff), data, ch_in_mbox.get_count());
						ch_in_mbox.set_values(1, CELL_EBUSY);
						return true;
					}

					// Reserve a place in the inbound mailbox
					ch_in_mbox.set_values(1, CELL_OK);
					queue = this->spup[spup];
				}

				const auto res = !queue ? CELL_ENOTCONN :
					queue->send(SYS_SPU_THREAD_EVENT_USER_KEY, lv2_id, (u64{spup} << 32) | (value & 0x00ffffff), data);

				if (res == CELL_ENOTCONN)
				{
					spu_log.warning("sys_spu_thread_send_event(spup=%d, data0=0x%x, data1=0x%x): error (%s)", spup, (value & 0x00ffffff), data, res);
				}

				if (res == CELL_EAGAIN)
				{
					// Restore mailboxes state
					ch_out_mbox.set_value(data);
					ch_in_mbox.try_pop(data);
					return false;
				}

				atomic_storage<u32>::release(ch_in_mbox.values.raw().value0, res);
				return true;
			}
			else if (code < 128)
			{
				/* ===== sys_spu_thread_throw_event ===== */

				u32 spup = code & 63;
				u32 data = 0;

				if (!ch_out_mbox.try_pop(data))
				{
					fmt::throw_exception("sys_spu_thread_throw_event(value=0x%x, spup=%d): Out_MBox is empty", value, spup);
				}

				spu_log.trace("sys_spu_thread_throw_event(spup=%d, data0=0x%x, data1=0x%x)", spup, value & 0x00ffffff, data);

				spu_function_logger logger(*this, "sys_spu_thread_throw_event");

				shared_ptr<lv2_event_queue> queue;
				{
					std::lock_guard lock{group->mutex};
					queue = this->spup[spup];
				}

				// TODO: check passing spup value
				if (auto res = queue ? queue->send(SYS_SPU_THREAD_EVENT_USER_KEY, lv2_id, (u64{spup} << 32) | (value & 0x00ffffff), data) : CELL_ENOTCONN)
				{
					if (res == CELL_EAGAIN)
					{
						ch_out_mbox.set_value(data);
						return false;
					}

					spu_log.warning("sys_spu_thread_throw_event(spup=%d, data0=0x%x, data1=0x%x) failed (error=%s)", spup, (value & 0x00ffffff), data, res);
				}

				return true;
			}
			else if (code == 128)
			{
				/* ===== sys_event_flag_set_bit ===== */

				u32 flag = value & 0xffffff;
				u32 data = 0;

				if (!ch_out_mbox.try_pop(data))
				{
					fmt::throw_exception("sys_event_flag_set_bit(value=0x%x (flag=%d)): Out_MBox is empty", value, flag);
				}

				spu_log.trace("sys_event_flag_set_bit(id=%d, value=0x%x (flag=%d))", data, value, flag);

				spu_function_logger logger(*this, "sys_event_flag_set_bit");

				{
					std::lock_guard lock(group->mutex);

					if (ch_in_mbox.get_count())
					{
						// TODO: Check this
						spu_log.error("sys_event_flag_set_bit(value=0x%x (flag=%d)): In_MBox is not empty (%d)", value, flag, ch_in_mbox.get_count());
						ch_in_mbox.set_values(1, CELL_EBUSY);
						return true;
					}

					// Reserve a place in the inbound mailbox
					ch_in_mbox.set_values(1, CELL_OK);
				}

				// Use the syscall to set flag
				const auto res = 0u + sys_event_flag_set(*this, data, 1ull << flag);

				if (res == CELL_EAGAIN)
				{
					// Restore mailboxes state
					ch_out_mbox.set_value(data);
					ch_in_mbox.try_pop(data);
					return false;
				}

				atomic_storage<u32>::release(ch_in_mbox.values.raw().value0, res);
				return true;
			}
			else if (code == 192)
			{
				/* ===== sys_event_flag_set_bit_impatient ===== */

				u32 flag = value & 0xffffff;
				u32 data = 0;

				if (!ch_out_mbox.try_pop(data))
				{
					fmt::throw_exception("sys_event_flag_set_bit_impatient(value=0x%x (flag=%d)): Out_MBox is empty", value, flag);
				}

				spu_log.trace("sys_event_flag_set_bit_impatient(id=%d, value=0x%x (flag=%d))", data, value, flag);

				spu_function_logger logger(*this, "sys_event_flag_set_bit_impatient");

				// Use the syscall to set flag
				if (sys_event_flag_set(*this, data, 1ull << flag) + 0u == CELL_EAGAIN)
				{
					ch_out_mbox.set_value(data);
					return false;
				}

				return true;
			}
			else
			{
				fmt::throw_exception("SPU_WrOutIntrMbox: unknown data (value=0x%x, Out_MBox=%s)", value, ch_out_mbox);
			}
		}
	}

	case SPU_WrOutMbox:
	{
		if (state & cpu_flag::pending)
		{
			do_mfc();
		}

		if (ch_out_mbox.get_count())
		{
			state += cpu_flag::wait;
		}

		if (!ch_out_mbox.push_wait(*this, value))
		{
			return false;
		}

		check_state();
		return true;
	}

	case MFC_WrTagMask:
	{
		ch_tag_mask = value;

		if (ch_tag_upd)
		{
			const u32 completed = get_mfc_completed();

			if (completed && ch_tag_upd == MFC_TAG_UPDATE_ANY)
			{
				ch_tag_stat.set_value(completed);
				ch_tag_upd = MFC_TAG_UPDATE_IMMEDIATE;
			}
			else if (completed == value && ch_tag_upd == MFC_TAG_UPDATE_ALL)
			{
				ch_tag_stat.set_value(completed);
				ch_tag_upd = MFC_TAG_UPDATE_IMMEDIATE;
			}
		}

		return true;
	}

	case MFC_WrTagUpdate:
	{
		if (value > MFC_TAG_UPDATE_ALL)
		{
			break;
		}

		const u32 completed = get_mfc_completed();

		if (!value)
		{
			ch_tag_upd = MFC_TAG_UPDATE_IMMEDIATE;
			ch_tag_stat.set_value(completed);
		}
		else if (completed && value == MFC_TAG_UPDATE_ANY)
		{
			ch_tag_upd = MFC_TAG_UPDATE_IMMEDIATE;
			ch_tag_stat.set_value(completed);
		}
		else if (completed == ch_tag_mask && value == MFC_TAG_UPDATE_ALL)
		{
			ch_tag_upd = MFC_TAG_UPDATE_IMMEDIATE;
			ch_tag_stat.set_value(completed);
		}
		else
		{
			ch_tag_upd = value;
		}

		return true;
	}

	case MFC_LSA:
	{
		ch_mfc_cmd.lsa = value;
		return true;
	}

	case MFC_EAH:
	{
		ch_mfc_cmd.eah = value;
		return true;
	}

	case MFC_EAL:
	{
		ch_mfc_cmd.eal = value;
		return true;
	}

	case MFC_Size:
	{
		ch_mfc_cmd.size = static_cast<u16>(std::min<u32>(value, 0xffff));
		return true;
	}

	case MFC_TagID:
	{
		ch_mfc_cmd.tag = value & 0x1f;
		return true;
	}

	case MFC_Cmd:
	{
		ch_mfc_cmd.cmd = MFC(value & 0xff);
		return process_mfc_cmd();
	}

	case MFC_WrListStallAck:
	{
		value &= 0x1f;

		// Reset stall status for specified tag
		const u32 tag_mask = std::rotl<u32>(1, value);

		if (ch_stall_mask & tag_mask)
		{
			ch_stall_mask &= ~tag_mask;

			for (u32 i = 0; i < mfc_size; i++)
			{
				if (mfc_queue[i].tag == (value | 0x80))
				{
					// Unset stall bit
					mfc_queue[i].tag &= 0x7f;
				}
			}

			do_mfc(true);
		}

		return true;
	}

	case SPU_WrDec:
	{
		get_events(SPU_EVENT_TM); // Don't discard possibly occured old event
		ch_dec_start_timestamp = get_timebased_time();
		ch_dec_value = value;
		is_dec_frozen = false;
		return true;
	}

	case SPU_WrEventMask:
	{
		get_events(value | static_cast<u32>(ch_events.load().mask));

		if (ch_events.atomic_op([&](ch_events_t& events)
		{
			events.mask = value;

			if (events.events & events.mask)
			{
				events.count = true;
				return true;
			}

			return !!events.count;
		}))
		{
			// Check interrupts in case count is 1
			if (check_mfc_interrupts(pc + 4))
			{
				spu_runtime::g_escape(this);
			}
		}

		return true;
	}

	case SPU_WrEventAck:
	{
		// "Collect" events before final acknowledgment
		get_events(value | static_cast<u32>(ch_events.load().mask));

		bool freeze_dec = false;

		const bool check_intr = ch_events.atomic_op([&](ch_events_t& events)
		{
			events.events &= ~value;

			freeze_dec = !!((value & SPU_EVENT_TM) & ~events.mask);

			if (events.events & events.mask)
			{
				events.count = true;
				return true;
			}

			return !!events.count;
		});

		if (!is_dec_frozen && freeze_dec)
		{
			// Save current time, this will be the reported value until the decrementer resumes
			ch_dec_value = read_dec().first;
			is_dec_frozen = true;
		}

		if (check_intr)
		{
			// Check interrupts in case count is 1
			if (check_mfc_interrupts(pc + 4))
			{
				spu_runtime::g_escape(this);
			}
		}

		return true;
	}

	case SPU_Set_Bkmk_Tag:
	case SPU_PM_Start_Ev:
	case SPU_PM_Stop_Ev:
	{
		return true;
	}
	}

	fmt::throw_exception("Unknown/illegal channel in WRCH (ch=%d [%s], value=0x%x)", ch, ch < 128 ? spu_ch_name[ch] : "???", value);
}

extern void resume_spu_thread_group_from_waiting(spu_thread& spu, std::array<shared_ptr<named_thread<spu_thread>>, 8>& notify_spus)
{
	const auto group = spu.group;

	std::lock_guard lock(group->mutex);

	if (group->run_state == SPU_THREAD_GROUP_STATUS_WAITING)
	{
		group->run_state = SPU_THREAD_GROUP_STATUS_RUNNING;
	}
	else if (group->run_state == SPU_THREAD_GROUP_STATUS_WAITING_AND_SUSPENDED)
	{
		group->run_state = SPU_THREAD_GROUP_STATUS_SUSPENDED;
		spu.state += cpu_flag::signal;
		ensure(spu.state & cpu_flag::suspend);
		return;
	}

	for (auto& thread : group->threads)
	{
		if (thread)
		{
			if (thread.get() == &spu)
			{
				constexpr auto flags = cpu_flag::suspend + cpu_flag::signal;
				ensure(((thread->state ^= flags) & flags) == cpu_flag::signal);
			}
			else
			{
				thread->state -= cpu_flag::suspend;
			}

			notify_spus[group->threads_map[thread->index]] = thread;
		}
	}
}

bool spu_thread::stop_and_signal(u32 code)
{
	auto set_status_npc = [&]()
	{
		status_npc.atomic_op([&](status_npc_sync_var& state)
		{
			state.status = (state.status & 0xffff) | (code << 16);
			state.status |= SPU_STATUS_STOPPED_BY_STOP;
			state.status &= ~SPU_STATUS_RUNNING;
			state.npc = (pc + 4) | +interrupts_enabled;
		});
	};

	if (get_type() >= spu_type::raw)
	{
		spu_log.warning("stop_and_signal(code=0x%x)", code);

		// Save next PC and current SPU Interrupt Status
		state += cpu_flag::stop + cpu_flag::wait + cpu_flag::ret;
		set_status_npc();

		status_npc.notify_one();

		int_ctrl[2].set(SPU_INT2_STAT_SPU_STOP_AND_SIGNAL_INT);
		check_state();
		return true;
	}

	auto get_queue = [this](u32 spuq) -> const shared_ptr<lv2_event_queue>&
	{
		for (auto& v : this->spuq)
		{
			if (spuq == v.first)
			{
				if (lv2_obj::check(v.second))
				{
					return v.second;
				}
			}
		}

		static const shared_ptr<lv2_event_queue> empty;
		return empty;
	};

	switch (code)
	{
	case 0x001:
	{
		state += cpu_flag::wait;
		std::this_thread::sleep_for(1ms); // hack
		check_state();
		return true;
	}

	case 0x002:
	{
		state += cpu_flag::ret;
		return true;
	}

	case SYS_SPU_THREAD_STOP_RECEIVE_EVENT:
	{
		/* ===== sys_spu_thread_receive_event ===== */

		u32 spuq = 0;

		if (!ch_out_mbox.try_read(spuq))
		{
			fmt::throw_exception("sys_spu_thread_receive_event(): Out_MBox is empty");
		}

		if (u32 count = ch_in_mbox.get_count())
		{
			spu_log.error("sys_spu_thread_receive_event(): In_MBox is not empty (%d)", count);
			return ch_in_mbox.set_values(1, CELL_EBUSY), true;
		}

		struct clear_mbox
		{
			spu_thread& _this;

			~clear_mbox() noexcept
			{
				if (cpu_flag::again - _this.state)
				{
					u32 val = 0;
					_this.ch_out_mbox.try_pop(val);
				}
			}
		} clear{*this};

		spu_log.trace("sys_spu_thread_receive_event(spuq=0x%x)", spuq);

		if (!group->has_scheduler_context /*|| group->type & 0xf00*/)
		{
			spu_log.error("sys_spu_thread_receive_event(): Incompatible group type = 0x%x", group->type);
			return ch_in_mbox.set_values(1, CELL_EINVAL), true;
		}

		lv2_obj::prepare_for_sleep(*this);

		spu_function_logger logger(*this, "sys_spu_thread_receive_event");

		shared_ptr<lv2_event_queue> queue;

		while (true)
		{
			// Check group status (by actually checking thread status), wait if necessary
			while (true)
			{
				const auto old = +state;

				if (is_stopped(old))
				{
					state += cpu_flag::again;
					return false;
				}

				if (!is_paused(old))
				{
					// The group is not suspended (anymore)
					break;
				}

				thread_ctrl::wait_on(state, old);
			}

			reader_lock{group->mutex}, queue = get_queue(spuq);

			if (!queue)
			{
				return ch_in_mbox.set_values(1, CELL_EINVAL), true;
			}

			// Lock queue's mutex first, then group's mutex
			std::scoped_lock lock(queue->mutex, group->mutex);

			if (is_stopped())
			{
				state += cpu_flag::again;
				return false;
			}

			if (Emu.IsStarting())
			{
				// Deregister lv2_obj::g_to_sleep entry (savestates related)
				lv2_obj::sleep(*this);
			}

			if (group->run_state >= SPU_THREAD_GROUP_STATUS_WAITING && group->run_state <= SPU_THREAD_GROUP_STATUS_WAITING_AND_SUSPENDED)
			{
				// Try again
				ensure(state & cpu_flag::suspend);
				continue;
			}

			if (queue != get_queue(spuq))
			{
				// Try again
				continue;
			}

			if (!queue->exists)
			{
				return ch_in_mbox.set_values(1, CELL_EINVAL), true;
			}

			if (queue->events.empty())
			{
				lv2_obj::emplace(queue->sq, this);
				group->run_state = SPU_THREAD_GROUP_STATUS_WAITING;
				group->waiter_spu_index = index;

				for (auto& thread : group->threads)
				{
					if (thread)
					{
						thread->state += cpu_flag::suspend;
					}
				}

				// Wait
				break;
			}
			else
			{
				// Return the event immediately
				const auto event = queue->events.front();
				const auto data1 = static_cast<u32>(std::get<1>(event));
				const auto data2 = static_cast<u32>(std::get<2>(event));
				const auto data3 = static_cast<u32>(std::get<3>(event));
				ch_in_mbox.set_values(4, CELL_OK, data1, data2, data3);
				queue->events.pop_front();
				return true;
			}
		}

		lv2_obj::notify_all();

		while (auto old = +state)
		{
			if (old & cpu_flag::signal && state.test_and_reset(cpu_flag::signal))
			{
				break;
			}

			if (is_stopped(old))
			{
				std::lock_guard qlock(queue->mutex);

				old = state.fetch_sub(cpu_flag::signal);

				if (old & cpu_flag::signal)
				{
					break;
				}

				state += cpu_flag::again;
				return false;
			}

			thread_ctrl::wait_on(state, old);
		}

		wakeup_delay();
		return true;
	}

	case SYS_SPU_THREAD_STOP_TRY_RECEIVE_EVENT:
	{
		/* ===== sys_spu_thread_tryreceive_event ===== */

		u32 spuq = 0;

		if (!ch_out_mbox.try_pop(spuq))
		{
			fmt::throw_exception("sys_spu_thread_tryreceive_event(): Out_MBox is empty");
		}

		if (u32 count = ch_in_mbox.get_count())
		{
			spu_log.error("sys_spu_thread_tryreceive_event(): In_MBox is not empty (%d)", count);
			return ch_in_mbox.set_values(1, CELL_EBUSY), true;
		}

		spu_log.trace("sys_spu_thread_tryreceive_event(spuq=0x%x)", spuq);

		shared_ptr<lv2_event_queue> queue;

		reader_lock{group->mutex}, queue = get_queue(spuq);

		std::unique_lock<shared_mutex> qlock, group_lock;

		while (true)
		{
			if (!queue)
			{
				return ch_in_mbox.set_values(1, CELL_EINVAL), true;
			}

			// Lock queue's mutex first, then group's mutex
			qlock = std::unique_lock{queue->mutex};
			group_lock = std::unique_lock{group->mutex};

			if (const auto& queue0 = get_queue(spuq); queue != queue0)
			{
				// Keep atleast one reference of the pointer so mutex unlock can work
				const auto old_ref = std::exchange(queue, queue0);
				group_lock.unlock();
				qlock.unlock();
			}
			else
			{
				break;
			}
		}

		if (!queue->exists)
		{
			return ch_in_mbox.set_values(1, CELL_EINVAL), true;
		}

		if (queue->events.empty())
		{
			return ch_in_mbox.set_values(1, CELL_EBUSY), true;
		}

		const auto event = queue->events.front();
		const auto data1 = static_cast<u32>(std::get<1>(event));
		const auto data2 = static_cast<u32>(std::get<2>(event));
		const auto data3 = static_cast<u32>(std::get<3>(event));
		ch_in_mbox.set_values(4, CELL_OK, data1, data2, data3);
		queue->events.pop_front();
		return true;
	}

	case SYS_SPU_THREAD_STOP_SWITCH_SYSTEM_MODULE:
	{
		fmt::throw_exception("SYS_SPU_THREAD_STOP_SWITCH_SYSTEM_MODULE (op=0x%x, Out_MBox=%s)", code, _ref<u32>(pc), ch_out_mbox);
		return true;
	}

	case SYS_SPU_THREAD_STOP_YIELD:
	{
		// SPU thread group yield (TODO)
		if (ch_out_mbox.get_count())
		{
			fmt::throw_exception("STOP code 0x100: Out_MBox is not empty");
		}

		atomic_fence_seq_cst();
		return true;
	}

	case SYS_SPU_THREAD_STOP_GROUP_EXIT:
	{
		/* ===== sys_spu_thread_group_exit ===== */

		state += cpu_flag::wait;

		u32 value = 0;

		if (!ch_out_mbox.try_pop(value))
		{
			fmt::throw_exception("sys_spu_thread_group_exit(): Out_MBox is empty");
		}

		spu_log.trace("sys_spu_thread_group_exit(status=0x%x)", value);

		spu_function_logger logger(*this, "sys_spu_thread_group_exit");

		while (true)
		{
			// Check group status (by actually checking thread status), wait if necessary
			while (true)
			{
				const auto old = +state;

				if (is_stopped(old))
				{
					ch_out_mbox.set_value(value);
					state += cpu_flag::again;
					return false;
				}

				if (!is_paused(old))
				{
					// The group is not suspended (anymore)
					break;
				}

				thread_ctrl::wait_on(state, old);
			}

			std::lock_guard lock(group->mutex);

			if (auto _state = +group->run_state;
				_state >= SPU_THREAD_GROUP_STATUS_WAITING && _state <= SPU_THREAD_GROUP_STATUS_WAITING_AND_SUSPENDED)
			{
				// We can't exit while we are waiting on an SPU event
				continue;
			}

			if (std::exchange(group->set_terminate, true))
			{
				// Whoever terminated first decides the error status + cause
				return true;
			}

			for (auto& thread : group->threads)
			{
				if (thread)
				{
					thread->state.fetch_op([](bs_t<cpu_flag>& flags)
					{
						if (flags & cpu_flag::stop)
						{
							// In case the thread raised the ret flag itself at some point do not raise it again
							return false;
						}

						flags += cpu_flag::stop + cpu_flag::ret;
						return true;
					});
				}
			}

			group->exit_status = value;
			group->join_state = SYS_SPU_THREAD_GROUP_JOIN_GROUP_EXIT;
			set_status_npc();
			break;
		}

		u32 prev_resv = 0;
		u64 prev_rtime = 0;

		for (auto& thread : group->threads)
		{
			if (thread)
			{
				// Notify threads, guess which threads need a notification by checking cpu_flag::ret (redundant notification can only occur if thread has called an exit syscall itself as well)
				if (thread.get() != this && thread->state & cpu_flag::ret)
				{
					thread_ctrl::notify(*thread);

					if (u32 resv = atomic_storage<u32>::load(thread->raddr))
					{
						if (prev_resv && (prev_resv != resv || thread->rtime != prev_rtime))
						{
							// Batch reservation notifications if possible
							vm::reservation_notifier_notify(prev_resv, thread->rtime);
						}

						prev_resv = resv;
						prev_rtime = thread->rtime;
					}
				}
			}
		}

		if (prev_resv)
		{
			vm::reservation_notifier_notify(prev_resv, prev_rtime);
		}

		check_state();
		return true;
	}

	case SYS_SPU_THREAD_STOP_THREAD_EXIT:
	{
		/* ===== sys_spu_thread_exit ===== */

		state += cpu_flag::wait;

		u32 value;

		if (!ch_out_mbox.try_pop(value))
		{
			fmt::throw_exception("sys_spu_thread_exit(): Out_MBox is empty");
		}

		spu_function_logger logger(*this, "sys_spu_thread_exit");

		spu_log.trace("sys_spu_thread_exit(status=0x%x)", value);
		last_exit_status.release(value);
		set_status_npc();
		state += cpu_flag::stop + cpu_flag::ret;
		check_state();
		return true;
	}
	}

	fmt::throw_exception("Unknown STOP code: 0x%x (op=0x%x, Out_MBox=%s)", code, _ref<u32>(pc), ch_out_mbox);
}

void spu_thread::halt()
{
	spu_log.trace("halt()");

	if (get_type() >= spu_type::raw)
	{
		state += cpu_flag::stop + cpu_flag::wait;

		status_npc.atomic_op([this](status_npc_sync_var& state)
		{
			state.status |= SPU_STATUS_STOPPED_BY_HALT;
			state.status &= ~SPU_STATUS_RUNNING;
			state.npc = pc | +interrupts_enabled;
		});

		status_npc.notify_one();

		int_ctrl[2].set(SPU_INT2_STAT_SPU_HALT_OR_STEP_INT);

		spu_runtime::g_escape(this);
	}

	spu_log.fatal("Halt");
	spu_runtime::g_escape(this);
}

void spu_thread::fast_call(u32 ls_addr)
{
	// LS:0x0: this is originally the entry point of the interrupt handler, but interrupts are not implemented
	_ref<u32>(0) = 0x00000002; // STOP 2

	auto old_pc = pc;
	auto old_lr = gpr[0]._u32[3];
	auto old_stack = gpr[1]._u32[3]; // only saved and restored (may be wrong)

	pc = ls_addr;
	gpr[0]._u32[3] = 0x0;

	cpu_task();

	state -= cpu_flag::ret;

	pc = old_pc;
	gpr[0]._u32[3] = old_lr;
	gpr[1]._u32[3] = old_stack;
}

spu_exec_object spu_thread::capture_memory_as_elf(std::span<spu_memory_segment_dump_data> segs, u32 pc_hint)
{
	spu_exec_object spu_exec;
	spu_exec.set_error(elf_error::ok);

	std::vector<u8> all_data(SPU_LS_SIZE);

	for (auto& seg : segs)
	{
		std::vector<uchar> data(seg.segment_size);

		if (auto [vm_addr, ok] = vm::try_get_addr(seg.src_addr); ok)
		{
			if (!vm::try_access(vm_addr, data.data(), seg.segment_size, false))
			{
				spu_log.error("capture_memory_as_elf(): Failed to read {0x%x..0x%x}, aborting capture.", +vm_addr, vm_addr + seg.segment_size - 1);
				spu_exec.set_error(elf_error::stream_data);
				return spu_exec;
			}
		}
		else
		{
			std::memcpy(data.data(), seg.src_addr, data.size());
		}

		std::memcpy(all_data.data() + seg.ls_addr, data.data(), data.size());

		auto& prog = spu_exec.progs.emplace_back(SYS_SPU_SEGMENT_TYPE_COPY, seg.flags & 0x7, seg.ls_addr, seg.segment_size, 8, std::move(data));

		prog.p_paddr = prog.p_vaddr;

		spu_log.success("Segment: p_type=0x%x, p_vaddr=0x%x, p_filesz=0x%x, p_memsz=0x%x", prog.p_type, prog.p_vaddr, prog.p_filesz, prog.p_memsz);
	}


	u32 pc0 = pc_hint;

	if (pc_hint != umax)
	{
		for (pc0 = pc_hint; pc0; pc0 -= 4)
		{
			const u32 op = read_from_ptr<be_t<u32>>(all_data, pc0 - 4);

			// Try to find function entry (if they are placed sequentially search for BI $LR of previous function)
			if (!op || op == 0x35000000u || g_spu_itype.decode(op) == spu_itype::UNK)
			{
				if (is_exec_code(pc0, { all_data.data(), SPU_LS_SIZE }))
					break;
			}
		}
	}
	else
	{
		for (pc0 = 0; pc0 < SPU_LS_SIZE; pc0 += 4)
		{
			// Try to find a function entry (very basic)
			if (is_exec_code(pc0, { all_data.data(), SPU_LS_SIZE }))
				break;
		}
	}

	spu_exec.header.e_entry = pc0;

	return spu_exec;
}

bool spu_thread::capture_state()
{
	ensure(state & cpu_flag::wait);

	// Save data as an executable segment, even the SPU stack
	// In the past, an optimization was made here to save only non-zero chunks of data
	// But Ghidra didn't like accessing memory out of chunks (pretty common)
	// So it has been reverted
	spu_memory_segment_dump_data single_seg{.ls_addr = 0, .src_addr = ls, .segment_size = SPU_LS_SIZE};
	spu_exec_object spu_exec = capture_memory_as_elf({&single_seg, 1}, pc);

	std::string name;

	if (get_type() == spu_type::threaded)
	{
		name = *spu_tname.load();

		if (name.empty())
		{
			// TODO: Maybe add thread group name here
			fmt::append(name, "SPU.0x%07x", lv2_id);
		}
	}
	else
	{
		fmt::append(name, "RawSPU.%u", lv2_id);
	}

	name = vfs::escape(name, true);
	std::replace(name.begin(), name.end(), ' ', '_');

	auto get_filename = [&]() -> std::string
	{
		return fs::get_cache_dir() + "spu_progs/" + Emu.GetTitleID() + "_" + vfs::escape(name, true) + '_' + date_time::current_time_narrow() + "_capture.elf";
	};

	auto elf_path = get_filename();

	if (fs::exists(elf_path))
	{
		// Wait 1 second so current_time_narrow() will return a different string
		std::this_thread::sleep_for(1s);

		if (elf_path = get_filename(); fs::exists(elf_path))
		{
			spu_log.error("Failed to create '%s' (error=%s)", elf_path, fs::g_tls_error);
			return false;
		}
	}

	fs::file temp(elf_path, fs::rewrite);

	if (!temp)
	{
		spu_log.error("Failed to create file '%s' (error=%s)", elf_path, fs::g_tls_error);
		return false;
	}

	auto data = spu_exec.save();

	if (temp.write(data.data(), data.size()) != data.size())
	{
		spu_log.error("Failed to write file '%s' (error=%s)", elf_path, fs::g_tls_error);
		return false;
	}

	spu_log.success("SPU Local Storage image saved to '%s'", elf_path);

	if (g_cfg.core.spu_decoder == spu_decoder_type::asmjit || g_cfg.core.spu_decoder == spu_decoder_type::llvm)
	{
		return true;
	}

	auto& rewind = rewind_captures[current_rewind_capture_idx++ % rewind_captures.size()];

	if (rewind)
	{
		spu_log.error("Due to resource limits the 16th SPU rewind capture is being overwritten with a new one. (free the most recent by loading it)");
		rewind.reset();
	}

	rewind = std::make_shared<utils::serial>();
	(*rewind)(std::span(spu_exec.progs[0].bin.data(), spu_exec.progs[0].bin.size())); // span serialization doesn't remember size which is what we need
	serialize_common(*rewind);

	// TODO: Save and restore decrementer state properly

	spu_log.success("SPU rewind image has been saved in memory. (%d free slots left)", std::count_if(rewind_captures.begin(), rewind_captures.end(), FN(!x.operator bool())));
	return true;
}

bool spu_thread::try_load_debug_capture()
{
	if (cpu_flag::wait - state)
	{
		return false;
	}

	auto rewind = std::move(rewind_captures[(current_rewind_capture_idx - 1) % rewind_captures.size()]);

	if (!rewind)
	{
		return false;
	}

	rewind->set_reading_state();
	(*rewind)(std::span(ls, SPU_LS_SIZE)); // span serialization doesn't remember size which is what we need
	serialize_common(*rewind);
	current_rewind_capture_idx--;

	spu_log.success("Last SPU rewind image has been loaded.");
	return true;
}

void spu_thread::wakeup_delay(u32 div) const
{
	if (g_cfg.core.spu_wakeup_delay_mask & (1u << index))
		thread_ctrl::wait_for_accurate(utils::aligned_div(+g_cfg.core.spu_wakeup_delay, div));
}

spu_function_logger::spu_function_logger(spu_thread& spu, const char* func) noexcept
	: spu(spu)
{
	spu.current_func = func;
	spu.start_time = get_system_time();
}

spu_thread::thread_name_t::operator std::string() const
{
	std::string full_name = fmt::format("%s[0x%07x]", [](spu_type type) -> std::string_view
	{
		switch (type)
		{
		case spu_type::threaded: return "SPU"sv;
		case spu_type::raw: return "RawSPU"sv;
		case spu_type::isolated: return "Iso"sv;
		default: fmt::throw_exception("Unreachable");
		}
	}(_this->get_type()), _this->lv2_id);

	if (const std::string name = *_this->spu_tname.load(); !name.empty())
	{
		fmt::append(full_name, " %s", name);
	}

	return full_name;
}

spu_thread::spu_prio_t spu_thread::priority_t::load() const
{
	if (_this->get_type() != spu_type::threaded || !_this->group->has_scheduler_context)
	{
		spu_thread::spu_prio_t prio{};
		prio.prio = s32{smax};
		return prio;
	}

	return _this->group->prio;
}

s64 spu_channel::pop_wait(cpu_thread& spu, bool pop)
{
	u64 old = data.fetch_op([&](u64& data)
	{
		if (data & bit_count) [[likely]]
		{
			if (pop)
			{
				data = 0;
				return true;
			}

			return false;
		}

		data = (pop ? bit_occupy : 0) | bit_wait;

		if (pop)
		{
			jostling_value.release(bit_occupy);
		}

		return true;
	}).first;

	if (old & bit_count)
	{
		return static_cast<u32>(old);
	}

	for (int i = 0; i < 10; i++)
	{
		busy_wait();

		if (!(data & bit_wait))
		{
			return static_cast<u32>(pop ? jostling_value.exchange(0) : +data);
		}
	}

	lv2_obj::notify_all();

	old = (pop ? bit_occupy : 0) | bit_wait;

	while (true)
	{
		const usz is_le = std::endian::native == std::endian::little ? 1 : 0;
		thread_ctrl::wait_on(utils::bless<atomic_t<u32>>(&data)[is_le], read_from_ptr_unsafe<u32>(reinterpret_cast<char*>(&old), is_le * 4));

		old = data;

		if (!(old & bit_wait))
		{
			return static_cast<u32>(pop ? jostling_value.exchange(0) : +data);
		}

		if (spu.is_stopped())
		{
			// Abort waiting and test if a value has been received
			if (pop)
			{
				if (u64 v = jostling_value.exchange(0); !(v & bit_occupy))
				{
					while (data & bit_wait)
					{
						// Wait until notifying thread finishes operation
						busy_wait(500);
					}

					return static_cast<u32>(v);
				}

				ensure(data.fetch_and(~(bit_wait | bit_occupy)) & bit_wait);
			}
			else
			{
				data.bit_test_reset(off_wait);
			}

			return -1;
		}
	}
}

// Waiting for channel push state availability, actually pushing if specified
bool spu_channel::push_wait(cpu_thread& spu, u32 value, bool push)
{
	u64 state{};
	data.fetch_op([&](u64& data)
	{
		if (data & bit_count) [[unlikely]]
		{
			jostling_value.release(push ? value : static_cast<u32>(data));
			data |= (push ? bit_occupy : 0) | bit_wait;
		}
		else if (push)
		{
			data = bit_count | value;
		}
		else
		{
			state = data;
			return false;
		}

		state = data;
		return true;
	});

	for (int i = 0; i < 10; i++)
	{
		if (!(state & bit_wait))
		{
			return true;
		}

		busy_wait();
		state = data;
	}

	while (true)
	{
		if (!(state & bit_wait))
		{
			return true;
		}

		if (spu.is_stopped())
		{
			return !data.bit_test_reset(off_wait);
		}

		const usz is_le = std::endian::native == std::endian::little ? 1 : 0;
		thread_ctrl::wait_on(utils::bless<atomic_t<u32>>(&data)[is_le], u32(state >> 32));
		state = data;
	}
}

std::pair<u32, u32> spu_channel_4_t::pop_wait(cpu_thread& spu, bool pop_value)
{
	auto old = values.fetch_op([&](sync_var_t& data)
	{
		if (data.count != 0)
		{
			if (!pop_value)
			{
				return;
			}

			data.waiting = 0;
			data.count--;

			data.value0 = data.value1;
			data.value1 = data.value2;
			data.value2 = this->value3;
		}
		else
		{
			data.waiting = (pop_value ? bit_occupy : 0) | bit_wait;
			jostling_value.release(pop_value ? jostling_flag : 0);
		}
	});

	if (old.count)
	{
		return {old.count, old.value0};
	}

	old.waiting = (pop_value ? bit_occupy : 0) | bit_wait;

	for (int i = 0; i < 10; i++)
	{
		busy_wait();

		if (!atomic_storage<u8>::load(values.raw().waiting))
		{
			return {1, static_cast<u32>(pop_value ? jostling_value.exchange(0) : 0)};
		}
	}

	while (true)
	{
		thread_ctrl::wait_on(utils::bless<atomic_t<u32>>(&values)[0], u32(u64(std::bit_cast<u128>(old))));
		old = values;

		if (~old.waiting & bit_wait)
		{
			// Count of 1 because a value has been inserted and popped in the same step.
			return {1, static_cast<u32>(pop_value ? jostling_value.exchange(0) : 0)};
		}

		if (spu.is_stopped())
		{
			if (pop_value)
			{
				// Abort waiting and test if a value has been received
				if (u64 v = jostling_value.exchange(0); !(v & jostling_flag))
				{
					return {1, static_cast<u32>(v)};
				}
			}

			if (~atomic_storage<u8>::exchange(values.raw().waiting, 0) & bit_wait)
			{
				// Count of 1 because a value has been inserted and popped in the same step.
				return {1, static_cast<u32>(pop_value ? jostling_value.exchange(0) : 0)};
			}

			return {};
		}
	}
}

spu_channel_op_state spu_channel_4_t::push(u32 value, bool postpone_notify)
{
	while (true)
	{
		value3.release(value);
		const auto [old, pushed_to_data] = values.fetch_op([&](sync_var_t& data)
		{
			if (data.waiting & bit_occupy)
			{
				return false;
			}

			switch (data.count++)
			{
			case 0: data.value0 = value; break;
			case 1: data.value1 = value; break;
			case 2: data.value2 = value; break;
			default:
			{
				data.count = 4;
				data.value3_inval++; // Ensure the SPU reads the most recent value3 write in try_pop by re-loading
				break;
			}
			}

			return true;
		});

		if (!pushed_to_data)
		{
			// Insert the pending value in special storage for waiting SPUs, leave no time in which the channel has data
			if (!jostling_value.compare_and_swap_test(jostling_flag, value))
			{
				// Other thread has inserted a value through jostling_value, retry
				continue;
			}
		}

		if (old.waiting & bit_wait)
		{
			// Turn off waiting bit manually (must succeed because waiting bit can only be resetted by the thread pushing to jostling_value)
			if (~atomic_storage<u8>::exchange(values.raw().waiting, 0) & bit_wait)
			{
				// Could be fatal or at emulation stopping, to be checked by the caller
				return { old.count, old.count, false, false };
			}

			if (!postpone_notify)
			{
				utils::bless<atomic_t<u32>>(&values)[0].notify_one();
			}
		}

		return { old.count, std::min<u8>(static_cast<u8>(old.count + 1), 4), !!(old.waiting & bit_wait), true };
	}
}

template <>
void fmt_class_string<spu_channel>::format(std::string& out, u64 arg)
{
	const auto& ch = get_object(arg);

	u32 data = 0;

	if (ch.try_read(data))
	{
		fmt::append(out, "0x%08x", data);
	}
	else
	{
		out += "empty";
	}
}

template <>
void fmt_class_string<spu_channel_4_t>::format(std::string& out, u64 arg)
{
	const auto& ch = get_object(arg);

	u32 vals[4]{};
	const uint count = ch.try_read(vals);

	if (count == 0u)
	{
		out += "empty\n\n";
		return;
	}

	fmt::append(out, "data:");

	if (count > 1u)
	{
		out += '\n';
	}
	else
	{
		out += ' ';
	}

	out += "{ ";

	for (u32 i = 0; i < count;)
	{
		fmt::append(out, "0x%x", vals[i]);

		if (++i != count)
		{
			out += ", ";
		}
	}

	out += " }\n";

	if (count <= 1u)
	{
		// Keep the amount of lines consistent
		out += '\n';
	}
}

DECLARE(spu_thread::g_raw_spu_ctr){};
DECLARE(spu_thread::g_raw_spu_id){};
DECLARE(spu_thread::g_spu_work_count){};
DECLARE(spu_thread::g_spu_waiters_by_value){};
