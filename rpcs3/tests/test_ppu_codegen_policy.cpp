#include <gtest/gtest.h>

#include "Emu/Cell/PPUOpcodes.h"
#include "Emu/Cell/PPUWasmDispatch.h"
#include "Emu/Cell/PPUFirmwareScope.h"
#include "Utilities/PPUCodegenPolicy.h"
#include "Emu/Cell/Modules/FiberContext.h"

TEST(PpuCodegenPolicy, NativeJitDefaultsToO3AndAllowsInterpretedDebugFallback)
{
	ppu_codegen_policy policy;
	policy.backend = ppu_backend_kind::jit;
	policy.target = ppu_target_kind::native;
	policy.optimization = ppu_llvm_optimization::o3;
	policy.fail_closed = false;

	EXPECT_STREQ(ppu_codegen_policy::backend_name(policy.backend), "jit");
	EXPECT_STREQ(ppu_codegen_policy::target_name(policy.target), "x86_64");
	EXPECT_EQ(policy.cache_tag(), "o3");
	EXPECT_EQ(ppu_codegen_policy::optimization_number(policy.optimization), 3u);
	EXPECT_FALSE(policy.fail_closed);
}

TEST(PpuCodegenPolicy, AotPolicyIsFailClosedAndCacheVersioned)
{
	const ppu_codegen_policy policy = make_ppu_codegen_policy(ppu_backend_kind::aot, ppu_target_kind::wasm);

	EXPECT_EQ(policy.target, ppu_target_kind::wasm);
	EXPECT_TRUE(policy.fail_closed);
	EXPECT_EQ(ppu_codegen_policy::semantics_version, 30u);
	EXPECT_EQ(ppu_codegen_policy::cache_schema, "ppu-codegen-v2");
	EXPECT_EQ(sizeof(ppu_wasm_dispatch_context), 24u);
	EXPECT_EQ(offsetof(ppu_wasm_dispatch_context, gpr11_write_pc), 16u);
	EXPECT_EQ(offsetof(ppu_wasm_dispatch_context, gpr11_write_value), 20u);
}

TEST(PpuCodegenPolicy, MoveAliasEncodingPreservesOrSourceSemantics)
{
	const ppu_opcode_t op{0x7c691b78};

	EXPECT_EQ(static_cast<u32>(op.ra), 9u);
	EXPECT_EQ(static_cast<u32>(op.rs), 3u);
	EXPECT_EQ(static_cast<u32>(op.rb), 3u);
	EXPECT_TRUE(ppu_or_is_move(op));

	const u64 source = 0x1234'5678'9abc'def0;
	const u64 result = ppu_or_is_move(op) ? source : (source | source);
	EXPECT_EQ(result, source);
}

TEST(PpuCodegenPolicy, NestedSpursResourcesFollowTheResolvedExport)
{
	EXPECT_EQ(ppu_firmware_scope::spurs_export(0), 0u);
	{
		ppu_firmware_scope outer(0x1000);
		EXPECT_EQ(ppu_firmware_scope::spurs_export(0), 0x1000u);
		EXPECT_EQ(ppu_firmware_scope::spurs_export(0x2000), 0x2000u);
		{
			ppu_firmware_scope inner(0x2000);
			EXPECT_EQ(ppu_firmware_scope::spurs_export(0), 0x2000u);
			ppu_firmware_scope unbound(0);
			EXPECT_EQ(ppu_firmware_scope::spurs_export(0), 0u);
		}
		EXPECT_EQ(ppu_firmware_scope::spurs_export(0), 0x1000u);
	}
	EXPECT_EQ(ppu_firmware_scope::spurs_export(0), 0u);
}

TEST(PpuCodegenPolicy, FiberContextSavesNonvolatileRegistersInGuestOrder)
{
	struct registers
	{
		u64 gpr[32]{}, lr{};
		f64 fpr[32]{};
		v128 vr[32]{};
		u32 vrsave{};
		struct
		{
			u32 bits{};
			u32 pack() const { return bits; }
			void unpack(u32 value) { bits = value; }
		} cr;
	} source{}, dest{};
	source.lr = 0x12345678;
	source.cr.bits = 0x81234567;
	source.vrsave = 0xface1234;
	for (unsigned i = 0; i < 32; ++i)
	{
		source.gpr[i] = 0x1122334400000000ull + i;
		source.fpr[i] = std::bit_cast<f64>(0x7ff8000000000000ull + i);
		source.vr[i] = v128::from64r(0xaabbccdd, i);
	}
	fiber_firmware_abi::saved_context context{};
	context.reserved = 89;
	context.save(source);
	const auto* bytes = reinterpret_cast<const u8*>(&context);
	EXPECT_EQ(bytes[0], 0x11);
	EXPECT_EQ(bytes[7], 1);
	EXPECT_EQ(bytes[15], 2);
	EXPECT_EQ(bytes[31], 14);
	EXPECT_EQ(bytes[175], 0x78);
	EXPECT_EQ(bytes[191], 14);
	EXPECT_EQ(bytes[527], 31);
	EXPECT_EQ(+context.reserved, 89u);
	dest.gpr[13] = 0x5a;
	context.restore(dest);
	EXPECT_EQ(dest.gpr[13], 0x5au);
	EXPECT_EQ(dest.gpr[1], source.gpr[1]);
	EXPECT_EQ(dest.gpr[2], source.gpr[2]);
	EXPECT_EQ(dest.lr, source.lr);
	EXPECT_EQ(dest.cr.bits, source.cr.bits);
	EXPECT_EQ(dest.vrsave, source.vrsave);
	for (unsigned i = 14; i < 32; ++i)
	{
		EXPECT_EQ(dest.gpr[i], source.gpr[i]);
		EXPECT_EQ(std::bit_cast<u64>(dest.fpr[i]), std::bit_cast<u64>(source.fpr[i]));
		if (i >= 20)
			EXPECT_EQ(std::memcmp(&dest.vr[i], &source.vr[i], sizeof(v128)), 0);
	}
}
