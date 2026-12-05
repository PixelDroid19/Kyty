#include "Emulator/Graphics/ShaderComputeWaveLds.h"

#include "ShaderSpirvInternal.h"
#include "ShaderSpirvLds.h"

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {
namespace {

bool IsKnownUintConstant(const String8& value)
{
	return !value.IsEmpty() && value != "unknown_uint_constant";
}

// ds_cmpst: MEM = (MEM == DATA) ? DATA2 : MEM, with DATA (src[1]) the comparand.
// That is OpAtomicCompareExchange with Value = DATA2 and Comparator = DATA, so the
// operands are wired directly and no swap is needed. Every source is loaded before
// the store, so VDST may alias ADDR.
bool EmitLdsCompareStore(uint32_t index, const ShaderCode& code, String8* dst_source, Spirv* spirv, bool returns)
{
	if (dst_source == nullptr || spirv == nullptr || index >= code.GetInstructions().Size())
	{
		return false;
	}

	const auto& inst = code.GetInstructions().At(index);
	if (!ShaderLdsMemoryInstructionSupported(inst))
	{
		return false;
	}

	const auto* input_info = spirv->GetCsInputInfo();
	if (input_info == nullptr || input_info->lds_dwords == 0u)
	{
		return false;
	}

	const auto address = operand_variable_to_str(inst.src[0]);
	const auto compare = operand_variable_to_str(inst.src[1]);
	const auto value   = operand_variable_to_str(inst.src[2]);
	if (address.type != SpirvType::Float || compare.type != SpirvType::Float || value.type != SpirvType::Float ||
	    address.value.IsEmpty() || compare.value.IsEmpty() || value.value.IsEmpty())
	{
		return false;
	}

	String8 result_text;
	if (returns)
	{
		const auto destination = operand_variable_to_str(inst.dst);
		if (destination.type != SpirvType::Float || destination.value.IsEmpty())
		{
			return false;
		}
		result_text = String8(R"(
%native_lds_cmpst_result_<index> = OpPhi %uint %native_lds_cmpst_prior_<index> %native_lds_cmpst_then_<index> %<zero> %native_lds_cmpst_else_<index>
%native_lds_cmpst_result_f_<index> = OpBitcast %float %native_lds_cmpst_result_<index>
               OpStore %<destination> %native_lds_cmpst_result_f_<index>
)")
		                  .ReplaceStr("<destination>", destination.value);
	}

	const auto         index_string = String8::FromPrintf("%u", index);
	const auto         offset       = spirv->GetConstantUint(static_cast<uint32_t>(inst.ds_offset));
	const auto         scope        = spirv->GetConstantUint(2u);
	const auto         semantics    = spirv->GetConstantUint(0x108u);
	const auto         zero         = spirv->GetConstantUint(0u);
	if (!IsKnownUintConstant(offset) || !IsKnownUintConstant(scope) || !IsKnownUintConstant(semantics) || !IsKnownUintConstant(zero))
	{
		return false;
	}

	static const char* text = R"(
%native_lds_cmpst_addr_f_<index> = OpLoad %float %<address>
%native_lds_cmpst_cmp_f_<index> = OpLoad %float %<compare>
%native_lds_cmpst_val_f_<index> = OpLoad %float %<value>
%native_lds_cmpst_addr_u_<index> = OpBitcast %uint %native_lds_cmpst_addr_f_<index>
%native_lds_cmpst_cmp_u_<index> = OpBitcast %uint %native_lds_cmpst_cmp_f_<index>
%native_lds_cmpst_val_u_<index> = OpBitcast %uint %native_lds_cmpst_val_f_<index>
<address_check>
               OpSelectionMerge %native_lds_cmpst_merge_<index> None
               OpBranchConditional %lds_valid_<index> %native_lds_cmpst_then_<index> %native_lds_cmpst_else_<index>
%native_lds_cmpst_then_<index> = OpLabel
%native_lds_cmpst_ptr_<index> = OpAccessChain %_ptr_Workgroup_uint %lds %lds_index_<index>
%native_lds_cmpst_prior_<index> = OpAtomicCompareExchange %uint %native_lds_cmpst_ptr_<index> %<scope> %<semantics> %<zero> %native_lds_cmpst_val_u_<index> %native_lds_cmpst_cmp_u_<index>
               OpBranch %native_lds_cmpst_merge_<index>
%native_lds_cmpst_else_<index> = OpLabel
               OpBranch %native_lds_cmpst_merge_<index>
%native_lds_cmpst_merge_<index> = OpLabel
<result>
)";
	const auto body = String8(text)
	                      .ReplaceStr("<result>", result_text)
	                      .ReplaceStr("<address_check>", EmitLdsAddressCheck(spirv, "native_lds_cmpst_addr_u_" + index_string,
	                                                                        inst.ds_offset, 1, index_string))
	                      .ReplaceStr("<index>", index_string)
	                      .ReplaceStr("<address>", address.value)
	                      .ReplaceStr("<compare>", compare.value)
	                      .ReplaceStr("<value>", value.value)
	                      .ReplaceStr("<scope>", scope)
	                      .ReplaceStr("<semantics>", semantics)
	                      .ReplaceStr("<zero>", zero);
	*dst_source += GateLdsByExec(body, index_string);
	return true;
}

} // namespace

