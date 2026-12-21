#include "stdafx.h"
#include "ModuleExtractor.h"
#include "ModuleLifter.h"
#include "ModuleCompiler.h"

#include "Emu/IdManager.h"
#include "Crypto/unedat.h"
#include "Crypto/sha1.h"
#include "Emu/Cell/PPUAnalyser.h"
#include "Emu/Cell/PPUOpcodes.h"
#include "Emu/Cell/PPUModule.h"
#include "Emu/Cell/SPUDisAsm.h"
#include "Emu/Cell/SPUAnalyser.h"
#include "Emu/Cell/SPURecompiler.h"
#include "Emu/Cell/SPUWasmAbi.h"
#include "Emu/system_config.h"
#include "Utilities/File.h"
#include "Utilities/PPUCodegenPolicy.h"
#include "Utilities/Thread.h"

#include <chrono>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include <zlib.h>

extern void ppu_initialize_modules(struct ppu_linkage_info* link);
extern const ppu_decoder<ppu_iname> g_ppu_iname;
extern const spu_decoder<spu_itype> g_spu_itype;

namespace
{
	namespace stdfs = std::filesystem;

	void find_spu_callback_tables(const std::vector<be_t<u32>>& image, std::set<u32>& entries)
	{
		for (u32 index = 0; index + 8 <= image.size(); ++index)
		{
			const auto op = [&](u32 offset) { return spu_opcode_t{+image[index + offset]}; };
			const auto is = [&](u32 offset, spu_itype::type type) { return g_spu_itype.decode(op(offset).opcode) == type; };
			if (!is(0, spu_itype::ANDI) || !is(1, spu_itype::LQD) ||
				!is(2, spu_itype::CEQI) || !is(3, spu_itype::ANDI) || !is(4, spu_itype::ANDI) ||
				!is(5, spu_itype::BRNZ) || !is(6, spu_itype::ROTQBY) || !is(7, spu_itype::BR))
			{
				continue;
			}
			const auto mask = op(0), load = op(1), check = op(2), guard = op(5), select = op(6);
			const u32 mask_bits = mask.si10;
			const u32 base = static_cast<u32>(load.si10 * 16);
			if (mask_bits < 8 || mask_bits > 0xfc || !std::has_single_bit(mask_bits + 4) ||
				base >= SPU_LS_SIZE || base + mask_bits >= SPU_LS_SIZE ||
				mask.rt != load.ra || check.ra != mask.rt || check.si10 != mask.si10 || guard.rt != check.rt ||
				select.rt != load.rt || select.ra != load.rt || select.rb != mask.rt || mask.rt == load.rt ||
				check.rt == mask.rt || check.rt == load.rt ||
				op(3).rt == mask.rt || op(3).rt == load.rt || op(4).rt == mask.rt || op(4).rt == load.rt)
			{
				continue;
			}

			// The masked byte displacement selects a word in the immutable
			// callback table before tail-calling the dispatcher.
			std::vector<u32> callbacks;
			for (u32 offset = 0; offset <= mask_bits; offset += 4)
			{
				const u32 target = image[(base + offset) / 4];
				if (target >= SPU_LS_SIZE || target % 4 || !image[target / 4] ||
					g_spu_itype.decode(image[target / 4]) == spu_itype::UNK)
				{
					callbacks.clear();
					break;
				}
				callbacks.push_back(target);
			}
			entries.insert(callbacks.begin(), callbacks.end());
		}
	}

	void find_spu_job_context_callbacks(const std::vector<be_t<u32>>& image, std::set<u32>& entries)
	{
		// The SPURS job manager passes a context in r3 to the job entry. Its
		// service vector starts 0x30 bytes into the context and contains nine
		// local-store function pointers followed by padding to a quadword.
		constexpr u32 service_vector_offset = 0x30;
		constexpr u32 service_count = 9;
		constexpr u32 vector_words = 12;
		for (u32 index = 0; index + 32 < image.size(); ++index)
		{
			const spu_opcode_t address{+image[index]};
			if (g_spu_itype.decode(address.opcode) != spu_itype::ILA || address.rt != 3 || (address.i18 & 15))
			{
				continue;
			}

			const u32 context = address.i18 / 4;
			const u32 table = context + service_vector_offset / 4;
			if (table + vector_words > image.size() ||
				image[table + 9] || image[table + 10] || image[table + 11])
			{
				continue;
			}

			std::set<u32> callbacks;
			for (u32 slot = 0; slot < service_count; ++slot)
			{
				const u32 target = image[table + slot];
				if (!target || (target & 3) || target >= image.size() * 4)
				{
					break;
				}
				const auto type = g_spu_itype.decode(image[target / 4]);
				if (type == spu_itype::STOP || type == spu_itype::UNK)
				{
					break;
				}
				callbacks.insert(target);
			}
			if (callbacks.size() != service_count)
			{
				continue;
			}

			bool initialized_context = false;
			for (u32 next = index + 1; next < index + 32; ++next)
			{
				const spu_opcode_t op{+image[next]};
				const auto type = g_spu_itype.decode(op.opcode);
				const u32 store_address = (op.i16 << 2) & 0x3fff0;
				if (type == spu_itype::STQA && store_address >= address.i18 &&
					store_address < address.i18 + service_vector_offset)
				{
					initialized_context = true;
				}
				if (type == spu_itype::BISL && op.rt == 0)
				{
					if (initialized_context)
					{
						entries.insert(callbacks.begin(), callbacks.end());
					}
					break;
				}
			}
		}
	}

	struct spu_position_bias
	{
		u32 entry;
		u32 base;
		u32 reg;
	};

	std::vector<spu_position_bias> find_spu_position_biases(const std::vector<be_t<u32>>& image)
	{
		std::vector<spu_position_bias> biases;
		for (u32 index = 0; index + 3 <= image.size(); ++index)
		{
			const spu_opcode_t nominal{+image[index]}, link{+image[index + 1]};
			const u32 pc = (index + 2) * 4;
			if (g_spu_itype.decode(nominal.opcode) != spu_itype::ILA ||
				g_spu_itype.decode(link.opcode) != spu_itype::BRSL || !link.rt || link.i16 != 1 ||
				nominal.i18 > pc || ((pc - nominal.i18) & 15))
			{
				continue;
			}
			for (u32 next = index + 2; next < std::min(index + 18, ::size32(image)); ++next)
			{
				const spu_opcode_t bias{+image[next]};
				if (g_spu_itype.decode(bias.opcode) == spu_itype::SF && bias.ra == nominal.rt && bias.rb == link.rt)
				{
					biases.push_back({index * 4, pc - nominal.i18, bias.rt});
					break;
				}
			}
		}
		return biases;
	}

	void find_spu_address_taken_entries(const std::vector<be_t<u32>>& image, std::set<u32>& entries,
		const std::vector<spu_position_bias>& biases)
	{
		const auto instruction = [&](u32 index) { return spu_opcode_t{+image[index]}; };
		const auto type = [](spu_opcode_t op) { return g_spu_itype.decode(op.opcode); };
		const auto has_return_hint = [&](u32 entry)
		{
			for (u32 slot = entry / 4; slot < std::min(entry / 4 + 5, ::size32(image)); ++slot)
			{
				const auto hint = instruction(slot);
				if (type(hint) != spu_itype::HBR || hint.ra != 0)
				{
					continue;
				}
				const u32 return_pc = spu_branch_target(slot * 4, static_cast<u32>(hint.roh) << 7 | hint.rt);
				const auto branch = instruction(return_pc / 4);
				const auto branch_type = type(branch);
				if (branch.ra == 0 && return_pc >= entry && return_pc - entry < 0x400 &&
					(branch_type == spu_itype::BI || branch_type == spu_itype::BIZ || branch_type == spu_itype::BINZ ||
						branch_type == spu_itype::BIHZ || branch_type == spu_itype::BIHNZ))
				{
					return true;
				}
			}
			return false;
		};
		const auto has_function_boundary = [&](u32 entry)
		{
			const u32 index = entry / 4;
			if ((entry & 7) || index < 2 || index + 4 > image.size())
			{
				return false;
			}
			const auto last = instruction(index - 1);
			const auto previous = type(last) == spu_itype::LNOP ? instruction(index - 2) : last;
			if (type(previous) != spu_itype::BR && (type(previous) != spu_itype::BI || previous.ra != 0))
			{
				return false;
			}
			for (u32 word = index; word < index + 4; ++word)
			{
				const auto decoded = type(instruction(word));
				if (decoded == spu_itype::STOP || decoded == spu_itype::UNK) return false;
			}
			return true;
		};
		const auto relocate = [&](u32 pc, u32 reg, u32 nominal) -> u32
		{
			for (auto it = biases.rbegin(); it != biases.rend(); ++it)
			{
				if (it->entry >= pc || it->reg != reg)
				{
					continue;
				}
				const u32 target = it->base + nominal;
				if (pc - it->entry <= 0x800 && target / 4 < image.size())
				{
					const auto target_type = type(instruction(target / 4));
					if (target_type != spu_itype::STOP && target_type != spu_itype::UNK)
					{
						return target;
					}
				}
				break;
			}
			return umax;
		};
		for (u32 index = 0; index + 5 <= image.size(); ++index)
		{
			const auto address = instruction(index);
			const u32 nominal_target = address.i18;
			if (type(address) != spu_itype::ILA || !nominal_target || (nominal_target & 3))
			{
				continue;
			}

			// Loads and inserts can be interleaved with independent operations.
			struct descriptor_origin
			{
				spu_opcode_t op{};
				u32 pc = 0;
			};
			std::array<descriptor_origin, 128> loads{};
			descriptor_origin descriptor_load;
			u32 relocated = umax;
			u32 relocated_target = umax;
			u32 inserted = umax;
			u32 inserted_target = umax;
			bool stored = false;
			const u32 limit = std::min(index + 65, ::size32(image));
			for (u32 next = index + 1; next < limit && !stored; ++next)
			{
				const auto op = instruction(next);
				switch (type(op))
				{
				case spu_itype::LQD:
				case spu_itype::LQX:
				case spu_itype::LQR:
					loads[op.rt] = {op, next * 4};
					break;
				case spu_itype::A:
					if (op.ra == address.rt || op.rb == address.rt)
					{
						relocated = op.rt;
						const u32 bias_reg = op.ra == address.rt ? +op.rb : +op.ra;
						relocated_target = relocate(index * 4, bias_reg, nominal_target);
						if (relocated_target != umax && (has_return_hint(relocated_target) || has_function_boundary(relocated_target)))
						{
							entries.insert(relocated_target);
						}
					}
					break;
				case spu_itype::SHUFB:
				{
					u32 target = umax;
					if (op.ra == relocated)
					{
						target = relocated_target;
					}
					else if (op.ra == address.rt && (has_return_hint(nominal_target) || has_function_boundary(nominal_target)))
					{
						target = nominal_target;
					}
					loads[op.rt4] = loads[op.rb];
					if (target != umax && loads[op.rb].op.opcode)
					{
						descriptor_load = loads[op.rb];
						inserted = op.rt4;
						inserted_target = target;
					}
					else if (op.rb == inserted)
					{
						inserted = op.rt4;
					}
					break;
				}
				case spu_itype::STQD:
					stored = op.rt == inserted && op.ra == descriptor_load.op.ra &&
						type(descriptor_load.op) == spu_itype::LQD && op.si10 == descriptor_load.op.si10;
					break;
				case spu_itype::STQX:
					stored = op.rt == inserted && op.ra == descriptor_load.op.ra &&
						type(descriptor_load.op) == spu_itype::LQX && op.rb == descriptor_load.op.rb;
					break;
				case spu_itype::STQR:
					stored = op.rt == inserted && type(descriptor_load.op) == spu_itype::LQR &&
						(spu_branch_target(next * 4, op.i16) & ~15u) ==
						(spu_branch_target(descriptor_load.pc, descriptor_load.op.i16) & ~15u);
					break;
				default:
					break;
				}
			}
			if (stored)
			{
				entries.insert(inserted_target);
			}
		}
	}

