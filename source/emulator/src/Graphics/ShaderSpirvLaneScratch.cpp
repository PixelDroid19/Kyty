// Scratch (thread-private) memory and FLAT_STORE_DWORD (RDNA2 Shader ISA, sections 9.3, 9.5, 9.6 and 9.8).
// Each lane's private space is a Function array of the header's scratch dwords per lane, so the
// FLAT_SCRATCH base and the per-thread swizzle need no model: only the lane's byte offset
// addresses it. An access outside [0, scratch size) or not dword-aligned reads zero and
// writes nothing, as section 9.6 defines for out-of-range addresses; misaligned access, which
// scratch supports, is not modelled and never rounds onto another word. A FLAT address selects
// its segment by VA[63:32]: the shared aperture addresses LDS by its low dword, the private
// aperture this lane's scratch, and any other address guest memory. Only lanes with EXEC set
// access memory; inactive lanes keep their destination.
#include "ShaderSpirvEmitters.h"
#include "ShaderSpirvLds.h"

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {

namespace {

String8 exec_gate_begin(const String8& tag)
{
	return String8(R"(%<t>_exec = OpLoad %uint %exec_lo
%<t>_active = OpINotEqual %bool %<t>_exec %uint_0
OpSelectionMerge %<t>_done None
OpBranchConditional %<t>_active %<t>_live %<t>_done
%<t>_live = OpLabel
)")
	    .ReplaceStr("<t>", tag);
}

String8 exec_gate_end(const String8& tag)
{
	return String8("OpBranch %<t>_done\n%<t>_done = OpLabel\n").ReplaceStr("<t>", tag);
}

// %<t>_p_word: the dword index of byte offset %<byte>; %<t>_p_valid: it is aligned and inside the lane's space.
String8 lane_scratch_check(const Spirv* spirv, const String8& byte, const String8& tag)
{
	return String8(R"(%<t>_p_low = OpBitwiseAnd %uint %<byte> %<three>
%<t>_p_aligned = OpIEqual %bool %<t>_p_low %uint_0
%<t>_p_word = OpShiftRightLogical %uint %<byte> %<two>
%<t>_p_inside = OpULessThan %bool %<t>_p_word %lane_scratch_length
%<t>_p_valid = OpLogicalAnd %bool %<t>_p_aligned %<t>_p_inside
)")
	    .ReplaceStr("<byte>", byte)
	    .ReplaceStr("<three>", spirv->GetConstantUint(3u))
	    .ReplaceStr("<two>", spirv->GetConstantUint(2u))
	    .ReplaceStr("<t>", tag);
}

String8 lane_scratch_store(const Spirv* spirv, const String8& byte, const String8& data, const String8& tag)
{
	return lane_scratch_check(spirv, byte, tag) + String8(R"(OpSelectionMerge %<t>_p_done None
OpBranchConditional %<t>_p_valid %<t>_p_store %<t>_p_done
%<t>_p_store = OpLabel
%<t>_p_ptr = OpAccessChain %_ptr_Function_uint %lane_scratch %<t>_p_word
OpStore %<t>_p_ptr %<data>
OpBranch %<t>_p_done
%<t>_p_done = OpLabel
)")
	                                                  .ReplaceStr("<data>", data)
	                                                  .ReplaceStr("<t>", tag);
}

bool emit_scratch_load_dword(Spirv* spirv, const ShaderInstruction& inst, uint32_t instruction_index, String8* dst_source)
{
	const auto dst = operand_variable_to_str(inst.dst);
	if (!spirv->UsesLaneScratch() || inst.src_num != 1 || inst.dst.size != 1 || dst.type != SpirvType::Float)
	{
		return false;
	}
	const auto tag = String8::FromPrintf("scr_%u", instruction_index);
	String8    offset;
	if (!operand_load_uint(spirv, inst.src[0], tag + "_off", tag, &offset))
	{
		return false;
	}
	String8 source = exec_gate_begin(tag) + offset + "\n";
	source += String8::FromPrintf("%%%s_byte = OpIAdd %%uint %%%s_off %%%s\n", tag.c_str(), tag.c_str(),
	                              spirv->GetConstantUint(static_cast<uint32_t>(static_cast<int32_t>(inst.flat_offset))).c_str());
	source += lane_scratch_check(spirv, tag + "_byte", tag);
	source += String8(R"(OpSelectionMerge %<t>_read None
OpBranchConditional %<t>_p_valid %<t>_in %<t>_out
%<t>_in = OpLabel
%<t>_ptr = OpAccessChain %_ptr_Function_uint %lane_scratch %<t>_p_word
%<t>_word = OpLoad %uint %<t>_ptr
OpBranch %<t>_read
%<t>_out = OpLabel
OpBranch %<t>_read
%<t>_read = OpLabel
%<t>_value = OpPhi %uint %<t>_word %<t>_in %uint_0 %<t>_out
%<t>_value_f = OpBitcast %float %<t>_value
OpStore %<dst> %<t>_value_f
)")
	              .ReplaceStr("<dst>", dst.value)
	              .ReplaceStr("<t>", tag);
	*dst_source += source + exec_gate_end(tag);
	return true;
}

// The shared-aperture arm: LDS dword at the address's low dword, written only inside LDS.
String8 flat_store_lds(Spirv* spirv, const String8& tag)
{
	const auto* input_info = spirv->GetCsInputInfo();
	if (input_info->lds_dwords == 0)
	{
		return String8();
	}
	const auto body = EmitLdsWordPointer(spirv, 0, tag) + String8::FromPrintf("OpStore %%lds_ptr_%s_0 %%%s_data\n", tag.c_str(), tag.c_str());
	return EmitLdsAddressCheck(spirv, tag + "_lo", 0u, 1, tag) + GateLdsByBounds(body, tag);
}

// Any other address: guest memory through guest device addressing; a store no writable
// guest import holds writes nothing, as for a MUBUF store through an unbound V#.
String8 flat_store_global(const Spirv* spirv, const String8& tag)
{
	return String8(R"(%<t>_glo = OpUConvert %ulong %<t>_lo
%<t>_ghi = OpUConvert %ulong %<t>_hi
%<t>_ghs = OpShiftLeftLogical %ulong %<t>_ghi %uint_32
%<t>_guest = OpBitwiseOr %ulong %<t>_ghs %<t>_glo
%<t>_device = OpFunctionCall %ulong %guest_device_store %<t>_guest %gda_u64_4
%<t>_hit = OpINotEqual %bool %<t>_device %gda_u64_0
OpSelectionMerge %<t>_g_done None
OpBranchConditional %<t>_hit %<t>_g_store %<t>_g_done
%<t>_g_store = OpLabel
%<t>_values = OpCompositeConstruct %v4uint %<t>_data %uint_0 %uint_0 %uint_0
%<t>_call = OpFunctionCall %void %gen5_guest_store_words %<t>_device %<four> %<t>_values
OpBranch %<t>_g_done
%<t>_g_done = OpLabel
)")
	    .ReplaceStr("<four>", spirv->GetConstantUint(4u))
	    .ReplaceStr("<t>", tag);
}

bool emit_flat_store_dword(Spirv* spirv, const ShaderInstruction& inst, uint32_t instruction_index, String8* dst_source)
{
	if (!spirv->UsesLaneScratch() || !spirv->UsesGuestDeviceStore() || inst.src_num != 2 || inst.src[0].size != 2 ||
	    inst.src[1].size != 1)
	{
		return false;
	}
	const auto tag = String8::FromPrintf("fst_%u", instruction_index);
	// EmitGlobalLoadAddress reads a 64-bit VGPR address when only src[0] is present.
	auto address    = inst;
	address.src_num = 1;
	String8 source;
	if (!EmitGlobalLoadAddress(spirv, address, tag, &source))
	{
		return false;
	}
	String8 data;
	if (!operand_load_uint(spirv, inst.src[1], tag + "_data", tag, &data))
	{
		return false;
	}
	source = exec_gate_begin(tag) + source + data + "\n";
	source += String8(R"(%<t>_shared = OpIEqual %bool %<t>_hi %<shared>
%<t>_private = OpIEqual %bool %<t>_hi %<private>
OpSelectionMerge %<t>_routed None
OpBranchConditional %<t>_shared %<t>_lds %<t>_other
%<t>_lds = OpLabel
)")
	              .ReplaceStr("<shared>", spirv->GetConstantUint(kSharedApertureHigh))
	              .ReplaceStr("<private>", spirv->GetConstantUint(kPrivateApertureHigh))
	              .ReplaceStr("<t>", tag);
	source += flat_store_lds(spirv, tag);
	source += String8(R"(OpBranch %<t>_routed
%<t>_other = OpLabel
OpSelectionMerge %<t>_other_done None
OpBranchConditional %<t>_private %<t>_priv %<t>_global
%<t>_priv = OpLabel
)")
	              .ReplaceStr("<t>", tag);
	source += lane_scratch_store(spirv, tag + "_lo", tag + "_data", tag);
	source += String8("OpBranch %<t>_other_done\n%<t>_global = OpLabel\n").ReplaceStr("<t>", tag);
	source += flat_store_global(spirv, tag);
	source += String8("OpBranch %<t>_other_done\n%<t>_other_done = OpLabel\nOpBranch %<t>_routed\n%<t>_routed = OpLabel\n")
	              .ReplaceStr("<t>", tag);
	*dst_source += source + exec_gate_end(tag);
	return true;
}

} // namespace

bool Spirv::UsesLaneScratch() const
{
	return m_cs_input_info != nullptr && m_cs_input_info->scratch_dwords > 0;
}

void Spirv::AddLaneScratchConstants()
{
	for (uint32_t value: {0u, 2u, 3u, 4u, kSharedApertureHigh, kPrivateApertureHigh})
	{
		AddConstantUint(value);
	}
	for (const auto& inst: m_code.GetInstructions())
	{
		if (inst.type == ShaderInstructionType::ScratchLoadDword || inst.type == ShaderInstructionType::FlatStoreDword)
		{
			AddConstantUint(static_cast<uint32_t>(static_cast<int32_t>(inst.flat_offset)));
		}
	}
}

KYTY_RECOMPILER_FUNC(Recompile_ScratchLoadDword)
{
	return emit_scratch_load_dword(spirv, code.GetInstructions().At(index), index, dst_source);
}

KYTY_RECOMPILER_FUNC(Recompile_FlatStoreDword)
{
	return emit_flat_store_dword(spirv, code.GetInstructions().At(index), index, dst_source);
}

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
