// Walk groups: scalar loads at constant offsets from one SGPR base translate that base once.
// Every guest load otherwise inlines its own address walk (guest_device_address), and a driver
// that inlines every call pays for each copy in register allocation.
//
// A group's translation runs at the entry and after every instruction whose code stores either
// base register. When one table entry holds the whole range the group's loads touch, every load
// translates by a constant offset from the range's first byte. Otherwise a loop walks each
// distinct offset, and the next page, into slots that the loads read, which matches the
// per-load walk exactly.
#include "Emulator/Graphics/GuestDeviceAddress.h"

#include "ShaderNativeWaveInternal.h"
#include "ShaderSpirvInternal.h"
#include "ShaderStorageAnalysis.h"

#include <algorithm>
#include <cinttypes>
#include <cstdlib>

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {

namespace {

// Each inlined walk adds to the driver's register allocation, and large split-wave
// modules with even ~80 inlined walks can exceed 35 s in register allocation on host
// drivers. Grouping and folding above 32 walks keeps compile times bounded while
// leaving small shaders untouched.
constexpr uint32_t kGuestWalkBudget = 32;
// One translation inlines two walks: the range walk and the slot loop.
constexpr uint32_t kWalksPerTranslation = 2;
constexpr size_t   kMaxGroups           = 8;
constexpr size_t   kMaxGroupOffsets     = 64;

struct GuestWalkLoad
{
	int      base   = 0;
	bool     buffer = false;
	uint32_t offset = 0;
	uint32_t dwords = 0;
};

// An S_LOAD through an SGPR pair, or an S_BUFFER_LOAD through a V# in SGPRs, at a constant byte
// offset SOFFSET + OFFSET (RDNA2 ISA, SMEM).
bool GuestWalkLoadAt(const ShaderInstruction& inst, GuestWalkLoad* load)
{
	const bool buffer = ShaderInstructionIsScalarBufferLoad(inst);
	if ((!buffer && !ShaderInstructionIsScalarMemoryLoad(inst.type)) || inst.src_num != 2 || inst.src[0].type != ShaderOperandType::Sgpr ||
	    inst.src[0].register_id < 0 || !operand_is_constant(inst.src[1]) || inst.dst.size < 1 || inst.dst.size > 16)
	{
		return false;
	}
	*load = {inst.src[0].register_id, buffer, inst.src[1].constant.u + static_cast<uint32_t>(inst.smem_imm_offset),
	         static_cast<uint32_t>(inst.dst.size)};
	return true;
}

bool WritesSgprPair(const ShaderInstruction& inst, int base, bool wave32)
{
	const ShaderInstruction effective = wave32 ? ShaderWave32LaneMasks(inst) : inst;
	const auto              overlaps  = [base](const ShaderOperand& op)
	{ return op.type == ShaderOperandType::Sgpr && op.register_id < base + 2 && op.register_id + op.size > base; };
	return overlaps(effective.dst) || overlaps(effective.dst2);
}

// An assembled V# is stored ahead of its consumer's own code, after the group was translated,
// so a load whose base it writes keeps its own walk.
bool AssemblesSgprPair(const ShaderBindResources* bind, uint32_t pc, int base)
{
	if (bind == nullptr)
	{
		return false;
	}
	for (const auto& record: bind->assembled_descriptors)
	{
		if (record.consumer_pc == pc && record.register_id < base + 2 && record.register_id + 4 > base)
		{
			return true;
		}
	}
	return false;
}

bool StoresSgpr(const String8& text, int reg)
{
	return text.ContainsStr(String8::FromPrintf("OpStore %%s%d ", reg));
}

// Helpers such as the scalar buffer loads write their outputs through pointer arguments.
bool PassesSgprToCall(const String8& text, int reg)
{
	const String8 call     = "OpFunctionCall ";
	const String8 argument = String8::FromPrintf(" %%s%d ", reg);
	for (uint32_t at = text.FindIndex(call); at != Core::STRING8_INVALID_INDEX; at = text.FindIndex(call, at + 1))
	{
		const uint32_t end = text.FindIndex('\n', at);
		if ((text.Mid(at, end == Core::STRING8_INVALID_INDEX ? text.Size() - at : end - at) + " ").ContainsStr(argument))
		{
			return true;
		}
	}
	return false;
}

// Code appended after a block terminator would start outside any block.
bool EndsWithTerminator(const String8& text)
{
	const String8  trimmed = text.TrimRight();
	const uint32_t line    = trimmed.FindLastIndex('\n');
	const String8  last    = (line == Core::STRING8_INVALID_INDEX ? trimmed : trimmed.Mid(line + 1)).TrimLeft();
	for (const char* terminator: {"OpBranch", "OpReturn", "OpKill", "OpUnreachable", "OpSwitch", "OpTerminate"})
	{
		if (last.StartsWith(terminator))
		{
			return true;
		}
	}
	return false;
}

String8 GroupName(size_t group)
{
	return String8::FromPrintf("gw%u", static_cast<uint32_t>(group));
}

// Translates the group's base into %<g>_ok and %<g>_dev, and into %<g>_slots when the range
// does not fit one entry. The address formula is the per-load one: the low base word plus the
// offset with the carry into the 16 high bits, rounded down to a dword (a V#'s base is already
// dword-aligned).
String8 GuestWalkTranslation(const GuestWalkGroup& group, size_t index, const String8& tag)
{
	String8 code = String8(R"(%<t>_blo_raw = OpLoad %uint %s<b0>
%<t>_braw = OpLoad %uint %s<b1>
)");
	code += group.buffer ? "%<t>_blo = OpBitwiseAnd %uint %<t>_blo_raw %gw_u32_align\n" : "%<t>_blo = OpCopyObject %uint %<t>_blo_raw\n";
	code += R"(%<t>_bhi = OpBitwiseAnd %uint %<t>_braw %gw_u32_mask16
%<t>_low = OpBitwiseAnd %uint %<t>_blo %gw_u32_3
%<t>_aligned = OpIEqual %bool %<t>_low %gda_u32_0
%<t>_blo64 = OpUConvert %ulong %<t>_blo
%<t>_bhi64 = OpUConvert %ulong %<t>_bhi
%<t>_bhis = OpShiftLeftLogical %ulong %<t>_bhi64 %uint_32
%<t>_base = OpBitwiseOr %ulong %<t>_bhis %<t>_blo64
%<t>_first = OpIAdd %ulong %<t>_base %<g>_first
%<t>_dev = OpFunctionCall %ulong %guest_device_range %<t>_first %<g>_length
%<t>_hit = OpINotEqual %bool %<t>_dev %gda_u64_0
%<t>_ok = OpLogicalAnd %bool %<t>_hit %<t>_aligned
OpStore %<g>_ok %<t>_ok
OpStore %<g>_dev %<t>_dev
OpSelectionMerge %<t>_filled None
OpBranchConditional %<t>_ok %<t>_filled %<t>_fill
%<t>_fill = OpLabel
OpBranch %<t>_head
%<t>_head = OpLabel
%<t>_k = OpPhi %uint %gda_u32_0 %<t>_fill %<t>_k_next %<t>_cont
OpLoopMerge %<t>_end %<t>_cont None
OpBranch %<t>_body
%<t>_body = OpLabel
%<t>_is_next = OpIEqual %bool %<t>_k %<g>_n
%<t>_kk = OpSelect %uint %<t>_is_next %gda_u32_0 %<t>_k
%<t>_off_p = OpAccessChain %_ptr_Function_uint %<g>_offsets %<t>_kk
%<t>_off = OpLoad %uint %<t>_off_p
%<t>_sum = OpIAdd %uint %<t>_blo %<t>_off
%<t>_carry_b = OpULessThan %bool %<t>_sum %<t>_blo
%<t>_carry = OpSelect %uint %<t>_carry_b %gda_u32_1 %gda_u32_0
%<t>_hi = OpIAdd %uint %<t>_bhi %<t>_carry
%<t>_lo = OpBitwiseAnd %uint %<t>_sum %gw_u32_align
%<t>_lo64 = OpUConvert %ulong %<t>_lo
%<t>_hi64 = OpUConvert %ulong %<t>_hi
%<t>_his = OpShiftLeftLogical %ulong %<t>_hi64 %uint_32
%<t>_guest = OpBitwiseOr %ulong %<t>_his %<t>_lo64
%<t>_page_offset = OpBitwiseAnd %ulong %<t>_guest %gda_u64_page_mask
%<t>_next_delta = OpISub %ulong %gda_u64_page %<t>_page_offset
%<t>_next_guest = OpIAdd %ulong %<t>_guest %<t>_next_delta
%<t>_walk_guest = OpSelect %ulong %<t>_is_next %<t>_next_guest %<t>_guest
%<t>_walked = OpFunctionCall %ulong %guest_device_address %<t>_walk_guest %gda_u64_4
%<t>_slot_p = OpAccessChain %_ptr_Function_ulong_gda %<g>_slots %<t>_k
OpStore %<t>_slot_p %<t>_walked
OpBranch %<t>_cont
%<t>_cont = OpLabel
%<t>_k_next = OpIAdd %uint %<t>_k %gda_u32_1
%<t>_more = OpULessThanEqual %bool %<t>_k_next %<g>_n
OpBranchConditional %<t>_more %<t>_head %<t>_end
%<t>_end = OpLabel
OpBranch %<t>_filled
%<t>_filled = OpLabel
)";
	return code.ReplaceStr("<b0>", String8::FromPrintf("%d", group.base_register))
	    .ReplaceStr("<b1>", String8::FromPrintf("%d", group.base_register + 1))
	    .ReplaceStr("<g>", GroupName(index))
	    .ReplaceStr("<t>", tag);
}

} // namespace

