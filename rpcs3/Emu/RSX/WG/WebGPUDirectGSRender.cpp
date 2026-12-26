#include "stdafx.h"
#include "Utilities/FrameTiming.h"
#include "WebGPUDirectGSRender.h"
#include "WebGPUHost.h"
#include "WebGPUDrawCommon.h"
#include "Emu/RSX/Common/BufferUtils.h"
#include "Emu/RSX/Common/TextureUtils.h"
#include "Emu/RSX/Program/ProgramStateCache.h"
#include "Emu/RSX/rsx_methods.h"
#include "Emu/RSX/rsx_utils.h"
#include "Emu/Memory/vm.h"
#include "Emu/system_config.h"

#include <emscripten.h>
#ifdef RPCS3_WEB_JSPI
#include <wasm_simd128.h>
#endif

#include <bit>
#include <cstring>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wold-style-cast"
#define XXH_INLINE_ALL
#include <common/xxhash.h>
#pragma clang diagnostic pop

extern volatile u32 g_rpcs3_web_spawn_pending[3];

// The high-resolution clock has a different origin in each worker.
EM_JS(double, rpcs3_web_frame_clock_us, (), {
	return (performance.timeOrigin + performance.now()) * 1000;
});

static std::mutex g_web_state_probe_mutex;
static std::string g_web_state_probe_result;

extern "C" EMSCRIPTEN_KEEPALIVE bool rpcs3_web_state_probe_configure(u32 frame, const u32* addresses, u32 count)
{
	if (!frame || !count || count > 64 || std::any_of(addresses, addresses + count, [](u32 address) { return address % sizeof(u32); }))
		return false;
	{
		const std::lock_guard lock(g_web_state_probe_mutex);
		g_web_state_probe_result.clear();
	}
	utils::frame_timing::set_probe(frame, [frame, words = std::vector<u32>(addresses, addresses + count)]
	{
		std::string result = fmt::format(R"({"emuFlipId":%u,"debugWords":{)", frame);
		bool first = true;
		for (const u32 address : words)
		{
			be_t<u32> value{};
			fmt::append(result, R"(%s"0x%x":)", first ? "" : ",", address);
			if (vm::try_access(address, &value, sizeof(value), false))
				fmt::append(result, "%u", +value);
			else
				result += "null";
			first = false;
		}
		result += "}}";
		const std::lock_guard lock(g_web_state_probe_mutex);
		g_web_state_probe_result = std::move(result);
	});
	return true;
}

extern "C" EMSCRIPTEN_KEEPALIVE const char* rpcs3_web_state_probe_report()
{
	static thread_local std::string result;
	const std::lock_guard lock(g_web_state_probe_mutex);
	result = g_web_state_probe_result;
	return result.empty() ? "null" : result.c_str();
}

extern "C" EMSCRIPTEN_KEEPALIVE void rpcs3_web_frame_timing_set_waits_only(int enabled)
{
	utils::frame_timing::waits_only.store(enabled != 0, std::memory_order_relaxed);
}

extern "C" EMSCRIPTEN_KEEPALIVE void rpcs3_web_frame_timing_set_readback_probe(int enabled)
{
	utils::frame_timing::readback_probe.store(enabled != 0, std::memory_order_relaxed);
}

namespace
{
	constexpr u32 vertex_layout_bytes = 144;
	constexpr u32 vertex_constants_bytes = 468 * 16;
	constexpr u32 vertex_env_layout_bytes = 96 + vertex_layout_bytes;
	constexpr u32 vertex_state_bytes = 96 + vertex_constants_bytes + vertex_layout_bytes;
	constexpr u32 fragment_constant_slots = 256;
	constexpr u32 fragment_state_bytes = 32 + fragment_constant_slots * 16;
	constexpr u32 uniform_alignment = 256;
	constexpr u32 empty_vertex_stream_bytes = 16;

	bool vertex_stream_bytes_equal(const void* previous, const void* guest, usz bytes)
	{
#ifdef RPCS3_WEB_JSPI
		auto* lhs = static_cast<const u8*>(previous);
		auto* rhs = static_cast<const u8*>(guest);
		while (bytes >= 64)
		{
			const auto first = wasm_v128_xor(wasm_v128_load(lhs), wasm_v128_load(rhs));
			const auto second = wasm_v128_xor(wasm_v128_load(lhs + 16), wasm_v128_load(rhs + 16));
			const auto third = wasm_v128_xor(wasm_v128_load(lhs + 32), wasm_v128_load(rhs + 32));
			const auto fourth = wasm_v128_xor(wasm_v128_load(lhs + 48), wasm_v128_load(rhs + 48));
			if (wasm_v128_any_true(wasm_v128_or(wasm_v128_or(first, second), wasm_v128_or(third, fourth))))
				return false;
			lhs += 64;
			rhs += 64;
			bytes -= 64;
		}
		return !bytes || std::memcmp(lhs, rhs, bytes) == 0;
#else
		return std::memcmp(previous, guest, bytes) == 0;
#endif
	}
	constexpr u32 vertex_constants_stride = utils::align(vertex_constants_bytes, uniform_alignment);
	constexpr u32 vertex_env_layout_stride = utils::align(vertex_env_layout_bytes, uniform_alignment);
	constexpr u32 vertex_state_stride = utils::align(vertex_state_bytes, uniform_alignment);
	constexpr u32 fragment_state_stride = utils::align(fragment_state_bytes, uniform_alignment);

	WGPUStringView sv(const char* text)
	{
		return WGPUStringView{ text, WGPU_STRLEN };
	}

	WGPUStringView sv(const std::string& text)
	{
		return WGPUStringView{ text.data(), text.size() };
	}

	const char* clear_wgsl = R"(
struct RSXClear { color: vec4f, depth: f32 };
@group(0) @binding(0) var<uniform> rsxClear: RSXClear;
struct ClearOut { @builtin(position) position: vec4f };
@vertex fn vertex_main(@builtin(vertex_index) index: u32) -> ClearOut {
  var out: ClearOut;
  let x = f32(i32(index & 1u) * 4 - 1);
  let y = f32(i32(index >> 1u) * 4 - 1);
  out.position = vec4f(x, y, 0.0, 1.0);
  return out;
}
)";

	const char* blit_wgsl = R"(
struct BlitRect { source: vec4f, gamma: f32 };
@group(0) @binding(0) var blitTexture: texture_2d<f32>;
@group(0) @binding(1) var blitSampler: sampler;
@group(0) @binding(2) var<uniform> blitRect: BlitRect;
struct BlitOut { @builtin(position) position: vec4f, @location(0) uv: vec2f };
@vertex fn vertex_main(@builtin(vertex_index) index: u32) -> BlitOut {
  var out: BlitOut;
  let x = f32(i32(index & 1u) * 4 - 1);
  let y = f32(i32(index >> 1u) * 4 - 1);
  out.position = vec4f(x, y, 0.0, 1.0);
  out.uv = vec2f((x + 1.0) * 0.5, (1.0 - y) * 0.5);
  return out;
}
@fragment fn fragment_main(input: BlitOut) -> @location(0) vec4f {
  let color = textureSample(blitTexture, blitSampler, mix(blitRect.source.xy, blitRect.source.zw, input.uv));
  if (blitRect.gamma == 1.0) { return color; }
  return vec4f(pow(color.rgb, vec3f(blitRect.gamma)), color.a);
}
)";

	const char* depth_blit_wgsl = R"(
struct BlitRect { source: vec4f };
@group(0) @binding(0) var blitDepth: texture_depth_2d;
@group(0) @binding(2) var<uniform> blitRect: BlitRect;
struct BlitOut { @builtin(position) position: vec4f, @location(0) uv: vec2f };
@vertex fn vertex_main(@builtin(vertex_index) index: u32) -> BlitOut {
  var out: BlitOut;
  let x = f32(i32(index & 1u) * 4 - 1);
  let y = f32(i32(index >> 1u) * 4 - 1);
  out.position = vec4f(x, y, 0.0, 1.0);
  out.uv = vec2f((x + 1.0) * 0.5, (1.0 - y) * 0.5);
  return out;
}
@fragment fn fragment_main(input: BlitOut) -> @builtin(frag_depth) f32 {
  let texel = vec2i(floor(mix(blitRect.source.xy, blitRect.source.zw, input.uv)));
  return textureLoad(blitDepth, texel, 0);
}
)";

	// Host image formats of rsx::webgpu::host_surface_format (R5G6B5 and A1R5G5B5 render as
	// BGRA8, the way the Vulkan backend falls back without the packed formats)
	WGPUTextureFormat surface_texture_format(u32 host_format)
	{
		switch (host_format)
		{
		case rsx::webgpu::host_format_bgra8: return WGPUTextureFormat_BGRA8Unorm;
		case rsx::webgpu::host_format_rgba8: return WGPUTextureFormat_RGBA8Unorm;
		case rsx::webgpu::host_format_r8: return WGPUTextureFormat_R8Unorm;
		case rsx::webgpu::host_format_rg8: return WGPUTextureFormat_RG8Unorm;
		case rsx::webgpu::host_format_rgba16f: return WGPUTextureFormat_RGBA16Float;
		case rsx::webgpu::host_format_rgba32f: return WGPUTextureFormat_RGBA32Float;
		case rsx::webgpu::host_format_r32f: return WGPUTextureFormat_R32Float;
		case rsx::webgpu::host_format_b5g6r5:
		case rsx::webgpu::host_format_a1r5g5b5: return WGPUTextureFormat_BGRA8Unorm;
		case rsx::webgpu::host_format_d16: return WGPUTextureFormat_Depth16Unorm;
		case rsx::webgpu::host_format_d24s8: return WGPUTextureFormat_Depth24Plus;
		default: return WGPUTextureFormat_Undefined;
		}
	}

	u32 color_texture_bytes_per_pixel(WGPUTextureFormat format)
	{
		switch (format)
		{
		case WGPUTextureFormat_R8Unorm: return 1;
		case WGPUTextureFormat_RG8Unorm: return 2;
		case WGPUTextureFormat_BGRA8Unorm:
		case WGPUTextureFormat_RGBA8Unorm:
		case WGPUTextureFormat_R32Float: return 4;
		case WGPUTextureFormat_RGBA16Float: return 8;
		case WGPUTextureFormat_RGBA32Float: return 16;
		default: return 0;
		}
	}

	const char* format_name(WGPUTextureFormat format)
	{
		switch (format)
		{
		case WGPUTextureFormat_BGRA8Unorm: return "bgra8unorm";
		case WGPUTextureFormat_RGBA8Unorm: return "rgba8unorm";
		case WGPUTextureFormat_R8Unorm: return "r8unorm";
		case WGPUTextureFormat_RG8Unorm: return "rg8unorm";
		case WGPUTextureFormat_RGBA16Float: return "rgba16float";
		case WGPUTextureFormat_RGBA32Float: return "rgba32float";
		case WGPUTextureFormat_R32Float: return "r32float";
		case WGPUTextureFormat_RG16Float: return "rg16float";
		case WGPUTextureFormat_R16Unorm: return "r16unorm";
		case WGPUTextureFormat_RG16Unorm: return "rg16unorm";
		case WGPUTextureFormat_BC1RGBAUnorm: return "bc1-rgba-unorm";
		case WGPUTextureFormat_BC2RGBAUnorm: return "bc2-rgba-unorm";
		case WGPUTextureFormat_BC3RGBAUnorm: return "bc3-rgba-unorm";
		case WGPUTextureFormat_Depth16Unorm: return "depth16unorm";
		case WGPUTextureFormat_Depth24Plus: return "depth24plus";
		default: return "?";
		}
	}

	// vk::get_compatible_sampler_format for the texture formats the translator handles
	WGPUTextureFormat texture_format(u32 gcm_format)
	{
		switch (gcm_format)
		{
		case CELL_GCM_TEXTURE_B8: return WGPUTextureFormat_R8Unorm;
		case CELL_GCM_TEXTURE_A8R8G8B8:
		case CELL_GCM_TEXTURE_D8R8G8B8: return WGPUTextureFormat_BGRA8Unorm;
		case CELL_GCM_TEXTURE_COMPRESSED_DXT1: return WGPUTextureFormat_BC1RGBAUnorm;
		case CELL_GCM_TEXTURE_COMPRESSED_DXT23: return WGPUTextureFormat_BC2RGBAUnorm;
		case CELL_GCM_TEXTURE_COMPRESSED_DXT45: return WGPUTextureFormat_BC3RGBAUnorm;
		case CELL_GCM_TEXTURE_G8B8: return WGPUTextureFormat_RG8Unorm;
		case CELL_GCM_TEXTURE_W16_Z16_Y16_X16_FLOAT: return WGPUTextureFormat_RGBA16Float;
		case CELL_GCM_TEXTURE_W32_Z32_Y32_X32_FLOAT: return WGPUTextureFormat_RGBA32Float;
		case CELL_GCM_TEXTURE_X32_FLOAT: return WGPUTextureFormat_R32Float;
		case CELL_GCM_TEXTURE_Y16_X16_FLOAT: return WGPUTextureFormat_RG16Float;
		case CELL_GCM_TEXTURE_X16: return WGPUTextureFormat_R16Unorm;
		case CELL_GCM_TEXTURE_Y16_X16: return WGPUTextureFormat_RG16Unorm;
		default: return WGPUTextureFormat_Undefined;
		}
	}

	// vk::get_component_mapping in RSX ARGB order: tokens r g b a 0 1 over the host texel
	std::array<char, 4> texture_native_map(u32 gcm_format)
	{
		switch (gcm_format)
		{
		case CELL_GCM_TEXTURE_B8: return { '1', 'r', 'r', 'r' };
		case CELL_GCM_TEXTURE_G8B8:
		case CELL_GCM_TEXTURE_Y16_X16: return { 'g', 'r', 'g', 'r' };
		case CELL_GCM_TEXTURE_X16: return { 'r', '1', 'r', '1' };
		case CELL_GCM_TEXTURE_X32_FLOAT: return { 'r', 'r', 'r', 'r' };
		case CELL_GCM_TEXTURE_Y16_X16_FLOAT: return { 'r', 'g', 'r', 'g' };
		case CELL_GCM_TEXTURE_D8R8G8B8: return { '1', 'r', 'g', 'b' };
		default: return { 'a', 'r', 'g', 'b' };
		}
	}

	// VKGSRender::get_compatible_surface_format component maps, RSX ARGB order
	std::array<char, 4> surface_native_map(u32 rsx_format)
	{
		switch (rsx_format)
		{
		case 4: case 14: return { '0', 'r', 'g', 'b' };
		case 5: case 15: return { '1', 'r', 'g', 'b' };
		case 9: return { '1', 'r', 'r', 'r' };
		case 10: return { 'g', 'r', 'g', 'r' };
		case 13: return { 'r', 'r', 'r', 'r' };
		default: return { 'a', 'r', 'g', 'b' };
		}
	}

	// vk::apply_swizzle_remap(native map, guest remap) as an RGBA swizzle string
	std::array<char, 4> compose_swizzle(const std::array<char, 4>& native, u32 remap)
	{
		const u32 sources = remap & 0xffff;
		const u32 control = remap >> 8;
		std::array<char, 4> argb{};
		for (u32 channel = 0; channel < 4; channel++)
		{
			const u32 mode = (control >> (channel * 2)) & 3;
			if (mode == 0) argb[channel] = '0';
			else if (mode == 1) argb[channel] = '1';
			else argb[channel] = native[(sources >> (channel * 2)) & 3];
		}
		return std::array<char, 4>{ argb[1], argb[2], argb[3], argb[0] };
	}

	WGPUCompareFunction compare_function(u32 rsx_func)
	{
		switch (rsx_func)
		{
		case 0x200: return WGPUCompareFunction_Never;
		case 0x201: return WGPUCompareFunction_Less;
		case 0x202: return WGPUCompareFunction_Equal;
		case 0x203: return WGPUCompareFunction_LessEqual;
		case 0x204: return WGPUCompareFunction_Greater;
		case 0x205: return WGPUCompareFunction_NotEqual;
		case 0x206: return WGPUCompareFunction_GreaterEqual;
		case 0x207: return WGPUCompareFunction_Always;
		default: return WGPUCompareFunction_Undefined;
		}
	}

	WGPUBlendFactor blend_factor(u32 value)
	{
		switch (value)
		{
		case 0: return WGPUBlendFactor_Zero;
		case 1: return WGPUBlendFactor_One;
		case 0x300: return WGPUBlendFactor_Src;
		case 0x301: return WGPUBlendFactor_OneMinusSrc;
		case 0x302: return WGPUBlendFactor_SrcAlpha;
		case 0x303: return WGPUBlendFactor_OneMinusSrcAlpha;
		case 0x304: return WGPUBlendFactor_DstAlpha;
		case 0x305: return WGPUBlendFactor_OneMinusDstAlpha;
		case 0x306: return WGPUBlendFactor_Dst;
		case 0x307: return WGPUBlendFactor_OneMinusDst;
		case 0x308: return WGPUBlendFactor_SrcAlphaSaturated;
		case 0x8001: case 0x8003: return WGPUBlendFactor_Constant;
		case 0x8002: case 0x8004: return WGPUBlendFactor_OneMinusConstant;
		default: return WGPUBlendFactor_Undefined;
		}
	}

	WGPUBlendOperation blend_operation(u32 value)
	{
		switch (value)
		{
		case 0x8006: case 0xf006: return WGPUBlendOperation_Add;
		case 0x8007: return WGPUBlendOperation_Min;
		case 0x8008: return WGPUBlendOperation_Max;
		case 0x800a: return WGPUBlendOperation_Subtract;
		case 0x800b: case 0xf005: return WGPUBlendOperation_ReverseSubtract;
		default: return WGPUBlendOperation_Undefined;
		}
	}

	WGPUPrimitiveTopology primitive_topology(rsx::primitive_type primitive, bool expanded)
	{
		switch (primitive)
		{
		case rsx::primitive_type::points: return WGPUPrimitiveTopology_PointList;
		case rsx::primitive_type::lines: return WGPUPrimitiveTopology_LineList;
		case rsx::primitive_type::line_loop: return expanded ? WGPUPrimitiveTopology_LineStrip : WGPUPrimitiveTopology_Undefined;
		case rsx::primitive_type::line_strip: return WGPUPrimitiveTopology_LineStrip;
		case rsx::primitive_type::triangles: return WGPUPrimitiveTopology_TriangleList;
		case rsx::primitive_type::triangle_strip: return WGPUPrimitiveTopology_TriangleStrip;
		case rsx::primitive_type::triangle_fan:
		case rsx::primitive_type::quads:
		case rsx::primitive_type::polygon: return expanded ? WGPUPrimitiveTopology_TriangleList : WGPUPrimitiveTopology_Undefined;
		case rsx::primitive_type::quad_strip: return WGPUPrimitiveTopology_TriangleStrip;
		default: return WGPUPrimitiveTopology_Undefined;
		}
	}

	bool copy_guest_range(std::byte* destination, u32 address, usz size)
	{
		usz copied = 0;
		while (copied < size)
		{
			const u32 current = address + static_cast<u32>(copied);
			const usz chunk = std::min<usz>(size - copied, 0x1000 - (current & 0xfff));
			const void* source = vm::base(current);
			if (!source) return false;
			std::memcpy(destination + copied, source, chunk);
			copied += chunk;
		}
		return true;
	}

}

EM_JS(u32, rpcs3_web_direct_bind_cache, (), { return self.__rpcs3BindGroupCache === true ? 1 : 0; });

// The hosting worker's JS keeps the presentation canvas (rpcs3_web_pre.js rpcs3PrepareGpu).
EM_JS(u32, rpcs3_web_direct_canvas_size, (), {
	const canvas = self.__rpcs3GpuCanvas;
	return canvas ? (((canvas.width & 0xffff) << 16) | (canvas.height & 0xffff)) >>> 0 : 0;
});

EM_JS(int, rpcs3_web_direct_headless, (), {
	return self.__rpcs3GpuCanvas?.headless === true;
});

#ifdef RPCS3_WEB_JSPI
namespace
{
	constexpr u32 mlaa_capture_width = 1280;
	constexpr u32 mlaa_capture_height = 720;
	constexpr u32 mlaa_capture_bytes = mlaa_capture_width * mlaa_capture_height * 4;
	std::string mlaa_verify_bundle;
	std::array<char, 256> mlaa_comparison_json{};
	std::atomic<bool> g_gpu_mlaa_enabled{true};
	WGPUTexture g_gpu_mlaa_pending_surface = nullptr;
	u64 g_gpu_mlaa_pending_seq = 0;
	u32 g_gpu_mlaa_pending_host_base = 0;
	u32 g_gpu_mlaa_pending_host_end = 0;
	u64 g_gpu_mlaa_dispatches = 0;
	u64 g_gpu_mlaa_skipped_readbacks = 0;
	u64 g_gpu_mlaa_skipped_uploads = 0;
}

EM_JS(void, rpcs3_web_direct_gpu_mlaa_prepare, (WGPUDevice device, u32 width, u32 height), {
	const gpu = WebGPU.getJsObject(device);
	self.__rpcs3FastMlaa = import(new URL("/rpcs3-mlaa-fast-wgsl.mjs", location.origin).href).then(async module => {
		const pass = await module.createFastMlaaPass(gpu, { width, height, format: "bgra8unorm", outputAlpha: -1 });
		const scratch = gpu.createTexture({
			size: { width, height },
			format: "bgra8unorm",
			usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST,
		});
		const scratchView = scratch.createView();
		const targetViews = new WeakMap();
		const ready = { pass, scratch, scratchView, targetViews, width, height };
		self.__rpcs3FastMlaaReady = ready;
		return ready;
	}).catch(error => {
		console.error("RPCS3 fast GPU MLAA preparation failed", error);
		self.__rpcs3FastMlaaReady = null;
		return null;
	});
});

EM_JS(int, rpcs3_web_direct_gpu_mlaa_encode, (WGPUDevice device, WGPUQueue queue, WGPUTexture surface, u32 width, u32 height), {
	const ready = self.__rpcs3FastMlaaReady;
	if (!ready || ready.width !== width || ready.height !== height) return 0;
	const gpu = WebGPU.getJsObject(device);
	const q = WebGPU.getJsObject(queue);
	const target = WebGPU.getJsObject(surface);
	let targetView = ready.targetViews.get(target);
	if (!targetView) {
		targetView = target.createView();
		ready.targetViews.set(target, targetView);
	}
	const encoder = gpu.createCommandEncoder({ label: "rpcs3-fast-mlaa" });
	encoder.copyTextureToTexture({ texture: target }, { texture: ready.scratch }, { width, height });
	ready.pass.encode(encoder, ready.scratchView, targetView);
	q.submit([encoder.finish()]);
	return 1;
});

EM_JS(void, rpcs3_web_direct_gpu_mlaa_release, (), {
	const pending = self.__rpcs3FastMlaa;
	self.__rpcs3FastMlaa = null;
	self.__rpcs3FastMlaaReady = null;
	pending?.then(ready => {
		ready?.pass.destroy();
		ready?.scratch.destroy();
	});
});

EM_JS(void, rpcs3_web_direct_mlaa_prepare, (WGPUDevice device, const char* bundle, u32 width, u32 height), {
	const gpu = WebGPU.getJsObject(device);
	const url = UTF8ToString(Number(bundle));
	self.__rpcs3MlaaProgram = import(new URL("/rpcs3-mlaa-wgsl.mjs", location.origin).href).then(async module => {
		const kernels = await module.loadMlaaFramebufferKernels(url);
		const program = await module.createMlaaFramebufferProgram(gpu, { width, height, bundle: kernels });
		return { program, startMlaaVerificationFrame: module.startMlaaVerificationFrame };
	}).catch(error => {
		console.error("RPCS3 MLAA program preparation failed", error);
		return null;
	});
});

EM_JS(void, rpcs3_web_direct_mlaa_release, (), {
	const pending = self.__rpcs3MlaaProgram;
	self.__rpcs3MlaaProgram = null;
	pending?.then(prepared => prepared?.program.destroy());
});

EM_ASYNC_JS(void, rpcs3_web_direct_mlaa_verify, (WGPUDevice device, WGPUTexture surface), {
	try {
		const prepared = await self.__rpcs3MlaaProgram;
		if (!prepared) return;
		const { result } = await prepared.startMlaaVerificationFrame(WebGPU.getJsObject(device), WebGPU.getJsObject(surface), prepared.program);
		self.__rpcs3MlaaVerification = result.then(async pixels => {
			const digest = await crypto.subtle.digest("SHA-256", pixels);
			const sha256 = Array.from(new Uint8Array(digest), byte => byte.toString(16).padStart(2, "0")).join("");
			return { pixels, sha256 };
		}).catch(error => {
			console.error("RPCS3 MLAA verification readback failed", error);
			return null;
		});
	} catch (error) {
		console.error("RPCS3 MLAA verification failed", error);
	}
});

EM_ASYNC_JS(void, rpcs3_web_direct_mlaa_compare, (const u8* input, const u8* guest, char* output, u32 output_size), {
	const started = performance.now();
	const verification = await self.__rpcs3MlaaVerification;
	const waitMs = Math.round(performance.now() - started);
	if (!verification) return;
	self.__rpcs3MlaaVerification = null;
	const gpu = verification.pixels;
	let rgbMismatches = 0;
	const start = Number(guest) / 4;
	for (let i = 0; i < gpu.length; i++) rgbMismatches += Number(((gpu[i] ^ HEAPU32[start + i]) & 0xffffff) !== 0);
	// Copy out of the shared Wasm heap before passing bytes to SubtleCrypto.
	const inputDigest = await crypto.subtle.digest("SHA-256", HEAPU8.slice(Number(input), Number(guest)));
	const inputSha256 = Array.from(new Uint8Array(inputDigest), byte => byte.toString(16).padStart(2, "0")).join("");
	stringToUTF8(JSON.stringify({ rgbMismatches, pixels: gpu.length, inputSha256, sha256: verification.sha256, waitMs }), Number(output), output_size);
	console.log("RPCS3 MLAA GPU verification", rgbMismatches, "RGB pixel mismatches out of", gpu.length, verification.sha256, waitMs);
});