	void find_spu_pic_aliases(const std::vector<be_t<u32>>& image, std::set<u32>& entries,
		const std::vector<spu_position_bias>& biases)
	{
		for (u32 index = 2; index + 1 < image.size(); ++index)
		{
			const spu_opcode_t branch{+image[index]}, previous{+image[index - 2]};
			if (g_spu_itype.decode(branch.opcode) != spu_itype::BR ||
				g_spu_itype.decode(previous.opcode) != spu_itype::BI || previous.ra != 0 ||
				g_spu_itype.decode(image[index - 1]) != spu_itype::LNOP ||
				g_spu_itype.decode(image[index + 1]) != spu_itype::LNOP)
			{
				continue;
			}
			const u32 target = spu_branch_target(index * 4, branch.i16);
			if (std::any_of(biases.begin(), biases.end(), [&](const spu_position_bias& bias) { return target == bias.entry; }))
			{
				entries.insert(index * 4);
			}
		}
	}

	void find_spu_link_register_continuations(const std::vector<be_t<u32>>& image, std::set<u32>& entries)
	{
		for (u32 index = 0; index + 3 <= image.size(); ++index)
		{
			const spu_opcode_t address{+image[index]};
			if (g_spu_itype.decode(address.opcode) != spu_itype::ILA || address.rt != 0 || !address.i18 ||
				(address.i18 & 3) || address.i18 / 4 >= image.size())
			{
				continue;
			}
			const spu_opcode_t next{+image[index + 1]};
			const bool relocated = g_spu_itype.decode(next.opcode) == spu_itype::A && next.rt == 0 && next.ra == 0;
			const spu_opcode_t branch{+image[index + 1 + relocated]};
			switch (g_spu_itype.decode(branch.opcode))
			{
			case spu_itype::BR:
			case spu_itype::BRZ:
			case spu_itype::BRNZ:
			case spu_itype::BRHZ:
			case spu_itype::BRHNZ:
			case spu_itype::BI:
			case spu_itype::STOPD:
				break;
			default:
				continue;
			}
			const auto target_type = g_spu_itype.decode(image[address.i18 / 4]);
			if (target_type != spu_itype::STOP && target_type != spu_itype::UNK)
			{
				// Tail calls and STOPD can resume through an explicitly written LR.
				entries.insert(address.i18);
			}
		}
	}

	void find_spu_tail_call_entries(const std::vector<be_t<u32>>& image, std::set<u32>& entries)
	{
		for (u32 index = 4; index + 4 <= image.size(); index += 4)
		{
			const spu_opcode_t previous{+image[index - 1]}, first{+image[index]}, second{+image[index + 1]};
			const spu_opcode_t branch{+image[index + 2]}, padding{+image[index + 3]};
			if (g_spu_itype.decode(first.opcode) != spu_itype::IL || first.rt != 3 ||
				g_spu_itype.decode(second.opcode) != spu_itype::ILA || second.rt != 4 ||
				g_spu_itype.decode(branch.opcode) != spu_itype::BR ||
				g_spu_itype.decode(padding.opcode) != spu_itype::LNOP)
			{
				continue;
			}
			const auto previous_type = g_spu_itype.decode(previous.opcode);
			const bool after_return = previous_type == spu_itype::BI && previous.ra == 0;
			const bool after_tail = previous_type == spu_itype::LNOP &&
				g_spu_itype.decode(image[index - 2]) == spu_itype::BR;
			if (!after_return && !after_tail)
			{
				continue;
			}
			const u32 callee = spu_branch_target((index + 2) * 4, branch.i16);
			const auto callee_type = g_spu_itype.decode(image[callee / 4]);
			if (callee_type != spu_itype::STOP && callee_type != spu_itype::UNK)
			{
				// A quadword-aligned argument-binding stub after a return is a
				// separate callable entry, even when its address comes from PPU data.
				entries.insert(index * 4);
			}
		}
	}

	void find_spu_hinted_tail_entries(const std::vector<be_t<u32>>& image, std::set<u32>& entries)
	{
		for (u32 index = 2; index + 4 <= image.size(); index += 2)
		{
			const spu_opcode_t previous{+image[index - 2]};
			if (g_spu_itype.decode(previous.opcode) != spu_itype::BI || previous.ra != 0 ||
				g_spu_itype.decode(image[index - 1]) != spu_itype::LNOP)
			{
				continue;
			}
			for (u32 slot = index; slot < index + 4; ++slot)
			{
				const spu_opcode_t hint{+image[slot]};
				if (g_spu_itype.decode(hint.opcode) != spu_itype::HBRR)
				{
					continue;
				}
				const u32 branch_pc = spu_branch_target(slot * 4, static_cast<u32>(hint.r0h) << 7 | hint.rt);
				const spu_opcode_t branch{+image[branch_pc / 4]};
				if (branch_pc > slot * 4 && branch_pc - index * 4 < 0x80 &&
					g_spu_itype.decode(branch.opcode) == spu_itype::BR &&
					spu_branch_target(branch_pc, branch.i16) == spu_branch_target(slot * 4, hint.i16))
				{
					entries.insert(index * 4);
					break;
				}
			}
		}
	}

	// The SPURS job manager creates register-save and restore trampolines
	// by copying and adjusting a vector of four instruction templates.
	// Recover only loops with known inputs and a verified continuation.
	void find_spu_trampolines(const std::vector<be_t<u32>>& image,
		const std::function<void(u32, const std::vector<u32>&)>& emit)
	{
		for (u32 loop = 4; loop + 9 <= image.size(); ++loop)
		{
			const auto op = [&](u32 index) { return spu_opcode_t{+image[index]}; };
			const auto is = [&](u32 index, spu_itype::type type) { return g_spu_itype.decode(op(index).opcode) == type; };
			const u32 setup = loop - 4;
			const u32 load_index = is(setup, spu_itype::LQA) ? setup : setup + 1;
			const u32 base_index = load_index == setup ? setup + 1 : setup;
			if (!is(load_index, spu_itype::LQA) || !is(base_index, spu_itype::ILA) ||
				!is(loop - 2, spu_itype::ILA) || !is(loop - 1, spu_itype::ILA) ||
				!is(loop, spu_itype::SF) || !is(loop + 1, spu_itype::AI) ||
				!is(loop + 2, spu_itype::STQX) || !is(loop + 3, spu_itype::BRNZ) ||
				!is(loop + 4, spu_itype::ILHU) || !is(loop + 5, spu_itype::IOHL) ||
				!is(loop + 6, spu_itype::STQA) || !is(loop + 7, spu_itype::SYNC) ||
				!is(loop + 8, spu_itype::BRASL))
			{
				continue;
			}

			const auto load = op(load_index), base = op(base_index), count = op(loop - 2), stride = op(loop - 1);
			const auto sub = op(loop), decrement = op(loop + 1), store = op(loop + 2), repeat = op(loop + 3);
			const auto high = op(loop + 4), low = op(loop + 5), exit = op(loop + 6), call = op(loop + 8);
			const u32 start = base.i18, bytes = count.i18;
			const spu_opcode_t tail{(high.i16 << 16) | low.i16};
			if (std::set<u32>{load.rt, base.rt, count.rt, stride.rt}.size() != 4 ||
				sub.rt != load.rt || sub.rb != load.rt || sub.ra != stride.rt ||
				decrement.rt != count.rt || decrement.ra != count.rt || decrement.si10 != -16 ||
				store.rt != load.rt || store.ra != base.rt || store.rb != count.rt ||
				repeat.rt != count.rt || spu_branch_target((loop + 3) * 4, repeat.i16) != loop * 4 ||
				!bytes || ((start | bytes) & 15) || start + bytes + 16 > SPU_LS_SIZE ||
				high.rt != low.rt || high.rt != exit.rt || spu_ls_target(0, exit.i16) != start + bytes ||
				spu_branch_target(0, call.i16) != start || g_spu_itype.decode(tail.opcode) != spu_itype::BI ||
				tail.ra != call.rt || tail.de)
			{
				continue;
			}

			std::vector<u32> words(bytes / 4 + 4, tail.opcode);
			const u32 template_index = spu_ls_target(0, load.i16) / 4;
			for (u32 offset = 0; offset < bytes; offset += 4)
			{
				const u32 iteration = (bytes - (offset & ~15u)) / 16;
				words[offset / 4] = image[template_index + ((offset / 4) & 3)] - iteration * stride.i18;
			}
			const auto kind = g_spu_itype.decode(words.front());
			if ((kind == spu_itype::STQA || kind == spu_itype::LQA) &&
				std::all_of(words.begin(), words.begin() + bytes / 4, [&](u32 word) { return g_spu_itype.decode(word) == kind; }))
			{
				emit(start, words);
			}
		}
	}