uint32_t Spirv::GuestScalarWalks() const
{
	uint32_t    walks        = 0;
	const auto& instructions = m_code.GetInstructions();
	for (uint32_t index = 0; index < instructions.Size(); index++)
	{
		const auto& inst = instructions.At(index);
		if ((ShaderInstructionIsScalarMemoryLoad(inst.type) || ShaderInstructionIsScalarBufferLoad(inst)) &&
		    GuestWalkSiteAt(index, inst.dst.size) == nullptr)
		{
			// A multi-dword load walks its first and its next page.
			walks += inst.dst.size > 1 ? 2u : 1u;
		}
	}
	return walks;
}

void Spirv::PlanGuestWalks()
{
	m_guest_walk_groups.clear();
	m_guest_walk_sites.clear();
	m_guest_walk_fold = false;
	if (!UsesGuestDeviceAddress() || GuestScalarWalks() <= kGuestWalkBudget)
	{
		return;
	}
	FindGuestWalkGroups();
	// Vector loads walk inline too and each translation adds two walks, so the scalar loads
	// left outside groups do not bound the module's total.
	m_guest_walk_fold = true;
}

void Spirv::FindGuestWalkGroups()
{
	struct Candidate
	{
		int                   base         = 0;
		bool                  buffer       = false;
		uint32_t              walks        = 0;
		uint32_t              translations = 1; // the entry, then one per write of the pair
		bool                  call_writer  = false;
		uint64_t              lowest       = UINT64_MAX;
		uint64_t              end          = 0; // past the farthest byte
		uint64_t              aligned_end  = 0; // the same from dword-aligned offsets
		std::vector<uint32_t> offsets;
	};
	const auto&            instructions = m_code.GetInstructions();
	std::vector<Candidate> candidates;
	const auto             candidate_of = [&candidates](int base, bool buffer) -> Candidate*
	{
		for (auto& candidate: candidates)
		{
			if (candidate.base == base && candidate.buffer == buffer)
			{
				return &candidate;
			}
		}
		return nullptr;
	};
	for (const auto& inst: instructions)
	{
		GuestWalkLoad load;
		if (!GuestWalkLoadAt(inst, &load) || AssemblesSgprPair(m_bind, inst.pc, load.base))
		{
			continue;
		}
		auto* candidate = candidate_of(load.base, load.buffer);
		if (candidate == nullptr)
		{
			candidates.push_back(Candidate {load.base, load.buffer});
			candidate = &candidates.back();
		}
		const uint64_t bytes = 4ull * load.dwords;
		candidate->walks += load.dwords > 1 ? 2u : 1u;
		candidate->offsets.push_back(load.offset);
		candidate->lowest      = std::min<uint64_t>(candidate->lowest, load.offset);
		candidate->end         = std::max<uint64_t>(candidate->end, load.offset + bytes);
		candidate->aligned_end = std::max<uint64_t>(candidate->aligned_end, (load.offset & ~3u) + bytes);
	}
	const bool wave32 = NativeWave32();
	for (const auto& inst: instructions)
	{
		for (auto& candidate: candidates)
		{
			if (WritesSgprPair(inst, candidate.base, wave32))
			{
				candidate.translations++;
				candidate.call_writer = candidate.call_writer || inst.type == ShaderInstructionType::SSwappcB64;
			}
		}
	}
	std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) { return a.walks > b.walks; });
	for (auto& candidate: candidates)
	{
		if (m_guest_walk_groups.size() == kMaxGroups)
		{
			break;
		}
		std::sort(candidate.offsets.begin(), candidate.offsets.end());
		candidate.offsets.erase(std::unique(candidate.offsets.begin(), candidate.offsets.end()), candidate.offsets.end());
		// Within a page less the 3 bytes a misaligned base shifts the loads by, every load that
		// crosses a page crosses the same boundary, which the slot loop's last pass translates.
		if (candidate.call_writer || candidate.end - candidate.lowest + 3u > kGuestDeviceAddressPageBytes ||
		    candidate.offsets.size() > kMaxGroupOffsets || candidate.walks <= kWalksPerTranslation * candidate.translations)
		{
			continue;
		}
		GuestWalkGroup group;
		group.base_register = candidate.base;
		group.buffer        = candidate.buffer;
		group.first         = candidate.lowest & ~3ull;
		group.length        = candidate.aligned_end - group.first;
		group.offsets       = std::move(candidate.offsets);
		m_guest_walk_groups.push_back(std::move(group));
	}
	if (m_guest_walk_groups.empty())
	{
		return;
	}
	m_guest_walk_sites.assign(instructions.Size(), GuestWalkSite {static_cast<uint32_t>(m_guest_walk_groups.size())});
	for (uint32_t index = 0; index < instructions.Size(); index++)
	{
		const auto&   inst = instructions.At(index);
		GuestWalkLoad load;
		if (!GuestWalkLoadAt(inst, &load) || AssemblesSgprPair(m_bind, inst.pc, load.base))
		{
			continue;
		}
		for (uint32_t group = 0; group < m_guest_walk_groups.size(); group++)
		{
			const auto& offsets = m_guest_walk_groups[group].offsets;
			if (m_guest_walk_groups[group].base_register == load.base && m_guest_walk_groups[group].buffer == load.buffer)
			{
				const auto slot          = std::lower_bound(offsets.begin(), offsets.end(), load.offset) - offsets.begin();
				m_guest_walk_sites[index] = GuestWalkSite {group, static_cast<uint32_t>(slot), load.dwords};
			}
		}
	}
}