EM_JS(void, rpcs3_web_direct_probe_readback_queue, (WGPUQueue queue), {
	const sample = { completedMs: undefined };
	self.__rpcs3ReadbackQueueProbe = sample;
	const submitted = WebGPU.getJsObject(queue).onSubmittedWorkDone?.();
	submitted?.then(() => { sample.completedMs = performance.now(); }, () => {});
});

EM_ASYNC_JS(int, rpcs3_web_direct_map_readback, (WGPUBuffer buffer, double bytes, double* probe_us), {
	const source = WebGPU.getJsObject(buffer);
	const probe = probe_us ? self.__rpcs3ReadbackQueueProbe : undefined;
	const started = probe ? performance.now() : 0;
	self.__rpcs3ReadbackQueueProbe = undefined;
	try {
		await source.mapAsync(GPUMapMode.READ, 0, bytes);
	} catch (error) {
		console.error("RPCS3 WebGPU blit readback failed", error);
		return 0;
	}
	if (probe) {
		const ended = performance.now();
		const slot = Number(probe_us) / 8;
		HEAPF64[slot] = probe.completedMs === undefined ? -1 : Math.max(0, probe.completedMs - started) * 1000;
		HEAPF64[slot + 1] = (ended - started) * 1000;
	}
	self.__rpcs3MappedReadback = new Uint32Array(source.getMappedRange(0, bytes));
	return 1;
});

EM_JS(void, rpcs3_web_direct_copy_readback, (u8* dst, u32 width, u32 height, u32 src_pitch, u32 dst_pitch, u32 src_offset), {
	const pixels = self.__rpcs3MappedReadback;
	const memory = HEAPU32;
	const dstAddr = Number(dst);
	for (let y = 0; y < height; ++y) {
		const inRow = (src_offset + y * src_pitch) >>> 2;
		const outRow = (dstAddr + y * dst_pitch) / 4;
		memory.set(pixels.subarray(inRow, inRow + width), outRow);
	}
});

EM_JS(void, rpcs3_web_direct_unmap_readback, (WGPUBuffer buffer), {
	self.__rpcs3MappedReadback = null;
	WebGPU.getJsObject(buffer).unmap();
});

EM_JS(void, rpcs3_web_direct_copy_color_snapshot, (u8* dst, u32 row_bytes, u32 rows, u32 src_pitch), {
	const words = self.__rpcs3MappedReadback;
	const pixels = new Uint8Array(words.buffer, words.byteOffset, words.byteLength);
	const dstAddr = Number(dst);
	for (let y = 0; y < rows; ++y) {
		const input = y * src_pitch;
		HEAPU8.set(pixels.subarray(input, input + row_bytes), dstAddr + y * row_bytes);
	}
});

// A canvas whose control the page transferred presents what was drawn into it when this worker's
// event loop turns, so the frame is released by suspending here rather than by copying it out.
EM_ASYNC_JS(void, rpcs3_web_direct_present, (u32 frame, WGPUDevice device, WGPUTexture target), {
	if (!self.__rpcs3GpuCanvas) return;
	const capture = self.__rpcs3GpuCapture;
	if (capture?.hashFrame === frame + 1) {
		const gpu = WebGPU.getJsObject(device);
		const texture = WebGPU.getJsObject(target);
		const rowBytes = texture.width * 4;
		const pitch = Math.ceil(rowBytes / 256) * 256;
		const buffer = gpu.createBuffer({ size: pitch * texture.height, usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ });
		try {
			const encoder = gpu.createCommandEncoder();
			encoder.copyTextureToBuffer({ texture }, { buffer, bytesPerRow: pitch }, [texture.width, texture.height]);
			gpu.queue.submit([encoder.finish()]);
			await buffer.mapAsync(GPUMapMode.READ);
			const mapped = new Uint8Array(buffer.getMappedRange());
			const pixels = new Uint8Array(rowBytes * texture.height);
			for (let row = 0; row < texture.height; row++) {
				pixels.set(mapped.subarray(row * pitch, row * pitch + rowBytes), row * rowBytes);
			}
			buffer.unmap();
			const digest = new Uint8Array(await crypto.subtle.digest("SHA-256", pixels));
			const sha256 = Array.from(digest, byte => byte.toString(16).padStart(2, "0")).join("");
			self.postMessage({ rpcs3FrameHash: { frame: frame + 1, width: texture.width, height: texture.height, sha256 } });
		} finally {
			buffer.destroy();
		}
	}
	if (capture && (frame === capture.frame || (capture.every && (frame + 1) % capture.every === 0))) {
		// Snapshot before yielding: transferToImageBitmap synchronously extracts the WebGPU
		// presentation texture when the canvas is a standalone OffscreenCanvas (capture mode).
		let bitmap;
		try {
			bitmap = self.__rpcs3GpuCanvas.transferToImageBitmap();
		} catch (_) {
			bitmap = await createImageBitmap(self.__rpcs3GpuCanvas);
		}
		self.postMessage({ rpcs3Capture: bitmap, frame }, [bitmap]);
	}
	self.postMessage({ rpcs3Presented: frame });
	await self.__rpcs3YieldPresentation();
});
#else
// Without a suspending stack this thread never returns to its event loop, so the canvas would never
// present. transferToImageBitmap is synchronous and resets the canvas, which releases the frame and
// starts the next one in place; the page displays it through a bitmaprenderer context.
EM_JS(void, rpcs3_web_direct_present, (u32 frame, WGPUDevice device, WGPUTexture target), {
	const canvas = self.__rpcs3GpuCanvas;
	if (!canvas) return;
	const bitmap = canvas.transferToImageBitmap();
	self.postMessage({ rpcs3Present: bitmap, frame: frame }, [bitmap]);
});
#endif

// RSX program pair to WGSL through the browser-side translator the worker imported
// (rpcs3-webgpu-renderer.mjs translateRsxProgram). Returns a malloc'd string:
// "slots=..;dims=..;constants=N;inputs=..\n<WGSL>" or "error\n<message>".
EM_JS(char*, rpcs3_web_direct_translate, (const u8* vp, u32 vp_len, u32 vp_entry, u32 vp_ctrl, u32 vp_mask,
	const u8* fp, u32 fp_len, u32 fp_ctrl, const u32* tex_dims, const char* swizzles, u32 target_count, u32 alpha_func, u32 color_output_map), {
	const retPtr = (s) => {
		const p = stringToNewUTF8(s);
		return typeof wasmExports["rpcs3_web_is_memory64"] === "function" && wasmExports["rpcs3_web_is_memory64"]() ? BigInt(p) : p;
	};
	const translator = self.__rpcs3Translator;
	if (!translator) return retPtr("error\nthe RSX worker has no WGSL translator");
	try {
		const textures = [];
		for (let slot = 0; slot < 16; slot += 1) {
			const dimension = new Uint32Array(wasmMemory.buffer, Number(tex_dims), 16)[slot];
			if (dimension !== 0xff) textures.push({ stage: 0, slot: slot, dimension: dimension });
		}
		const textureSwizzles = {};
		for (const part of UTF8ToString(Number(swizzles)).split(";")) {
			if (!part) continue;
			const [slot, swizzle] = part.split("=");
			textureSwizzles[slot] = swizzle;
		}
		const result = translator.translateRsxProgram({
			drawBufferGroup: self.__rpcs3BindGroupCache ? 1 : 0,
			vertexProgram: new Uint8Array(wasmMemory.buffer, Number(vp), vp_len).slice(),
			vertexProgramEntry: vp_entry,
			vertexProgramControl: vp_ctrl,
			vertexProgramOutputMask: vp_mask,
			fragmentProgram: new Uint8Array(wasmMemory.buffer, Number(fp), fp_len).slice(),
			fragmentProgramControl: fp_ctrl,
			colorOutputIndices: Array.from({ length: target_count }, (_, i) => (color_output_map >>> (i * 2)) & 3),
			textures: textures,
			colorTargetCount: target_count,
			alphaFunc: alpha_func === 0xff ? undefined : alpha_func,
			textureSwizzles: textureSwizzles,
		});
		const header = "slots=" + result.textureSlots.join(",") + ";dims=" + result.textureSlots.map((slot) => result.textureDimensions[slot]).join(",")
			+ ";constants=" + result.constantCount + ";vconstants=" + (result.vertexConstantCount ?? 468) + ";inputs=" + result.inputs.join(",") + "\n";
		return retPtr(header + result.code);
	} catch (error) {
		return retPtr("error\n" + String(error && error.stack ? error.stack : error));
	}
});

EM_JS(void, rpcs3_web_direct_log_shader, (const char* label, const char* code), {
	console.log("[rpcs3 direct] " + UTF8ToString(Number(label)) + "\n" + UTF8ToString(Number(code)));
});

static std::atomic<bool> g_web_direct_read_color_buffers{false};

extern "C" EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_direct_read_color_buffers(u32 enabled)
{
	g_web_direct_read_color_buffers.store(enabled != 0, std::memory_order_relaxed);
}

WebGPUDirectGSRender::WebGPUDirectGSRender(utils::serial* ar) noexcept
	: GSRender(ar)
{
	backend_config.supports_normalized_barycentrics = true;
	backend_config.supports_hw_instanced_rendering = false;
	backend_config.supports_multidraw = false;
	backend_config.supports_hw_conditional_render = false;
	backend_config.supports_last_provoking_vertex = false;
}

WebGPUDirectGSRender::~WebGPUDirectGSRender() = default;

u64 WebGPUDirectGSRender::get_cycles()
{
	return thread_ctrl::get_cycles(static_cast<named_thread<WebGPUDirectGSRender>&>(*this));
}

bool WebGPUDirectGSRender::configure_surface()
{
	const u32 packed = rpcs3_web_direct_canvas_size();
	const u32 width = packed >> 16;
	const u32 height = packed & 0xffff;
	if (!width || !height)
	{
		rsx_log.error("WebGPU direct: the RSX thread's worker holds no presentation canvas");
		return false;
	}

	if ((m_surface || m_headless_target) && width == m_surface_width && height == m_surface_height)
	{
		return true;
	}

	if (rpcs3_web_direct_headless())
	{
		WGPUTextureDescriptor descriptor{};
		descriptor.label = sv("RPCS3 RSX headless presentation");
		descriptor.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_CopySrc;
		descriptor.dimension = WGPUTextureDimension_2D;
		descriptor.size = {width, height, 1};
		descriptor.format = WGPUTextureFormat_BGRA8Unorm;
		descriptor.mipLevelCount = 1;
		descriptor.sampleCount = 1;
		const auto target = wgpuDeviceCreateTexture(m_device, &descriptor);
		if (!target)
		{
			rsx_log.error("WebGPU direct: could not create the headless presentation texture");
			return false;
		}
		if (m_headless_target)
		{
			wgpuTextureRelease(m_headless_target);
		}
		m_headless_target = target;
		m_surface_width = width;
		m_surface_height = height;
		return true;
	}

	if (!m_surface)
	{
		WGPUEmscriptenSurfaceSourceCanvasHTMLSelector source{};
		source.chain.sType = WGPUSType_EmscriptenSurfaceSourceCanvasHTMLSelector;
		source.selector = sv("#rpcs3-canvas");
		WGPUSurfaceDescriptor descriptor{};
		descriptor.nextInChain = &source.chain;
		descriptor.label = sv("RPCS3 RSX presentation");
		m_surface = wgpuInstanceCreateSurface(m_instance, &descriptor);
		if (!m_surface)
		{
			rsx_log.error("WebGPU direct: wgpuInstanceCreateSurface failed");
			return false;
		}
	}

	WGPUSurfaceConfiguration config{};
	config.device = m_device;
	config.format = WGPUTextureFormat_BGRA8Unorm;
	config.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_CopySrc;
	config.width = width;
	config.height = height;
	config.alphaMode = WGPUCompositeAlphaMode_Opaque;
	config.presentMode = WGPUPresentMode_Fifo;
	wgpuSurfaceConfigure(m_surface, &config);
	m_surface_width = width;
	m_surface_height = height;
	rsx_log.notice("WebGPU direct: presentation surface %ux%u", width, height);
	return true;
}

void WebGPUDirectGSRender::on_init_thread()
{
	if (g_web_direct_read_color_buffers.load(std::memory_order_relaxed))
	{
		g_cfg.video.read_color_buffers.set(true);
		rsx_log.notice("WebGPU direct: guest color-buffer loading enabled");
	}
	GSRender::on_init_thread();

	// The Vulkan backend consumes shared tags during initialization; the surface store's first
	// bind must be newer than its initial write tag (see WebGPUGSRender::on_init_thread)
	(void)rsx::get_shared_tag();
	(void)rsx::get_shared_tag();

	m_instance = wgpuCreateInstance(nullptr);
	m_device = emscripten_webgpu_get_device();
	if (!m_instance || !m_device)
	{
		rsx_log.error("WebGPU direct: no device on the RSX thread's worker (instance=%d device=%d)", !!m_instance, !!m_device);
		return;
	}
	m_bind_cache_enabled = rpcs3_web_direct_bind_cache() != 0;
	m_queue = wgpuDeviceGetQueue(m_device);
	m_ready = configure_surface();
#ifdef RPCS3_WEB_JSPI
	restore_color_surfaces();
	if (!mlaa_verify_bundle.empty())
		rpcs3_web_direct_mlaa_prepare(m_device, mlaa_verify_bundle.c_str(), mlaa_capture_width, mlaa_capture_height);
	if (g_gpu_mlaa_enabled.load(std::memory_order_acquire))
		rpcs3_web_direct_gpu_mlaa_prepare(m_device, mlaa_capture_width, mlaa_capture_height);
#endif
	rsx_log.success("WebGPU direct: device ready on the RSX thread (surface %s)", m_ready ? "configured" : "missing");
}

void WebGPUDirectGSRender::on_exit()
{
	// The base shutdown still services pending RSX work, including flips.
	GSRender::on_exit();
#ifdef RPCS3_WEB
	std::fprintf(stderr, "RPCS3 Web RSX summary: programs=%llu pipelines=%llu translateMs=%.1f shaderModMs=%.1f pipelineMs=%.1f texUploads=%llu texInvalidations=%llu texUploadMs=%.1f draws=%llu\n",
		static_cast<unsigned long long>(m_stats.programs),
		static_cast<unsigned long long>(m_stats.pipelines),
		m_stats.translate_us / 1000.0,
		m_stats.shader_module_us / 1000.0,
		m_stats.pipeline_create_us / 1000.0,
		static_cast<unsigned long long>(m_stats.texture_uploads),
		static_cast<unsigned long long>(m_stats.texture_invalidations),
		m_stats.texture_upload_us / 1000.0,
		static_cast<unsigned long long>(m_stats.draws));
#endif

#ifdef RPCS3_WEB_JSPI
	if (saving_renderer_state.load())
		save_color_surfaces();
	rpcs3_web_direct_mlaa_release();
	rpcs3_web_direct_gpu_mlaa_release();
	g_gpu_mlaa_pending_surface = nullptr;
	g_gpu_mlaa_pending_seq = 0;
	release_surface_readback();
	if (m_surface_readback_storage)
	{
		wgpuBufferRelease(m_surface_readback_storage);
		m_surface_readback_storage = nullptr;
	}
#endif
	clear_draw_bind_groups();
	clear_buffer_bind_groups();
	end_pass();
	if (m_encoder) { wgpuCommandEncoderRelease(m_encoder); m_encoder = nullptr; }
	m_rtts.destroy();
	m_surface_ops.ops.clear();
	for (auto& [id, surface] : m_surfaces)
	{
		release_surface_copies(surface);
		if (surface.view) wgpuTextureViewRelease(surface.view);
		if (surface.texture) wgpuTextureRelease(surface.texture);
	}
	m_surfaces.clear();
	for (auto& [key, texture] : m_textures)
	{
		if (texture.view) wgpuTextureViewRelease(texture.view);
		if (texture.texture) wgpuTextureRelease(texture.texture);
	}
	m_textures.clear();
	for (auto& [addr, target] : m_display_blit_targets)
	{
		if (target.view) wgpuTextureViewRelease(target.view);
		if (target.texture) wgpuTextureRelease(target.texture);
	}
	m_display_blit_targets.clear();
	if (m_present_vram_view) { wgpuTextureViewRelease(m_present_vram_view); m_present_vram_view = nullptr; }
	if (m_present_vram_texture) { wgpuTextureRelease(m_present_vram_texture); m_present_vram_texture = nullptr; }
	m_present_vram_width = 0;
	m_present_vram_height = 0;
	if (m_surface) { wgpuSurfaceRelease(m_surface); m_surface = nullptr; }
	if (m_headless_target) { wgpuTextureRelease(m_headless_target); m_headless_target = nullptr; }
	if (m_queue) { wgpuQueueRelease(m_queue); m_queue = nullptr; }
	if (m_device) { wgpuDeviceRelease(m_device); m_device = nullptr; }
	if (m_instance) { wgpuInstanceRelease(m_instance); m_instance = nullptr; }
}

// ---------------------------------------------------------------------------------------------
// Frame command stream

WGPUCommandEncoder WebGPUDirectGSRender::encoder()
{
	if (!m_encoder)
	{
		WGPUCommandEncoderDescriptor descriptor{};
		descriptor.label = sv("RPCS3 RSX frame");
		m_encoder = wgpuDeviceCreateCommandEncoder(m_device, &descriptor);
	}
	return m_encoder;
}

void WebGPUDirectGSRender::reset_pass_state() noexcept
{
	m_pass_pipeline = nullptr;
	m_pass_sx = 0xffffffff;
	m_pass_sy = 0xffffffff;
	m_pass_sw = 0;
	m_pass_sh = 0;
	m_pass_blend_mask = 0;
	m_pass_blend_constant = {};
	m_pass_texture_group = nullptr;
	m_pass_index_slab_bound = false;
}

void WebGPUDirectGSRender::begin_pass(const targets& targets)
{
	end_pass();
	std::array<WGPURenderPassColorAttachment, 4> colors{};
	for (usz i = 0; i < targets.colors.size(); i++)
	{
		colors[i].view = targets.colors[i]->view;
		colors[i].depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;
		colors[i].loadOp = WGPULoadOp_Load;
		colors[i].storeOp = WGPUStoreOp_Store;
	}
	WGPURenderPassDepthStencilAttachment depth{};
	if (targets.depth)
	{
		depth.view = targets.depth->view;
		depth.depthLoadOp = WGPULoadOp_Load;
		depth.depthStoreOp = WGPUStoreOp_Store;
	}
	WGPURenderPassDescriptor descriptor{};
	descriptor.colorAttachmentCount = targets.colors.size();
	descriptor.colorAttachments = colors.data();
	descriptor.depthStencilAttachment = targets.depth ? &depth : nullptr;
	m_pass = wgpuCommandEncoderBeginRenderPass(encoder(), &descriptor);
	m_pass_key = targets.key;
	reset_pass_state();
}

void WebGPUDirectGSRender::end_pass()
{
	if (m_pass)
	{
		wgpuRenderPassEncoderEnd(m_pass);
		wgpuRenderPassEncoderRelease(m_pass);
		m_pass = nullptr;
		m_pass_key = {};
		reset_pass_state();
	}
}

template <typename Cache>
WGPUBindGroup WebGPUDirectGSRender::cached_draw_bind_group(Cache& cache, const typename Cache::key_type& key,
	const WGPUBindGroupDescriptor& descriptor, u64& hits, u64& creates)
{
	if (auto found = cache.find(key); found != cache.end())
	{
		hits++;
		return found->second;
	}
	const auto group = wgpuDeviceCreateBindGroup(m_device, &descriptor);
	cache.emplace(key, group);
	creates++;
	return group;
}

void WebGPUDirectGSRender::clear_draw_bind_groups()
{
	for (auto& [key, group] : m_draw_bind_groups) wgpuBindGroupRelease(group);
	m_draw_bind_groups.clear();
	m_pass_texture_group = nullptr;
}

void WebGPUDirectGSRender::clear_buffer_bind_groups()
{
	for (auto& [key, group] : m_buffer_bind_groups) wgpuBindGroupRelease(group);
	m_buffer_bind_groups.clear();
}

static std::atomic<u32> g_web_direct_submit_draws{0};

extern "C" EMSCRIPTEN_KEEPALIVE void rpcs3_web_direct_set_submit_draws(u32 draws)
{
	g_web_direct_submit_draws.store(draws, std::memory_order_relaxed);
}

void WebGPUDirectGSRender::replay_command_list()
{
	if (m_command_list.empty()) return;
	utils::frame_timing::phase_scope timing(utils::frame_timing::phase::draw_encode, utils::frame_timing::detailed_enabled());
	for (const auto& record : m_command_list)
	{
		const auto& pass_targets = m_command_passes[record.pass_index];
		if (m_pass_key != pass_targets.key)
		{
			begin_pass(pass_targets);
		}
		if (record.pipeline != m_pass_pipeline)
		{
			wgpuRenderPassEncoderSetPipeline(m_pass, record.pipeline);
			m_pass_pipeline = record.pipeline;
		}
		if (record.sx != m_pass_sx || record.sy != m_pass_sy || record.sw != m_pass_sw || record.sh != m_pass_sh)
		{
			wgpuRenderPassEncoderSetScissorRect(m_pass, record.sx, record.sy, record.sw, record.sh);
			m_pass_sx = record.sx; m_pass_sy = record.sy; m_pass_sw = record.sw; m_pass_sh = record.sh;
		}
		if (record.blend_enabled_mask != m_pass_blend_mask
			|| (record.blend_enabled_mask && record.blend_color != m_pass_blend_constant))
		{
			if (record.blend_enabled_mask)
			{
				const WGPUColor constant{ record.blend_color[0], record.blend_color[1], record.blend_color[2], record.blend_color[3] };
				wgpuRenderPassEncoderSetBlendConstant(m_pass, &constant);
			}
			m_pass_blend_mask = record.blend_enabled_mask;
			m_pass_blend_constant = record.blend_color;
		}
		if (record.bind_cache)
		{
			if (record.texture_group != m_pass_texture_group)
			{
				wgpuRenderPassEncoderSetBindGroup(m_pass, 0, record.texture_group, 0, nullptr);
				m_pass_texture_group = record.texture_group;
			}
		}
		wgpuRenderPassEncoderSetBindGroup(m_pass, record.bind_cache ? 1 : 0, record.group,
			record.bind_cache ? 5 : 0, record.bind_cache ? record.offsets.data() : nullptr);
		if (record.indexed)
		{
			if (!m_pass_index_slab_bound || m_index_slab_format != record.index_format || m_index_slab_buffer != m_index_ring.buffer)
			{
				wgpuRenderPassEncoderSetIndexBuffer(m_pass, m_index_ring.buffer, record.index_format, 0, m_index_ring.size);
				m_pass_index_slab_bound = true;
				m_index_slab_format = record.index_format;
				m_index_slab_buffer = m_index_ring.buffer;
			}
			wgpuRenderPassEncoderDrawIndexed(m_pass, record.draw_count, 1, record.first_index, 0, 0);
		}
		else
		{
			wgpuRenderPassEncoderDraw(m_pass, record.draw_count, 1, 0, 0);
		}
		if (!record.bind_cache) wgpuBindGroupRelease(record.group);
	}
	m_command_list.clear();
	m_command_passes.clear();
}

void WebGPUDirectGSRender::submit_commands()
{
	replay_command_list();
	utils::frame_timing::phase_scope timing(utils::frame_timing::phase::submit);
	end_pass();
	{
		utils::frame_timing::phase_scope uploads(utils::frame_timing::phase::submit_uploads);
		flush_ring(m_uniform_ring);
		flush_ring(m_stream_ring);
		flush_ring(m_transient_ring);
		flush_ring(m_index_ring);
	}
	if (m_encoder)
	{
		utils::frame_timing::phase_scope commands_timing(utils::frame_timing::phase::submit_commands);
		WGPUCommandBuffer commands;
		{
			utils::frame_timing::phase_scope finish(utils::frame_timing::phase::submit_finish);
			commands = wgpuCommandEncoderFinish(m_encoder, nullptr);
		}
		{
			utils::frame_timing::phase_scope queue(utils::frame_timing::phase::submit_queue);
			wgpuQueueSubmit(m_queue, 1, &commands);
		}
		wgpuCommandBufferRelease(commands);
		wgpuCommandEncoderRelease(m_encoder);
		m_encoder = nullptr;
	}
	m_draws_at_submit = m_stats.draws;
}

void WebGPUDirectGSRender::on_semaphore_acquire_wait()
{
	if (m_encoder && m_stats.draws != m_draws_at_submit && g_web_direct_submit_draws.load(std::memory_order_relaxed))
		submit_commands();
}

