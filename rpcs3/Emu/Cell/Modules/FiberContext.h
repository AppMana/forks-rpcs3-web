#pragma once

#include "util/types.hpp"
#include "util/v128.hpp"
#include "util/endian.hpp"

namespace fiber_firmware_abi
{
	// Context after the 16-byte header. The slot at +16 is untouched by
	// both routines. Store FP bits directly to preserve NaN payloads.
	struct alignas(16) saved_context
	{
		be_t<u64> stack, toc, reserved;
		be_t<u64> gpr[18];
		be_t<u64> link, condition;
		be_t<u64> fpr[18];
		be_t<u64> vrsave;
		be_t<v128> vr[12];

		template <typename Registers>
		void save(const Registers& regs)
		{
			stack = regs.gpr[1];
			toc = regs.gpr[2];
			link = regs.lr;
			condition = regs.cr.pack();
			vrsave = regs.vrsave;
			for (unsigned i = 0; i < 18; ++i)
			{
				gpr[i] = regs.gpr[14 + i];
				fpr[i] = std::bit_cast<u64>(regs.fpr[14 + i]);
			}
			for (unsigned i = 0; i < 12; ++i)
				vr[i] = regs.vr[20 + i];
		}

		template <typename Registers>
		void restore(Registers& regs) const
		{
			regs.gpr[1] = stack;
			regs.gpr[2] = toc;
			regs.lr = link;
			regs.cr.unpack(static_cast<u32>(condition));
			regs.vrsave = static_cast<u32>(vrsave);
			for (unsigned i = 0; i < 18; ++i)
			{
				regs.gpr[14 + i] = gpr[i];
				regs.fpr[14 + i] = std::bit_cast<f64>(fpr[i].value());
			}
			for (unsigned i = 0; i < 12; ++i)
				regs.vr[20 + i] = vr[i].value();
		}
	};
	static_assert(sizeof(saved_context) == 528 && offsetof(saved_context, link) == 168);
	static_assert(offsetof(saved_context, fpr) == 184 && offsetof(saved_context, vr) == 336);
}