const GuestWalkSite* Spirv::GuestWalkSiteAt(uint32_t index, int dwords) const
{
	if (index >= m_guest_walk_sites.size() || dwords < 1)
	{
		return nullptr;
	}
	const auto& site = m_guest_walk_sites[index];
	// The group's range covers the dwords this load had when the groups were found.
	return site.group < m_guest_walk_groups.size() && static_cast<uint32_t>(dwords) <= site.dwords ? &site : nullptr;
}

String8 Spirv::GuestWalkGroupTypes() const
{
	if (m_guest_walk_groups.empty())
	{
		return {};
	}
	String8 types = "%gw_u32_3 = OpConstant %uint 3\n"
	                "%gw_u32_align = OpConstant %uint 4294967292\n"
	                "%gw_u32_mask16 = OpConstant %uint 65535\n";
	for (size_t index = 0; index < m_guest_walk_groups.size(); index++)
	{
		const auto&    group = m_guest_walk_groups[index];
		const auto     g     = GroupName(index);
		const auto     n     = static_cast<uint32_t>(group.offsets.size());
		String8        members;
		types += String8::FromPrintf("%%%s_first = OpConstant %%ulong %" PRIu64 "\n%%%s_length = OpConstant %%ulong %" PRIu64 "\n", g.c_str(),
		                             group.first, g.c_str(), group.length);
		types += String8::FromPrintf("%%%s_n = OpConstant %%uint %u\n%%%s_slot_count = OpConstant %%uint %u\n", g.c_str(), n, g.c_str(), n + 1u);
		for (uint32_t k = 0; k < n; k++)
		{
			const uint32_t offset = group.offsets[k];
			types += String8::FromPrintf("%%%s_o%u = OpConstant %%uint %u\n%%%s_d%u = OpConstant %%ulong %" PRIu64 "\n%%%s_s%u = OpConstant %%uint %u\n",
			                             g.c_str(), k, offset, g.c_str(), k, (offset & ~3ull) - group.first, g.c_str(), k, k);
			members += String8::FromPrintf(" %%%s_o%u", g.c_str(), k);
		}
		types += String8(R"(%<g>_offsets_t = OpTypeArray %uint %<g>_n
%<g>_offsets_ptr = OpTypePointer Function %<g>_offsets_t
%<g>_offsets_init = OpConstantComposite %<g>_offsets_t<members>
%<g>_slots_t = OpTypeArray %ulong %<g>_slot_count
%<g>_slots_ptr = OpTypePointer Function %<g>_slots_t
)")
		             .ReplaceStr("<members>", members)
		             .ReplaceStr("<g>", g);
	}
	return types;
}