// Returning LDS atomics (ds_add_rtn_u32, ds_wrxchg_rtn_b32): param[0] is the
// SPIR-V atomic; inactive lanes keep their destination VGPR.
// On RDNA2, a wave's active lanes execute ds_*_rtn_* in ascending lane order
// 0..wave_size-1 and complete the instruction before any lane advances. Radix
// sorts rely on that ordering for stable intra-wave ranks. Serialize host
// lanes in ascending order, and in split waves step parts 0..P-1 with
// %split_sync so earlier parts finish and become visible before later ones.
KYTY_RECOMPILER_FUNC(Recompile_DsAtomicRtn_VdstVaddrVdataOffset)
{
	if (dst_source == nullptr || spirv == nullptr || index >= code.GetInstructions().Size())
	{
		return false;
	}

	const auto& inst = code.GetInstructions().At(index);
	if (param == nullptr || param[0] == nullptr || !ShaderLdsMemoryInstructionSupported(inst))
	{
		return false;
	}

	const auto* input_info = spirv->GetCsInputInfo();
	if (input_info == nullptr || input_info->lds_dwords == 0u)
	{
		return false;
	}

	const auto destination = operand_variable_to_str(inst.dst);
	const auto address     = operand_variable_to_str(inst.src[0]);
	const auto data        = operand_variable_to_str(inst.src[1]);
	if (destination.type != SpirvType::Float || address.type != SpirvType::Float || data.type != SpirvType::Float ||
	    destination.value.IsEmpty() || address.value.IsEmpty() || data.value.IsEmpty())
	{
		return false;
	}

	const bool     split     = spirv->UsesSplitComputeWave();
	const uint32_t lane_cnt  = split ? spirv->SplitWavePartLanes()
	                                 : (input_info->wave_layout.guest_wave_size != 0u ? input_info->wave_layout.guest_wave_size : 64u);
	const auto     offset    = spirv->GetConstantUint(static_cast<uint32_t>(inst.ds_offset));
	const auto     scope     = spirv->GetConstantUint(2u);
	const auto     semantics = spirv->GetConstantUint(0x108u);
	const auto     zero      = spirv->GetConstantUint(0u);
	const auto     one       = spirv->GetConstantUint(1u);
	const auto     lanes     = spirv->GetConstantUint(lane_cnt);
	if (!IsKnownUintConstant(offset) || !IsKnownUintConstant(scope) || !IsKnownUintConstant(semantics) || !IsKnownUintConstant(zero) ||
	    !IsKnownUintConstant(one) || !IsKnownUintConstant(lanes))
	{
		return false;
	}

	const auto index_string = String8::FromPrintf("%u", index);
	const auto host_lane    = spirv->HostLaneVariable();

	static const char* prologue_text = R"(
%lds_exec_<index> = OpLoad %uint %exec_lo
%lds_active_<index> = OpINotEqual %bool %lds_exec_<index> %<zero>
%native_lds_add_rtn_addr_f_<index> = OpLoad %float %<address>
%native_lds_add_rtn_data_f_<index> = OpLoad %float %<data>
%native_lds_add_rtn_addr_u_<index> = OpBitcast %uint %native_lds_add_rtn_addr_f_<index>
%native_lds_add_rtn_data_u_<index> = OpBitcast %uint %native_lds_add_rtn_data_f_<index>
<address_check>
%native_lds_add_rtn_can_<index> = OpLogicalAnd %bool %lds_active_<index> %lds_valid_<index>
%native_lds_add_rtn_lane_<index> = OpLoad %uint %<host_lane>
)";

	static const char* lane_loop_text = R"(
               OpBranch %native_lds_add_rtn_lhead_<index>