	bool parse_file_offset(std::string_view text, u64& offset)
	{
		const bool hex = text.starts_with("0x") || text.starts_with("0X");
		if (hex) text.remove_prefix(2);
		const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), offset, hex ? 16 : 10);
		return error == std::errc{} && end == text.data() + text.size();
	}

	fs::file open_resource(const stdfs::path& path, bool decode_sdata)
	{
		fs::file input(path.string());
		if (input && decode_sdata)
		{
			auto resource = std::make_unique<EDATADecrypter>(std::move(input));
			if (resource->ReadHeader()) input.reset(std::move(resource));
		}
		return input;
	}

	[[noreturn]] void clean_exit(int code)
	{
		std::cout.flush();
		std::cerr.flush();
		std::fflush(stdout);
		std::fflush(stderr);
		std::_Exit(code);
	}

	bool read_all_bytes(const stdfs::path& p, std::vector<uint8_t>& out, std::string& err)
	{
		std::ifstream ifs(p, std::ios::binary | std::ios::ate);
		if (!ifs) { err = "Cannot open file: " + p.string(); return false; }
		const auto sz = static_cast<size_t>(ifs.tellg());
		out.resize(sz);
		ifs.seekg(0);
		if (sz > 0) ifs.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(sz));
		return true;
	}

	bool write_all_bytes(const stdfs::path& p, std::span<const uint8_t> data, std::string& err)
	{
		if (p.has_parent_path()) stdfs::create_directories(p.parent_path());
		std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
		if (!ofs) { err = "Cannot write file: " + p.string(); return false; }
		if (!data.empty()) ofs.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
		return true;
	}

	bool write_all_text(const stdfs::path& p, std::string_view text, std::string& err)
	{
		return write_all_bytes(p, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(text.data()), text.size()), err);
	}

	bool load_or_extract_descriptor(const stdfs::path& input, uint32_t prx_base, bool relocatable_wasm, ps3recomp::ModuleDescriptor& desc, std::string& err)
	{
		std::vector<uint8_t> bytes;
		if (!read_all_bytes(input, bytes, err)) return false;
		if (bytes.size() >= 8 && bytes[0] == 'P' && bytes[1] == 'S' && bytes[2] == '3' && bytes[3] == 'R')
		{
			return ps3recomp::deserialize_descriptor_binary(bytes, desc, err);
		}
		return ps3recomp::extract_from_bytes(bytes, input.filename().string(), prx_base, desc, err, relocatable_wasm);
	}

	void print_usage()
	{
		std::cerr <<
			"Usage:\n"
			"  ps3recomp hle-catalog <output.tsv>\n"
			"  ps3recomp extract  <elf_or_self> -o <out.ps3r> [--json <summary.json>] [--spu-ls-dir <dir>] [--prx-base 0x28000000] [--relocatable]\n"
			"  ps3recomp spu-ir   <local_store.ls> -o <ir_dir> [--entry <pc> ...] [--match-opcode <word>] [--follow-direct] [--allow-uncompiled-entries] [--verify-image <local_store.ls>] [--overlay-catalog <file>] [--entry-catalog <file>] [--program-catalog <file>]\n"
			"  ps3recomp spu-disasm <local_store.ls> --range START:END\n"
			"  ps3recomp spu-overlay <module_or_file> -o <local_store.ls> (--range <guest_start:end> | --file-range <start:end>) --load-at <ls_address> [--base-image <local_store.ls>] [--sdata] [--zlib-offset <offset>]\n"
			"  ps3recomp find-bytes <file> --signature <hex_bytes> [--zlib-streams] [--sdata]\n"
			"  ps3recomp spu-jobs <archive> -o <image_dir> [--base-image <local_store.ls>] [--sdata]\n"
			"  ps3recomp disasm   <in.ps3r|elf> --range START:END [--data] [--prx-base 0x28000000] [--relocatable]\n"
			"  ps3recomp plan     <in.ps3r|elf> -o <plan.json> [--prx-base 0x28000000] [--relocatable] [--shard-blocks 2048] [--plan-range START:END]\n"
			"  ps3recomp lift     <in.ps3r|elf> -o <lifted_dir> [--frontend llvm-ir|ghidra-cpp] [--shard-blocks 2048] [--relocatable]\n"
			"  ps3recomp compile  <lifted_dir>  -o <wasm_dir> [-j <threads>] [--shard-filter <text>] [--no-inline-reads] [--no-regions]\n"
			"  ps3recomp build    <elf_or_self> -o <wasm_dir> [--frontend llvm-ir|ghidra-cpp] [-j <threads>] [--prx-base 0x28000000] [--relocatable]\n"
			"  ps3recomp firmware <dev_flash_external_dir> -o <firmware_wasm_dir> [-j <threads>] [--shard-blocks 4096]\n"
			"    --return-dispatch --link-hle-exports  Link audited same-module PRX branches to the HLE bridge in the LLVM frontend.\n";
	}
}