String8 Spirv::GuestWalkGroupVariables() const
{
	String8 variables;
	for (size_t index = 0; index < m_guest_walk_groups.size(); index++)
	{
		variables += String8(R"(%<g>_ok = OpVariable %_ptr_Function_bool Function %false
%<g>_dev = OpVariable %_ptr_Function_ulong_gda Function %gda_u64_0
%<g>_slots = OpVariable %<g>_slots_ptr Function
%<g>_offsets = OpVariable %<g>_offsets_ptr Function %<g>_offsets_init
)")
		                 .ReplaceStr("<g>", GroupName(index));
	}
	return variables;
}

// Translates every group at the entry, so a load reaches a walked slot even when the prolog
// leaves its base unset.
String8 Spirv::GuestWalkEntryDefs() const
{
	String8 defs;
	for (size_t index = 0; index < m_guest_walk_groups.size(); index++)
	{
		defs += GuestWalkTranslation(m_guest_walk_groups[index], index, GroupName(index) + "_entry");
	}
	return defs;
}

void Spirv::AppendGuestWalkDefs(uint32_t index, uint32_t emitted_from)
{
	if (m_guest_walk_groups.empty())
	{
		return;
	}
	const String8 emitted = m_source.Mid(emitted_from);
	const auto&   inst    = m_code.GetInstructions().At(index);
	const bool wave32 = NativeWave32();
	for (size_t group = 0; group < m_guest_walk_groups.size(); group++)
	{
		const int  base   = m_guest_walk_groups[group].base_register;
		const bool writes = WritesSgprPair(inst, base, wave32);
		const bool stores = StoresSgpr(emitted, base) || StoresSgpr(emitted, base + 1) ||
		                    (writes && (PassesSgprToCall(emitted, base) || PassesSgprToCall(emitted, base + 1)));
		if (!stores)
		{
			// The group's translation rests on finding every write of its base in the emitted text.
			if (writes)
			{
				EXIT("walk group %u (s[%d:%d]): instruction %u writes its base without a store (%s)\n",
				     static_cast<uint32_t>(group), base, base + 1, index, ShaderCode::DbgInstructionToStr(inst).c_str());
			}
			continue;
		}
		if (EndsWithTerminator(emitted))
		{
			EXIT("walk group %u: instruction %u stores its base and ends its block\n", static_cast<uint32_t>(group), index);
		}
		m_source += GuestWalkTranslation(m_guest_walk_groups[group], group, String8::FromPrintf("%s_at%u", GroupName(group).c_str(), index));
	}
}