void WebGPUDirectGSRender::submit(bool recycle_rings)
{
	submit_commands();
	if (!m_retired_buffers.empty())
	{
		clear_buffer_bind_groups();
	}
	if (!m_retired_views.empty())
	{
		std::ranges::sort(m_retired_views);
		for (auto it = m_draw_bind_groups.begin(); it != m_draw_bind_groups.end();)
		{
			bool uses_retired = false;
			for (u32 slot = 0; slot < 16 && !uses_retired; ++slot)
			{
				const auto view = reinterpret_cast<WGPUTextureView>(it->first[5 + slot * 2]);
				uses_retired = view && std::ranges::binary_search(m_retired_views, view);
			}
			if (uses_retired)
			{
				if (m_pass_texture_group == it->second) m_pass_texture_group = nullptr;
				wgpuBindGroupRelease(it->second);
				it = m_draw_bind_groups.erase(it);
			}
			else
			{
				++it;
			}
		}
	}
	for (auto view : m_retired_views) wgpuTextureViewRelease(view);
	// Releasing an Emscripten handle only drops a JS reference. Explicit destruction
	// lets WebGPU reclaim the allocation after already-submitted work completes,
	// rather than waiting for JS garbage collection to notice the wrapper.
	for (auto texture : m_retired_textures)
	{
		wgpuTextureDestroy(texture);
		wgpuTextureRelease(texture);
	}
	for (auto buffer : m_retired_buffers)
	{
		wgpuBufferDestroy(buffer);
		wgpuBufferRelease(buffer);
	}
	m_retired_views.clear();
	m_retired_textures.clear();
	m_retired_buffers.clear();
	// A readback still ends the texture validation epoch. The upload ranges
	// remain valid until the flip or until an individual ring grows.
	m_frame_serial++;
	if (!recycle_rings)
		return;
	m_uniform_ring.offset = 0;
	m_uniform_ring.uploaded = 0;
	m_last_fragment_buffer = nullptr;
	m_last_vertex_env_buffer = nullptr;
	m_uniform_dedup_cache.fill({});
	m_last_texture_bind_group = nullptr;
	// Transient vertex streams are per-frame; reset every flip without touching
	// the persistent static geometry slab.
	if (m_transient_ring.buffer)
	{
		m_transient_ring.offset = uniform_alignment;
		m_transient_ring.uploaded = uniform_alignment;
	}
	// Retain unchanged persistent streams across submissions while there is room
	// to append a new range. Dynamic SPU-skinned streams are routed to
	// m_transient_ring so m_stream_ring stays clean and rarely recycles.
	if (m_stream_ring.size && m_stream_ring.offset >= m_stream_ring.size - m_stream_ring.size / 8)
	{
		m_stream_ring.offset = uniform_alignment;
		m_stream_ring.uploaded = uniform_alignment;
		invalidate_stream_cache();
	}
	m_index_ring.offset = 0;
	m_index_ring.uploaded = 0;
	m_index_slab_base = 0;
	m_index_slab_used = 0;
	m_index_slab_size = 0;
	m_index_slab_format = WGPUIndexFormat_Undefined;
	m_index_slab_buffer = nullptr;
}

#ifdef RPCS3_WEB_JSPI
namespace
{
	std::atomic<u32> mlaa_capture_state{0};
	std::atomic<bool> mlaa_capture_sync_spu{false};
	u32 mlaa_capture_first_frame = 0;
	u32 mlaa_capture_host_address = 0;
	u32 mlaa_capture_surface_address = 0;
	std::vector<u8> mlaa_capture_pixels;
}

extern "C" EMSCRIPTEN_KEEPALIVE void rpcs3_web_mlaa_set_verify_bundle(const char* url)
{
	mlaa_verify_bundle = url;
}

extern "C" EMSCRIPTEN_KEEPALIVE void rpcs3_web_set_gpu_mlaa(u32 enabled)
{
	g_gpu_mlaa_enabled.store(enabled != 0, std::memory_order_release);
	g_gpu_mlaa_pending_surface = nullptr;
	g_gpu_mlaa_pending_seq = 0;
	g_gpu_mlaa_dispatches = 0;
	g_gpu_mlaa_skipped_readbacks = 0;
	g_gpu_mlaa_skipped_uploads = 0;
}

extern "C" EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_gpu_mlaa_dispatches()
{
	return static_cast<u32>(g_gpu_mlaa_dispatches);
}

extern "C" EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_gpu_mlaa_skipped_readbacks()
{
	return static_cast<u32>(g_gpu_mlaa_skipped_readbacks);
}

extern "C" EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_gpu_mlaa_skipped_uploads()
{
	return static_cast<u32>(g_gpu_mlaa_skipped_uploads);
}

bool rpcs3_web_gpu_mlaa_active()
{
	return g_gpu_mlaa_enabled.load(std::memory_order_relaxed) && g_gpu_mlaa_dispatches > 0;
}

extern "C" EMSCRIPTEN_KEEPALIVE void rpcs3_web_mlaa_capture_arm(u32 enabled, u32 first_frame, u32 sync_spu)
{
	mlaa_capture_first_frame = first_frame;
	mlaa_comparison_json[0] = '\0';
	mlaa_capture_sync_spu.store(enabled && sync_spu, std::memory_order_release);
	mlaa_capture_state.store(enabled ? 1 : 0, std::memory_order_release);
}

bool spu_web_mlaa_capture_complete();

bool rpcs3_web_mlaa_can_capture_spu()
{
	return !mlaa_capture_sync_spu.load(std::memory_order_acquire) || mlaa_capture_state.load(std::memory_order_acquire) == 2;
}

extern "C" EMSCRIPTEN_KEEPALIVE const u8* rpcs3_web_mlaa_capture_address()
{
	return mlaa_capture_state.load(std::memory_order_acquire) == 3 ? mlaa_capture_pixels.data() : nullptr;
}

extern "C" EMSCRIPTEN_KEEPALIVE const char* rpcs3_web_mlaa_capture_comparison()
{
	return mlaa_capture_state.load(std::memory_order_acquire) == 3 ? mlaa_comparison_json.data() : nullptr;
}

extern "C" EMSCRIPTEN_KEEPALIVE u32 rpcs3_web_mlaa_capture_guest_address()
{
	return mlaa_capture_state.load(std::memory_order_acquire) == 3 ? mlaa_capture_host_address : 0;
}