int main(int argc, char** argv)
{
	if (argc == 3 && std::string_view(argv[1]) == "hle-catalog")
	{
		g_fxo->reset();
		ppu_module_manager::initialize_modules();
		std::string error;
		if (!write_all_text(argv[2], ppu_module_manager::aot_hle_catalog(), error))
		{
			std::cerr << "[hle-catalog] " << error << '\n';
			clean_exit(1);
		}
		clean_exit(0);
	}
	if (argc < 3)
	{
		print_usage();
		clean_exit(2);
	}

	g_fxo->reset();
	g_cfg.core.ppu_debug.set(false);
	g_cfg.core.llvm_logs.set(false);

	const std::string cmd = argv[1];
	const stdfs::path input_path = argv[2];
	stdfs::path out_path;
	stdfs::path json_path;
	stdfs::path spu_ls_dir;
	stdfs::path spu_base_image;
	std::optional<u32> spu_load_address;
	std::optional<std::pair<u64, u64>> spu_file_range;
	std::optional<u64> spu_zlib_offset;
	stdfs::path spu_verify_image;
	stdfs::path spu_overlay_catalog;
	stdfs::path spu_entry_catalog;
	bool allow_uncompiled_spu_entries = false;
	stdfs::path spu_program_catalog;
	std::string byte_signature;
	bool search_zlib_streams = false;
	bool decode_sdata = false;
	uint32_t prx_base = 0;
	bool relocatable_wasm = false;
	bool data_range = false;
	bool shard_blocks_explicit = false;
	bool frontend_explicit = false;
	std::string shard_filter;
	std::vector<std::pair<uint32_t, uint32_t>> plan_ranges;
	std::set<u32> spu_entries;
	std::optional<u32> match_spu_opcode;
	bool follow_spu_targets = false;
	uint32_t jobs = std::max<uint32_t>(1u, std::thread::hardware_concurrency() / 2u);
	ps3recomp::LiftOptions lift_opts;
	ps3recomp::CompileOptions comp_opts;

	for (int i = 3; i < argc; ++i)
	{
		const std::string arg = argv[i];
		if ((arg == "-o" || arg == "--output") && i + 1 < argc) out_path = argv[++i];
		else if (arg == "--json" && i + 1 < argc) json_path = argv[++i];
		else if (arg == "--spu-ls-dir" && i + 1 < argc) spu_ls_dir = argv[++i];
		else if (arg == "--signature" && i + 1 < argc && cmd == "find-bytes") byte_signature = argv[++i];
		else if (arg == "--zlib-streams" && cmd == "find-bytes") search_zlib_streams = true;
		else if (arg == "--sdata" && (cmd == "find-bytes" || cmd == "spu-overlay" || cmd == "spu-jobs")) decode_sdata = true;
		else if (arg == "--zlib-offset" && i + 1 < argc && cmd == "spu-overlay")
		{
			u64 offset = 0;
			if (!parse_file_offset(argv[++i], offset))
			{
				std::cerr << "[spu-overlay] invalid zlib offset\n";
				clean_exit(2);
			}
			spu_zlib_offset = offset;
		}
		else if (arg == "--file-range" && i + 1 < argc && cmd == "spu-overlay")
		{
			const std::string_view value = argv[++i];
			const size_t separator = value.find(':');
			u64 begin = 0, end = 0;
			if (separator == std::string_view::npos || !parse_file_offset(value.substr(0, separator), begin)
				|| !parse_file_offset(value.substr(separator + 1), end))
			{
				std::cerr << "[spu-overlay] invalid file range: " << value << "\n";
				clean_exit(2);
			}
			spu_file_range = {begin, end};
		}
		else if (arg == "--base-image" && i + 1 < argc && (cmd == "spu-overlay" || cmd == "spu-jobs")) spu_base_image = argv[++i];
		else if (arg == "--load-at" && i + 1 < argc && cmd == "spu-overlay")
		{
			const char* value = argv[++i];
			char* end = nullptr;
			const auto address = std::strtoull(value, &end, 0);
			if (end == value || *end || address >= SPU_LS_SIZE || (address & 3))
			{
				std::cerr << "[spu-overlay] invalid local-store address: " << value << "\n";
				clean_exit(2);
			}
			spu_load_address = static_cast<u32>(address);
		}
		else if (arg == "--follow-direct" && cmd == "spu-ir") follow_spu_targets = true;
		else if (arg == "--verify-image" && i + 1 < argc && cmd == "spu-ir") spu_verify_image = argv[++i];
		else if (arg == "--overlay-catalog" && i + 1 < argc && cmd == "spu-ir") spu_overlay_catalog = argv[++i];
		else if (arg == "--entry-catalog" && i + 1 < argc && cmd == "spu-ir") spu_entry_catalog = argv[++i];
		else if (arg == "--allow-uncompiled-entries" && cmd == "spu-ir") allow_uncompiled_spu_entries = true;
		else if (arg == "--program-catalog" && i + 1 < argc && cmd == "spu-ir") spu_program_catalog = argv[++i];
		else if (arg == "--match-opcode" && i + 1 < argc && cmd == "spu-ir")
		{
			const char* value = argv[++i];
			char* end = nullptr;
			const auto word = std::strtoull(value, &end, 0);
			if (end == value || *end || word > u32{umax})
			{
				std::cerr << "[spu-ir] invalid opcode: " << value << "\n";
				clean_exit(2);
			}
			match_spu_opcode = static_cast<u32>(word);
		}
		else if (arg == "--entry" && i + 1 < argc && cmd == "spu-ir")
		{
			const char* value = argv[++i];
			char* end = nullptr;
			const auto pc = std::strtoul(value, &end, 0);
			if (end == value || *end || pc >= SPU_LS_SIZE || (pc & 3))
			{
				std::cerr << "[spu-ir] invalid local-store entry: " << value << "\n";
				clean_exit(2);
			}
			spu_entries.insert(static_cast<u32>(pc));
		}
		else if (arg == "--prx-base" && i + 1 < argc) prx_base = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 0));
		else if (arg == "--relocatable") relocatable_wasm = true;
		else if (arg == "--data") data_range = true;
		else if (arg == "--frontend" && i + 1 < argc)
		{
			const std::string fe = argv[++i];
			frontend_explicit = true;
			if (fe == "llvm-ir") lift_opts.frontend = ps3recomp::LiftFrontend::LlvmIr;
			else if (fe == "ghidra-cpp") lift_opts.frontend = ps3recomp::LiftFrontend::GhidraCpp;
			else { std::cerr << "Unknown frontend: " << fe << "\n"; clean_exit(2); }
		}
		else if (arg == "--shard-blocks" && i + 1 < argc)
		{
			lift_opts.max_blocks_per_shard = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 0));
			shard_blocks_explicit = true;
		}
		else if (arg == "--ghidra-home" && i + 1 < argc) lift_opts.ghidra_home = argv[++i];
		else if (arg == "--ghidra-comments") lift_opts.ghidra_decomp_comments = true;
		else if (arg == "--no-jump-tables") lift_opts.recover_jump_tables = false;
		else if (arg == "--return-dispatch") lift_opts.return_to_dispatcher = true;
		else if (arg == "--link-hle-exports") lift_opts.link_hle_exports = true;
		else if (arg == "-j" && i + 1 < argc) jobs = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 0));
		else if (arg == "--shard-filter" && i + 1 < argc) shard_filter = argv[++i];
		else if (arg == "--no-inline-reads") comp_opts.inline_reads = false;
		else if (arg == "--inline-writes") comp_opts.inline_writes = true;
		else if (arg == "--static-lib") comp_opts.static_lib = true;
		else if (arg == "--no-regions") comp_opts.form_regions = false;
		else if (arg == "--no-opt") comp_opts.optimize_ir = false;
		else if ((arg == "--plan-range" || arg == "--range") && i + 1 < argc)
		{
			const std::string range = argv[++i];
			const auto colon = range.find(':');
			if (colon == std::string::npos)
			{
				std::cerr << "Invalid --plan-range: " << range << "\n";
				clean_exit(2);
			}
			plan_ranges.emplace_back(
				static_cast<uint32_t>(std::strtoul(range.substr(0, colon).c_str(), nullptr, 0)),
				static_cast<uint32_t>(std::strtoul(range.substr(colon + 1).c_str(), nullptr, 0)));
		}
		else { std::cerr << "Unknown argument: " << arg << "\n"; print_usage(); clean_exit(2); }
	}

	if (out_path.empty() && cmd != "disasm" && cmd != "spu-disasm" && cmd != "find-bytes")
	{
		std::cerr << "Missing required -o <output>\n";
		print_usage();
		clean_exit(2);
	}

	lift_opts.ranges = plan_ranges;
	if (lift_opts.link_hle_exports)
	{
		if ((cmd != "build" && cmd != "lift" && cmd != "firmware") || !lift_opts.return_to_dispatcher || lift_opts.frontend != ps3recomp::LiftFrontend::LlvmIr)
		{
			std::cerr << "--link-hle-exports requires build, lift, or firmware with --return-dispatch and the LLVM IR frontend\n";
			clean_exit(2);
		}
		g_fxo->reset();
		ppu_module_manager::initialize_modules();
	}

	const auto t0 = std::chrono::steady_clock::now();
	const auto elapsed_ms = [&]
	{
		return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
	};

	std::string err;
	if (cmd == "find-bytes" || cmd == "spu-jobs")
	{
		const bool extract_jobs = cmd == "spu-jobs";
		std::vector<u8> base_image;
		u32 jobs = 0;
		if (extract_jobs)
		{
			byte_signature = "c0dec0de";
			search_zlib_streams = true;
			base_image.resize(SPU_LS_SIZE);
			if (!spu_base_image.empty() && (!read_all_bytes(spu_base_image, base_image, err) || base_image.size() != SPU_LS_SIZE))
			{
				std::cerr << "[spu-jobs] invalid 256 KiB base image: " << spu_base_image << "\n";
				clean_exit(1);
			}
			stdfs::create_directories(out_path);
		}
		if (byte_signature.size() < 8 || byte_signature.size() > 128 || byte_signature.size() % 2)
		{
			std::cerr << "[find-bytes] --signature must contain 4 to 64 hexadecimal bytes\n";
			clean_exit(2);
		}
		std::string signature(byte_signature.size() / 2, '\0');
		for (size_t i = 0; i < signature.size(); ++i)
		{
			unsigned value = 0;
			const char* begin = byte_signature.data() + 2 * i;
			const auto [end, error] = std::from_chars(begin, begin + 2, value, 16);
			if (error != std::errc{} || end != begin + 2)
			{
				std::cerr << "[find-bytes] invalid hexadecimal signature\n";
				clean_exit(2);
			}
			signature[i] = static_cast<char>(value);
		}
		auto input = open_resource(input_path, decode_sdata);
		if (!input)
		{
			std::cerr << "[find-bytes] could not open " << input_path << "\n";
			clean_exit(1);
		}
		const u64 input_size = input.size();
		u64 read_offset = 0;
		std::vector<char> buffer(4 * 1024 * 1024);
		constexpr size_t max_zlib_input = 64 * 1024;
		constexpr u32 job_member_size = 0x8000;
		const size_t scan_overlap = extract_jobs ? max_zlib_input * (SPU_LS_SIZE / job_member_size) : max_zlib_input;
		std::vector<u8> inflated(search_zlib_streams ? SPU_LS_SIZE : 0);
		z_stream inflater{};
		if (search_zlib_streams && inflateInit(&inflater) != Z_OK)
		{
			std::cerr << "[find-bytes] could not initialize zlib\n";
			clean_exit(1);
		}
		size_t carried = 0;
		u64 file_offset = 0;
		while (read_offset < input_size)
		{
			const auto read = static_cast<size_t>(std::min<u64>(buffer.size() - carried, input_size - read_offset));
			if (input.read(buffer.data() + carried, read) != read)
			{
				std::cerr << "[find-bytes] could not read " << input_path << "\n";
				clean_exit(1);
			}
			read_offset += read;

			const std::string_view chunk(buffer.data(), carried + read);
			if (search_zlib_streams)
			{
				const auto inflate_member = [&](size_t pos)
				{
					if (pos + 1 >= chunk.size()) return false;
					const unsigned cmf = static_cast<u8>(buffer[pos]);
					const unsigned flags = static_cast<u8>(buffer[pos + 1]);
					if ((cmf & 0xf) != Z_DEFLATED || (cmf >> 4) > 7 || (flags & 0x20) || ((cmf << 8) | flags) % 31)
					{
						return false;
					}
					inflateReset(&inflater);
					inflater.next_in = reinterpret_cast<u8*>(buffer.data() + pos);
					inflater.avail_in = static_cast<uInt>(std::min(max_zlib_input, chunk.size() - pos));
					inflater.next_out = inflated.data();
					inflater.avail_out = static_cast<uInt>(inflated.size());
					return inflate(&inflater, Z_FINISH) == Z_STREAM_END;
				};
				const size_t scan_end = read_offset == input_size ? chunk.size() : chunk.size() - scan_overlap;
				for (size_t pos = 0; pos < scan_end && pos + 1 < chunk.size(); ++pos)
				{
					if (!inflate_member(pos)) continue;

					const std::string_view decoded(reinterpret_cast<const char*>(inflated.data()), inflater.total_out);
					if (extract_jobs)
					{
						constexpr u32 header_size = 0x30;
						if (decoded.size() < header_size || decoded.substr(0x20, signature.size()) != signature)
						{
							continue;
						}
						const auto word = [&](u32 offset)
						{
							be_t<u32> value;
							std::memcpy(&value, inflated.data() + offset, sizeof(value));
							return +value;
						};
						const u32 load = word(0x28);
						const u32 length = word(0x14);
						const u32 entry = word(0x10);
						// The header gives the local-store footprint. Compressed
						// streams can omit the uninitialized tail of that range.
						u32 initialized = std::min<u32>(length, decoded.size()) & ~3u;
						if ((load & 15) || (length & 15) || (entry & 3) ||
							load >= SPU_LS_SIZE || length > SPU_LS_SIZE - load ||
							entry < header_size || entry >= initialized || initialized - entry < 4)
						{
							continue;
						}
						const auto opcode = g_spu_itype.decode(word(entry));
						if (opcode == spu_itype::STOP || opcode == spu_itype::UNK)
						{
							continue;
						}
						auto image = base_image;
						std::memcpy(image.data() + load, inflated.data(), initialized);
						// A full member can be followed by another 32 KiB chunk
						// of the same job. Stop at an independent job or a short member.
						size_t member_end = pos + inflater.total_in;
						while (inflater.total_out == job_member_size && initialized < length && inflate_member(member_end))
						{
							const std::string_view part(reinterpret_cast<const char*>(inflated.data()), inflater.total_out);
							if (part.size() >= header_size && part.substr(0x20, signature.size()) == signature)
							{
								break;
							}
							const u32 available = std::min<u32>(length - initialized, part.size()) & ~3u;
							std::memcpy(image.data() + load + initialized, inflated.data(), available);
							initialized += available;
							member_end += inflater.total_in;
						}
						const auto file = out_path / fmt::format("job_%llx_pc_%05x.ls", file_offset + pos, load + entry);
						if (!write_all_bytes(file, image, err))
						{
							std::cerr << "[spu-jobs] " << err << "\n";
							clean_exit(1);
						}
						jobs++;
						continue;
					}
					for (size_t found = decoded.find(signature); found != std::string_view::npos; found = decoded.find(signature, found + 1))
					{
						std::cout << fmt::format("0x%016llx zlib bytes=%u decoded_offset=0x%x decoded_size=0x%x\n",
							file_offset + pos, inflater.total_in, found, inflater.total_out);
					}
				}
				carried = std::min(chunk.size(), scan_overlap);
			}
			else
			{
				for (size_t found = chunk.find(signature); found != std::string_view::npos; found = chunk.find(signature, found + 1))
				{
					std::cout << fmt::format("0x%016llx\n", file_offset + found);
				}
				carried = std::min(chunk.size(), signature.size() - 1);
			}
			file_offset += chunk.size() - carried;
			std::memmove(buffer.data(), chunk.data() + chunk.size() - carried, carried);
		}
		if (search_zlib_streams) inflateEnd(&inflater);
		if (extract_jobs)
		{
			std::cerr << fmt::format("[spu-jobs] extracted %u job images from %s\n", jobs, input_path.filename().string());
		}
		clean_exit(0);
	}

	if (cmd == "spu-overlay")
	{
		if (!spu_load_address || (spu_file_range ? !plan_ranges.empty() : plan_ranges.size() != 1 || decode_sdata || spu_zlib_offset))
		{
			std::cerr << "[spu-overlay] --load-at and exactly one source range are required\n";
			clean_exit(2);
		}
		const auto [begin, end] = spu_file_range ? *spu_file_range
			: std::pair<u64, u64>{plan_ranges.front().first, plan_ranges.front().second};
		if (end <= begin || (begin & 3) || (end & 3) || end - begin > SPU_LS_SIZE - *spu_load_address)
		{
			std::cerr << "[spu-overlay] source range does not fit in local store\n";
			clean_exit(2);
		}
		std::vector<uint8_t> local_store(SPU_LS_SIZE);
		if (!spu_base_image.empty() && (!read_all_bytes(spu_base_image, local_store, err) || local_store.size() != SPU_LS_SIZE))
		{
			std::cerr << "[spu-overlay] invalid 256 KiB base image: " << spu_base_image << "\n";
			clean_exit(1);
		}
		const auto destination = local_store.data() + *spu_load_address;
		if (spu_file_range)
		{
			auto input = open_resource(input_path, decode_sdata);
			if (!input)
			{
				std::cerr << "[spu-overlay] could not open " << input_path << "\n";
				clean_exit(1);
			}
			if (spu_zlib_offset)
			{
				const u64 file_size = input.size();
				const u64 offset = *spu_zlib_offset;
				std::vector<u8> compressed(offset < file_size ? std::min<u64>(file_size - offset, 64 * 1024) : 0);
				std::vector<u8> inflated(SPU_LS_SIZE);
				uLongf inflated_size = static_cast<uLongf>(inflated.size());
				if (compressed.empty() || input.read_at(offset, compressed.data(), compressed.size()) != compressed.size()
					|| uncompress(inflated.data(), &inflated_size, compressed.data(), compressed.size()) != Z_OK || end > inflated_size)
				{
					std::cerr << "[spu-overlay] could not read the requested decoded zlib range\n";
					clean_exit(1);
				}
				std::memcpy(destination, inflated.data() + begin, end - begin);
			}
			else if (input.read_at(begin, destination, end - begin) != end - begin)
			{
				std::cerr << "[spu-overlay] could not read the requested file range\n";
				clean_exit(1);
			}
		}
		else
		{
			ps3recomp::ModuleDescriptor desc;
			if (!load_or_extract_descriptor(input_path, prx_base, relocatable_wasm, desc, err))
			{
				std::cerr << "[spu-overlay] " << err << "\n";
				clean_exit(1);
			}
			const auto segment = std::find_if(desc.segments.begin(), desc.segments.end(), [&](const auto& seg)
			{
				return begin >= seg.vaddr && end - seg.vaddr <= std::min<size_t>(seg.filesz, seg.data.size());
			});
			if (segment == desc.segments.end())
			{
				std::cerr << "[spu-overlay] source range must be backed by a single file segment\n";
				clean_exit(1);
			}
			std::memcpy(destination, segment->data.data() + (begin - segment->vaddr), end - begin);
		}
		if (!write_all_bytes(out_path, local_store, err))
		{
			std::cerr << "[spu-overlay] " << err << "\n";
			clean_exit(1);
		}
		std::cerr << fmt::format("[spu-overlay] %s 0x%08llx:0x%08llx -> LS 0x%05x (%u bytes)\n",
			input_path.filename().string(), begin, end, *spu_load_address, end - begin);
		clean_exit(0);
	}

	if (cmd == "spu-disasm")
	{
		if (plan_ranges.size() != 1)
		{
			std::cerr << "[spu-disasm] exactly one --range is required\n";
			clean_exit(2);
		}
		const auto [begin, end] = plan_ranges.front();
		if (begin >= end || end > SPU_LS_SIZE || ((begin | end) & 3))
		{
			std::cerr << "[spu-disasm] invalid local-store range\n";
			clean_exit(2);
		}
		std::vector<u8> image;
		if (!read_all_bytes(input_path, image, err) || image.size() != SPU_LS_SIZE)
		{
			std::cerr << "[spu-disasm] expected a 256 KiB local-store image\n";
			clean_exit(1);
		}
		SPUDisAsm disasm(cpu_disasm_mode::dump, image.data());
		for (u32 pc = begin; pc < end; pc += 4)
		{
			disasm.disasm(pc);
			std::cout << disasm.last_opcode;
		}
		clean_exit(0);
	}

	if (cmd == "disasm")
	{
		if (plan_ranges.size() != 1 || plan_ranges[0].first >= plan_ranges[0].second)
		{
			std::cerr << "disasm requires exactly one --range START:END\n";
			clean_exit(2);
		}

		ps3recomp::ModuleDescriptor desc;
		if (!load_or_extract_descriptor(input_path, prx_base, relocatable_wasm, desc, err))
		{
			std::cerr << "[disasm] extract ERROR: " << err << "\n";
			clean_exit(1);
		}

		const auto [begin, end] = plan_ranges.front();
		std::ostringstream json;

		if (data_range)
		{
			if (end - begin > 4096)
			{
				std::cerr << "disasm --data range is limited to 4096 bytes\n";
				clean_exit(2);
			}

			std::vector<uint8_t> bytes(end - begin);
			if (!desc.read_bytes(begin, bytes.data(), static_cast<uint32_t>(bytes.size())))
			{
				std::cerr << "disasm --data range is not mapped\n";
				clean_exit(1);
			}

			static constexpr char hex[] = "0123456789abcdef";
			json << "{\"module\":\"" << desc.name << "\",\"begin\":" << begin << ",\"end\":" << end << ",\"hex\":\"";
			for (const uint8_t byte : bytes)
			{
				json << hex[byte >> 4] << hex[byte & 0xf];
			}
			json << "\",\"words\":[";
			bool first = true;
			for (size_t off = 0; off + 4 <= bytes.size(); off += 4)
			{
				const uint32_t word = (static_cast<uint32_t>(bytes[off]) << 24) |
					(static_cast<uint32_t>(bytes[off + 1]) << 16) |
					(static_cast<uint32_t>(bytes[off + 2]) << 8) |
					static_cast<uint32_t>(bytes[off + 3]);
				if (!first) json << ',';
				first = false;
				json << "{\"addr\":" << (begin + off) << ",\"word\":" << word << '}';
			}
			json << "]}\n";
			std::cout << json.str();
			clean_exit(0);
		}

		json << "{\"module\":\"" << desc.name << "\",\"begin\":" << begin << ",\"end\":" << end << ",\"instructions\":[";
		bool first = true;
		for (uint32_t addr = begin; addr < end; addr += 4)
		{
			uint32_t word = 0;
			if (!desc.read_u32_be(addr, word))
			{
				continue;
			}
			const ppu_opcode_t op{word};
			if (!first) json << ',';
			first = false;
			json << "{\"addr\":" << addr << ",\"word\":" << word << ",\"opcode\":\"" << g_ppu_iname.decode(word)
			     << "\",\"rd\":" << +op.rd << ",\"ra\":" << +op.ra << ",\"rb\":" << +op.rb
			     << ",\"simm16\":" << op.simm16 << ",\"bt24\":" << op.bt24 << '}';
		}
		json << "]}\n";
		std::cout << json.str();
		clean_exit(0);
	}

	if (cmd == "spu-ir")
	{
		std::vector<uint8_t> input;
		if ((!follow_spu_targets && spu_entries.empty()) || !read_all_bytes(input_path, input, err) || input.size() != SPU_LS_SIZE)
		{
			std::cerr << "[spu-ir] need a 256 KiB local-store image and --entry or --follow-direct: " << input_path << "\n";
			clean_exit(1);
		}
		std::vector<be_t<u32>> local_store(SPU_LS_SIZE / sizeof(u32));
		std::memcpy(local_store.data(), input.data(), input.size());
		std::vector<u8> verification_image;
		if (!spu_verify_image.empty() &&
			(!read_all_bytes(spu_verify_image, verification_image, err) || verification_image.size() != SPU_LS_SIZE))
		{
			std::cerr << "[spu-ir] invalid 256 KiB verification image: " << spu_verify_image << "\n";
			clean_exit(1);
		}
		if (match_spu_opcode)
		{
			std::erase_if(spu_entries, [&](u32 pc)
			{
				const u32 opcode = local_store[pc / sizeof(u32)];
				if (opcode == *match_spu_opcode) return false;
				std::cerr << fmt::format("[spu-ir] skipped %s at LS PC 0x%05x (opcode 0x%08x)\n", input_path.string(), pc, opcode);
				return true;
			});
			if (spu_entries.empty()) clean_exit(0);
		}

#ifdef _WIN32
		const bool configured = _putenv_s("RPCS3_SPU_WASM_AOT_IR", "1") == 0
			&& _putenv_s("RPCS3_SPU_WASM_AOT_DIR", out_path.string().c_str()) == 0;
#else
		const bool configured = setenv("RPCS3_SPU_WASM_AOT_IR", "1", 1) == 0
			&& setenv("RPCS3_SPU_WASM_AOT_DIR", out_path.c_str(), 1) == 0;
#endif
		if (!configured)
		{
			std::cerr << "[spu-ir] could not configure the Wasm IR emitter\n";
			clean_exit(1);
		}

		g_cfg.core.spu_cache.set(false);
		if (const char* bsz = std::getenv("RPCS3_SPU_BLOCK_SIZE"))
		{
			const std::string_view v(bsz);
			if (v == "mega")
				g_cfg.core.spu_block_size.set(spu_block_size_type::mega);
			else if (v == "giga")
				g_cfg.core.spu_block_size.set(spu_block_size_type::giga);
			else if (v == "safe")
				g_cfg.core.spu_block_size.set(spu_block_size_type::safe);
		}
		g_fxo->init<spu_runtime>();
		auto compiler = spu_recompiler_base::make_llvm_recompiler();
		if (!compiler)
		{
			std::cerr << "[spu-ir] LLVM SPU recompiler unavailable\n";
			clean_exit(1);
		}
		compiler->init();
		if (const char* option = std::getenv("RPCS3_SPU_WASM_GUARD_LITERALS"); option && std::string_view(option) == "1")
		{
			spu_llvm_set_wasm_literal_image(input.data());
		}
		const u32 supplied_entry = spu_entries.empty() ? 0 : *spu_entries.begin();
		const auto decodes_at = [&](u32 target)
		{
			return target < SPU_LS_SIZE && !(target & 3) && local_store[target / sizeof(u32)] &&
				g_spu_itype.decode(local_store[target / sizeof(u32)]) != spu_itype::UNK;
		};
		const auto biases = find_spu_position_biases(local_store);
		if (follow_spu_targets)
		{
			const auto explicit_entries = spu_entries;
			find_spu_callback_tables(local_store, spu_entries);
			find_spu_job_context_callbacks(local_store, spu_entries);
			for (const auto& bias : biases)
			{
				spu_entries.insert(bias.entry);
			}
			find_spu_address_taken_entries(local_store, spu_entries, biases);
			find_spu_pic_aliases(local_store, spu_entries, biases);
			find_spu_link_register_continuations(local_store, spu_entries);
			find_spu_tail_call_entries(local_store, spu_entries);
			find_spu_hinted_tail_entries(local_store, spu_entries);
			// Address discovery scans images that also contain literal tables.
			// Only inferred entries may be discarded on a decode failure.
			std::erase_if(spu_entries, [&](u32 pc) { return !explicit_entries.contains(pc) && !decodes_at(pc); });
		}
		// SDK position-independent images begin their text with an identity
		// quadword of four ILA instructions writing r2.
		std::optional<u32> overlay_base;
		if (!spu_overlay_catalog.empty())
		{
			for (u32 i = 0; i + 4 <= local_store.size() && i * 4 <= supplied_entry; i += 4)
			{
				const auto identity = local_store.begin() + i;
				if (std::all_of(identity, identity + 4, [](const auto& word) { return (+word & 0xfe00007f) == 0x42000002; }))
				{
					overlay_base = i * 4;
				}
			}
		}
		if (overlay_base && std::none_of(biases.begin(), biases.end(), [&](const auto& bias)
		{
			return bias.base == 0 && bias.entry >= *overlay_base;
		}))
		{
			overlay_base.reset();
		}
		std::string overlay_entries;
		std::string program_catalog = "[";
		const auto record_program = [&](const spu_program& program)
		{
			if (spu_program_catalog.empty() || program.data.empty()) return;
			sha1_context ctx;
			u8 digest[20];
			sha1_starts(&ctx);
			sha1_update(&ctx, reinterpret_cast<const u8*>(program.data.data()), program.data.size() * sizeof(u32));
			sha1_finish(&ctx, digest);
			if (program_catalog.size() != 1) program_catalog += ',';
			fmt::append(program_catalog, "{\"symbol\":\"__spu-0x%05x-%s\",\"pc\":%u,\"instructions\":%u}",
				program.entry_point, fmt::base57(digest), program.entry_point, ::size32(program.data));
		};
		u32 overlay_extent = 0;
		if (spu_entries.empty())
		{
			std::cerr << "[spu-ir] no callable entries recovered from " << input_path << "\n";
			clean_exit(1);
		}
		std::vector<u32> pending(spu_entries.begin(), spu_entries.end());
		std::vector<u32> failed_entries;
		const auto enqueue = [&](u32 target)
		{
			if (decodes_at(target) && spu_entries.insert(target).second)
			{
				pending.push_back(target);
			}
		};
		for (size_t i = 0; i < pending.size(); ++i)
		{
			const u32 pc = pending[i];
			const usz previous_overlay_size = overlay_entries.size();
			const usz previous_program_size = program_catalog.size();
			const u32 previous_overlay_extent = overlay_extent;
			std::map<u32, std::vector<u32>> targets;
			std::vector<u32> dispatch_targets;
			auto program = compiler->analyse(local_store.data(), pc, follow_spu_targets ? &targets : nullptr,
				follow_spu_targets ? &dispatch_targets : nullptr);
			if (overlay_base && !program.data.empty() && program.lower_bound >= *overlay_base)
			{
				overlay_extent = std::max(overlay_extent, program.lower_bound - *overlay_base + ::size32(program.data) * 4);
				sha1_context ctx;
				u8 digest[20];
				sha1_starts(&ctx);
				sha1_update(&ctx, reinterpret_cast<const u8*>(program.data.data()), program.data.size() * sizeof(u32));
				sha1_finish(&ctx, digest);
				if (!overlay_entries.empty()) overlay_entries += ',';
				fmt::append(overlay_entries, "[%u,%u,\"__spu-0x%05x-%s\"]", pc - *overlay_base,
					+local_store[pc / 4], pc, fmt::base57(digest));
			}
			if (!verification_image.empty())
			{
				u32 differences = 0;
				u32 first = umax;
				for (u32 i = 0; i < program.data.size(); ++i)
				{
					const u32 address = program.lower_bound + 4 * i;
					u32 live;
					std::memcpy(&live, verification_image.data() + address, sizeof(live));
					if (program.data[i] && program.data[i] != live)
					{
						if (!differences++) first = address;
					}
				}
				std::cerr << fmt::format("[spu-ir] verification LS PC 0x%05x span=0x%05x+0x%x differences=%u first=0x%x\n",
					pc, program.lower_bound, program.data.size() * 4, differences, first);
			}
			record_program(program);
			if (program.data.empty() || !compiler->compile(std::move(program)))
			{
				std::cerr << "[spu-ir] compilation failed for " << input_path << " at LS PC 0x" << std::hex << pc << "\n";
				if (!allow_uncompiled_spu_entries)
					clean_exit(1);
				overlay_entries.resize(previous_overlay_size);
				program_catalog.resize(previous_program_size);
				overlay_extent = previous_overlay_extent;
				failed_entries.push_back(pc);
				continue;
			}
			for (const auto& [block, exits] : targets)
			{
				for (const u32 target : exits)
				{
					enqueue(target);
				}
			}
			for (const u32 target : dispatch_targets)
			{
				enqueue(target);
			}
		}
		for (u32 pc : failed_entries)
			spu_entries.erase(pc);
		if (!spu_overlay_catalog.empty())
		{
			const auto data = overlay_base && !overlay_entries.empty()
				? fmt::format("{\"signature\":[%u,%u,%u,%u],\"extent\":%u,\"entries\":[%s]}\n",
					+local_store[*overlay_base / 4], +local_store[*overlay_base / 4 + 1],
					+local_store[*overlay_base / 4 + 2], +local_store[*overlay_base / 4 + 3], overlay_extent, overlay_entries)
				: "null\n";
			if (!write_all_text(spu_overlay_catalog, data, err))
			{
				std::cerr << "[spu-ir] " << err << "\n";
				clean_exit(1);
			}
		}
		if (!spu_entry_catalog.empty())
		{
			std::string data = "[";
			for (const u32 pc : spu_entries)
			{
				if (data.size() != 1) data += ',';
				fmt::append(data, "%u", pc);
			}
			data += "]\n";
			if (!write_all_text(spu_entry_catalog, data, err))
			{
				std::cerr << "[spu-ir] " << err << "\n";
				clean_exit(1);
			}
		}
		u32 trampolines = 0;
		if (follow_spu_targets)
		{
			find_spu_trampolines(local_store, [&](u32 entry, const std::vector<u32>& words)
			{
				auto image = local_store;
				std::copy(words.begin(), words.end(), image.begin() + entry / 4);
				auto program = compiler->analyse(image.data(), entry);
				record_program(program);
				if (program.data.empty() || !compiler->compile(std::move(program)))
				{
					std::cerr << "[spu-ir] compilation failed for synthesized trampoline in " << input_path << "\n";
					clean_exit(1);
				}
				++trampolines;
			});
		}
		if (const auto count = spu_llvm_guarded_shuffle_count())
		{
			std::cout << "[ps3recomp spu-ir] guarded byte shuffles: " << count << '\n';
		}
		spu_llvm_set_wasm_literal_image(nullptr);
		if (!spu_program_catalog.empty() && !write_all_text(spu_program_catalog, program_catalog + "]\n", err))
		{
			std::cerr << "[spu-ir] " << err << "\n";
			clean_exit(1);
		}
		std::cerr << "[ps3recomp spu-ir] exported " << spu_entries.size() << " SPU entries and "
		          << trampolines << " synthesized trampolines from " << input_path << "\n";
		clean_exit(0);
	}

	if (cmd == "extract")
	{
		ps3recomp::ModuleDescriptor desc;
		if (!load_or_extract_descriptor(input_path, prx_base, relocatable_wasm, desc, err))
		{
			std::cerr << "[extract] ERROR: " << err << "\n";
			clean_exit(1);
		}
		const auto bin = ps3recomp::serialize_descriptor_binary(desc);
		if (!write_all_bytes(out_path, bin, err))
		{
			std::cerr << "[extract] ERROR: " << err << "\n";
			clean_exit(1);
		}
		if (!spu_ls_dir.empty())
		{
			for (size_t i = 0; i < desc.spu_images.size(); ++i)
			{
				const auto& spu = desc.spu_images[i];
				const auto filename = fmt::format("spu_%zu_pc_%05x.ls", i, spu.entry_pc);
				if (!write_all_bytes(spu_ls_dir / filename, spu.ls_image, err))
				{
					std::cerr << "[extract] ERROR: " << err << "\n";
					clean_exit(1);
				}
			}
		}
		const std::string summary = ps3recomp::format_descriptor_json_summary(desc);
		if (!json_path.empty() && !write_all_text(json_path, summary, err))
		{
			std::cerr << "[extract] ERROR: " << err << "\n";
			clean_exit(1);
		}
		std::cout << summary;
		std::cerr << "[ps3recomp extract] " << desc.name << ": " << desc.stubs.size() << " HLE/PRX stubs, "
		          << desc.opds.size() << " OPDs, " << desc.spu_images.size() << " SPU images (" << elapsed_ms() << " ms)\n";
		clean_exit(0);
	}

	if (cmd == "plan")
	{
		ps3recomp::ModuleDescriptor desc;
		if (!load_or_extract_descriptor(input_path, prx_base, relocatable_wasm, desc, err))
		{
			std::cerr << "[plan] extract ERROR: " << err << "\n";
			clean_exit(1);
		}

		std::vector<ps3recomp::BlockPlanEntry> blocks;
		ps3recomp::PlanDiagnostics diagnostics;
		std::string clean_mod;
		uint32_t splits = 0;
		if (!ps3recomp::plan_module_blocks(desc, lift_opts, blocks, clean_mod, splits, err, &diagnostics))
		{
			std::cerr << "[plan] ERROR: " << err << "\n";
			clean_exit(1);
		}

		std::ostringstream json;
		const auto append_functions = [&](std::string_view name, const std::vector<ps3recomp::PlannedFunctionInfo>& funcs)
		{
			json << "\"" << name << "\":[";
			for (size_t i = 0; i < funcs.size(); ++i)
			{
				const auto& fn = funcs[i];
				if (i) json << ',';
				json << "{\"addr\":" << fn.addr << ",\"toc\":" << fn.toc << ",\"size\":" << fn.size << ",\"blocks\":" << fn.blocks << '}';
			}
			json << ']';
		};

		json << "{\"module\":\"" << clean_mod << "\",\"blocks\":" << blocks.size() << ",\"splits\":" << splits
		     << ",\"mergedFunctions\":" << diagnostics.merged_functions << ',';
		json << "\"mergeGroups\":[";
		for (size_t i = 0; i < diagnostics.merge_groups.size(); ++i)
		{
			const auto& group = diagnostics.merge_groups[i];
			if (i) json << ',';
			json << "{\"addr\":" << group.addr << ",\"size\":" << group.size << ",\"members\":" << group.members << '}';
		}
		json << "],";
		append_functions("analyzerFunctions", diagnostics.analyzer_functions);
		json << ',';
		append_functions("compileFunctions", diagnostics.compile_functions);
		json << ",\"selectedBlocks\":[";
		bool first_block = true;
		for (const auto& block : blocks)
		{
			const bool selected = std::any_of(plan_ranges.begin(), plan_ranges.end(), [&](const auto& range)
			{
				return block.addr < range.second && block.addr + block.size > range.first;
			});
			if (!selected) continue;
			if (!first_block) json << ',';
			first_block = false;
			json << "{\"addr\":" << block.addr << ",\"size\":" << block.size << ",\"functionAddr\":" << block.function_addr
			     << ",\"functionSize\":" << block.function_size << '}';
		}
		json << ']';
		json << "}\n";
		if (!write_all_text(out_path, json.str(), err))
		{
			std::cerr << "[plan] write ERROR: " << err << "\n";
			clean_exit(1);
		}
		std::cout << "{\"module\":\"" << clean_mod << "\",\"blocks\":" << blocks.size() << ",\"splits\":" << splits
		          << ",\"analyzerFunctions\":" << diagnostics.analyzer_functions.size()
		          << ",\"mergedFunctions\":" << diagnostics.merged_functions
		          << ",\"compileFunctions\":" << diagnostics.compile_functions.size() << "}\n";
		std::cerr << "[ps3recomp plan] " << desc.name << ": " << blocks.size() << " blocks, "
		          << diagnostics.analyzer_functions.size() << " analyzer functions -> "
		          << diagnostics.compile_functions.size() << " compile functions (" << elapsed_ms() << " ms)\n";
		clean_exit(0);
	}

	if (cmd == "lift")
	{
		ps3recomp::ModuleDescriptor desc;
		if (!load_or_extract_descriptor(input_path, prx_base, relocatable_wasm, desc, err))
		{
			std::cerr << "[lift] ERROR: " << err << "\n";
			clean_exit(1);
		}
		ps3recomp::LiftResult lifted;
		if (!ps3recomp::lift_module(desc, lift_opts, lifted, err))
		{
			std::cerr << "[lift] ERROR: " << err << "\n";
			clean_exit(1);
		}
		stdfs::create_directories(out_path);
		if (!write_all_bytes(out_path / "descriptor.ps3r", ps3recomp::serialize_descriptor_binary(desc), err))
		{
			std::cerr << "[lift] ERROR: " << err << "\n";
			clean_exit(1);
		}
		std::ostringstream idx;
		idx << "{\n  \"frontend\": \"" << (lift_opts.frontend == ps3recomp::LiftFrontend::GhidraCpp ? "ghidra-cpp" : "llvm-ir") << "\",\n"
		    << "  \"totalBlocks\": " << lifted.total_blocks << ",\n"
		    << "  \"jumpTables\": " << desc.jump_tables.size() << ",\n"
		    << "  \"jumpTableSplits\": " << lifted.jump_table_splits << ",\n"
		    << "  \"shards\": [\n";
		for (size_t i = 0; i < lifted.ppu_shards.size(); ++i)
		{
			const auto& s = lifted.ppu_shards[i];
			const std::string ext = (s.frontend == ps3recomp::LiftFrontend::GhidraCpp) ? ".cpp" : ".ll";
			const std::string fname = s.symbol_suffix + ext;
			if (!write_all_text(out_path / fname, s.text, err))
			{
				std::cerr << "[lift] ERROR: " << err << "\n";
				clean_exit(1);
			}
			if (i > 0) idx << ",\n";
			idx << "    { \"shardName\": \"" << s.shard_name << "\", \"symbolSuffix\": \"" << s.symbol_suffix
			    << "\", \"file\": \"" << fname << "\", \"blocks\": " << s.block_addrs.size() << " }";
		}
		idx << "\n  ]\n}\n";
		if (!write_all_text(out_path / "lifted.json", idx.str(), err))
		{
			std::cerr << "[lift] ERROR: " << err << "\n";
			clean_exit(1);
		}
		std::cout << idx.str();
		std::cerr << "[ps3recomp lift] " << desc.name << ": lifted " << lifted.total_blocks << " blocks into "
		          << lifted.ppu_shards.size() << " shards, " << desc.jump_tables.size() << " jump tables (" << elapsed_ms() << " ms)\n";
		clean_exit(0);
	}

	if (cmd == "compile")
	{
		ps3recomp::ModuleDescriptor desc;
		if (!load_or_extract_descriptor(input_path / "descriptor.ps3r", 0, relocatable_wasm, desc, err))
		{
			std::cerr << "[compile] ERROR: " << err << "\n";
			clean_exit(1);
		}
		ps3recomp::LiftResult lifted;
		std::vector<stdfs::path> shard_files;
		for (const auto& entry : stdfs::directory_iterator(input_path))
		{
			const auto ext = entry.path().extension().string();
			if ((ext == ".ll" || ext == ".cpp")
				&& (shard_filter.empty() || entry.path().filename().string().find(shard_filter) != std::string::npos))
			{
				shard_files.push_back(entry.path());
			}
		}
		std::sort(shard_files.begin(), shard_files.end());
		for (size_t i = 0; i < shard_files.size(); ++i)
		{
			ps3recomp::LiftedShard s;
			s.symbol_suffix = shard_files[i].stem().string();
			s.shard_name = s.symbol_suffix;
			s.frontend = (shard_files[i].extension() == ".cpp") ? ps3recomp::LiftFrontend::GhidraCpp : ps3recomp::LiftFrontend::LlvmIr;
			std::vector<uint8_t> raw;
			if (!read_all_bytes(shard_files[i], raw, err)) { std::cerr << err << "\n"; clean_exit(1); }
			s.text.assign(reinterpret_cast<const char*>(raw.data()), raw.size());
			// Count defined __0x blocks in text for summary reporting
			size_t p = 0;
			while ((p = s.text.find("void @__0x", p)) != std::string::npos) { s.block_addrs.push_back(0); p += 10; }
			p = 0;
			while ((p = s.text.find("void __0x", p)) != std::string::npos) { s.block_addrs.push_back(0); p += 9; }
			// Subtract forward declarations in .cpp
			if (s.frontend == ps3recomp::LiftFrontend::GhidraCpp) s.block_addrs.resize(s.block_addrs.size() / 2);
			lifted.total_blocks += static_cast<uint32_t>(s.block_addrs.size());
			lifted.ppu_shards.push_back(std::move(s));
		}

		ps3recomp::CompileResult compiled;
		if (!ps3recomp::compile_lifted_module(desc, lifted, comp_opts, jobs, compiled, err))
		{
			std::cerr << "[compile] ERROR: " << err << "\n";
			clean_exit(1);
		}
		stdfs::create_directories(out_path);
		for (const auto& p : compiled.parts)
		{
			if (!write_all_bytes(out_path / p.filename, p.wasm_bytes, err))
			{
				std::cerr << "[compile] ERROR: " << err << "\n";
				clean_exit(1);
			}
		}
		if (!write_all_text(out_path / "manifest.json", compiled.manifest_json, err))
		{
			std::cerr << "[compile] ERROR: " << err << "\n";
			clean_exit(1);
		}
		std::cout << compiled.manifest_json;
		std::cerr << "[ps3recomp compile] " << desc.name << ": linked " << compiled.parts.size() << " Wasm parts ("
		          << compiled.total_blocks << " blocks, " << compiled.total_hle_calls << " HLE calls lowered, "
		          << compiled.total_jump_tables << " jump tables lowered, " << compiled.total_region_links << " region links) in "
		          << elapsed_ms() << " ms\n";
		clean_exit(0);
	}

	if (cmd == "build")
	{
		ps3recomp::ModuleDescriptor desc;
		if (!load_or_extract_descriptor(input_path, prx_base, relocatable_wasm, desc, err))
		{
			std::cerr << "[build] extract ERROR: " << err << "\n";
			clean_exit(1);
		}
		const auto t_ext = elapsed_ms();
		ps3recomp::LiftResult lifted;
		if (!ps3recomp::lift_module(desc, lift_opts, lifted, err))
		{
			std::cerr << "[build] lift ERROR: " << err << "\n";
			clean_exit(1);
		}
		const auto t_lift = elapsed_ms();
		ps3recomp::CompileResult compiled;
		if (!ps3recomp::compile_lifted_module(desc, lifted, comp_opts, jobs, compiled, err))
		{
			std::cerr << "[build] compile ERROR: " << err << "\n";
			clean_exit(1);
		}
		stdfs::create_directories(out_path);
		if (comp_opts.static_lib)
		{
			std::string clean_base = desc.name;
			for (char& c : clean_base)
			{
				if (!std::isalnum(static_cast<unsigned char>(c))) c = '_';
			}
			if (clean_base.empty()) clean_base = "module";
			if (!write_all_bytes(out_path / ("lib" + clean_base + "_static.a"), compiled.static_archive_bytes, err))
			{
				std::cerr << "[build] write archive ERROR: " << err << "\n";
				clean_exit(1);
			}
			if (!write_all_text(out_path / (clean_base + "_static_register.cpp"), compiled.static_register_cpp, err))
			{
				std::cerr << "[build] write register cpp ERROR: " << err << "\n";
				clean_exit(1);
			}
		}
		else
		{
			for (const auto& p : compiled.parts)
			{
				if (!write_all_bytes(out_path / p.filename, p.wasm_bytes, err))
				{
					std::cerr << "[build] write ERROR: " << err << "\n";
					clean_exit(1);
				}
			}
		}
		if (!write_all_text(out_path / "manifest.json", compiled.manifest_json, err))
		{
			std::cerr << "[build] manifest ERROR: " << err << "\n";
			clean_exit(1);
		}
		std::cout << compiled.manifest_json;
		std::cerr << "[ps3recomp build] " << desc.name << ": " << compiled.total_blocks << " blocks -> "
		          << compiled.parts.size() << " Wasm parts | stubs=" << desc.stubs.size()
	          << " hle_calls=" << compiled.total_hle_calls << " inline_vm_stores=" << compiled.total_inline_vm_stores
	          << " jump_tables=" << desc.jump_tables.size()
		          << " (extract=" << t_ext << "ms, lift=" << (t_lift - t_ext) << "ms, compile=" << (elapsed_ms() - t_lift) << "ms)\n";
		clean_exit(0);
	}

	if (cmd == "firmware")
	{
		if (!stdfs::is_directory(input_path))
		{
			std::cerr << "[firmware] ERROR: Not a directory: " << input_path << "\n";
			clean_exit(1);
		}
		if (!shard_blocks_explicit)
		{
			lift_opts.max_blocks_per_shard = 4096;
		}
		if (!frontend_explicit && !lift_opts.link_hle_exports)
		{
			lift_opts.frontend = ps3recomp::LiftFrontend::GhidraCpp;
		}

		std::vector<stdfs::path> sprx_files;
		for (const auto& entry : stdfs::directory_iterator(input_path))
		{
			if (entry.is_regular_file() && entry.path().extension() == ".sprx")
			{
				sprx_files.push_back(entry.path());
			}
		}
		std::sort(sprx_files.begin(), sprx_files.end());
		if (sprx_files.empty())
		{
			std::cerr << "[firmware] ERROR: No .sprx files found in " << input_path << "\n";
			clean_exit(1);
		}

		struct FirmwareWorkItem
		{
			stdfs::path src_path;
			std::string sprx_name;
			std::string stem;
			std::string source_hash;
			ps3recomp::ModuleDescriptor desc;
			ps3recomp::LiftResult lifted;
			ps3recomp::CompileResult compiled;
			std::vector<std::string> out_files;
			std::string error;
			bool skipped_data_only = false;
		};

		std::unordered_map<std::string, std::string> existing_source_hashes;
		if (std::ifstream idx_in(out_path / "index.json"); idx_in)
		{
			std::string line;
			std::string cur_mod;
			while (std::getline(idx_in, line))
			{
				if (const auto pos = line.find(".sprx\": {"); pos != std::string::npos)
				{
					const auto q = line.rfind('"', pos);
					if (q != std::string::npos) cur_mod = line.substr(q + 1, pos + 5 - (q + 1));
				}
				else if (!cur_mod.empty())
				{
					const std::string key = "\"sourceHash\": \"";
					if (const auto kp = line.find(key); kp != std::string::npos)
					{
						const auto vs = kp + key.size();
						const auto ve = line.find('"', vs);
						if (ve != std::string::npos) existing_source_hashes[cur_mod] = line.substr(vs, ve - vs);
					}
				}
			}
		}

		std::vector<FirmwareWorkItem> items(sprx_files.size());
		std::cerr << "[ps3recomp firmware] Decrypting & lifting " << sprx_files.size() << " PS3 firmware .sprx libraries...\n";

		size_t lifted_ok = 0;
		for (size_t i = 0; i < sprx_files.size(); ++i)
		{
			auto& item = items[i];
			item.src_path = sprx_files[i];
			item.sprx_name = sprx_files[i].filename().string();
			item.stem = sprx_files[i].stem().string();

			std::vector<uint8_t> raw;
			if (!read_all_bytes(item.src_path, raw, item.error))
			{
				continue;
			}
			if (!ps3recomp::extract_from_bytes(raw, item.sprx_name, 0, item.desc, item.error, true))
			{
				continue;
			}
			if (!ps3recomp::lift_module(item.desc, lift_opts, item.lifted, item.error))
			{
				if (item.error.find("No executable PPU blocks") != std::string::npos)
				{
					item.skipped_data_only = true;
					item.error.clear();
				}
				continue;
			}
			uint64_t fnv = 14695981039346656037ull;
			auto hash_bytes = [&](const void* data, size_t len)
			{
				const auto* p = static_cast<const uint8_t*>(data);
				for (size_t k = 0; k < len; ++k)
				{
					fnv ^= p[k];
					fnv *= 1099511628211ull;
				}
			};
			hash_bytes(&lift_opts.frontend, sizeof(lift_opts.frontend));
			const auto semantics_version = ppu_codegen_policy::semantics_version;
			hash_bytes(&semantics_version, sizeof(semantics_version));
			hash_bytes(&comp_opts.form_regions, sizeof(comp_opts.form_regions));
			hash_bytes(&comp_opts.inline_reads, sizeof(comp_opts.inline_reads));
			hash_bytes(&comp_opts.inline_writes, sizeof(comp_opts.inline_writes));
			hash_bytes(&comp_opts.optimize_ir, sizeof(comp_opts.optimize_ir));
			for (const auto& sh : item.lifted.ppu_shards)
			{
				hash_bytes(sh.text.data(), sh.text.size());
			}
			char hbuf[20];
			std::snprintf(hbuf, sizeof(hbuf), "%016llx", static_cast<unsigned long long>(fnv));
			item.source_hash = hbuf;
			++lifted_ok;
		}
		const auto t_lifted = elapsed_ms();
		std::cerr << "[ps3recomp firmware] Lifted " << lifted_ok << "/" << sprx_files.size()
		          << " libraries in " << t_lifted << " ms. Compiling PIC shared .wasm assemblies across " << jobs << " workers...\n";

		stdfs::create_directories(out_path);
		std::atomic<size_t> next_idx{0};
		std::atomic<size_t> done_count{0};
		std::mutex log_mtx;
		const uint32_t worker_cnt = std::max<uint32_t>(1u, std::min<uint32_t>(jobs, static_cast<uint32_t>(items.size())));
		std::vector<std::thread> workers;
		workers.reserve(worker_cnt);

		for (uint32_t w = 0; w < worker_cnt; ++w)
		{
			workers.emplace_back([&]
			{
				for (;;)
				{
					const size_t idx = next_idx.fetch_add(1, std::memory_order_relaxed);
					if (idx >= items.size()) break;
					auto& item = items[idx];
					if (!item.error.empty() || item.skipped_data_only || item.lifted.ppu_shards.empty()) continue;

					const size_t expected_parts = (item.lifted.ppu_shards.size() + 15u) / 16u;
					const auto hit = existing_source_hashes.find(item.sprx_name);
					bool reused = expected_parts > 0 && hit != existing_source_hashes.end() && hit->second == item.source_hash;
					std::vector<std::string> cand_files(expected_parts);
					std::vector<std::vector<uint8_t>> cand_bytes(expected_parts);
					for (size_t p = 0; p < expected_parts; ++p)
					{
						char pbuf[128];
						if (expected_parts == 1) std::snprintf(pbuf, sizeof(pbuf), "%s.wasm", item.stem.c_str());
						else std::snprintf(pbuf, sizeof(pbuf), "%s_part_%03zu.wasm", item.stem.c_str(), p);
						cand_files[p] = pbuf;
						std::string rerr;
						if (!stdfs::exists(out_path / cand_files[p]) || !read_all_bytes(out_path / cand_files[p], cand_bytes[p], rerr) || cand_bytes[p].empty())
						{
							reused = false;
							break;
						}
					}

					if (reused)
					{
						item.out_files = std::move(cand_files);
						item.compiled.total_blocks = item.lifted.total_blocks;
						item.compiled.parts.resize(expected_parts);
						for (size_t p = 0; p < expected_parts; ++p)
						{
							uint32_t g_blocks = 0;
							for (size_t s = p * 16u; s < std::min(item.lifted.ppu_shards.size(), (p + 1u) * 16u); ++s)
							{
								g_blocks += static_cast<uint32_t>(item.lifted.ppu_shards[s].block_addrs.size());
							}
							item.compiled.parts[p].filename = item.out_files[p];
							item.compiled.parts[p].block_count = g_blocks;
							item.compiled.parts[p].wasm_bytes = std::move(cand_bytes[p]);
						}
						done_count.fetch_add(1, std::memory_order_relaxed);
						continue;
					}

					if (!ps3recomp::compile_lifted_module(item.desc, item.lifted, comp_opts, 1u, item.compiled, item.error))
					{
						std::lock_guard lk(log_mtx);
						std::cerr << "  [FAIL] " << item.sprx_name << ": " << item.error << "\n";
						continue;
					}

					item.out_files.resize(item.compiled.parts.size());
					for (size_t p = 0; p < item.compiled.parts.size(); ++p)
					{
						char pbuf[128];
						if (item.compiled.parts.size() == 1)
						{
							std::snprintf(pbuf, sizeof(pbuf), "%s.wasm", item.stem.c_str());
						}
						else
						{
							std::snprintf(pbuf, sizeof(pbuf), "%s_part_%03zu.wasm", item.stem.c_str(), p);
						}
						item.out_files[p] = pbuf;
						if (!write_all_bytes(out_path / item.out_files[p], item.compiled.parts[p].wasm_bytes, item.error))
						{
							break;
						}
					}

					const size_t cur_done = done_count.fetch_add(1, std::memory_order_relaxed) + 1;
					if ((cur_done % 16) == 0 || cur_done == lifted_ok)
					{
						std::lock_guard lk(log_mtx);
						std::cerr << "  [" << cur_done << "/" << lifted_ok << "] compiled " << item.sprx_name
						          << " (" << item.compiled.total_blocks << " blocks -> " << item.compiled.parts.size() << " wasm)\n";
					}
				}
			});
		}
		for (auto& th : workers) th.join();

		uint64_t total_libs = 0;
		uint64_t total_parts = 0;
		uint64_t total_blocks = 0;
		uint64_t total_bytes = 0;
		size_t failures = 0;

		std::ostringstream index_json;
		index_json << "{\n"
		           << "  \"version\": 1,\n"
		           << "  \"relocatable\": true,\n"
		           << std::boolalpha
		           << "  \"codegen\": { \"semanticsVersion\": " << ppu_codegen_policy::semantics_version
		           << ", \"returnDispatch\": " << lift_opts.return_to_dispatcher
		           << ", \"inlineReads\": " << comp_opts.inline_reads
		           << ", \"inlineWrites\": " << comp_opts.inline_writes
		           << (comp_opts.inline_writes && lift_opts.frontend == ps3recomp::LiftFrontend::LlvmIr ? ", \"inlineStoreAbi\": 1" : "")
		           << ", \"wasmRegions\": " << comp_opts.form_regions << " },\n"
		           << "  \"modules\": {\n";
		bool first_mod = true;
		for (const auto& item : items)
		{
			if (item.skipped_data_only) continue;
			if (!item.error.empty() || item.compiled.parts.empty())
			{
				++failures;
				std::cerr << "[firmware] FAILED " << item.sprx_name << ": " << item.error << "\n";
				continue;
			}
			if (!first_mod) index_json << ",\n";
			first_mod = false;
			++total_libs;
			total_parts += item.compiled.parts.size();
			total_blocks += item.compiled.total_blocks;

			index_json << "    \"" << item.sprx_name << "\": {\n"
			           << "      \"sha1\": \"" << item.desc.sha1_hex << "\",\n"
			           << "      \"sourceHash\": \"" << item.source_hash << "\",\n"
			           << "      \"firmwareResources\": " << ps3recomp::format_firmware_resources_json(item.desc) << ",\n"
			           << "      \"blocks\": " << item.compiled.total_blocks << ",\n"
			           << "      \"hleCalls\": " << item.compiled.total_hle_calls << ",\n"
			           << "      \"relocs\": " << item.desc.relocs.size() << ",\n"
			           << "      \"parts\": [";
			for (size_t p = 0; p < item.compiled.parts.size(); ++p)
			{
				const auto& cp = item.compiled.parts[p];
				total_bytes += cp.wasm_bytes.size();
				if (p > 0) index_json << ",";
				index_json << "\n        { \"file\": \"" << item.out_files[p] << "\", \"size\": " << cp.wasm_bytes.size()
				           << ", \"blocks\": " << cp.block_count << " }";
			}
			index_json << "\n      ]\n    }";
		}
		index_json << "\n  }\n}\n";

		if (!write_all_text(out_path / "index.json", index_json.str(), err))
		{
			std::cerr << "[firmware] write index.json ERROR: " << err << "\n";
			clean_exit(1);
		}

		std::cerr << "[ps3recomp firmware] DONE: " << total_libs << " libraries (" << total_parts << " .wasm assemblies, "
		          << total_blocks << " blocks, " << (total_bytes / 1024) << " KiB, " << failures << " failures) in "
		          << elapsed_ms() << " ms\n";
		clean_exit(failures == 0 ? 0 : 1);
	}

	std::cerr << "Unknown command: " << cmd << "\n";
	print_usage();
	clean_exit(2);
}