// %<p>_device, and %<p>_next_device for a multi-dword load, from the group's translation.
String8 Spirv::GuestWalkSiteDevices(const GuestWalkSite& site, int dwords, const String8& prefix) const
{
	const bool next = dwords > 1;
	String8    code = R"(%<p>_gw_ok = OpLoad %bool %<g>_ok
OpSelectionMerge %<p>_gw_end None
OpBranchConditional %<p>_gw_ok %<p>_gw_fast %<p>_gw_slot
%<p>_gw_fast = OpLabel
%<p>_gw_dev = OpLoad %ulong %<g>_dev
%<p>_gw_fast_device = OpIAdd %ulong %<p>_gw_dev %<g>_d<k>
)";
	if (next)
	{
		code += R"(%<p>_gw_page_offset = OpBitwiseAnd %ulong %<p>_guest %gda_u64_page_mask
%<p>_gw_next_delta = OpISub %ulong %gda_u64_page %<p>_gw_page_offset
%<p>_gw_fast_next = OpIAdd %ulong %<p>_gw_fast_device %<p>_gw_next_delta
)";
	}
	code += R"(OpBranch %<p>_gw_end
%<p>_gw_slot = OpLabel
%<p>_gw_slot_p = OpAccessChain %_ptr_Function_ulong_gda %<g>_slots %<g>_s<k>
%<p>_gw_slot_device = OpLoad %ulong %<p>_gw_slot_p
)";
	if (next)
	{
		code += R"(%<p>_gw_slot_next_p = OpAccessChain %_ptr_Function_ulong_gda %<g>_slots %<g>_n
%<p>_gw_slot_next = OpLoad %ulong %<p>_gw_slot_next_p
)";
	}
	code += R"(OpBranch %<p>_gw_end
%<p>_gw_end = OpLabel
%<p>_device = OpPhi %ulong %<p>_gw_fast_device %<p>_gw_fast %<p>_gw_slot_device %<p>_gw_slot
)";
	if (next)
	{
		code += "%<p>_next_device = OpPhi %ulong %<p>_gw_fast_next %<p>_gw_fast %<p>_gw_slot_next %<p>_gw_slot\n";
	}
	return code.ReplaceStr("<k>", String8::FromPrintf("%u", site.slot)).ReplaceStr("<g>", GroupName(site.group)).ReplaceStr("<p>", prefix);
}

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