%native_lds_add_rtn_lhead_<index> = OpLabel
%native_lds_add_rtn_k_<index> = OpPhi %uint %<zero> %<lane_pred> %native_lds_add_rtn_knext_<index> %native_lds_add_rtn_lcont_<index>
%native_lds_add_rtn_res_<index> = OpPhi %uint %<res_init> %<lane_pred> %native_lds_add_rtn_rnext_<index> %native_lds_add_rtn_lcont_<index>
%native_lds_add_rtn_klt_<index> = OpULessThan %bool %native_lds_add_rtn_k_<index> %<lanes>
               OpLoopMerge %native_lds_add_rtn_lmerge_<index> %native_lds_add_rtn_lcont_<index> None
               OpBranchConditional %native_lds_add_rtn_klt_<index> %native_lds_add_rtn_lbody_<index> %native_lds_add_rtn_lmerge_<index>
%native_lds_add_rtn_lbody_<index> = OpLabel
%native_lds_add_rtn_isk_<index> = OpIEqual %bool %native_lds_add_rtn_lane_<index> %native_lds_add_rtn_k_<index>
%native_lds_add_rtn_do_<index> = OpLogicalAnd %bool %native_lds_add_rtn_can_<index> %native_lds_add_rtn_isk_<index>
               OpSelectionMerge %native_lds_add_rtn_smerge_<index> None
               OpBranchConditional %native_lds_add_rtn_do_<index> %native_lds_add_rtn_then_<index> %native_lds_add_rtn_smerge_<index>
%native_lds_add_rtn_then_<index> = OpLabel
%native_lds_add_rtn_ptr_<index> = OpAccessChain %_ptr_Workgroup_uint %lds %lds_index_<index>
%native_lds_add_rtn_prior_<index> = <atomic> %uint %native_lds_add_rtn_ptr_<index> %<scope> %<semantics> %native_lds_add_rtn_data_u_<index>
               OpBranch %native_lds_add_rtn_smerge_<index>
%native_lds_add_rtn_smerge_<index> = OpLabel
%native_lds_add_rtn_rnext_<index> = OpPhi %uint %native_lds_add_rtn_res_<index> %native_lds_add_rtn_lbody_<index> %native_lds_add_rtn_prior_<index> %native_lds_add_rtn_then_<index>
               OpBranch %native_lds_add_rtn_lcont_<index>
%native_lds_add_rtn_lcont_<index> = OpLabel
%native_lds_add_rtn_knext_<index> = OpIAdd %uint %native_lds_add_rtn_k_<index> %<one>
               OpBranch %native_lds_add_rtn_lhead_<index>
%native_lds_add_rtn_lmerge_<index> = OpLabel
)";

	static const char* split_wrap_text = R"(
%native_lds_add_rtn_sg_<index> = OpLoad %uint %gl_SubgroupID
%native_lds_add_rtn_ownp_<index> = OpBitwiseAnd %uint %native_lds_add_rtn_sg_<index> %split_parts_mask
               OpBranch %native_lds_add_rtn_entry_<index>
%native_lds_add_rtn_entry_<index> = OpLabel
               OpBranch %native_lds_add_rtn_phead_<index>
%native_lds_add_rtn_phead_<index> = OpLabel
%native_lds_add_rtn_p_<index> = OpPhi %uint %<zero> %native_lds_add_rtn_entry_<index> %native_lds_add_rtn_pnext_<index> %native_lds_add_rtn_pcont_<index>
%native_lds_add_rtn_ores_<index> = OpPhi %uint %<zero> %native_lds_add_rtn_entry_<index> %native_lds_add_rtn_onext_<index> %native_lds_add_rtn_pcont_<index>
%native_lds_add_rtn_plt_<index> = OpULessThan %bool %native_lds_add_rtn_p_<index> %split_parts
               OpLoopMerge %native_lds_add_rtn_pmerge_<index> %native_lds_add_rtn_pcont_<index> None
               OpBranchConditional %native_lds_add_rtn_plt_<index> %native_lds_add_rtn_pbody_<index> %native_lds_add_rtn_pmerge_<index>