static void copy_swapped_pixels(void* destination, const void* source, u32 pixels)
{
	auto* dst = static_cast<u8*>(destination);
	const auto* src = static_cast<const u8*>(source);
	u32 x = 0;
	for (; x + 4 <= pixels; x += 4)
	{
		const v128_t word = wasm_v128_load(src + x * 4u);
		const v128_t swapped = wasm_i8x16_shuffle(word, word, 3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
		wasm_v128_store(dst + x * 4u, swapped);
	}
	for (; x < pixels; ++x)
	{
		u32 word;
		std::memcpy(&word, src + x * 4u, sizeof(word));
		word = std::byteswap(word);
		std::memcpy(dst + x * 4u, &word, sizeof(word));
	}
}

void WebGPUDirectGSRender::release_surface_readback()
{
	if (m_surface_readback.buffer)
	{
		rpcs3_web_direct_unmap_readback(m_surface_readback.buffer);
		m_surface_readback = {};
	}
}

void WebGPUDirectGSRender::save_color_surfaces()
{
	if (!m_ready)
		return;

	release_surface_readback();
	std::vector<rsx::webgpu::render_target*> buffers;
	m_rtts.for_each_color_buffer([&](rsx::webgpu::render_target& target)
	{
		if (target.last_use_tag || !target.old_contents.empty())
			buffers.push_back(&target);
	});
	std::ranges::sort(buffers, {}, &rsx::webgpu::render_target::last_use_tag);

	// Resolve inherited contents before the live GPU cache is destroyed.
	for (auto* target : buffers)
		target->read_barrier(m_surface_ops);
	apply_surface_ops();
	saved_color_buffers.clear();
	for (const auto* target : buffers)
	{
		const auto* image = surface_by_id(target->id);
		if (!image || !image->texture || image->samples_x != 1 || image->samples_y != 1 ||
			image->width != image->surface_width || image->height != image->surface_height)
			continue;

		const u32 row_bytes = image->width * color_texture_bytes_per_pixel(image->format);
		if (!row_bytes || !image->height)
			continue;
		const u32 row_pitch = utils::align(row_bytes, 256u);
		const usz bytes = usz{row_pitch} * image->height;

		WGPUBufferDescriptor descriptor{};
		descriptor.usage = WGPUBufferUsage_CopyDst | WGPUBufferUsage_MapRead;
		descriptor.size = bytes;
		const auto buffer = wgpuDeviceCreateBuffer(m_device, &descriptor);
		if (!buffer)
			continue;

		end_pass();
		const WGPUTexelCopyTextureInfo source{image->texture, 0, {0, 0, 0}, WGPUTextureAspect_All};
		const WGPUTexelCopyBufferInfo destination{{0, row_pitch, image->height}, buffer};
		const WGPUExtent3D extent{image->width, image->height, 1};
		wgpuCommandEncoderCopyTextureToBuffer(encoder(), &source, &destination, &extent);
		submit_commands();
		if (rpcs3_web_direct_map_readback(buffer, static_cast<double>(bytes), nullptr))
		{
			auto& saved = saved_color_buffers.emplace_back();
			saved.address = image->address;
			saved.pitch = image->pitch;
			saved.width = image->width;
			saved.height = image->height;
			saved.format = static_cast<rsx::surface_color_format>(image->rsx_format);
			saved.raster = target->raster_type;
			saved.pixels.resize(usz{row_bytes} * image->height);
			rpcs3_web_direct_copy_color_snapshot(saved.pixels.data(), row_bytes, image->height, row_pitch);
			rpcs3_web_direct_unmap_readback(buffer);
		}
		wgpuBufferRelease(buffer);
	}
	rsx_log.notice("WebGPU direct: saved %u of %u color buffers", saved_color_buffers.size(), buffers.size());
}

void WebGPUDirectGSRender::restore_color_surfaces()
{
	if (saved_color_buffers.empty() || !m_ready)
		return;

	const rsx::surface_scaling_config_t scaling
	{
		.scale_percent = static_cast<u16>(g_cfg.video.resolution_scale_percent),
		.min_scalable_dimension = static_cast<u16>(g_cfg.video.min_scalable_dimension),
	};
	usz restored = 0;
	for (const auto& saved : saved_color_buffers)
	{
		const auto host_format = rsx::webgpu::host_surface_format_of(saved.format);
		const u32 host_bpp = color_texture_bytes_per_pixel(surface_texture_format(host_format));
		if (!host_bpp || !saved.width || !saved.height || saved.width > 4096 || saved.height > 4096)
			continue;
		const auto [width, height] = rsx::apply_resolution_scale<true>(scaling,
			static_cast<u16>(saved.width), static_cast<u16>(saved.height));
		if (width != saved.width || height != saved.height)
			continue;
		const u32 row_bytes = saved.width * host_bpp;
		const u32 guest_row_bytes = saved.width * get_format_block_size_in_bytes(saved.format);
		const u64 guest_size = (saved.height - 1ull) * saved.pitch + guest_row_bytes;
		if (saved.pixels.size() != usz{row_bytes} * saved.height || saved.pitch < guest_row_bytes ||
			guest_size >= umax || saved.address + guest_size > (1ull << 32) ||
			!vm::check_addr(saved.address, vm::page_readable, static_cast<u32>(guest_size)))
			continue;

		const auto* target = m_rtts.restore_color_buffer(m_surface_ops, saved.address, saved.format,
			saved.width, saved.height, saved.pitch, saved.raster, scaling);
		apply_surface_ops();
		const auto* image = surface_by_id(target->id);
		if (!image || !image->texture)
			continue;

		if (m_encoder)
			submit_commands();
		const WGPUTexelCopyTextureInfo destination{image->texture, 0, {0, 0, 0}, WGPUTextureAspect_All};
		const WGPUTexelCopyBufferLayout layout{0, row_bytes, saved.height};
		const WGPUExtent3D extent{saved.width, saved.height, 1};
		wgpuQueueWriteTexture(m_queue, &destination, saved.pixels.data(), saved.pixels.size(), &layout, &extent);
		restored++;
	}
	rsx_log.notice("WebGPU direct: restored %u of %u color buffers", restored, saved_color_buffers.size());
	saved_color_buffers.clear();
}

bool WebGPUDirectGSRender::load_color_surface(gpu_surface& surface, rsx::surface_raster_type raster_type)
{
	if (!surface.texture || surface.depth || raster_type != rsx::surface_raster_type::linear ||
		(surface.format != WGPUTextureFormat_BGRA8Unorm && surface.format != WGPUTextureFormat_RGBA8Unorm) ||
		(surface.host_format != rsx::webgpu::host_format_bgra8 && surface.host_format != rsx::webgpu::host_format_rgba8) ||
		surface.samples_x != 1 || surface.samples_y != 1 || surface.width != surface.surface_width ||
		surface.height != surface.surface_height || !surface.width || !surface.height)
		return false;

	const u32 row_bytes = surface.width * 4u;
	const u64 source_bytes = (surface.height - 1ull) * surface.pitch + row_bytes;
	if (surface.pitch < row_bytes || source_bytes >= umax || surface.address + source_bytes > (1ull << 32) ||
		!vm::check_addr(surface.address, vm::page_readable, static_cast<u32>(source_bytes)) ||
		get_tiled_memory_region(utils::address_range32::start_length(surface.address, static_cast<u32>(source_bytes))))
		return false;

	const usz bytes = usz{row_bytes} * surface.height;
	const auto* pixels = vm::get_super_ptr<const u8>(surface.address);
	m_decode_staging.resize(bytes);
	for (u32 row = 0; row < surface.height; ++row)
	{
		copy_swapped_pixels(m_decode_staging.data() + usz{row} * row_bytes,
			pixels + usz{row} * surface.pitch, surface.width);
	}

	// Queue uploads precede pending command buffers unless the older commands
	// are submitted first.
	if (m_encoder)
		submit_commands();
	const WGPUTexelCopyTextureInfo texture{surface.texture, 0, {0, 0, 0}, WGPUTextureAspect_All};
	const WGPUTexelCopyBufferLayout layout{0, row_bytes, surface.height};
	const WGPUExtent3D extent{surface.width, surface.height, 1};
	wgpuQueueWriteTexture(m_queue, &texture, m_decode_staging.data(), bytes, &layout, &extent);
	surface.write_seq = ++m_surface_write_seq;
	m_stats.texture_uploads++;
	if (++m_stats.surface_uploads == 1)
		rsx_log.notice("WebGPU direct: loaded guest color buffer (%ux%u)", surface.width, surface.height);
	return true;
}

bool WebGPUDirectGSRender::scaled_image_from_memory(const rsx::blit_src_info& src, const rsx::blit_dst_info& dst, bool)
{
	const bool local_to_local = src.dma == CELL_GCM_CONTEXT_DMA_MEMORY_FRAME_BUFFER && dst.dma == CELL_GCM_CONTEXT_DMA_MEMORY_FRAME_BUFFER;
	if (local_to_local &&
		src.format == rsx::blit_engine::transfer_source_format::a8r8g8b8 &&
		dst.format == rsx::blit_engine::transfer_destination_format::a8r8g8b8 &&
		!dst.swizzled && dst.clip_width && dst.clip_height)
	{
		const u32 src_address = src.rsx_address + src.offset_y * src.pitch + src.offset_x * 4u;
		const u32 dst_address = dst.rsx_address + (dst.offset_y + dst.clip_y) * dst.pitch + (dst.offset_x + dst.clip_x) * 4u;
		gpu_surface* src_match = nullptr;
		u32 src_x = 0, src_y = 0;
		for (auto& [id, surface] : m_surfaces)
		{
			if (surface.depth || surface.pitch != src.pitch || src_address < surface.address ||
				surface.width == 0 || surface.height == 0 || (src_match && src_match->write_seq >= surface.write_seq))
				continue;
			const u32 off = src_address - surface.address;
			const u32 col = (off % surface.pitch) / 4u;
			const u32 row = off / surface.pitch;
			if ((off & 3) || col >= surface.width || row >= surface.height)
				continue;
			src_match = &surface;
			src_x = col;
			src_y = row;
		}
		if (src_match && src_match->view)
		{
			const f32 src_w = dst.scale_x > 0.f ? std::min<f32>(static_cast<f32>(src_match->width - src_x), static_cast<f32>(dst.clip_width) / dst.scale_x) : static_cast<f32>(dst.clip_width);
			const f32 src_h = dst.scale_y > 0.f ? std::min<f32>(static_cast<f32>(src_match->height - src_y), static_cast<f32>(dst.clip_height) / dst.scale_y) : static_cast<f32>(dst.clip_height);
			const f32 u0 = static_cast<f32>(src_x) / static_cast<f32>(src_match->width);
			const f32 v0 = static_cast<f32>(src_y) / static_cast<f32>(src_match->height);
			const f32 u1 = std::min<f32>(1.f, (static_cast<f32>(src_x) + src_w) / static_cast<f32>(src_match->width));
			const f32 v1 = std::min<f32>(1.f, (static_cast<f32>(src_y) + src_h) / static_cast<f32>(src_match->height));

			WGPUTextureView dst_view = nullptr;
			WGPUTextureFormat dst_format = WGPUTextureFormat_BGRA8Unorm;
			u32 dst_x = 0, dst_y = 0, dst_w = 0, dst_h = 0;
			gpu_surface* dst_match = nullptr;
			for (auto& [id, surface] : m_surfaces)
			{
				if (surface.depth || surface.pitch != dst.pitch || dst_address < surface.address ||
					surface.width == 0 || surface.height == 0 || (dst_match && dst_match->write_seq >= surface.write_seq))
					continue;
				const u32 off = dst_address - surface.address;
				const u32 col = (off % surface.pitch) / 4u;
				const u32 row = off / surface.pitch;
				if ((off & 3) || col + dst.clip_width > surface.width || row + dst.clip_height > surface.height)
					continue;
				dst_match = &surface;
				dst_x = col;
				dst_y = row;
				dst_w = surface.width;
				dst_h = surface.height;
				dst_view = surface.view;
				dst_format = surface.format;
			}
			display_blit_target* display_target = nullptr;
			if (!dst_view)
			{
				for (u32 i = 0; i < display_buffers_count; ++i)
				{
					const auto& buf = display_buffers[i];
					if (!buf.width || !buf.height || !buf.pitch) continue;
					const u32 disp_addr = rsx::get_address(buf.offset, CELL_GCM_LOCATION_LOCAL);
					const u32 disp_end = disp_addr + buf.pitch * buf.height;
					if (dst_address >= disp_addr && dst_address < disp_end && dst.pitch == buf.pitch)
					{
						auto& target = m_display_blit_targets[disp_addr];
						if (!target.texture || target.width != buf.width || target.height != buf.height)
						{
							if (target.view) wgpuTextureViewRelease(target.view);
							if (target.texture) wgpuTextureRelease(target.texture);
							WGPUTextureDescriptor desc{};
							desc.label = sv("RPCS3 display blit target");
							desc.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
							desc.dimension = WGPUTextureDimension_2D;
							desc.size = { buf.width, buf.height, 1 };
							desc.format = WGPUTextureFormat_BGRA8Unorm;
							desc.mipLevelCount = 1;
							desc.sampleCount = 1;
							target.texture = wgpuDeviceCreateTexture(m_device, &desc);
							target.view = target.texture ? wgpuTextureCreateView(target.texture, nullptr) : nullptr;
							target.width = buf.width;
							target.height = buf.height;
							target.pitch = buf.pitch;
						}
						if (target.view)
						{
							const u32 off = dst_address - disp_addr;
							dst_x = (off % buf.pitch) / 4u;
							dst_y = off / buf.pitch;
							dst_w = buf.width;
							dst_h = buf.height;
							dst_view = target.view;
							dst_format = WGPUTextureFormat_BGRA8Unorm;
							display_target = &target;
						}
						break;
					}
				}
			}
			if (dst_view && dst_x + dst.clip_width <= dst_w && dst_y + dst.clip_height <= dst_h)
			{
				end_pass();
				const bool full_cover = dst_x == 0 && dst_y == 0 && dst.clip_width == dst_w && dst.clip_height == dst_h;
				WGPURenderPassColorAttachment attachment{};
				attachment.view = dst_view;
				attachment.depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;
				attachment.loadOp = full_cover ? WGPULoadOp_Clear : WGPULoadOp_Load;
				attachment.storeOp = WGPUStoreOp_Store;
				attachment.clearValue = WGPUColor{ 0, 0, 0, 1 };
				WGPURenderPassDescriptor pass_desc{};
				pass_desc.colorAttachmentCount = 1;
				pass_desc.colorAttachments = &attachment;
				WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(encoder(), &pass_desc);
				wgpuRenderPassEncoderSetViewport(pass, static_cast<f32>(dst_x), static_cast<f32>(dst_y),
					static_cast<f32>(dst.clip_width), static_cast<f32>(dst.clip_height), 0.f, 1.f);
				wgpuRenderPassEncoderSetScissorRect(pass, dst_x, dst_y, dst.clip_width, dst.clip_height);
				const f32 rect[8] = { u0, v0, u1, v1, 1.f };
				const u64 rect_offset = ring_allocate(m_uniform_ring, sizeof(rect), WGPUBufferUsage_Uniform, "RPCS3 RSX local blit");
				ring_write(m_uniform_ring, rect_offset, rect, sizeof(rect));
				WGPURenderPipeline pipeline = get_blit_pipeline(dst_format, false);
				std::array<WGPUBindGroupEntry, 3> entries{};
				entries[0].binding = 0; entries[0].textureView = src_match->view;
				entries[1].binding = 1; entries[1].sampler = m_nearest_sampler;
				entries[2].binding = 2; entries[2].buffer = m_uniform_ring.buffer; entries[2].offset = rect_offset; entries[2].size = sizeof(rect);
				WGPUBindGroupDescriptor group_desc{};
				group_desc.layout = m_blit_layout;
				group_desc.entryCount = 3;
				group_desc.entries = entries.data();
				WGPUBindGroup group = wgpuDeviceCreateBindGroup(m_device, &group_desc);
				wgpuRenderPassEncoderSetPipeline(pass, pipeline);
				wgpuRenderPassEncoderSetBindGroup(pass, 0, group, 0, nullptr);
				wgpuRenderPassEncoderDraw(pass, 3, 1, 0, 0);
				wgpuBindGroupRelease(group);
				wgpuRenderPassEncoderEnd(pass);
				wgpuRenderPassEncoderRelease(pass);
				const u64 seq = ++m_surface_write_seq;
				if (dst_match) dst_match->write_seq = seq;
				if (display_target) display_target->write_seq = seq;
				return true;
			}
		}
	}

	const bool download = src.dma == CELL_GCM_CONTEXT_DMA_MEMORY_FRAME_BUFFER && dst.dma == CELL_GCM_CONTEXT_DMA_MEMORY_HOST_BUFFER;
	const bool upload = src.dma == CELL_GCM_CONTEXT_DMA_MEMORY_HOST_BUFFER && dst.dma == CELL_GCM_CONTEXT_DMA_MEMORY_FRAME_BUFFER;
	if ((!download && !upload) ||
		src.format != rsx::blit_engine::transfer_source_format::a8r8g8b8 ||
		dst.format != rsx::blit_engine::transfer_destination_format::a8r8g8b8 ||
		dst.swizzled || dst.scale_x != 1.f || dst.scale_y != 1.f || dst.clip_x || dst.clip_y ||
		!dst.clip_width || !dst.clip_height || dst.clip_width > src.width || dst.clip_height > src.height ||
		((src.pitch | dst.pitch) & 3) || std::min(src.pitch, dst.pitch) < dst.clip_width * 4u)
		return false;

	const u32 src_address = src.rsx_address + src.offset_y * src.pitch + src.offset_x * 4u;
	const u32 dst_address = dst.rsx_address + dst.offset_y * dst.pitch + dst.offset_x * 4u;
	const u32 address = download ? src_address : dst_address;
	const u32 surface_pitch = download ? src.pitch : dst.pitch;
	gpu_surface* match = nullptr;
	u32 x = 0;
	u32 y = 0;
	for (auto& [id, surface] : m_surfaces)
	{
		if (surface.format != WGPUTextureFormat_BGRA8Unorm || surface.depth ||
			surface.rsx_format != static_cast<u32>(rsx::surface_color_format::a8r8g8b8) ||
			surface.pitch != surface_pitch || address < surface.address ||
			surface.width != surface.surface_width || surface.height != surface.surface_height ||
			surface.samples_x != 1 || surface.samples_y != 1 || (match && match->write_seq >= surface.write_seq))
			continue;

		const u32 offset = address - surface.address;
		const u32 column = (offset % surface.pitch) / 4;
		const u32 row = offset / surface.pitch;
		if ((offset & 3) || column + dst.clip_width > surface.width || row + dst.clip_height > surface.height)
			continue;
		match = &surface;
		x = column;
		y = row;
	}
	if (!match)
		return false;

	const u32 row_bytes = dst.clip_width * 4u;
	const u32 row_pitch = (row_bytes + 255u) & ~255u;
	const u32 dst_size = (dst.clip_height - 1) * dst.pitch + row_bytes;
	if ((dst_address & 3) || !vm::check_addr(dst_address, vm::page_writable, dst_size))
		return false;

	const WGPUTexelCopyTextureInfo texture{match->texture, 0, {x, y, 0}, WGPUTextureAspect_All};
	const WGPUExtent3D extent{dst.clip_width, dst.clip_height, 1};
	const bool capture_surface = !x && !y && match->width == mlaa_capture_width &&
		match->height == mlaa_capture_height && dst.clip_height == mlaa_capture_height;
	if (upload)
	{
		if (g_gpu_mlaa_enabled.load(std::memory_order_relaxed) &&
			g_gpu_mlaa_pending_surface == match->texture &&
			match->width == mlaa_capture_width && match->height == mlaa_capture_height)
		{
			const u32 src_end = src_address + (dst.clip_height - 1) * src.pitch + row_bytes;
			if (src_address >= g_gpu_mlaa_pending_host_base && src_end <= g_gpu_mlaa_pending_host_end)
			{
				g_gpu_mlaa_skipped_uploads++;
				if (x + dst.clip_width >= match->width && y + dst.clip_height >= match->height)
					g_gpu_mlaa_pending_surface = nullptr;
				match->write_seq = ++m_surface_write_seq;
				vm::note_write(dst_address, dst_size);
				write_barrier(dst_address, dst_size);
				return true;
			}
		}
		utils::frame_timing::phase_scope timing(utils::frame_timing::phase::blit_upload);
		const u32 src_size = (dst.clip_height - 1) * src.pitch + row_bytes;
		if ((src_address & 3) || !vm::check_addr(src_address, vm::page_readable, src_size) ||
			get_tiled_memory_region(utils::address_range32::start_length(dst_address, dst_size)))
			return false;
		if (capture_surface && src.pitch == mlaa_capture_width * 4 &&
			mlaa_capture_state.load(std::memory_order_acquire) == 2 &&
			src_address == mlaa_capture_host_address && dst_address == mlaa_capture_surface_address &&
			vm::check_addr(src_address, vm::page_readable, mlaa_capture_bytes))
		{
			if (mlaa_capture_sync_spu.load(std::memory_order_acquire) && !spu_web_mlaa_capture_complete())
			{
				mlaa_capture_state.store(1, std::memory_order_release);
			}
			else
			{
				copy_swapped_pixels(mlaa_capture_pixels.data() + mlaa_capture_bytes, src.pixels,
					mlaa_capture_width * mlaa_capture_height);
				if (!mlaa_verify_bundle.empty())
					rpcs3_web_direct_mlaa_compare(mlaa_capture_pixels.data(), mlaa_capture_pixels.data() + mlaa_capture_bytes,
						mlaa_comparison_json.data(), static_cast<u32>(mlaa_comparison_json.size()));
				mlaa_capture_state.store(3, std::memory_order_release);
			}
		}

		const usz bytes = usz{row_bytes} * dst.clip_height;
		if (m_decode_staging.size() < bytes)
			m_decode_staging.resize(bytes);
		for (u32 row = 0; row < dst.clip_height; ++row)
		{
			const u8* input = src.pixels + row * src.pitch;
			std::memcpy(dst.pixels + row * dst.pitch, input, row_bytes);
			copy_swapped_pixels(m_decode_staging.data() + row * row_bytes, input, dst.clip_width);
		}
		// Queue writes take effect before the next submitted encoder. Submit
		// earlier draws first so that this upload stays in the guest's order.
		if (m_encoder)
			submit_commands();
		const WGPUTexelCopyBufferLayout layout{0, row_bytes, dst.clip_height};
		wgpuQueueWriteTexture(m_queue, &texture, m_decode_staging.data(), bytes, &layout, &extent);
		match->write_seq = ++m_surface_write_seq;
		vm::note_write(dst_address, dst_size);
		write_barrier(dst_address, dst_size);
		trace_memory_transfer("WebGPU upload", src_address, src_size, dst_address, dst_size, src.pitch, dst.pitch);
		return true;
	}

	if (g_gpu_mlaa_enabled.load(std::memory_order_relaxed) &&
		match->width == mlaa_capture_width && match->height == mlaa_capture_height)
	{
		const u32 dst_end = dst_address + dst_size;
		if (g_gpu_mlaa_pending_surface == match->texture && g_gpu_mlaa_pending_seq == match->write_seq &&
			dst_address >= g_gpu_mlaa_pending_host_base && dst_end <= g_gpu_mlaa_pending_host_end)
		{
			g_gpu_mlaa_skipped_readbacks++;
			return true;
		}
		if (!x && !y && dst.clip_height == match->height && dst.clip_width >= (match->width + 1) / 2)
		{
			end_pass();
			submit_commands();
			if (rpcs3_web_direct_gpu_mlaa_encode(m_device, m_queue, match->texture, match->width, match->height))
			{
				g_gpu_mlaa_dispatches++;
				g_gpu_mlaa_skipped_readbacks++;
				g_gpu_mlaa_pending_surface = match->texture;
				g_gpu_mlaa_pending_seq = ++m_surface_write_seq;
				match->write_seq = g_gpu_mlaa_pending_seq;
				g_gpu_mlaa_pending_host_base = dst_address;
				g_gpu_mlaa_pending_host_end = dst_address + dst.pitch * match->height;
				return true;
			}
		}
	}

	auto& cache = m_surface_readback;
	const bool cached = cache.texture == match->texture && cache.write_seq == match->write_seq &&
		y >= cache.first_row && y - cache.first_row + dst.clip_height <= cache.row_count;
	// Split framebuffer blits commonly download a wide strip followed by the
	// remaining columns. Capture the full rows once while the GPU surface is current.
	const bool cache_rows = !cached && dst.clip_width >= (match->width + 1) / 2;
	if (!cached)
	{
		release_surface_readback();
		const u32 copy_width = cache_rows ? match->width : dst.clip_width;
		const u32 copy_pitch = cache_rows ? (copy_width * 4u + 255u) & ~255u : row_pitch;
		const u64 bytes = u64{copy_pitch} * dst.clip_height;
		if (!m_surface_readback_storage || wgpuBufferGetSize(m_surface_readback_storage) < bytes)
		{
			WGPUBufferDescriptor descriptor{};
			descriptor.usage = WGPUBufferUsage_CopyDst | WGPUBufferUsage_MapRead;
			descriptor.size = bytes;
			const WGPUBuffer storage = wgpuDeviceCreateBuffer(m_device, &descriptor);
			if (!storage)
				return false;
			if (m_surface_readback_storage)
				wgpuBufferRelease(m_surface_readback_storage);
			m_surface_readback_storage = storage;
		}
		const WGPUBuffer buffer = m_surface_readback_storage;

		const bool probe_readback = utils::frame_timing::readback_probe.load(std::memory_order_relaxed);
		if (probe_readback)
		{
			// Observe the queue prefix without waiting on it or changing guest-visible transfer order.
			submit_commands();
			rpcs3_web_direct_probe_readback_queue(m_queue);
		}
		end_pass();
		auto source = texture;
		source.origin.x = cache_rows ? 0 : x;
		const WGPUExtent3D copy_extent{copy_width, dst.clip_height, 1};
		WGPUTexelCopyBufferInfo target{{0, copy_pitch, dst.clip_height}, buffer};
		wgpuCommandEncoderCopyTextureToBuffer(encoder(), &source, &target, &copy_extent);
		submit(false);

		const bool mapped = [&]
		{
			utils::frame_timing::phase_scope timing(utils::frame_timing::phase::blit_readback_wait);
			std::array<double, 2> probe_us{-1, 0};
			const bool success = rpcs3_web_direct_map_readback(buffer, static_cast<double>(bytes), probe_readback ? probe_us.data() : nullptr) != 0;
			if (probe_readback && success)
			{
				using namespace utils::frame_timing;
				const auto [prior_queue, map_wait] = probe_us;
				if (prior_queue >= 0 && prior_queue <= map_wait)
				{
					add_phase_us(phase::blit_prior_queue, prior_queue);
					add_phase_us(phase::blit_copy_and_map, map_wait - prior_queue);
				}
				else
				{
					add_phase_us(phase::blit_map_unresolved_queue, map_wait);
				}
			}
			return success;
		}();
		if (!mapped)
		{
			wgpuBufferRelease(buffer);
			m_surface_readback_storage = nullptr;
			return false;
		}
		cache = {buffer, cache_rows ? match->texture : nullptr, match->write_seq, y, dst.clip_height, copy_pitch};
		if (capture_surface && copy_width == mlaa_capture_width && dst.pitch == mlaa_capture_width * 4 &&
			mlaa_capture_state.load(std::memory_order_acquire) == 1 && m_frame_serial >= mlaa_capture_first_frame)
		{
			mlaa_capture_pixels.resize(2 * mlaa_capture_bytes);
			rpcs3_web_direct_copy_readback(mlaa_capture_pixels.data(), mlaa_capture_width, mlaa_capture_height,
				copy_pitch, mlaa_capture_width * 4, 0);
			if (!mlaa_verify_bundle.empty())
				rpcs3_web_direct_mlaa_verify(m_device, match->texture);
			mlaa_capture_host_address = dst_address;
			mlaa_capture_surface_address = src_address;
			mlaa_capture_state.store(2, std::memory_order_release);
		}
	}
	const u32 offset = (cached || cache_rows) ? (y - cache.first_row) * cache.pitch + x * 4u : 0;
	{
		utils::frame_timing::phase_scope timing(utils::frame_timing::phase::blit_readback_copy);
		rpcs3_web_direct_copy_readback(dst.pixels, dst.clip_width, dst.clip_height, cache.pitch, dst.pitch, offset);
		for (u32 row = 0; row < dst.clip_height; ++row)
		{
			u8* pixels = dst.pixels + row * dst.pitch;
			copy_swapped_pixels(pixels, pixels, dst.clip_width);
		}
	}
	if (!cached && !cache_rows)
		release_surface_readback();
	vm::note_write(dst_address, dst_size);
	write_barrier(dst_address, dst_size);
	trace_memory_transfer(cached ? "WebGPU cached readback" : "WebGPU readback", src_address,
		(dst.clip_height - 1) * src.pitch + row_bytes, dst_address, dst_size, src.pitch, dst.pitch);
	return true;
}
#endif

#ifndef RPCS3_WEB_JSPI
// MLAA capture state lives in the JSPI-only block above; without JSPI no
// capture is holding SPU threads, so SPU capture is always allowed.
bool rpcs3_web_mlaa_can_capture_spu()
{
	return true;
}
#endif

void WebGPUDirectGSRender::invalidate_stream_cache()
{
	if (++m_stream_cache_generation == 0) [[unlikely]]
	{
		m_stream_cache.fill({});
		m_stream_cache_generation = 1;
	}
}

u64 WebGPUDirectGSRender::ring_allocate(ring_buffer& ring, u64 bytes, WGPUBufferUsage usage, const char* label, u64 guard_slack)
{
	const u64 align = (usage & WGPUBufferUsage_Index) ? 4ull : static_cast<u64>(uniform_alignment);
	const u64 reserved = (&ring == &m_stream_ring || &ring == &m_transient_ring) ? uniform_alignment : 0;
	const u64 needed = utils::align(bytes, align);
	const u64 required_space = std::max(needed, utils::align(guard_slack, align));
	if (!ring.buffer || ring.offset + required_space > ring.size)
	{
		// Grow: the previous buffer stays referenced by the bind groups and commands of this frame
		const u64 min_initial = &ring == &m_stream_ring ? (64ull << 20)
			: &ring == &m_transient_ring ? (16ull << 20)
			: (usage & WGPUBufferUsage_Storage) ? (32ull << 20) : (8ull << 20);
		const u64 size = std::max<u64>({ ring.size * 2, std::max(ring.offset, reserved) + required_space, min_initial });
		WGPUBufferDescriptor descriptor{};
		descriptor.label = sv(label);
		descriptor.usage = usage | WGPUBufferUsage_CopyDst;
		descriptor.size = size;
		WGPUBuffer buffer = wgpuDeviceCreateBuffer(m_device, &descriptor);
		if (ring.buffer)
		{
			m_stats.uniform_ring_grows += &ring == &m_uniform_ring;
			// The bytes staged for the previous buffer reach it before this frame's commands
			flush_ring(ring);
			m_retired_buffers.push_back(ring.buffer);
		}
		ring.buffer = buffer;
		ring.size = size;
		if (&ring == &m_stream_ring) invalidate_stream_cache();
		if (&ring == &m_uniform_ring)
		{
			m_last_fragment_buffer = nullptr;
			m_last_vertex_env_buffer = nullptr;
	m_uniform_dedup_cache.fill({});
	m_last_texture_bind_group = nullptr;
		}
		// Keep offset zero as zero-initialized storage for unused vertex streams.
		ring.offset = reserved;
		ring.uploaded = reserved;
		ring.staging.resize(size);
	}
	const u64 offset = ring.offset;
	ring.offset += needed;
	return offset;
}

void WebGPUDirectGSRender::ring_write(ring_buffer& ring, u64 offset, const void* data, usz size)
{
	std::memcpy(ring.staging.data() + offset, data, size);
}

// Send each appended range once, including when a transfer submits mid-frame.
void WebGPUDirectGSRender::flush_ring(ring_buffer& ring)
{
	const u64 begin = ring.uploaded;
	if (ring.buffer && ring.offset > begin)
	{
		const u64 end = std::min<u64>(utils::align(ring.offset, 4), ring.size);
		const u64 bytes = end - begin;
		wgpuQueueWriteBuffer(m_queue, ring.buffer, begin, ring.staging.data() + begin, bytes);
		ring.uploaded = end;
		m_stats.ring_upload_bytes += bytes;
		if (&ring == &m_stream_ring || &ring == &m_transient_ring) m_stats.stream_upload_bytes += bytes;
		if (&ring == &m_index_ring) m_stats.index_upload_bytes += bytes;
	}
}

// ---------------------------------------------------------------------------------------------
// Surface store

void WebGPUDirectGSRender::prepare_rtts(rsx::framebuffer_creation_context context)
{
	if (m_current_framebuffer_context == context && !m_graphics_state.test(rsx::rtt_config_dirty) && m_rtts_bound)
	{
		return;
	}

	m_graphics_state.clear(rsx::rtt_config_dirty | rsx::rtt_config_contested | rsx::rtt_config_valid | rsx::rtt_cache_state_dirty);
	get_framebuffer_layout(context, m_framebuffer_layout);
	if (!m_graphics_state.test(rsx::rtt_config_valid))
	{
		return;
	}
	if (m_rtts_bound && m_framebuffer_layout.ignore_change)
	{
		return;
	}

	m_rtts.prepare_render_target(m_surface_ops,
		m_framebuffer_layout.color_format, m_framebuffer_layout.depth_format,
		m_framebuffer_layout.width, m_framebuffer_layout.height,
		m_framebuffer_layout.target, m_framebuffer_layout.aa_mode, m_framebuffer_layout.raster_type,
		m_framebuffer_layout.color_addresses, m_framebuffer_layout.zeta_address,
		m_framebuffer_layout.actual_color_pitch, m_framebuffer_layout.actual_zeta_pitch,
		resolution_scaling_config);
	m_rtts.superseded_surfaces.clear();
	m_rtts.orphaned_surfaces.clear();
	m_current_framebuffer_context = context;
	m_rtts_bound = true;
	m_rtt_config_seq++;
}

u32 WebGPUDirectGSRender::read_barrier_sampled_surfaces()
{
	u32 rtt_overlap_mask = 0;
	for (u32 i = 0; i < rsx::limits::fragment_textures_count; ++i)
	{
		if (!(current_fp_metadata.referenced_textures_mask & (1u << i))) continue;
		const auto& entry = m_slot_texture_cache[i];
		const u32* raw_regs = &rsx::method_registers.registers[NV4097_SET_TEXTURE_OFFSET + i * 8];
		const u32 ctrl3 = rsx::method_registers.registers[NV4097_SET_TEXTURE_CONTROL3 + i];
		if (!entry.overlaps_rtt && entry.frame_serial == m_frame_serial && entry.rtt_config_seq == m_rtt_config_seq
			&& entry.control3 == ctrl3 && std::memcmp(entry.regs.data(), raw_regs, 32) == 0)
		{
			continue;
		}
		const auto& tex = rsx::method_registers.fragment_textures[i];
		if (!tex.enabled()) continue;
		const u32 address = rsx::get_address(tex.offset(), tex.location());
		const u32 length = std::max<u32>(static_cast<u32>(get_texture_size(tex)), 1);
		m_rtts.for_each_overlapping(rsx::address_range32::start_length(address, length), [&](rsx::webgpu::render_target* surface)
		{
			rtt_overlap_mask |= (1u << i);
			surface->read_barrier(m_surface_ops);
		});
	}
	return rtt_overlap_mask;
}

WebGPUDirectGSRender::gpu_surface* WebGPUDirectGSRender::surface_by_id(u32 id)
{
	const auto found = m_surfaces.find(id);
	return found == m_surfaces.end() ? nullptr : &found->second;
}

void WebGPUDirectGSRender::erase_surface(gpu_surface& surface)
{
	end_pass();
	// vk::render_target::clear_memory: color (0, 0, 0, 1), depth 1.0
	WGPURenderPassColorAttachment color{};
	WGPURenderPassDepthStencilAttachment depth{};
	WGPURenderPassDescriptor descriptor{};
	if (surface.depth)
	{
		depth.view = surface.view;
		depth.depthLoadOp = WGPULoadOp_Clear;
		depth.depthStoreOp = WGPUStoreOp_Store;
		depth.depthClearValue = 1.f;
		descriptor.depthStencilAttachment = &depth;
	}
	else
	{
		color.view = surface.view;
		color.depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;
		color.loadOp = WGPULoadOp_Clear;
		color.storeOp = WGPUStoreOp_Store;
		color.clearValue = WGPUColor{ 0, 0, 0, 1 };
		descriptor.colorAttachmentCount = 1;
		descriptor.colorAttachments = &color;
	}
	WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(encoder(), &descriptor);
	wgpuRenderPassEncoderEnd(pass);
	wgpuRenderPassEncoderRelease(pass);
	surface.write_seq = ++m_surface_write_seq;
}

void WebGPUDirectGSRender::copy_surface(gpu_surface& source, gpu_surface& target, u32 sx1, u32 sy1, u32 sx2, u32 sy2, u32 dx1, u32 dy1, u32 dx2, u32 dy2)
{
	end_pass();
	sx1 = std::min(sx1, source.width); sx2 = std::min(sx2, source.width);
	sy1 = std::min(sy1, source.height); sy2 = std::min(sy2, source.height);
	dx1 = std::min(dx1, target.width); dx2 = std::min(dx2, target.width);
	dy1 = std::min(dy1, target.height); dy2 = std::min(dy2, target.height);
	if (sx2 <= sx1 || sy2 <= sy1 || dx2 <= dx1 || dy2 <= dy1) return;
	const u32 sw = sx2 - sx1, sh = sy2 - sy1, dw = dx2 - dx1, dh = dy2 - dy1;

	if (sw == dw && sh == dh)
	{
		WGPUTexelCopyTextureInfo src{ source.texture, 0, { sx1, sy1, 0 }, WGPUTextureAspect_All };
		WGPUTexelCopyTextureInfo dst{ target.texture, 0, { dx1, dy1, 0 }, WGPUTextureAspect_All };
		WGPUExtent3D extent{ dw, dh, 1 };
		wgpuCommandEncoderCopyTextureToTexture(encoder(), &src, &dst, &extent);
		target.write_seq = ++m_surface_write_seq;
		return;
	}

	// vk::blitter::scale_image with nearest filtering
	const bool depth = target.depth;
	const u64 rect_size = depth ? 16 : 32;
	const u64 rect_offset = ring_allocate(m_uniform_ring, rect_size, WGPUBufferUsage_Uniform, "RPCS3 RSX uniforms");
	f32 rect[8] = {0.f, 0.f, 0.f, 0.f, 1.f};
	if (depth)
	{
		rect[0] = static_cast<f32>(sx1); rect[1] = static_cast<f32>(sy1); rect[2] = static_cast<f32>(sx2); rect[3] = static_cast<f32>(sy2);
	}
	else
	{
		rect[0] = static_cast<f32>(sx1) / source.width; rect[1] = static_cast<f32>(sy1) / source.height;
		rect[2] = static_cast<f32>(sx2) / source.width; rect[3] = static_cast<f32>(sy2) / source.height;
	}
	ring_write(m_uniform_ring, rect_offset, rect, rect_size);

	WGPURenderPipeline pipeline = get_blit_pipeline(target.format, depth);
	WGPURenderPassColorAttachment color{};
	WGPURenderPassDepthStencilAttachment depth_attachment{};
	WGPURenderPassDescriptor descriptor{};
	if (depth)
	{
		depth_attachment.view = target.view;
		depth_attachment.depthLoadOp = WGPULoadOp_Load;
		depth_attachment.depthStoreOp = WGPUStoreOp_Store;
		descriptor.depthStencilAttachment = &depth_attachment;
	}
	else
	{
		color.view = target.view;
		color.depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;
		color.loadOp = WGPULoadOp_Load;
		color.storeOp = WGPUStoreOp_Store;
		descriptor.colorAttachmentCount = 1;
		descriptor.colorAttachments = &color;
	}
	WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(encoder(), &descriptor);
	wgpuRenderPassEncoderSetPipeline(pass, pipeline);
	wgpuRenderPassEncoderSetViewport(pass, static_cast<f32>(dx1), static_cast<f32>(dy1), static_cast<f32>(dw), static_cast<f32>(dh), 0.f, 1.f);
	wgpuRenderPassEncoderSetScissorRect(pass, dx1, dy1, dw, dh);
	std::array<WGPUBindGroupEntry, 3> entries{};
	entries[0].binding = 0; entries[0].textureView = source.view;
	entries[1].binding = 1; entries[1].sampler = m_nearest_sampler;
	entries[2].binding = 2; entries[2].buffer = m_uniform_ring.buffer; entries[2].offset = rect_offset; entries[2].size = rect_size;
	WGPUBindGroupDescriptor group_descriptor{};
	group_descriptor.layout = depth ? m_depth_blit_layout : m_blit_layout;
	if (depth)
	{
		entries[1] = entries[2];
		group_descriptor.entryCount = 2;
	}
	else
	{
		group_descriptor.entryCount = 3;
	}
	group_descriptor.entries = entries.data();
	WGPUBindGroup group = wgpuDeviceCreateBindGroup(m_device, &group_descriptor);
	wgpuRenderPassEncoderSetBindGroup(pass, 0, group, 0, nullptr);
	wgpuRenderPassEncoderDraw(pass, 3, 1, 0, 0);
	wgpuRenderPassEncoderEnd(pass);
	wgpuRenderPassEncoderRelease(pass);
	wgpuBindGroupRelease(group);
	target.write_seq = ++m_surface_write_seq;
}

void WebGPUDirectGSRender::apply_surface_ops()
{
	replay_command_list();
	for (const auto& op : m_surface_ops.ops)
	{
		m_stats.surface_ops++;
		switch (static_cast<rsx::webgpu::surface_op_kind>(op.kind))
		{
		case rsx::webgpu::surface_op_kind::create:
		{
			const WGPUTextureFormat format = surface_texture_format(op.host_format);
			if (format == WGPUTextureFormat_Undefined)
			{
				rsx_log.error("WebGPU direct: surface host format 0x%x is not translated", op.host_format);
				m_stats.unsupported++;
				break;
			}
			gpu_surface surface{};
			surface.format = format;
			surface.width = op.image_width;
			surface.height = op.image_height;
			surface.depth = op.is_depth != 0;
			surface.host_format = op.host_format;
			surface.surface_width = op.image_width;
			surface.surface_height = op.image_height;
			WGPUTextureDescriptor descriptor{};
			const std::string label = fmt::format("RPCS3 RSX %s surface #%u", surface.depth ? "depth" : "color", op.id);
			descriptor.label = sv(label);
			descriptor.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopySrc | WGPUTextureUsage_CopyDst;
			descriptor.dimension = WGPUTextureDimension_2D;
			descriptor.size = { op.image_width, op.image_height, 1 };
			descriptor.format = format;
			descriptor.mipLevelCount = 1;
			descriptor.sampleCount = 1;
			surface.texture = wgpuDeviceCreateTexture(m_device, &descriptor);
			surface.view = wgpuTextureCreateView(surface.texture, nullptr);
			surface.write_seq = ++m_surface_write_seq;
			if (auto existing = surface_by_id(op.id))
			{
				release_surface_copies(*existing);
				m_retired_views.push_back(existing->view);
				m_retired_textures.push_back(existing->texture);
			}
			m_surfaces[op.id] = surface;
			break;
		}
		case rsx::webgpu::surface_op_kind::describe:
		{
			if (auto surface = surface_by_id(op.id))
			{
				surface->surface_width = op.surface_width;
				surface->surface_height = op.surface_height;
				surface->samples_x = op.samples_x;
				surface->samples_y = op.samples_y;
				surface->address = op.address;
				surface->pitch = op.pitch;
				surface->rsx_format = op.rsx_format;
			}
			break;
		}
		case rsx::webgpu::surface_op_kind::destroy:
		{
			if (auto surface = surface_by_id(op.id))
			{
				end_pass();
				release_surface_copies(*surface);
				m_retired_views.push_back(surface->view);
				m_retired_textures.push_back(surface->texture);
				m_surfaces.erase(op.id);
			}
			break;
		}
		case rsx::webgpu::surface_op_kind::erase:
		{
			if (auto surface = surface_by_id(op.id)) erase_surface(*surface);
			break;
		}
		case rsx::webgpu::surface_op_kind::copy_scaled:
		{
			auto source = surface_by_id(op.src_id);
			auto target = surface_by_id(op.id);
			if (!source || !target) break;
			if (op.rsx_format == 1 || source->format != target->format || source == target)
			{
				// Typeless (format cast) transfers are not translated yet
				m_stats.unsupported++;
				break;
			}
			copy_surface(*source, *target, op.src_x1, op.src_y1, op.src_x2, op.src_y2, op.dst_x1, op.dst_y1, op.dst_x2, op.dst_y2);
			break;
		}
		case rsx::webgpu::surface_op_kind::load_memory:
#ifdef RPCS3_WEB_JSPI
			if (auto surface = surface_by_id(op.id);
				surface && load_color_surface(*surface, static_cast<rsx::surface_raster_type>(op.raster_type)))
				break;
#endif
			m_stats.unsupported++;
			break;
		default:
			break;
		}
	}
	m_surface_ops.ops.clear();
}

WebGPUDirectGSRender::targets WebGPUDirectGSRender::bound_targets()
{
	targets result;
	u32 output_index = 0;
	for (u8 index : rsx::utility::get_rtt_indexes(m_framebuffer_layout.target))
	{
		const u32 shader_output = output_index++;
		if (!m_framebuffer_layout.color_write_enabled[index]) continue;
		const auto& bound = m_rtts.m_bound_render_targets[index];
		if (!bound.second || bound.first != m_framebuffer_layout.color_addresses[index]) continue;
		if (auto surface = surface_by_id(bound.second->id))
		{
			result.key.colors[result.colors.size()] = bound.second->id;
			result.formats.colors[result.colors.size()] = surface->format;
			result.color_output_map |= shader_output << (result.colors.size() * 2);
			result.colors.push_back(surface);
		}
	}
	if (const auto& bound = m_rtts.m_bound_depth_stencil; bound.second && bound.first == m_framebuffer_layout.zeta_address)
	{
		if (auto surface = surface_by_id(bound.second->id))
		{
			result.depth = surface;
			result.key.depth = bound.second->id;
			result.formats.depth = surface->format;
		}
	}
	return result;
}

// ---------------------------------------------------------------------------------------------
// Programs, pipelines, samplers, textures

WebGPUDirectGSRender::gpu_program& WebGPUDirectGSRender::get_program(const program_key& key, const std::array<sampled_texture, 16>& textures)
{
	if (m_last_program && key == m_last_program_key)
	{
		return *m_last_program;
	}
	if (const auto found = m_programs.find(key); found != m_programs.end())
	{
		m_last_program_key = key;
		m_last_program = &found->second;
		return found->second;
	}

	gpu_program program{};
	std::array<u32, 16> dims{};
	for (u32 slot = 0; slot < 16; slot++) dims[slot] = key.dimensions[slot];

	// The translator takes the non-default swizzles as "slot=rgba;" pairs
	std::string swizzles;
	for (u32 slot = 0; slot < 16; slot++)
	{
		if (!(current_fp_metadata.referenced_textures_mask & (1u << slot))) continue;
		const auto& swizzle = textures[slot].swizzle;
		if (swizzle == std::array<char, 4>{ 'r', 'g', 'b', 'a' }) continue;
		fmt::append(swizzles, "%u=%c%c%c%c;", slot, swizzle[0], swizzle[1], swizzle[2], swizzle[3]);
	}
	const u32 color_target_count = key.target_count;
	const u32 alpha_func = key.alpha_func;
	const u64 t_tr0 = get_system_time();
	char* translated = rpcs3_web_direct_translate(
		reinterpret_cast<const u8*>(current_vertex_program.data.data()), static_cast<u32>(current_vertex_program.data.size() * sizeof(u32)),
		current_vertex_program.entry, current_vertex_program.ctrl, rsx::method_registers.vertex_attrib_output_mask(),
		static_cast<const u8*>(current_fragment_program.get_data()), current_fragment_program.ucode_length, rsx::method_registers.shader_control(),
		dims.data(), swizzles.c_str(), color_target_count, alpha_func, key.color_output_map);
	m_stats.translate_us += get_system_time() - t_tr0;
	std::string text = translated ? translated : "error\ntranslator returned null";
	std::free(translated);

	const usz newline = text.find('\n');
	const std::string header = text.substr(0, newline);
	if (header == "error" || newline == std::string::npos)
	{
		const std::string err = text.substr(std::min(newline + 1, text.size()), 400);
		rsx_log.error("WebGPU direct: program translation failed: %s", err);
		std::fprintf(stderr, "RPCS3 Web RSX translate FAIL: %s\n", err.c_str());
		m_stats.translation_failures++;
		return m_programs.emplace(key, program).first->second;
	}
	const std::string code = text.substr(newline + 1);

	// header: slots=..;dims=..;constants=N;inputs=..
	auto field = [&](const std::string& name) -> std::string
	{
		const usz start = header.find(name + "=");
		if (start == std::string::npos) return {};
		const usz end = header.find(';', start);
		return header.substr(start + name.size() + 1, end == std::string::npos ? std::string::npos : end - start - name.size() - 1);
	};
	auto parse_list = [](const std::string& list)
	{
		std::vector<u32> values;
		usz position = 0;
		while (position < list.size())
		{
			const usz comma = list.find(',', position);
			const std::string item = list.substr(position, comma == std::string::npos ? std::string::npos : comma - position);
			if (!item.empty()) values.push_back(static_cast<u32>(std::stoul(item)));
			if (comma == std::string::npos) break;
			position = comma + 1;
		}
		return values;
	};
	program.texture_slots = parse_list(field("slots"));
	const auto slot_dims = parse_list(field("dims"));
	for (usz i = 0; i < program.texture_slots.size() && i < slot_dims.size(); i++)
	{
		program.texture_dimensions[program.texture_slots[i]] = static_cast<u8>(slot_dims[i]);
	}
	if (std::stoul(field("constants").empty() ? "0" : field("constants")))
	{
		// Inline values change per draw, but their positions are shader metadata.
		// The program hash ignores the values while retaining instruction layout.
		program.constant_offsets = rsx::webgpu::fragment_inline_constant_offsets(
			current_fragment_program.get_data(), current_fragment_program.ucode_length);
		if (program.constant_offsets.size() > fragment_constant_slots)
			program.constant_offsets.resize(fragment_constant_slots);
	}
	const auto vconst_str = field("vconstants");
	program.vertex_constant_count = vconst_str.empty() ? 468u : std::min<u32>(468u, static_cast<u32>(std::stoul(vconst_str)));

	WGPUShaderSourceWGSL source{};
	source.chain.sType = WGPUSType_ShaderSourceWGSL;
	source.code = sv(code);
	WGPUShaderModuleDescriptor module_descriptor{};
	module_descriptor.nextInChain = &source.chain;
	module_descriptor.label = sv("RPCS3 translated RSX program");
	const u64 t_sm0 = get_system_time();
	program.module = wgpuDeviceCreateShaderModule(m_device, &module_descriptor);
	m_stats.shader_module_us += get_system_time() - t_sm0;

	std::vector<WGPUBindGroupLayoutEntry> entries;
	auto buffer_entry = [&](u32 binding, WGPUShaderStage stage, WGPUBufferBindingType type)
	{
		WGPUBindGroupLayoutEntry entry{};
		entry.binding = binding;
		entry.visibility = stage;
		entry.buffer.type = type;
		entry.buffer.hasDynamicOffset = m_bind_cache_enabled;
		entries.push_back(entry);
	};
	if (m_bind_cache_enabled)
	{
		buffer_entry(31, WGPUShaderStage_Vertex, WGPUBufferBindingType_Uniform);
	}
	buffer_entry(32, WGPUShaderStage_Vertex, WGPUBufferBindingType_Uniform);
	buffer_entry(34, WGPUShaderStage_Vertex, WGPUBufferBindingType_ReadOnlyStorage);
	buffer_entry(35, WGPUShaderStage_Vertex, WGPUBufferBindingType_ReadOnlyStorage);
	buffer_entry(33, WGPUShaderStage_Fragment, WGPUBufferBindingType_Uniform);
	if (m_bind_cache_enabled)
	{
		// All translated draw programs share the same five buffer bindings.
		if (!m_draw_buffer_layout)
		{
			WGPUBindGroupLayoutDescriptor descriptor{};
			descriptor.entryCount = entries.size();
			descriptor.entries = entries.data();
			m_draw_buffer_layout = wgpuDeviceCreateBindGroupLayout(m_device, &descriptor);
		}
		entries.clear();
	}
	static const WGPUTextureViewDimension view_dimensions[4] = { WGPUTextureViewDimension_1D, WGPUTextureViewDimension_2D, WGPUTextureViewDimension_Cube, WGPUTextureViewDimension_3D };
	for (u32 slot : program.texture_slots)
	{
		WGPUBindGroupLayoutEntry texture{};
		texture.binding = slot * 2;
		texture.visibility = WGPUShaderStage_Fragment;
		texture.texture.sampleType = WGPUTextureSampleType_Float;
		texture.texture.viewDimension = view_dimensions[program.texture_dimensions[slot] & 3];
		entries.push_back(texture);
		WGPUBindGroupLayoutEntry sampler{};
		sampler.binding = slot * 2 + 1;
		sampler.visibility = WGPUShaderStage_Fragment;
		sampler.sampler.type = WGPUSamplerBindingType_Filtering;
		entries.push_back(sampler);
	}
	WGPUBindGroupLayoutDescriptor layout_descriptor{};
	layout_descriptor.entryCount = entries.size();
	layout_descriptor.entries = entries.data();
	program.bind_group_layout = wgpuDeviceCreateBindGroupLayout(m_device, &layout_descriptor);
	WGPUPipelineLayoutDescriptor pipeline_layout_descriptor{};
	const std::array<WGPUBindGroupLayout, 2> layouts{program.bind_group_layout, m_draw_buffer_layout};
	pipeline_layout_descriptor.bindGroupLayoutCount = m_bind_cache_enabled ? 2 : 1;
	pipeline_layout_descriptor.bindGroupLayouts = layouts.data();
	program.pipeline_layout = wgpuDeviceCreatePipelineLayout(m_device, &pipeline_layout_descriptor);
	program.valid = true;
	m_stats.programs++;
	if (key.color_output_map != (0xe4u & ((1u << (key.target_count * 2)) - 1)))
		m_stats.remapped_color_programs++;
	auto& inserted = m_programs.emplace(key, program).first->second;
	m_last_program_key = key;
	m_last_program = &inserted;
	return inserted;
}

WGPURenderPipeline WebGPUDirectGSRender::get_pipeline(const pipeline_key& key, const gpu_program& program, const targets& targets,
	WGPUPrimitiveTopology topology, WGPUIndexFormat strip_index_format, const rsx::webgpu::resolved_state_packet& state)
{
	if (m_last_pipeline && key == m_last_pipeline_key)
	{
		return m_last_pipeline;
	}
	if (const auto found = m_pipelines.find(key); found != m_pipelines.end())
	{
		m_last_pipeline_key = key;
		m_last_pipeline = found->second;
		return found->second;
	}

	std::array<WGPUColorTargetState, 4> color_targets{};
	std::array<WGPUBlendState, 4> blends{};
	for (usz i = 0; i < targets.colors.size(); i++)
	{
		color_targets[i].format = targets.colors[i]->format;
		const u32 output = (targets.color_output_map >> (i * 2)) & 3;
		const u32 mask = state.color_write_mask[output];
		color_targets[i].writeMask = (mask & 1 ? WGPUColorWriteMask_Red : 0) | (mask & 2 ? WGPUColorWriteMask_Green : 0) |
			(mask & 4 ? WGPUColorWriteMask_Blue : 0) | (mask & 8 ? WGPUColorWriteMask_Alpha : 0);
		if (state.blend_enabled_mask & (1u << output))
		{
			blends[i].color = { blend_operation(state.blend_equation_rgb), blend_factor(state.blend_sfactor_rgb), blend_factor(state.blend_dfactor_rgb) };
			blends[i].alpha = { blend_operation(state.blend_equation_a), blend_factor(state.blend_sfactor_a), blend_factor(state.blend_dfactor_a) };
			color_targets[i].blend = &blends[i];
		}
	}
	WGPUFragmentState fragment{};
	fragment.module = program.module;
	fragment.entryPoint = sv("fragment_main");
	fragment.targetCount = targets.colors.size();
	fragment.targets = color_targets.data();

	WGPUDepthStencilState depth{};
	if (targets.depth)
	{
		depth.format = targets.depth->format;
		// Like RPCS3's Vulkan backend: depth write is meaningless without depth test
		const bool test = state.depth_test_enabled != 0;
		depth.depthWriteEnabled = (test && state.depth_write_enabled) ? WGPUOptionalBool_True : WGPUOptionalBool_False;
		depth.depthCompare = test ? compare_function(state.depth_func) : WGPUCompareFunction_Always;
		depth.stencilFront = { WGPUCompareFunction_Always, WGPUStencilOperation_Keep, WGPUStencilOperation_Keep, WGPUStencilOperation_Keep };
		depth.stencilBack = depth.stencilFront;
	}

	WGPURenderPipelineDescriptor descriptor{};
	descriptor.label = sv("RPCS3 RSX pipeline");
	descriptor.layout = program.pipeline_layout;
	descriptor.vertex.module = program.module;
	descriptor.vertex.entryPoint = sv("vertex_main");
	descriptor.primitive.topology = topology;
	descriptor.primitive.stripIndexFormat = strip_index_format;
	descriptor.primitive.frontFace = state.front_face_mode == 0x0901 ? WGPUFrontFace_CW : WGPUFrontFace_CCW;
	descriptor.primitive.cullMode = !state.cull_face_enabled ? WGPUCullMode_None : state.cull_face_mode == 0x0404 ? WGPUCullMode_Front : WGPUCullMode_Back;
	descriptor.multisample.count = 1;
	descriptor.multisample.mask = 0xffffffff;
	descriptor.depthStencil = targets.depth ? &depth : nullptr;
	descriptor.fragment = &fragment;
	const u64 t_pl0 = get_system_time();
	WGPURenderPipeline pipeline = wgpuDeviceCreateRenderPipeline(m_device, &descriptor);
	m_stats.pipeline_create_us += get_system_time() - t_pl0;
	m_stats.pipelines++;
	m_pipelines.emplace(key, pipeline);
	m_last_pipeline_key = key;
	m_last_pipeline = pipeline;
	return pipeline;
}

WGPUSampler WebGPUDirectGSRender::get_sampler(u32 address_modes, u32 filter_modes, u32 mip_count)
{
	const u64 key = (static_cast<u64>(address_modes) << 32) | (static_cast<u64>(filter_modes & 0xffff) << 8) | (mip_count & 0xff);
	if (const auto found = m_samplers.find(key); found != m_samplers.end()) return found->second;
	auto address_mode = [](u32 value) { return value == 1 ? WGPUAddressMode_Repeat : value == 2 ? WGPUAddressMode_MirrorRepeat : WGPUAddressMode_ClampToEdge; };
	const u32 min_filter = filter_modes & 0xff;
	const u32 mag_filter = (filter_modes >> 8) & 0xff;
	// CELL_GCM_TEXTURE_NEAREST/LINEAR sample the base level only; *_NEAREST_NEAREST/LINEAR_NEAREST
	// pick a level, *_NEAREST_LINEAR/LINEAR_LINEAR blend two levels.
	const bool mipmapped = min_filter >= 3 && min_filter <= 6;
	WGPUSamplerDescriptor descriptor{};
	descriptor.addressModeU = address_mode(address_modes & 0xff);
	descriptor.addressModeV = address_mode((address_modes >> 8) & 0xff);
	descriptor.addressModeW = address_mode((address_modes >> 16) & 0xff);
	descriptor.magFilter = mag_filter == 1 ? WGPUFilterMode_Nearest : WGPUFilterMode_Linear;
	descriptor.minFilter = (min_filter == 1 || min_filter == 3 || min_filter == 5) ? WGPUFilterMode_Nearest : WGPUFilterMode_Linear;
	descriptor.mipmapFilter = (min_filter == 5 || min_filter == 6) ? WGPUMipmapFilterMode_Linear : WGPUMipmapFilterMode_Nearest;
	descriptor.lodMinClamp = 0.f;
	descriptor.lodMaxClamp = mipmapped ? static_cast<f32>(std::max<u32>(mip_count, 1) - 1) : 0.f;
	descriptor.maxAnisotropy = 1;
	WGPUSampler sampler = wgpuDeviceCreateSampler(m_device, &descriptor);
	m_samplers.emplace(key, sampler);
	return sampler;
}

WGPUTextureView WebGPUDirectGSRender::null_texture_view(u8 dimension)
{
	dimension &= 3;
	if (m_null_views[dimension]) return m_null_views[dimension];
	const bool cube = dimension == 2;
	WGPUTextureDescriptor descriptor{};
	descriptor.label = sv("RPCS3 RSX null texture");
	descriptor.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
	descriptor.dimension = dimension == 3 ? WGPUTextureDimension_3D : dimension == 0 ? WGPUTextureDimension_1D : WGPUTextureDimension_2D;
	descriptor.size = { 4, dimension == 0 ? 1u : 4u, cube ? 6u : 1u };
	descriptor.format = WGPUTextureFormat_RGBA8Unorm;
	descriptor.mipLevelCount = 1;
	descriptor.sampleCount = 1;
	WGPUTexture texture = wgpuDeviceCreateTexture(m_device, &descriptor);
	std::array<u8, 4 * 4 * 4 * 6> zeros{};
	WGPUTexelCopyTextureInfo destination{ texture, 0, { 0, 0, 0 }, WGPUTextureAspect_All };
	WGPUTexelCopyBufferLayout layout{ 0, 16, dimension == 0 ? 1u : 4u };
	WGPUExtent3D extent = descriptor.size;
	wgpuQueueWriteTexture(m_queue, &destination, zeros.data(), zeros.size(), &layout, &extent);
	WGPUTextureViewDescriptor view_descriptor{};
	static const WGPUTextureViewDimension view_dimensions[4] = { WGPUTextureViewDimension_1D, WGPUTextureViewDimension_2D, WGPUTextureViewDimension_Cube, WGPUTextureViewDimension_3D };
	view_descriptor.dimension = view_dimensions[dimension];
	view_descriptor.format = WGPUTextureFormat_RGBA8Unorm;
	view_descriptor.mipLevelCount = 1;
	view_descriptor.arrayLayerCount = cube ? 6 : 1;
	view_descriptor.aspect = WGPUTextureAspect_All;
	m_null_views[dimension] = wgpuTextureCreateView(texture, &view_descriptor);
	return m_null_views[dimension];
}

WGPUSampler WebGPUDirectGSRender::null_sampler()
{
	if (!m_null_sampler)
	{
		WGPUSamplerDescriptor descriptor{};
		descriptor.addressModeU = descriptor.addressModeV = descriptor.addressModeW = WGPUAddressMode_ClampToEdge;
		descriptor.magFilter = descriptor.minFilter = WGPUFilterMode_Nearest;
		descriptor.mipmapFilter = WGPUMipmapFilterMode_Nearest;
		descriptor.lodMaxClamp = 32.f;
		descriptor.maxAnisotropy = 1;
		m_null_sampler = wgpuDeviceCreateSampler(m_device, &descriptor);
	}
	return m_null_sampler;
}

WGPURenderPipeline WebGPUDirectGSRender::get_clear_pipeline(const targets& targets, u32 write_mask, bool depth_write)
{
	const clear_pipeline_key key{ targets.formats, write_mask, depth_write ? 1u : 0u };
	if (const auto found = m_clear_pipelines.find(key); found != m_clear_pipelines.end()) return found->second;

	const usz count = std::max<usz>(1, targets.colors.size());
	std::string code = clear_wgsl;
	code += "struct ClearFragment {";
	for (usz i = 0; i < count; i++) code += fmt::format(" @location(%d) color%d: vec4f,", i, i);
	if (targets.depth) code += " @builtin(frag_depth) depth: f32";
	code += " };\n@fragment fn fragment_main() -> ClearFragment {\n  var out: ClearFragment;\n";
	for (usz i = 0; i < count; i++) code += fmt::format("  out.color%d = rsxClear.color;\n", i);
	if (targets.depth) code += "  out.depth = rsxClear.depth;\n";
	code += "  return out;\n}\n";

	WGPUShaderSourceWGSL source{};
	source.chain.sType = WGPUSType_ShaderSourceWGSL;
	source.code = sv(code);
	WGPUShaderModuleDescriptor module_descriptor{};
	module_descriptor.nextInChain = &source.chain;
	WGPUShaderModule module = wgpuDeviceCreateShaderModule(m_device, &module_descriptor);

	if (!m_clear_layout)
	{
		WGPUBindGroupLayoutEntry entry{};
		entry.binding = 0;
		entry.visibility = WGPUShaderStage_Vertex | WGPUShaderStage_Fragment;
		entry.buffer.type = WGPUBufferBindingType_Uniform;
		entry.buffer.minBindingSize = 32;
		WGPUBindGroupLayoutDescriptor descriptor{};
		descriptor.entryCount = 1;
		descriptor.entries = &entry;
		m_clear_layout = wgpuDeviceCreateBindGroupLayout(m_device, &descriptor);
	}
	WGPUPipelineLayoutDescriptor layout_descriptor{};
	layout_descriptor.bindGroupLayoutCount = 1;
	layout_descriptor.bindGroupLayouts = &m_clear_layout;
	WGPUPipelineLayout layout = wgpuDeviceCreatePipelineLayout(m_device, &layout_descriptor);

	std::array<WGPUColorTargetState, 4> color_targets{};
	for (usz i = 0; i < targets.colors.size(); i++)
	{
		color_targets[i].format = targets.colors[i]->format;
		color_targets[i].writeMask = write_mask;
	}
	WGPUFragmentState fragment{};
	fragment.module = module;
	fragment.entryPoint = sv("fragment_main");
	fragment.targetCount = targets.colors.size();
	fragment.targets = color_targets.data();
	WGPUDepthStencilState depth{};
	if (targets.depth)
	{
		depth.format = targets.depth->format;
		depth.depthWriteEnabled = depth_write ? WGPUOptionalBool_True : WGPUOptionalBool_False;
		depth.depthCompare = WGPUCompareFunction_Always;
		depth.stencilFront = { WGPUCompareFunction_Always, WGPUStencilOperation_Keep, WGPUStencilOperation_Keep, WGPUStencilOperation_Keep };
		depth.stencilBack = depth.stencilFront;
	}
	WGPURenderPipelineDescriptor descriptor{};
	descriptor.label = sv("RPCS3 RSX clear");
	descriptor.layout = layout;
	descriptor.vertex.module = module;
	descriptor.vertex.entryPoint = sv("vertex_main");
	descriptor.primitive.topology = WGPUPrimitiveTopology_TriangleList;
	descriptor.primitive.cullMode = WGPUCullMode_None;
	descriptor.multisample.count = 1;
	descriptor.multisample.mask = 0xffffffff;
	descriptor.depthStencil = targets.depth ? &depth : nullptr;
	descriptor.fragment = &fragment;
	const u64 t_pl0 = get_system_time();
	WGPURenderPipeline pipeline = wgpuDeviceCreateRenderPipeline(m_device, &descriptor);
	m_stats.pipeline_create_us += get_system_time() - t_pl0;
	wgpuPipelineLayoutRelease(layout);
	wgpuShaderModuleRelease(module);
	m_clear_pipelines.emplace(key, pipeline);
	return pipeline;
}

WGPURenderPipeline WebGPUDirectGSRender::get_blit_pipeline(WGPUTextureFormat format, bool depth)
{
	const u32 key = (static_cast<u32>(format) << 1) | (depth ? 1u : 0u);
	if (const auto found = m_blit_pipelines.find(key); found != m_blit_pipelines.end()) return found->second;

	if (!m_nearest_sampler)
	{
		WGPUSamplerDescriptor descriptor{};
		descriptor.addressModeU = descriptor.addressModeV = descriptor.addressModeW = WGPUAddressMode_ClampToEdge;
		descriptor.magFilter = descriptor.minFilter = WGPUFilterMode_Nearest;
		descriptor.mipmapFilter = WGPUMipmapFilterMode_Nearest;
		descriptor.lodMaxClamp = 32.f;
		descriptor.maxAnisotropy = 1;
		m_nearest_sampler = wgpuDeviceCreateSampler(m_device, &descriptor);
	}
	if (!m_blit_layout)
	{
		std::array<WGPUBindGroupLayoutEntry, 3> entries{};
		entries[0].binding = 0; entries[0].visibility = WGPUShaderStage_Fragment; entries[0].texture.sampleType = WGPUTextureSampleType_Float; entries[0].texture.viewDimension = WGPUTextureViewDimension_2D;
		entries[1].binding = 1; entries[1].visibility = WGPUShaderStage_Fragment; entries[1].sampler.type = WGPUSamplerBindingType_Filtering;
		entries[2].binding = 2; entries[2].visibility = WGPUShaderStage_Fragment; entries[2].buffer.type = WGPUBufferBindingType_Uniform; entries[2].buffer.minBindingSize = 32;
		WGPUBindGroupLayoutDescriptor descriptor{};
		descriptor.entryCount = 3;
		descriptor.entries = entries.data();
		m_blit_layout = wgpuDeviceCreateBindGroupLayout(m_device, &descriptor);
		std::array<WGPUBindGroupLayoutEntry, 2> depth_entries{};
		depth_entries[0].binding = 0; depth_entries[0].visibility = WGPUShaderStage_Fragment; depth_entries[0].texture.sampleType = WGPUTextureSampleType_Depth; depth_entries[0].texture.viewDimension = WGPUTextureViewDimension_2D;
		depth_entries[1].binding = 2; depth_entries[1].visibility = WGPUShaderStage_Fragment; depth_entries[1].buffer.type = WGPUBufferBindingType_Uniform; depth_entries[1].buffer.minBindingSize = 16;
		WGPUBindGroupLayoutDescriptor depth_descriptor{};
		depth_descriptor.entryCount = 2;
		depth_descriptor.entries = depth_entries.data();
		m_depth_blit_layout = wgpuDeviceCreateBindGroupLayout(m_device, &depth_descriptor);
	}

	WGPUShaderSourceWGSL source{};
	source.chain.sType = WGPUSType_ShaderSourceWGSL;
	source.code = sv(depth ? depth_blit_wgsl : blit_wgsl);
	WGPUShaderModuleDescriptor module_descriptor{};
	module_descriptor.nextInChain = &source.chain;
	WGPUShaderModule module = wgpuDeviceCreateShaderModule(m_device, &module_descriptor);
	WGPUBindGroupLayout group_layout = depth ? m_depth_blit_layout : m_blit_layout;
	WGPUPipelineLayoutDescriptor layout_descriptor{};
	layout_descriptor.bindGroupLayoutCount = 1;
	layout_descriptor.bindGroupLayouts = &group_layout;
	WGPUPipelineLayout layout = wgpuDeviceCreatePipelineLayout(m_device, &layout_descriptor);

	WGPUColorTargetState color_target{};
	color_target.format = format;
	color_target.writeMask = WGPUColorWriteMask_All;
	WGPUFragmentState fragment{};
	fragment.module = module;
	fragment.entryPoint = sv("fragment_main");
	fragment.targetCount = depth ? 0 : 1;
	fragment.targets = depth ? nullptr : &color_target;
	WGPUDepthStencilState depth_state{};
	if (depth)
	{
		depth_state.format = format;
		depth_state.depthWriteEnabled = WGPUOptionalBool_True;
		depth_state.depthCompare = WGPUCompareFunction_Always;
		depth_state.stencilFront = { WGPUCompareFunction_Always, WGPUStencilOperation_Keep, WGPUStencilOperation_Keep, WGPUStencilOperation_Keep };
		depth_state.stencilBack = depth_state.stencilFront;
	}
	WGPURenderPipelineDescriptor descriptor{};
	descriptor.label = sv("RPCS3 RSX blit");
	descriptor.layout = layout;
	descriptor.vertex.module = module;
	descriptor.vertex.entryPoint = sv("vertex_main");
	descriptor.primitive.topology = WGPUPrimitiveTopology_TriangleList;
	descriptor.primitive.cullMode = WGPUCullMode_None;
	descriptor.multisample.count = 1;
	descriptor.multisample.mask = 0xffffffff;
	descriptor.depthStencil = depth ? &depth_state : nullptr;
	descriptor.fragment = &fragment;
	const u64 t_pl0 = get_system_time();
	WGPURenderPipeline pipeline = wgpuDeviceCreateRenderPipeline(m_device, &descriptor);
	m_stats.pipeline_create_us += get_system_time() - t_pl0;
	wgpuPipelineLayoutRelease(layout);
	wgpuShaderModuleRelease(module);
	m_blit_pipelines.emplace(key, pipeline);
	return pipeline;
}

WebGPUDirectGSRender::gpu_texture* WebGPUDirectGSRender::upload_texture(const rsx::fragment_texture& texture,
	const rsx::webgpu::texture_packet_record& record, u32 address, u32 size)
{
	const u32 gcm_format = record.format & ~(CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_UN);
	const WGPUTextureFormat format = texture_format(gcm_format);
	if (format == WGPUTextureFormat_Undefined || !size)
	{
		return nullptr;
	}

	// Keyed strictly by texture data identity (address, size, pixel layout/format, dimensions,
	// mips, border type). Excludes sampler/binding metadata (stage, slot, remap, unnormalized
	// flag, address/filter modes) so binding the same texture to multiple slots or with different
	// swizzles/samplers reuses a single decoded WGPUTexture.
	struct placement_key
	{
		u32 address;
		u32 size;
		u32 format;
		u32 width;
		u32 height;
		u32 depth;
		u32 pitch;
		u32 mip_count;
		u32 dimension;
		u32 border_type;
	} placement{
		address,
		size,
		gcm_format | (record.format & CELL_GCM_TEXTURE_LN),
		record.width,
		record.height,
		record.depth,
		record.pitch,
		record.mip_count,
		record.dimension,
		static_cast<u32>(texture.border_type())
	};
	const u64 key = XXH64(&placement, sizeof(placement), 0);
	const auto found = m_textures.find(key);
	if (found != m_textures.end() && found->second.last_use == m_frame_serial)
	{
		m_stats.texture_hits++;
		return &found->second;
	}
	vm::web_track_page_versions(address, size);
	const u64 version = vm::web_page_version_sum(address, size);
	vm::web_watch_write_pages(address, size);
	if (found != m_textures.end() && found->second.version == version)
	{
		found->second.last_use = m_frame_serial;
		m_stats.texture_hits++;
		return &found->second;
	}

	// Guest bytes staged contiguously, 16-byte aligned: the decoder casts spans to the block type
	// (DXT3/5 blocks are 16 bytes) and requires natural alignment of pointer and size
	m_guest_staging.resize(utils::align<usz>(size, 16) + 16);
	std::byte* guest_bytes = reinterpret_cast<std::byte*>(utils::align(reinterpret_cast<uptr>(m_guest_staging.data()), 16));
	if (!copy_guest_range(guest_bytes, address, size))
	{
		return nullptr;
	}
	const u64 content_hash = XXH64(guest_bytes, size, 0);
	bool reuse_existing = false;
	if (found != m_textures.end())
	{
		if (found->second.content_hash == content_hash)
		{
			// Unrelated data on a shared 4 KiB page changed; texture bytes are identical
			found->second.version = version;
			found->second.last_use = m_frame_serial;
			m_stats.texture_hits++;
			return &found->second;
		}
		// The guest modified the texture bytes since the upload: decode again
		m_stats.texture_invalidations++;
		if (found->second.last_use != m_frame_serial)
		{
			reuse_existing = true;
		}
		else
		{
			m_retired_views.push_back(found->second.view);
			m_retired_textures.push_back(found->second.texture);
			m_texture_bytes -= found->second.bytes;
			m_textures.erase(found);
		}
	}

	const u64 t_tex0 = get_system_time();
	const bool cube = record.dimension == 2;
	const u32 mip_count = std::max<u32>(record.mip_count, 1);
	const bool swizzled = !(record.format & CELL_GCM_TEXTURE_LN);
	const u32 block_bytes = rsx::get_format_block_size_in_bytes(gcm_format);
	const u32 block_texels = rsx::get_format_block_size_in_texel(gcm_format);
	const u32 tex_width = utils::align<u32>( std::max<u32>(record.width, 1), block_texels);
	const u32 tex_height = record.dimension == 0 ? 1u : utils::align<u32>(std::max<u32>(record.height, 1), block_texels);
	WGPUTextureDescriptor descriptor{};
	descriptor.label = sv("RPCS3 RSX texture");
	descriptor.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
	descriptor.dimension = record.dimension == 3 ? WGPUTextureDimension_3D : record.dimension == 0 ? WGPUTextureDimension_1D : WGPUTextureDimension_2D;
	descriptor.size = { tex_width, tex_height, cube ? 6u : (record.dimension == 3 ? std::max<u32>(record.depth, 1) : 1u) };
	descriptor.format = format;
	descriptor.mipLevelCount = record.dimension == 0 ? 1 : mip_count;
	descriptor.sampleCount = 1;
	gpu_texture result = reuse_existing ? found->second : gpu_texture{};
	if (reuse_existing)
	{
		m_texture_bytes -= result.bytes;
		result.bytes = 0;
	}
	else
	{
		result.texture = wgpuDeviceCreateTexture(m_device, &descriptor);
	}

	rsx::texture_uploader_capabilities caps{};
	caps.supports_byteswap = false;
	caps.supports_vtc_decoding = false;
	caps.supports_hw_deswizzle = false;
	caps.supports_zero_copy = false;
	caps.supports_dxt = true;
	caps.alignment = 256;

	u16 layout_height = record.height, layout_depth = 1;
	u8 layout_layers = 1;
	switch (record.dimension)
	{
	case 0: layout_height = 1; break;
	case 2: layout_layers = 6; break;
	case 3: layout_depth = static_cast<u16>(std::max<u32>(record.depth, 1)); break;
	default: break;
	}
	// The sparse web page table cannot hand out flat guest spans: layouts over the staged copy
	const auto layouts = rsx::get_subresources_layout(guest_bytes, gcm_format,
		static_cast<u16>(record.width), layout_height, layout_depth, layout_layers, static_cast<u16>(mip_count), record.pitch, swizzled, !texture.border_type());
	const bool linear_dxt = !swizzled && (gcm_format == CELL_GCM_TEXTURE_COMPRESSED_DXT1
		|| gcm_format == CELL_GCM_TEXTURE_COMPRESSED_DXT23
		|| gcm_format == CELL_GCM_TEXTURE_COMPRESSED_DXT45);
	for (const auto& layout : layouts)
	{
		if (layout.level >= descriptor.mipLevelCount) continue;
		const u32 row_pitch = utils::align(layout.width_in_block * block_bytes, 256u);
		const usz bytes = static_cast<usz>(row_pitch) * layout.height_in_block * std::max<u16>(layout.depth, 1);
		const void* upload_ptr = nullptr;
		if (linear_dxt && layout.depth <= 1 && layout.pitch_in_block * block_bytes == row_pitch && layout.data.size() >= bytes)
		{
			upload_ptr = layout.data.data();
		}
		else
		{
			m_decode_staging.resize(utils::align<usz>(bytes, 16) + 16);
			std::byte* staging_bytes = reinterpret_cast<std::byte*>(utils::align(reinterpret_cast<uptr>(m_decode_staging.data()), 16));
			std::span<std::byte> staging_span(staging_bytes, bytes);
			rsx::io_buffer buffer(staging_span);
			rsx::upload_texture_subresource(buffer, layout, gcm_format, swizzled, caps);
			upload_ptr = staging_bytes;
		}
		WGPUTexelCopyTextureInfo destination{ result.texture, layout.level, { 0, 0, layout.layer }, WGPUTextureAspect_All };
		WGPUTexelCopyBufferLayout data_layout{ 0, row_pitch, layout.height_in_block };
		const u32 mip_width = utils::align<u32>(std::max<u32>(tex_width >> layout.level, 1), block_texels);
		const u32 mip_height = record.dimension == 0 ? 1u : utils::align<u32>(std::max<u32>(tex_height >> layout.level, 1), block_texels);
		WGPUExtent3D extent{ std::min<u32>(mip_width, layout.width_in_block * block_texels), std::min<u32>(mip_height, layout.height_in_block * block_texels),
			record.dimension == 3 ? std::max<u32>(layout.depth, 1) : 1u };
		wgpuQueueWriteTexture(m_queue, &destination, upload_ptr, bytes, &data_layout, &extent);
		result.bytes += static_cast<u32>(bytes);
	}

	if (!reuse_existing)
	{
		static const WGPUTextureViewDimension view_dimensions[4] = { WGPUTextureViewDimension_1D, WGPUTextureViewDimension_2D, WGPUTextureViewDimension_Cube, WGPUTextureViewDimension_3D };
		WGPUTextureViewDescriptor view_descriptor{};
		view_descriptor.format = format;
		view_descriptor.dimension = view_dimensions[record.dimension & 3];
		view_descriptor.mipLevelCount = descriptor.mipLevelCount;
		view_descriptor.arrayLayerCount = cube ? 6 : 1;
		view_descriptor.aspect = WGPUTextureAspect_All;
		result.view = wgpuTextureCreateView(result.texture, &view_descriptor);
	}
	result.last_use = m_frame_serial;
	result.version = version;
	result.content_hash = content_hash;
	m_texture_bytes += result.bytes;
	m_stats.texture_uploads++;
	m_stats.texture_upload_us += get_system_time() - t_tex0;
	if (reuse_existing)
	{
		found->second = result;
		return &found->second;
	}

	// Budget: retire the least recently used uploads beyond 512 MiB
	if (m_texture_bytes > (512ull << 20))
	{
		for (auto it = m_textures.begin(); it != m_textures.end() && m_texture_bytes > (384ull << 20);)
		{
			if (it->second.last_use + 2 < m_frame_serial)
			{
				m_retired_views.push_back(it->second.view);
				m_retired_textures.push_back(it->second.texture);
				m_texture_bytes -= it->second.bytes;
				it = m_textures.erase(it);
			}
			else
			{
				++it;
			}
		}
	}
	return &m_textures.emplace(key, result).first->second;
}

WebGPUDirectGSRender::sampled_texture WebGPUDirectGSRender::resolve_texture(const rsx::fragment_texture& texture, u32 slot, bool* out_aliased)
{
	if (out_aliased) *out_aliased = false;
	sampled_texture result{};
	rsx::webgpu::texture_packet_record record{};
	u32 address = 0;
	u32 size = 0;
	if (!rsx::webgpu::describe_fragment_texture(texture, slot, record, address, size))
	{
		// A referenced but disabled sampler binds RPCS3's null image
		result.view = null_texture_view(1);
		result.sampler = null_sampler();
		result.dimension = 1;
		return result;
	}
	result.dimension = static_cast<u8>(record.dimension & 3);
	const u32 gcm_format = record.format & ~(CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_UN);

	// Render targets of the store as textures: whole surfaces, row-aligned sub-rectangles and 3D
	// slice stacks (the texture cache's surface path), before any guest-memory upload
	if ((result.dimension == 1 || result.dimension == 3) && alias_surface_texture(record, address, gcm_format, result))
	{
		if (out_aliased) *out_aliased = true;
		m_stats.surface_hits++;
		return result;
	}

	if (auto uploaded = upload_texture(texture, record, address, size))
	{
		result.view = uploaded->view;
		result.sampler = get_sampler(record.address_modes, record.filter_modes, record.mip_count);
		result.swizzle = compose_swizzle(texture_native_map(gcm_format), record.remap);
		return result;
	}

	m_stats.unsupported++;
	result.view = null_texture_view(result.dimension);
	result.sampler = null_sampler();
	return result;
}

void WebGPUDirectGSRender::release_surface_copies(gpu_surface& surface)
{
	for (auto& [key, region] : surface.regions)
	{
		m_retired_views.push_back(region.view);
		m_retired_textures.push_back(region.texture);
	}
	surface.regions.clear();
	if (surface.scratch.texture)
	{
		m_retired_views.push_back(surface.scratch.view);
		m_retired_textures.push_back(surface.scratch.texture);
		surface.scratch = {};
	}
}

bool WebGPUDirectGSRender::alias_surface_texture(const rsx::webgpu::texture_packet_record& record, u32 address, u32 gcm_format, sampled_texture& result)
{
	// vk::get_compatible_sampler_format of the texture must be the surface's image format
	const WGPUTextureFormat expected = texture_format(gcm_format);
	if (expected == WGPUTextureFormat_Undefined) return false;
	const u32 depth = record.dimension == 3 ? std::max<u32>(record.depth, 1) : 1;

	gpu_surface* hit = nullptr;
	u32 hit_id = 0;
	u32 row_offset = 0;
	m_rtts.for_each_overlapping(rsx::address_range32::start_length(address, 1), [&](rsx::webgpu::render_target* surface)
	{
		if (hit || surface->is_depth_surface()) return;
		auto image = surface_by_id(surface->id);
		if (!image || image->format != expected || !image->pitch) return;
		// texture_cache_helpers::check_framebuffer_resource compares in rsx::surface_metrics::samples
		const u32 sample_width = image->surface_width * image->samples_x;
		const u32 sample_height = image->surface_height * image->samples_y;
		const u64 span = static_cast<u64>(image->pitch) * sample_height;
		if (address < image->address || address >= image->address + span) return;
		const u32 offset = address - image->address;
		if (offset % image->pitch != 0) return;
		// rsx::pitch_compatible: a single-row texture matches any pitch, otherwise pitches must agree
		if (record.pitch && record.height != 1 && record.pitch != image->pitch) return;
		const u32 row = offset / image->pitch;
		if (record.width > sample_width || row + record.height * depth > sample_height) return;
		hit = image;
		hit_id = surface->id;
		row_offset = row;
	});
	if (!hit) return false;

	result.sampler = get_sampler(record.address_modes, record.filter_modes, 1);
	result.swizzle = compose_swizzle(surface_native_map(hit->rsx_format), record.remap);
	const bool whole = row_offset == 0 && depth == 1 && record.width == hit->surface_width * hit->samples_x && record.height == hit->surface_height * hit->samples_y;

	// A target of this very draw cannot be bound as a texture of the same pass: sample a scratch copy
	bool cyclic = false;
	for (const auto& bound : m_rtts.m_bound_render_targets)
	{
		if (bound.second && bound.second->id == hit_id) cyclic = true;
	}
	if (whole && !cyclic)
	{
		result.view = hit->view;
		return true;
	}

	if (whole)
	{
		if (hit->scratch.texture && hit->scratch.width == hit->width && hit->scratch.height == hit->height && hit->scratch.source_write_seq == hit->write_seq)
		{
			result.view = hit->scratch.view;
			return true;
		}
		end_pass();
		if (hit->scratch.texture && (hit->scratch.width != hit->width || hit->scratch.height != hit->height))
		{
			m_retired_views.push_back(hit->scratch.view);
			m_retired_textures.push_back(hit->scratch.texture);
			hit->scratch = {};
		}
		if (!hit->scratch.texture)
		{
			WGPUTextureDescriptor descriptor{};
			descriptor.label = sv("RPCS3 RSX surface scratch");
			descriptor.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
			descriptor.dimension = WGPUTextureDimension_2D;
			descriptor.size = { hit->width, hit->height, 1 };
			descriptor.format = hit->format;
			descriptor.mipLevelCount = 1;
			descriptor.sampleCount = 1;
			hit->scratch.texture = wgpuDeviceCreateTexture(m_device, &descriptor);
			hit->scratch.view = wgpuTextureCreateView(hit->scratch.texture, nullptr);
			hit->scratch.width = hit->width;
			hit->scratch.height = hit->height;
		}
		WGPUTexelCopyTextureInfo src{ hit->texture, 0, { 0, 0, 0 }, WGPUTextureAspect_All };
		WGPUTexelCopyTextureInfo dst{ hit->scratch.texture, 0, { 0, 0, 0 }, WGPUTextureAspect_All };
		WGPUExtent3D extent{ hit->width, hit->height, 1 };
		wgpuCommandEncoderCopyTextureToTexture(encoder(), &src, &dst, &extent);
		hit->scratch.source_write_seq = hit->write_seq;
		result.view = hit->scratch.view;
		return true;
	}

	// Rows and sizes are guest samples; the copy is taken in image pixels scaled like the surface
	const f32 scale_x = static_cast<f32>(hit->width) / hit->surface_width;
	const f32 scale_y = static_cast<f32>(hit->height) / hit->surface_height;
	const u32 region_width = std::max<u32>(1, static_cast<u32>(std::lround((static_cast<f32>(record.width) / hit->samples_x) * scale_x)));
	const u32 region_height = std::max<u32>(1, static_cast<u32>(std::lround((static_cast<f32>(record.height) / hit->samples_y) * scale_y)));
	const u32 region_row = static_cast<u32>(std::lround((static_cast<f32>(row_offset) / hit->samples_y) * scale_y));
	const u64 key = (static_cast<u64>(row_offset) << 48) | (static_cast<u64>(record.width) << 32) | (static_cast<u64>(record.height) << 16) | (depth & 0xffffu);
	auto& region = hit->regions[key];
	if (region.texture && region.width == region_width && region.height == region_height && region.depth == depth && region.row == region_row && region.source_write_seq == hit->write_seq)
	{
		result.view = region.view;
		return true;
	}
	end_pass();
	if (region.texture && (region.width != region_width || region.height != region_height || region.depth != depth))
	{
		m_retired_views.push_back(region.view);
		m_retired_textures.push_back(region.texture);
		region = {};
	}
	if (!region.texture)
	{
		WGPUTextureDescriptor descriptor{};
		descriptor.label = sv("RPCS3 RSX surface region");
		descriptor.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
		descriptor.dimension = depth > 1 ? WGPUTextureDimension_3D : WGPUTextureDimension_2D;
		descriptor.size = { region_width, region_height, depth };
		descriptor.format = hit->format;
		descriptor.mipLevelCount = 1;
		descriptor.sampleCount = 1;
		region.texture = wgpuDeviceCreateTexture(m_device, &descriptor);
		WGPUTextureViewDescriptor view_descriptor{};
		view_descriptor.format = hit->format;
		view_descriptor.dimension = depth > 1 ? WGPUTextureViewDimension_3D : WGPUTextureViewDimension_2D;
		view_descriptor.mipLevelCount = 1;
		view_descriptor.arrayLayerCount = 1;
		view_descriptor.aspect = WGPUTextureAspect_All;
		region.view = wgpuTextureCreateView(region.texture, &view_descriptor);
		region.width = region_width;
		region.height = region_height;
		region.depth = depth;
	}
	region.row = region_row;
	region.source_write_seq = hit->write_seq;
	for (u32 slice = 0; slice < depth; slice++)
	{
		const u32 source_row = region_row + slice * region_height;
		if (source_row + region_height > hit->height || region_width > hit->width) break;
		WGPUTexelCopyTextureInfo src{ hit->texture, 0, { 0, source_row, 0 }, WGPUTextureAspect_All };
		WGPUTexelCopyTextureInfo dst{ region.texture, 0, { 0, 0, slice }, WGPUTextureAspect_All };
		WGPUExtent3D extent{ region_width, region_height, 1 };
		wgpuCommandEncoderCopyTextureToTexture(encoder(), &src, &dst, &extent);
	}
	result.view = region.view;
	return true;
}

// ---------------------------------------------------------------------------------------------
// RSX thread entry points

void WebGPUDirectGSRender::begin()
{
	rsx::thread::begin();
	if (skip_current_frame || cond_render_ctrl.disable_rendering())
	{
		return;
	}
	prepare_rtts(rsx::framebuffer_creation_context::context_draw);
}

void WebGPUDirectGSRender::end()
{
	utils::frame_timing::phase_scope draw_scope(utils::frame_timing::phase::draw, utils::frame_timing::detailed_enabled());
	m_stats.draw_attempts++;
	const bool valid_target = m_ready && m_graphics_state.test(rsx::rtt_config_valid);
	const bool disabled = cond_render_ctrl.disable_rendering();
	if (skip_current_frame || !valid_target || disabled)
	{
		m_stats.draws_skipped++;
		m_stats.draws_incomplete_target += !valid_target;
		m_stats.draws_conditionally_disabled += disabled;
		execute_nop_draw();
		rsx::thread::end();
		return;
	}

	draw_scope.next(utils::frame_timing::phase::draw_setup);
	const bool vp_ucode_dirty = m_graphics_state.test(rsx::pipeline_state::vertex_program_ucode_dirty);
	const bool fp_ucode_dirty = m_graphics_state.test(rsx::pipeline_state::fragment_program_ucode_dirty);
	analyse_current_rsx_pipeline();
	if (!current_fp_metadata.referenced_textures_mask)
	{
		get_current_fragment_program(fs_sampler_state);
	}
	if (!current_vp_metadata.referenced_textures_mask)
	{
		get_current_vertex_program(vs_sampler_state);
	}

	// Apply write memory barriers (VKGSRender::end), then the read barriers of sampled surfaces
	if (auto ds = std::get<1>(m_rtts.m_bound_depth_stencil)) ds->write_barrier(m_surface_ops);
	for (auto& rtt : m_rtts.m_bound_render_targets)
	{
		if (auto surface = std::get<1>(rtt)) surface->write_barrier(m_surface_ops);
	}
	const u32 rtt_overlap_mask = read_barrier_sampled_surfaces();
	apply_surface_ops();

	const targets targets = bound_targets();
	if (targets.colors.empty() && !targets.depth)
	{
		m_stats.draws_skipped++;
		execute_nop_draw();
		rsx::thread::end();
		return;
	}

	draw_scope.next(utils::frame_timing::phase::draw_textures);
	// Textures of this draw (the program key depends on their dimensions and swizzles)
	std::array<sampled_texture, 16> textures{};
	std::array<u8, 16> dimensions{};
	dimensions.fill(0xff);
	for (u32 slot = 0; slot < 16; slot++)
	{
		if (!(current_fp_metadata.referenced_textures_mask & (1u << slot))) continue;
		const auto& texture = rsx::method_registers.fragment_textures[slot];
		// Record enabled, shader-referenced use before changing coordinate semantics.
		if (texture.enabled() && (texture.format() & CELL_GCM_TEXTURE_UN))
			m_stats.unnormalized_texture_slots |= 1u << slot;

		const u32* raw_regs = &rsx::method_registers.registers[NV4097_SET_TEXTURE_OFFSET + slot * 8];
		const u32 ctrl3 = rsx::method_registers.registers[NV4097_SET_TEXTURE_CONTROL3 + slot];
		auto& cache_entry = m_slot_texture_cache[slot];
		if (!(rtt_overlap_mask & (1u << slot)) &&
			!cache_entry.overlaps_rtt &&
			cache_entry.frame_serial == m_frame_serial &&
			cache_entry.rtt_config_seq == m_rtt_config_seq &&
			cache_entry.control3 == ctrl3 &&
			std::memcmp(cache_entry.regs.data(), raw_regs, 32) == 0)
		{
			textures[slot] = cache_entry.resolved;
			dimensions[slot] = textures[slot].dimension;
			m_stats.texture_hits++;
			continue;
		}

		bool aliased = false;
		textures[slot] = resolve_texture(texture, slot, &aliased);
		dimensions[slot] = textures[slot].dimension;
		std::memcpy(cache_entry.regs.data(), raw_regs, 32);
		cache_entry.control3 = ctrl3;
		cache_entry.frame_serial = m_frame_serial;
		cache_entry.rtt_config_seq = m_rtt_config_seq;
		cache_entry.overlaps_rtt = aliased || ((rtt_overlap_mask & (1u << slot)) != 0);
		cache_entry.resolved = textures[slot];
	}

	draw_scope.next(utils::frame_timing::phase::draw_program);
	rsx::webgpu::resolved_state_packet state{};
	rsx::webgpu::fill_resolved_state(state, 0, m_framebuffer_layout);
	const u32 alpha_func = state.alpha_test_enabled ? (state.alpha_func & 7) : 0xff;
	const u32 target_count = static_cast<u32>(targets.colors.size());

	// RPCS3's ucode hashes: the fragment hash skips the inline constants, which the draw
	// supplies through the fragment uniform (fragment_program_utils::get_fragment_program_ucode_hash).
	if (vp_ucode_dirty || m_vp_hash_cache.hash == 0)
	{
		const auto* vd = reinterpret_cast<const u8*>(current_vertex_program.data.data());
		const auto vl = static_cast<u32>(current_vp_metadata.ucode_length);
		const u64 h = program_hash_util::vertex_program_utils::get_vertex_program_ucode_hash(current_vertex_program);
		m_vp_hash_cache = {vd, vl, h};
	}
	const u64 vp_hash = m_vp_hash_cache.hash;

	if (fp_ucode_dirty || m_fp_hash == 0)
	{
		const auto* fd = static_cast<const u8*>(current_fragment_program.get_data());
		const auto fl = static_cast<u32>(current_fragment_program.ucode_length);
		const auto location = rsx::method_registers.shader_program_address().second;
		const u32 address = rsx::get_address(current_fragment_program.offset, location);
		vm::web_track_page_versions(address, fl);
		const u64 version = vm::web_page_version_sum(address, fl);
		vm::web_watch_write_pages(address, fl);
		const usz slot = ((address >> 4) ^ (static_cast<usz>(fl) * 131u)) & (m_fp_hashes.size() - 1);
		auto& entry = m_fp_hashes[slot];
		// Guest programs can be replaced in place between binds.
		if (entry.data != fd || entry.address != address || entry.len != fl || entry.version != version)
		{
			entry = {fd, address, fl, version, program_hash_util::fragment_program_utils::get_fragment_program_ucode_hash(current_fragment_program)};
		}
		m_fp_hash = entry.hash;
	}
	const u64 fp_hash = m_fp_hash;

	program_key program_id{};
	program_id.vertex_hash = vp_hash;
	program_id.fragment_hash = fp_hash;
	program_id.vertex_entry = current_vertex_program.entry;
	program_id.vertex_ctrl = current_vertex_program.ctrl;
	program_id.output_mask = rsx::method_registers.vertex_attrib_output_mask();
	program_id.shader_control = rsx::method_registers.shader_control();
	program_id.target_count = target_count;
	program_id.color_output_map = targets.color_output_map;
	program_id.alpha_func = alpha_func;
	program_id.dimensions = dimensions;
	for (u32 slot = 0; slot < 16; slot++)
	{
		if (current_fp_metadata.referenced_textures_mask & (1u << slot)) program_id.swizzles[slot] = textures[slot].swizzle;
	}
	gpu_program& program = get_program(program_id, textures);
	if (!program.valid)
	{
		m_stats.draws_skipped++;
		execute_nop_draw();
		rsx::thread::end();
		return;
	}

	if (state.logic_op_enabled)
	{
		// WebGPU has no logic operations
		m_stats.unsupported++;
	}

	// Build texture bind group (group 0) once per end() call when bind caching is active.
	WGPUBindGroup clause_texture_group = nullptr;
	if (m_bind_cache_enabled)
	{
		draw_scope.next(utils::frame_timing::phase::draw_bind);
		if (m_draw_bind_groups.size() >= 16384) clear_draw_bind_groups();
		std::array<WGPUBindGroupEntry, 32> tex_entries{};
		usz tex_entry_count = 0;
		draw_bind_key texture_key{};
		texture_key[0] = reinterpret_cast<uintptr_t>(program.bind_group_layout);
		for (u32 slot : program.texture_slots)
		{
			auto& view = tex_entries[tex_entry_count++];
			view.binding = slot * 2;
			view.textureView = textures[slot].view ? textures[slot].view : null_texture_view(program.texture_dimensions[slot]);
			texture_key[5 + view.binding] = reinterpret_cast<uintptr_t>(static_cast<void*>(view.textureView));

			auto& sampler = tex_entries[tex_entry_count++];
			sampler.binding = slot * 2 + 1;
			sampler.sampler = textures[slot].sampler ? textures[slot].sampler : null_sampler();
			texture_key[5 + sampler.binding] = reinterpret_cast<uintptr_t>(static_cast<void*>(sampler.sampler));
		}
		WGPUBindGroupDescriptor tex_group_desc{};
		tex_group_desc.layout = program.bind_group_layout;
		tex_group_desc.entryCount = tex_entry_count;
		tex_group_desc.entries = tex_entries.data();
		clause_texture_group = cached_draw_bind_group(m_draw_bind_groups, texture_key, tex_group_desc,
			m_stats.texture_bind_group_hits, m_stats.texture_bind_group_creates);
	}

	const bool vconst_dirty = m_graphics_state.test(rsx::transform_constants_dirty);
	if (vconst_dirty) m_graphics_state.clear(rsx::transform_constants_dirty);
	bool clause_vconst_uploaded = false;
	u64 clause_frag_offset = 0;
	bool clause_frag_uploaded = false;

	auto& clause = rsx::method_registers.current_draw_clause;
	clause.begin();
	u32 subdraw = 0;
	do
	{
		draw_scope.next(utils::frame_timing::phase::draw_clause);
		const auto pipeline_state = subdraw == 0 ? rsx::flags32_t{ rsx::vertex_arrays_changed } : rsx::flags32_t{ clause.execute_pipeline_dependencies(m_ctx) };
		subdraw++;
		if (pipeline_state & rsx::vertex_arrays_changed)
		{
			m_draw_processor.analyse_inputs_interleaved(m_vertex_layout, current_vp_metadata);
		}
		else if (pipeline_state & rsx::vertex_base_changed)
		{
			for (auto* block : m_vertex_layout.interleaved_blocks)
			{
				block->vertex_range.second = 0;
				block->real_offset_address = rsx::get_address(rsx::get_vertex_offset_from_base(rsx::method_registers.vertex_data_base_offset(), block->base_offset), block->memory_location);
			}
		}
		if (!m_vertex_layout.validate()) continue;
		draw_scope.next(utils::frame_timing::phase::draw_vertex);

		const auto command = m_draw_processor.get_draw_command(rsx::method_registers);
		const auto upload = rsx::webgpu::prepare_draw_vertex_upload(m_vertex_layout, command);
		if (!upload.draw_count || !upload.allocated_vertex_count) continue;

		const WGPUPrimitiveTopology topology = primitive_topology(clause.primitive, upload.primitive_expanded);
		if (topology == WGPUPrimitiveTopology_Undefined)
		{
			m_stats.unsupported++;
			continue;
		}
		const WGPUIndexFormat index_format = upload.index_type == rsx::index_array_type::u32 ? WGPUIndexFormat_Uint32 : WGPUIndexFormat_Uint16;
		const bool strip = topology == WGPUPrimitiveTopology_LineStrip || topology == WGPUPrimitiveTopology_TriangleStrip;
		const WGPUIndexFormat strip_index_format = (upload.indexed && strip) ? index_format : WGPUIndexFormat_Undefined;

		// Vertex streams and uniforms (the same RPCS3 draw-processor data the packet backend ships)
		const auto requirements = calculate_memory_requirements(m_vertex_layout, upload.first_vertex, upload.allocated_vertex_count);
		// Reserve the complete draw before exposing staging pointers. Growing a ring
		// invalidates its staging pointers and retires its previous GPU buffer.
		// Bucket smaller vertex stream spans to powers of two when bind caching is active
		// so draws with varying vertex counts reuse a tiny set of buffer bind groups.
		const auto bucket_stream_span = [this](usz raw_bytes) -> u64
		{
			const u64 aligned = utils::align<u64>(std::max<usz>(raw_bytes, 16), uniform_alignment);
			if (m_bind_cache_enabled && aligned <= 65536)
			{
				return std::bit_ceil(aligned);
			}
			return aligned;
		};
		const u64 persistent_alloc = utils::align<u64>(requirements.first, uniform_alignment);
		const u64 transient_alloc = utils::align<u64>(requirements.second, uniform_alignment);
		const u64 persistent_span = requirements.first ? bucket_stream_span(requirements.first) : empty_vertex_stream_bytes;
		const u64 transient_span = requirements.second ? bucket_stream_span(requirements.second) : empty_vertex_stream_bytes;
		stream_cache_entry* cached_stream = nullptr;
		u64 stream_hash = 0;
		if (requirements.first && !m_vertex_layout.interleaved_blocks.empty()
			&& clause.command != rsx::draw_command::inlined_array && !g_cfg.video.strict_rendering_mode)
		{
			// Hash all interleaved blocks so draws sharing block 0 with different
			// dynamic/secondary blocks never collide or thrash each other.
			stream_hash = 14695981039346656037ull ^ static_cast<u64>(requirements.first);
			for (auto* block : m_vertex_layout.interleaved_blocks)
			{
				const auto range = block->calculate_required_range(upload.first_vertex, upload.allocated_vertex_count);
				const u64 addr = static_cast<u64>(block->real_offset_address) + static_cast<u64>(range.first) * block->attribute_stride;
				const u64 bytes = static_cast<u64>(range.second) * block->attribute_stride;
				stream_hash = (stream_hash ^ addr) * 1099511628211ull;
				stream_hash = (stream_hash ^ (bytes | (static_cast<u64>(block->attribute_stride) << 32))) * 1099511628211ull;
			}
			const usz set = static_cast<usz>(stream_hash ^ (stream_hash >> 32)) % (m_stream_cache.size() / 2);
			auto& first = m_stream_cache[2 * set];
			auto& second = m_stream_cache[2 * set + 1];
			const auto matches = [&](const stream_cache_entry& entry)
			{
				return entry.generation == m_stream_cache_generation && entry.stream_hash == stream_hash
					&& entry.size == requirements.first;
			};
			if (matches(first))
				cached_stream = &first;
			else if (matches(second))
				cached_stream = &second;
			else if (first.generation != m_stream_cache_generation)
				cached_stream = &first;
			else if (second.generation != m_stream_cache_generation)
				cached_stream = &second;
			else
				cached_stream = first.offset < second.offset ? &first : &second;
		}
		bool reuse_stream = cached_stream && cached_stream->stream_hash == stream_hash
			&& cached_stream->size == requirements.first && cached_stream->generation == m_stream_cache_generation;
		u64 current_page_version = 0;
		if (cached_stream && requirements.first && cached_stream->mutations < 2)
		{
			for (auto* block : m_vertex_layout.interleaved_blocks)
			{
				const auto [first, count] = block->calculate_required_range(upload.first_vertex, upload.allocated_vertex_count);
				const u32 address = block->real_offset_address + first * block->attribute_stride;
				const u32 bytes = count * block->attribute_stride;
				if (bytes) vm::web_track_page_versions(address, bytes);
				if (bytes) current_page_version += vm::web_page_version_sum(address, bytes);
			}
		}
		bool mutated_dynamic = false;
		if (reuse_stream && !(current_page_version && cached_stream->page_version == current_page_version))
		{
			if (cached_stream->mutations >= 2)
			{
				// Known dynamic stream (e.g. SPU-skinned vertices) whose guest page
				// version changed: skip full staging memcmp and route to transient ring.
				reuse_stream = false;
				mutated_dynamic = true;
			}
			else
			{
			// Compare the actual bytes so writes through aliased guest addresses
			// cannot leave a stale vertex upload in the ring.
			const auto* previous = m_stream_ring.staging.data() + cached_stream->offset;
			usz remaining = requirements.first;
			for (auto* block : m_vertex_layout.interleaved_blocks)
			{
				const auto [first, count] = block->calculate_required_range(upload.first_vertex, upload.allocated_vertex_count);
				const u32 address = block->real_offset_address + first * block->attribute_stride;
				const u32 bytes = count * block->attribute_stride;
				if (!bytes) continue;
				if (bytes > remaining || !vm::web_is_contiguous(address, bytes)
					|| !vertex_stream_bytes_equal(previous, vm::g_web_pages[address >> 12] + (address & 0xfff), bytes))
				{
					reuse_stream = false;
					mutated_dynamic = true;
					break;
				}
				previous += bytes;
				remaining -= bytes;
			}
			reuse_stream &= remaining == 0;
			if (!reuse_stream) mutated_dynamic = true;
			if (reuse_stream && current_page_version)
			{
				cached_stream->page_version = current_page_version;
			}
			}
		}
		if (!m_stream_ring.buffer)
		{
			(void)ring_allocate(m_stream_ring, 0, WGPUBufferUsage_Storage, "RPCS3 RSX vertex streams", empty_vertex_stream_bytes);
		}
		if (!m_transient_ring.buffer)
		{
			(void)ring_allocate(m_transient_ring, 0, WGPUBufferUsage_Storage, "RPCS3 RSX transient streams", empty_vertex_stream_bytes);
		}
		u64 persistent_offset = 0;
		u64 transient_offset = 0;
		bool persistent_in_transient = false;
		if (requirements.second)
		{
			transient_offset = ring_allocate(m_transient_ring, transient_alloc, WGPUBufferUsage_Storage, "RPCS3 RSX transient streams", transient_span);
		}
		if (reuse_stream)
		{
			persistent_offset = cached_stream->offset;
			m_stats.stream_reuse_hits++;
			if (requirements.second)
			{
				m_draw_processor.write_vertex_data_to_memory(m_vertex_layout, upload.first_vertex, upload.allocated_vertex_count,
					nullptr, m_transient_ring.staging.data() + transient_offset);
			}
		}
		else if (mutated_dynamic && requirements.first && cached_stream && cached_stream->mutations >= 2)
		{
			// Dynamic stream (e.g. SPU-skinned vertices) mutated across multiple
			// frames: route to per-flip m_transient_ring so it never pollutes or
			// wipes static geometry cached in m_stream_ring.
			persistent_in_transient = true;
			persistent_offset = ring_allocate(m_transient_ring, persistent_alloc, WGPUBufferUsage_Storage, "RPCS3 RSX transient streams", persistent_span);
			m_draw_processor.write_vertex_data_to_memory(m_vertex_layout, upload.first_vertex, upload.allocated_vertex_count,
				m_transient_ring.staging.data() + persistent_offset,
				requirements.second ? m_transient_ring.staging.data() + transient_offset : nullptr);
		}
		else
		{
			const u8 next_mutations = (mutated_dynamic && cached_stream) ? static_cast<u8>(std::min<u32>(255u, cached_stream->mutations + 1u)) : 0u;
			if (requirements.first)
			{
				persistent_offset = ring_allocate(m_stream_ring, persistent_alloc, WGPUBufferUsage_Storage, "RPCS3 RSX vertex streams", persistent_span);
			}
			m_draw_processor.write_vertex_data_to_memory(m_vertex_layout, upload.first_vertex, upload.allocated_vertex_count,
				requirements.first ? m_stream_ring.staging.data() + persistent_offset : nullptr,
				requirements.second ? m_transient_ring.staging.data() + transient_offset : nullptr);
			if (cached_stream)
			{
				*cached_stream = {persistent_offset, requirements.first, current_page_version, stream_hash, m_stream_cache_generation, next_mutations};
			}
		}

		draw_scope.next(utils::frame_timing::phase::draw_uniform);
		u64 vconst_offset = 0;
		u64 uniform_offset = 0;
		u64 frag_offset = 0;
		if (m_bind_cache_enabled)
		{
			// All dynamic uniform offsets for a draw must address the same buffer.
			// Reserve the maximum draw footprint before selecting cached offsets.
			constexpr u64 draw_uniform_bytes = vertex_constants_stride + vertex_env_layout_stride + fragment_state_stride;
			if (m_uniform_ring.offset + draw_uniform_bytes > m_uniform_ring.size) [[unlikely]]
			{
				ring_allocate(m_uniform_ring, 0, WGPUBufferUsage_Uniform, "RPCS3 RSX uniforms", draw_uniform_bytes);
				clause_frag_uploaded = false;
			}
			const bool subdraw_vconst_dirty = (!clause_vconst_uploaded && vconst_dirty) || (pipeline_state & rsx::transform_constants_changed);
			const u32 needed_vconsts = std::min<u32>(468u, program.vertex_constant_count);
			const bool need_vconst_upload = subdraw_vconst_dirty ||
				m_last_vconst_frame != m_frame_serial ||
				m_last_vconst_buffer != m_uniform_ring.buffer ||
				needed_vconsts > m_last_vconst_count;
			if (need_vconst_upload)
			{
				const u32 upload_vconsts = subdraw_vconst_dirty ? needed_vconsts : std::max<u32>(needed_vconsts, m_last_vconst_count);
				const u64 vconst_write_bytes = std::max<u64>(static_cast<u64>(upload_vconsts) * 16ull, 16ull);
				vconst_offset = ring_allocate(m_uniform_ring, vconst_write_bytes, WGPUBufferUsage_Uniform, "RPCS3 RSX uniforms", vertex_constants_stride);
				if (upload_vconsts > 0)
				{
					m_draw_processor.fill_vertex_program_constants_data(m_uniform_ring.staging.data() + vconst_offset, std::span<const u16>{});
				}
				m_last_vconst_offset = vconst_offset;
				m_last_vconst_count = upload_vconsts;
				m_last_vconst_frame = m_frame_serial;
				m_last_vconst_buffer = m_uniform_ring.buffer;
				clause_vconst_uploaded = true;
			}
			else
			{
				vconst_offset = m_last_vconst_offset;
			}

			uniform_offset = ring_allocate(m_uniform_ring, vertex_env_layout_stride, WGPUBufferUsage_Uniform, "RPCS3 RSX uniforms");

			const std::span<std::byte> vertex_state{m_uniform_ring.staging.data() + uniform_offset, vertex_env_layout_bytes};
			// Unreferenced attribute descriptors are left untouched by the layout writer.
			std::memset(vertex_state.data() + 64, 0, vertex_state.size() - 64);
			m_draw_processor.fill_scale_offset_data(vertex_state.data(), false);
			m_draw_processor.fill_user_clip_data(vertex_state.data() + 64);
			*reinterpret_cast<u32*>(vertex_state.data() + 68) = rsx::method_registers.transform_branch_bits();
			*reinterpret_cast<f32*>(vertex_state.data() + 72) = rsx::method_registers.point_size() * resolution_scaling_config.scale_factor();
			*reinterpret_cast<f32*>(vertex_state.data() + 76) = rsx::method_registers.clip_min();
			*reinterpret_cast<f32*>(vertex_state.data() + 80) = rsx::method_registers.clip_max();
			auto* layout_words = reinterpret_cast<u32*>(vertex_state.data() + 96);
			layout_words[0] = upload.vertex_index_base;
			layout_words[1] = upload.vertex_index_offset;
			layout_words[2] = 0;
			layout_words[3] = 0;
			m_draw_processor.fill_vertex_layout_state(m_vertex_layout, current_vp_metadata, upload.first_vertex, upload.allocated_vertex_count, reinterpret_cast<s32*>(layout_words + 4), 0, 0);

			u64 env_hash = 14695981039346656037ull;
			for (std::byte b : vertex_state)
			{
				env_hash ^= static_cast<u8>(b);
				env_hash *= 1099511628211ull;
			}
			auto& dedup_slot = m_uniform_dedup_cache[env_hash & (m_uniform_dedup_cache.size() - 1)];
			if (m_last_vertex_env_buffer == m_uniform_ring.buffer &&
				!std::memcmp(vertex_state.data(), m_uniform_ring.staging.data() + m_last_vertex_env_offset, vertex_state.size()))
			{
				// The current allocation has no draw references. Keep the earlier copy.
				m_uniform_ring.offset = uniform_offset;
				uniform_offset = m_last_vertex_env_offset;
			}
			else if (dedup_slot.buffer == m_uniform_ring.buffer && dedup_slot.hash == env_hash &&
				dedup_slot.size == vertex_state.size() &&
				!std::memcmp(vertex_state.data(), m_uniform_ring.staging.data() + dedup_slot.offset, vertex_state.size()))
			{
				m_uniform_ring.offset = uniform_offset;
				uniform_offset = dedup_slot.offset;
				m_last_vertex_env_buffer = m_uniform_ring.buffer;
				m_last_vertex_env_offset = uniform_offset;
			}
			else
			{
				m_last_vertex_env_buffer = m_uniform_ring.buffer;
				m_last_vertex_env_offset = uniform_offset;
				dedup_slot = {env_hash, uniform_offset, static_cast<u32>(vertex_state.size()), m_uniform_ring.buffer};
			}

			if (!clause_frag_uploaded)
			{
				const u64 frag_write_bytes = 32ull + static_cast<u64>(program.constant_offsets.size()) * 16ull;
				clause_frag_offset = ring_allocate(m_uniform_ring, frag_write_bytes, WGPUBufferUsage_Uniform, "RPCS3 RSX uniforms", fragment_state_stride);
				std::byte* frag_ptr = m_uniform_ring.staging.data() + clause_frag_offset;
				std::memset(frag_ptr, 0, 32);
				m_draw_processor.fill_fragment_state_buffer(frag_ptr, current_fragment_program);
				if (!program.constant_offsets.empty())
				{
					const std::span<f32> constants{reinterpret_cast<f32*>(frag_ptr + 32), program.constant_offsets.size() * 4};
					rsx::write_fragment_constants_to_buffer(constants, current_fragment_program, program.constant_offsets, false);
				}
				if (m_last_fragment_buffer == m_uniform_ring.buffer && m_last_fragment_bytes == frag_write_bytes &&
					!std::memcmp(frag_ptr, m_uniform_ring.staging.data() + m_last_fragment_offset, frag_write_bytes))
				{
					// The pending allocation has no draw references yet. Reuse the identical staged data.
					m_uniform_ring.offset = clause_frag_offset;
					clause_frag_offset = m_last_fragment_offset;
				}
				else
				{
					m_last_fragment_buffer = m_uniform_ring.buffer;
					m_last_fragment_offset = clause_frag_offset;
					m_last_fragment_bytes = frag_write_bytes;
				}
				clause_frag_uploaded = true;
			}
			frag_offset = clause_frag_offset;
		}
		else
		{
			uniform_offset = ring_allocate(m_uniform_ring, vertex_state_stride + fragment_state_stride, WGPUBufferUsage_Uniform, "RPCS3 RSX uniforms");
			frag_offset = uniform_offset + vertex_state_stride;
			const std::span<std::byte> vertex_state{m_uniform_ring.staging.data() + uniform_offset, vertex_state_bytes};
			std::fill(vertex_state.begin(), vertex_state.end(), std::byte{});
			m_draw_processor.fill_scale_offset_data(vertex_state.data(), false);
			m_draw_processor.fill_user_clip_data(vertex_state.data() + 64);
			*reinterpret_cast<u32*>(vertex_state.data() + 68) = rsx::method_registers.transform_branch_bits();
			*reinterpret_cast<f32*>(vertex_state.data() + 72) = rsx::method_registers.point_size() * resolution_scaling_config.scale_factor();
			*reinterpret_cast<f32*>(vertex_state.data() + 76) = rsx::method_registers.clip_min();
			*reinterpret_cast<f32*>(vertex_state.data() + 80) = rsx::method_registers.clip_max();
			m_draw_processor.fill_vertex_program_constants_data(vertex_state.data() + 96, {});
			auto* layout_words = reinterpret_cast<u32*>(vertex_state.data() + 96 + 468 * 16);
			layout_words[0] = upload.vertex_index_base;
			layout_words[1] = upload.vertex_index_offset;
			m_draw_processor.fill_vertex_layout_state(m_vertex_layout, current_vp_metadata, upload.first_vertex, upload.allocated_vertex_count, reinterpret_cast<s32*>(layout_words + 4), 0, 0);

			const std::span<std::byte> fragment_state{m_uniform_ring.staging.data() + frag_offset, fragment_state_bytes};
			std::fill(fragment_state.begin(), fragment_state.end(), std::byte{});
			m_draw_processor.fill_fragment_state_buffer(fragment_state.data(), current_fragment_program);
			if (!program.constant_offsets.empty())
			{
				const std::span<f32> constants{reinterpret_cast<f32*>(fragment_state.data() + 32), program.constant_offsets.size() * 4};
				rsx::write_fragment_constants_to_buffer(constants, current_fragment_program, program.constant_offsets, false);
			}
		}

		u64 index_offset = 0;
		if (upload.indexed)
		{
			const u64 aligned_indices_size = utils::align<u64>(upload.indices.size(), 4);
			index_offset = ring_allocate(m_index_ring, aligned_indices_size, WGPUBufferUsage_Index, "RPCS3 RSX indices");
			ring_write(m_index_ring, index_offset, upload.indices.data(), upload.indices.size());
		}

		draw_scope.next(utils::frame_timing::phase::draw_bind);
		std::array<WGPUBindGroupEntry, 37> entries{};
		usz entry_count = 0;
		auto buffer_entry = [&](u32 binding, WGPUBuffer buffer, u64 offset, u64 size)
		{
			WGPUBindGroupEntry entry{};
			entry.binding = binding;
			entry.buffer = buffer;
			entry.offset = m_bind_cache_enabled ? 0 : offset;
			entry.size = size;
			entries[entry_count++] = entry;
		};
		WGPUBindGroup group = nullptr;
		WGPUBindGroup texture_group = clause_texture_group;
		if (m_bind_cache_enabled)
		{
			if (m_buffer_bind_groups.size() >= 4096) clear_buffer_bind_groups();
			buffer_entry(31, m_uniform_ring.buffer, vconst_offset, vertex_constants_bytes);
			buffer_entry(32, m_uniform_ring.buffer, uniform_offset, vertex_env_layout_bytes);
			WGPUBuffer persistent_buf = persistent_in_transient ? m_transient_ring.buffer : m_stream_ring.buffer;
			buffer_entry(34, persistent_buf, persistent_offset, persistent_span);
			buffer_entry(35, m_transient_ring.buffer, transient_offset, transient_span);
			buffer_entry(33, m_uniform_ring.buffer, frag_offset, fragment_state_bytes);
			const auto buffer_key = rsx::webgpu::buffer_binding_key(
				reinterpret_cast<uintptr_t>(m_draw_buffer_layout), reinterpret_cast<uintptr_t>(m_uniform_ring.buffer),
				reinterpret_cast<uintptr_t>(persistent_buf) ^ (reinterpret_cast<uintptr_t>(m_transient_ring.buffer) * 1315423911ull),
				persistent_span, transient_span);
			WGPUBindGroupDescriptor group_descriptor{};
			group_descriptor.layout = m_draw_buffer_layout;
			group_descriptor.entryCount = 5;
			group_descriptor.entries = entries.data();
			group = cached_draw_bind_group(m_buffer_bind_groups, buffer_key, group_descriptor,
				m_stats.bind_group_hits, m_stats.bind_group_creates);
		}
		else
		{
			buffer_entry(32, m_uniform_ring.buffer, uniform_offset, vertex_state_bytes);
			WGPUBuffer persistent_buf = persistent_in_transient ? m_transient_ring.buffer : m_stream_ring.buffer;
			buffer_entry(34, persistent_buf, persistent_offset, utils::align(std::max<usz>(requirements.first, 16), 16));
			buffer_entry(35, m_transient_ring.buffer, transient_offset, utils::align(std::max<usz>(requirements.second, 16), 16));
			buffer_entry(33, m_uniform_ring.buffer, frag_offset, fragment_state_bytes);
			for (u32 slot : program.texture_slots)
			{
				auto& view = entries[entry_count++];
				view.binding = slot * 2;
				view.textureView = textures[slot].view ? textures[slot].view : null_texture_view(program.texture_dimensions[slot]);
				auto& sampler = entries[entry_count++];
				sampler.binding = slot * 2 + 1;
				sampler.sampler = textures[slot].sampler ? textures[slot].sampler : null_sampler();
			}
			WGPUBindGroupDescriptor group_descriptor{};
			group_descriptor.layout = program.bind_group_layout;
			group_descriptor.entryCount = entry_count;
			group_descriptor.entries = entries.data();
			group = wgpuDeviceCreateBindGroup(m_device, &group_descriptor);
			m_stats.bind_group_creates++;
		}

		draw_scope.next(utils::frame_timing::phase::draw_encode);
		// Canonicalize pipeline_key to match only state consumed by get_pipeline(),
		// avoiding duplicate wgpuDeviceCreateRenderPipeline compilations from stale
		// blend/depth/unused-MRT state during cold 3D shader warm-up.
		u32 canonical_blend_mask = 0;
		u32 canonical_color_write = 0;
		for (usz i = 0; i < targets.colors.size(); i++)
		{
			const u32 output = (targets.color_output_map >> (i * 2)) & 3u;
			if (state.blend_enabled_mask & (1u << output))
				canonical_blend_mask |= (1u << i);
			canonical_color_write |= (state.color_write_mask[output] & 0xfu) << (i * 4);
		}
		pipeline_key pipeline_id{};
		pipeline_id.program = &program;
		pipeline_id.formats = targets.formats;
		pipeline_id.topology = static_cast<u32>(topology);
		pipeline_id.index_format = static_cast<u32>(strip_index_format);
		pipeline_id.front_face = state.front_face_mode == 0x0901 ? 1u : 0u;
		pipeline_id.cull_face = state.cull_face_enabled ? (state.cull_face_mode == 0x0404 ? 1u : 2u) : 0u;
		pipeline_id.depth_state = (targets.depth && state.depth_test_enabled)
			? (1u | (state.depth_write_enabled ? 2u : 0u) | ((state.depth_func & 0xffffu) << 2))
			: 0u;
		pipeline_id.blend_mask = canonical_blend_mask;
		if (canonical_blend_mask)
		{
			pipeline_id.blend_rgb = state.blend_sfactor_rgb | (state.blend_dfactor_rgb << 8) | (state.blend_equation_rgb << 16);
			pipeline_id.blend_alpha = state.blend_sfactor_a | (state.blend_dfactor_a << 8) | (state.blend_equation_a << 16);
		}
		pipeline_id.color_write = canonical_color_write;
		WGPURenderPipeline pipeline = get_pipeline(pipeline_id, program, targets, topology, strip_index_format, state);

		(void)get_scissor(m_scissor, true);
		const u32 extent_w = targets.colors.empty() ? targets.depth->width : targets.colors[0]->width;
		const u32 extent_h = targets.colors.empty() ? targets.depth->height : targets.colors[0]->height;
		const u32 sx = std::min<u32>(m_scissor.x1, extent_w), sy = std::min<u32>(m_scissor.y1, extent_h);
		const u32 sx2 = std::min<u32>(m_scissor.x2, extent_w), sy2 = std::min<u32>(m_scissor.y2, extent_h);
		if (sx2 <= sx || sy2 <= sy)
		{
			if (!m_bind_cache_enabled) wgpuBindGroupRelease(group);
			continue;
		}
		// Record, don't encode: replay_command_list() issues the encoder calls
		// in order at submit time, applying pass/pipeline/scissor/blend/bind
		// dedup there. Pass targets are stored once per distinct pass key.
		u32 pass_index = 0;
		if (!m_command_passes.empty() && m_command_passes.back().key == targets.key)
		{
			pass_index = static_cast<u32>(m_command_passes.size() - 1);
		}
		else
		{
			pass_index = static_cast<u32>(m_command_passes.size());
			m_command_passes.push_back(targets);
		}
		const u32 index_stride = index_format == WGPUIndexFormat_Uint32 ? 4u : 2u;
		draw_command_record record{};
		record.pass_index = pass_index;
		record.pipeline = pipeline;
		record.texture_group = texture_group;
		record.group = group;
		// Dynamic offsets are ordered by binding number (31, 32, 33, 34, 35), not descriptor insertion.
		record.offsets = { static_cast<u32>(vconst_offset), static_cast<u32>(uniform_offset),
			static_cast<u32>(frag_offset), static_cast<u32>(persistent_offset), static_cast<u32>(transient_offset) };
		record.indexed = upload.indexed;
		record.bind_cache = m_bind_cache_enabled;
		record.draw_count = upload.draw_count;
		record.first_index = upload.indexed ? static_cast<u32>(index_offset / index_stride) : 0;
		record.index_format = index_format;
		record.sx = sx; record.sy = sy; record.sw = sx2 - sx; record.sh = sy2 - sy;
		record.blend_color = { state.blend_color[0], state.blend_color[1], state.blend_color[2], state.blend_color[3] };
		record.blend_enabled_mask = state.blend_enabled_mask;
		m_command_list.push_back(record);
		m_stats.draws++;
	}
	while (clause.next());

	draw_scope.next(utils::frame_timing::phase::draw_end);
	for (auto* c : targets.colors)
	{
		if (c) c->write_seq = ++m_surface_write_seq;
	}
	if (targets.depth)
	{
		targets.depth->write_seq = ++m_surface_write_seq;
	}
	m_rtts.on_write(m_framebuffer_layout.color_write_enabled, m_framebuffer_layout.zeta_write_enabled);
	if (const u32 batch = g_web_direct_submit_draws.load(std::memory_order_relaxed);
		batch && m_stats.draws - m_draws_at_submit >= batch)
	{
		// Start GPU work ahead of the blocking blit and keep the frame's
		// ring allocations and retired resources until its regular submission.
		submit_commands();
	}
	rsx::thread::end();
}

void WebGPUDirectGSRender::clear_surface(u32 mask)
{
	if (skip_current_frame || !m_ready || !(mask & RSX_GCM_CLEAR_ANY_MASK))
	{
		return;
	}
	replay_command_list();

	u8 context = rsx::framebuffer_creation_context::context_draw;
	if (mask & RSX_GCM_CLEAR_COLOR_RGBA_MASK) context |= rsx::framebuffer_creation_context::context_clear_color;
	if (mask & RSX_GCM_CLEAR_DEPTH_STENCIL_MASK) context |= rsx::framebuffer_creation_context::context_clear_depth;
	prepare_rtts(static_cast<rsx::framebuffer_creation_context>(context));
	if (!m_graphics_state.test(rsx::rtt_config_valid))
	{
		return;
	}

	// VKGSRender::clear_surface: memory barriers and write tags of the surfaces being cleared
	(void)get_scissor(m_scissor, true);
	const auto [fb_width, fb_height] = rsx::apply_resolution_scale<true>(resolution_scaling_config, m_framebuffer_layout.width, m_framebuffer_layout.height);
	u16 scissor_x = static_cast<u16>(m_scissor.x1);
	u16 scissor_w = static_cast<u16>(m_scissor.width());
	u16 scissor_y = static_cast<u16>(m_scissor.y1);
	u16 scissor_h = static_cast<u16>(m_scissor.height());
	std::tie(scissor_x, scissor_y, scissor_w, scissor_h) = rsx::clip_region<u16>(fb_width, fb_height, scissor_x, scissor_y, scissor_w, scissor_h, false);
	const bool full_frame = (scissor_w == fb_width && scissor_h == fb_height);

	bool update_color = false, update_z = false;
	const auto surface_depth_format = rsx::method_registers.surface_depth_fmt();
	if (auto ds = std::get<1>(m_rtts.m_bound_depth_stencil); ds && (mask & RSX_GCM_CLEAR_DEPTH_STENCIL_MASK))
	{
		constexpr u32 depth_aspect = 1, stencil_aspect = 2;
		u32 depth_stencil_mask = 0;
		if (mask & RSX_GCM_CLEAR_DEPTH_BIT) depth_stencil_mask |= depth_aspect;
		const u32 aspect = is_depth_stencil_format(surface_depth_format) ? (depth_aspect | stencil_aspect) : depth_aspect;
		if (is_depth_stencil_format(surface_depth_format) && (mask & RSX_GCM_CLEAR_STENCIL_BIT)) depth_stencil_mask |= stencil_aspect;
		if ((depth_stencil_mask && depth_stencil_mask != aspect) || !full_frame)
		{
			if (ds->state_flags & rsx::surface_state_flags::erase_bkgnd && ds->old_contents.empty() && !g_cfg.video.read_depth_buffer)
			{
				const auto ds_mask = (mask & RSX_GCM_CLEAR_DEPTH_STENCIL_MASK);
				if (ds_mask == RSX_GCM_CLEAR_DEPTH_BIT && (aspect & stencil_aspect)) m_clear_initialize_stencil = true;
				else if (ds_mask == RSX_GCM_CLEAR_STENCIL_BIT) m_clear_initialize_depth = true;
			}
			else
			{
				ds->write_barrier(m_surface_ops);
			}
		}
		update_z = true;
	}
	if (auto colormask = (mask & RSX_GCM_CLEAR_COLOR_RGBA_MASK))
	{
		if (!m_rtts.m_bound_render_target_ids.empty())
		{
			bool use_fast_clear = (colormask == RSX_GCM_CLEAR_COLOR_RGBA_MASK);
			switch (rsx::method_registers.surface_color())
			{
			case rsx::surface_color_format::x32:
			case rsx::surface_color_format::w16z16y16x16:
			case rsx::surface_color_format::w32z32y32x32:
				colormask = 0;
				break;
			case rsx::surface_color_format::b8:
				colormask = rsx::get_b8_clearmask(colormask);
				use_fast_clear = (colormask & RSX_GCM_CLEAR_RED_BIT);
				break;
			case rsx::surface_color_format::g8b8:
				colormask = rsx::get_g8b8_r8g8_clearmask(colormask);
				use_fast_clear = ((colormask & RSX_GCM_CLEAR_COLOR_RG_MASK) == RSX_GCM_CLEAR_COLOR_RG_MASK);
				break;
			case rsx::surface_color_format::r5g6b5:
				use_fast_clear = ((colormask & RSX_GCM_CLEAR_COLOR_RGB_MASK) == RSX_GCM_CLEAR_COLOR_RGB_MASK);
				break;
			case rsx::surface_color_format::a8b8g8r8:
			case rsx::surface_color_format::x8b8g8r8_o8b8g8r8:
			case rsx::surface_color_format::x8b8g8r8_z8b8g8r8:
				colormask = rsx::get_abgr8_clearmask(colormask);
				break;
			default:
				break;
			}
			if (colormask)
			{
				if (!use_fast_clear || !full_frame)
				{
					for (const auto& index : m_rtts.m_bound_render_target_ids)
					{
						m_rtts.m_bound_render_targets[index].second->write_barrier(m_surface_ops);
					}
				}
				update_color = true;
			}
		}
	}
	if (update_color || update_z)
	{
		m_rtts.on_write({ update_color, update_color, update_color, update_color }, update_z);
	}

	// Execute: resolved clear values (the same helpers the Vulkan backend uses) as a masked draw
	rsx::webgpu::resolved_state_packet state{};
	rsx::webgpu::fill_resolved_state(state, mask, m_framebuffer_layout);
	if (m_clear_initialize_depth) { state.clear_mask |= RSX_GCM_CLEAR_DEPTH_BIT; state.clear_depth = 1.f; }
	if (m_clear_initialize_stencil) { state.clear_mask |= RSX_GCM_CLEAR_STENCIL_BIT; state.clear_stencil = 0xff; }
	m_clear_initialize_depth = m_clear_initialize_stencil = false;

	apply_surface_ops();
	const targets targets = bound_targets();
	if (targets.colors.empty() && !targets.depth) return;
	u32 write_mask = 0;
	if (state.clear_mask & RSX_GCM_CLEAR_RED_BIT) write_mask |= WGPUColorWriteMask_Red;
	if (state.clear_mask & RSX_GCM_CLEAR_GREEN_BIT) write_mask |= WGPUColorWriteMask_Green;
	if (state.clear_mask & RSX_GCM_CLEAR_BLUE_BIT) write_mask |= WGPUColorWriteMask_Blue;
	if (state.clear_mask & RSX_GCM_CLEAR_ALPHA_BIT) write_mask |= WGPUColorWriteMask_Alpha;
	const bool depth_write = (state.clear_mask & RSX_GCM_CLEAR_DEPTH_BIT) && targets.depth;
	if (write_mask == 0 && !depth_write) return;
	const u32 extent_w = targets.colors.empty() ? targets.depth->width : targets.colors[0]->width;
	const u32 extent_h = targets.colors.empty() ? targets.depth->height : targets.colors[0]->height;
	const u32 sx = std::min<u32>(m_scissor.x1, extent_w), sy = std::min<u32>(m_scissor.y1, extent_h);
	const u32 sx2 = std::min<u32>(m_scissor.x2, extent_w), sy2 = std::min<u32>(m_scissor.y2, extent_h);
	if (sx2 <= sx || sy2 <= sy) return;

	const u64 offset = ring_allocate(m_uniform_ring, 32, WGPUBufferUsage_Uniform, "RPCS3 RSX uniforms");
	const f32 values[8] = { state.clear_color[0], state.clear_color[1], state.clear_color[2], state.clear_color[3],
		(state.clear_mask & RSX_GCM_CLEAR_DEPTH_BIT) ? state.clear_depth : 1.f, 0.f, 0.f, 0.f };
	ring_write(m_uniform_ring, offset, values, sizeof(values));
	WGPURenderPipeline pipeline = get_clear_pipeline(targets, write_mask, depth_write);
	WGPUBindGroupEntry entry{};
	entry.binding = 0;
	entry.buffer = m_uniform_ring.buffer;
	entry.offset = offset;
	entry.size = 32;
	WGPUBindGroupDescriptor group_descriptor{};
	group_descriptor.layout = m_clear_layout;
	group_descriptor.entryCount = 1;
	group_descriptor.entries = &entry;
	WGPUBindGroup group = wgpuDeviceCreateBindGroup(m_device, &group_descriptor);
	if (m_pass_key != targets.key) begin_pass(targets);
	wgpuRenderPassEncoderSetPipeline(m_pass, pipeline);
	wgpuRenderPassEncoderSetScissorRect(m_pass, sx, sy, sx2 - sx, sy2 - sy);
	wgpuRenderPassEncoderSetBindGroup(m_pass, 0, group, 0, nullptr);
	wgpuRenderPassEncoderDraw(m_pass, 3, 1, 0, 0);
	wgpuBindGroupRelease(group);
	m_pass_pipeline = pipeline;
	m_pass_sx = sx; m_pass_sy = sy; m_pass_sw = sx2 - sx; m_pass_sh = sy2 - sy;
	m_pass_texture_group = nullptr;
	if (write_mask != 0)
	{
		for (auto* c : targets.colors)
		{
			if (c) c->write_seq = ++m_surface_write_seq;
		}
	}
	if (depth_write && targets.depth)
	{
		targets.depth->write_seq = ++m_surface_write_seq;
	}
	m_stats.clears++;
}

void WebGPUDirectGSRender::flip(const rsx::display_flip_info_t& info)
{
	if (m_ready && !info.skip_frame)
	{
		replay_command_list();
		WGPUTextureView display_view = nullptr;
		const char* display_mode = "none";
		u64 display_seq = 0;
		u32 disp_addr = 0;
		u32 disp_w = 0, disp_h = 0, disp_pitch = 0;
		if (info.buffer < display_buffers_count)
		{
			const auto& buffer = display_buffers[info.buffer];
			disp_addr = rsx::get_address(buffer.offset, CELL_GCM_LOCATION_LOCAL);
			disp_w = buffer.width;
			disp_h = buffer.height;
			disp_pitch = buffer.pitch;
			if (auto surface = m_rtts.get_surface_at(disp_addr); surface && !surface->is_depth_surface())
			{
				surface->read_barrier(m_surface_ops);
				apply_surface_ops();
				if (auto* s = surface_by_id(surface->id); s && s->view)
				{
					display_view = s->view;
					display_seq = s->write_seq;
					display_mode = "exact-rtt";
				}
			}
			if (!display_view && disp_w && disp_h && disp_pitch)
			{
				// Check overlapping color RTTs (letterboxed/inset or sub-region render targets)
				rsx::webgpu::render_target* best_rtt = nullptr;
				u64 best_seq = 0;
				const auto range = utils::address_range32::start_length(disp_addr, disp_pitch * disp_h);
				m_rtts.for_each_overlapping(range, [&](rsx::webgpu::render_target* surface)
				{
					if (!surface || surface->is_depth_surface()) return;
					if (auto* s = surface_by_id(surface->id); s && s->view && s->write_seq >= best_seq)
					{
						best_rtt = surface;
						best_seq = s->write_seq;
					}
				});
				if (best_rtt)
				{
					best_rtt->read_barrier(m_surface_ops);
					apply_surface_ops();
					if (auto* s = surface_by_id(best_rtt->id); s && s->view)
					{
						display_view = s->view;
						display_seq = s->write_seq;
						display_mode = "overlap-rtt";
					}
				}
			}
			if (auto it = m_display_blit_targets.find(disp_addr);
				it != m_display_blit_targets.end() && it->second.view && it->second.write_seq > display_seq)
			{
				display_view = it->second.view;
				display_seq = it->second.write_seq;
				display_mode = "local-blit";
			}
			if (!display_view && disp_w && disp_h && disp_pitch >= disp_w * 4u)
			{
				// Fallback: upload raw RSX VRAM display buffer (CPU/SPU/DMA-written frames)
				const u32 row_bytes = disp_w * 4u;
				const u32 vram_size = (disp_h - 1u) * disp_pitch + row_bytes;
				if (vm::check_addr(disp_addr, vm::page_readable, vram_size))
				{
					if (!m_present_vram_texture || m_present_vram_width != disp_w || m_present_vram_height != disp_h)
					{
						if (m_present_vram_view) wgpuTextureViewRelease(m_present_vram_view);
						if (m_present_vram_texture) wgpuTextureRelease(m_present_vram_texture);
						WGPUTextureDescriptor desc{};
						desc.label = sv("RPCS3 present VRAM fallback");
						desc.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
						desc.dimension = WGPUTextureDimension_2D;
						desc.size = { disp_w, disp_h, 1 };
						desc.format = WGPUTextureFormat_BGRA8Unorm;
						desc.mipLevelCount = 1;
						desc.sampleCount = 1;
						m_present_vram_texture = wgpuDeviceCreateTexture(m_device, &desc);
						m_present_vram_view = m_present_vram_texture ? wgpuTextureCreateView(m_present_vram_texture, nullptr) : nullptr;
						m_present_vram_width = disp_w;
						m_present_vram_height = disp_h;
					}
					if (m_present_vram_view)
					{
						const usz bytes = usz{row_bytes} * disp_h;
						if (m_decode_staging.size() < bytes) m_decode_staging.resize(bytes);
						const u8* src_base = vm::_ptr<const u8>(disp_addr);
						for (u32 row = 0; row < disp_h; ++row)
						{
							copy_swapped_pixels(m_decode_staging.data() + row * row_bytes, src_base + row * disp_pitch, disp_w);
						}
						if (m_encoder) submit_commands();
						const WGPUTexelCopyTextureInfo dst_tex{ m_present_vram_texture, 0, {0, 0, 0}, WGPUTextureAspect_All };
						const WGPUTexelCopyBufferLayout layout{ 0, row_bytes, disp_h };
						const WGPUExtent3D extent{ disp_w, disp_h, 1 };
						wgpuQueueWriteTexture(m_queue, &dst_tex, m_decode_staging.data(), bytes, &layout, &extent);
						display_view = m_present_vram_view;
						display_mode = "vram-upload";
					}
				}
			}
		}
		if (m_presented < 2 || (m_stats.draws > 0 && m_presented_drawn_logs < 3))
		{
			if (m_stats.draws > 0) m_presented_drawn_logs++;
			std::fprintf(stderr, "RPCS3 Web RSX flip[%llu]: buf=%u/%u addr=0x%x %ux%u pitch=%u mode=%s surfaces=%zu draws=%llu\n",
				static_cast<unsigned long long>(m_presented), info.buffer, display_buffers_count,
				disp_addr, disp_w, disp_h, disp_pitch, display_mode, m_surfaces.size(),
				static_cast<unsigned long long>(m_stats.draws));
			for (const auto& [sid, s] : m_surfaces)
			{
				if (!s.depth)
				{
					std::fprintf(stderr, "  surface[%u]: addr=0x%x %ux%u pitch=%u fmt=%u seq=%llu\n",
						sid, s.address, s.width, s.height, s.pitch, s.rsx_format,
						static_cast<unsigned long long>(s.write_seq));
				}
			}
		}
		end_pass();

		WGPUSurfaceTexture surface_texture{};
		if (!m_headless_target)
		{
			wgpuSurfaceGetCurrentTexture(m_surface, &surface_texture);
		}
		if (const auto target = m_headless_target ? m_headless_target : surface_texture.texture)
		{
			WGPUTextureView view = wgpuTextureCreateView(target, nullptr);
			WGPURenderPassColorAttachment attachment{};
			attachment.view = view;
			attachment.depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;
			attachment.loadOp = WGPULoadOp_Clear;
			attachment.storeOp = WGPUStoreOp_Store;
			attachment.clearValue = WGPUColor{ 0, 0, 0, 1 };
			WGPURenderPassDescriptor pass_descriptor{};
			pass_descriptor.colorAttachmentCount = 1;
			pass_descriptor.colorAttachments = &attachment;
			WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(encoder(), &pass_descriptor);
			if (display_view)
			{
				// Present: the display buffer blitted into the canvas texture, nearest filtered
				const f32 gamma = g_fxo->get<rsx::avconf>().gamma.load();
				const f32 rect[8] = { 0.f, 0.f, 1.f, 1.f, gamma };
				const u64 rect_offset = ring_allocate(m_uniform_ring, sizeof(rect), WGPUBufferUsage_Uniform, "RPCS3 RSX uniforms");
				ring_write(m_uniform_ring, rect_offset, rect, sizeof(rect));
				WGPURenderPipeline pipeline = get_blit_pipeline(WGPUTextureFormat_BGRA8Unorm, false);
				std::array<WGPUBindGroupEntry, 3> entries{};
				entries[0].binding = 0; entries[0].textureView = display_view;
				entries[1].binding = 1; entries[1].sampler = m_nearest_sampler;
				entries[2].binding = 2; entries[2].buffer = m_uniform_ring.buffer; entries[2].offset = rect_offset; entries[2].size = sizeof(rect);
				WGPUBindGroupDescriptor group_descriptor{};
				group_descriptor.layout = m_blit_layout;
				group_descriptor.entryCount = 3;
				group_descriptor.entries = entries.data();
				WGPUBindGroup group = wgpuDeviceCreateBindGroup(m_device, &group_descriptor);
				wgpuRenderPassEncoderSetPipeline(pass, pipeline);
				wgpuRenderPassEncoderSetBindGroup(pass, 0, group, 0, nullptr);
				wgpuRenderPassEncoderDraw(pass, 3, 1, 0, 0);
				wgpuBindGroupRelease(group);
			}
			wgpuRenderPassEncoderEnd(pass);
			wgpuRenderPassEncoderRelease(pass);
			wgpuTextureViewRelease(view);
			submit();
			{
				utils::frame_timing::phase_scope timing(utils::frame_timing::phase::present);
				rpcs3_web_direct_present(static_cast<u32>(m_presented), m_device, target);
			}
			if (surface_texture.texture)
			{
				wgpuTextureRelease(surface_texture.texture);
			}
			m_presented++;
		}
		else
		{
			rsx_log.error("WebGPU direct: wgpuSurfaceGetCurrentTexture status %d", static_cast<int>(surface_texture.status));
			submit();
		}
	}

	rsx::webgpu::set_current_frame_id(rsx::webgpu::current_frame_id() + 1);
	m_rtts.trim(m_surface_ops, rsx::problem_severity::low);

	// The host frame counter is what the runtime worker waits on for frame pacing
	if (info.emu_flip)
	{
		rsx::webgpu::host_command_queue().note_flip();
	}

	if (m_frame)
	{
		m_frame->flip(m_context, info.skip_frame);
	}

	rsx::thread::flip(info);
}