%native_lds_add_rtn_pbody_<index> = OpLabel
%native_lds_add_rtn_isp_<index> = OpIEqual %bool %native_lds_add_rtn_ownp_<index> %native_lds_add_rtn_p_<index>
               OpSelectionMerge %native_lds_add_rtn_psmerge_<index> None
               OpBranchConditional %native_lds_add_rtn_isp_<index> %native_lds_add_rtn_pthen_<index> %native_lds_add_rtn_psmerge_<index>
%native_lds_add_rtn_pthen_<index> = OpLabel
<lane_loop>
               OpBranch %native_lds_add_rtn_psmerge_<index>
%native_lds_add_rtn_psmerge_<index> = OpLabel
%native_lds_add_rtn_onext_<index> = OpPhi %uint %native_lds_add_rtn_ores_<index> %native_lds_add_rtn_pbody_<index> %native_lds_add_rtn_res_<index> %native_lds_add_rtn_lmerge_<index>
%native_lds_add_rtn_sync_<index> = OpFunctionCall %uint %split_sync
               OpBranch %native_lds_add_rtn_pcont_<index>
%native_lds_add_rtn_pcont_<index> = OpLabel
%native_lds_add_rtn_pnext_<index> = OpIAdd %uint %native_lds_add_rtn_p_<index> %<one>
               OpBranch %native_lds_add_rtn_phead_<index>
%native_lds_add_rtn_pmerge_<index> = OpLabel
)";

	static const char* native_wrap_text = R"(
               OpBranch %native_lds_add_rtn_entry_<index>
%native_lds_add_rtn_entry_<index> = OpLabel
<lane_loop>
)";

	static const char* epilogue_text = R"(
               OpSelectionMerge %lds_exec_merge_<index> None
               OpBranchConditional %lds_active_<index> %native_lds_add_rtn_stthen_<index> %lds_exec_merge_<index>
%native_lds_add_rtn_stthen_<index> = OpLabel
%native_lds_add_rtn_result_f_<index> = OpBitcast %float %<final_res>
               OpStore %<destination> %native_lds_add_rtn_result_f_<index>
               OpBranch %lds_exec_merge_<index>
%lds_exec_merge_<index> = OpLabel
)";

	const String8 lane_loop = String8(lane_loop_text)
	                              .ReplaceStr("<lane_pred>", split ? "native_lds_add_rtn_pthen_" + index_string
	                                                               : "native_lds_add_rtn_entry_" + index_string)
	                              .ReplaceStr("<res_init>", split ? "native_lds_add_rtn_ores_" + index_string : zero);
	const String8 wrapped   = String8(split ? split_wrap_text : native_wrap_text).ReplaceStr("<lane_loop>", lane_loop);
	const String8 final_res = split ? "native_lds_add_rtn_ores_" + index_string : "native_lds_add_rtn_res_" + index_string;

	const auto body = (String8(prologue_text) + wrapped + String8(epilogue_text))
	                      .ReplaceStr("<address_check>", EmitLdsAddressCheck(spirv, "native_lds_add_rtn_addr_u_" + index_string,
	                                                                         inst.ds_offset, 1, index_string))
	                      .ReplaceStr("<index>", index_string)
	                      .ReplaceStr("<address>", address.value)
	                      .ReplaceStr("<data>", data.value)
	                      .ReplaceStr("<destination>", destination.value)
	                      .ReplaceStr("<host_lane>", host_lane)
	                      .ReplaceStr("<scope>", scope)
	                      .ReplaceStr("<semantics>", semantics)
	                      .ReplaceStr("<zero>", zero)
	                      .ReplaceStr("<one>", one)
	                      .ReplaceStr("<lanes>", lanes)
	                      .ReplaceStr("<final_res>", final_res)
	                      .ReplaceStr("<atomic>", param[0]);
	*dst_source += body;
	return true;
}

// ds_cmpst_rtn_b32: VDST receives the prior value; inactive lanes keep their VDST.
KYTY_RECOMPILER_FUNC(Recompile_DsCmpstRtn_VdstVaddrVdata2Offset)
{
	return EmitLdsCompareStore(index, code, dst_source, spirv, true);
}

// ds_cmpst_b32: the same compare-and-store without a VDST write.
KYTY_RECOMPILER_FUNC(Recompile_DsCmpst_VaddrVdata2Offset)
{
	return EmitLdsCompareStore(index, code, dst_source, spirv, false);
}

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
