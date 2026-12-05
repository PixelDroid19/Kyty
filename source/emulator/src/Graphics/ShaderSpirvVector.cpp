#include "ShaderSpirvInternal.h"
#include "ShaderParseInternal.h"

#include "ShaderSpirvEmitters.h"
#include "ShaderSpirvF16.h"
#include "ShaderSpirvTemplates.h"
#include "ShaderMaskAnalysis.h"
#include "ShaderNativeWaveInternal.h"

#include "Emulator/Config.h"
#include "Emulator/Graphics/ShaderComputeWaveAnalysis.h"
#include "Emulator/Graphics/ShaderComputeWaveSdwa.h"
#include "Emulator/Graphics/VulkanVertexInputFormat.h"
#include "Emulator/Graphics/Objects/VulkanImageFormat.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {

// The CLAMP output modifier saturates a float result to [0, 1]. MODE.DX10_CLAMP decides
// whether a NaN result becomes +0 or passes through; IEEE mode does not disable the clamp
// (ISA 3.5 and 6.2; measured on RDNA2 in both IEEE modes).
static const char* FloatClampModifier(const Spirv* spirv, bool instruction_clamp)
{
	if (!instruction_clamp || spirv == nullptr)
	{
		return "";
	}
	return spirv->IsDx10ClampEnabled() ? CLAMP_DX10 : CLAMP_PASSTHROUGH;
}

// OMOD scales a single-precision result by 2, 4 or 1/2 (ISA 6.2). The hardware ignores it
// in IEEE mode and whenever single-precision output denormals are enabled; when applied,
// zero and denormal results flush to +0 and the scale saturates to infinity. Stepping the
// exponent on the bit pattern keeps the host's own denormal handling out of the result.
static String8 FloatOutputModifier(const Spirv* spirv, const ShaderInstruction& inst)
{
	if (inst.dst.multiplier == 1.0f || spirv == nullptr || spirv->IsIeeeModeEnabled() ||
	    !spirv->Float32OutputDenormalsFlushed())
	{
		return "";
	}
	if (inst.dst.multiplier == 0.5f)
	{
		return OUTPUT_MODIFIER_HALVE;
	}
	const bool quadruple = inst.dst.multiplier == 4.0f;
	return String8(OUTPUT_MODIFIER_SCALE)
	    .ReplaceStr("<step>", spirv->GetConstantUint(quadruple ? 0x01000000u : 0x00800000u))
	    .ReplaceStr("<limit>", spirv->GetConstantUint(quadruple ? 0x7e800000u : 0x7f000000u));
}

// OMOD on a double- or half-precision result takes effect under the same rules, decided by
// the double/half FP_DENORM field (ISA 6.2).
static bool Fp64Fp16OutputModifierActive(const Spirv* spirv, const ShaderInstruction& inst)
{
	return inst.dst.multiplier != 1.0f && spirv != nullptr && !spirv->IsIeeeModeEnabled() && spirv->Float64Float16OutputDenormalsFlushed();
}

// Apply source modifiers on the bit pattern so a host that flushes floating-point
// operations still preserves denormals (and NaN signs) for these instructions.
static bool LoadFloatWithBitModifiers(Spirv* spirv, ShaderOperand op, const String8& result, const String8& index, String8* load)
{
	const bool absolute = op.absolute;
	const bool negate   = op.negate;
	if (!absolute && !negate)
	{
		return operand_load_float(spirv, op, result, index, load);
	}
	op.absolute = false;
	op.negate   = false;
	const String8 raw = "unmodified_" + result;
	if (!operand_load_float(spirv, op, raw, index, load))
	{
		return false;
	}
	String8 text = "\n%raw_bits_<r> = OpBitcast %uint %<raw>\n";
	String8 bits = "%raw_bits_<r>";
	if (absolute)
	{
		text += "%abs_bits_<r> = OpBitwiseAnd %uint " + bits + " %uint_0x7fffffff\n";
		bits = "%abs_bits_<r>";
	}
	if (negate)
	{
		text += "%neg_bits_<r> = OpBitwiseXor %uint " + bits + " %uint_0x80000000\n";
		bits = "%neg_bits_<r>";
	}
	text += "%<r> = OpBitcast %float " + bits + "\n";
	*load += text.ReplaceStr("<raw>", raw).ReplaceStr("<r>", result);
	return true;
}

static String8 FloatMinMaxInput(const Spirv* spirv, const String8& tag, const String8& operand)
{
	const bool flush = spirv->Float32InputDenormalsFlushed();
	const char* text = flush ? R"(
        %<t>_raw = OpBitcast %uint %<a>
        %<t>_mag = OpBitwiseAnd %uint %<t>_raw %uint_0x7fffffff
        %<t>_tiny = OpULessThan %bool %<t>_mag %uint_0x00800000
        %<t>_zero = OpBitwiseAnd %uint %<t>_raw %uint_0x80000000
        %<t> = OpSelect %uint %<t>_tiny %<t>_zero %<t>_raw
)" : "\n%<t> = OpBitcast %uint %<a>\n";
	return String8(text).ReplaceStr("<t>", tag).ReplaceStr("<a>", operand);
}

// Compare signed ordering keys, reversing the magnitude bits for negative operands.
// This orders -0 before +0 and preserves subnormals even when the host flushes FP.
// In IEEE mode a signaling NaN is quieted, taking the first one if both signal.
// Otherwise choose the numeric operand, or the second operand for two NaNs.
static String8 FloatMinMaxPair(const Spirv* spirv, const String8& tag, const String8& a, const String8& b, bool maximum)
{
	static const char* text = R"(
        %<t>_am = OpBitwiseAnd %uint %<a> %uint_0x7fffffff
        %<t>_bm = OpBitwiseAnd %uint %<b> %uint_0x7fffffff
        %<t>_an = OpUGreaterThan %bool %<t>_am %uint_0x7f800000
        %<t>_bn = OpUGreaterThan %bool %<t>_bm %uint_0x7f800000
        %<t>_asign = OpShiftRightArithmetic %uint %<a> %uint_31
        %<t>_bsign = OpShiftRightArithmetic %uint %<b> %uint_31
        %<t>_aflip = OpBitwiseAnd %uint %<t>_asign %uint_0x7fffffff
        %<t>_bflip = OpBitwiseAnd %uint %<t>_bsign %uint_0x7fffffff
        %<t>_akey = OpBitwiseXor %uint %<a> %<t>_aflip
        %<t>_bkey = OpBitwiseXor %uint %<b> %<t>_bflip
        %<t>_first = <compare> %bool %<t>_akey %<t>_bkey
        %<t>_numeric = OpSelect %uint %<t>_first %<a> %<b>
        %<t>_second_nan = OpSelect %uint %<t>_bn %<a> %<t>_numeric
        %<t>_quiet = OpSelect %uint %<t>_an %<b> %<t>_second_nan
<ieee>)";
	static const char* ieee = R"(
        %<t>_ap = OpULessThan %bool %<t>_am %uint_0x7fc00000
        %<t>_bp = OpULessThan %bool %<t>_bm %uint_0x7fc00000
        %<t>_as = OpLogicalAnd %bool %<t>_an %<t>_ap
        %<t>_bs = OpLogicalAnd %bool %<t>_bn %<t>_bp
        %<t>_aq = OpBitwiseOr %uint %<a> %uint_0x00400000
        %<t>_bq = OpBitwiseOr %uint %<b> %uint_0x00400000
        %<t>_second = OpSelect %uint %<t>_bs %<t>_bq %<t>_quiet
        %<t> = OpSelect %uint %<t>_as %<t>_aq %<t>_second
)";
	return String8(text)
	    .ReplaceStr("<ieee>", spirv->IsIeeeModeEnabled() ? ieee : "\n%<t> = OpCopyObject %uint %<t>_quiet\n")
	    .ReplaceStr("<compare>", maximum ? "OpSGreaterThan" : "OpSLessThan")
	    .ReplaceStr("<t>", tag)
	    .ReplaceStr("<a>", a)
	    .ReplaceStr("<b>", b);
}

static uint32_t null_mrt_target(ShaderInstructionFormat::Format format)
{
	switch (format)
	{
		case ShaderInstructionFormat::Mrt0OffOffComprVmDone: return 0;
		case ShaderInstructionFormat::Mrt1OffOffComprVmDone: return 1;
		case ShaderInstructionFormat::Mrt2OffOffComprVmDone: return 2;
		case ShaderInstructionFormat::Mrt3OffOffComprVmDone: return 3;
		case ShaderInstructionFormat::Mrt4OffOffComprVmDone: return 4;
		case ShaderInstructionFormat::Mrt5OffOffComprVmDone: return 5;
		case ShaderInstructionFormat::Mrt6OffOffComprVmDone: return 6;
		case ShaderInstructionFormat::Mrt7OffOffComprVmDone: return 7;
		KYTY_LOG_DEBUG("WARNING: not a null MRT done format (continuing)\n");
	}
	return 0;
}

// Null MRT done exports are no-ops unless they form the captured discard tail:
// SPI_SHADER_COL_FORMAT ZERO: the hardware drops every export to that target,
// so the recompiled shader must not store a color for it. The matching
// CB_SHADER_MASK nibble already clears the Vulkan color write mask.
constexpr uint8_t kColorExportModeZero = 0;

static bool PixelMrtProbeSelectsExport(const Spirv* spirv, uint32_t instruction_index, uint32_t target)
{
	if (spirv == nullptr || !spirv->UsesPixelMrtProbe())
	{
		return false;
	}
	const auto* input = spirv->GetPsInputInfo();
	return input != nullptr && input->input0_probe.mrt_target == target &&
	       ShaderPixelMrtProbeMatchesInstruction(spirv->GetCode(), *input, input->input0_probe) &&
	       input->input0_probe.export_ordinal == instruction_index;
}

static const char* ExpInactiveLabel(const ShaderInstruction& inst)
{
	return (inst.exp_control & 2u) != 0u ? "kill" : "continue";
}

static const char* ExpInactiveAction(const ShaderInstruction& inst)
{
	return (inst.exp_control & 2u) != 0u ? "OpKill" : "OpBranch %exp_merge_<index>";
}

// exec=0; EXP MRTn null/done; endpgm. The target number does not change the
// discard semantics.
KYTY_RECOMPILER_FUNC(Recompile_Exp_MrtNullDone)
{
	const auto& inst = code.GetInstructions().At(index);
	if (!ShaderIsNullMrtDoneFormat(inst.format)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !ShaderIsNullMrtDoneFormat(inst.format) condition ignored (continuing)\n"); }
	if (inst.src_num > 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: inst.src_num > 0 condition ignored (continuing)\n"); }
	const auto* info   = spirv->GetPsInputInfo();
	const auto  target = null_mrt_target(inst.format);
	const bool  uint16_output = info != nullptr && target < 8u && info->target_output_mode[target] == kShaderColorExportModeUint16Abgr;
	if (uint16_output && !ShaderIsUint16MrtOutput(info, target)) { return false; }

	if (index > 0 && index + 1 < code.GetInstructions().Size())
	{
		const auto& prev_inst = code.GetInstructions().At(index - 1);
		if (code.ReadBlock(prev_inst.pc).is_discard)
		{
			// The null export is the guest's inactive-execution tail. Its
			// presence is authoritative for this shader; DB_SHADER_CONTROL's
			// KILL_ENABLE bit is a pipeline scheduling hint and is not a reason
			// to drop the guest's execution-mask semantics.
			if (!uint16_output && info != nullptr && info->target_output_mode[target] != 4)
			{
				KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: info->target_output_mode[target] != 4 condition ignored (continuing)\n");
			}
			*dst_source += "        OpKill\n";
			return true;
		}
	}
	if (uint16_output) { return true; }

	// MRT0 null/done has only been evidenced as a discard tail. Keep unsupported
	// standalone MRT0 behavior strict; MRT1-3 remain captured no-op terminators.
	if (inst.format == ShaderInstructionFormat::Mrt0OffOffComprVmDone)
	{
		return false;
	}
	return true;
}

KYTY_RECOMPILER_FUNC(Recompile_Exp_NullVmDone)
{
	if (code.GetType() != ShaderType::Pixel || code.GetInstructions().At(index).src_num != 0)
	{
		return false;
	}
	// Pixel EXEC is represented per invocation. Invalid pixels must not commit
	// depth or stencil even though this export has no color/depth payload.
	static const char* text = R"(
         %null_exec_lo_<index> = OpLoad %uint %exec_lo
         %null_exec_hi_<index> = OpLoad %uint %exec_hi
         %null_exec_<index> = OpBitwiseOr %uint %null_exec_lo_<index> %null_exec_hi_<index>
         %null_valid_<index> = OpINotEqual %bool %null_exec_<index> %uint_0
               OpSelectionMerge %null_merge_<index> None
               OpBranchConditional %null_valid_<index> %null_merge_<index> %null_kill_<index>
         %null_kill_<index> = OpLabel
               OpKill
         %null_merge_<index> = OpLabel
)";
	*dst_source += String8(text).ReplaceStr("<index>", String8::FromPrintf("%u", index));
	return true;
}

// Compressed half2 MRT export → Location <mrt>. param[0] is the SPIR-V output
// variable name (outColor, outColor1, …).
KYTY_RECOMPILER_FUNC(Recompile_Exp_Mrt_Compr_Vsrc0Vsrc1)
{
	const auto& inst = code.GetInstructions().At(index);
	const auto* info = spirv->GetPsInputInfo();
	if (info == nullptr || param == nullptr || param[0] == nullptr) { return false; }

	// MRT index from trailing digit of outColor / outColorN.
	int mrt = 0;
	if (param[0][0] != '\0' && strcmp(param[0], "outColor") != 0)
	{
		const char* p = param[0];
		while (*p != '\0' && (*p < '0' || *p > '9'))
		{
			p++;
		}
		if (*p == '\0')
		{
			return false;
		}
		mrt = *p - '0';
	}
	if (mrt < 0 || mrt > 7)
	{
		return false;
	}
	if (info->target_output_mode[mrt] == kColorExportModeZero)
	{
		return true;
	}
	if (info->target_output_mode[mrt] == kShaderColorExportModeUint16Abgr)
	{
		if (!ShaderIsUint16MrtOutput(info, static_cast<uint32_t>(mrt)) || inst.src_num != 2 || inst.exp_control < 4u ||
		    inst.exp_control > 7u || (inst.exp_enable_mask != 3u && inst.exp_enable_mask != 12u && inst.exp_enable_mask != 15u) ||
		    inst.src[0].type != ShaderOperandType::Vgpr || inst.src[0].size != 1 || inst.src[1].type != ShaderOperandType::Vgpr ||
		    inst.src[1].size != 1 || PixelMrtProbeSelectsExport(spirv, index, static_cast<uint32_t>(mrt)))
		{
			return false;
		}
		if (spirv->GetConstantUint(0u) == "unknown_uint_constant" || spirv->GetConstantUint(1u) == "unknown_uint_constant" ||
		    spirv->GetConstantUint(2u) == "unknown_uint_constant" || spirv->GetConstantUint(3u) == "unknown_uint_constant" ||
		    spirv->GetConstantUint(16u) == "unknown_uint_constant")
		{
			return false;
		}

		const auto        index_str       = String8::FromPrintf("%u", index);
		const char* const enabled_names[] = {"uint_r", "uint_g", "uint_b", "uint_a"};
		String8           load_src0;
		String8           load_src1;
		String8           extract_values;
		String8           store_value;
		if ((inst.exp_enable_mask & 0x3u) != 0u)
		{
			const auto src0_value = operand_variable_to_str(inst.src[0]);
			load_src0 = spirv->CanLoadPackedHalfForExport(index, inst.src[0])
			                ? String8("%t2_<index> = OpLoad %uint %<src0_packed>")
			                      .ReplaceStr("<index>", index_str)
			                      .ReplaceStr("<src0_packed>", packed_half_shadow_to_str(inst.src[0]))
			                : (String8("%t1_<index> = OpLoad %float %<src0>\n         %t2_<index> = OpBitcast %uint %t1_<index>")
			                       .ReplaceStr("<index>", index_str)
			                       .ReplaceStr("<src0>", src0_value.value));
			extract_values += String8(R"(
         %uint_r_<index> = OpBitFieldUExtract %uint %t2_<index> %<zero> %<width>
         %uint_g_<index> = OpBitFieldUExtract %uint %t2_<index> %<width> %<width>)")
			                      .ReplaceStr("<index>", index_str);
		}
		if ((inst.exp_enable_mask & 0xcu) != 0u)
		{
			const auto src1_value = operand_variable_to_str(inst.src[1]);
			load_src1 = spirv->CanLoadPackedHalfForExport(index, inst.src[1])
			                ? String8("%t7_<index> = OpLoad %uint %<src1_packed>")
			                      .ReplaceStr("<index>", index_str)
			                      .ReplaceStr("<src1_packed>", packed_half_shadow_to_str(inst.src[1]))
			                : (String8("%t6_<index> = OpLoad %float %<src1>\n         %t7_<index> = OpBitcast %uint %t6_<index>")
			                       .ReplaceStr("<index>", index_str)
			                       .ReplaceStr("<src1>", src1_value.value));
			extract_values += String8(R"(
         %uint_b_<index> = OpBitFieldUExtract %uint %t7_<index> %<zero> %<width>
         %uint_a_<index> = OpBitFieldUExtract %uint %t7_<index> %<width> %<width>)")
			                      .ReplaceStr("<index>", index_str);
		}
		if (inst.exp_enable_mask == 0xfu)
		{
			const String8 export_value =
			    String8::FromPrintf("%%t11_<index> = OpCompositeConstruct %%v4uint %%%s_<index> %%%s_<index> %%%s_<index> %%%s_<index>",
			                        enabled_names[0], enabled_names[1], enabled_names[2], enabled_names[3])
			        .ReplaceStr("<index>", index_str);
			store_value = "OpStore %<mrt> %t11_<index>";
			extract_values += "\n";
			extract_values += export_value;
		} else
		{
			for (uint32_t component = 0; component < 4u; ++component)
			{
				if ((inst.exp_enable_mask & (1u << component)) == 0u)
				{
					continue;
				}
				store_value += String8::FromPrintf("%%exp_component_%u_<index> = OpAccessChain %%_ptr_Output_uint %%<mrt> %%uint_%u\n"
				                                   "         OpStore %%exp_component_%u_<index> %%%s_<index>\n",
				                                   component, component, component, enabled_names[component]);
			}
		}
		store_value                        = store_value.ReplaceStr("<index>", index_str);
		static const char* const uint_text = R"(
         %exp_exec_u_<index> = OpLoad %uint %exec_lo
         %exp_exec_b_<index> = OpINotEqual %bool %exp_exec_u_<index> %uint_0
               OpSelectionMerge %exp_merge_<index> None
               OpBranchConditional %exp_exec_b_<index> %exp_store_<index> %exp_<inactive>_<index>
         %exp_<inactive>_<index> = OpLabel
               <inactive_action>
         %exp_store_<index> = OpLabel
         <load_src0>
         <load_src1>
         <extract_values>
               <store_value>
               OpBranch %exp_merge_<index>
         %exp_merge_<index> = OpLabel
)";
		*dst_source +=
		    String8(uint_text)
		        .ReplaceStr("<inactive>", ExpInactiveLabel(inst))
		        .ReplaceStr("<inactive_action>", ExpInactiveAction(inst))
		        .ReplaceStr("<load_src0>", load_src0)
		        .ReplaceStr("<load_src1>", load_src1)
		        .ReplaceStr(
		            "<extract_values>",
		            extract_values.ReplaceStr("<zero>", spirv->GetConstantUint(0u)).ReplaceStr("<width>", spirv->GetConstantUint(16u)))
		        .ReplaceStr("<store_value>", store_value)
		        .ReplaceStr("<mrt>", param[0])
		        .ReplaceStr("<index>", index_str);
		return true;
	}
	const uint8_t mode = info->target_output_mode[mrt];
	if (mode != 4 && mode != 5 && mode != 6)
	{
		KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: info->target_output_mode[mrt] != 4 condition ignored (continuing)\n");
	}
	const char* unpack = ShaderCompressedColorExportUnpack(mode);

	if (!operand_is_variable(inst.src[0]))
	{
		KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.src[0]) condition ignored (continuing)\n");
	}
	if ((inst.exp_enable_mask & 0xcu) != 0 && !operand_is_variable(inst.src[1]))
	{
		KYTY_LOG_LIMIT(Log::Level::Warn, 8,
		               "WARNING: (inst.exp_enable_mask & 0xcu) != 0 && !operand_is_variable(inst.src[1]) condition ignored (continuing)\n");
	}

	auto src0_value = operand_variable_to_str(inst.src[0]);
	auto src1_value = operand_variable_to_str(inst.src[1]);

	// TODO() check VSKIP

	const auto index_str = String8::FromPrintf("%u", index);
	String8    load_src0;
	String8    load_src1;
	if (spirv->CanLoadPackedHalfForExport(index, inst.src[0]))
	{
		load_src0 = String8("%t2_<index> = OpLoad %uint %<src0_packed>")
		                .ReplaceStr("<index>", index_str)
		                .ReplaceStr("<src0_packed>", packed_half_shadow_to_str(inst.src[0]));
	} else
	{
		load_src0 =
		    (String8("%t1_<index> = OpLoad %float %<src0>\n") + String8(' ', 9) + String8("%t2_<index> = OpBitcast %uint %t1_<index>"))
		        .ReplaceStr("<index>", index_str)
		        .ReplaceStr("<src0>", src0_value.value);
	}
	if (spirv->CanLoadPackedHalfForExport(index, inst.src[1]))
	{
		load_src1 = String8("%t7_<index> = OpLoad %uint %<src1_packed>")
		                .ReplaceStr("<index>", index_str)
		                .ReplaceStr("<src1_packed>", packed_half_shadow_to_str(inst.src[1]));
	} else
	{
		load_src1 =
		    (String8("%t6_<index> = OpLoad %float %<src1>\n") + String8(' ', 9) + String8("%t7_<index> = OpBitcast %uint %t6_<index>"))
		        .ReplaceStr("<index>", index_str)
		        .ReplaceStr("<src1>", src1_value.value);
	}

	static const char* text           = R"(
         %exp_exec_u_<index> = OpLoad %uint %exec_lo
         %exp_exec_b_<index> = OpINotEqual %bool %exp_exec_u_<index> %uint_0
               OpSelectionMerge %exp_merge_<index> None
               OpBranchConditional %exp_exec_b_<index> %exp_store_<index> %exp_<inactive>_<index>
         %exp_<inactive>_<index> = OpLabel
               <inactive_action>
         %exp_store_<index> = OpLabel
		 %exp_old_<index> = OpLoad %v4float %<mrt>
		 %exp_old0_<index> = OpCompositeExtract %float %exp_old_<index> 0
		 %exp_old1_<index> = OpCompositeExtract %float %exp_old_<index> 1
		 %exp_old2_<index> = OpCompositeExtract %float %exp_old_<index> 2
		 %exp_old3_<index> = OpCompositeExtract %float %exp_old_<index> 3
         <load_src0>
         %t3_<index> = OpExtInst %v2float %GLSL_std_450 <unpack> %t2_<index>
         %t4_<index> = OpCompositeExtract %float %t3_<index> 0
         %t5_<index> = OpCompositeExtract %float %t3_<index> 1
         <load_src1>
		 %t8_<index> = OpExtInst %v2float %GLSL_std_450 <unpack> %t7_<index>
         %t9_<index> = OpCompositeExtract %float %t8_<index> 0
         %t10_<index> = OpCompositeExtract %float %t8_<index> 1
		 <tap_load>
		 <export_value>
		 <mrt_probe>
		       OpStore %<mrt> %t11_<index>
               OpBranch %exp_merge_<index>
         %exp_merge_<index> = OpLabel
)";
	const uint32_t     component0     = ShaderColorExportSourceComponent(info->target_output_order[mrt], 0);
	const uint32_t     component1     = ShaderColorExportSourceComponent(info->target_output_order[mrt], 1);
	const uint32_t     component2     = ShaderColorExportSourceComponent(info->target_output_order[mrt], 2);
	const uint32_t     component3     = ShaderColorExportSourceComponent(info->target_output_order[mrt], 3);
	const char*        enabled_names[] = {"t4", "t5", "t9", "t10"};
	const char*        disabled_names[] = {"exp_old0", "exp_old1", "exp_old2", "exp_old3"};
	const char*        source_names[4] {};
	for (uint32_t component = 0; component < 4; component++)
	{
		source_names[component] = (inst.exp_enable_mask & (1u << component)) != 0 ? enabled_names[component] : disabled_names[component];
	}
	uint32_t tap_pc = 0;
	int      tap_register = 0;
	const bool fragment_tap = FragmentTapSelection(code, info->fragment_tap, &tap_pc, &tap_register);
	const String8 tap_load = fragment_tap
	                             ? String8("%fs_tap_out_0_<index> = OpLoad %float %fs_tap_0\n"
	                                       "         %fs_tap_out_1_<index> = OpLoad %float %fs_tap_1\n"
	                                       "         %fs_tap_out_2_<index> = OpLoad %float %fs_tap_2\n"
	                                       "         %fs_tap_out_3_<index> = OpLoad %float %fs_tap_3")
	                                   .ReplaceStr("<index>", index_str)
	                             : String8();
	const String8 export_value =
	    fragment_tap
	        ? String8("%t11_<index> = OpCompositeConstruct %v4float %fs_tap_out_0_<index> %fs_tap_out_1_<index> "
	                  "%fs_tap_out_2_<index> %fs_tap_out_3_<index>")
	              .ReplaceStr("<index>", index_str)
	        : String8::FromPrintf("%%t11_<index> = OpCompositeConstruct %%v4float %%%s_<index> %%%s_<index> %%%s_<index> %%%s_<index>",
	                              source_names[component0], source_names[component1], source_names[component2], source_names[component3]);
	String8 mrt_probe;
	if (PixelMrtProbeSelectsExport(spirv, index, static_cast<uint32_t>(mrt)) &&
	    !spirv->EmitPixelRgbaProbe(&mrt_probe, index, String8::FromPrintf("%%t11_%u", index), "pixel_mrt_probe", true))
	{
		return false;
	}

	*dst_source += String8(text)
	                   .ReplaceStr("<export_value>", export_value)
	                   .ReplaceStr("<mrt_probe>", mrt_probe)
	                   .ReplaceStr("<inactive>", ExpInactiveLabel(inst))
	                   .ReplaceStr("<inactive_action>", ExpInactiveAction(inst))
	                   .ReplaceStr("<index>", index_str)
	                   .ReplaceStr("<load_src0>", load_src0)
	                   .ReplaceStr("<load_src1>", load_src1)
	                   .ReplaceStr("<tap_load>", tap_load)
	                   .ReplaceStr("<unpack>", unpack)
	                   .ReplaceStr("<src0>", src0_value.value)
	                   .ReplaceStr("<src1>", src1_value.value)
	                   .ReplaceStr("<mrt>", param[0]);

	return true;
}

// Full float32 MRT export → Location <mrt>.
KYTY_RECOMPILER_FUNC(Recompile_Exp_Mrt_Full_Vsrc0Vsrc1Vsrc2Vsrc3)
{
	const auto& inst = code.GetInstructions().At(index);
	const auto* info = spirv->GetPsInputInfo();
	if (info == nullptr) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: info == nullptr condition ignored (continuing)\n"); }
	if (param[0] == nullptr) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: param[0] == nullptr condition ignored (continuing)\n"); }

	int mrt = 0;
	if (strcmp(param[0], "outColor") != 0)
	{
		const char* p = param[0];
		while (*p != '\0' && (*p < '0' || *p > '9'))
		{
			p++;
		}
		if (*p == '\0') { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: unsupported condition ignored (continuing)\n"); }
		mrt = *p - '0';
	}
	if (mrt < 0 || mrt > 7) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: mrt < 0 || mrt > 7 condition ignored (continuing)\n"); }
	if (info->target_output_mode[mrt] == kColorExportModeZero)
	{
		return true;
	}
	if (info->target_output_mode[mrt] != 9) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: info->target_output_mode[mrt] != 9 condition ignored (continuing)\n"); }

	if (!operand_is_variable(inst.src[0])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.src[0]) condition ignored (continuing)\n"); }
	if (!operand_is_variable(inst.src[1])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.src[1]) condition ignored (continuing)\n"); }
	if (!operand_is_variable(inst.src[2])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.src[2]) condition ignored (continuing)\n"); }
	if (!operand_is_variable(inst.src[3])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.src[3]) condition ignored (continuing)\n"); }

	auto src0_value = operand_variable_to_str(inst.src[0]);
	auto src1_value = operand_variable_to_str(inst.src[1]);
	auto src2_value = operand_variable_to_str(inst.src[2]);
	auto src3_value = operand_variable_to_str(inst.src[3]);

	// TODO() check VSKIP

	static const char* text           = R"(
         %exp_exec_u_<index> = OpLoad %uint %exec_lo
         %exp_exec_b_<index> = OpINotEqual %bool %exp_exec_u_<index> %uint_0
               OpSelectionMerge %exp_merge_<index> None
               OpBranchConditional %exp_exec_b_<index> %exp_store_<index> %exp_<inactive>_<index>
         %exp_<inactive>_<index> = OpLabel
               <inactive_action>
         %exp_store_<index> = OpLabel
         %t0_<index> = OpLoad %float %<src0>
		 %t1_<index> = OpLoad %float %<src1>
		 %t2_<index> = OpLoad %float %<src2>
		 %t3_<index> = OpLoad %float %<src3>
		 <export_value>
		 <mrt_probe>
		 <store_value>
               OpBranch %exp_merge_<index>
         %exp_merge_<index> = OpLabel
)";
	const uint32_t     component0     = ShaderColorExportSourceComponent(info->target_output_order[mrt], 0);
	const uint32_t     component1     = ShaderColorExportSourceComponent(info->target_output_order[mrt], 1);
	const uint32_t     component2     = ShaderColorExportSourceComponent(info->target_output_order[mrt], 2);
	const uint32_t     component3     = ShaderColorExportSourceComponent(info->target_output_order[mrt], 3);
	const char*        source_names[] = {"t0", "t1", "t2", "t3"};
	const String8      export_value =
	    String8::FromPrintf("%%t11_<index> = OpCompositeConstruct %%v4float %%%s_<index> %%%s_<index> %%%s_<index> %%%s_<index>",
	                        source_names[component0], source_names[component1], source_names[component2], source_names[component3]);
	String8 store_value = "OpStore %<mrt> %t11_<index>";
	if ((inst.exp_enable_mask & 0xfu) != 0xfu)
	{
		// Partial enable masks accumulate per enabled logical channel without
		// reading the framebuffer or supplying values for unexported ones.
		const uint32_t mapped_sources[] = {component0, component1, component2, component3};
		store_value                     = String8();
		for (uint32_t component = 0; component < 4u; ++component)
		{
			if ((inst.exp_enable_mask & (1u << component)) == 0u) { continue; }
			store_value += String8::FromPrintf("%%exp_component_%u_<index> = OpAccessChain %%_ptr_Output_float %%<mrt> "
			                                   "%%uint_%u\n         OpStore %%exp_component_%u_<index> %%%s_<index>\n",
			                                   component, component, component, source_names[mapped_sources[component]]);
		}
	}
	String8 mrt_probe;
	if (PixelMrtProbeSelectsExport(spirv, index, static_cast<uint32_t>(mrt)) &&
	    !spirv->EmitPixelRgbaProbe(&mrt_probe, index, String8::FromPrintf("%%t11_%u", index), "pixel_mrt_probe", true))
	{
		return false;
	}

	*dst_source += String8(text)
	                   .ReplaceStr("<export_value>", export_value)
	                   .ReplaceStr("<mrt_probe>", mrt_probe)
	                   .ReplaceStr("<store_value>", store_value)
	                   .ReplaceStr("<inactive>", ExpInactiveLabel(inst))
	                   .ReplaceStr("<inactive_action>", ExpInactiveAction(inst))
	                   .ReplaceStr("<index>", String8::FromPrintf("%u", index))
	                   .ReplaceStr("<src0>", src0_value.value)
	                   .ReplaceStr("<src1>", src1_value.value)
	                   .ReplaceStr("<src2>", src2_value.value)
	                   .ReplaceStr("<src3>", src3_value.value)
	                   .ReplaceStr("<mrt>", param[0]);

	return true;
}

// RDNA2 EXP target 8 is the fragment depth export. The parser admits only the
// evidenced one-channel, full-precision VM form. Nonterminal inactive exports
// skip the store and rejoin later guest code; DONE exports discard inactive lanes.
KYTY_RECOMPILER_FUNC(Recompile_Exp_PixelZ_Vsrc0Vm)
{
	const auto& inst = code.GetInstructions().At(index);
	if (!operand_is_variable(inst.src[0])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.src[0]) condition ignored (continuing)\n"); }
	if (param[0] == nullptr) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: param[0] == nullptr condition ignored (continuing)\n"); }

	const auto src0_value = operand_variable_to_str(inst.src[0]);
	static const char* text = R"(
         %exp_exec_u_<index> = OpLoad %uint %exec_lo
         %exp_exec_b_<index> = OpINotEqual %bool %exp_exec_u_<index> %uint_0
               OpSelectionMerge %exp_merge_<index> None
               OpBranchConditional %exp_exec_b_<index> %exp_store_<index> %exp_<inactive>_<index>
         %exp_<inactive>_<index> = OpLabel
               <inactive_action>
         %exp_store_<index> = OpLabel
         %t0_<index> = OpLoad %float %<src0>
               OpStore %<depth> %t0_<index>
               OpBranch %exp_merge_<index>
         %exp_merge_<index> = OpLabel
)";

	*dst_source += String8(text)
	                   .ReplaceStr("<inactive>", ExpInactiveLabel(inst))
	                   .ReplaceStr("<inactive_action>", ExpInactiveAction(inst))
	                   .ReplaceStr("<index>", String8::FromPrintf("%u", index))
	                   .ReplaceStr("<src0>", src0_value.value)
	                   .ReplaceStr("<depth>", param[0]);

	return true;
}

/* XXX: 0, 1, 2, 3, 4 */
KYTY_RECOMPILER_FUNC(Recompile_Exp_Param_XXX_Vsrc0Vsrc1Vsrc2Vsrc3)
{
	const auto& inst = code.GetInstructions().At(index);
	if (inst.exp_control != 0u || inst.exp_enable_mask == 0u || (inst.exp_enable_mask & 0xf0u) != 0u || inst.src_num != 4)
	{
		return false;
	}
	for (uint32_t source = 0u; source < 4u; ++source)
	{
		if (!operand_is_variable(inst.src[source])) { return false; }
	}

	// TODO() check VSKIP

	static const char* text = R"(
         %t0_<index> = OpLoad %float %<src0>
         %t1_<index> = OpLoad %float %<src1>
         %t2_<index> = OpLoad %float %<src2>
         %t3_<index> = OpLoad %float %<src3>
         %t4_<index> = OpCompositeConstruct %v4float %t0_<index> %t1_<index> %t2_<index> %t3_<index>
               OpStore %<param> %t4_<index>
)";

	const auto index_str = String8::FromPrintf("%u", index);
	const auto zero_uint = spirv->GetConstantUint(0u);
	if (zero_uint == "unknown_uint_constant") { return false; }
	String8 source_values[4];
	String8 partial_loads;
	String8 partial_stores;
	for (uint32_t component = 0u; component < 4u; ++component)
	{
		if ((inst.exp_enable_mask & (1u << component)) == 0u) { continue; }
		source_values[component] = operand_variable_to_str(inst.src[component]).value;
		if (inst.exp_enable_mask != 0xfu)
		{
			partial_loads += String8::FromPrintf("%%t%u_<index> = OpLoad %%float %%<src>\n", component)
			                     .ReplaceStr("<index>", index_str)
			                     .ReplaceStr("<src>", source_values[component]);
			partial_stores += String8::FromPrintf("%%exp_component_%u_<index> = OpAccessChain %%_ptr_Output_float %%<param> %%uint_%u\n"
			                                     "         OpStore %%exp_component_%u_<index> %%t%u_<index>\n",
			                                     component, component, component, component)
			                      .ReplaceStr("<index>", index_str)
			                      .ReplaceStr("<param>", param[0]);
		}
	}
	String8 probe_source;

	if (spirv->UsesVertexClipProbe() && inst.format == ShaderInstructionFormat::Param0Vsrc0Vsrc1Vsrc2Vsrc3 &&
	    (inst.exp_enable_mask & 0x03u) == 0x03u)
	{
		const auto scope     = spirv->GetConstantUint(1u);
		const auto semantics = spirv->GetConstantUint(SPIRV_DEVICE_MEMORY_ACQ_REL);
		const auto one       = spirv->GetConstantUint(1u);
		const auto sign_mask = spirv->GetConstantUint(0x80000000u);
		if (scope == "unknown_uint_constant" || semantics == "unknown_uint_constant" || one == "unknown_uint_constant" ||
		    zero_uint == "unknown_uint_constant" || sign_mask == "unknown_uint_constant")
		{
			return false;
		}

		static const char* vertex_param0_probe = R"(
%vertex_param0_probe_exports_ptr_<index> = OpAccessChain %_ptr_StorageBuffer_uint %vertex_clip_probe %int_10
%vertex_param0_probe_exports_prior_<index> = OpAtomicIAdd %uint %vertex_param0_probe_exports_ptr_<index> %<scope> %<semantics> %<one>
%vertex_param0_probe_x_nan_<index> = OpIsNan %bool %t0_<index>
%vertex_param0_probe_y_nan_<index> = OpIsNan %bool %t1_<index>
%vertex_param0_probe_x_inf_<index> = OpIsInf %bool %t0_<index>
%vertex_param0_probe_y_inf_<index> = OpIsInf %bool %t1_<index>
%vertex_param0_probe_nan_<index> = OpLogicalOr %bool %vertex_param0_probe_x_nan_<index> %vertex_param0_probe_y_nan_<index>
%vertex_param0_probe_inf_<index> = OpLogicalOr %bool %vertex_param0_probe_x_inf_<index> %vertex_param0_probe_y_inf_<index>
%vertex_param0_probe_invalid_<index> = OpLogicalOr %bool %vertex_param0_probe_nan_<index> %vertex_param0_probe_inf_<index>
               OpSelectionMerge %vertex_param0_probe_merge_<index> None
               OpBranchConditional %vertex_param0_probe_invalid_<index> %vertex_param0_probe_invalid_block_<index> %vertex_param0_probe_finite_block_<index>
%vertex_param0_probe_invalid_block_<index> = OpLabel
%vertex_param0_probe_nonfinite_ptr_<index> = OpAccessChain %_ptr_StorageBuffer_uint %vertex_clip_probe %int_11
%vertex_param0_probe_nonfinite_prior_<index> = OpAtomicIAdd %uint %vertex_param0_probe_nonfinite_ptr_<index> %<scope> %<semantics> %<one>
               OpBranch %vertex_param0_probe_merge_<index>
%vertex_param0_probe_finite_block_<index> = OpLabel
%vertex_param0_probe_x_bits_<index> = OpBitcast %uint %t0_<index>
%vertex_param0_probe_x_sign_<index> = OpBitwiseAnd %uint %vertex_param0_probe_x_bits_<index> %<sign_mask>
%vertex_param0_probe_x_negative_<index> = OpINotEqual %bool %vertex_param0_probe_x_sign_<index> %<zero_uint>
%vertex_param0_probe_x_inverted_<index> = OpNot %uint %vertex_param0_probe_x_bits_<index>
%vertex_param0_probe_x_positive_<index> = OpBitwiseXor %uint %vertex_param0_probe_x_bits_<index> %<sign_mask>
%vertex_param0_probe_x_ordered_<index> = OpSelect %uint %vertex_param0_probe_x_negative_<index> %vertex_param0_probe_x_inverted_<index> %vertex_param0_probe_x_positive_<index>
%vertex_param0_probe_y_bits_<index> = OpBitcast %uint %t1_<index>
%vertex_param0_probe_y_sign_<index> = OpBitwiseAnd %uint %vertex_param0_probe_y_bits_<index> %<sign_mask>
%vertex_param0_probe_y_negative_<index> = OpINotEqual %bool %vertex_param0_probe_y_sign_<index> %<zero_uint>
%vertex_param0_probe_y_inverted_<index> = OpNot %uint %vertex_param0_probe_y_bits_<index>
%vertex_param0_probe_y_positive_<index> = OpBitwiseXor %uint %vertex_param0_probe_y_bits_<index> %<sign_mask>
%vertex_param0_probe_y_ordered_<index> = OpSelect %uint %vertex_param0_probe_y_negative_<index> %vertex_param0_probe_y_inverted_<index> %vertex_param0_probe_y_positive_<index>
%vertex_param0_probe_min_x_ptr_<index> = OpAccessChain %_ptr_StorageBuffer_uint %vertex_clip_probe %int_12
%vertex_param0_probe_min_x_prior_<index> = OpAtomicUMin %uint %vertex_param0_probe_min_x_ptr_<index> %<scope> %<semantics> %vertex_param0_probe_x_ordered_<index>
%vertex_param0_probe_max_x_ptr_<index> = OpAccessChain %_ptr_StorageBuffer_uint %vertex_clip_probe %int_13
%vertex_param0_probe_max_x_prior_<index> = OpAtomicUMax %uint %vertex_param0_probe_max_x_ptr_<index> %<scope> %<semantics> %vertex_param0_probe_x_ordered_<index>
%vertex_param0_probe_min_y_ptr_<index> = OpAccessChain %_ptr_StorageBuffer_uint %vertex_clip_probe %int_14
%vertex_param0_probe_min_y_prior_<index> = OpAtomicUMin %uint %vertex_param0_probe_min_y_ptr_<index> %<scope> %<semantics> %vertex_param0_probe_y_ordered_<index>
%vertex_param0_probe_max_y_ptr_<index> = OpAccessChain %_ptr_StorageBuffer_uint %vertex_clip_probe %int_15
%vertex_param0_probe_max_y_prior_<index> = OpAtomicUMax %uint %vertex_param0_probe_max_y_ptr_<index> %<scope> %<semantics> %vertex_param0_probe_y_ordered_<index>
               OpBranch %vertex_param0_probe_merge_<index>
%vertex_param0_probe_merge_<index> = OpLabel
)";

		probe_source = String8(vertex_param0_probe)
		                   .ReplaceStr("<index>", index_str)
		                   .ReplaceStr("<scope>", scope)
		                   .ReplaceStr("<semantics>", semantics)
		                   .ReplaceStr("<one>", one)
		                   .ReplaceStr("<zero_uint>", zero_uint)
		                   .ReplaceStr("<sign_mask>", sign_mask);
	}
	static const char* parameter_exec = R"(
%parameter_exec_<index> = OpLoad %uint %exec_lo
%parameter_active_<index> = OpINotEqual %bool %parameter_exec_<index> %<zero_uint>
               OpSelectionMerge %parameter_merge_<index> None
               OpBranchConditional %parameter_active_<index> %parameter_export_<index> %parameter_merge_<index>
%parameter_export_<index> = OpLabel
)";
	static const char* parameter_exec_merge = R"(
               OpBranch %parameter_merge_<index>
%parameter_merge_<index> = OpLabel
)";
	const auto guard = String8(parameter_exec).ReplaceStr("<index>", index_str).ReplaceStr("<zero_uint>", zero_uint);
	*dst_source += guard;
	if (inst.exp_enable_mask == 0xfu)
	{
		*dst_source += String8(text)
		               .ReplaceStr("<index>", index_str)
		               .ReplaceStr("<src0>", source_values[0])
		               .ReplaceStr("<src1>", source_values[1])
		               .ReplaceStr("<src2>", source_values[2])
		               .ReplaceStr("<src3>", source_values[3])
		               .ReplaceStr("<param>", param[0]);
	} else
	{
		*dst_source += partial_loads;
		*dst_source += partial_stores;
	}
	*dst_source += probe_source;
	*dst_source += String8(parameter_exec_merge).ReplaceStr("<index>", index_str);

	return true;
}

KYTY_RECOMPILER_FUNC(Recompile_Exp_Pos0Vsrc0Vsrc1Vsrc2Vsrc3Done)
{
	const auto& inst = code.GetInstructions().At(index);
	const bool nonfinal_position = inst.format == ShaderInstructionFormat::Pos0Vsrc0Vsrc1Vsrc2Vsrc3;
	if (nonfinal_position)
	{
		if (!Config::IsNextGen() || code.GetType() != ShaderType::Vertex || inst.exp_control != 0u ||
		    inst.exp_enable_mask != 15u || inst.src_num != 4 || ((inst.raw_word >> 4u) & 0x3fu) != 12u ||
		    (inst.raw_word & 0xfu) != 15u || ((inst.raw_word >> 10u) & 7u) != 0u)
		{
			return false;
		}
		for (const auto& source: inst.src)
		{
			if (source.type != ShaderOperandType::Vgpr || source.size != 1) { return false; }
		}
	}

	if (!operand_is_variable(inst.src[0])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.src[0]) condition ignored (continuing)\n"); }
	if (!operand_is_variable(inst.src[1])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.src[1]) condition ignored (continuing)\n"); }
	if (!operand_is_variable(inst.src[2])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.src[2]) condition ignored (continuing)\n"); }
	if (!operand_is_variable(inst.src[3])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.src[3]) condition ignored (continuing)\n"); }

	auto src0_value = operand_variable_to_str(inst.src[0]);
	auto src1_value = operand_variable_to_str(inst.src[1]);
	auto src2_value = operand_variable_to_str(inst.src[2]);
	auto src3_value = operand_variable_to_str(inst.src[3]);

	// TODO() check VSKIP

	static const char* text = R"(
         %t0_<index> = OpLoad %float %<src0>
         %t1_<index> = OpLoad %float %<src1>
         %t2_<index> = OpLoad %float %<src2>
         %t3_<index> = OpLoad %float %<src3>
         %t4_<index> = OpCompositeConstruct %v4float %t0_<index> %t1_<index> %t2_<index> %t3_<index>
         %t5_<index> = OpAccessChain %_ptr_Output_v4float %outPerVertex %int_per_vertex_0
               OpStore %t5_<index> %t4_<index>
)";

	const auto index_str = String8::FromPrintf("%u", index);
	const auto zero_uint = spirv->GetConstantUint(0u);
	if (zero_uint == "unknown_uint_constant") { return false; }
	// EXP observes EXEC for its stores and probe side effects; idle lanes do none of them.
	static const char* position_exec = R"(
%position_exec_<index> = OpLoad %uint %exec_lo
%position_active_<index> = OpINotEqual %bool %position_exec_<index> %<zero_uint>
               OpSelectionMerge %position_merge_<index> None
               OpBranchConditional %position_active_<index> %position_export_<index> %position_merge_<index>
%position_export_<index> = OpLabel
)";
	*dst_source += String8(position_exec).ReplaceStr("<index>", index_str).ReplaceStr("<zero_uint>", zero_uint);
	*dst_source += String8(text)
	                   .ReplaceStr("<index>", index_str)
	                   .ReplaceStr("<src0>", src0_value.value)
	                   .ReplaceStr("<src1>", src1_value.value)
	                   .ReplaceStr("<src2>", src2_value.value)
	                   .ReplaceStr("<src3>", src3_value.value);

	if (spirv->UsesVertexClipProbe())
	{
		const auto scope      = spirv->GetConstantUint(1u);
		const auto semantics  = spirv->GetConstantUint(SPIRV_DEVICE_MEMORY_ACQ_REL);
		const auto one        = spirv->GetConstantUint(1u);
		const auto zero_uint                                = spirv->GetConstantUint(0u);
		const auto sign_mask                                = spirv->GetConstantUint(0x80000000u);
		const auto zero_float                               = spirv->GetConstantFloat(0.0f);
		const auto clip_w_nonpositive_member                = spirv->GetConstantInt(31);
		const auto clip_xy_outside_member                   = spirv->GetConstantInt(32);
		const auto clip_z_outside_zero_to_one_member        = spirv->GetConstantInt(33);
		const auto clip_inside_zero_to_one_member           = spirv->GetConstantInt(34);
		const auto clip_z_outside_negative_one_to_one_member = spirv->GetConstantInt(35);
		const auto clip_inside_negative_one_to_one_member    = spirv->GetConstantInt(36);
		if (scope == "unknown_uint_constant" || semantics == "unknown_uint_constant" || one == "unknown_uint_constant" ||
		    zero_uint == "unknown_uint_constant" || sign_mask == "unknown_uint_constant" ||
		    zero_float == "unknown_float_constant" || clip_w_nonpositive_member == "unknown_int_constant" ||
		    clip_xy_outside_member == "unknown_int_constant" ||
		    clip_z_outside_zero_to_one_member == "unknown_int_constant" ||
		    clip_inside_zero_to_one_member == "unknown_int_constant" ||
		    clip_z_outside_negative_one_to_one_member == "unknown_int_constant" ||
		    clip_inside_negative_one_to_one_member == "unknown_int_constant")
		{
			return false;
		}

		static const char* vertex_clip_probe = R"(
%vertex_clip_probe_x_<index> = OpCompositeExtract %float %t4_<index> 0
%vertex_clip_probe_y_<index> = OpCompositeExtract %float %t4_<index> 1
%vertex_clip_probe_z_<index> = OpCompositeExtract %float %t4_<index> 2
%vertex_clip_probe_w_<index> = OpCompositeExtract %float %t4_<index> 3
%vertex_clip_probe_invocations_ptr_<index> = OpAccessChain %_ptr_StorageBuffer_uint %vertex_clip_probe %int_0
%vertex_clip_probe_invocations_prior_<index> = OpAtomicIAdd %uint %vertex_clip_probe_invocations_ptr_<index> %<scope> %<semantics> %<one>
%vertex_clip_probe_x_nan_<index> = OpIsNan %bool %vertex_clip_probe_x_<index>
%vertex_clip_probe_y_nan_<index> = OpIsNan %bool %vertex_clip_probe_y_<index>
%vertex_clip_probe_z_nan_<index> = OpIsNan %bool %vertex_clip_probe_z_<index>
%vertex_clip_probe_w_nan_<index> = OpIsNan %bool %vertex_clip_probe_w_<index>
%vertex_clip_probe_x_inf_<index> = OpIsInf %bool %vertex_clip_probe_x_<index>
%vertex_clip_probe_y_inf_<index> = OpIsInf %bool %vertex_clip_probe_y_<index>
%vertex_clip_probe_z_inf_<index> = OpIsInf %bool %vertex_clip_probe_z_<index>
%vertex_clip_probe_w_inf_<index> = OpIsInf %bool %vertex_clip_probe_w_<index>
%vertex_clip_probe_nan_xy_<index> = OpLogicalOr %bool %vertex_clip_probe_x_nan_<index> %vertex_clip_probe_y_nan_<index>
%vertex_clip_probe_nan_zw_<index> = OpLogicalOr %bool %vertex_clip_probe_z_nan_<index> %vertex_clip_probe_w_nan_<index>
%vertex_clip_probe_nan_<index> = OpLogicalOr %bool %vertex_clip_probe_nan_xy_<index> %vertex_clip_probe_nan_zw_<index>
%vertex_clip_probe_inf_xy_<index> = OpLogicalOr %bool %vertex_clip_probe_x_inf_<index> %vertex_clip_probe_y_inf_<index>
%vertex_clip_probe_inf_zw_<index> = OpLogicalOr %bool %vertex_clip_probe_z_inf_<index> %vertex_clip_probe_w_inf_<index>
%vertex_clip_probe_inf_<index> = OpLogicalOr %bool %vertex_clip_probe_inf_xy_<index> %vertex_clip_probe_inf_zw_<index>
%vertex_clip_probe_raw_invalid_<index> = OpLogicalOr %bool %vertex_clip_probe_nan_<index> %vertex_clip_probe_inf_<index>
               OpSelectionMerge %vertex_clip_probe_raw_merge_<index> None
               OpBranchConditional %vertex_clip_probe_raw_invalid_<index> %vertex_clip_probe_raw_invalid_block_<index> %vertex_clip_probe_raw_finite_block_<index>
%vertex_clip_probe_raw_invalid_block_<index> = OpLabel
%vertex_clip_probe_nonfinite_ptr_<index> = OpAccessChain %_ptr_StorageBuffer_uint %vertex_clip_probe %int_1
%vertex_clip_probe_nonfinite_prior_<index> = OpAtomicIAdd %uint %vertex_clip_probe_nonfinite_ptr_<index> %<scope> %<semantics> %<one>
               OpBranch %vertex_clip_probe_raw_merge_<index>
%vertex_clip_probe_raw_finite_block_<index> = OpLabel
%vertex_clip_probe_w_nonpositive_<index> = OpFOrdLessThanEqual %bool %vertex_clip_probe_w_<index> %<zero_float>
               OpSelectionMerge %vertex_clip_probe_w_class_merge_<index> None
               OpBranchConditional %vertex_clip_probe_w_nonpositive_<index> %vertex_clip_probe_w_nonpositive_block_<index> %vertex_clip_probe_w_positive_block_<index>
%vertex_clip_probe_w_nonpositive_block_<index> = OpLabel
%vertex_clip_probe_w_nonpositive_ptr_<index> = OpAccessChain %_ptr_StorageBuffer_uint %vertex_clip_probe %<clip_w_nonpositive_member>
%vertex_clip_probe_w_nonpositive_prior_<index> = OpAtomicIAdd %uint %vertex_clip_probe_w_nonpositive_ptr_<index> %<scope> %<semantics> %<one>
               OpBranch %vertex_clip_probe_w_class_merge_<index>
%vertex_clip_probe_w_positive_block_<index> = OpLabel
%vertex_clip_probe_neg_w_<index> = OpFNegate %float %vertex_clip_probe_w_<index>
%vertex_clip_probe_x_inside_low_<index> = OpFOrdGreaterThanEqual %bool %vertex_clip_probe_x_<index> %vertex_clip_probe_neg_w_<index>
%vertex_clip_probe_x_inside_high_<index> = OpFOrdLessThanEqual %bool %vertex_clip_probe_x_<index> %vertex_clip_probe_w_<index>
%vertex_clip_probe_x_inside_<index> = OpLogicalAnd %bool %vertex_clip_probe_x_inside_low_<index> %vertex_clip_probe_x_inside_high_<index>
%vertex_clip_probe_y_inside_low_<index> = OpFOrdGreaterThanEqual %bool %vertex_clip_probe_y_<index> %vertex_clip_probe_neg_w_<index>
%vertex_clip_probe_y_inside_high_<index> = OpFOrdLessThanEqual %bool %vertex_clip_probe_y_<index> %vertex_clip_probe_w_<index>
%vertex_clip_probe_y_inside_<index> = OpLogicalAnd %bool %vertex_clip_probe_y_inside_low_<index> %vertex_clip_probe_y_inside_high_<index>
%vertex_clip_probe_xy_inside_<index> = OpLogicalAnd %bool %vertex_clip_probe_x_inside_<index> %vertex_clip_probe_y_inside_<index>
%vertex_clip_probe_xy_outside_<index> = OpLogicalNot %bool %vertex_clip_probe_xy_inside_<index>
%vertex_clip_probe_z01_inside_low_<index> = OpFOrdGreaterThanEqual %bool %vertex_clip_probe_z_<index> %<zero_float>
%vertex_clip_probe_z01_inside_high_<index> = OpFOrdLessThanEqual %bool %vertex_clip_probe_z_<index> %vertex_clip_probe_w_<index>
%vertex_clip_probe_z01_inside_<index> = OpLogicalAnd %bool %vertex_clip_probe_z01_inside_low_<index> %vertex_clip_probe_z01_inside_high_<index>
%vertex_clip_probe_z01_outside_<index> = OpLogicalNot %bool %vertex_clip_probe_z01_inside_<index>
%vertex_clip_probe_z01_outside_class_<index> = OpLogicalAnd %bool %vertex_clip_probe_xy_inside_<index> %vertex_clip_probe_z01_outside_<index>
%vertex_clip_probe_inside01_class_<index> = OpLogicalAnd %bool %vertex_clip_probe_xy_inside_<index> %vertex_clip_probe_z01_inside_<index>
%vertex_clip_probe_zn11_inside_low_<index> = OpFOrdGreaterThanEqual %bool %vertex_clip_probe_z_<index> %vertex_clip_probe_neg_w_<index>
%vertex_clip_probe_zn11_inside_high_<index> = OpFOrdLessThanEqual %bool %vertex_clip_probe_z_<index> %vertex_clip_probe_w_<index>
%vertex_clip_probe_zn11_inside_<index> = OpLogicalAnd %bool %vertex_clip_probe_zn11_inside_low_<index> %vertex_clip_probe_zn11_inside_high_<index>
%vertex_clip_probe_zn11_outside_<index> = OpLogicalNot %bool %vertex_clip_probe_zn11_inside_<index>
%vertex_clip_probe_zn11_outside_class_<index> = OpLogicalAnd %bool %vertex_clip_probe_xy_inside_<index> %vertex_clip_probe_zn11_outside_<index>
%vertex_clip_probe_insiden11_class_<index> = OpLogicalAnd %bool %vertex_clip_probe_xy_inside_<index> %vertex_clip_probe_zn11_inside_<index>
%vertex_clip_probe_xy_outside_value_<index> = OpSelect %uint %vertex_clip_probe_xy_outside_<index> %<one> %<zero_uint>
%vertex_clip_probe_z01_outside_value_<index> = OpSelect %uint %vertex_clip_probe_z01_outside_class_<index> %<one> %<zero_uint>
%vertex_clip_probe_inside01_value_<index> = OpSelect %uint %vertex_clip_probe_inside01_class_<index> %<one> %<zero_uint>
%vertex_clip_probe_zn11_outside_value_<index> = OpSelect %uint %vertex_clip_probe_zn11_outside_class_<index> %<one> %<zero_uint>
%vertex_clip_probe_insiden11_value_<index> = OpSelect %uint %vertex_clip_probe_insiden11_class_<index> %<one> %<zero_uint>
%vertex_clip_probe_xy_outside_ptr_<index> = OpAccessChain %_ptr_StorageBuffer_uint %vertex_clip_probe %<clip_xy_outside_member>
%vertex_clip_probe_xy_outside_prior_<index> = OpAtomicIAdd %uint %vertex_clip_probe_xy_outside_ptr_<index> %<scope> %<semantics> %vertex_clip_probe_xy_outside_value_<index>
%vertex_clip_probe_z01_outside_ptr_<index> = OpAccessChain %_ptr_StorageBuffer_uint %vertex_clip_probe %<clip_z_outside_zero_to_one_member>
%vertex_clip_probe_z01_outside_prior_<index> = OpAtomicIAdd %uint %vertex_clip_probe_z01_outside_ptr_<index> %<scope> %<semantics> %vertex_clip_probe_z01_outside_value_<index>
%vertex_clip_probe_inside01_ptr_<index> = OpAccessChain %_ptr_StorageBuffer_uint %vertex_clip_probe %<clip_inside_zero_to_one_member>
%vertex_clip_probe_inside01_prior_<index> = OpAtomicIAdd %uint %vertex_clip_probe_inside01_ptr_<index> %<scope> %<semantics> %vertex_clip_probe_inside01_value_<index>
%vertex_clip_probe_zn11_outside_ptr_<index> = OpAccessChain %_ptr_StorageBuffer_uint %vertex_clip_probe %<clip_z_outside_negative_one_to_one_member>
%vertex_clip_probe_zn11_outside_prior_<index> = OpAtomicIAdd %uint %vertex_clip_probe_zn11_outside_ptr_<index> %<scope> %<semantics> %vertex_clip_probe_zn11_outside_value_<index>
%vertex_clip_probe_insiden11_ptr_<index> = OpAccessChain %_ptr_StorageBuffer_uint %vertex_clip_probe %<clip_inside_negative_one_to_one_member>
%vertex_clip_probe_insiden11_prior_<index> = OpAtomicIAdd %uint %vertex_clip_probe_insiden11_ptr_<index> %<scope> %<semantics> %vertex_clip_probe_insiden11_value_<index>
%vertex_clip_probe_x_over_w_<index> = OpFDiv %float %vertex_clip_probe_x_<index> %vertex_clip_probe_w_<index>
%vertex_clip_probe_y_over_w_<index> = OpFDiv %float %vertex_clip_probe_y_<index> %vertex_clip_probe_w_<index>
%vertex_clip_probe_z_over_w_<index> = OpFDiv %float %vertex_clip_probe_z_<index> %vertex_clip_probe_w_<index>
%vertex_clip_probe_x_over_w_nan_<index> = OpIsNan %bool %vertex_clip_probe_x_over_w_<index>
%vertex_clip_probe_y_over_w_nan_<index> = OpIsNan %bool %vertex_clip_probe_y_over_w_<index>
%vertex_clip_probe_z_over_w_nan_<index> = OpIsNan %bool %vertex_clip_probe_z_over_w_<index>
%vertex_clip_probe_x_over_w_inf_<index> = OpIsInf %bool %vertex_clip_probe_x_over_w_<index>
%vertex_clip_probe_y_over_w_inf_<index> = OpIsInf %bool %vertex_clip_probe_y_over_w_<index>
%vertex_clip_probe_z_over_w_inf_<index> = OpIsInf %bool %vertex_clip_probe_z_over_w_<index>
%vertex_clip_probe_ratio_nan_xy_<index> = OpLogicalOr %bool %vertex_clip_probe_x_over_w_nan_<index> %vertex_clip_probe_y_over_w_nan_<index>
%vertex_clip_probe_ratio_nan_<index> = OpLogicalOr %bool %vertex_clip_probe_ratio_nan_xy_<index> %vertex_clip_probe_z_over_w_nan_<index>
%vertex_clip_probe_ratio_inf_xy_<index> = OpLogicalOr %bool %vertex_clip_probe_x_over_w_inf_<index> %vertex_clip_probe_y_over_w_inf_<index>
%vertex_clip_probe_ratio_inf_<index> = OpLogicalOr %bool %vertex_clip_probe_ratio_inf_xy_<index> %vertex_clip_probe_z_over_w_inf_<index>
%vertex_clip_probe_ratio_invalid_<index> = OpLogicalOr %bool %vertex_clip_probe_ratio_nan_<index> %vertex_clip_probe_ratio_inf_<index>
               OpSelectionMerge %vertex_clip_probe_ratio_merge_<index> None
               OpBranchConditional %vertex_clip_probe_ratio_invalid_<index> %vertex_clip_probe_ratio_invalid_block_<index> %vertex_clip_probe_ratio_finite_block_<index>
%vertex_clip_probe_ratio_invalid_block_<index> = OpLabel
               OpBranch %vertex_clip_probe_ratio_merge_<index>
%vertex_clip_probe_ratio_finite_block_<index> = OpLabel
%vertex_clip_probe_w_bits_<index> = OpBitcast %uint %vertex_clip_probe_w_<index>
%vertex_clip_probe_w_sign_<index> = OpBitwiseAnd %uint %vertex_clip_probe_w_bits_<index> %<sign_mask>
%vertex_clip_probe_w_negative_<index> = OpINotEqual %bool %vertex_clip_probe_w_sign_<index> %<zero_uint>
%vertex_clip_probe_w_inverted_<index> = OpNot %uint %vertex_clip_probe_w_bits_<index>
%vertex_clip_probe_w_positive_<index> = OpBitwiseXor %uint %vertex_clip_probe_w_bits_<index> %<sign_mask>
%vertex_clip_probe_w_ordered_<index> = OpSelect %uint %vertex_clip_probe_w_negative_<index> %vertex_clip_probe_w_inverted_<index> %vertex_clip_probe_w_positive_<index>
%vertex_clip_probe_x_over_w_bits_<index> = OpBitcast %uint %vertex_clip_probe_x_over_w_<index>
%vertex_clip_probe_x_over_w_sign_<index> = OpBitwiseAnd %uint %vertex_clip_probe_x_over_w_bits_<index> %<sign_mask>
%vertex_clip_probe_x_over_w_negative_<index> = OpINotEqual %bool %vertex_clip_probe_x_over_w_sign_<index> %<zero_uint>
%vertex_clip_probe_x_over_w_inverted_<index> = OpNot %uint %vertex_clip_probe_x_over_w_bits_<index>
%vertex_clip_probe_x_over_w_positive_<index> = OpBitwiseXor %uint %vertex_clip_probe_x_over_w_bits_<index> %<sign_mask>
%vertex_clip_probe_x_over_w_ordered_<index> = OpSelect %uint %vertex_clip_probe_x_over_w_negative_<index> %vertex_clip_probe_x_over_w_inverted_<index> %vertex_clip_probe_x_over_w_positive_<index>
%vertex_clip_probe_y_over_w_bits_<index> = OpBitcast %uint %vertex_clip_probe_y_over_w_<index>
%vertex_clip_probe_y_over_w_sign_<index> = OpBitwiseAnd %uint %vertex_clip_probe_y_over_w_bits_<index> %<sign_mask>
%vertex_clip_probe_y_over_w_negative_<index> = OpINotEqual %bool %vertex_clip_probe_y_over_w_sign_<index> %<zero_uint>
%vertex_clip_probe_y_over_w_inverted_<index> = OpNot %uint %vertex_clip_probe_y_over_w_bits_<index>
%vertex_clip_probe_y_over_w_positive_<index> = OpBitwiseXor %uint %vertex_clip_probe_y_over_w_bits_<index> %<sign_mask>
%vertex_clip_probe_y_over_w_ordered_<index> = OpSelect %uint %vertex_clip_probe_y_over_w_negative_<index> %vertex_clip_probe_y_over_w_inverted_<index> %vertex_clip_probe_y_over_w_positive_<index>
%vertex_clip_probe_z_over_w_bits_<index> = OpBitcast %uint %vertex_clip_probe_z_over_w_<index>
%vertex_clip_probe_z_over_w_sign_<index> = OpBitwiseAnd %uint %vertex_clip_probe_z_over_w_bits_<index> %<sign_mask>
%vertex_clip_probe_z_over_w_negative_<index> = OpINotEqual %bool %vertex_clip_probe_z_over_w_sign_<index> %<zero_uint>
%vertex_clip_probe_z_over_w_inverted_<index> = OpNot %uint %vertex_clip_probe_z_over_w_bits_<index>
%vertex_clip_probe_z_over_w_positive_<index> = OpBitwiseXor %uint %vertex_clip_probe_z_over_w_bits_<index> %<sign_mask>
%vertex_clip_probe_z_over_w_ordered_<index> = OpSelect %uint %vertex_clip_probe_z_over_w_negative_<index> %vertex_clip_probe_z_over_w_inverted_<index> %vertex_clip_probe_z_over_w_positive_<index>
%vertex_clip_probe_min_w_ptr_<index> = OpAccessChain %_ptr_StorageBuffer_uint %vertex_clip_probe %int_2
%vertex_clip_probe_min_w_prior_<index> = OpAtomicUMin %uint %vertex_clip_probe_min_w_ptr_<index> %<scope> %<semantics> %vertex_clip_probe_w_ordered_<index>
%vertex_clip_probe_max_w_ptr_<index> = OpAccessChain %_ptr_StorageBuffer_uint %vertex_clip_probe %int_3
%vertex_clip_probe_max_w_prior_<index> = OpAtomicUMax %uint %vertex_clip_probe_max_w_ptr_<index> %<scope> %<semantics> %vertex_clip_probe_w_ordered_<index>
%vertex_clip_probe_min_x_over_w_ptr_<index> = OpAccessChain %_ptr_StorageBuffer_uint %vertex_clip_probe %int_4
%vertex_clip_probe_min_x_over_w_prior_<index> = OpAtomicUMin %uint %vertex_clip_probe_min_x_over_w_ptr_<index> %<scope> %<semantics> %vertex_clip_probe_x_over_w_ordered_<index>
%vertex_clip_probe_max_x_over_w_ptr_<index> = OpAccessChain %_ptr_StorageBuffer_uint %vertex_clip_probe %int_5
%vertex_clip_probe_max_x_over_w_prior_<index> = OpAtomicUMax %uint %vertex_clip_probe_max_x_over_w_ptr_<index> %<scope> %<semantics> %vertex_clip_probe_x_over_w_ordered_<index>
%vertex_clip_probe_min_y_over_w_ptr_<index> = OpAccessChain %_ptr_StorageBuffer_uint %vertex_clip_probe %int_6
%vertex_clip_probe_min_y_over_w_prior_<index> = OpAtomicUMin %uint %vertex_clip_probe_min_y_over_w_ptr_<index> %<scope> %<semantics> %vertex_clip_probe_y_over_w_ordered_<index>
%vertex_clip_probe_max_y_over_w_ptr_<index> = OpAccessChain %_ptr_StorageBuffer_uint %vertex_clip_probe %int_7
%vertex_clip_probe_max_y_over_w_prior_<index> = OpAtomicUMax %uint %vertex_clip_probe_max_y_over_w_ptr_<index> %<scope> %<semantics> %vertex_clip_probe_y_over_w_ordered_<index>
%vertex_clip_probe_min_z_over_w_ptr_<index> = OpAccessChain %_ptr_StorageBuffer_uint %vertex_clip_probe %int_8
%vertex_clip_probe_min_z_over_w_prior_<index> = OpAtomicUMin %uint %vertex_clip_probe_min_z_over_w_ptr_<index> %<scope> %<semantics> %vertex_clip_probe_z_over_w_ordered_<index>
%vertex_clip_probe_max_z_over_w_ptr_<index> = OpAccessChain %_ptr_StorageBuffer_uint %vertex_clip_probe %int_9
%vertex_clip_probe_max_z_over_w_prior_<index> = OpAtomicUMax %uint %vertex_clip_probe_max_z_over_w_ptr_<index> %<scope> %<semantics> %vertex_clip_probe_z_over_w_ordered_<index>
               OpBranch %vertex_clip_probe_ratio_merge_<index>
%vertex_clip_probe_ratio_merge_<index> = OpLabel
               OpBranch %vertex_clip_probe_w_class_merge_<index>
%vertex_clip_probe_w_class_merge_<index> = OpLabel
               OpBranch %vertex_clip_probe_raw_merge_<index>
%vertex_clip_probe_raw_merge_<index> = OpLabel
)";

		*dst_source += String8(vertex_clip_probe)
		                   .ReplaceStr("<index>", index_str)
		                   .ReplaceStr("<scope>", scope)
		                   .ReplaceStr("<semantics>", semantics)
		                   .ReplaceStr("<one>", one)
		                   .ReplaceStr("<zero_uint>", zero_uint)
		                   .ReplaceStr("<sign_mask>", sign_mask)
		                   .ReplaceStr("<zero_float>", zero_float)
		                   .ReplaceStr("<clip_w_nonpositive_member>", clip_w_nonpositive_member)
		                   .ReplaceStr("<clip_xy_outside_member>", clip_xy_outside_member)
		                   .ReplaceStr("<clip_z_outside_zero_to_one_member>", clip_z_outside_zero_to_one_member)
		                   .ReplaceStr("<clip_inside_zero_to_one_member>", clip_inside_zero_to_one_member)
		                   .ReplaceStr("<clip_z_outside_negative_one_to_one_member>",
		                               clip_z_outside_negative_one_to_one_member)
		                   .ReplaceStr("<clip_inside_negative_one_to_one_member>",
		                               clip_inside_negative_one_to_one_member);
	}
	static const char* position_exec_merge = R"(
               OpBranch %position_merge_<index>
%position_merge_<index> = OpLabel
)";
	*dst_source += String8(position_exec_merge).ReplaceStr("<index>", index_str);

	return true;
}

KYTY_RECOMPILER_FUNC(Recompile_Exp_Pos1OffOffVsrc0Off)
{
	const auto& inst = code.GetInstructions().At(index);
	const bool  full_pos1 = inst.format == ShaderInstructionFormat::Pos1Vsrc0Vsrc1Vsrc2Vsrc3 ||
	                        inst.format == ShaderInstructionFormat::Pos1Vsrc0Vsrc1Vsrc2Vsrc3Done;
	const bool  final_pos1 = inst.format == ShaderInstructionFormat::Pos1Vsrc0OffOffOffDone ||
	                         inst.format == ShaderInstructionFormat::Pos1Vsrc0Vsrc1Vsrc2Vsrc3Done;
	const bool  x_only_pos1 = inst.format == ShaderInstructionFormat::Pos1Vsrc0OffOffOff ||
	                          inst.format == ShaderInstructionFormat::Pos1Vsrc0OffOffOffDone;
	if (x_only_pos1 || (full_pos1 && spirv->UsesVertexClipDistance0Export()))
	{
		const uint32_t expected_mask = full_pos1 ? 0xfu : 1u;
		const int      expected_srcs = full_pos1 ? 4 : 1;
		const uint32_t clip_count    = spirv->VertexClipDistanceCount();
		if (!Config::IsNextGen() || clip_count == 0u || (clip_count > 1u && !full_pos1) || inst.exp_enable_mask != expected_mask ||
		    inst.exp_control != (final_pos1 ? 2u : 0u) || inst.src_num != expected_srcs ||
		    ((inst.raw_word >> 4u) & 0x3fu) != 13u || (inst.raw_word & 0xfu) != expected_mask ||
		    ((inst.raw_word >> 10u) & 7u) != inst.exp_control)
		{
			return false;
		}
		for (uint32_t c = 0; c < clip_count; ++c)
		{
			if (inst.src[c].type != ShaderOperandType::Vgpr || inst.src[c].size != 1)
			{
				return false;
			}
		}
		const auto index_str = String8::FromPrintf("%u", index);
		*dst_source += String8::FromPrintf(
		    "%%clip_exec_%s = OpLoad %%uint %%exec_lo\n"
		    "%%clip_active_%s = OpINotEqual %%bool %%clip_exec_%s %%uint_0\n"
		    "               OpSelectionMerge %%clip_merge_%s None\n"
		    "               OpBranchConditional %%clip_active_%s %%clip_export_%s %%clip_merge_%s\n"
		    "%%clip_export_%s = OpLabel\n",
		    index_str.c_str(), index_str.c_str(), index_str.c_str(), index_str.c_str(), index_str.c_str(), index_str.c_str(),
		    index_str.c_str(), index_str.c_str());
		for (uint32_t c = 0; c < clip_count; ++c)
		{
			const auto suffix = c == 0u ? String8() : String8::FromPrintf("_%u", c);
			*dst_source += String8::FromPrintf(
			    "%%clip_source_%s%s = OpLoad %%float %%%s\n"
			    "%%clip_target_%s%s = OpAccessChain %%_ptr_Output_float %%outPerVertex %%int_2 %%int_%u\n"
			    "               OpStore %%clip_target_%s%s %%clip_source_%s%s\n",
			    index_str.c_str(), suffix.c_str(), operand_variable_to_str(inst.src[c]).value.c_str(), index_str.c_str(), suffix.c_str(), c,
			    index_str.c_str(), suffix.c_str(), index_str.c_str(), suffix.c_str());
		}
		*dst_source += String8::FromPrintf(
		    "               OpBranch %%clip_merge_%s\n"
		    "%%clip_merge_%s = OpLabel\n",
		    index_str.c_str(), index_str.c_str());
		return true;
	}
	const auto& layer_src     = full_pos1 ? inst.src[2] : inst.src[0];
	const uint32_t layer_mask_en = full_pos1 ? 0xfu : 4u;
	const int      layer_srcs    = full_pos1 ? 4 : 1;
	if (!Config::IsNextGen() || !spirv->UsesVertexLayerExport() || inst.exp_enable_mask != layer_mask_en ||
	    inst.src_num != layer_srcs || layer_src.type != ShaderOperandType::Vgpr || layer_src.size != 1)
	{
		return false;
	}
	const auto layer_mask = spirv->GetConstantUint(0x7ffu);
	if (layer_mask == "unknown_uint_constant") { return false; }
	// The miscellaneous position vector carries the render-target layer in
	// Z[10:0]. Active lanes export it to the layer builtin; idle lanes keep
	// whatever value the variable already holds.
	static const char* text = R"(
%layer_exec_<index> = OpLoad %uint %exec_lo
%layer_active_<index> = OpINotEqual %bool %layer_exec_<index> %uint_0
               OpSelectionMerge %layer_merge_<index> None
               OpBranchConditional %layer_active_<index> %layer_export_<index> %layer_merge_<index>
%layer_export_<index> = OpLabel
%layer_source_<index> = OpLoad %float %<source>
%layer_bits_<index> = OpBitcast %uint %layer_source_<index>
%layer_unsigned_<index> = OpBitwiseAnd %uint %layer_bits_<index> %<mask>
%layer_signed_<index> = OpBitcast %int %layer_unsigned_<index>
               OpStore %gl_Layer %layer_signed_<index>
               OpBranch %layer_merge_<index>
%layer_merge_<index> = OpLabel
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<index>", String8::FromPrintf("%u", index))
	                   .ReplaceStr("<source>", operand_variable_to_str(layer_src).value)
	                   .ReplaceStr("<mask>", layer_mask);
	return true;
}

KYTY_RECOMPILER_FUNC(Recompile_Exp_PrimVsrc0OffOffOffDone)
{
	const auto& inst    = code.GetInstructions().At(index);
	const auto* vs_info = spirv->GetVsInputInfo();

	if (!operand_is_variable(inst.src[0])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.src[0]) condition ignored (continuing)\n"); }

	return (vs_info != nullptr && vs_info->gs_prolog);
}


KYTY_RECOMPILER_FUNC(Recompile_VCmp_XXX_F32_SmaskVsrc0Vsrc1)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0;
	String8 load1;

	String8 index_str = String8::FromPrintf("%u", index);

	const bool single_vcc_hi = inst.dst.type == ShaderOperandType::VccHi && inst.dst.size == 1;
	if (!operand_is_variable(inst.dst) || (!single_vcc_hi && inst.dst.size != 2)) { return false; }

	auto dst_value0 = single_vcc_hi ? operand_variable_to_str(inst.dst) : operand_variable_to_str(inst.dst, 0);
	auto dst_value1 = single_vcc_hi ? SpirvValue {} : operand_variable_to_str(inst.dst, 1);
	if (dst_value0.type != SpirvType::Uint || (!single_vcc_hi && dst_value1.type != SpirvType::Uint)) { return false; }

	if (!operand_load_float(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}
	if (!operand_load_float(spirv, inst.src[1], "t1_<index>", index_str, &load1))
	{
		return false;
	}

	// TODO() check VSKIP
	// TODO() check EXEC

	static const char* text = R"(
          <load0>
          <load1>
          %t2_<index> = <param> %bool %t0_<index> %t1_<index>
          %t3_<index> = OpSelect %uint %t2_<index> %uint_1 %uint_0
          OpStore %<dst0> %t3_<index>
          <clear_high>
)";
	const auto clear_high = single_vcc_hi || spirv->NativeWave32() ? String8 {} : String8("OpStore %<dst1> %uint_0").ReplaceStr("<dst1>", dst_value1.value);
	*dst_source += String8(text)
	                   .ReplaceStr("<dst0>", dst_value0.value)
	                   .ReplaceStr("<clear_high>", clear_high)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<param>", param[0])
	                   .ReplaceStr("<index>", index_str);

	return true;
}

/* XXX: Eq, Ne, Gt, Ge, F, Le, T */
KYTY_RECOMPILER_FUNC(Recompile_VCmp_XXX_I32_SmaskVsrc0Vsrc1)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0;
	String8 load1;

	String8 index_str = String8::FromPrintf("%u", index);

	const bool single_vcc_hi = inst.dst.type == ShaderOperandType::VccHi && inst.dst.size == 1;
	if (!operand_is_variable(inst.dst) || (!single_vcc_hi && inst.dst.size != 2)) { return false; }

	auto dst_value0 = single_vcc_hi ? operand_variable_to_str(inst.dst) : operand_variable_to_str(inst.dst, 0);
	auto dst_value1 = single_vcc_hi ? SpirvValue {} : operand_variable_to_str(inst.dst, 1);
	if (dst_value0.type != SpirvType::Uint || (!single_vcc_hi && dst_value1.type != SpirvType::Uint)) { return false; }

	if (operand_is_exec(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: operand_is_exec(inst.dst) condition ignored (continuing)\n"); }

	if (!operand_load_int(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}
	if (!operand_load_int(spirv, inst.src[1], "t1_<index>", index_str, &load1))
	{
		return false;
	}

	// TODO() check VSKIP
	// TODO() check EXEC

	static const char* text = R"(
          <load0>
          <load1>
          %t2_<index> = <param> %bool %t0_<index> %t1_<index>
          %t3_<index> = OpSelect %uint %t2_<index> %uint_1 %uint_0
          OpStore %<dst0> %t3_<index>
          <clear_high>
)";
	const auto clear_high = single_vcc_hi || spirv->NativeWave32() ? String8 {} : String8("OpStore %<dst1> %uint_0").ReplaceStr("<dst1>", dst_value1.value);
	*dst_source += String8(text)
	                   .ReplaceStr("<dst0>", dst_value0.value)
	                   .ReplaceStr("<clear_high>", clear_high)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<param>", param[0])
	                   .ReplaceStr("<index>", index_str);

	return true;
}

/* XXX: Le, Ge, F, Gt, Lt, T */
KYTY_RECOMPILER_FUNC(Recompile_VCmp_XXX_U32_SmaskVsrc0Vsrc1)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0;
	String8 load1;

	String8 index_str = String8::FromPrintf("%u", index);

	const bool single_vcc_hi = inst.dst.type == ShaderOperandType::VccHi && inst.dst.size == 1;
	if (!operand_is_variable(inst.dst) || (!single_vcc_hi && inst.dst.size != 2)) { return false; }

	auto dst_value0 = single_vcc_hi ? operand_variable_to_str(inst.dst) : operand_variable_to_str(inst.dst, 0);
	auto dst_value1 = single_vcc_hi ? SpirvValue {} : operand_variable_to_str(inst.dst, 1);
	if (dst_value0.type != SpirvType::Uint || (!single_vcc_hi && dst_value1.type != SpirvType::Uint)) { return false; }

	if (operand_is_exec(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: operand_is_exec(inst.dst) condition ignored (continuing)\n"); }

	if (!operand_load_uint(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}
	if (!operand_load_uint(spirv, inst.src[1], "t1_<index>", index_str, &load1))
	{
		return false;
	}

	// TODO() check VSKIP
	// TODO() check EXEC

	static const char* text = R"(
          <load0>
          <load1>
          %t2_<index> = <param> %bool %t0_<index> %t1_<index>
          %t3_<index> = OpSelect %uint %t2_<index> %uint_1 %uint_0
          OpStore %<dst0> %t3_<index>
          <clear_high>
)";
	const auto clear_high = single_vcc_hi || spirv->NativeWave32() ? String8 {} : String8("OpStore %<dst1> %uint_0").ReplaceStr("<dst1>", dst_value1.value);
	*dst_source += String8(text)
	                   .ReplaceStr("<dst0>", dst_value0.value)
	                   .ReplaceStr("<clear_high>", clear_high)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<param>", param[0])
	                   .ReplaceStr("<index>", index_str);

	return true;
}

static void append_cmpx_result(String8* dst_source, const String8& load0, const String8& load1, const String8& predicate,
                               const String8& index_str)
{
	static const char* text = R"(
          <load0>
          <load1>
          %t2_<index> = <predicate> %bool %t0_<index> %t1_<index>
          %t3_<index> = OpSelect %uint %t2_<index> %uint_1 %uint_0
          %texec_<index> = OpLoad %uint %exec_lo
          %tmasked_<index> = OpBitwiseAnd %uint %t3_<index> %texec_<index>
          OpStore %exec_lo %tmasked_<index>
          OpStore %exec_hi %uint_0
          <execz>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<predicate>", predicate)
	                   .ReplaceStr("<execz>", EXECZ)
	                   .ReplaceStr("<index>", index_str);
}

/* XXX: Eq, Ne */
KYTY_RECOMPILER_FUNC(Recompile_VCmpx_XXX_I32_SmaskVsrc0Vsrc1)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0;
	String8 load1;

	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_load_int(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}
	if (!operand_load_int(spirv, inst.src[1], "t1_<index>", index_str, &load1))
	{
		return false;
	}

	// TODO() check VSKIP
	append_cmpx_result(dst_source, load0, load1, param[0], index_str);

	return true;
}

// VOPC compare-and-update-exec helper for unsigned 32-bit predicates.
KYTY_RECOMPILER_FUNC(Recompile_VCmpx_XXX_U32_SmaskVsrc0Vsrc1)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0;
	String8 load1;

	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_load_uint(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}
	if (!operand_load_uint(spirv, inst.src[1], "t1_<index>", index_str, &load1))
	{
		return false;
	}

	// TODO() check VSKIP
	append_cmpx_result(dst_source, load0, load1, param[0], index_str);

	return true;
}

// Ordered and unordered float predicates share the compare-and-update-exec path.
KYTY_RECOMPILER_FUNC(Recompile_VCmpx_XXX_F32_SmaskVsrc0Vsrc1)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0;
	String8 load1;

	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_load_float(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}
	if (!operand_load_float(spirv, inst.src[1], "t1_<index>", index_str, &load1))
	{
		return false;
	}

	// TODO() check VSKIP
	append_cmpx_result(dst_source, load0, load1, param[0], index_str);

	return true;
}

/* v_cmpx_f_f32: comparison is always false, so the execution mask is cleared. */
KYTY_RECOMPILER_FUNC(Recompile_VCmpx_F_F32_SmaskVsrc0Vsrc1)
{
	static const char* text = R"(
          OpStore %exec_lo %uint_0
          OpStore %exec_hi %uint_0
          <execz>
)";
	String8 index_str = String8::FromPrintf("%u", index);
	*dst_source += String8(text).ReplaceStr("<execz>", EXECZ).ReplaceStr("<index>", index_str);
	return true;
}

/* v_cmpx_tru_f32: comparison is always true, so the execution mask is kept. */
KYTY_RECOMPILER_FUNC(Recompile_VCmpx_Tru_F32_SmaskVsrc0Vsrc1)
{
	static const char* text = R"(
          <execz>
)";
	String8 index_str = String8::FromPrintf("%u", index);
	*dst_source += String8(text).ReplaceStr("<execz>", EXECZ).ReplaceStr("<index>", index_str);
	return true;
}

/* v_cmpx_o_f32: ordered — true when neither operand is NaN. */
KYTY_RECOMPILER_FUNC(Recompile_VCmpx_O_F32_SmaskVsrc0Vsrc1)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0;
	String8 load1;

	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_load_float(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}
	if (!operand_load_float(spirv, inst.src[1], "t1_<index>", index_str, &load1))
	{
		return false;
	}

	static const char* text = R"(
          <load0>
          <load1>
          %onan0_<index> = OpIsNan %bool %t0_<index>
          %onan1_<index> = OpIsNan %bool %t1_<index>
          %ounord_<index> = OpLogicalOr %bool %onan0_<index> %onan1_<index>
          %oord_<index> = OpLogicalNot %bool %ounord_<index>
          %osel_<index> = OpSelect %uint %oord_<index> %uint_1 %uint_0
          %oexec_<index> = OpLoad %uint %exec_lo
          %omasked_<index> = OpBitwiseAnd %uint %osel_<index> %oexec_<index>
          OpStore %exec_lo %omasked_<index>
          OpStore %exec_hi %uint_0
          <execz>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<execz>", EXECZ)
	                   .ReplaceStr("<index>", index_str);
	return true;
}

/* v_cmpx_u_f32: unordered — true when either operand is NaN. */
KYTY_RECOMPILER_FUNC(Recompile_VCmpx_U_F32_SmaskVsrc0Vsrc1)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0;
	String8 load1;

	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_load_float(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}
	if (!operand_load_float(spirv, inst.src[1], "t1_<index>", index_str, &load1))
	{
		return false;
	}

	static const char* text = R"(
          <load0>
          <load1>
          %unan0_<index> = OpIsNan %bool %t0_<index>
          %unan1_<index> = OpIsNan %bool %t1_<index>
          %uunord_<index> = OpLogicalOr %bool %unan0_<index> %unan1_<index>
          %usel_<index> = OpSelect %uint %uunord_<index> %uint_1 %uint_0
          %uexec_<index> = OpLoad %uint %exec_lo
          %umasked_<index> = OpBitwiseAnd %uint %usel_<index> %uexec_<index>
          OpStore %exec_lo %umasked_<index>
          OpStore %exec_hi %uint_0
          <execz>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<execz>", EXECZ)
	                   .ReplaceStr("<index>", index_str);
	return true;
}

KYTY_RECOMPILER_FUNC(Recompile_VCndmaskB32_VdstVsrc0Vsrc1Smask2)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0;
	String8 load1;

	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }
	// Float output modifiers apply when the selected values are floats; they are not translated.
	if (inst.dst.clamp || !FloatOutputModifier(spirv, inst).IsEmpty())
	{
		return false;
	}

	auto dst_value = operand_variable_to_str(inst.dst);

	const bool single_vcc_hi = inst.src[2].type == ShaderOperandType::VccHi && inst.src[2].size == 1;
	if (!operand_is_variable(inst.src[2]) || (!single_vcc_hi && inst.src[2].size != 2)) { return false; }

	auto src_bool_value0 = single_vcc_hi ? operand_variable_to_str(inst.src[2]) : operand_variable_to_str(inst.src[2], 0);
	if (src_bool_value0.type != SpirvType::Uint) { return false; }

	if (!operand_load_float(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}
	if (!operand_load_float(spirv, inst.src[1], "t1_<index>", index_str, &load1))
	{
		return false;
	}

	// TODO() check VSKIP

	static const char* text = R"(
    <load0>
    <load1>
    %t22_<index> = OpLoad %uint %<src0>
    %tb_<index> = OpBitwiseAnd %uint %t22_<index> %uint_1
    %t2_<index> = OpINotEqual %bool %tb_<index> %uint_0
    %t3_<index> = OpSelect %float %t2_<index> %t1_<index> %t0_<index>
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_hi_u_<index> = OpLoad %uint %exec_hi ; unused
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %tdst_<index> = OpLoad %float %<dst>
        %tval_<index> = OpSelect %float %exec_lo_b_<index> %t3_<index> %tdst_<index>
               OpStore %<dst> %tval_<index>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<dst>", dst_value.value)
	                   .ReplaceStr("<src0>", src_bool_value0.value)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<index>", index_str);

	return true;
}

KYTY_RECOMPILER_FUNC(Recompile_VCvtPkrtzF16F32_SVdstSVsrc0SVsrc1)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0;
	String8 load1;

	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }
	// CLAMP and an active OMOD on this result are not translated.
	if (inst.dst.clamp || Fp64Fp16OutputModifierActive(spirv, inst))
	{
		return false;
	}

	auto dst_value = operand_variable_to_str(inst.dst);

	if (!operand_load_float(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}
	if (!operand_load_float(spirv, inst.src[1], "t1_<index>", index_str, &load1))
	{
		return false;
	}

	// TODO() check VSKIP
	// TODO() check DX10_CLAMP

	static const char* text = R"(
    <load0>
    <load1>
    ; Convert each source float to binary16 bits with round-toward-zero.
	    ; The shader ISA writes the packed value, not a float rounded by GLSL.
	    %tpk0_bits_<index> = OpBitcast %uint %t0_<index>
	    %tpk0_shr_sign_<index> = OpShiftRightLogical %uint %tpk0_bits_<index> %uint_16
	    %tpk0_sign_<index> = OpBitwiseAnd %uint %tpk0_shr_sign_<index> %uint_0x00008000
    %tpk0_exp_shift_<index> = OpShiftRightLogical %uint %tpk0_bits_<index> %uint_23
	    %tpk0_exp_<index> = OpBitwiseAnd %uint %tpk0_exp_shift_<index> %uint_255
    %tpk0_mant_<index> = OpBitwiseAnd %uint %tpk0_bits_<index> %uint_0x007fffff
    %tpk0_half_exp_<index> = OpISub %uint %tpk0_exp_<index> %uint_112
    %tpk0_normal_exp_<index> = OpShiftLeftLogical %uint %tpk0_half_exp_<index> %uint_10
    %tpk0_normal_mant_<index> = OpShiftRightLogical %uint %tpk0_mant_<index> %uint_13
    %tpk0_normal_payload_<index> = OpBitwiseOr %uint %tpk0_normal_exp_<index> %tpk0_normal_mant_<index>
    %tpk0_normal_<index> = OpBitwiseOr %uint %tpk0_sign_<index> %tpk0_normal_payload_<index>
    %tpk0_mant_hidden_<index> = OpBitwiseOr %uint %tpk0_mant_<index> %uint_0x00800000
    %tpk0_sub_raw_shift_<index> = OpISub %uint %uint_126 %tpk0_exp_<index>
    %tpk0_exp_lt_103_<index> = OpULessThan %bool %tpk0_exp_<index> %uint_103
    %tpk0_exp_gt_112_<index> = OpUGreaterThan %bool %tpk0_exp_<index> %uint_112
    %tpk0_sub_shift_low_<index> = OpSelect %uint %tpk0_exp_lt_103_<index> %uint_31 %tpk0_sub_raw_shift_<index>
    %tpk0_sub_shift_<index> = OpSelect %uint %tpk0_exp_gt_112_<index> %uint_14 %tpk0_sub_shift_low_<index>
    %tpk0_sub_mant_<index> = OpShiftRightLogical %uint %tpk0_mant_hidden_<index> %tpk0_sub_shift_<index>
    %tpk0_subnormal_<index> = OpBitwiseOr %uint %tpk0_sign_<index> %tpk0_sub_mant_<index>
	    %tpk0_mant_shift_<index> = OpShiftRightLogical %uint %tpk0_mant_<index> %uint_13
	    %tpk0_nan_payload_<index> = OpBitwiseOr %uint %tpk0_mant_shift_<index> %uint_0x00000200
    %tpk0_nan_exp_<index> = OpBitwiseOr %uint %uint_0x00007c00 %tpk0_nan_payload_<index>
    %tpk0_nan_<index> = OpBitwiseOr %uint %tpk0_sign_<index> %tpk0_nan_exp_<index>
    %tpk0_inf_<index> = OpBitwiseOr %uint %tpk0_sign_<index> %uint_0x00007c00
    %tpk0_max_finite_<index> = OpBitwiseOr %uint %tpk0_sign_<index> %uint_0x00007bff
    %tpk0_mant_zero_<index> = OpIEqual %bool %tpk0_mant_<index> %uint_0
    %tpk0_special_<index> = OpSelect %uint %tpk0_mant_zero_<index> %tpk0_inf_<index> %tpk0_nan_<index>
    %tpk0_exp_le_112_<index> = OpULessThanEqual %bool %tpk0_exp_<index> %uint_112
    %tpk0_exp_ge_143_<index> = OpUGreaterThanEqual %bool %tpk0_exp_<index> %uint_143
    %tpk0_exp_eq_255_<index> = OpIEqual %bool %tpk0_exp_<index> %uint_255
    %tpk0_finite0_<index> = OpSelect %uint %tpk0_exp_le_112_<index> %tpk0_subnormal_<index> %tpk0_normal_<index>
    %tpk0_finite1_<index> = OpSelect %uint %tpk0_exp_lt_103_<index> %tpk0_sign_<index> %tpk0_finite0_<index>
    %tpk0_finite2_<index> = OpSelect %uint %tpk0_exp_ge_143_<index> %tpk0_max_finite_<index> %tpk0_finite1_<index>
	    %tpk0_exp_select_<index> = OpSelect %uint %tpk0_exp_eq_255_<index> %tpk0_special_<index> %tpk0_finite2_<index>
	    %tpk0_result_<index> = OpBitwiseAnd %uint %tpk0_exp_select_<index> %uint_0x0000ffff

	    %tpk1_bits_<index> = OpBitcast %uint %t1_<index>
	    %tpk1_shr_sign_<index> = OpShiftRightLogical %uint %tpk1_bits_<index> %uint_16
	    %tpk1_sign_<index> = OpBitwiseAnd %uint %tpk1_shr_sign_<index> %uint_0x00008000
    %tpk1_exp_shift_<index> = OpShiftRightLogical %uint %tpk1_bits_<index> %uint_23
	    %tpk1_exp_<index> = OpBitwiseAnd %uint %tpk1_exp_shift_<index> %uint_255
    %tpk1_mant_<index> = OpBitwiseAnd %uint %tpk1_bits_<index> %uint_0x007fffff
    %tpk1_half_exp_<index> = OpISub %uint %tpk1_exp_<index> %uint_112
    %tpk1_normal_exp_<index> = OpShiftLeftLogical %uint %tpk1_half_exp_<index> %uint_10
    %tpk1_normal_mant_<index> = OpShiftRightLogical %uint %tpk1_mant_<index> %uint_13
    %tpk1_normal_payload_<index> = OpBitwiseOr %uint %tpk1_normal_exp_<index> %tpk1_normal_mant_<index>
    %tpk1_normal_<index> = OpBitwiseOr %uint %tpk1_sign_<index> %tpk1_normal_payload_<index>
    %tpk1_mant_hidden_<index> = OpBitwiseOr %uint %tpk1_mant_<index> %uint_0x00800000
    %tpk1_sub_raw_shift_<index> = OpISub %uint %uint_126 %tpk1_exp_<index>
    %tpk1_exp_lt_103_<index> = OpULessThan %bool %tpk1_exp_<index> %uint_103
    %tpk1_exp_gt_112_<index> = OpUGreaterThan %bool %tpk1_exp_<index> %uint_112
    %tpk1_sub_shift_low_<index> = OpSelect %uint %tpk1_exp_lt_103_<index> %uint_31 %tpk1_sub_raw_shift_<index>
    %tpk1_sub_shift_<index> = OpSelect %uint %tpk1_exp_gt_112_<index> %uint_14 %tpk1_sub_shift_low_<index>
    %tpk1_sub_mant_<index> = OpShiftRightLogical %uint %tpk1_mant_hidden_<index> %tpk1_sub_shift_<index>
    %tpk1_subnormal_<index> = OpBitwiseOr %uint %tpk1_sign_<index> %tpk1_sub_mant_<index>
	    %tpk1_mant_shift_<index> = OpShiftRightLogical %uint %tpk1_mant_<index> %uint_13
	    %tpk1_nan_payload_<index> = OpBitwiseOr %uint %tpk1_mant_shift_<index> %uint_0x00000200
    %tpk1_nan_exp_<index> = OpBitwiseOr %uint %uint_0x00007c00 %tpk1_nan_payload_<index>
    %tpk1_nan_<index> = OpBitwiseOr %uint %tpk1_sign_<index> %tpk1_nan_exp_<index>
    %tpk1_inf_<index> = OpBitwiseOr %uint %tpk1_sign_<index> %uint_0x00007c00
    %tpk1_max_finite_<index> = OpBitwiseOr %uint %tpk1_sign_<index> %uint_0x00007bff
    %tpk1_mant_zero_<index> = OpIEqual %bool %tpk1_mant_<index> %uint_0
    %tpk1_special_<index> = OpSelect %uint %tpk1_mant_zero_<index> %tpk1_inf_<index> %tpk1_nan_<index>
    %tpk1_exp_le_112_<index> = OpULessThanEqual %bool %tpk1_exp_<index> %uint_112
    %tpk1_exp_ge_143_<index> = OpUGreaterThanEqual %bool %tpk1_exp_<index> %uint_143
    %tpk1_exp_eq_255_<index> = OpIEqual %bool %tpk1_exp_<index> %uint_255
    %tpk1_finite0_<index> = OpSelect %uint %tpk1_exp_le_112_<index> %tpk1_subnormal_<index> %tpk1_normal_<index>
    %tpk1_finite1_<index> = OpSelect %uint %tpk1_exp_lt_103_<index> %tpk1_sign_<index> %tpk1_finite0_<index>
    %tpk1_finite2_<index> = OpSelect %uint %tpk1_exp_ge_143_<index> %tpk1_max_finite_<index> %tpk1_finite1_<index>
	    %tpk1_exp_select_<index> = OpSelect %uint %tpk1_exp_eq_255_<index> %tpk1_special_<index> %tpk1_finite2_<index>
	    %tpk1_result_<index> = OpBitwiseAnd %uint %tpk1_exp_select_<index> %uint_0x0000ffff

	    %tpk1_shifted_<index> = OpShiftLeftLogical %uint %tpk1_result_<index> %uint_16
	    %tpk_result_<index> = OpBitwiseOr %uint %tpk0_result_<index> %tpk1_shifted_<index>
    %t4_<index> = OpBitcast %float %tpk_result_<index>
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_hi_u_<index> = OpLoad %uint %exec_hi ; unused
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %tdst_<index> = OpLoad %float %<dst>
        %tval_<index> = OpSelect %float %exec_lo_b_<index> %t4_<index> %tdst_<index>
               OpStore %<dst> %tval_<index>
        %tdst_packed_<index> = OpLoad %uint %<dst_packed>
        %tpacked_val_<index> = OpSelect %uint %exec_lo_b_<index> %tpk_result_<index> %tdst_packed_<index>
               OpStore %<dst_packed> %tpacked_val_<index>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<dst>", dst_value.value)
	                   .ReplaceStr("<dst_packed>", packed_half_shadow_to_str(inst.dst))
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<index>", index_str)
	                   .ReplaceStr("uint_103", spirv->GetConstantUint(103))
	                   .ReplaceStr("uint_112", spirv->GetConstantUint(112))
	                   .ReplaceStr("uint_126", spirv->GetConstantUint(126))
	                   .ReplaceStr("uint_143", spirv->GetConstantUint(143))
	                   .ReplaceStr("uint_255", spirv->GetConstantUint(255));

	return true;
}

// Shared binary16 arithmetic, explicit narrowing and raw VGPR writeback.
KYTY_RECOMPILER_FUNC(Recompile_VF16_XXX_VdstVsrc0Vsrc1)
{
	return F16Arithmetic::Emit(index, code, dst_source, spirv, param, F16Arithmetic::Operation::Binary);
}

/* Generalized packed-f16 compare: unpack both operands, compare as f32
 * (param[0]), and write the lane mask to the VCC pair. */
KYTY_RECOMPILER_FUNC(Recompile_VCmpF16_XXX_SmaskVsrc0Vsrc1)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0;
	String8 load1;

	String8 index_str = String8::FromPrintf("%u", index);

	const bool single_vcc_hi = inst.dst.type == ShaderOperandType::VccHi && inst.dst.size == 1;
	if (!operand_is_variable(inst.dst) || (!single_vcc_hi && inst.dst.size != 2)) { return false; }

	auto dst_value0 = single_vcc_hi ? operand_variable_to_str(inst.dst) : operand_variable_to_str(inst.dst, 0);
	auto dst_value1 = single_vcc_hi ? SpirvValue {} : operand_variable_to_str(inst.dst, 1);
	if (dst_value0.type != SpirvType::Uint || (!single_vcc_hi && dst_value1.type != SpirvType::Uint)) { return false; }

	if (!operand_load_uint(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}
	if (!operand_load_uint(spirv, inst.src[1], "t1_<index>", index_str, &load1))
	{
		return false;
	}

	static const char* text = R"(
          <load0>
          <load1>
          %hc0v_<index> = OpExtInst %v2float %GLSL_std_450 UnpackHalf2x16 %t0_<index>
          %hc1v_<index> = OpExtInst %v2float %GLSL_std_450 UnpackHalf2x16 %t1_<index>
          %hc0_<index> = OpCompositeExtract %float %hc0v_<index> 0
          %hc1_<index> = OpCompositeExtract %float %hc1v_<index> 0
          %t2_<index> = <param> %bool %hc0_<index> %hc1_<index>
          %t3_<index> = OpSelect %uint %t2_<index> %uint_1 %uint_0
          OpStore %<dst0> %t3_<index>
          <clear_high>
)";
	const auto clear_high = single_vcc_hi || spirv->NativeWave32() ? String8 {} : String8("OpStore %<dst1> %uint_0").ReplaceStr("<dst1>", dst_value1.value);
	*dst_source += String8(text)
	                   .ReplaceStr("<dst0>", dst_value0.value)
	                   .ReplaceStr("<clear_high>", clear_high)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<param>", param[0])
	                   .ReplaceStr("<index>", index_str);
	return true;
}

// The tail that stores lane bit %t3_<index>. A v_cmpx writes EXEC only; the others write VCC, VCC_HI or an SGPR pair
// with the high word cleared; a wave32 compare writes the low word only and the adjacent scalar word keeps its value.
static bool CompareMaskStore(const ShaderInstruction& inst, bool wave32, String8* store)
{
	if (ShaderInstructionTypeStartsWith(inst.type, "VCmpx"))
	{
		*store = String8(CMPX_EXEC_STORE).ReplaceStr("<execz>", EXECZ);
		return true;
	}
	const bool single_vcc_hi = inst.dst.type == ShaderOperandType::VccHi && inst.dst.size == 1;
	if (!operand_is_variable(inst.dst) || (!single_vcc_hi && inst.dst.size != 2)) { return false; }

	auto dst_value0 = single_vcc_hi ? operand_variable_to_str(inst.dst) : operand_variable_to_str(inst.dst, 0);
	auto dst_value1 = single_vcc_hi ? SpirvValue {} : operand_variable_to_str(inst.dst, 1);
	if (dst_value0.type != SpirvType::Uint || (!single_vcc_hi && dst_value1.type != SpirvType::Uint)) { return false; }
	const auto clear_high = single_vcc_hi || wave32 ? String8 {} : String8("OpStore %<dst1> %uint_0").ReplaceStr("<dst1>", dst_value1.value);
	*store = String8("OpStore %<dst0> %t3_<index>\n").ReplaceStr("<dst0>", dst_value0.value) + clear_high;
	return true;
}

/* Generalized f64 compare: operands are register pairs. Recombine each pair
 * into a double, compare (param[0]) and write the VCC lane mask. */
KYTY_RECOMPILER_FUNC(Recompile_VCmpF64_XXX_SmaskVsrc0Vsrc1)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0lo;
	String8 load0hi;
	String8 load1lo;
	String8 load1hi;

	String8 index_str = String8::FromPrintf("%u", index);

	String8 store;
	if (!CompareMaskStore(inst, spirv->NativeWave32(), &store)) { return false; }

	if (!operand_load_f64_word(spirv, inst.src[0], "t0_lo_<index>", index_str, &load0lo, 0))
	{
		return false;
	}
	if (!operand_load_f64_word(spirv, inst.src[0], "t0_hi_<index>", index_str, &load0hi, 1))
	{
		return false;
	}
	if (!operand_load_f64_word(spirv, inst.src[1], "t1_lo_<index>", index_str, &load1lo, 0))
	{
		return false;
	}
	if (!operand_load_f64_word(spirv, inst.src[1], "t1_hi_<index>", index_str, &load1hi, 1))
	{
		return false;
	}

	static const char* text = R"(
          <load0lo>
          <load0hi>
          <load1lo>
          <load1hi>
          %d0v_<index> = OpCompositeConstruct %v2uint %t0_lo_<index> %t0_hi_<index>
          %d0u_<index> = OpBitcast %ulong %d0v_<index>
          %d0_<index> = OpBitcast %double %d0u_<index>
          %d1v_<index> = OpCompositeConstruct %v2uint %t1_lo_<index> %t1_hi_<index>
          %d1u_<index> = OpBitcast %ulong %d1v_<index>
          %d1_<index> = OpBitcast %double %d1u_<index>
          %t2_<index> = <param> %bool %d0_<index> %d1_<index>
          %t3_<index> = OpSelect %uint %t2_<index> %uint_1 %uint_0
          <store>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<store>", store)
	                   .ReplaceStr("<load0lo>", load0lo)
	                   .ReplaceStr("<load0hi>", load0hi)
	                   .ReplaceStr("<load1lo>", load1lo)
	                   .ReplaceStr("<load1hi>", load1hi)
	                   .ReplaceStr("<param>", param[0])
	                   .ReplaceStr("<index>", index_str);
	return true;
}

/* v_cvt_f32_f64: recombine the source register pair into a double, convert to
 * float, store to the single f32 destination. */
KYTY_RECOMPILER_FUNC(Recompile_VCvtF32F64_SVdstSVsrc0)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0lo;
	String8 load0hi;

	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }

	auto dst_value = operand_variable_to_str(inst.dst);

	if (dst_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value.type != SpirvType::Float condition ignored (continuing)\n"); }

	if (!operand_load_f64_word(spirv, inst.src[0], "t0_lo_<index>", index_str, &load0lo, 0))
	{
		return false;
	}
	if (!operand_load_f64_word(spirv, inst.src[0], "t0_hi_<index>", index_str, &load0hi, 1))
	{
		return false;
	}

	static const char* text = R"(
    <load0lo>
    <load0hi>
        %d0v_<index> = OpCompositeConstruct %v2uint %t0_lo_<index> %t0_hi_<index>
        %d0u_<index> = OpBitcast %ulong %d0v_<index>
        %d0_<index> = OpBitcast %double %d0u_<index>
        %t_<index> = OpFConvert %float %d0_<index>
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %exec_keep_<index> = OpLoad %float %<dst>
               OpStore %<dst> %t_<index>
              <multiply>
              <clamp>
        %exec_new_<index> = OpLoad %float %<dst>
        %exec_val_<index> = OpSelect %float %exec_lo_b_<index> %exec_new_<index> %exec_keep_<index>
               OpStore %<dst> %exec_val_<index>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<multiply>", FloatOutputModifier(spirv, inst))
	                   .ReplaceStr("<clamp>", FloatClampModifier(spirv, inst.dst.clamp))
	                   .ReplaceStr("<load0lo>", load0lo)
	                   .ReplaceStr("<load0hi>", load0hi)
	                   .ReplaceStr("<dst>", dst_value.value)
	                   .ReplaceStr("<index>", index_str);
	return true;
}

/* v_cvt_f64_f32: convert the f32 source to double and store across the
 * destination register pair. */
KYTY_RECOMPILER_FUNC(Recompile_VCvtF64F32_SVdst2SVsrc0)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0;

	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }
	// CLAMP and an active OMOD on this result are not translated.
	if (inst.dst.clamp || Fp64Fp16OutputModifierActive(spirv, inst))
	{
		return false;
	}
	if (inst.dst.size != 2) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: inst.dst.size != 2 condition ignored (continuing)\n"); }

	auto dst_lo = operand_variable_to_str(inst.dst, 0);
	auto dst_hi = operand_variable_to_str(inst.dst, 1);

	if (dst_lo.type != SpirvType::Float || dst_hi.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_lo.type != SpirvType::Float || dst_hi.type != SpirvType::Float condition ignored (continuing)\n"); }

	if (!operand_load_float(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}

	static const char* text = R"(
    <load0>
        %d0_<index> = OpFConvert %double %t0_<index>
        %du_<index> = OpBitcast %ulong %d0_<index>
        %dv_<index> = OpBitcast %v2uint %du_<index>
        %lo_<index> = OpCompositeExtract %uint %dv_<index> 0
        %hi_<index> = OpCompositeExtract %uint %dv_<index> 1
        %lo_f_<index> = OpBitcast %float %lo_<index>
        %hi_f_<index> = OpBitcast %float %hi_<index>
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %tdst_lo_<index> = OpLoad %float %<dst_lo>
        %tdst_hi_<index> = OpLoad %float %<dst_hi>
        %tval_lo_<index> = OpSelect %float %exec_lo_b_<index> %lo_f_<index> %tdst_lo_<index>
        %tval_hi_<index> = OpSelect %float %exec_lo_b_<index> %hi_f_<index> %tdst_hi_<index>
               OpStore %<dst_lo> %tval_lo_<index>
               OpStore %<dst_hi> %tval_hi_<index>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<dst_lo>", dst_lo.value)
	                   .ReplaceStr("<dst_hi>", dst_hi.value)
	                   .ReplaceStr("<index>", index_str);
	return true;
}

/* v_cvt_i32_f64: double source pair to signed int. */
KYTY_RECOMPILER_FUNC(Recompile_VCvtI32F64_SVdstSVsrc0)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0lo;
	String8 load0hi;

	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }
	// CLAMP only enables INEXACT exceptions here, and OMOD does not apply to an integer result.

	auto dst_value = operand_variable_to_str(inst.dst);

	if (dst_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value.type != SpirvType::Float condition ignored (continuing)\n"); }

	if (!operand_load_f64_word(spirv, inst.src[0], "t0_lo_<index>", index_str, &load0lo, 0))
	{
		return false;
	}
	if (!operand_load_f64_word(spirv, inst.src[0], "t0_hi_<index>", index_str, &load0hi, 1))
	{
		return false;
	}

	static const char* text = R"(
    <load0lo>
    <load0hi>
        %d0v_<index> = OpCompositeConstruct %v2uint %t0_lo_<index> %t0_hi_<index>
        %d0u_<index> = OpBitcast %ulong %d0v_<index>
        %d0_<index> = OpBitcast %double %d0u_<index>
        ; Out-of-range values saturate and NaN converts to 0 (ISA 12.8); only in-range values reach the conversion.
        %imin_<index> = OpBitcast %int %uint_0x80000000
        %imax_<index> = OpBitcast %int %uint_0x7fffffff
        %dmin_<index> = OpConvertSToF %double %imin_<index>
        %dmax_<index> = OpConvertSToF %double %imax_<index>
        %dzero_<index> = OpConvertSToF %double %int_0
        %dnan_<index> = OpIsNan %bool %d0_<index>
        %dlow_<index> = OpFOrdLessThan %bool %d0_<index> %dmin_<index>
        %dhigh_<index> = OpFOrdGreaterThan %bool %d0_<index> %dmax_<index>
        %dout_<index> = OpLogicalOr %bool %dlow_<index> %dhigh_<index>
        %dbad_<index> = OpLogicalOr %bool %dout_<index> %dnan_<index>
        %dsafe_<index> = OpSelect %double %dbad_<index> %dzero_<index> %d0_<index>
        %iconv_<index> = OpConvertFToS %int %dsafe_<index>
        %ilow_<index> = OpSelect %int %dlow_<index> %imin_<index> %iconv_<index>
        %i_<index> = OpSelect %int %dhigh_<index> %imax_<index> %ilow_<index>
        %t_<index> = OpBitcast %float %i_<index>
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %tdst_<index> = OpLoad %float %<dst>
        %tval_<index> = OpSelect %float %exec_lo_b_<index> %t_<index> %tdst_<index>
               OpStore %<dst> %tval_<index>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<load0lo>", load0lo)
	                   .ReplaceStr("<load0hi>", load0hi)
	                   .ReplaceStr("<dst>", dst_value.value)
	                   .ReplaceStr("<index>", index_str);
	return true;
}

/* v_cvt_f64_i32: signed int source to double destination pair. */
KYTY_RECOMPILER_FUNC(Recompile_VCvtF64I32_SVdst2SVsrc0)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0;

	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }
	// CLAMP and an active OMOD on this result are not translated.
	if (inst.dst.clamp || Fp64Fp16OutputModifierActive(spirv, inst))
	{
		return false;
	}
	if (inst.dst.size != 2) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: inst.dst.size != 2 condition ignored (continuing)\n"); }

	auto dst_lo = operand_variable_to_str(inst.dst, 0);
	auto dst_hi = operand_variable_to_str(inst.dst, 1);

	if (dst_lo.type != SpirvType::Float || dst_hi.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_lo.type != SpirvType::Float || dst_hi.type != SpirvType::Float condition ignored (continuing)\n"); }

	if (!operand_load_int(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}

	static const char* text = R"(
    <load0>
        %d0_<index> = OpConvertSToF %double %t0_<index>
        %du_<index> = OpBitcast %ulong %d0_<index>
        %dv_<index> = OpBitcast %v2uint %du_<index>
        %lo_<index> = OpCompositeExtract %uint %dv_<index> 0
        %hi_<index> = OpCompositeExtract %uint %dv_<index> 1
        %lo_f_<index> = OpBitcast %float %lo_<index>
        %hi_f_<index> = OpBitcast %float %hi_<index>
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %tdst_lo_<index> = OpLoad %float %<dst_lo>
        %tdst_hi_<index> = OpLoad %float %<dst_hi>
        %tval_lo_<index> = OpSelect %float %exec_lo_b_<index> %lo_f_<index> %tdst_lo_<index>
        %tval_hi_<index> = OpSelect %float %exec_lo_b_<index> %hi_f_<index> %tdst_hi_<index>
               OpStore %<dst_lo> %tval_lo_<index>
               OpStore %<dst_hi> %tval_hi_<index>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<dst_lo>", dst_lo.value)
	                   .ReplaceStr("<dst_hi>", dst_hi.value)
	                   .ReplaceStr("<index>", index_str);
	return true;
}

// Both directions share operand/modifier handling; narrowing uses the explicit
// half rounding mode, widening accepts every binary16 denormal exactly.
KYTY_RECOMPILER_FUNC(Recompile_VCvtF16F32_SVdstSVsrc0)
{
	const auto operation = code.GetInstructions().At(index).type == ShaderInstructionType::VCvtF32F16 ?
	                           F16Arithmetic::Operation::ToFloat : F16Arithmetic::Operation::FromFloat;
	return F16Arithmetic::Emit(index, code, dst_source, spirv, param, operation);
}

/* Generalized f16 unary math (trunc/ceil/floor/rndne/rcp/sqrt): unpack to
 * f32, apply param[0], repack and store with EXEC predication. */
KYTY_RECOMPILER_FUNC(Recompile_VF16_Unary_SVdstSVsrc0)
{
	return F16Arithmetic::Emit(index, code, dst_source, spirv, param, F16Arithmetic::Operation::Unary);
}

/* v_cvt_f16_i16: sign-extend the i16 source (low 16 bits), convert to f32 and
 * pack as f16 into the destination. */
KYTY_RECOMPILER_FUNC(Recompile_VCvtF16I16_SVdstSVsrc0)
{
	return F16Arithmetic::Emit(index, code, dst_source, spirv, param, F16Arithmetic::Operation::FromSigned);
}

/* v_cvt_f16_u16: zero-extend the u16 source, convert to f32, pack as f16. */
KYTY_RECOMPILER_FUNC(Recompile_VCvtF16U16_SVdstSVsrc0)
{
	return F16Arithmetic::Emit(index, code, dst_source, spirv, param, F16Arithmetic::Operation::FromUnsigned);
}

/* v_cvt_i16_f16: unpack the f16 source and store the signed 16-bit truncation
 * in the low bits of the destination. */
KYTY_RECOMPILER_FUNC(Recompile_VCvtI16F16_SVdstSVsrc0)
{
	return F16Arithmetic::Emit(index, code, dst_source, spirv, param, F16Arithmetic::Operation::ToSigned);
}

/* v_cvt_u16_f16: unpack the f16 source and store the unsigned 16-bit
 * truncation in the low bits of the destination. */
KYTY_RECOMPILER_FUNC(Recompile_VCvtU16F16_SVdstSVsrc0)
{
	return F16Arithmetic::Emit(index, code, dst_source, spirv, param, F16Arithmetic::Operation::ToUnsigned);
}

static bool IntegerPackOperandIsPlain(const ShaderOperand& operand)
{
	return operand.size <= 1 && !operand.absolute && !operand.negate && !operand.clamp && operand.multiplier == 1.0f &&
	       operand.swizzle == 6u && !operand.dpp && operand.dpp_ctrl == 0u && operand.dpp_row_mask == 0u &&
	       operand.dpp_bank_mask == 0u && !operand.dpp_fetch_inactive && !operand.dpp_bound_ctrl;
}

/* v_cvt_pk_u16_u32 / v_cvt_pk_i16_i32: convert both 32-bit sources to 16 bits
 * and pack them into the destination (src0 low, src1 high). The conversion
 * saturates to the 16-bit range instead of truncating. */
static bool EmitIntegerPack16(uint32_t index, const ShaderCode& code, String8* dst_source, Spirv* spirv, bool sign)
{
	const auto& inst = code.GetInstructions().At(index);

	if (inst.dst.type != ShaderOperandType::Vgpr || inst.dst.size != 1 || inst.src_num != 2 ||
	    inst.dst2.type != ShaderOperandType::Unknown || !IntegerPackOperandIsPlain(inst.dst) ||
	    !IntegerPackOperandIsPlain(inst.src[0]) || !IntegerPackOperandIsPlain(inst.src[1]) || inst.vop3_op_sel != 0u ||
	    inst.vop3_omod != 0u || inst.vop3p_op_sel_hi != 0xffu || inst.vop_sdwa || inst.vop_sdwa_ctrl != 0u)
	{
		return false;
	}

	const auto dst_value = operand_variable_to_str(inst.dst);
	const auto low_min   = spirv->GetConstantUint(0xffff8000u);
	const auto low_max   = spirv->GetConstantUint(sign ? 0x7fffu : 0xffffu);
	if (dst_value.type != SpirvType::Float || low_max == "unknown_uint_constant" ||
	    (sign && low_min == "unknown_uint_constant"))
	{
		return false;
	}

	String8 index_str = String8::FromPrintf("%u", index);
	String8 load0;
	String8 load1;
	if (!operand_load_uint(spirv, inst.src[0], "t0_<index>", index_str, &load0) ||
	    !operand_load_uint(spirv, inst.src[1], "t1_<index>", index_str, &load1))
	{
		return false;
	}

	static const char* load_text = R"(
    <load0>
    <load1>
)";
	static const char* unsigned_text = R"(
        %lo_<index> = OpExtInst %uint %GLSL_std_450 UMin %t0_<index> %<low_max>
        %hi_<index> = OpExtInst %uint %GLSL_std_450 UMin %t1_<index> %<low_max>
)";
	static const char* signed_text = R"(
        %lo_<index> = OpExtInst %uint %GLSL_std_450 SClamp %t0_<index> %<low_min> %<low_max>
        %hi_<index> = OpExtInst %uint %GLSL_std_450 SClamp %t1_<index> %<low_min> %<low_max>
)";
	static const char* pack_text = R"(
        %t_<index> = OpBitFieldInsert %uint %lo_<index> %hi_<index> %uint_16 %uint_16
        %packed_float_<index> = OpBitcast %float %t_<index>
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %tdst_<index> = OpLoad %float %<dst>
        %tval_<index> = OpSelect %float %exec_lo_b_<index> %packed_float_<index> %tdst_<index>
               OpStore %<dst> %tval_<index>
)";
	*dst_source += (String8(load_text) + String8(sign ? signed_text : unsigned_text) + String8(pack_text))
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<low_min>", low_min)
	                   .ReplaceStr("<low_max>", low_max)
	                   .ReplaceStr("<dst>", dst_value.value)
	                   .ReplaceStr("<index>", index_str);
	return true;
}

KYTY_RECOMPILER_FUNC(Recompile_VCvtPkU16U32_SVdstSVsrc0SVsrc1)
{
	return EmitIntegerPack16(index, code, dst_source, spirv, false);
}

KYTY_RECOMPILER_FUNC(Recompile_VCvtPkI16I32_SVdstSVsrc0SVsrc1)
{
	return EmitIntegerPack16(index, code, dst_source, spirv, true);
}

/* v_cvt_pknorm_u16_f32: pack two f32 sources as unsigned normalized u16. */
KYTY_RECOMPILER_FUNC(Recompile_VCvtPknormU16F32_SVdstSVsrc0SVsrc1)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0;
	String8 load1;

	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_is_variable(inst.dst) || inst.dst.clamp || inst.dst.multiplier != 1.0f || inst.vop3_op_sel != 0u ||
	    inst.vop3_omod != 0u)
	{
		return false;
	}

	auto dst_value = operand_variable_to_str(inst.dst);

	if (dst_value.type != SpirvType::Float)
	{
		return false;
	}

	if (!operand_load_float(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}
	if (!operand_load_float(spirv, inst.src[1], "t1_<index>", index_str, &load1))
	{
		return false;
	}

	static const char* text = R"(
    <load0>
    <load1>
        %packed_pair_<index> = OpCompositeConstruct %v2float %t0_<index> %t1_<index>
        %packed_bits_<index> = OpExtInst %uint %GLSL_std_450 PackUnorm2x16 %packed_pair_<index>
        %packed_value_<index> = OpBitcast %float %packed_bits_<index>
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %tdst_<index> = OpLoad %float %<dst>
        %tval_<index> = OpSelect %float %exec_lo_b_<index> %packed_value_<index> %tdst_<index>
               OpStore %<dst> %tval_<index>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<dst>", dst_value.value)
	                   .ReplaceStr("<index>", index_str);
	return true;
}

/* v_cvt_pknorm_i16_f32: pack two f32 sources as signed normalized i16. */
KYTY_RECOMPILER_FUNC(Recompile_VCvtPknormI16F32_SVdstSVsrc0SVsrc1)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0;
	String8 load1;

	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_is_variable(inst.dst) || inst.dst.clamp || inst.dst.multiplier != 1.0f || inst.vop3_op_sel != 0u ||
	    inst.vop3_omod != 0u)
	{
		return false;
	}

	auto dst_value = operand_variable_to_str(inst.dst);

	if (dst_value.type != SpirvType::Float)
	{
		return false;
	}

	if (!operand_load_float(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}
	if (!operand_load_float(spirv, inst.src[1], "t1_<index>", index_str, &load1))
	{
		return false;
	}

	static const char* text = R"(
    <load0>
    <load1>
        %packed_pair_<index> = OpCompositeConstruct %v2float %t0_<index> %t1_<index>
        %packed_bits_<index> = OpExtInst %uint %GLSL_std_450 PackSnorm2x16 %packed_pair_<index>
        %packed_value_<index> = OpBitcast %float %packed_bits_<index>
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %tdst_<index> = OpLoad %float %<dst>
        %tval_<index> = OpSelect %float %exec_lo_b_<index> %packed_value_<index> %tdst_<index>
               OpStore %<dst> %tval_<index>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<dst>", dst_value.value)
	                   .ReplaceStr("<index>", index_str);
	return true;
}

/* v_cvt_pk_u8_f32: convert S0 to an unsigned byte and insert it into byte S1[1:0] of S2.
 * The other three bytes of S2 are kept. NaN converts to zero and the value saturates to
 * [0, 255], so the OpConvertFToU input stays in the SPIR-V defined domain. */
KYTY_RECOMPILER_FUNC(Recompile_VCvtPkU8F32_VdstVsrc0Vsrc1Vsrc2)
{
	const auto& inst = code.GetInstructions().At(index);

	if (!operand_is_variable(inst.dst) || inst.dst.clamp || inst.dst.multiplier != 1.0f || inst.vop3_op_sel != 0u || inst.vop3_omod != 0u)
	{
		return false;
	}

	const auto dst_value = operand_variable_to_str(inst.dst);
	if (dst_value.type != SpirvType::Float)
	{
		return false;
	}

	String8 index_str = String8::FromPrintf("%u", index);
	String8 load0;
	String8 load1;
	String8 load2;
	if (!operand_load_float(spirv, inst.src[0], "t0_<index>", index_str, &load0) ||
	    !operand_load_uint(spirv, inst.src[1], "t1_<index>", index_str, &load1) ||
	    !operand_load_uint(spirv, inst.src[2], "t2_<index>", index_str, &load2))
	{
		return false;
	}

	const auto lane_mask = spirv->GetConstantUint(3u);
	const auto byte_mask = spirv->GetConstantUint(0xffu);
	const auto max_value = spirv->GetConstantFloat(255.0f);
	if (lane_mask.StartsWith("unknown_") || byte_mask.StartsWith("unknown_") || max_value.StartsWith("unknown_"))
	{
		return false;
	}

	static const char* text = R"(
    <load0>
    <load1>
    <load2>
        %pk_nan_<index> = OpIsNan %bool %t0_<index>
        %pk_safe_<index> = OpSelect %float %pk_nan_<index> %float_0_000000 %t0_<index>
        %pk_clamped_<index> = OpExtInst %float %GLSL_std_450 FClamp %pk_safe_<index> %float_0_000000 %<max_value>
        %pk_u8_<index> = OpConvertFToU %uint %pk_clamped_<index>
        %pk_lane_<index> = OpBitwiseAnd %uint %t1_<index> %<lane_mask>
        %pk_shift_<index> = OpShiftLeftLogical %uint %pk_lane_<index> %<lane_mask>
        %pk_byte_mask_<index> = OpShiftLeftLogical %uint %<byte_mask> %pk_shift_<index>
        %pk_keep_mask_<index> = OpNot %uint %pk_byte_mask_<index>
        %pk_keep_<index> = OpBitwiseAnd %uint %t2_<index> %pk_keep_mask_<index>
        %pk_byte_<index> = OpShiftLeftLogical %uint %pk_u8_<index> %pk_shift_<index>
        %pk_result_<index> = OpBitwiseOr %uint %pk_keep_<index> %pk_byte_<index>
        %pk_packed_<index> = OpBitcast %float %pk_result_<index>
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %tdst_<index> = OpLoad %float %<dst>
        %tval_<index> = OpSelect %float %exec_lo_b_<index> %pk_packed_<index> %tdst_<index>
               OpStore %<dst> %tval_<index>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<load2>", load2)
	                   .ReplaceStr("<max_value>", max_value)
	                   .ReplaceStr("<lane_mask>", lane_mask)
	                   .ReplaceStr("<byte_mask>", byte_mask)
	                   .ReplaceStr("<dst>", dst_value.value)
	                   .ReplaceStr("<index>", index_str);
	return true;
}

/* v_cvt_u32_f64: double source pair to unsigned int. */
KYTY_RECOMPILER_FUNC(Recompile_VCvtU32F64_SVdstSVsrc0)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0lo;
	String8 load0hi;

	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }
	// CLAMP only enables INEXACT exceptions here, and OMOD does not apply to an integer result.

	auto dst_value = operand_variable_to_str(inst.dst);

	if (dst_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value.type != SpirvType::Float condition ignored (continuing)\n"); }

	if (!operand_load_f64_word(spirv, inst.src[0], "t0_lo_<index>", index_str, &load0lo, 0))
	{
		return false;
	}
	if (!operand_load_f64_word(spirv, inst.src[0], "t0_hi_<index>", index_str, &load0hi, 1))
	{
		return false;
	}

	static const char* text = R"(
    <load0lo>
    <load0hi>
        %d0v_<index> = OpCompositeConstruct %v2uint %t0_lo_<index> %t0_hi_<index>
        %d0u_<index> = OpBitcast %ulong %d0v_<index>
        %d0_<index> = OpBitcast %double %d0u_<index>
        ; Out-of-range values saturate and NaN converts to 0 (ISA 12.8); only in-range values reach the conversion.
        %dmax_<index> = OpConvertUToF %double %uint_0xffffffff
        %dzero_<index> = OpConvertUToF %double %uint_0
        %dnan_<index> = OpIsNan %bool %d0_<index>
        %dlow_<index> = OpFOrdLessThan %bool %d0_<index> %dzero_<index>
        %dhigh_<index> = OpFOrdGreaterThan %bool %d0_<index> %dmax_<index>
        %dout_<index> = OpLogicalOr %bool %dlow_<index> %dhigh_<index>
        %dbad_<index> = OpLogicalOr %bool %dout_<index> %dnan_<index>
        %dsafe_<index> = OpSelect %double %dbad_<index> %dzero_<index> %d0_<index>
        %uconv_<index> = OpConvertFToU %uint %dsafe_<index>
        %i_<index> = OpSelect %uint %dhigh_<index> %uint_0xffffffff %uconv_<index>
        %t_<index> = OpBitcast %float %i_<index>
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %tdst_<index> = OpLoad %float %<dst>
        %tval_<index> = OpSelect %float %exec_lo_b_<index> %t_<index> %tdst_<index>
               OpStore %<dst> %tval_<index>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<load0lo>", load0lo)
	                   .ReplaceStr("<load0hi>", load0hi)
	                   .ReplaceStr("<dst>", dst_value.value)
	                   .ReplaceStr("<index>", index_str);
	return true;
}

/* v_cvt_f64_u32: unsigned int source to double destination pair. */
KYTY_RECOMPILER_FUNC(Recompile_VCvtF64U32_SVdst2SVsrc0)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0;

	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }
	// CLAMP and an active OMOD on this result are not translated.
	if (inst.dst.clamp || Fp64Fp16OutputModifierActive(spirv, inst))
	{
		return false;
	}
	if (inst.dst.size != 2) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: inst.dst.size != 2 condition ignored (continuing)\n"); }

	auto dst_lo = operand_variable_to_str(inst.dst, 0);
	auto dst_hi = operand_variable_to_str(inst.dst, 1);

	if (dst_lo.type != SpirvType::Float || dst_hi.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_lo.type != SpirvType::Float || dst_hi.type != SpirvType::Float condition ignored (continuing)\n"); }

	if (!operand_load_uint(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}

	static const char* text = R"(
    <load0>
        %d0_<index> = OpConvertUToF %double %t0_<index>
        %du_<index> = OpBitcast %ulong %d0_<index>
        %dv_<index> = OpBitcast %v2uint %du_<index>
        %lo_<index> = OpCompositeExtract %uint %dv_<index> 0
        %hi_<index> = OpCompositeExtract %uint %dv_<index> 1
        %lo_f_<index> = OpBitcast %float %lo_<index>
        %hi_f_<index> = OpBitcast %float %hi_<index>
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %tdst_lo_<index> = OpLoad %float %<dst_lo>
        %tdst_hi_<index> = OpLoad %float %<dst_hi>
        %tval_lo_<index> = OpSelect %float %exec_lo_b_<index> %lo_f_<index> %tdst_lo_<index>
        %tval_hi_<index> = OpSelect %float %exec_lo_b_<index> %hi_f_<index> %tdst_hi_<index>
               OpStore %<dst_lo> %tval_lo_<index>
               OpStore %<dst_hi> %tval_hi_<index>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<dst_lo>", dst_lo.value)
	                   .ReplaceStr("<dst_hi>", dst_hi.value)
	                   .ReplaceStr("<index>", index_str);
	return true;
}

/* Generalized f64 unary math (trunc/ceil/floor/rndne/rcp/rsq/sqrt/fract):
 * recombine the source pair into a double, apply param[0], split the result
 * back into the destination pair. */
KYTY_RECOMPILER_FUNC(Recompile_VF64_Unary_SVdst2SVsrc0)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0lo;
	String8 load0hi;

	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }
	// CLAMP and an active OMOD on this result are not translated.
	if (inst.dst.clamp || Fp64Fp16OutputModifierActive(spirv, inst))
	{
		return false;
	}
	if (inst.dst.size != 2) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: inst.dst.size != 2 condition ignored (continuing)\n"); }

	auto dst_lo = operand_variable_to_str(inst.dst, 0);
	auto dst_hi = operand_variable_to_str(inst.dst, 1);

	if (dst_lo.type != SpirvType::Float || dst_hi.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_lo.type != SpirvType::Float || dst_hi.type != SpirvType::Float condition ignored (continuing)\n"); }

	if (!operand_load_f64_word(spirv, inst.src[0], "t0_lo_<index>", index_str, &load0lo, 0))
	{
		return false;
	}
	if (!operand_load_f64_word(spirv, inst.src[0], "t0_hi_<index>", index_str, &load0hi, 1))
	{
		return false;
	}

	static const char* text = R"(
    <load0lo>
    <load0hi>
        %d0v_<index> = OpCompositeConstruct %v2uint %t0_lo_<index> %t0_hi_<index>
        %d0u_<index> = OpBitcast %ulong %d0v_<index>
        %d0_<index> = OpBitcast %double %d0u_<index>
        <param0>
        %du_<index> = OpBitcast %ulong %t_<index>
        %dv_<index> = OpBitcast %v2uint %du_<index>
        %lo_<index> = OpCompositeExtract %uint %dv_<index> 0
        %hi_<index> = OpCompositeExtract %uint %dv_<index> 1
        %lo_f_<index> = OpBitcast %float %lo_<index>
        %hi_f_<index> = OpBitcast %float %hi_<index>
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %tdst_lo_<index> = OpLoad %float %<dst_lo>
        %tdst_hi_<index> = OpLoad %float %<dst_hi>
        %tval_lo_<index> = OpSelect %float %exec_lo_b_<index> %lo_f_<index> %tdst_lo_<index>
        %tval_hi_<index> = OpSelect %float %exec_lo_b_<index> %hi_f_<index> %tdst_hi_<index>
               OpStore %<dst_lo> %tval_lo_<index>
               OpStore %<dst_hi> %tval_hi_<index>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<load0lo>", load0lo)
	                   .ReplaceStr("<load0hi>", load0hi)
	                   .ReplaceStr("<param0>", param[0])
	                   .ReplaceStr("<dst_lo>", dst_lo.value)
	                   .ReplaceStr("<dst_hi>", dst_hi.value)
	                   .ReplaceStr("<index>", index_str);
	return true;
}

/* v_fract_f64: frac(x) = x - floor(x). */
KYTY_RECOMPILER_FUNC(Recompile_VFractF64_SVdst2SVsrc0)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0lo;
	String8 load0hi;

	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }
	// CLAMP and an active OMOD on this result are not translated.
	if (inst.dst.clamp || Fp64Fp16OutputModifierActive(spirv, inst))
	{
		return false;
	}
	if (inst.dst.size != 2) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: inst.dst.size != 2 condition ignored (continuing)\n"); }

	auto dst_lo = operand_variable_to_str(inst.dst, 0);
	auto dst_hi = operand_variable_to_str(inst.dst, 1);

	if (dst_lo.type != SpirvType::Float || dst_hi.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_lo.type != SpirvType::Float || dst_hi.type != SpirvType::Float condition ignored (continuing)\n"); }

	if (!operand_load_f64_word(spirv, inst.src[0], "t0_lo_<index>", index_str, &load0lo, 0))
	{
		return false;
	}
	if (!operand_load_f64_word(spirv, inst.src[0], "t0_hi_<index>", index_str, &load0hi, 1))
	{
		return false;
	}

	static const char* text = R"(
    <load0lo>
    <load0hi>
        %d0v_<index> = OpCompositeConstruct %v2uint %t0_lo_<index> %t0_hi_<index>
        %d0u_<index> = OpBitcast %ulong %d0v_<index>
        %d0_<index> = OpBitcast %double %d0u_<index>
        %dfl_<index> = OpExtInst %double %GLSL_std_450 Floor %d0_<index>
        %t_<index> = OpFSub %double %d0_<index> %dfl_<index>
        %du_<index> = OpBitcast %ulong %t_<index>
        %dv_<index> = OpBitcast %v2uint %du_<index>
        %lo_<index> = OpCompositeExtract %uint %dv_<index> 0
        %hi_<index> = OpCompositeExtract %uint %dv_<index> 1
        %lo_f_<index> = OpBitcast %float %lo_<index>
        %hi_f_<index> = OpBitcast %float %hi_<index>
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %tdst_lo_<index> = OpLoad %float %<dst_lo>
        %tdst_hi_<index> = OpLoad %float %<dst_hi>
        %tval_lo_<index> = OpSelect %float %exec_lo_b_<index> %lo_f_<index> %tdst_lo_<index>
        %tval_hi_<index> = OpSelect %float %exec_lo_b_<index> %hi_f_<index> %tdst_hi_<index>
               OpStore %<dst_lo> %tval_lo_<index>
               OpStore %<dst_hi> %tval_hi_<index>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<load0lo>", load0lo)
	                   .ReplaceStr("<load0hi>", load0hi)
	                   .ReplaceStr("<dst_lo>", dst_lo.value)
	                   .ReplaceStr("<dst_hi>", dst_hi.value)
	                   .ReplaceStr("<index>", index_str);
	return true;
}

/* Generalized packed-i16 compare: sign-extend both operands from the low 16
 * bits, compare as i32 (param[0]) and write the VCC lane mask. */
KYTY_RECOMPILER_FUNC(Recompile_VCmpI16_XXX_SmaskVsrc0Vsrc1)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0;
	String8 load1;

	String8 index_str = String8::FromPrintf("%u", index);

	const bool single_vcc_hi = inst.dst.type == ShaderOperandType::VccHi && inst.dst.size == 1;
	if (!operand_is_variable(inst.dst) || (!single_vcc_hi && inst.dst.size != 2)) { return false; }

	auto dst_value0 = single_vcc_hi ? operand_variable_to_str(inst.dst) : operand_variable_to_str(inst.dst, 0);
	auto dst_value1 = single_vcc_hi ? SpirvValue {} : operand_variable_to_str(inst.dst, 1);
	if (dst_value0.type != SpirvType::Uint || (!single_vcc_hi && dst_value1.type != SpirvType::Uint)) { return false; }

	if (!operand_load_uint(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}
	if (!operand_load_uint(spirv, inst.src[1], "t1_<index>", index_str, &load1))
	{
		return false;
	}

	static const char* text = R"(
          <load0>
          <load1>
          %i0s_<index> = OpShiftLeftLogical %uint %t0_<index> %uint_16
          %i0x_<index> = OpShiftRightArithmetic %uint %i0s_<index> %uint_16
          %i1s_<index> = OpShiftLeftLogical %uint %t1_<index> %uint_16
          %i1x_<index> = OpShiftRightArithmetic %uint %i1s_<index> %uint_16
          %t2_<index> = <param> %bool %i0x_<index> %i1x_<index>
          %t3_<index> = OpSelect %uint %t2_<index> %uint_1 %uint_0
          OpStore %<dst0> %t3_<index>
          <clear_high>
)";
	const auto clear_high = single_vcc_hi || spirv->NativeWave32() ? String8 {} : String8("OpStore %<dst1> %uint_0").ReplaceStr("<dst1>", dst_value1.value);
	*dst_source += String8(text)
	                   .ReplaceStr("<dst0>", dst_value0.value)
	                   .ReplaceStr("<clear_high>", clear_high)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<param>", param[0])
	                   .ReplaceStr("<index>", index_str);
	return true;
}

/* Generalized packed-u16 compare: zero-extend both operands from the low 16
 * bits, compare as u32 (param[0]) and write the VCC lane mask. */
KYTY_RECOMPILER_FUNC(Recompile_VCmpU16_XXX_SmaskVsrc0Vsrc1)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0;
	String8 load1;

	String8 index_str = String8::FromPrintf("%u", index);

	const bool single_vcc_hi = inst.dst.type == ShaderOperandType::VccHi && inst.dst.size == 1;
	if (!operand_is_variable(inst.dst) || (!single_vcc_hi && inst.dst.size != 2)) { return false; }

	auto dst_value0 = single_vcc_hi ? operand_variable_to_str(inst.dst) : operand_variable_to_str(inst.dst, 0);
	auto dst_value1 = single_vcc_hi ? SpirvValue {} : operand_variable_to_str(inst.dst, 1);
	if (dst_value0.type != SpirvType::Uint || (!single_vcc_hi && dst_value1.type != SpirvType::Uint)) { return false; }

	if (!operand_load_uint(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}
	if (!operand_load_uint(spirv, inst.src[1], "t1_<index>", index_str, &load1))
	{
		return false;
	}

	static const char* text = R"(
          <load0>
          <load1>
          %i0x_<index> = OpBitwiseAnd %uint %t0_<index> %<mask>
          %i1x_<index> = OpBitwiseAnd %uint %t1_<index> %<mask>
          %t2_<index> = <param> %bool %i0x_<index> %i1x_<index>
          %t3_<index> = OpSelect %uint %t2_<index> %uint_1 %uint_0
          OpStore %<dst0> %t3_<index>
          <clear_high>
)";
	const auto clear_high = single_vcc_hi || spirv->NativeWave32() ? String8 {} : String8("OpStore %<dst1> %uint_0").ReplaceStr("<dst1>", dst_value1.value);
	*dst_source += String8(text)
	                   .ReplaceStr("<dst0>", dst_value0.value)
	                   .ReplaceStr("<clear_high>", clear_high)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<param>", param[0])
	                   .ReplaceStr("<mask>", spirv->GetConstantUint(0xffffu))
	                   .ReplaceStr("<index>", index_str);
	return true;
}

/* Generalized packed-i16/u16 compare-to-exec: extend both operands (signed
 * when param[1]=="s", zero otherwise), compare (param[0]) and update the EXEC
 * mask like v_cmpx. */
KYTY_RECOMPILER_FUNC(Recompile_VCmpx16_XXX_SmaskVsrc0Vsrc1)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0;
	String8 load1;

	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_load_uint(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}
	if (!operand_load_uint(spirv, inst.src[1], "t1_<index>", index_str, &load1))
	{
		return false;
	}

	static const char* text = R"(
          <load0>
          <load1>
          <extend0>
          <extend1>
          %t2_<index> = <predicate> %bool %i0x_<index> %i1x_<index>
          %t3_<index> = OpSelect %uint %t2_<index> %uint_1 %uint_0
          %texec_<index> = OpLoad %uint %exec_lo
          %tmasked_<index> = OpBitwiseAnd %uint %t3_<index> %texec_<index>
          OpStore %exec_lo %tmasked_<index>
          OpStore %exec_hi %uint_0
          <execz>
)";
	const bool is_signed = (param[1] != nullptr && strcmp(param[1], "s") == 0);
	String8 extend;
	if (is_signed)
	{
		extend = R"(
          %i0s_<index> = OpShiftLeftLogical %uint %t0_<index> %uint_16
          %i0x_<index> = OpShiftRightArithmetic %uint %i0s_<index> %uint_16
          %i1s_<index> = OpShiftLeftLogical %uint %t1_<index> %uint_16
          %i1x_<index> = OpShiftRightArithmetic %uint %i1s_<index> %uint_16
)";
	} else
	{
		extend = R"(
          %i0x_<index> = OpBitwiseAnd %uint %t0_<index> %<mask>
          %i1x_<index> = OpBitwiseAnd %uint %t1_<index> %<mask>
)";
	}
	*dst_source += String8(text)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<extend0>", extend)
	                   .ReplaceStr("<extend1>", "")
	                   .ReplaceStr("<predicate>", param[0])
	                   .ReplaceStr("<execz>", EXECZ)
	                   .ReplaceStr("<mask>", spirv->GetConstantUint(0xffffu))
	                   .ReplaceStr("<index>", index_str);
	return true;
}

/* Generalized packed-f16 3-operand ALU (mad/fma/min3/med3/max3): unpack all
 * three operands, apply param[0], repack and store. */
KYTY_RECOMPILER_FUNC(Recompile_VF16_3Src_VdstVsrc0Vsrc1Vsrc2)
{
	return F16Arithmetic::Emit(index, code, dst_source, spirv, param, F16Arithmetic::Operation::Ternary);
}

/* Generalized packed-f16 compare-to-exec: unpack both operands, compare as f32
 * (param[0]) and update the EXEC mask like v_cmpx. */
KYTY_RECOMPILER_FUNC(Recompile_VCmpxF16_XXX_SmaskVsrc0Vsrc1)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0;
	String8 load1;

	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_load_uint(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}
	if (!operand_load_uint(spirv, inst.src[1], "t1_<index>", index_str, &load1))
	{
		return false;
	}

	static const char* text = R"(
          <load0>
          <load1>
          %hc0v_<index> = OpExtInst %v2float %GLSL_std_450 UnpackHalf2x16 %t0_<index>
          %hc1v_<index> = OpExtInst %v2float %GLSL_std_450 UnpackHalf2x16 %t1_<index>
          %hc0_<index> = OpCompositeExtract %float %hc0v_<index> 0
          %hc1_<index> = OpCompositeExtract %float %hc1v_<index> 0
          %t2_<index> = <predicate> %bool %hc0_<index> %hc1_<index>
          %t3_<index> = OpSelect %uint %t2_<index> %uint_1 %uint_0
          %texec_<index> = OpLoad %uint %exec_lo
          %tmasked_<index> = OpBitwiseAnd %uint %t3_<index> %texec_<index>
          OpStore %exec_lo %tmasked_<index>
          OpStore %exec_hi %uint_0
          <execz>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<predicate>", param[0])
	                   .ReplaceStr("<execz>", EXECZ)
	                   .ReplaceStr("<index>", index_str);
	return true;
}

/* Generalized packed 16-bit integer ALU: extend the two or three operands
 * (signed when param[1]=="s"), apply param[0] in 32 bits, truncate the result
 * to 16 bits and store it in the destination half OPSEL[3] selects. */
KYTY_RECOMPILER_FUNC(Recompile_V16_XXX_VdstVsrc0Vsrc1)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0;
	String8 load1;

	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }
	// OMOD applies to floating-point results only (ISA 6.2). The integer
	// saturation CLAMP selects is not translated.
	if (inst.dst.clamp) { return false; }

	auto dst_value = operand_variable_to_str(inst.dst);

	if (dst_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value.type != SpirvType::Float condition ignored (continuing)\n"); }

	if (!operand_load_uint(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}
	if (!operand_load_uint(spirv, inst.src[1], "t1_<index>", index_str, &load1))
	{
		return false;
	}
	const bool ternary = inst.src_num == 3;
	String8    load2;
	if (ternary && !operand_load_uint(spirv, inst.src[2], "t2_<index>", index_str, &load2))
	{
		return false;
	}

	// OPSEL[2:0] pick the source halves (ISA 6.2.5).
	const auto half = [&](int source) {
		return String8(R"(
        %h<s>_<index> = <op> %uint %t<s>_<index> <count>
)").ReplaceStr("<s>", String8::FromPrintf("%d", source))
		    .ReplaceStr("<op>", (inst.vop3_op_sel >> source) & 1u ? "OpShiftRightLogical" : "OpCopyObject")
		    .ReplaceStr("<count>", (inst.vop3_op_sel >> source) & 1u ? "%<uint_16>" : "");
	};
	const bool is_signed = (param[1] != nullptr && strcmp(param[1], "s") == 0);
	const char* extension = is_signed ? R"(
        %i<s>s_<index> = OpShiftLeftLogical %uint %h<s>_<index> %<uint_16>
        %i<s>x_<index> = OpShiftRightArithmetic %uint %i<s>s_<index> %<uint_16>
)"
	                                  : R"(
        %i<s>x_<index> = OpBitwiseAnd %uint %h<s>_<index> %<uint_ffff>
)";
	const int sources = ternary ? 3 : 2;
	String8   extend;
	for (int source = 0; source < sources; source++)
	{
		extend += half(source);
	}
	for (int source = 0; source < sources; source++)
	{
		extend += String8(extension).ReplaceStr("<s>", String8::FromPrintf("%d", source));
	}

	static const char* text = R"(
    <load0>
    <load1>
    <load2>
    <extend>
        <param0>
        %tdst_<index> = OpLoad %float %<dst>
        %tdst_u_<index> = OpBitcast %uint %tdst_<index>
        %merged_<index> = OpBitFieldInsert %uint %tdst_u_<index> %t_<index> %<dst_offset> %<uint_16>
        %merged_f_<index> = OpBitcast %float %merged_<index>
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %tval_<index> = OpSelect %float %exec_lo_b_<index> %merged_f_<index> %tdst_<index>
               OpStore %<dst> %tval_<index>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<load2>", load2)
	                   .ReplaceStr("<extend>", extend)
	                   .ReplaceStr("<param0>", param[0])
	                   .ReplaceStr("<dst>", dst_value.value)
	                   .ReplaceStr("<dst_offset>", (inst.vop3_op_sel & 8u) != 0u ? "<uint_16>" : "uint_0")
	                   .ReplaceStr("<uint_15>", spirv->GetConstantUint(15u))
	                   .ReplaceStr("<uint_16>", spirv->GetConstantUint(16u))
	                   .ReplaceStr("<uint_ffff>", spirv->GetConstantUint(0xffffu))
	                   .ReplaceStr("<index>", index_str);
	return true;
}

// A special-compare predicate is every non-null param line, in order; the ordered and unordered forms need four.
static String8 SpecialComparePredicate(const char* const* param)
{
	String8 predicate;
	for (int i = 0; i < 4 && param[i] != nullptr; i++)
	{
		predicate += param[i];
		predicate += "\n";
	}
	return predicate;
}

/* Packed-f16 special compares (false/ordered/unordered/true) that write VCC.
 * The param lines form the predicate body operating on %hc0_/%hc1_. */
KYTY_RECOMPILER_FUNC(Recompile_VCmpF16_Special_SmaskVsrc0Vsrc1)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0;
	String8 load1;

	String8 index_str = String8::FromPrintf("%u", index);

	String8 store;
	if (!CompareMaskStore(inst, spirv->NativeWave32(), &store)) { return false; }

	if (!operand_load_uint(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}
	if (!operand_load_uint(spirv, inst.src[1], "t1_<index>", index_str, &load1))
	{
		return false;
	}

	static const char* text = R"(
          <load0>
          <load1>
          %hc0v_<index> = OpExtInst %v2float %GLSL_std_450 UnpackHalf2x16 %t0_<index>
          %hc1v_<index> = OpExtInst %v2float %GLSL_std_450 UnpackHalf2x16 %t1_<index>
          %hc0_<index> = OpCompositeExtract %float %hc0v_<index> 0
          %hc1_<index> = OpCompositeExtract %float %hc1v_<index> 0
          <predicate>
          %t3_<index> = OpSelect %uint %t2_<index> %uint_1 %uint_0
          <store>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<store>", store)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<predicate>", SpecialComparePredicate(param))
	                   .ReplaceStr("<index>", index_str);
	return true;
}

/* F64 special compares (false/ordered/unordered/true) that write VCC. */
KYTY_RECOMPILER_FUNC(Recompile_VCmpF64_Special_SmaskVsrc0Vsrc1)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0lo;
	String8 load0hi;
	String8 load1lo;
	String8 load1hi;

	String8 index_str = String8::FromPrintf("%u", index);

	String8 store;
	if (!CompareMaskStore(inst, spirv->NativeWave32(), &store)) { return false; }

	if (!operand_load_f64_word(spirv, inst.src[0], "t0_lo_<index>", index_str, &load0lo, 0))
	{
		return false;
	}
	if (!operand_load_f64_word(spirv, inst.src[0], "t0_hi_<index>", index_str, &load0hi, 1))
	{
		return false;
	}
	if (!operand_load_f64_word(spirv, inst.src[1], "t1_lo_<index>", index_str, &load1lo, 0))
	{
		return false;
	}
	if (!operand_load_f64_word(spirv, inst.src[1], "t1_hi_<index>", index_str, &load1hi, 1))
	{
		return false;
	}

	static const char* text = R"(
          <load0lo>
          <load0hi>
          <load1lo>
          <load1hi>
          %d0v_<index> = OpCompositeConstruct %v2uint %t0_lo_<index> %t0_hi_<index>
          %d0u_<index> = OpBitcast %ulong %d0v_<index>
          %d0_<index> = OpBitcast %double %d0u_<index>
          %d1v_<index> = OpCompositeConstruct %v2uint %t1_lo_<index> %t1_hi_<index>
          %d1u_<index> = OpBitcast %ulong %d1v_<index>
          %d1_<index> = OpBitcast %double %d1u_<index>
          <predicate>
          %t3_<index> = OpSelect %uint %t2_<index> %uint_1 %uint_0
          <store>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<store>", store)
	                   .ReplaceStr("<load0lo>", load0lo)
	                   .ReplaceStr("<load0hi>", load0hi)
	                   .ReplaceStr("<load1lo>", load1lo)
	                   .ReplaceStr("<load1hi>", load1hi)
	                   .ReplaceStr("<predicate>", SpecialComparePredicate(param))
	                   .ReplaceStr("<index>", index_str);
	return true;
}

KYTY_RECOMPILER_FUNC(Recompile_VInterpP1F32_VdstVsrcAttrChan)
{
	return true;
}

// VINTRP is a vector-ALU encoding, so EXEC masks its VDST write (ISA 3.3, 6.1); an inactive
// lane keeps its value.
static String8 PixelInterpolatorStore(const String8& dst, const String8& value, const String8& index_str)
{
	static const char* text = R"(
        %interp_exec_<index> = OpLoad %uint %exec_lo
        %interp_active_<index> = OpINotEqual %bool %interp_exec_<index> %uint_0
        %interp_old_<index> = OpLoad %float %<dst>
        %interp_new_<index> = OpSelect %float %interp_active_<index> %<value> %interp_old_<index>
               OpStore %<dst> %interp_new_<index>
)";
	return String8(text).ReplaceStr("<dst>", dst).ReplaceStr("<value>", value).ReplaceStr("<index>", index_str);
}

static bool RecompilePixelInterpolatorLoad(Spirv* spirv, const ShaderPixelInputInfo* ps_info, uint32_t input, uint32_t component,
                                           const String8& index_str, const String8& dst, String8* dst_source)
{
	EXIT_IF(spirv == nullptr);
	EXIT_IF(ps_info == nullptr);
	EXIT_IF(dst_source == nullptr);
	if (input >= ps_info->input_num) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: input >= ps_info->input_num condition ignored (continuing)\n"); }
	if (component >= 4u) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: component >= 4u condition ignored (continuing)\n"); }

	ShaderPixelInterpolator interpolator {};
	if (!ShaderDecodePixelInterpolator(ps_info->interpolator_settings[input], &interpolator)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !ShaderDecodePixelInterpolator(ps_info->interpolator_settings[input], &interpolator) condition ignored (continuing)\n"); }

	if (interpolator.source == ShaderPixelInterpolatorSource::Default)
	{
		const auto value = spirv->GetConstantFloat(ShaderPixelInterpolatorDefaultComponent(interpolator, component));
		EXIT_IF(value == "unknown_float_constant");

		*dst_source += PixelInterpolatorStore(dst, value, index_str);
		return true;
	}

	const uint32_t attr = ShaderPixelCanonicalInterpolator(*ps_info, input);
	String8 load0 = String8::FromPrintf("%%t0_<index> = OpAccessChain %%_ptr_Input_float %%attr%u %%uint_%u", attr, component);

	static const char* parameter_text = R"(
         <load0>
         %t1_<index> = OpLoad %float %t0_<index>
)";
	*dst_source += String8(parameter_text).ReplaceStr("<load0>", load0).ReplaceStr("<index>", index_str);
	*dst_source += PixelInterpolatorStore(dst, "t1_" + index_str, index_str);
	return true;
}

KYTY_RECOMPILER_FUNC(Recompile_VInterpP2F32_VdstVsrcAttrChan)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }
	if (!operand_is_variable(inst.src[0])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.src[0]) condition ignored (continuing)\n"); }
	if (!operand_is_constant(inst.src[1])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_constant(inst.src[1]) condition ignored (continuing)\n"); }
	if (!operand_is_constant(inst.src[2])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_constant(inst.src[2]) condition ignored (continuing)\n"); }

	auto dst_value = operand_variable_to_str(inst.dst);

	const auto* ps_info = spirv->GetPsInputInfo();
	EXIT_IF(ps_info == nullptr);
	return RecompilePixelInterpolatorLoad(spirv, ps_info, inst.src[1].constant.u, inst.src[2].constant.u, index_str, dst_value.value,
	                                      dst_source);
}

KYTY_RECOMPILER_FUNC(Recompile_VInterpMovF32_VdstVsrcAttrChan)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }
	if (!operand_is_constant(inst.src[0])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_constant(inst.src[0]) condition ignored (continuing)\n"); }
	if (!operand_is_constant(inst.src[1])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_constant(inst.src[1]) condition ignored (continuing)\n"); }
	if (!operand_is_constant(inst.src[2])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_constant(inst.src[2]) condition ignored (continuing)\n"); }

	auto dst_value = operand_variable_to_str(inst.dst);

	const auto* ps_info = spirv->GetPsInputInfo();
	EXIT_IF(ps_info == nullptr);
	const uint32_t input = inst.src[1].constant.u;
	EXIT_IF(input >= ps_info->input_num || input >= 32u || inst.src[2].constant.u >= 4u);
	if (ps_info->custom_interpolation.Enabled() && (ps_info->custom_interpolation.per_vertex_inputs & (1u << input)) != 0)
	{
		const uint32_t selector = inst.src[0].constant.u;
		EXIT_IF(selector > 2u);
		const uint32_t vertex = (selector + 1u) % 3u;
		const uint32_t attribute = ShaderPixelCanonicalInterpolator(*ps_info, input);
		*dst_source += String8::FromPrintf(
		    "%%custom_ptr_%u = OpAccessChain %%_ptr_Input_uint %%attr%u %%uint_%u %%uint_%u\n"
		    "%%custom_raw_%u = OpLoad %%uint %%custom_ptr_%u\n"
		    "%%custom_float_%u = OpBitcast %%float %%custom_raw_%u\n",
		    index, attribute, vertex, inst.src[2].constant.u, index, index, index, index);
		*dst_source += PixelInterpolatorStore(dst_value.value, String8::FromPrintf("custom_float_%u", index), index_str);
		return true;
	}
	if (inst.src[0].constant.u != 2) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: inst.src[0].constant.u != 2 condition ignored (continuing)\n"); }
	return RecompilePixelInterpolatorLoad(spirv, ps_info, inst.src[1].constant.u, inst.src[2].constant.u, index_str, dst_value.value,
	                                      dst_source);
}

/* XXX: Mad, Madak, Madmk, Max3, Min3, Med3, Fma */
KYTY_RECOMPILER_FUNC(Recompile_V_XXX_F32_VdstVsrc0Vsrc1Vsrc2)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0;
	String8 load1;
	String8 load2;

	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }
	// EXIT_NOT_IMPLEMENTED(inst.dst.clamp);
	// EXIT_NOT_IMPLEMENTED(inst.dst.multiplier != 1.0f);

	auto dst_value = operand_variable_to_str(inst.dst);

	if (dst_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value.type != SpirvType::Float condition ignored (continuing)\n"); }

	const bool min_max = inst.type == ShaderInstructionType::VMin3F32 || inst.type == ShaderInstructionType::VMax3F32 ||
	                     inst.type == ShaderInstructionType::VMed3F32;
	const auto load_float = [&](int operand, const char* result, String8* load) {
		return min_max ? LoadFloatWithBitModifiers(spirv, inst.src[operand], result, index_str, load)
		               : operand_load_float(spirv, inst.src[operand], result, index_str, load);
	};
	if (!load_float(0, "t0_<index>", &load0))
	{
		return false;
	}
	if (!load_float(1, "t1_<index>", &load1))
	{
		return false;
	}
	if (!load_float(2, "t2_<index>", &load2))
	{
		return false;
	}

	// TODO() check VSKIP
	// TODO() check SP_ROUND
	// TODO() check DX10_CLAMP
	// TODO() check IEEE

	// An inactive lane keeps its value through a select, not a branch: one
	// selection construct per VALU instruction swamps the optimizer and driver.
	static const char* text = R"(
              <load0>
              <load1>
              <load2>
              <param0>
              <param1>
              <param2>
              <param3>
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_hi_u_<index> = OpLoad %uint %exec_hi ; unused
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %exec_keep_<index> = OpLoad %float %<dst>
               OpStore %<dst> %t_<index>
              <multiply>
              <clamp>
        %exec_new_<index> = OpLoad %float %<dst>
        %exec_val_<index> = OpSelect %float %exec_lo_b_<index> %exec_new_<index> %exec_keep_<index>
               OpStore %<dst> %exec_val_<index>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<multiply>", FloatOutputModifier(spirv, inst))
	                   .ReplaceStr("<clamp>", FloatClampModifier(spirv, inst.dst.clamp))
	                   .ReplaceStr("<dst>", dst_value.value)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<load2>", load2)
	                   .ReplaceStr("<param0>", param[0])
	                   .ReplaceStr("<param1>", (param[1] == nullptr ? "" : param[1]))
	                   .ReplaceStr("<param2>", (param[2] == nullptr ? "" : param[2]))
	                   .ReplaceStr("<param3>", (param[3] == nullptr ? "" : param[3]))
	                   .ReplaceStr("<index>", index_str);

	return true;
}

// V_DIV_SCALE_F32 (RDNA2 ISA 12.12): S0 is the value to scale, S1 the denominator, S2
// the numerator. Exponents, zeros and denormals are tested on the bits; "X == DENORM"
// for a quotient reads the exact quotient's magnitude below 2^-126. D keeps S0 when no
// case applies. NAN is the default quiet NaN. When both 1/S1 and S2/S1 are denormal the
// ISA text scales the denominator by 2^64, which overflows (|S1| > 2^126); it is scaled
// by 2^-64 here, the direction that keeps the compiled divide exact.
static const char* const kDivScaleF32 = R"(
%dv_a1_<index> = OpBitwiseAnd %uint %dv_b1_<index> %uint_0x7fffffff
%dv_a2_<index> = OpBitwiseAnd %uint %dv_b2_<index> %uint_0x7fffffff
%dv_e1_<index> = OpShiftRightLogical %uint %dv_a1_<index> %uint_23
%dv_e2_<index> = OpShiftRightLogical %uint %dv_a2_<index> %uint_23
%dv_z1_<index> = OpIEqual %bool %dv_a1_<index> %uint_0
%dv_z2_<index> = OpIEqual %bool %dv_a2_<index> %uint_0
%dv_nan_case_<index> = OpLogicalOr %bool %dv_z1_<index> %dv_z2_<index>
%dv_e1_i_<index> = OpBitcast %int %dv_e1_<index>
%dv_e2_i_<index> = OpBitcast %int %dv_e2_<index>
%dv_gap_<index> = OpISub %int %dv_e2_i_<index> %dv_e1_i_<index>
%dv_gap96_<index> = OpSGreaterThanEqual %bool %dv_gap_<index> %int_96
%dv_s1_den_<index> = OpIEqual %bool %dv_e1_<index> %uint_0
%dv_s1_fin_<index> = OpULessThan %bool %dv_a1_<index> %uint_0x7f800000
%dv_s1_big_<index> = OpUGreaterThan %bool %dv_a1_<index> %uint_0x7e800000
%dv_inv_den_<index> = OpLogicalAnd %bool %dv_s1_big_<index> %dv_s1_fin_<index>
<normalize1>
<normalize2>
%dv_qd_<index> = OpISub %int %dv_ne2_<index> %dv_ne1_<index>
%dv_qd_low_<index> = OpSLessThan %bool %dv_qd_<index> %int_m126
%dv_qd_edge_<index> = OpIEqual %bool %dv_qd_<index> %int_m126
%dv_qs_low_<index> = OpULessThan %bool %dv_ns2_<index> %dv_ns1_<index>
%dv_q_edge_<index> = OpLogicalAnd %bool %dv_qd_edge_<index> %dv_qs_low_<index>
%dv_q_small_<index> = OpLogicalOr %bool %dv_qd_low_<index> %dv_q_edge_<index>
%dv_q_den_<index> = OpLogicalAnd %bool %dv_q_small_<index> %dv_s1_fin_<index>
%dv_tiny2_<index> = OpULessThanEqual %bool %dv_e2_<index> %uint_23
%dv_eq01_<index> = OpFOrdEqual %bool %t0_<index> %t1_<index>
%dv_eq02_<index> = OpFOrdEqual %bool %t0_<index> %t2_<index>
%dv_up_<index> = OpExtInst %float %GLSL_std_450 Ldexp %t0_<index> %int_64
%dv_down_<index> = OpExtInst %float %GLSL_std_450 Ldexp %t0_<index> %int_m64
%dv_up01_<index> = OpSelect %float %dv_eq01_<index> %dv_up_<index> %t0_<index>
%dv_down01_<index> = OpSelect %float %dv_eq01_<index> %dv_down_<index> %t0_<index>
%dv_up02_<index> = OpSelect %float %dv_eq02_<index> %dv_up_<index> %t0_<index>
%dv_both_<index> = OpLogicalAnd %bool %dv_inv_den_<index> %dv_q_den_<index>
%dv_nan_<index> = OpBitcast %float %uint_0x7fc00000
%dv_r0_<index> = OpSelect %float %dv_tiny2_<index> %dv_up_<index> %t0_<index>
%dv_r1_<index> = OpSelect %float %dv_q_den_<index> %dv_up02_<index> %dv_r0_<index>
%dv_r2_<index> = OpSelect %float %dv_inv_den_<index> %dv_down_<index> %dv_r1_<index>
%dv_r3_<index> = OpSelect %float %dv_both_<index> %dv_down01_<index> %dv_r2_<index>
%dv_r4_<index> = OpSelect %float %dv_s1_den_<index> %dv_up_<index> %dv_r3_<index>
%dv_r5_<index> = OpSelect %float %dv_gap96_<index> %dv_up01_<index> %dv_r4_<index>
%t_<index> = OpSelect %float %dv_nan_case_<index> %dv_nan_<index> %dv_r5_<index>
%dv_v0_<index> = OpSelect %uint %dv_q_den_<index> %uint_1 %uint_0
%dv_v1_<index> = OpSelect %uint %dv_s1_den_<index> %uint_0 %dv_v0_<index>
%dv_v2_<index> = OpSelect %uint %dv_gap96_<index> %uint_1 %dv_v1_<index>
%dv_flag_<index> = OpSelect %uint %dv_nan_case_<index> %uint_0 %dv_v2_<index>
)";

// Biased exponent and 24-bit significand of |x| with a denormal normalized (its
// exponent then falls to 0 or below), for comparing a quotient against 2^-126.
static String8 DivNormalizedMagnitude(const char* k)
{
	return String8(R"(
%dv_f<k>_<index> = OpBitwiseAnd %uint %dv_a<k>_<index> %uint_0x007fffff
%dv_msb<k>_<index> = OpExtInst %int %GLSL_std_450 FindUMsb %dv_f<k>_<index>
%dv_dne<k>_<index> = OpISub %int %dv_msb<k>_<index> %int_22
%dv_dsh<k>_<index> = OpISub %int %int_23 %dv_msb<k>_<index>
%dv_dns<k>_<index> = OpShiftLeftLogical %uint %dv_f<k>_<index> %dv_dsh<k>_<index>
%dv_nns<k>_<index> = OpBitwiseOr %uint %dv_f<k>_<index> %uint_0x00800000
%dv_den<k>_<index> = OpIEqual %bool %dv_e<k>_<index> %uint_0
%dv_ne<k>_<index> = OpSelect %int %dv_den<k>_<index> %dv_dne<k>_<index> %dv_e<k>_i_<index>
%dv_ns<k>_<index> = OpSelect %uint %dv_den<k>_<index> %dv_dns<k>_<index> %dv_nns<k>_<index>
)")
	    .ReplaceStr("<k>", k);
}

// V_DIV_FMAS_F32: S0 * S1 + S2, scaled when this lane's VCC is set. The ISA text scales
// by 2^32, but V_DIV_SCALE_F32 scales one operand by 2^64 in either direction: a quotient
// pre-scaled down (N/D near the float maximum) is left at 2^31 or more, one pre-scaled up
// (denormal quotient) below 2^-62. Undoing the pre-scale takes 2^64 for the first and
// 2^-64 for the second, told apart by the magnitude of S2, the scaled quotient. The
// hardware rounds once; Fma then Ldexp rounds twice, so a denormal result can be one
// unit off.
static const char* const kDivFmasF32 = R"(
%dv_fma_<index> = OpExtInst %float %GLSL_std_450 Fma %t0_<index> %t1_<index> %t2_<index>
%dv_e2_<index> = OpBitFieldUExtract %uint %dv_b2_<index> %uint_23 %uint_8
%dv_big_<index> = OpUGreaterThanEqual %bool %dv_e2_<index> %uint_127
%dv_pow_<index> = OpSelect %int %dv_big_<index> %int_64 %int_m64
%dv_scaled_<index> = OpExtInst %float %GLSL_std_450 Ldexp %dv_fma_<index> %dv_pow_<index>
%t22_<index> = OpLoad %uint %vcc_lo
%dv_vcc_<index> = OpBitwiseAnd %uint %t22_<index> %uint_1
%dv_vcc_b_<index> = OpINotEqual %bool %dv_vcc_<index> %uint_0
%t_<index> = OpSelect %float %dv_vcc_b_<index> %dv_scaled_<index> %dv_fma_<index>
)";

// V_DIV_FIXUP_F32: S0 = quotient, S1 = denominator, S2 = numerator. "Underflow" is the
// correctly rounded result: below exponent difference -150 the quotient is under half
// the smallest denormal, so it is a signed zero. The ISA's overflow test reads
// exponent(S1) == 255, which the infinity and NaN cases before it make unreachable; it
// is applied to S0: with finite nonzero operands an infinite or NaN quotient means the
// divide overflowed (inf - inf in the refinement), so the result is a signed infinity.
static const char* const kDivFixupF32 = R"(
%dv_sign_x_<index> = OpBitwiseXor %uint %dv_b1_<index> %dv_b2_<index>
%dv_sign_<index> = OpBitwiseAnd %uint %dv_sign_x_<index> %uint_0x80000000
%dv_aq_<index> = OpBitwiseAnd %uint %dv_b0_<index> %uint_0x7fffffff
%dv_ad_<index> = OpBitwiseAnd %uint %dv_b1_<index> %uint_0x7fffffff
%dv_an_<index> = OpBitwiseAnd %uint %dv_b2_<index> %uint_0x7fffffff
%dv_n_nan_<index> = OpUGreaterThan %bool %dv_an_<index> %uint_0x7f800000
%dv_d_nan_<index> = OpUGreaterThan %bool %dv_ad_<index> %uint_0x7f800000
%dv_n_inf_<index> = OpIEqual %bool %dv_an_<index> %uint_0x7f800000
%dv_d_inf_<index> = OpIEqual %bool %dv_ad_<index> %uint_0x7f800000
%dv_n_zero_<index> = OpIEqual %bool %dv_an_<index> %uint_0
%dv_d_zero_<index> = OpIEqual %bool %dv_ad_<index> %uint_0
%dv_en_<index> = OpShiftRightLogical %uint %dv_an_<index> %uint_23
%dv_ed_<index> = OpShiftRightLogical %uint %dv_ad_<index> %uint_23
%dv_en_i_<index> = OpBitcast %int %dv_en_<index>
%dv_ed_i_<index> = OpBitcast %int %dv_ed_<index>
%dv_ediff_<index> = OpISub %int %dv_en_i_<index> %dv_ed_i_<index>
%dv_under_<index> = OpSLessThan %bool %dv_ediff_<index> %int_m150
%dv_zz_<index> = OpLogicalAnd %bool %dv_n_zero_<index> %dv_d_zero_<index>
%dv_ii_<index> = OpLogicalAnd %bool %dv_n_inf_<index> %dv_d_inf_<index>
%dv_invalid_<index> = OpLogicalOr %bool %dv_zz_<index> %dv_ii_<index>
%dv_to_inf_<index> = OpLogicalOr %bool %dv_d_zero_<index> %dv_n_inf_<index>
%dv_to_zero_<index> = OpLogicalOr %bool %dv_d_inf_<index> %dv_n_zero_<index>
%dv_q_signed_<index> = OpBitwiseOr %uint %dv_sign_<index> %dv_aq_<index>
%dv_inf_signed_<index> = OpBitwiseOr %uint %dv_sign_<index> %uint_0x7f800000
%dv_qn_n_<index> = OpBitwiseOr %uint %dv_b2_<index> %uint_0x00400000
%dv_qn_d_<index> = OpBitwiseOr %uint %dv_b1_<index> %uint_0x00400000
%dv_q_ovf_<index> = OpUGreaterThanEqual %bool %dv_aq_<index> %uint_0x7f800000
%dv_q_out_<index> = OpSelect %uint %dv_q_ovf_<index> %dv_inf_signed_<index> %dv_q_signed_<index>
%dv_r0_<index> = OpSelect %uint %dv_under_<index> %dv_sign_<index> %dv_q_out_<index>
%dv_r1_<index> = OpSelect %uint %dv_to_zero_<index> %dv_sign_<index> %dv_r0_<index>
%dv_r2_<index> = OpSelect %uint %dv_to_inf_<index> %dv_inf_signed_<index> %dv_r1_<index>
%dv_r3_<index> = OpSelect %uint %dv_invalid_<index> %uint_0xffc00000 %dv_r2_<index>
%dv_r4_<index> = OpSelect %uint %dv_d_nan_<index> %dv_qn_d_<index> %dv_r3_<index>
%dv_r5_<index> = OpSelect %uint %dv_n_nan_<index> %dv_qn_n_<index> %dv_r4_<index>
%t_<index> = OpBitcast %float %dv_r5_<index>
)";

// The division helpers V_DIV_SCALE_F32 (VOP3B, flag to SDST), V_DIV_FMAS_F32 (reads VCC)
// and V_DIV_FIXUP_F32. Clamp and output modifiers on them are not translated.
KYTY_RECOMPILER_FUNC(Recompile_VDiv_F32_VdstVsrc0Vsrc1Vsrc2)
{
	const auto& inst      = code.GetInstructions().At(index);
	const auto  index_str = String8::FromPrintf("%u", index);
	const bool  scale     = inst.type == ShaderInstructionType::VDivScaleF32;
	if (inst.dst.clamp || !FloatOutputModifier(spirv, inst).IsEmpty())
	{
		return false;
	}
	const auto dst_value = operand_variable_to_str(inst.dst);
	if (!operand_is_variable(inst.dst) || dst_value.type != SpirvType::Float)
	{
		return false;
	}
	if (scale && (!operand_is_variable(inst.dst2) || operand_is_exec(inst.dst2) ||
	              operand_variable_to_str(inst.dst2, 0).type != SpirvType::Uint))
	{
		return false;
	}
	String8 loads;
	for (int operand = 0; operand < 3; operand++)
	{
		String8    load;
		const auto name = String8::FromPrintf("t%d_<index>", operand);
		if (!operand_load_float(spirv, inst.src[operand], name.c_str(), index_str, &load))
		{
			return false;
		}
		loads += load + String8::FromPrintf("\n%%dv_b%d_<index> = OpBitcast %%uint %%t%d_<index>\n", operand, operand);
	}
	String8 body;
	switch (inst.type)
	{
		case ShaderInstructionType::VDivScaleF32:
			body = String8(kDivScaleF32).ReplaceStr("<normalize1>", DivNormalizedMagnitude("1")).ReplaceStr("<normalize2>", DivNormalizedMagnitude("2"));
			break;
		case ShaderInstructionType::VDivFmasF32: body = kDivFmasF32; break;
		case ShaderInstructionType::VDivFixupF32: body = kDivFixupF32; break;
		default: return false;
	}
	String8 flag_store;
	if (scale)
	{
		// Like a carry-out: an inactive lane writes 0 to the mask.
		flag_store = String8("%dv_flag_out_<index> = OpSelect %uint %exec_lo_b_<index> %dv_flag_<index> %uint_0\n"
		                     "OpStore %<flag> %dv_flag_out_<index>\n")
		                 .ReplaceStr("<flag>", operand_variable_to_str(inst.dst2, 0).value);
		if (inst.dst2.size == 2 && !spirv->NativeWave32())
		{
			flag_store += String8("OpStore %<flag_hi> %uint_0\n").ReplaceStr("<flag_hi>", operand_variable_to_str(inst.dst2, 1).value);
		}
	}
	*dst_source += String8(R"(
<loads>
<body>
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_hi_u_<index> = OpLoad %uint %exec_hi ; unused
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %exec_keep_<index> = OpLoad %float %<dst>
        %exec_val_<index> = OpSelect %float %exec_lo_b_<index> %t_<index> %exec_keep_<index>
               OpStore %<dst> %exec_val_<index>
<flag_store>
)")
	                   .ReplaceStr("<loads>", loads)
	                   .ReplaceStr("<body>", body)
	                   .ReplaceStr("<flag_store>", flag_store)
	                   .ReplaceStr("<dst>", dst_value.value)
	                   .ReplaceStr("<index>", index_str);
	return true;
}

KYTY_RECOMPILER_FUNC(Recompile_VDot2cF32F16_VdstVsrc0Vsrc1Vsrc2)
{
	const auto& inst = code.GetInstructions().At(index);

	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }
	for (int source = 0; source < 3; ++source)
	{
		if (inst.src[source].negate || inst.src[source].absolute || inst.src[source].swizzle != 6u) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: inst.src[source].negate || inst.src[source].absolute || inst.src[source].swizzle != 6u condition ignored (continuing)\n"); }
	}

	const auto dst_value = operand_variable_to_str(inst.dst);
	if (dst_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value.type != SpirvType::Float condition ignored (continuing)\n"); }

	const String8 index_str = String8::FromPrintf("%u", index);
	String8       load0;
	String8       load1;
	String8       load2;
	if (!operand_load_int(spirv, inst.src[0], "t0_<index>", index_str, &load0) ||
	    !operand_load_int(spirv, inst.src[1], "t1_<index>", index_str, &load1) ||
	    !operand_load_float(spirv, inst.src[2], "t2_<index>", index_str, &load2))
	{
		return false;
	}

	static const char* text = R"(
              <load0>
              <load1>
              <load2>
        %u0_<index> = OpBitcast %uint %t0_<index>
        %u1_<index> = OpBitcast %uint %t1_<index>
        %h0_<index> = OpExtInst %v2float %GLSL_std_450 UnpackHalf2x16 %u0_<index>
        %h1_<index> = OpExtInst %v2float %GLSL_std_450 UnpackHalf2x16 %u1_<index>
        %h00_<index> = OpCompositeExtract %float %h0_<index> 0
        %h01_<index> = OpCompositeExtract %float %h0_<index> 1
        %h10_<index> = OpCompositeExtract %float %h1_<index> 0
        %h11_<index> = OpCompositeExtract %float %h1_<index> 1
        %p0_<index> = OpFMul %float %h00_<index> %h10_<index>
        %p1_<index> = OpFMul %float %h01_<index> %h11_<index>
        %sum_<index> = OpFAdd %float %p0_<index> %p1_<index>
        %t_<index> = OpFAdd %float %sum_<index> %t2_<index>
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %exec_keep_<index> = OpLoad %float %<dst>
               OpStore %<dst> %t_<index>
              <multiply>
              <clamp>
        %exec_new_<index> = OpLoad %float %<dst>
        %exec_val_<index> = OpSelect %float %exec_lo_b_<index> %exec_new_<index> %exec_keep_<index>
               OpStore %<dst> %exec_val_<index>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<dst>", dst_value.value)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<load2>", load2)
	                   .ReplaceStr("<multiply>", FloatOutputModifier(spirv, inst))
	                   .ReplaceStr("<clamp>", FloatClampModifier(spirv, inst.dst.clamp))
	                   .ReplaceStr("<index>", index_str);

	return true;
}

KYTY_RECOMPILER_FUNC(Recompile_VDot4cI32I8_VdstVsrc0Vsrc1Vsrc2)
{
	const auto& inst = code.GetInstructions().At(index);

	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }
	// OMOD and CLAMP apply to floating-point results only (ISA 6.2); an
	// integer operation ignores these VOP3 encoding bits.
	for (int source = 0; source < 3; ++source)
	{
		if (inst.src[source].negate || inst.src[source].absolute || inst.src[source].swizzle != 6u) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: inst.src[source].negate || inst.src[source].absolute || inst.src[source].swizzle != 6u condition ignored (continuing)\n"); }
	}

	const auto dst_value = operand_variable_to_str(inst.dst);
	if (dst_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value.type != SpirvType::Float condition ignored (continuing)\n"); }

	const String8 index_str = String8::FromPrintf("%u", index);
	String8       load0;
	String8       load1;
	String8       load2;
	if (!operand_load_int(spirv, inst.src[0], "t0_<index>", index_str, &load0) ||
	    !operand_load_int(spirv, inst.src[1], "t1_<index>", index_str, &load1) ||
	    !operand_load_int(spirv, inst.src[2], "t2_<index>", index_str, &load2))
	{
		return false;
	}

	static const char* text = R"(
              <load0>
              <load1>
              <load2>
        %i00_<index> = OpBitFieldSExtract %int %t0_<index> %int_0 %int_8
        %i01_<index> = OpBitFieldSExtract %int %t0_<index> %int_8 %int_8
        %i02_<index> = OpBitFieldSExtract %int %t0_<index> %int_16 %int_8
        %i03_<index> = OpBitFieldSExtract %int %t0_<index> %int_24 %int_8
        %i10_<index> = OpBitFieldSExtract %int %t1_<index> %int_0 %int_8
        %i11_<index> = OpBitFieldSExtract %int %t1_<index> %int_8 %int_8
        %i12_<index> = OpBitFieldSExtract %int %t1_<index> %int_16 %int_8
        %i13_<index> = OpBitFieldSExtract %int %t1_<index> %int_24 %int_8
        %p0_<index> = OpIMul %int %i00_<index> %i10_<index>
        %p1_<index> = OpIMul %int %i01_<index> %i11_<index>
        %p2_<index> = OpIMul %int %i02_<index> %i12_<index>
        %p3_<index> = OpIMul %int %i03_<index> %i13_<index>
        %s0_<index> = OpIAdd %int %p0_<index> %p1_<index>
        %s1_<index> = OpIAdd %int %p2_<index> %p3_<index>
        %sum_<index> = OpIAdd %int %s0_<index> %s1_<index>
        %t_<index> = OpIAdd %int %sum_<index> %t2_<index>
        %tf_<index> = OpBitcast %float %t_<index>
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %exec_keep_<index> = OpLoad %float %<dst>
               OpStore %<dst> %tf_<index>
        %exec_new_<index> = OpLoad %float %<dst>
        %exec_val_<index> = OpSelect %float %exec_lo_b_<index> %exec_new_<index> %exec_keep_<index>
               OpStore %<dst> %exec_val_<index>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<dst>", dst_value.value)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<load2>", load2)
	                   .ReplaceStr("<index>", index_str);

	return true;
}

// v_cubetc_f32 calculates the T coordinate for cube-map lookup. The major
// axis selection and signs follow the GCN cube-coordinate contract; it is not
// interchangeable with a plain component move.
KYTY_RECOMPILER_FUNC(Recompile_VCubetcF32_VdstVsrc0Vsrc1Vsrc2)
{
	const auto& inst = code.GetInstructions().At(index);
	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }

	const auto dst_value = operand_variable_to_str(inst.dst);
	if (dst_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value.type != SpirvType::Float condition ignored (continuing)\n"); }

	const String8 index_str = String8::FromPrintf("%u", index);
	String8       load0;
	String8       load1;
	String8       load2;
	if (!operand_load_float(spirv, inst.src[0], "t0_<index>", index_str, &load0) ||
	    !operand_load_float(spirv, inst.src[1], "t1_<index>", index_str, &load1) ||
	    !operand_load_float(spirv, inst.src[2], "t2_<index>", index_str, &load2))
	{
		return false;
	}

	static const char* text = R"(
              <load0>
              <load1>
              <load2>
        %abs0_<index> = OpExtInst %float %GLSL_std_450 FAbs %t0_<index>
        %abs1_<index> = OpExtInst %float %GLSL_std_450 FAbs %t1_<index>
        %abs2_<index> = OpExtInst %float %GLSL_std_450 FAbs %t2_<index>
      %maxxy_<index> = OpExtInst %float %GLSL_std_450 FMax %abs0_<index> %abs1_<index>
       %zmax_<index> = OpFOrdGreaterThanEqual %bool %abs2_<index> %maxxy_<index>
        %yge_<index> = OpFOrdGreaterThanEqual %bool %abs1_<index> %abs0_<index>
       %notz_<index> = OpLogicalNot %bool %zmax_<index>
       %ymax_<index> = OpLogicalAnd %bool %notz_<index> %yge_<index>
       %yneg_<index> = OpFOrdLessThan %bool %t1_<index> %float_0_000000
       %neg2_<index> = OpFNegate %float %t2_<index>
        %yt_<index> = OpSelect %float %yneg_<index> %neg2_<index> %t2_<index>
       %neg1_<index> = OpFNegate %float %t1_<index>
         %t_<index> = OpSelect %float %ymax_<index> %yt_<index> %neg1_<index>
  %exec_lo_u_<index> = OpLoad %uint %exec_lo
  %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
    %dst_old_<index> = OpLoad %float %<dst>
        %dst_<index> = OpSelect %float %exec_lo_b_<index> %t_<index> %dst_old_<index>
               OpStore %<dst> %dst_<index>
)";
	*dst_source += String8(text).ReplaceStr("<load0>", load0).ReplaceStr("<load1>", load1).ReplaceStr("<load2>", load2)
	                   .ReplaceStr("<dst>", dst_value.value).ReplaceStr("<index>", index_str);
	return true;
}

// v_cubesc_f32 calculates the cube-map S coordinate from the dominant axis.
KYTY_RECOMPILER_FUNC(Recompile_VCubescF32_VdstVsrc0Vsrc1Vsrc2)
{
	const auto& inst = code.GetInstructions().At(index);
	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }
	const auto dst_value = operand_variable_to_str(inst.dst);
	if (dst_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value.type != SpirvType::Float condition ignored (continuing)\n"); }

	const String8 index_str = String8::FromPrintf("%u", index);
	String8 load0;
	String8 load1;
	String8 load2;
	if (!operand_load_float(spirv, inst.src[0], "t0_<index>", index_str, &load0) ||
	    !operand_load_float(spirv, inst.src[1], "t1_<index>", index_str, &load1) ||
	    !operand_load_float(spirv, inst.src[2], "t2_<index>", index_str, &load2))
	{
		return false;
	}

	static const char* text = R"(
              <load0>
              <load1>
              <load2>
        %abs0_<index> = OpExtInst %float %GLSL_std_450 FAbs %t0_<index>
        %abs1_<index> = OpExtInst %float %GLSL_std_450 FAbs %t1_<index>
        %abs2_<index> = OpExtInst %float %GLSL_std_450 FAbs %t2_<index>
      %maxxy_<index> = OpExtInst %float %GLSL_std_450 FMax %abs0_<index> %abs1_<index>
       %zmax_<index> = OpFOrdGreaterThanEqual %bool %abs2_<index> %maxxy_<index>
        %yge_<index> = OpFOrdGreaterThanEqual %bool %abs1_<index> %abs0_<index>
       %notz_<index> = OpLogicalNot %bool %zmax_<index>
       %ymax_<index> = OpLogicalAnd %bool %notz_<index> %yge_<index>
       %zneg_<index> = OpFOrdLessThan %bool %t2_<index> %float_0_000000
       %xneg_<index> = OpFOrdLessThan %bool %t0_<index> %float_0_000000
       %neg0_<index> = OpFNegate %float %t0_<index>
       %neg2_<index> = OpFNegate %float %t2_<index>
      %zcase_<index> = OpSelect %float %zneg_<index> %neg0_<index> %t0_<index>
      %xcase_<index> = OpSelect %float %xneg_<index> %t2_<index> %neg2_<index>
       %nonz_<index> = OpSelect %float %ymax_<index> %t0_<index> %xcase_<index>
         %t_<index> = OpSelect %float %zmax_<index> %zcase_<index> %nonz_<index>
  %exec_lo_u_<index> = OpLoad %uint %exec_lo
  %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
    %dst_old_<index> = OpLoad %float %<dst>
        %dst_<index> = OpSelect %float %exec_lo_b_<index> %t_<index> %dst_old_<index>
               OpStore %<dst> %dst_<index>
)";
	*dst_source += String8(text).ReplaceStr("<load0>", load0).ReplaceStr("<load1>", load1).ReplaceStr("<load2>", load2)
	                   .ReplaceStr("<dst>", dst_value.value).ReplaceStr("<index>", index_str);
	return true;
}

// v_cubeid_f32 selects the cube face (±X, ±Y, ±Z) using the same dominant
// axis ordering as the coordinate transforms.
KYTY_RECOMPILER_FUNC(Recompile_VCubeIdF32_VdstVsrc0Vsrc1Vsrc2)
{
	const auto& inst = code.GetInstructions().At(index);
	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }
	const auto dst_value = operand_variable_to_str(inst.dst);
	if (dst_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value.type != SpirvType::Float condition ignored (continuing)\n"); }
	const String8 index_str = String8::FromPrintf("%u", index);
	String8 load0;
	String8 load1;
	String8 load2;
	if (!operand_load_float(spirv, inst.src[0], "t0_<index>", index_str, &load0) ||
	    !operand_load_float(spirv, inst.src[1], "t1_<index>", index_str, &load1) ||
	    !operand_load_float(spirv, inst.src[2], "t2_<index>", index_str, &load2))
	{
		return false;
	}
	static const char* text = R"(
              <load0>
              <load1>
              <load2>
        %abs0_<index> = OpExtInst %float %GLSL_std_450 FAbs %t0_<index>
        %abs1_<index> = OpExtInst %float %GLSL_std_450 FAbs %t1_<index>
        %abs2_<index> = OpExtInst %float %GLSL_std_450 FAbs %t2_<index>
      %maxxy_<index> = OpExtInst %float %GLSL_std_450 FMax %abs0_<index> %abs1_<index>
       %zmax_<index> = OpFOrdGreaterThanEqual %bool %abs2_<index> %maxxy_<index>
        %yge_<index> = OpFOrdGreaterThanEqual %bool %abs1_<index> %abs0_<index>
       %zneg_<index> = OpFOrdLessThan %bool %t2_<index> %float_0_000000
       %yneg_<index> = OpFOrdLessThan %bool %t1_<index> %float_0_000000
       %xneg_<index> = OpFOrdLessThan %bool %t0_<index> %float_0_000000
      %zcase_<index> = OpSelect %float %zneg_<index> %float_5_000000 %float_4_000000
      %ycase_<index> = OpSelect %float %yneg_<index> %float_3_000000 %float_2_000000
      %xcase_<index> = OpSelect %float %xneg_<index> %float_1_000000 %float_0_000000
     %xycase_<index> = OpSelect %float %yge_<index> %ycase_<index> %xcase_<index>
         %t_<index> = OpSelect %float %zmax_<index> %zcase_<index> %xycase_<index>
  %exec_lo_u_<index> = OpLoad %uint %exec_lo
  %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
    %dst_old_<index> = OpLoad %float %<dst>
        %dst_<index> = OpSelect %float %exec_lo_b_<index> %t_<index> %dst_old_<index>
               OpStore %<dst> %dst_<index>
)";
	*dst_source += String8(text).ReplaceStr("<load0>", load0).ReplaceStr("<load1>", load1).ReplaceStr("<load2>", load2)
	                   .ReplaceStr("<dst>", dst_value.value).ReplaceStr("<index>", index_str);
	return true;
}

// v_cubema_f32 returns 2.0 times the signed major axis, using the same
// dominant-axis order as v_cubeid / v_cubesc / v_cubetc.
KYTY_RECOMPILER_FUNC(Recompile_VCubeMaF32_VdstVsrc0Vsrc1Vsrc2)
{
	const auto& inst = code.GetInstructions().At(index);
	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }

	const auto dst_value = operand_variable_to_str(inst.dst);
	if (dst_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value.type != SpirvType::Float condition ignored (continuing)\n"); }

	const String8 index_str = String8::FromPrintf("%u", index);
	String8       load0;
	String8       load1;
	String8       load2;
	if (!operand_load_float(spirv, inst.src[0], "t0_<index>", index_str, &load0) ||
	    !operand_load_float(spirv, inst.src[1], "t1_<index>", index_str, &load1) ||
	    !operand_load_float(spirv, inst.src[2], "t2_<index>", index_str, &load2))
	{
		return false;
	}

	static const char* text = R"(
              <load0>
              <load1>
              <load2>
        %abs0_<index> = OpExtInst %float %GLSL_std_450 FAbs %t0_<index>
        %abs1_<index> = OpExtInst %float %GLSL_std_450 FAbs %t1_<index>
        %abs2_<index> = OpExtInst %float %GLSL_std_450 FAbs %t2_<index>
      %maxxy_<index> = OpExtInst %float %GLSL_std_450 FMax %abs0_<index> %abs1_<index>
       %zmax_<index> = OpFOrdGreaterThanEqual %bool %abs2_<index> %maxxy_<index>
        %yge_<index> = OpFOrdGreaterThanEqual %bool %abs1_<index> %abs0_<index>
       %xyaxis_<index> = OpSelect %float %yge_<index> %t1_<index> %t0_<index>
       %axis_<index> = OpSelect %float %zmax_<index> %t2_<index> %xyaxis_<index>
         %t_<index> = OpFMul %float %float_2_000000 %axis_<index>
  %exec_lo_u_<index> = OpLoad %uint %exec_lo
  %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
    %dst_old_<index> = OpLoad %float %<dst>
        %dst_<index> = OpSelect %float %exec_lo_b_<index> %t_<index> %dst_old_<index>
               OpStore %<dst> %dst_<index>
)";
	*dst_source += String8(text).ReplaceStr("<load0>", load0).ReplaceStr("<load1>", load1).ReplaceStr("<load2>", load2)
	                   .ReplaceStr("<dst>", dst_value.value).ReplaceStr("<index>", index_str);
	return true;
}

// Numeric counting uses the same logical-lane contract in every native-wave stage. A vertex
// stage counts lanes only as a fused NGG front whose proof maps one guest wave to one host subgroup.
static bool MbcntStageAdmitted(const ShaderCode& code, Spirv* spirv)
{
	if (code.GetType() == ShaderType::Pixel || code.GetType() == ShaderType::Compute)
	{
		return true;
	}
	const auto* vs = spirv->GetVsInputInfo();
	return code.GetType() == ShaderType::Vertex && vs != nullptr && vs->gs_prolog &&
	       vs->native_wave.proof == ShaderNativeWaveProof::LaneLocal;
}

static bool RecompileNativeMbcnt(const ShaderCode& code, uint32_t index, bool low_half, Spirv* spirv, String8* dst_source)
{
	const auto& inst = code.GetInstructions().At(index);
	EXIT_IF(spirv == nullptr || dst_source == nullptr);
	if (inst.dst.type != ShaderOperandType::Vgpr || inst.dst.size != 1 || !operand_is_variable(inst.dst) || inst.dst.clamp ||
	    inst.dst.multiplier != 1.0f)
	{
		return false;
	}

	const auto dst_value = operand_variable_to_str(inst.dst);
	if (dst_value.type != SpirvType::Float)
	{
		return false;
	}

	const String8 index_str = String8::FromPrintf("%u", index);
	String8       mask_load;
	String8       accumulator_load;
	// A count of the launch EXEC in a partially populated wave counts its valid pixels; helpers hold EXEC
	// bits in the numeric word only as members of the launched quads.
	const bool launch_count = code.GetType() == ShaderType::Pixel && spirv->UsesFragmentPartialWave() &&
	                          ShaderCountsLaunchExec(code, index, ShaderLaunchExecEnd(code));
	if (launch_count)
	{
		mask_load = spirv->NativeValidPixelBallot("mbcnt_valid_<index>") +
		            String8::FromPrintf("%%mbcnt_mask_<index> = OpCompositeExtract %%uint %%mbcnt_valid_<index> %d\n", low_half ? 0 : 1);
	}
	if ((!launch_count && !operand_load_uint(spirv, inst.src[0], "mbcnt_mask_<index>", index_str, &mask_load)) ||
	    !operand_load_uint(spirv, inst.src[1], "mbcnt_acc_<index>", index_str, &accumulator_load))
	{
		return false;
	}

	// S0 is this invocation's numeric word, even when it names EXEC/VCC.
	// Peer values and host participation never contribute to its population
	// count. Native admission maps subgroup position to the logical guest lane.
	static const char* text = R"(
        <mask_load>
        <accumulator_load>
        %mbcnt_lane_<index> = OpLoad %uint %gl_SubgroupInvocationID
        <count>
        %mbcnt_prefix_<index> = OpBitFieldInsert %uint %uint_0 %uint_0xffffffff %uint_0 %mbcnt_count_<index>
        %mbcnt_masked_<index> = OpBitwiseAnd %uint %mbcnt_mask_<index> %mbcnt_prefix_<index>
        %mbcnt_popcount_<index> = OpBitCount %uint %mbcnt_masked_<index>
        %mbcnt_result_<index> = OpIAdd %uint %mbcnt_acc_<index> %mbcnt_popcount_<index>
        %mbcnt_exec_word_lo_<index> = OpLoad %uint %exec_lo
        %mbcnt_exec_active_<index> = OpINotEqual %bool %mbcnt_exec_word_lo_<index> %uint_0
        %mbcnt_old_float_<index> = OpLoad %float %<dst>
        %mbcnt_old_<index> = OpBitcast %uint %mbcnt_old_float_<index>
        %mbcnt_value_<index> = OpSelect %uint %mbcnt_exec_active_<index> %mbcnt_result_<index> %mbcnt_old_<index>
        %mbcnt_value_float_<index> = OpBitcast %float %mbcnt_value_<index>
               OpStore %<dst> %mbcnt_value_float_<index>
    )";

	const String8 count = low_half ? String8("%mbcnt_count_<index> = OpExtInst %uint %GLSL_std_450 UMin %mbcnt_lane_<index> %uint_32")
	    : String8("%mbcnt_lane_offset_<index> = OpISub %uint %mbcnt_lane_<index> %uint_32\n"
	              "%mbcnt_upper_<index> = OpUGreaterThanEqual %bool %mbcnt_lane_<index> %uint_32\n"
	              "%mbcnt_high_count_<index> = OpSelect %uint %mbcnt_upper_<index> %mbcnt_lane_offset_<index> %uint_0\n"
	              "%mbcnt_count_<index> = OpExtInst %uint %GLSL_std_450 UMin %mbcnt_high_count_<index> %uint_32");
	*dst_source += String8(text)
	                   .ReplaceStr("<count>", count)
	                   .ReplaceStr("<mask_load>", mask_load)
	                   .ReplaceStr("<accumulator_load>", accumulator_load)
	                   .ReplaceStr("<dst>", dst_value.value)
	                   .ReplaceStr("<index>", index_str);
	return true;
}

KYTY_RECOMPILER_FUNC(Recompile_VMbcntHiU32B32_SVdstSVsrc0SVsrc1)
{
	if (!MbcntStageAdmitted(code, spirv))
	{
		return false;
	}
	return RecompileNativeMbcnt(code, index, false, spirv, dst_source);
}

KYTY_RECOMPILER_FUNC(Recompile_VMbcntLoU32B32_SVdstSVsrc0SVsrc1)
{
	if (!MbcntStageAdmitted(code, spirv))
	{
		return false;
	}
	return RecompileNativeMbcnt(code, index, true, spirv, dst_source);
}

/* XXX: Bfrev, Not */
KYTY_RECOMPILER_FUNC(Recompile_V_XXX_B32_SVdstSVsrc0)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }

	auto dst_value = operand_variable_to_str(inst.dst);

	if (dst_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value.type != SpirvType::Float condition ignored (continuing)\n"); }

	String8 load0;

	if (!operand_load_uint(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}

	// TODO() check VSKIP

	static const char* text = R"(
              <load0>
              <param0>
              %tf_<index> = OpBitcast %float %t_<index>
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_hi_u_<index> = OpLoad %uint %exec_hi ; unused
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %tdst_<index> = OpLoad %float %<dst>
        %tval_<index> = OpSelect %float %exec_lo_b_<index> %tf_<index> %tdst_<index>
               OpStore %<dst> %tval_<index>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<dst>", dst_value.value)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<param0>", param[0])
	                   .ReplaceStr("<index>", index_str);

	return true;
}

KYTY_RECOMPILER_FUNC(Recompile_VNop)
{
	return true;
}

// v_readfirstlane_b32: SGPR := VGPR[first guest-EXEC-active lane].
// Guest EXEC is a packed architectural mask, independent of host participation.
KYTY_RECOMPILER_FUNC(Recompile_VReadfirstlaneB32_SVdstSVsrc0)
{
	const auto& inst = code.GetInstructions().At(index);

	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }
	if (inst.src_num < 1) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: inst.src_num < 1 condition ignored (continuing)\n"); }

	const auto dst_value = operand_variable_to_str(inst.dst);
	if (dst_value.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value.type != SpirvType::Uint condition ignored (continuing)\n"); }

	String8 index_str = String8::FromPrintf("%u", index);
	String8 load0;
	if (!operand_load_uint(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}
	if (ShaderReadfirstlaneCanUseUniformCopy(code, index))
	{
		static const char* uniform_text = R"(
        <load0>
               OpStore %<dst> %t0_<index>
)";
		*dst_source += String8(uniform_text)
		                   .ReplaceStr("<load0>", load0)
		                   .ReplaceStr("<dst>", dst_value.value)
		                   .ReplaceStr("<index>", index_str);
		return true;
	}

	// Both scalar and vector producers commit packed words. Do not ballot host
	// activity here: that would silently drop scalar-written upper-half bits.
	// Seed empty words before FindILsb; empty EXEC selects architectural lane 0.
	static const char* text = R"(
        <load0>
        %rfl_exec_lo_<index> = OpLoad %uint %packed_exec_lo
        %rfl_exec_hi_<index> = <high_word>
        %rfl_has_low_<index> = OpINotEqual %bool %rfl_exec_lo_<index> %uint_0
        %rfl_has_high_<index> = OpINotEqual %bool %rfl_exec_hi_<index> %uint_0
        %rfl_safe_low_<index> = OpSelect %uint %rfl_has_low_<index> %rfl_exec_lo_<index> %uint_1
        %rfl_safe_high_<index> = OpSelect %uint %rfl_has_high_<index> %rfl_exec_hi_<index> %uint_1
        %rfl_first_low_<index> = OpExtInst %uint %GLSL_std_450 FindILsb %rfl_safe_low_<index>
        %rfl_first_high_<index> = OpExtInst %uint %GLSL_std_450 FindILsb %rfl_safe_high_<index>
        %rfl_high_lane_<index> = OpIAdd %uint %rfl_first_high_<index> %uint_32
        %rfl_high_or_zero_<index> = OpSelect %uint %rfl_has_high_<index> %rfl_high_lane_<index> %uint_0
        %rfl_lane_sel_<index> = OpSelect %uint %rfl_has_low_<index> %rfl_first_low_<index> %rfl_high_or_zero_<index>
        <exchange>
               OpStore %<dst> %rfl_value_<index>
)";
	String8 exchange = "%rfl_value_<index> = OpGroupNonUniformBroadcast %uint %uint_3 %t0_<index> %rfl_lane_sel_<index>";
	if (spirv->UsesSplitComputeWave())
	{
		exchange = "%rfl_value_<index> = OpFunctionCall %uint %split_read %t0_<index> %rfl_lane_sel_<index>";
	} else if (spirv->GetCode().GetType() == ShaderType::Pixel)
	{
		// If the first guest lane is a Vulkan helper, first gather its value
		// into the other quad members. Broadcast from a participating member of
		// that quad rather than asking a general collective to fetch a helper.
		exchange = R"(
%rfl_quad_index_<index> = OpBitwiseAnd %uint %rfl_lane_sel_<index> %uint_3
%rfl_q0_<index> = OpGroupNonUniformQuadBroadcast %uint %uint_3 %t0_<index> %uint_0
%rfl_q1_<index> = OpGroupNonUniformQuadBroadcast %uint %uint_3 %t0_<index> %uint_1
%rfl_q2_<index> = OpGroupNonUniformQuadBroadcast %uint %uint_3 %t0_<index> %uint_2
%rfl_q3_<index> = OpGroupNonUniformQuadBroadcast %uint %uint_3 %t0_<index> %uint_3
%rfl_is0_<index> = OpIEqual %bool %rfl_quad_index_<index> %uint_0
%rfl_is1_<index> = OpIEqual %bool %rfl_quad_index_<index> %uint_1
%rfl_is2_<index> = OpIEqual %bool %rfl_quad_index_<index> %uint_2
%rfl_pick23_<index> = OpSelect %uint %rfl_is2_<index> %rfl_q2_<index> %rfl_q3_<index>
%rfl_pick123_<index> = OpSelect %uint %rfl_is1_<index> %rfl_q1_<index> %rfl_pick23_<index>
%rfl_quad_value_<index> = OpSelect %uint %rfl_is0_<index> %rfl_q0_<index> %rfl_pick123_<index>
%rfl_native_lane_<index> = OpLoad %uint %gl_SubgroupInvocationID
%rfl_native_quad_<index> = OpShiftRightLogical %uint %rfl_native_lane_<index> %uint_2
%rfl_target_quad_<index> = OpShiftRightLogical %uint %rfl_lane_sel_<index> %uint_2
%rfl_in_quad_<index> = OpIEqual %bool %rfl_native_quad_<index> %rfl_target_quad_<index>
%rfl_members_<index> = OpGroupNonUniformBallot %v4uint %uint_3 %rfl_in_quad_<index>
%rfl_representative_<index> = OpGroupNonUniformBallotFindLSB %uint %uint_3 %rfl_members_<index>
%rfl_broadcast_<index> = OpGroupNonUniformBroadcast %uint %uint_3 %rfl_quad_value_<index> %rfl_representative_<index>
)";
		exchange += spirv->NativeQuadUniform("rfl_broadcast_<index>", "uint", "rfl_value_<index>");
	}

	*dst_source += String8(text)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<high_word>", spirv->NativeWave32() ? "OpCopyObject %uint %uint_0" : "OpLoad %uint %packed_exec_hi")
	                   .ReplaceStr("<exchange>", exchange)
	                   .ReplaceStr("<dst>", dst_value.value)
	                   .ReplaceStr("<index>", index_str);

	return true;
}

// The SPIR-V subgroup reduction of each op, by its name after OpGroupNonUniform.
static const char* SubgroupReduction(ShaderLaneReductionOp op)
{
	switch (op)
	{
		case ShaderLaneReductionOp::Or: return "BitwiseOr";
		case ShaderLaneReductionOp::And: return "BitwiseAnd";
		case ShaderLaneReductionOp::UMin: return "UMin";
		case ShaderLaneReductionOp::UMax: return "UMax";
		case ShaderLaneReductionOp::SMin: return "SMin";
		case ShaderLaneReductionOp::SMax: return "SMax";
		case ShaderLaneReductionOp::MaxF32: return "FMax";
		default: EXIT("unknown lane reduction subgroup op\n"); return "";
	}
}

// A V_READLANE_B32 of a proven whole-wave reduction: the seed folded over the invocations whose guest lane is
// in `lanes`. The seed register still holds the seed, since the network steps were not emitted. Lanes the
// subgroup does not hold contribute the identity, as absent guest lanes do; in a pixel program the quad transfer
// gives helpers, which a general collective may leave undefined, their quad's result.
static bool RecompileLaneReductionRead(uint32_t index, const ShaderLaneReduction& reduction, uint64_t lanes,
                                       const String8& dst, String8* dst_source, Spirv* spirv)
{
	ShaderOperand seed;
	seed.type        = ShaderOperandType::Vgpr;
	seed.register_id = reduction.seed;
	seed.size        = 1;
	const String8 index_str = String8::FromPrintf("%u", index);
	String8       load_seed;
	if (!operand_load_uint(spirv, seed, "lr_seed_<index>", index_str, &load_seed)) { return false; }
	static const char* text = R"(
        <load_seed>
        %lr_lane_<index> = OpLoad %uint %gl_SubgroupInvocationID
        %lr_upper_<index> = OpUGreaterThanEqual %bool %lr_lane_<index> %uint_32
        %lr_word_<index> = OpSelect %uint %lr_upper_<index> %<high> %<low>
        %lr_shift_<index> = OpBitwiseAnd %uint %lr_lane_<index> %uint_31
        %lr_shifted_<index> = OpShiftRightLogical %uint %lr_word_<index> %lr_shift_<index>
        %lr_bit_<index> = OpBitwiseAnd %uint %lr_shifted_<index> %uint_1
        %lr_member_<index> = OpINotEqual %bool %lr_bit_<index> %uint_0
)";
	// An integer fold reduces the seeds of its members, and the other lanes contribute the identity of the op. The
	// signed folds reduce the same bits as int.
	static const char* unsigned_text = R"(
        %lr_part_<index> = OpSelect %uint %lr_member_<index> %lr_seed_<index> %<identity>
        %lr_raw_<index> = OpGroupNonUniform<reduce> %uint %uint_3 Reduce %lr_part_<index>
)";
	static const char* signed_text = R"(
        %lr_part_<index> = OpSelect %uint %lr_member_<index> %lr_seed_<index> %<identity>
        %lr_signed_<index> = OpBitcast %int %lr_part_<index>
        %lr_reduced_<index> = OpGroupNonUniform<reduce> %int %uint_3 Reduce %lr_signed_<index>
        %lr_raw_<index> = OpBitcast %uint %lr_reduced_<index>
)";
	// V_MAX_F32 returns the other operand of a quiet NaN; the subgroup maximum of a NaN is undefined.
	static const char* max_text = R"(
        %lr_value_<index> = OpBitcast %float %lr_seed_<index>
        %lr_identity_<index> = OpBitcast %float %<negative_infinity>
        %lr_nan_<index> = OpIsNan %bool %lr_value_<index>
        %lr_number_<index> = OpLogicalNot %bool %lr_nan_<index>
        %lr_take_<index> = OpLogicalAnd %bool %lr_member_<index> %lr_number_<index>
        %lr_part_<index> = OpSelect %float %lr_take_<index> %lr_value_<index> %lr_identity_<index>
        %lr_max_<index> = OpGroupNonUniformFMax %float %uint_3 Reduce %lr_part_<index>
        %lr_raw_<index> = OpBitcast %uint %lr_max_<index>
)";
	const bool signed_fold = reduction.op == ShaderLaneReductionOp::SMin || reduction.op == ShaderLaneReductionOp::SMax;
	const char* fold       = reduction.op == ShaderLaneReductionOp::MaxF32 ? max_text : (signed_fold ? signed_text : unsigned_text);
	*dst_source += (String8(text) + fold)
	                   .ReplaceStr("<load_seed>", load_seed)
	                   .ReplaceStr("<reduce>", String8(SubgroupReduction(reduction.op)))
	                   .ReplaceStr("<identity>", spirv->GetConstantUint(ShaderLaneReductionIdentity(reduction.op)))
	                   .ReplaceStr("<low>", spirv->GetConstantUint(static_cast<uint32_t>(lanes)))
	                   .ReplaceStr("<high>", spirv->GetConstantUint(static_cast<uint32_t>(lanes >> 32u)))
	                   .ReplaceStr("<negative_infinity>", spirv->GetConstantUint(0xff800000u))
	                   .ReplaceStr("<index>", index_str);
	*dst_source += spirv->GetCode().GetType() == ShaderType::Pixel
	                   ? spirv->NativeQuadUniform(String8("lr_raw_") + index_str, "uint", String8("lr_") + index_str)
					   : String8::FromPrintf("%%lr_%u = OpCopyObject %%uint %%lr_raw_%u\n", index, index);
	*dst_source += String8::FromPrintf("OpStore %%%s %%lr_%u\n", dst.c_str(), index);
	return true;
}

// A run of V_READLANE at one selector in a split wave (Spirv::SplitReadGroup): the head reads every member's source
// in one exchange and leaves word k in %split_read_word<k> until member k stores it at its own position.
static bool RecompileSplitReadGroup(const ShaderCode& code, uint32_t index, const std::vector<uint32_t>& group, const String8& dst,
                                    String8* dst_source, Spirv* spirv)
{
	const String8 index_str = String8::FromPrintf("%u", index);
	if (group[0] != index)
	{
		const auto slot = static_cast<uint32_t>(std::find(group.begin(), group.end(), index) - group.begin());
		EXIT_IF(slot == 0u || slot >= group.size());
		*dst_source += String8::FromPrintf("%%readlane_%u = OpLoad %%uint %%split_read_word%u\nOpStore %%%s %%readlane_%u\n", index, slot,
		                                   dst.c_str(), index);
		return true;
	}
	String8 text;
	String8 words;
	for (uint32_t slot = 0; slot < 4u; ++slot)
	{
		if (slot >= group.size())
		{
			words += " %split_c0";
			continue;
		}
		String8 load;
		if (!operand_load_uint(spirv, code.GetInstructions().At(group[slot]).src[0], String8::FromPrintf("rg%u_<index>", slot), index_str,
		                       &load))
		{
			return false;
		}
		text += load + "\n";
		words += String8::FromPrintf(" %%rg%u_<index>", slot);
	}
	String8 lane;
	if (!operand_load_uint(spirv, code.GetInstructions().At(index).src[1], "rgl_<index>", index_str, &lane))
	{
		return false;
	}
	text += lane + "\n%readgroup_<index> = OpFunctionCall %v4uint %split_read_group" + words + " %rgl_<index>\n" +
	        "%readlane_<index> = OpCompositeExtract %uint %readgroup_<index> 0\nOpStore %<dst> %readlane_<index>\n";
	for (uint32_t slot = 1; slot < group.size(); ++slot)
	{
		text += String8::FromPrintf("%%readgroup_<index>_%u = OpCompositeExtract %%uint %%readgroup_<index> %u\n"
		                            "OpStore %%split_read_word%u %%readgroup_<index>_%u\n",
		                            slot, slot, slot, slot);
	}
	*dst_source += text.ReplaceStr("<index>", index_str).ReplaceStr("<dst>", dst);
	return true;
}

// v_readlane_b32 ignores EXEC and reads the requested physical wave lane.
KYTY_RECOMPILER_FUNC(Recompile_VReadlaneB32_SVdstSVsrc0SVsrc1)
{
	const auto& inst = code.GetInstructions().At(index);

	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }
	// OMOD and CLAMP apply to floating-point results only (ISA 6.2); an
	// integer operation ignores these VOP3 encoding bits.

	const auto dst_value = operand_variable_to_str(inst.dst);
	if (dst_value.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value.type != SpirvType::Uint condition ignored (continuing)\n"); }

	uint64_t reduction_lanes = 0;
	if (const auto* reduction = spirv->LaneReductions().ReadAt(index, &reduction_lanes); reduction != nullptr)
	{
		return RecompileLaneReductionRead(index, *reduction, reduction_lanes, dst_value.value, dst_source, spirv);
	}

	int spill_register = 0;
	int spill_lane     = 0;
	if (IsStaticScalarSpillRead(inst, &spill_register, &spill_lane) &&
	    HasLiveScalarSpill(code, index, spill_register, spill_lane))
	{
		const String8 slot       = ScalarSpillSlotName(spill_register, spill_lane);
		const String8 index_str  = String8::FromPrintf("%u", index);
		static const char* text = R"(
        %readlane_spill_<index> = OpLoad %float %<slot>
        %readlane_value_<index> = OpBitcast %uint %readlane_spill_<index>
               OpStore %<dst> %readlane_value_<index>
)";
		*dst_source += String8(text)
		                   .ReplaceStr("<dst>", dst_value.value)
		                   .ReplaceStr("<slot>", slot)
		                   .ReplaceStr("<index>", index_str);
		return true;
	}
	if (IsStaticScalarSpillRead(inst, &spill_register, &spill_lane) &&
	    HasInvalidatedScalarSpill(code, index, spill_register, spill_lane))
	{
		return false;
	}
	if (const auto* group = spirv->SplitReadGroup(index); group != nullptr)
	{
		return RecompileSplitReadGroup(code, index, *group, dst_value.value, dst_source, spirv);
	}

	String8 index_str = String8::FromPrintf("%u", index);
	String8 load0;
	String8 load1;
	if (!operand_load_uint(spirv, inst.src[0], "t0_<index>", index_str, &load0) ||
	    !operand_load_uint(spirv, inst.src[1], "t1_<index>", index_str, &load1))
	{
		return false;
	}

	// On the wave tier the guest wave64 is a partially populated host subgroup:
	// a selector naming a lane the subgroup does not hold reads a ghost lane.
	// Those lanes only carry the proven neutral zero, so the read is exact. The
	// emitted select also keeps a 64-lane host correct: lanes inside the real
	// subgroup shuffle the live value, only ghosts read zero.
	if (spirv->UsesFragmentWaveTier())
	{
		const auto& source = inst.src[0];
		const auto& select = inst.src[1];
		const bool  scalar = select.type == ShaderOperandType::LiteralConstant ||
		                    select.type == ShaderOperandType::IntegerInlineConstant;
		const uint32_t lane = scalar ? select.constant.u : 0u;
		const bool     ghost = !scalar || lane >= 32u;
		if (ghost && ((scalar && lane >= 64u) || source.type != ShaderOperandType::Vgpr ||
		              !ShaderFragmentWaveGhostZero(code, index, source.register_id)))
		{
			return false;
		}
		if (!ghost)
		{
			static const char* scalar_text = R"(
        <load0>
        <load1>
        %readlane_<index> = OpGroupNonUniformShuffle %uint %uint_3 %t0_<index> %t1_<index>
               OpStore %<dst> %readlane_<index>
)";
			*dst_source += String8(scalar_text)
			                   .ReplaceStr("<load0>", load0)
			                   .ReplaceStr("<load1>", load1)
			                   .ReplaceStr("<dst>", dst_value.value)
			                   .ReplaceStr("<index>", index_str);
			return true;
		}
		static const char* tier_text = R"(
        <load0>
        <load1>
        %readlane_size_<index> = OpLoad %uint %gl_SubgroupSize
        %readlane_last_<index> = OpISub %uint %readlane_size_<index> %uint_1
         %readlane_sel_<index> = OpExtInst %uint %GLSL_std_450 UMin %t1_<index> %readlane_last_<index>
         %readlane_in_<index> = OpULessThan %bool %t1_<index> %readlane_size_<index>
        %readlane_val_<index> = OpGroupNonUniformShuffle %uint %uint_3 %t0_<index> %readlane_sel_<index>
        %readlane_<index> = OpSelect %uint %readlane_in_<index> %readlane_val_<index> %uint_0
               OpStore %<dst> %readlane_<index>
)";
		*dst_source += String8(tier_text)
		                   .ReplaceStr("<load0>", load0)
		                   .ReplaceStr("<load1>", load1)
		                   .ReplaceStr("<dst>", dst_value.value)
		                   .ReplaceStr("<index>", index_str);
		return true;
	}

	// The lane is S1 % the guest wave size (ISA 12.12), which the host subgroup matches here.
	static const char* text = R"(
        <load0>
        <load1>
        %readlane_sel_<index> = OpBitwiseAnd %uint %t1_<index> %<lane_mask>
        %readlane_<index> = OpGroupNonUniformShuffle %uint %uint_3 %t0_<index> %readlane_sel_<index>
               OpStore %<dst> %readlane_<index>
)";
	static const char* split_text = R"(
        <load0>
        <load1>
        %readlane_<index> = OpFunctionCall %uint %split_read %t0_<index> %t1_<index>
               OpStore %<dst> %readlane_<index>
)";

	*dst_source += String8(spirv->UsesSplitComputeWave() ? split_text : text)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<lane_mask>", spirv->GetConstantUint(spirv->NativeWave32() ? 31u : 63u))
	                   .ReplaceStr("<dst>", dst_value.value)
	                   .ReplaceStr("<index>", index_str);

	return true;
}

// v_permlane16_b32 gathers inside each 16-lane row and v_permlanex16_b32 swaps
// the row with its alternate (ISA 12.12). Admitted only inside a proven
// neutral region on the native wave tier: the nibble table picks a row lane,
// the shuffle follows it, and targets past the host subgroup (the ghost lanes
// of the guest wave64) read the proven zero. FI and BOUND_CTRL are irrelevant
// there: the region runs with full EXEC and every target stays inside a row.
// Split compute holds one guest lane per invocation, so PERMLANE follows a
// selector in guest lane space: inside one part it is a shuffle, and a target
// in another part (v_permlanex16 between 16-lane parts, any target of 8-lane
// parts) is read through %split_lane_read.
static bool RecompileSplitPermlane16(uint32_t index, const ShaderCode& code, String8* dst_source, Spirv* spirv, bool x16)
{
	const auto& inst = code.GetInstructions().At(index);
	if (!operand_is_variable(inst.dst) || inst.dst.type != ShaderOperandType::Vgpr || inst.src_num < 3 ||
	    inst.src[0].type != ShaderOperandType::Vgpr || inst.vop_sdwa)
	{
		return false;
	}
	const auto dst_value = operand_variable_to_str(inst.dst);
	const auto index_str = String8::FromPrintf("%u", index);
	String8    load0;
	String8    load1;
	String8    load2;
	if (!operand_load_uint(spirv, inst.src[0], "perm_src0_<index>", index_str, &load0) ||
	    !operand_load_uint(spirv, inst.src[1], "perm_src1_<index>", index_str, &load1) ||
	    !operand_load_uint(spirv, inst.src[2], "perm_src2_<index>", index_str, &load2))
	{
		return false;
	}
	static const char* text = R"(
        <load0>
        <load1>
        <load2>
          %perm_lane_<index> = OpLoad %uint %gl_SubgroupInvocationID
         %perm_local_<index> = OpBitwiseAnd %uint %perm_lane_<index> %uint_15
        %perm_second_<index> = OpUGreaterThanEqual %bool %perm_local_<index> %uint_8
         %perm_table_<index> = OpSelect %uint %perm_second_<index> %perm_src2_<index> %perm_src1_<index>
        %perm_nibble_<index> = OpBitwiseAnd %uint %perm_local_<index> %uint_7
         %perm_shift_<index> = OpShiftLeftLogical %uint %perm_nibble_<index> %uint_2
       %perm_shifted_<index> = OpShiftRightLogical %uint %perm_table_<index> %perm_shift_<index>
      %perm_selected_<index> = OpBitwiseAnd %uint %perm_shifted_<index> %uint_15
           %perm_row_<index> = OpBitwiseAnd %uint %perm_lane_<index> %split_c48
        %perm_row_in_<index> = OpBitwiseXor %uint %perm_row_<index> %uint_<row_xor>
        %perm_target_<index> = OpBitwiseOr %uint %perm_row_in_<index> %perm_selected_<index>
<exchange>          %perm_exec_<index> = OpLoad %uint %exec_lane_lo
         %perm_write_<index> = OpINotEqual %bool %perm_exec_<index> %uint_0
           %perm_old_<index> = OpLoad %float %<dst>
        %perm_old_u_<index> = OpBitcast %uint %perm_old_<index>
      %perm_result_<index> = OpSelect %uint %perm_write_<index> %dpp_perm_value_<index> %perm_old_u_<index>
     %perm_resultf_<index> = OpBitcast %float %perm_result_<index>
               OpStore %<dst> %perm_resultf_<index>
)";
	const uint32_t part_lanes = spirv->SplitWavePartLanes();
	const String8  exchange =
	    part_lanes < 32u && (x16 || part_lanes < 16u)
	        ? String8("%dpp_perm_value_<index> = OpFunctionCall %uint %split_lane_read %perm_src0_<index> %perm_target_<index>\n")
	        : String8("%perm_host_target_<index> = OpBitwiseAnd %uint %perm_target_<index> %split_lanes_mask\n"
	                  "%dpp_perm_value_<index> = OpGroupNonUniformShuffle %uint %uint_3 %perm_src0_<index> %perm_host_target_<index>\n");
	*dst_source += String8(text)
	                   .ReplaceStr("<exchange>", exchange)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<load2>", load2)
	                   .ReplaceStr("<dst>", dst_value.value)
	                   .ReplaceStr("<row_xor>", x16 ? "16" : "0")
	                   .ReplaceStr("<index>", index_str);
	return true;
}

// A native wave32 compute shader holds one guest lane per host invocation of a
// full 32-lane subgroup, so every target exists. A target lane outside EXEC reads
// zero unless OP_SEL[0] (FI) fetches it; rows never run past the wave, so
// BOUND_CTRL has nothing to bound.
static bool RecompileNativeComputePermlane16(uint32_t index, const ShaderCode& code, String8* dst_source, Spirv* spirv, bool x16)
{
	const auto& inst = code.GetInstructions().At(index);
	if (!operand_is_variable(inst.dst) || inst.dst.type != ShaderOperandType::Vgpr || inst.src_num < 3 ||
	    inst.src[0].type != ShaderOperandType::Vgpr || inst.vop3_omod != 0u || (inst.vop3_op_sel & ~3u) != 0u ||
	    inst.vop_sdwa || inst.dst.clamp || inst.dst.multiplier != 1.0f)
	{
		return false;
	}
	const auto index_str = String8::FromPrintf("%u", index);
	String8    load0;
	String8    load1;
	String8    load2;
	if (!operand_load_uint(spirv, inst.src[0], "perm_src0_<index>", index_str, &load0) ||
	    !operand_load_uint(spirv, inst.src[1], "perm_src1_<index>", index_str, &load1) ||
	    !operand_load_uint(spirv, inst.src[2], "perm_src2_<index>", index_str, &load2))
	{
		return false;
	}
	static const char* text = R"(
        <load0>
        <load1>
        <load2>
          %perm_lane_<index> = OpLoad %uint %gl_SubgroupInvocationID
         %perm_local_<index> = OpBitwiseAnd %uint %perm_lane_<index> %uint_15
        %perm_second_<index> = OpUGreaterThanEqual %bool %perm_local_<index> %uint_8
         %perm_table_<index> = OpSelect %uint %perm_second_<index> %perm_src2_<index> %perm_src1_<index>
        %perm_nibble_<index> = OpBitwiseAnd %uint %perm_local_<index> %uint_7
         %perm_shift_<index> = OpShiftLeftLogical %uint %perm_nibble_<index> %uint_2
       %perm_shifted_<index> = OpShiftRightLogical %uint %perm_table_<index> %perm_shift_<index>
      %perm_selected_<index> = OpBitwiseAnd %uint %perm_shifted_<index> %uint_15
           %perm_row_<index> = OpBitwiseAnd %uint %perm_lane_<index> %uint_16
        %perm_row_in_<index> = OpBitwiseXor %uint %perm_row_<index> %<row_xor>
        %perm_target_<index> = OpBitwiseOr %uint %perm_row_in_<index> %perm_selected_<index>
         %perm_fetch_<index> = OpGroupNonUniformShuffle %uint %uint_3 %perm_src0_<index> %perm_target_<index>
          %perm_exec_<index> = OpLoad %uint %exec_lane_lo
<inactive>         %perm_write_<index> = OpINotEqual %bool %perm_exec_<index> %uint_0
           %perm_old_<index> = OpLoad %float %<dst>
         %perm_old_u_<index> = OpBitcast %uint %perm_old_<index>
        %perm_result_<index> = OpSelect %uint %perm_write_<index> %perm_value_<index> %perm_old_u_<index>
       %perm_result_f_<index> = OpBitcast %float %perm_result_<index>
               OpStore %<dst> %perm_result_f_<index>
)";
	const String8 inactive = (inst.vop3_op_sel & 1u) != 0u ? String8("%perm_value_<index> = OpCopyObject %uint %perm_fetch_<index>\n")
	                                                       : String8("%perm_live_<index> = OpGroupNonUniformShuffle %uint %uint_3 %perm_exec_<index> %perm_target_<index>\n"
	                                                                 "%perm_live_b_<index> = OpINotEqual %bool %perm_live_<index> %uint_0\n"
	                                                                 "%perm_value_<index> = OpSelect %uint %perm_live_b_<index> %perm_fetch_<index> %uint_0\n");
	*dst_source += String8(text)
	                   .ReplaceStr("<inactive>", inactive)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<load2>", load2)
	                   .ReplaceStr("<dst>", operand_variable_to_str(inst.dst).value)
	                   .ReplaceStr("<row_xor>", x16 ? "uint_16" : "uint_0")
	                   .ReplaceStr("<index>", index_str);
	return true;
}

static bool RecompilePermlane16(uint32_t index, const ShaderCode& code, String8* dst_source, Spirv* spirv, bool x16)
{
	const auto& inst = code.GetInstructions().At(index);
	if (spirv->GetCode().GetType() != ShaderType::Pixel || !spirv->UsesFragmentWaveTier() || !ShaderFragmentWaveInsideRegion(code, index))
	{
		return false;
	}
	if (!operand_is_variable(inst.dst) || inst.dst.type != ShaderOperandType::Vgpr || inst.src_num < 3 ||
	    inst.src[0].type != ShaderOperandType::Vgpr || inst.vop3_omod != 0u || (inst.vop3_op_sel & ~3u) != 0u ||
	    inst.vop_sdwa || inst.dst.clamp || inst.dst.multiplier != 1.0f)
	{
		return false;
	}
	const auto dst_value = operand_variable_to_str(inst.dst);
	String8      index_str = String8::FromPrintf("%u", index);
	String8      load0;
	String8      load1;
	String8      load2;
	if (!operand_load_uint(spirv, inst.src[0], "perm_src0_<index>", index_str, &load0) ||
	    !operand_load_uint(spirv, inst.src[1], "perm_src1_<index>", index_str, &load1) ||
	    !operand_load_uint(spirv, inst.src[2], "perm_src2_<index>", index_str, &load2))
	{
		return false;
	}
	static const char* text = R"(
        <load0>
        <load1>
        <load2>
          %perm_lane_<index> = OpLoad %uint %gl_SubgroupInvocationID
         %perm_local_<index> = OpBitwiseAnd %uint %perm_lane_<index> %uint_15
        %perm_second_<index> = OpUGreaterThanEqual %bool %perm_local_<index> %uint_8
         %perm_table_<index> = OpSelect %uint %perm_second_<index> %perm_src2_<index> %perm_src1_<index>
        %perm_nibble_<index> = OpBitwiseAnd %uint %perm_local_<index> %uint_7
         %perm_shift_<index> = OpShiftLeftLogical %uint %perm_nibble_<index> %uint_2
       %perm_shifted_<index> = OpShiftRightLogical %uint %perm_table_<index> %perm_shift_<index>
      %perm_selected_<index> = OpBitwiseAnd %uint %perm_shifted_<index> %uint_15
       %perm_row_id_<index> = OpBitwiseAnd %uint %perm_lane_<index> %<row_mask>
       %perm_row_in_<index> = OpBitwiseXor %uint %perm_row_id_<index> %<row_xor>
        %perm_target_<index> = OpBitwiseOr %uint %perm_row_in_<index> %perm_selected_<index>
         %perm_size_<index> = OpLoad %uint %gl_SubgroupSize
          %perm_in_<index> = OpULessThan %bool %perm_target_<index> %perm_size_<index>
         %perm_last_<index> = OpISub %uint %perm_size_<index> %uint_1
       %perm_clamped_<index> = OpExtInst %uint %GLSL_std_450 UMin %perm_target_<index> %perm_last_<index>
         %perm_fetch_<index> = OpGroupNonUniformShuffle %uint %uint_3 %perm_src0_<index> %perm_clamped_<index>
         %perm_value_<index> = OpSelect %uint %perm_in_<index> %perm_fetch_<index> %uint_0
          %perm_exec_<index> = OpLoad %uint %exec_lo
         %perm_write_<index> = OpINotEqual %bool %perm_exec_<index> %uint_0
          %perm_old_<index> = OpLoad %float %<dst>
        %perm_old_u_<index> = OpBitcast %uint %perm_old_<index>
       %perm_result_<index> = OpSelect %uint %perm_write_<index> %perm_value_<index> %perm_old_u_<index>
       %perm_result_<index>f = OpBitcast %float %perm_result_<index>
               OpStore %<dst> %perm_result_<index>f
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<load2>", load2)
	                   .ReplaceStr("<dst>", dst_value.value)
	                   .ReplaceStr("<row_mask>", spirv->GetConstantUint(0xfffffff0u))
	                   .ReplaceStr("<row_xor>", spirv->GetConstantUint(x16 ? 16u : 0u))
	                   .ReplaceStr("<index>", index_str);
	return true;
}

KYTY_RECOMPILER_FUNC(Recompile_VPermlane16B32_VdstVsrc0Vsrc1Vsrc2)
{
	if (spirv->UsesSplitComputeWave()) { return RecompileSplitPermlane16(index, code, dst_source, spirv, false); }
	if (spirv->UsesNativeComputeWave()) { return RecompileNativeComputePermlane16(index, code, dst_source, spirv, false); }
	return RecompilePermlane16(index, code, dst_source, spirv, false);
}

KYTY_RECOMPILER_FUNC(Recompile_VPermlanex16B32_VdstVsrc0Vsrc1Vsrc2)
{
	if (spirv->UsesSplitComputeWave()) { return RecompileSplitPermlane16(index, code, dst_source, spirv, true); }
	if (spirv->UsesNativeComputeWave()) { return RecompileNativeComputePermlane16(index, code, dst_source, spirv, true); }
	return RecompilePermlane16(index, code, dst_source, spirv, true);
}

// v_writelane_b32 updates only the invocation whose physical wave lane matches the selector.
KYTY_RECOMPILER_FUNC(Recompile_VWritelaneB32_SVdstSVsrc0SVsrc1)
{
	const auto& inst = code.GetInstructions().At(index);

	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }
	// OMOD and CLAMP apply to floating-point results only (ISA 6.2); an
	// integer operation ignores these VOP3 encoding bits.

	const auto dst_value = operand_variable_to_str(inst.dst);
	if (dst_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value.type != SpirvType::Float condition ignored (continuing)\n"); }

	String8 index_str = String8::FromPrintf("%u", index);
	String8 load0;
	String8 load1;
	if (!operand_load_uint(spirv, inst.src[0], "t0_<index>", index_str, &load0) ||
	    !operand_load_uint(spirv, inst.src[1], "t1_<index>", index_str, &load1))
	{
		return false;
	}

	int spill_register = 0;
	int spill_lane     = 0;
	if (IsStaticScalarSpillWrite(inst, &spill_register, &spill_lane) &&
	    IsScalarSpillStore(code, index, spill_register, spill_lane))
	{
		const String8 slot = ScalarSpillSlotName(spill_register, spill_lane);
		static const char* text = R"(
        <load0>
        %writelane_spill_<index> = OpBitcast %float %t0_<index>
               OpStore %<slot> %writelane_spill_<index>
)";
		*dst_source += String8(text)
		                   .ReplaceStr("<load0>", load0)
		                   .ReplaceStr("<slot>", slot)
		                   .ReplaceStr("<index>", index_str);
		return true;
	}

	// The lane is S1 % the guest wave size (ISA 12.12); a split guest wave64
	// keeps the guest lane in %gl_SubgroupInvocationID.
	static const char* text = R"(
        <load0>
        <load1>
        %writelane_sel_<index> = OpBitwiseAnd %uint %t1_<index> %<lane_mask>
        %writelane_id_<index> = OpLoad %uint %gl_SubgroupInvocationID
        %writelane_match_<index> = OpIEqual %bool %writelane_id_<index> %writelane_sel_<index>
        %writelane_value_<index> = OpBitcast %float %t0_<index>
        %writelane_old_<index> = OpLoad %float %<dst>
        %writelane_result_<index> = OpSelect %float %writelane_match_<index> %writelane_value_<index> %writelane_old_<index>
               OpStore %<dst> %writelane_result_<index>
)";

	*dst_source += String8(text)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<lane_mask>", spirv->GetConstantUint(spirv->NativeWave32() ? 31u : 63u))
	                   .ReplaceStr("<dst>", dst_value.value)
	                   .ReplaceStr("<index>", index_str);

	return true;
}

// A movrels-family instruction reads or writes a VGPR whose index is offset by
// M0. The register file is lowered to named variables, so the relative index
// can only be resolved when M0 is a proven literal inside the same basic
// block: the nearest preceding M0 write must be a literal s_mov_b32 and no
// branch target may merge a different value in between.
bool MovrelProvenLiteralM0(const ShaderCode& code, uint32_t index, uint32_t* m0)
{
	const auto merge_at = [&code](uint32_t pc) {
		return code.GetLabels().Contains(pc, [](auto label, auto target) {
			return !label.IsDisabled() && label.GetDst() == target;
		});
	};
	if (index == 0u || merge_at(code.GetInstructions().At(index).pc))
	{
		return false;
	}
	for (uint32_t i = index; i-- > 0u;)
	{
		const auto& prev = code.GetInstructions().At(i);
		if (merge_at(prev.pc))
		{
			return false;
		}
		if (prev.dst.type == ShaderOperandType::M0 && prev.dst.size == 1)
		{
			const auto& src0 = prev.src[0];
			const bool  literal =
			    (src0.type == ShaderOperandType::LiteralConstant || src0.type == ShaderOperandType::IntegerInlineConstant) &&
			    !src0.negate && !src0.absolute && !src0.dpp && src0.multiplier == 1.0f;
			if (prev.type == ShaderInstructionType::SMovB32 && prev.src_num >= 1 && literal)
			{
				*m0 = src0.constant.u;
				return true;
			}
			return false;
		}
	}
	return false;
}

// Scalar dword units a value-set walk can track: s0..s105, vcc_lo, vcc_hi, m0.
constexpr int kMovrelUnitVccLo = 106;
constexpr int kMovrelUnitVccHi = 107;
constexpr int kMovrelUnitM0    = 108;
// Bound on the M0 values one relative access may resolve to.
constexpr uint32_t kMovrelValueSetMax = 32;

bool ScalarOperandWritesUnit(const ShaderOperand& op, int unit)
{
	const int size = op.size > 0 ? op.size : 1;
	switch (op.type)
	{
		case ShaderOperandType::Sgpr: return unit >= op.register_id && unit < op.register_id + size;
		case ShaderOperandType::VccLo: return unit == kMovrelUnitVccLo || (unit == kMovrelUnitVccHi && size >= 2);
		case ShaderOperandType::VccHi: return unit == kMovrelUnitVccHi;
		case ShaderOperandType::M0: return unit == kMovrelUnitM0;
		default: return false;
	}
}

static int MovrelOperandUnit(const ShaderOperand& op)
{
	if (op.size > 1 || op.negate || op.absolute || op.dpp)
	{
		return -1;
	}
	switch (op.type)
	{
		case ShaderOperandType::Sgpr: return op.register_id >= 0 && op.register_id < kMovrelUnitVccLo ? op.register_id : -1;
		case ShaderOperandType::VccLo: return kMovrelUnitVccLo;
		case ShaderOperandType::VccHi: return kMovrelUnitVccHi;
		case ShaderOperandType::M0: return kMovrelUnitM0;
		default: return -1;
	}
}

static bool MovrelOperandIsLiteral(const ShaderOperand& op)
{
	return (op.type == ShaderOperandType::LiteralConstant || op.type == ShaderOperandType::IntegerInlineConstant) && !op.negate &&
	       !op.absolute && !op.dpp && op.multiplier == 1.0f;
}

// Indirect labels only mark the fallthrough of a conditional branch, so the
// label list alone names the instructions control can jump to.
static bool MovrelIsBranchTarget(const ShaderCode& code, uint32_t pc)
{
	return code.GetLabels().Contains(pc, [](auto label, auto target) { return !label.IsDisabled() && label.GetDst() == target; });
}

// The instruction that runs immediately before |index| on every path: the
// fallthrough predecessor, or the only forward branch into a label that cannot
// be reached by falling through.
bool ScalarUniquePredecessor(const ShaderCode& code, uint32_t index, uint32_t* prev)
{
	const auto& insts = code.GetInstructions();
	const auto  pc    = insts.At(index).pc;
	uint32_t    jumps = 0;
	uint32_t    from  = 0;
	for (const auto& label: code.GetLabels())
	{
		if (!label.IsDisabled() && label.GetDst() == pc)
		{
			jumps++;
			from = label.GetSrc();
		}
	}
	if (index == 0u)
	{
		return false;
	}
	const auto fallthrough_type = insts.At(index - 1).type;
	const bool fallthrough      = fallthrough_type != ShaderInstructionType::SBranch && fallthrough_type != ShaderInstructionType::SEndpgm;
	if (jumps == 0u)
	{
		*prev = index - 1;
		return fallthrough;
	}
	if (jumps != 1u || fallthrough || from >= pc)
	{
		return false;
	}
	for (uint32_t i = index; i-- > 0u;)
	{
		if (insts.At(i).pc == from)
		{
			*prev = i;
			return true;
		}
	}
	return false;
}

static bool MovrelUnitValueSet(const ShaderCode& code, uint32_t index, int unit, int depth, Vector<uint32_t>* values);

// Values |unit| can hold on the edge from the SCC branch at |branch| to
// |next| when the compare right before the branch bounds it by a literal:
// s_cmp_lt/le_u32 hold on the SCC=1 edge, s_cmp_ge/gt_u32 fail on the SCC=0 edge.
static bool MovrelGuardValueSet(const ShaderCode& code, uint32_t branch, uint32_t next, int unit, Vector<uint32_t>* values)
{
	const auto& insts = code.GetInstructions();
	const auto  type  = insts.At(branch).type;
	if ((type != ShaderInstructionType::SCbranchScc0 && type != ShaderInstructionType::SCbranchScc1) || branch == 0u ||
	    MovrelIsBranchTarget(code, insts.At(branch).pc))
	{
		return false;
	}
	const auto& cmp = insts.At(branch - 1);
	if (cmp.src_num != 2 || MovrelOperandUnit(cmp.src[0]) != unit || !MovrelOperandIsLiteral(cmp.src[1]) ||
	    cmp.src[1].constant.u >= kMovrelValueSetMax)
	{
		return false;
	}
	const bool     scc   = (type == ShaderInstructionType::SCbranchScc1) == (next != branch + 1);
	const uint32_t limit = cmp.src[1].constant.u;
	uint32_t       below = 0;
	if ((cmp.type == ShaderInstructionType::SCmpLtU32 && scc) || (cmp.type == ShaderInstructionType::SCmpGeU32 && !scc))
	{
		below = limit;
	} else if ((cmp.type == ShaderInstructionType::SCmpLeU32 && scc) || (cmp.type == ShaderInstructionType::SCmpGtU32 && !scc))
	{
		below = limit + 1u;
	}
	if (below == 0u)
	{
		return false;
	}
	for (uint32_t v = 0; v < below; v++)
	{
		values->Add(v);
	}
	return true;
}

static bool MovrelOperandValueSet(const ShaderCode& code, uint32_t index, const ShaderOperand& op, int depth, Vector<uint32_t>* values)
{
	if (MovrelOperandIsLiteral(op))
	{
		values->Add(op.constant.u);
		return true;
	}
	const int unit = MovrelOperandUnit(op);
	return unit >= 0 && MovrelUnitValueSet(code, index, unit, depth, values);
}

static void MovrelAddValue(Vector<uint32_t>* values, uint32_t value)
{
	if (!values->Contains(value))
	{
		values->Add(value);
	}
}

// Values a scalar definition can produce, over-approximated from literal
// operands: moves, bit-field and mask extracts, and shifts, adds or
// multiplies by a literal. Any other definition is unknown.
static bool MovrelDefinitionValueSet(const ShaderCode& code, uint32_t index, int depth, Vector<uint32_t>* values)
{
	const auto& inst = code.GetInstructions().At(index);
	if (inst.dst.size > 1)
	{
		return false;
	}
	if (inst.type == ShaderInstructionType::SMovB32 && inst.src_num == 1)
	{
		return MovrelOperandValueSet(code, index, inst.src[0], depth, values);
	}
	if (inst.src_num != 2)
	{
		return false;
	}
	const bool lit0 = MovrelOperandIsLiteral(inst.src[0]);
	const bool lit1 = MovrelOperandIsLiteral(inst.src[1]);
	if (inst.type == ShaderInstructionType::SBfeU32 && lit1)
	{
		const uint32_t width = (inst.src[1].constant.u >> 16u) & 0x7fu;
		if ((1u << std::min(width, 31u)) > kMovrelValueSetMax)
		{
			return false;
		}
		for (uint32_t v = 0; v < (1u << width); v++)
		{
			values->Add(v);
		}
		return true;
	}
	if (inst.type == ShaderInstructionType::SAndB32 && (lit0 || lit1))
	{
		const uint32_t mask = (lit0 ? inst.src[0] : inst.src[1]).constant.u;
		if (mask >= kMovrelValueSetMax)
		{
			return false;
		}
		for (uint32_t v = 0; v <= mask; v++)
		{
			MovrelAddValue(values, v & mask);
		}
		return true;
	}
	const bool commutative = inst.type == ShaderInstructionType::SMulI32 || inst.type == ShaderInstructionType::SAddU32 ||
	                         inst.type == ShaderInstructionType::SAddI32;
	const bool shift       = inst.type == ShaderInstructionType::SLshlB32 || inst.type == ShaderInstructionType::SLshrB32;
	if (!(commutative && (lit0 || lit1)) && !(shift && lit1))
	{
		return false;
	}
	const uint32_t   k = (lit1 ? inst.src[1] : inst.src[0]).constant.u;
	Vector<uint32_t> inputs;
	if (!MovrelOperandValueSet(code, index, lit1 ? inst.src[0] : inst.src[1], depth, &inputs))
	{
		return false;
	}
	for (const auto v: inputs)
	{
		switch (inst.type)
		{
			case ShaderInstructionType::SMulI32: MovrelAddValue(values, v * k); break;
			case ShaderInstructionType::SLshlB32: MovrelAddValue(values, v << (k & 31u)); break;
			case ShaderInstructionType::SLshrB32: MovrelAddValue(values, v >> (k & 31u)); break;
			default: MovrelAddValue(values, v + k); break;
		}
	}
	return true;
}

// Values |unit| can hold on entry to |index|, found from its reaching
// definition, or a compare guarding it, along the unique-predecessor chain.
static bool MovrelUnitValueSet(const ShaderCode& code, uint32_t index, int unit, int depth, Vector<uint32_t>* values)
{
	if (depth > 8)
	{
		return false;
	}
	uint32_t i    = index;
	uint32_t next = index;
	for (; ScalarUniquePredecessor(code, next, &i); next = i)
	{
		if (MovrelGuardValueSet(code, i, next, unit, values))
		{
			return true;
		}
		const auto& inst = code.GetInstructions().At(i);
		if (inst.type == ShaderInstructionType::SSwappcB64 || inst.type == ShaderInstructionType::SSetpcB64)
		{
			return false;
		}
		if (ScalarOperandWritesUnit(inst.dst2, unit))
		{
			return false;
		}
		if (!ScalarOperandWritesUnit(inst.dst, unit))
		{
			continue;
		}
		Vector<uint32_t> found;
		if (!MovrelDefinitionValueSet(code, i, depth + 1, &found) || found.Size() > kMovrelValueSetMax)
		{
			return false;
		}
		*values = found;
		return true;
	}
	return false;
}

static uint32_t MovrelUnitAlignment(const ShaderCode& code, uint32_t index, int unit, int depth);

static uint32_t MovrelOperandAlignment(const ShaderCode& code, uint32_t index, const ShaderOperand& op, int depth)
{
	if (MovrelOperandIsLiteral(op))
	{
		return op.constant.u == 0u ? 32u : static_cast<uint32_t>(__builtin_ctz(op.constant.u));
	}
	const int unit = MovrelOperandUnit(op);
	return unit >= 0 ? MovrelUnitAlignment(code, index, unit, depth) : 0u;
}

// Low bits known to be zero in the result of a scalar definition; these survive 32-bit wrap-around.
static uint32_t MovrelDefinitionAlignment(const ShaderCode& code, uint32_t index, int depth)
{
	const auto& inst = code.GetInstructions().At(index);
	if (inst.dst.size > 1)
	{
		return 0u;
	}
	if (inst.type == ShaderInstructionType::SMovB32 && inst.src_num == 1)
	{
		return MovrelOperandAlignment(code, index, inst.src[0], depth);
	}
	if (inst.src_num != 2)
	{
		return 0u;
	}
	if (inst.type == ShaderInstructionType::SLshlB32 && MovrelOperandIsLiteral(inst.src[1]))
	{
		return std::min(MovrelOperandAlignment(code, index, inst.src[0], depth) + (inst.src[1].constant.u & 31u), 32u);
	}
	if (inst.type == ShaderInstructionType::SAddI32 || inst.type == ShaderInstructionType::SAddU32)
	{
		return std::min(MovrelOperandAlignment(code, index, inst.src[0], depth), MovrelOperandAlignment(code, index, inst.src[1], depth));
	}
	return 0u;
}

// Low bits known to be zero in |unit| on entry to |index|, from its reaching
// definition along the unique-predecessor chain.
static uint32_t MovrelUnitAlignment(const ShaderCode& code, uint32_t index, int unit, int depth)
{
	if (depth > 8)
	{
		return 0u;
	}
	uint32_t i    = index;
	uint32_t next = index;
	for (; ScalarUniquePredecessor(code, next, &i); next = i)
	{
		const auto& inst = code.GetInstructions().At(i);
		if (inst.type == ShaderInstructionType::SSwappcB64 || inst.type == ShaderInstructionType::SSetpcB64 ||
		    ScalarOperandWritesUnit(inst.dst2, unit))
		{
			return 0u;
		}
		if (ScalarOperandWritesUnit(inst.dst, unit))
		{
			return MovrelDefinitionAlignment(code, i, depth + 1);
		}
	}
	return 0u;
}

static bool MovrelOperandWritesVgpr(const ShaderOperand& op, int vgpr)
{
	return op.type == ShaderOperandType::Vgpr && vgpr >= op.register_id && vgpr < op.register_id + std::max(op.size, 1);
}

// Low bits known to be zero in a per-lane index VGPR at |index|: a v_lshlrev by
// a literal under the same EXEC. Under another EXEC a lane could hold an older value.
static uint32_t MovrelLaneAlignment(const ShaderCode& code, uint32_t index, int vgpr)
{
	uint32_t i    = index;
	uint32_t next = index;
	for (; ScalarUniquePredecessor(code, next, &i); next = i)
	{
		const auto& inst = code.GetInstructions().At(i);
		if (MovrelOperandWritesVgpr(inst.dst, vgpr))
		{
			const bool plain = inst.type == ShaderInstructionType::VLshlrevB32 && inst.src_num == 2 && !inst.vop_sdwa && !inst.dst.clamp &&
			                   MovrelOperandIsLiteral(inst.src[0]);
			return plain ? inst.src[0].constant.u & 31u : 0u;
		}
		if (MovrelOperandWritesVgpr(inst.dst2, vgpr) || ShaderInstructionWritesExec(inst) || inst.type == ShaderInstructionType::VMovreldB32 ||
		    inst.type == ShaderInstructionType::VMovrelsdB32 || inst.type == ShaderInstructionType::SSwappcB64 ||
		    inst.type == ShaderInstructionType::SSetpcB64)
		{
			return 0u;
		}
	}
	return 0u;
}

static Vector<int> MovrelAlignedRegisters(const Vector<int>& regs, int base, uint32_t alignment)
{
	const uint32_t mask = alignment >= 32u ? UINT32_MAX : (1u << alignment) - 1u;
	Vector<int>    aligned;
	for (const auto reg: regs)
	{
		if ((static_cast<uint32_t>(reg - base) & mask) == 0u)
		{
			aligned.Add(reg);
		}
	}
	return aligned;
}

// Every VGPR index statically named by the program at or above |base|. A
// relative access can only observe registers that some instruction names —
// on hardware an index landing outside them reads undefined register-file
// contents, so the select chain below substitutes zero for those candidates.
static Vector<int> MovrelCandidateRegisters(const ShaderCode& code, int base)
{
	Vector<int> regs;
	auto        add = [&regs, base](const ShaderOperand& op) {
        if (op.type != ShaderOperandType::Vgpr || op.register_id < 0)
        {
            return;
        }
        const int size = op.size > 0 ? op.size : 1;
        for (int r = op.register_id; r < op.register_id + size && r <= 255; ++r)
        {
            if (r >= base && !regs.Contains(r))
            {
                regs.Add(r);
            }
        }
	};
	for (uint32_t i = 0; i < code.GetInstructions().Size(); ++i)
	{
		const auto& inst = code.GetInstructions().At(i);
		add(inst.dst);
		add(inst.dst2);
		for (int s = 0; s < inst.src_num; ++s)
		{
			add(inst.src[s]);
		}
		for (int a = 0; a < inst.mimg_address_num; ++a)
		{
			add(inst.mimg_address[a]);
		}
		uint32_t m0 = 0;
		if ((inst.type == ShaderInstructionType::VMovrelsB32 || inst.type == ShaderInstructionType::VMovreldB32 ||
		     inst.type == ShaderInstructionType::VMovrelsdB32) &&
		    MovrelProvenLiteralM0(code, i, &m0))
		{
			// Registers resolved through a proven-literal relative move are
			// declared even though no operand names them.
			if (inst.type != ShaderInstructionType::VMovreldB32 && inst.src_num > 0)
			{
				ShaderOperand resolved = inst.src[0];
				resolved.register_id += static_cast<int>(m0);
				add(resolved);
			}
			if (inst.type != ShaderInstructionType::VMovrelsB32)
			{
				ShaderOperand resolved = inst.dst;
				resolved.register_id += static_cast<int>(m0);
				add(resolved);
			}
		}
	}
	return regs;
}

static Vector<int> MovrelOffsetRegisters(const Vector<int>& regs, int base, const Vector<uint32_t>& offsets)
{
	Vector<int> reachable;
	for (const auto reg: regs)
	{
		if (offsets.Contains(static_cast<uint32_t>(reg - base)))
		{
			reachable.Add(reg);
		}
	}
	return reachable;
}

// Named VGPRs a runtime-M0 relative access at |index| can reach from |base|:
// every candidate, narrowed to the M0 values the reaching definition allows.
static Vector<int> MovrelReachableRegisters(const ShaderCode& code, uint32_t index, int base)
{
	auto             regs = MovrelCandidateRegisters(code, base);
	Vector<uint32_t> offsets;
	if (!MovrelUnitValueSet(code, index, kMovrelUnitM0, 0, &offsets))
	{
		return MovrelAlignedRegisters(regs, base, MovrelUnitAlignment(code, index, kMovrelUnitM0, 0));
	}
	return MovrelOffsetRegisters(regs, base, offsets);
}

// Named VGPRs a lowered waterfall move at |index| can reach from |base|: the candidates at the offsets its lane index
// can hold, or those the index's alignment allows when its values are unknown.
static Vector<int> MovrelLaneReachableRegisters(const ShaderCode& code, uint32_t index, int base, int lane_index)
{
	auto             regs = MovrelCandidateRegisters(code, base);
	Vector<uint32_t> offsets;
	if (!ShaderLaneValuesOnEntry(code, index, lane_index, &offsets))
	{
		return MovrelAlignedRegisters(regs, base, MovrelLaneAlignment(code, index, lane_index));
	}
	return MovrelOffsetRegisters(regs, base, offsets);
}

// dst = VGPR[base + offset] lowered to a select chain over |candidates|; any other offset reads zero.
// |offset_load| defines %rel_m0_<index>: M0, or the lane's own index for a lowered waterfall loop.
static bool EmitMovrelsDynamic(int index, const ShaderOperand& dst, int base, const String8& offset_load, const Vector<int>& candidates,
                               String8* dst_source, Spirv* spirv)
{
	String8 acc   = "%" + spirv->GetConstantFloat(0.0f);
	String8 chain;
	for (const auto reg: candidates)
	{
		chain += String8::FromPrintf("%%rel_eq_%d_%d = OpIEqual %%bool %%rel_m0_%d %%uint_%d\n"
		                             "%%rel_v_%d_%d = OpLoad %%float %%v%d\n"
		                             "%%rel_acc_%d_%d = OpSelect %%float %%rel_eq_%d_%d %%rel_v_%d_%d %s\n",
		                             index, reg, index, reg - base, index, reg, reg, index, reg, index, reg, index, reg,
		                             acc.c_str());
		acc = String8::FromPrintf("%%rel_acc_%d_%d", index, reg);
	}
	auto dst_value = operand_variable_to_str(dst);
	if (dst_value.type != SpirvType::Float)
	{
		return false;
	}
	*dst_source += offset_load;
	*dst_source += String8::FromPrintf("%s"
	                                   "%%rel_exec_%d = OpLoad %%uint %%exec_lo\n"
	                                   "%%rel_execb_%d = OpINotEqual %%bool %%rel_exec_%d %%uint_0\n"
	                                   "%%rel_old_%d = OpLoad %%float %%%s\n"
	                                   "%%rel_out_%d = OpSelect %%float %%rel_execb_%d %s %%rel_old_%d\n"
	                                   "OpStore %%%s %%rel_out_%d\n",
	                                   chain.c_str(), index, index, index, index, dst_value.value.c_str(), index, index,
	                                   acc.c_str(), index, dst_value.value.c_str(), index);
	return true;
}

// VGPR[base + offset] = src lowered to a conditional store per candidate; any
// other offset names no register, so the write is unobservable.
// |offset_load| defines %rel_m0_<index> (M0, or a waterfall's per-lane index).
// |src_load| holds the operand fetch block (or the movrelsd select chain) and
// |src_id| the float id it produces; it may reference the offset load emitted
// first, so the source is evaluated once before the gated stores.
static bool EmitMovreldDynamic(int index, int base, const String8& offset_load, const String8& src_load, const String8& src_id,
                               const Vector<int>& candidates, String8* dst_source)
{
	String8 stores;
	for (const auto reg: candidates)
	{
		stores += String8::FromPrintf("%%rel_old_%d_%d = OpLoad %%float %%v%d\n"
		                              "%%rel_deq_%d_%d = OpIEqual %%bool %%rel_m0_%d %%uint_%d\n"
		                              "%%rel_gate_%d_%d = OpLogicalAnd %%bool %%rel_deq_%d_%d %%rel_execb_%d\n"
		                              "%%rel_out_%d_%d = OpSelect %%float %%rel_gate_%d_%d %s %%rel_old_%d_%d\n"
		                              "OpStore %%v%d %%rel_out_%d_%d\n",
		                              index, reg, reg, index, reg, index, reg - base, index, reg, index, reg, index, index, reg,
		                              index, reg, src_id.c_str(), index, reg, reg, index, reg);
	}
	*dst_source += offset_load;
	*dst_source += String8::FromPrintf("%%rel_exec_%d = OpLoad %%uint %%exec_lo\n"
	                                   "%%rel_execb_%d = OpINotEqual %%bool %%rel_exec_%d %%uint_0\n"
	                                   "%s"
	                                   "%s",
	                                   index, index, index, src_load.c_str(), stores.c_str());
	return true;
}

static bool MovrelOperandBounds(const ShaderOperand& operand, uint32_t m0, uint64_t* adjusted)
{
	if (operand.type != ShaderOperandType::Vgpr)
	{
		return false;
	}
	const uint64_t rel = static_cast<uint64_t>(operand.register_id) + m0;
	if (rel > 255u)
	{
		return false;
	}
	*adjusted = rel;
	return true;
}

Vector<int> ShaderMovrelReadVgprs(const ShaderCode& code, uint32_t index)
{
	const auto& inst = code.GetInstructions().At(index);
	const int   base = inst.src[0].register_id;
	if (inst.type == ShaderInstructionType::VMovrelsB32 && inst.format == ShaderInstructionFormat::SVdstSVsrc0SVsrc1)
	{
		return MovrelLaneReachableRegisters(code, index, base, inst.src[1].register_id);
	}
	uint32_t m0  = 0;
	uint64_t rel = 0;
	if (MovrelProvenLiteralM0(code, index, &m0))
	{
		Vector<int> resolved;
		if (MovrelOperandBounds(inst.src[0], m0, &rel))
		{
			resolved.Add(static_cast<int>(rel));
		}
		return resolved;
	}
	return MovrelReachableRegisters(code, index, base);
}

static bool EmitMovrelMove(int index, ShaderOperand dst, ShaderOperand src, String8* dst_source, Spirv* spirv)
{
	String8 index_str = String8::FromPrintf("%u", index);

	// A relative move writes a float-typed VGPR variable; any other destination
	// has no result id to store to, so reject the instruction.
	if (!operand_is_variable(dst))
	{
		return false;
	}

	auto dst_value = operand_variable_to_str(dst);

	if (dst_value.type != SpirvType::Float)
	{
		return false;
	}

	String8 load0;

	if (!operand_load_float(spirv, src, "t0_<index>", index_str, &load0))
	{
		return false;
	}

	static const char* text = R"(
    <load0>
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_hi_u_<index> = OpLoad %uint %exec_hi ; unused
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %tdst_<index> = OpLoad %float %<dst>
        %tval_<index> = OpSelect %float %exec_lo_b_<index> %t0_<index> %tdst_<index>
               OpStore %<dst> %tval_<index>
)";
	*dst_source += String8(text).ReplaceStr("<dst>", dst_value.value).ReplaceStr("<load0>", load0).ReplaceStr("<index>", index_str);

	return true;
}

KYTY_RECOMPILER_FUNC(Recompile_VMovrelsB32_SVdstSVsrc0)
{
	const auto& inst = code.GetInstructions().At(index);

	uint32_t m0 = 0;
	if (inst.vop_sdwa || inst.src[0].dpp)
	{
		return false;
	}
	// Waterfall lowering carries the current lane index in src[1]. Keep the
	// ordinary one-source forms on their existing literal/runtime M0 paths.
	if (inst.format == ShaderInstructionFormat::SVdstSVsrc0SVsrc1)
	{
		if (inst.dst.type != ShaderOperandType::Vgpr || inst.dst.size != 1 || inst.src[0].type != ShaderOperandType::Vgpr ||
		    inst.src[0].size != 1 || inst.src[1].type != ShaderOperandType::Vgpr || inst.src[1].size != 1 || inst.src[1].dpp ||
		    inst.src[1].negate || inst.src[1].absolute)
		{
			return false;
		}
		const auto offset_load = String8::FromPrintf("%%rel_lane_%u = OpLoad %%float %%v%d\n"
		                                             "%%rel_m0_%u = OpBitcast %%uint %%rel_lane_%u\n",
		                                             index, inst.src[1].register_id, index, index);
		return EmitMovrelsDynamic(static_cast<int>(index), inst.dst, inst.src[0].register_id, offset_load,
		                          MovrelLaneReachableRegisters(code, index, inst.src[0].register_id, inst.src[1].register_id),
		                          dst_source, spirv);
	}
	if (MovrelProvenLiteralM0(code, index, &m0))
	{
		uint64_t      rel = 0;
		ShaderOperand src = inst.src[0];
		if (!MovrelOperandBounds(src, m0, &rel))
		{
			return false;
		}
		src.register_id = static_cast<int>(rel);
		return EmitMovrelMove(index, inst.dst, src, dst_source, spirv);
	}

	// Runtime m0: resolve through a select chain over the named register file.
	if (inst.dst.type != ShaderOperandType::Vgpr || inst.dst.size != 1 || inst.src[0].type != ShaderOperandType::Vgpr)
	{
		return false;
	}
	return EmitMovrelsDynamic(static_cast<int>(index), inst.dst, inst.src[0].register_id,
	                          String8::FromPrintf("%%rel_m0_%u = OpLoad %%uint %%m0\n", index),
	                          MovrelReachableRegisters(code, index, inst.src[0].register_id), dst_source, spirv);
}

KYTY_RECOMPILER_FUNC(Recompile_VMovreldB32_SVdstSVsrc0)
{
	const auto& inst = code.GetInstructions().At(index);

	uint32_t m0 = 0;
	if (inst.vop_sdwa)
	{
		return false;
	}
	String8 src_load;
	String8 index_str = String8::FromPrintf("%d", index);
	// Waterfall lowering carries the current lane index in src[1], as for V_MOVRELS.
	if (inst.format == ShaderInstructionFormat::SVdstSVsrc0SVsrc1)
	{
		if (inst.dst.type != ShaderOperandType::Vgpr || inst.dst.size != 1 || inst.src[1].type != ShaderOperandType::Vgpr ||
		    inst.src[1].size != 1 || inst.src[1].dpp || inst.src[1].negate || inst.src[1].absolute ||
		    !operand_load_float(spirv, inst.src[0], "rel_src_" + index_str, index_str, &src_load))
		{
			return false;
		}
		const auto offset_load = String8::FromPrintf("%%rel_lane_%u = OpLoad %%float %%v%d\n"
		                                             "%%rel_m0_%u = OpBitcast %%uint %%rel_lane_%u\n",
		                                             index, inst.src[1].register_id, index, index);
		return EmitMovreldDynamic(index, inst.dst.register_id, offset_load, src_load, "%rel_src_" + index_str,
		                          MovrelLaneReachableRegisters(code, index, inst.dst.register_id, inst.src[1].register_id),
		                          dst_source);
	}
	if (MovrelProvenLiteralM0(code, index, &m0))
	{
		uint64_t      rel = 0;
		ShaderOperand dst = inst.dst;
		if (!MovrelOperandBounds(dst, m0, &rel))
		{
			return false;
		}
		dst.register_id = static_cast<int>(rel);
		return EmitMovrelMove(index, dst, inst.src[0], dst_source, spirv);
	}

	if (inst.dst.type != ShaderOperandType::Vgpr || inst.dst.size != 1)
	{
		return false;
	}
	if (!operand_load_float(spirv, inst.src[0], "rel_src_" + index_str, index_str, &src_load))
	{
		return false;
	}
	return EmitMovreldDynamic(index, inst.dst.register_id, String8::FromPrintf("%%rel_m0_%d = OpLoad %%uint %%m0\n", index), src_load,
	                          "%rel_src_" + index_str, MovrelReachableRegisters(code, index, inst.dst.register_id), dst_source);
}

KYTY_RECOMPILER_FUNC(Recompile_VMovrelsdB32_SVdstSVsrc0)
{
	const auto& inst = code.GetInstructions().At(index);

	uint32_t m0 = 0;
	if (inst.vop_sdwa || inst.src[0].dpp)
	{
		return false;
	}
	if (MovrelProvenLiteralM0(code, index, &m0))
	{
		uint64_t      rel_src = 0;
		ShaderOperand src     = inst.src[0];
		if (!MovrelOperandBounds(src, m0, &rel_src))
		{
			return false;
		}
		src.register_id = static_cast<int>(rel_src);

		uint64_t      rel_dst = 0;
		ShaderOperand dst     = inst.dst;
		if (!MovrelOperandBounds(dst, m0, &rel_dst))
		{
			return false;
		}
		dst.register_id = static_cast<int>(rel_dst);

		return EmitMovrelMove(index, dst, src, dst_source, spirv);
	}

	// Both indices are runtime values: read through the source select chain,
	// then write through the gated destination stores.
	if (inst.dst.type != ShaderOperandType::Vgpr || inst.dst.size != 1 || inst.src[0].type != ShaderOperandType::Vgpr)
	{
		return false;
	}
	const int src_base = inst.src[0].register_id;
	String8   acc      = "%" + spirv->GetConstantFloat(0.0f);
	String8   chain;
	for (const auto reg: MovrelReachableRegisters(code, index, src_base))
	{
		chain += String8::FromPrintf("%%rel_eq_%d_%d = OpIEqual %%bool %%rel_m0_%d %%uint_%d\n"
		                             "%%rel_v_%d_%d = OpLoad %%float %%v%d\n"
		                             "%%rel_acc_%d_%d = OpSelect %%float %%rel_eq_%d_%d %%rel_v_%d_%d %s\n",
		                             index, reg, index, reg - src_base, index, reg, reg, index, reg, index, reg, index, reg,
		                             acc.c_str());
		acc = String8::FromPrintf("%%rel_acc_%d_%d", index, reg);
	}
	// EmitMovreldDynamic emits the m0 load first, so the select chain can
	// consume %rel_m0_<index> directly.
	return EmitMovreldDynamic(index, inst.dst.register_id, String8::FromPrintf("%%rel_m0_%d = OpLoad %%uint %%m0\n", index), chain,
	                          acc, MovrelReachableRegisters(code, index, inst.dst.register_id), dst_source);
}

KYTY_RECOMPILER_FUNC(Recompile_VMovB32_SVdstSVsrc0)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }

	auto dst_value = operand_variable_to_str(inst.dst);

	if (dst_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value.type != SpirvType::Float condition ignored (continuing)\n"); }

	String8 load0;

	if (!operand_load_float(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}
	// TODO() check VSKIP

	static const char* text = R"(
    <load0>
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_hi_u_<index> = OpLoad %uint %exec_hi ; unused
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %tdst_<index> = OpLoad %float %<dst>
        %tval_<index> = OpSelect %float %exec_lo_b_<index> %t0_<index> %tdst_<index>
               OpStore %<dst> %tval_<index>
)";
	*dst_source += String8(text).ReplaceStr("<dst>", dst_value.value).ReplaceStr("<load0>", load0).ReplaceStr("<index>", index_str);

	return true;
}

/* XXX: Mac, Max, Min, Mul, Sub, Subrev, Add */
// param[0] names the GLSL operation, "FMin" or "FMax". Loads, the EXEC guard and the
// output modifiers come from the generic two-operand emitter.
KYTY_RECOMPILER_FUNC(Recompile_VMinMaxF32_SVdstSVsrc0SVsrc1)
{
	const bool    maximum = std::strcmp(param[0], "FMax") == 0;
	const String8 tag     = String8::FromPrintf("mm_%u", index);
	const String8 a       = tag + "_a";
	const String8 b       = tag + "_b";
	const String8 result  = FloatMinMaxInput(spirv, a, "t0_<index>") + FloatMinMaxInput(spirv, b, "t1_<index>") +
	                       FloatMinMaxPair(spirv, tag, a, b, maximum) + "        %t_<index> = OpBitcast %float %" + tag + "\n";
	const char* const params[4] = {result.c_str(), nullptr, nullptr, nullptr};
	return Recompile_V_XXX_F32_SVdstSVsrc0SVsrc1(index, code, dst_source, spirv, params, scc_check);
}

// param[0] is "FMin", "FMax" or "Med3". V_MIN3/V_MAX3 chain two pair selections (ISA 12.12).
// V_MED3 returns the minimum of the three when any operand is NaN; otherwise the maximum
// operand is excluded and the other two take their maximum.
KYTY_RECOMPILER_FUNC(Recompile_VMinMax3F32_VdstVsrc0Vsrc1Vsrc2)
{
	const String8 tag = String8::FromPrintf("mm_%u", index);
	const String8 a   = tag + "_a";
	const String8 b   = tag + "_b";
	const String8 c   = tag + "_c";
	String8 result = FloatMinMaxInput(spirv, a, "t0_<index>") + FloatMinMaxInput(spirv, b, "t1_<index>") +
	                 FloatMinMaxInput(spirv, c, "t2_<index>");
	if (std::strcmp(param[0], "Med3") == 0)
	{
		result += FloatMinMaxPair(spirv, tag + "_lo01", a, b, false);
		result += FloatMinMaxPair(spirv, tag + "_min3", tag + "_lo01", c, false);
		result += FloatMinMaxPair(spirv, tag + "_hi01", a, b, true);
		result += FloatMinMaxPair(spirv, tag + "_max3", tag + "_hi01", c, true);
		result += FloatMinMaxPair(spirv, tag + "_hi12", b, c, true);
		result += FloatMinMaxPair(spirv, tag + "_hi02", a, c, true);
		result += String8(R"(
        %<t>_n0 = OpIsNan %bool %t0_<index>
        %<t>_n1 = OpIsNan %bool %t1_<index>
        %<t>_n2 = OpIsNan %bool %t2_<index>
        %<t>_n01 = OpLogicalOr %bool %<t>_n0 %<t>_n1
        %<t>_nan = OpLogicalOr %bool %<t>_n01 %<t>_n2
        %<t>_max_mag = OpBitwiseAnd %uint %<t>_max3 %uint_0x7fffffff
        %<t>_median_a_mag = OpBitwiseAnd %uint %<t>_a %uint_0x7fffffff
        %<t>_median_b_mag = OpBitwiseAnd %uint %<t>_b %uint_0x7fffffff
        %<t>_max_zero = OpIEqual %bool %<t>_max_mag %uint_0
        %<t>_median_a_zero = OpIEqual %bool %<t>_median_a_mag %uint_0
        %<t>_median_b_zero = OpIEqual %bool %<t>_median_b_mag %uint_0
        %<t>_zero0 = OpLogicalAnd %bool %<t>_max_zero %<t>_median_a_zero
        %<t>_zero1 = OpLogicalAnd %bool %<t>_max_zero %<t>_median_b_zero
        %<t>_exact0 = OpIEqual %bool %<t>_max3 %<t>_a
        %<t>_exact1 = OpIEqual %bool %<t>_max3 %<t>_b
        %<t>_top0 = OpLogicalOr %bool %<t>_zero0 %<t>_exact0
        %<t>_top1 = OpLogicalOr %bool %<t>_zero1 %<t>_exact1
        %<t>_rest = OpSelect %uint %<t>_top1 %<t>_hi02 %<t>_hi01
        %<t>_median = OpSelect %uint %<t>_top0 %<t>_hi12 %<t>_rest
        %<t> = OpSelect %uint %<t>_nan %<t>_min3 %<t>_median
)")
		              .ReplaceStr("<t>", tag);
	}
	else
	{
		const bool maximum = std::strcmp(param[0], "FMax") == 0;
		result += FloatMinMaxPair(spirv, tag + "_p", a, b, maximum);
		result += FloatMinMaxPair(spirv, tag, tag + "_p", c, maximum);
	}
	result += "        %t_<index> = OpBitcast %float %" + tag + "\n";
	const char* const params[4] = {result.c_str(), nullptr, nullptr, nullptr};
	return Recompile_V_XXX_F32_VdstVsrc0Vsrc1Vsrc2(index, code, dst_source, spirv, params, scc_check);
}

KYTY_RECOMPILER_FUNC(Recompile_V_XXX_F32_SVdstSVsrc0SVsrc1)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0;
	String8 load1;
	String8 load_dst;
	String8 param0 = param[0];

	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }

	auto dst_value = operand_variable_to_str(inst.dst);

	if (dst_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value.type != SpirvType::Float condition ignored (continuing)\n"); }

	const bool min_max = inst.type == ShaderInstructionType::VMinF32 || inst.type == ShaderInstructionType::VMaxF32;
	const auto load_float = [&](int operand, const char* result, String8* load) {
		return min_max ? LoadFloatWithBitModifiers(spirv, inst.src[operand], result, index_str, load)
		               : operand_load_float(spirv, inst.src[operand], result, index_str, load);
	};
	if (!load_float(0, "t0_<index>", &load0))
	{
		return false;
	}
	if (!load_float(1, "t1_<index>", &load1))
	{
		return false;
	}
	if (param0.ContainsStr("tdst_<index>") && !operand_load_float(spirv, inst.dst, "tdst_<index>", index_str, &load_dst))
	{
		return false;
	}

	// TODO() check VSKIP
	// TODO() check SP_DENORM
	// TODO() check SP_ROUND
	// TODO() check DX10_CLAMP
	// TODO() check IEEE

	static const char* text = R"(
              <load0>
              <load1>
              <load_dst>
              <param>
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_hi_u_<index> = OpLoad %uint %exec_hi ; unused
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %exec_keep_<index> = OpLoad %float %<dst>
               OpStore %<dst> %t_<index>
              <multiply>
              <clamp>
        %exec_new_<index> = OpLoad %float %<dst>
        %exec_val_<index> = OpSelect %float %exec_lo_b_<index> %exec_new_<index> %exec_keep_<index>
               OpStore %<dst> %exec_val_<index>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<multiply>", FloatOutputModifier(spirv, inst))
	                   .ReplaceStr("<clamp>", FloatClampModifier(spirv, inst.dst.clamp))
	                   .ReplaceStr("<dst>", dst_value.value)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<load_dst>", load_dst)
	                   .ReplaceStr("<param>", param0)
	                   .ReplaceStr("<index>", index_str);

	return true;
}

/* v_ldexp_f32: dst = src0 * 2**src1 with src1 a signed integer exponent. The
 * generic F32 emitter would load src1 as %float (bitcast), which Ldexp
 * rejects: its 'exp' operand must be an integer. */
KYTY_RECOMPILER_FUNC(Recompile_VLdexpF32_SVdstSVsrc0SVsrc1)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0;
	String8 load1;
	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_is_variable(inst.dst))
	{
		return false;
	}

	auto dst_value = operand_variable_to_str(inst.dst);

	if (dst_value.type != SpirvType::Float)
	{
		return false;
	}

	if (!operand_load_float(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}
	if (!operand_load_int(spirv, inst.src[1], "t1_<index>", index_str, &load1))
	{
		return false;
	}

	// VSKIP does not exist in RDNA2. The clamp modifier is lowered by
	// FloatClampModifier, which applies the shader's DX10_CLAMP setting. Ldexp is
	// exact apart from results in the denormal range, so the FP denorm and round
	// modes (SP_DENORM, SP_ROUND) only matter there; those mode bits are not
	// modeled by any emitter yet and are tracked as one shader-wide gap in
	// docs/BRINGUP.md ("Shader float-mode bits"). IEEE mode only quiets
	// signaling NaNs, which Ldexp passes through unchanged.

	static const char* text = R"(
              <load0>
              <load1>
        %t_<index> = OpExtInst %float %GLSL_std_450 Ldexp %t0_<index> %t1_<index>
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %exec_keep_<index> = OpLoad %float %<dst>
               OpStore %<dst> %t_<index>
              <multiply>
              <clamp>
        %exec_new_<index> = OpLoad %float %<dst>
        %exec_val_<index> = OpSelect %float %exec_lo_b_<index> %exec_new_<index> %exec_keep_<index>
               OpStore %<dst> %exec_val_<index>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<multiply>", FloatOutputModifier(spirv, inst))
	                   .ReplaceStr("<clamp>", FloatClampModifier(spirv, inst.dst.clamp))
	                   .ReplaceStr("<dst>", dst_value.value)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<index>", index_str);

	return true;
}

/* XXX: Rcp, Rsq, Sqrt, Ceil, Floor, Fract, Rndne, Trunc, Exp, Log, Cos, Sin */
KYTY_RECOMPILER_FUNC(Recompile_V_XXX_F32_SVdstSVsrc0)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }
	// EXIT_NOT_IMPLEMENTED(inst.dst.clamp);
	// EXIT_NOT_IMPLEMENTED(inst.dst.multiplier != 1.0f);

	auto dst_value = operand_variable_to_str(inst.dst);

	if (dst_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value.type != SpirvType::Float condition ignored (continuing)\n"); }

	String8 load0;

	if (!operand_load_float(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}

	// TODO() check VSKIP
	// TODO() check DX10_CLAMP
	// TODO() check IEEE

	static const char* text = R"(
    <load0>
    <param0>
    <param1>
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_hi_u_<index> = OpLoad %uint %exec_hi ; unused
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %exec_keep_<index> = OpLoad %float %<dst>
               OpStore %<dst> %t_<index>
              <multiply>
              <clamp>
        %exec_new_<index> = OpLoad %float %<dst>
        %exec_val_<index> = OpSelect %float %exec_lo_b_<index> %exec_new_<index> %exec_keep_<index>
               OpStore %<dst> %exec_val_<index>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<multiply>", FloatOutputModifier(spirv, inst))
	                   .ReplaceStr("<clamp>", FloatClampModifier(spirv, inst.dst.clamp))
	                   .ReplaceStr("<dst>", dst_value.value)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<param0>", param[0])
	                   .ReplaceStr("<param1>", (param[1] == nullptr ? "" : param[1]))
	                   .ReplaceStr("<index>", index_str);

	return true;
}

/* XXX: And, Or, Bcnt, Bfm, Lshr, Lshl, Lshlrev, Lshrrev, MinU32, MulU32U24, MulLoU32, MulHiU32 */
KYTY_RECOMPILER_FUNC(Recompile_V_XXX_B32_SVdstSVsrc0SVsrc1)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0;
	String8 load1;

	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }
	// OMOD and CLAMP apply to floating-point results only (ISA 6.2); an
	// integer operation ignores these VOP3 encoding bits.

	auto dst_value = operand_variable_to_str(inst.dst);

	if (dst_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value.type != SpirvType::Float condition ignored (continuing)\n"); }

	if (!operand_load_uint(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}
	if (!operand_load_uint(spirv, inst.src[1], "t1_<index>", index_str, &load1))
	{
		return false;
	}

	// TODO() check VSKIP

	static const char* text = R"(
              <load0>
              <load1>
              <param0>
              <param1>
              <param2>
              %tf_<index> = OpBitcast %float %t_<index>
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_hi_u_<index> = OpLoad %uint %exec_hi ; unused
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %tdst_<index> = OpLoad %float %<dst>
        %tval_<index> = OpSelect %float %exec_lo_b_<index> %tf_<index> %tdst_<index>
               OpStore %<dst> %tval_<index>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<dst>", dst_value.value)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<param0>", param[0])
	                   .ReplaceStr("<param1>", (param[1] == nullptr ? "" : param[1]))
	                   .ReplaceStr("<param2>", (param[2] == nullptr ? "" : param[2]))
	                   .ReplaceStr("<index>", index_str);

	return true;
}

/* XXX: Ashr, Ashrrev, MulLo */
KYTY_RECOMPILER_FUNC(Recompile_V_XXX_I32_SVdstSVsrc0SVsrc1)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0;
	String8 load1;

	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }
	// OMOD and CLAMP apply to floating-point results only (ISA 6.2); an
	// integer operation ignores these VOP3 encoding bits.

	auto dst_value = operand_variable_to_str(inst.dst);

	if (dst_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value.type != SpirvType::Float condition ignored (continuing)\n"); }

	if (!operand_load_int(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}
	if (!operand_load_int(spirv, inst.src[1], "t1_<index>", index_str, &load1))
	{
		return false;
	}

	// TODO() check VSKIP

	static const char* text = R"(
              <load0>
              <load1>
              <param0>
              <param1>
              %tf_<index> = OpBitcast %float %t_<index>
              OpStore %<dst> %tf_<index>
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_hi_u_<index> = OpLoad %uint %exec_hi ; unused
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %tdst_<index> = OpLoad %float %<dst>
        %tval_<index> = OpSelect %float %exec_lo_b_<index> %tf_<index> %tdst_<index>
               OpStore %<dst> %tval_<index>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<dst>", dst_value.value)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<param0>", param[0])
	                   .ReplaceStr("<param1>", (param[1] == nullptr ? "" : param[1]))
	                   .ReplaceStr("<index>", index_str);

	return true;
}

// Three-input signed integer ALU operations. VGPR storage is raw bits, so the
// signed result is converted back to float storage only after the operation.
KYTY_RECOMPILER_FUNC(Recompile_V_XXX_I32_VdstVsrc0Vsrc1Vsrc2)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0;
	String8 load1;
	String8 load2;

	const String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }
	// OMOD and CLAMP apply to floating-point results only (ISA 6.2); an
	// integer operation ignores these VOP3 encoding bits.

	const auto dst_value = operand_variable_to_str(inst.dst);
	if (dst_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value.type != SpirvType::Float condition ignored (continuing)\n"); }

	if (!operand_load_int(spirv, inst.src[0], "t0_<index>", index_str, &load0) ||
	    !operand_load_int(spirv, inst.src[1], "t1_<index>", index_str, &load1) ||
	    !operand_load_int(spirv, inst.src[2], "t2_<index>", index_str, &load2))
	{
		return false;
	}

	static const char* text = R"(
              <load0>
              <load1>
              <load2>
              <param0>
              <param1>
              <param2>
              <param3>
         %tf_<index> = OpBitcast %float %t_<index>
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %tdst_<index> = OpLoad %float %<dst>
        %tval_<index> = OpSelect %float %exec_lo_b_<index> %tf_<index> %tdst_<index>
               OpStore %<dst> %tval_<index>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<dst>", dst_value.value)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<load2>", load2)
	                   .ReplaceStr("<param0>", param[0])
	                   .ReplaceStr("<param1>", (param[1] == nullptr ? "" : param[1]))
	                   .ReplaceStr("<param2>", (param[2] == nullptr ? "" : param[2]))
	                   .ReplaceStr("<param3>", (param[3] == nullptr ? "" : param[3]))
	                   .ReplaceStr("<index>", index_str);

	return true;
}

// RPI and FLR saturate by sign, including signed NaNs, as observed on RDNA2.
KYTY_RECOMPILER_FUNC(Recompile_VCvt_XXX_F32_SVdstSVsrc0)
{
	const auto& inst = code.GetInstructions().At(index);
	const bool rpi   = inst.type == ShaderInstructionType::VCvtRpiI32F32;
	const auto dst   = operand_variable_to_str(inst.dst);
	const String8 index_str = String8::FromPrintf("%u", index);

	String8 load0;
	if (!LoadFloatWithBitModifiers(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}

	static const char* text = R"(
    <load0>
        %raw_<index> = OpBitcast %uint %t0_<index>
        %mag_<index> = OpBitwiseAnd %uint %raw_<index> %uint_0x7fffffff
        %neg_<index> = OpUGreaterThan %bool %raw_<index> %uint_0x7fffffff
        %sat_<index> = OpSelect %uint %neg_<index> %uint_0x80000000 %uint_0x7fffffff
        %out_<index> = OpUGreaterThanEqual %bool %mag_<index> %uint_0x4f000000
        %safe_<index> = OpSelect %float %out_<index> %float_0_000000 %t0_<index>
    <round>
        %result_bits_<index> = OpSelect %uint %out_<index> %sat_<index> %rounded_<index>
        %result_<index> = OpBitcast %float %result_bits_<index>
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %tdst_<index> = OpLoad %float %<dst>
        %tval_<index> = OpSelect %float %exec_lo_b_<index> %result_<index> %tdst_<index>
               OpStore %<dst> %tval_<index>
)";
	// Use the exact half-tie residual instead of adding 0.5 to the original float.
	static const char* nearest_text = R"(
        %even_<index> = OpExtInst %float %GLSL_std_450 RoundEven %safe_<index>
        %residual_<index> = OpFSub %float %safe_<index> %even_<index>
        %tie_<index> = OpFOrdEqual %bool %residual_<index> %float_0_500000
        %adjust_<index> = OpSelect %uint %tie_<index> %uint_1 %uint_0
        %integer_<index> = OpConvertFToS %int %even_<index>
        %integer_bits_<index> = OpBitcast %uint %integer_<index>
        %rounded_<index> = OpIAdd %uint %integer_bits_<index> %adjust_<index>
)";
	// Floor(-subnormal) is -1 if the guest keeps inputs, even on a flushing host.
	static const char* floor_text = R"(
        %floor_<index> = OpExtInst %float %GLSL_std_450 Floor %safe_<index>
        %integer_<index> = OpConvertFToS %int %floor_<index>
        %integer_bits_<index> = OpBitcast %uint %integer_<index>
        %tiny_<index> = OpULessThan %bool %mag_<index> %uint_0x00800000
        <select_tiny>
        %rounded_<index> = OpSelect %uint %tiny_<index> <tiny_result> %integer_bits_<index>
)";
	static const char* preserved_tiny = R"(
        %nonzero_<index> = OpINotEqual %bool %mag_<index> %uint_0
        %neg_nonzero_<index> = OpLogicalAnd %bool %neg_<index> %nonzero_<index>
        %floor_tiny_<index> = OpSelect %uint %neg_nonzero_<index> %uint_0xffffffff %uint_0
)";
	String8 round = nearest_text;
	if (!rpi)
	{
		const bool flushed = spirv->Float32InputDenormalsFlushed();
		round = String8(floor_text)
		            .ReplaceStr("<select_tiny>", flushed ? "" : preserved_tiny)
		            .ReplaceStr("<tiny_result>", flushed ? "%uint_0" : "%floor_tiny_<index>");
	}
	*dst_source += String8(text)
	                   .ReplaceStr("<dst>", dst.value)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<round>", round)
	                   .ReplaceStr("<index>", index_str);
	return true;
}

// V_CVT_{U32,I32}_F32 truncates toward zero and saturates before converting. Clamp the
// float input to the largest representable in-range f32 first: 2^32 - 256 for U32 and
// 2^31 - 128 for I32. This keeps every OpConvertFTo* input in SPIR-V's defined domain.
KYTY_RECOMPILER_FUNC(Recompile_VCvtF32ToInteger_SVdstSVsrc0)
{
	const auto& inst                = code.GetInstructions().At(index);
	const bool  unsigned_conversion = inst.type == ShaderInstructionType::VCvtU32F32;
	if ((!unsigned_conversion && inst.type != ShaderInstructionType::VCvtI32F32) || param[0] == nullptr ||
	    std::strcmp(param[0], unsigned_conversion ? "U32" : "I32") != 0)
	{
		return false;
	}

	const String8 index_str = String8::FromPrintf("%u", index);
	if (!operand_is_variable(inst.dst))
	{
		KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n");
	}
	// CLAMP only enables INEXACT exceptions here, and OMOD does not apply to an integer result.

	const auto dst_value = operand_variable_to_str(inst.dst);
	if (dst_value.type != SpirvType::Float)
	{
		KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value.type != SpirvType::Float condition ignored (continuing)\n");
	}

	String8 load0;
	if (!operand_load_float(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}

	static const char* unsigned_text = R"(
    <load0>
    %vcvt_nan_<index> = OpIsNan %bool %t0_<index>
    %vcvt_nan_safe_<index> = OpSelect %float %vcvt_nan_<index> %float_0_000000 %t0_<index>
    %vcvt_u32_max_f32_<index> = OpBitcast %float %<u32_max_f32_bits>
    %vcvt_u32_high_<index> = OpFOrdGreaterThan %bool %vcvt_nan_safe_<index> %vcvt_u32_max_f32_<index>
    %vcvt_u32_low_<index> = OpFOrdLessThan %bool %vcvt_nan_safe_<index> %float_0_000000
    %vcvt_u32_nonnegative_<index> = OpSelect %float %vcvt_u32_low_<index> %float_0_000000 %vcvt_nan_safe_<index>
    %vcvt_u32_safe_<index> = OpSelect %float %vcvt_u32_high_<index> %vcvt_u32_max_f32_<index> %vcvt_u32_nonnegative_<index>
    %vcvt_u32_converted_<index> = OpConvertFToU %uint %vcvt_u32_safe_<index>
    %vcvt_u32_saturated_<index> = OpSelect %uint %vcvt_u32_high_<index> %<u32_max> %vcvt_u32_converted_<index>
    %vcvt_result_<index> = OpSelect %uint %vcvt_nan_<index> %uint_0 %vcvt_u32_saturated_<index>
)";
	static const char* signed_text   = R"(
    <load0>
    %vcvt_nan_<index> = OpIsNan %bool %t0_<index>
    %vcvt_nan_safe_<index> = OpSelect %float %vcvt_nan_<index> %float_0_000000 %t0_<index>
    %vcvt_i32_min_f32_<index> = OpBitcast %float %<i32_min_f32_bits>
    %vcvt_i32_max_f32_<index> = OpBitcast %float %<i32_max_f32_bits>
    %vcvt_i32_low_<index> = OpFOrdLessThan %bool %vcvt_nan_safe_<index> %vcvt_i32_min_f32_<index>
    %vcvt_i32_high_<index> = OpFOrdGreaterThan %bool %vcvt_nan_safe_<index> %vcvt_i32_max_f32_<index>
    %vcvt_i32_min_clamped_<index> = OpSelect %float %vcvt_i32_low_<index> %vcvt_i32_min_f32_<index> %vcvt_nan_safe_<index>
    %vcvt_i32_safe_<index> = OpSelect %float %vcvt_i32_high_<index> %vcvt_i32_max_f32_<index> %vcvt_i32_min_clamped_<index>
    %vcvt_i32_converted_<index> = OpConvertFToS %int %vcvt_i32_safe_<index>
    %vcvt_i32_bits_<index> = OpBitcast %uint %vcvt_i32_converted_<index>
    %vcvt_i32_low_saturated_<index> = OpSelect %uint %vcvt_i32_low_<index> %<i32_min> %vcvt_i32_bits_<index>
    %vcvt_i32_saturated_<index> = OpSelect %uint %vcvt_i32_high_<index> %<i32_max> %vcvt_i32_low_saturated_<index>
    %vcvt_result_<index> = OpSelect %uint %vcvt_nan_<index> %uint_0 %vcvt_i32_saturated_<index>
)";
	static const char* store_text    = R"(
    %vcvt_exec_<index> = OpLoad %uint %exec_lo
    %vcvt_active_<index> = OpINotEqual %bool %vcvt_exec_<index> %uint_0
    %vcvt_value_<index> = OpBitcast %float %vcvt_result_<index>
    %vcvt_old_<index> = OpLoad %float %<dst>
    %vcvt_selected_<index> = OpSelect %float %vcvt_active_<index> %vcvt_value_<index> %vcvt_old_<index>
           OpStore %<dst> %vcvt_selected_<index>
)";

	String8 conversion(unsigned_conversion ? unsigned_text : signed_text);
	*dst_source += conversion.ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<u32_max_f32_bits>", spirv->GetConstantUint(0x4f7fffffu))
	                   .ReplaceStr("<u32_max>", spirv->GetConstantUint(0xffffffffu))
	                   .ReplaceStr("<i32_min_f32_bits>", spirv->GetConstantUint(0xcf000000u))
	                   .ReplaceStr("<i32_max_f32_bits>", spirv->GetConstantUint(0x4effffffu))
	                   .ReplaceStr("<i32_min>", spirv->GetConstantUint(0x80000000u))
	                   .ReplaceStr("<i32_max>", spirv->GetConstantUint(0x7fffffffu))
	                   .ReplaceStr("<index>", index_str);
	*dst_source += String8(store_text).ReplaceStr("<dst>", dst_value.value).ReplaceStr("<index>", index_str);

	return true;
}

/* XXX: U32, I32, UbyteX, F16 */
KYTY_RECOMPILER_FUNC(Recompile_VCvtF32_XXX_SVdstSVsrc0)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }

	auto dst_value = operand_variable_to_str(inst.dst);

	if (dst_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value.type != SpirvType::Float condition ignored (continuing)\n"); }

	String8 load0;

	if (!operand_load_uint(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}

	// TODO() check VSKIP
	// TODO() check SP_ROUND

	static const char* text = R"(
    <load0>
    <param0>
    <param1>
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_hi_u_<index> = OpLoad %uint %exec_hi ; unused
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %exec_keep_<index> = OpLoad %float %<dst>
               OpStore %<dst> %t_<index>
              <multiply>
              <clamp>
        %exec_new_<index> = OpLoad %float %<dst>
        %exec_val_<index> = OpSelect %float %exec_lo_b_<index> %exec_new_<index> %exec_keep_<index>
               OpStore %<dst> %exec_val_<index>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<multiply>", FloatOutputModifier(spirv, inst))
	                   .ReplaceStr("<clamp>", FloatClampModifier(spirv, inst.dst.clamp))
	                   .ReplaceStr("<dst>", dst_value.value)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<param0>", param[0])
	                   .ReplaceStr("<param1>", (param[1] == nullptr ? "" : param[1]))
	                   .ReplaceStr("<index>", index_str);

	return true;
}

KYTY_RECOMPILER_FUNC(Recompile_VCvtOffF32I4_SVdstSVsrc0)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }

	const auto dst_value = operand_variable_to_str(inst.dst);
	if (dst_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value.type != SpirvType::Float condition ignored (continuing)\n"); }

	String8 load0;
	if (!operand_load_uint(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}

	static const char* text = R"(
    <load0>
    <param0>
    <param1>
    %ti_<index> = OpBitcast %int %t0_<index>
    %tn_<index> = OpBitFieldSExtract %int %ti_<index> %int_0 %int_4
    %tf_<index> = OpConvertSToF %float %tn_<index>
    %t_<index> = OpFMul %float %tf_<index> %float_0_062500
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_hi_u_<index> = OpLoad %uint %exec_hi ; unused
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %exec_keep_<index> = OpLoad %float %<dst>
               OpStore %<dst> %t_<index>
              <multiply>
              <clamp>
        %exec_new_<index> = OpLoad %float %<dst>
        %exec_val_<index> = OpSelect %float %exec_lo_b_<index> %exec_new_<index> %exec_keep_<index>
               OpStore %<dst> %exec_val_<index>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<multiply>", FloatOutputModifier(spirv, inst))
	                   .ReplaceStr("<clamp>", FloatClampModifier(spirv, inst.dst.clamp))
	                   .ReplaceStr("<dst>", dst_value.value)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<param0>", param[0])
	                   .ReplaceStr("<param1>", (param[1] == nullptr ? "" : param[1]))
	                   .ReplaceStr("<index>", index_str);

	return true;
}

/* XXX: Sad, Bfe, MadU32U24 */
KYTY_RECOMPILER_FUNC(Recompile_V_XXX_U32_VdstVsrc0Vsrc1Vsrc2)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0;
	String8 load1;
	String8 load2;

	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }
	// OMOD and CLAMP apply to floating-point results only (ISA 6.2); an
	// integer operation ignores these VOP3 encoding bits.

	auto dst_value = operand_variable_to_str(inst.dst);

	if (dst_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value.type != SpirvType::Float condition ignored (continuing)\n"); }

	if (!operand_load_uint(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}
	if (!operand_load_uint(spirv, inst.src[1], "t1_<index>", index_str, &load1))
	{
		return false;
	}
	if (!operand_load_uint(spirv, inst.src[2], "t2_<index>", index_str, &load2))
	{
		return false;
	}

	// TODO() check VSKIP
	// TODO() Sad: use only lower 16 bits of Vaccum

	static const char* text = R"(
               <load0>
               <load1>
               <load2>
               <param0>
               <param1>
               <param2>
               <param3>
         %tf_<index> = OpBitcast %float %t_<index>
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_hi_u_<index> = OpLoad %uint %exec_hi ; unused
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %tdst_<index> = OpLoad %float %<dst>
        %tval_<index> = OpSelect %float %exec_lo_b_<index> %tf_<index> %tdst_<index>
               OpStore %<dst> %tval_<index>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<dst>", dst_value.value)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<load2>", load2)
	                   .ReplaceStr("<param0>", param[0])
	                   .ReplaceStr("<param1>", param[1])
	                   .ReplaceStr("<param2>", (param[2] == nullptr ? "" : param[2]))
	                   .ReplaceStr("<param3>", (param[3] == nullptr ? "" : param[3]))
	                   .ReplaceStr("<index>", index_str);

	return true;
}

/* XXX: Add, Sub, Subrev */
KYTY_RECOMPILER_FUNC(Recompile_V_XXX_U32_VdstSdst2Vsrc0Vsrc1)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 load0;
	String8 load1;

	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }
	if (!operand_is_variable(inst.dst2)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst2) condition ignored (continuing)\n"); }

	auto dst_value   = operand_variable_to_str(inst.dst);
	auto dst2_value0 = operand_variable_to_str(inst.dst2, 0);

	if (operand_is_exec(inst.dst2)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: operand_is_exec(inst.dst2) condition ignored (continuing)\n"); }

	if (dst_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value.type != SpirvType::Float condition ignored (continuing)\n"); }
	if (dst2_value0.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst2_value0.type != SpirvType::Uint condition ignored (continuing)\n"); }

	// A wave32 carry writes one word; the adjacent scalar word keeps its value.
	const bool single_vcc_hi = inst.dst2.type == ShaderOperandType::VccHi && inst.dst2.size == 1;
	const auto clear_high = single_vcc_hi || spirv->NativeWave32()
	                            ? String8 {}
	                            : String8("OpStore %<dst2_1> %uint_0").ReplaceStr("<dst2_1>", operand_variable_to_str(inst.dst2, 1).value);

	if (!operand_load_uint(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}
	if (!operand_load_uint(spirv, inst.src[1], "t1_<index>", index_str, &load1))
	{
		return false;
	}

	// TODO() check VSKIP
	// TODO() check EXEC

	static const char* text = R"(
              <load0>
              <load1>
        <param>
        %t208_<index> = OpCompositeExtract %uint %t_<index> 1
        %t209_<index> = OpCompositeExtract %uint %t_<index> 0
        %t210_<index> = OpBitcast %float %t209_<index>
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_hi_u_<index> = OpLoad %uint %exec_hi ; unused
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %carry_old_<index> = OpLoad %float %<dst>
        %carry_dst_<index> = OpSelect %float %exec_lo_b_<index> %t210_<index> %carry_old_<index>
               OpStore %<dst> %carry_dst_<index>
        %t213_<index> = OpSelect %uint %exec_lo_b_<index> %t208_<index> %uint_0
               OpStore %<dst2_0> %t213_<index>
               <clear_high>
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<dst>", dst_value.value)
	                   .ReplaceStr("<dst2_0>", dst2_value0.value)
	                   .ReplaceStr("<clear_high>", clear_high)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<param>", param[0])
	                   .ReplaceStr("<index>", index_str);

	return true;
}

KYTY_RECOMPILER_FUNC(Recompile_V_XXX_U32_VdstSdst2Vsrc0Vsrc1Ssrc2)
{
	const auto& inst = code.GetInstructions().At(index);
	const bool native_wave32 = spirv->NativeWave32();
	const bool borrow = inst.type == ShaderInstructionType::VSubrevCoCiU32 || inst.type == ShaderInstructionType::VSubCoCiU32;
	if (borrow && !ShaderReverseBorrowMaskHasProvenance(code, index, native_wave32))
	{
		return false;
	}
	const bool single_source = inst.src[2].type == ShaderOperandType::VccHi && inst.src[2].size == 1;
	const bool single_destination = inst.dst2.type == ShaderOperandType::VccHi && inst.dst2.size == 1;
	if ((!native_wave32 && (single_source || single_destination)) || (!single_source && inst.src[2].size != 2) ||
	    (!single_destination && inst.dst2.size != 2))
	{
		return false;
	}
	if (borrow &&
	    (inst.dst.clamp || inst.dst.multiplier != 1.0f || inst.src[0].negate || inst.src[0].absolute || inst.src[1].negate ||
	     inst.src[1].absolute || inst.src[2].negate || inst.src[2].absolute))
	{
		// V_SUB(REV)_CO_CI_U32 is integer arithmetic. Its VOP3B clamp and
		// source/output modifiers have distinct ISA semantics, so do not
		// silently inherit the shared emitter's warning-only behavior.
		return false;
	}

	String8 load0;
	String8 load1;
	String8 load2;

	String8 index_str = String8::FromPrintf("%u", index);

	if (!operand_is_variable(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) condition ignored (continuing)\n"); }
	if (!operand_is_variable(inst.dst2)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst2) condition ignored (continuing)\n"); }
	// OMOD and CLAMP apply to floating-point results only (ISA 6.2); an
	// integer operation ignores these VOP3 encoding bits.

	auto dst_value   = operand_variable_to_str(inst.dst);
	auto dst2_value0 = single_destination ? operand_variable_to_str(inst.dst2) : operand_variable_to_str(inst.dst2, 0);
	auto dst2_value1 = native_wave32 ? SpirvValue {} : operand_variable_to_str(inst.dst2, 1);

	if (operand_is_exec(inst.dst2)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: operand_is_exec(inst.dst2) condition ignored (continuing)\n"); }
	if (dst_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value.type != SpirvType::Float condition ignored (continuing)\n"); }
	if (dst2_value0.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst2_value0.type != SpirvType::Uint condition ignored (continuing)\n"); }

	if (!operand_load_uint(spirv, inst.src[0], "t0_<index>", index_str, &load0))
	{
		return false;
	}
	if (!operand_load_uint(spirv, inst.src[1], "t1_<index>", index_str, &load1))
	{
		return false;
	}
	if (!spirv->EmitNativeMaskBit(inst.src[2], "t2_" + index_str, &load2))
	{
		return false;
	}

	// V_ADD_CO_CI_U32 uses the VOP3B scalar source as a per-lane carry-in.
	// The shared addc helper returns the modular sum and carry-out as uvec2.
	static const char* add_text = R"(
              <load0>
              <load1>
              <load2>
        %t_<index> = OpFunctionCall %v2uint %addc %t0_<index> %t1_<index> %t2_<index>
        %t208_<index> = OpCompositeExtract %uint %t_<index> 1
        %t209_<index> = OpCompositeExtract %uint %t_<index> 0
        %t210_<index> = OpBitcast %float %t209_<index>
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_hi_u_<index> = OpLoad %uint %exec_hi ; unused
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %carry_old_<index> = OpLoad %float %<dst>
        %carry_dst_<index> = OpSelect %float %exec_lo_b_<index> %t210_<index> %carry_old_<index>
               OpStore %<dst> %carry_dst_<index>
        %t213_<index> = OpSelect %uint %exec_lo_b_<index> %t208_<index> %uint_0
               OpStore %<dst2_0> %t213_<index>
               <clear_high>
)";
	// The mask accessor supplies the selected guest lane's borrow-in bit. The
	// borrow-out is minuend < subtrahend + borrow-in without wrapping (ISA 12.7).
	static const char* borrow_text = R"(
              <load0>
              <load1>
              <load2>
        %subrev_carry_nonzero_<index> = OpINotEqual %bool %t2_<index> %uint_0
        %subrev_carry_<index> = OpSelect %uint %subrev_carry_nonzero_<index> %uint_1 %uint_0
        %subrev_base_<index> = OpISubBorrow %ResTypeU <minuend> <subtrahend>
        %subrev_value_<index> = OpCompositeExtract %uint %subrev_base_<index> 0
        %subrev_base_borrow_<index> = OpCompositeExtract %uint %subrev_base_<index> 1
        %subrev_adjusted_<index> = OpISubBorrow %ResTypeU %subrev_value_<index> %subrev_carry_<index>
        %subrev_result_<index> = OpCompositeExtract %uint %subrev_adjusted_<index> 0
        %subrev_adjusted_borrow_<index> = OpCompositeExtract %uint %subrev_adjusted_<index> 1
        %subrev_borrow_<index> = OpBitwiseOr %uint %subrev_base_borrow_<index> %subrev_adjusted_borrow_<index>
        %t_<index> = OpCompositeConstruct %v2uint %subrev_result_<index> %subrev_borrow_<index>
        %t208_<index> = OpCompositeExtract %uint %t_<index> 1
        %t209_<index> = OpCompositeExtract %uint %t_<index> 0
        %t210_<index> = OpBitcast %float %t209_<index>
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_hi_u_<index> = OpLoad %uint %exec_hi ; unused
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
        %subrev_old_dst_<index> = OpLoad %float %<dst>
        %subrev_dst_<index> = OpSelect %float %exec_lo_b_<index> %t210_<index> %subrev_old_dst_<index>
               OpStore %<dst> %subrev_dst_<index>
        %t213_<index> = OpSelect %uint %exec_lo_b_<index> %t208_<index> %uint_0
               OpStore %<dst2_0> %t213_<index>
               <clear_high>
)";
	const char* text = nullptr;
	switch (inst.type)
	{
		case ShaderInstructionType::VAddCoCiU32: text = add_text; break;
		case ShaderInstructionType::VSubrevCoCiU32:
		case ShaderInstructionType::VSubCoCiU32: text = borrow_text; break;
		default: return false;
	}
	const bool reverse = inst.type == ShaderInstructionType::VSubrevCoCiU32;
	// A wave32 carry writes one word. The adjacent scalar word can hold
	// another live mask, including a comparison explicitly stored in VCC_HI.
	const auto clear_high = native_wave32 ? String8 {} : String8("OpStore %<dst2_1> %uint_0").ReplaceStr("<dst2_1>", dst2_value1.value);
	*dst_source += String8(text)
	                   .ReplaceStr("<dst>", dst_value.value)
	                   .ReplaceStr("<dst2_0>", dst2_value0.value)
	                   .ReplaceStr("<clear_high>", clear_high)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<load2>", load2)
	                   .ReplaceStr("<minuend>", reverse ? "%t1_<index>" : "%t0_<index>")
	                   .ReplaceStr("<subtrahend>", reverse ? "%t0_<index>" : "%t1_<index>")
	                   .ReplaceStr("<index>", index_str);

	return true;
}

KYTY_RECOMPILER_FUNC(Recompile_VMadU64U32_Vdst2Sdst2Vsrc0Vsrc1Vsrc2Pair)
{
	const auto& inst = code.GetInstructions().At(index);

	if (!operand_is_variable(inst.dst) || !operand_is_variable(inst.dst2)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_variable(inst.dst) || !operand_is_variable(inst.dst2) condition ignored (continuing)\n"); }
	if (inst.dst.size != 2 || inst.dst2.size != 2 || inst.src[2].size != 2) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: inst.dst.size != 2 || inst.dst2.size != 2 || inst.src[2].size != 2 condition ignored (continuing)\n"); }
	// OMOD and CLAMP apply to floating-point results only (ISA 6.2); an
	// integer operation ignores these VOP3 encoding bits.
	if (operand_is_exec(inst.dst2)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: operand_is_exec(inst.dst2) condition ignored (continuing)\n"); }

	const String8 index_str = String8::FromPrintf("%u", index);
	const auto    dst_lo    = operand_variable_to_str(inst.dst, 0);
	const auto    dst_hi    = operand_variable_to_str(inst.dst, 1);
	const auto    carry_lo  = operand_variable_to_str(inst.dst2, 0);
	const auto    carry_hi  = operand_variable_to_str(inst.dst2, 1);

	if (dst_lo.type != SpirvType::Float || dst_hi.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_lo.type != SpirvType::Float || dst_hi.type != SpirvType::Float condition ignored (continuing)\n"); }
	if (carry_lo.type != SpirvType::Uint || carry_hi.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: carry_lo.type != SpirvType::Uint || carry_hi.type != SpirvType::Uint condition ignored (continuing)\n"); }

	String8 load0;
	String8 load1;
	String8 load2_lo;
	String8 load2_hi;
	if (!operand_load_uint(spirv, inst.src[0], "tmad0_<index>", index_str, &load0) ||
	    !operand_load_uint(spirv, inst.src[1], "tmad1_<index>", index_str, &load1) ||
	    !operand_load_uint(spirv, inst.src[2], "tadd_lo_<index>", index_str, &load2_lo, 0) ||
	    !operand_load_uint(spirv, inst.src[2], "tadd_hi_<index>", index_str, &load2_hi, 1))
	{
		return false;
	}

	static const char* text = R"(
          <load0>
          <load1>
          <load2_lo>
          <load2_hi>
          %tmul_<index> = OpUMulExtended %ResTypeU %tmad0_<index> %tmad1_<index>
          %tmul_lo_<index> = OpCompositeExtract %uint %tmul_<index> 0
          %tmul_hi_<index> = OpCompositeExtract %uint %tmul_<index> 1
          %tsum_lo_pair_<index> = OpIAddCarry %ResTypeU %tmul_lo_<index> %tadd_lo_<index>
          %tsum_lo_<index> = OpCompositeExtract %uint %tsum_lo_pair_<index> 0
          %tcarry_lo_<index> = OpCompositeExtract %uint %tsum_lo_pair_<index> 1
          %tsum_hi_base_pair_<index> = OpIAddCarry %ResTypeU %tmul_hi_<index> %tadd_hi_<index>
          %tsum_hi_base_<index> = OpCompositeExtract %uint %tsum_hi_base_pair_<index> 0
          %tcarry_hi_base_<index> = OpCompositeExtract %uint %tsum_hi_base_pair_<index> 1
          %tsum_hi_pair_<index> = OpIAddCarry %ResTypeU %tsum_hi_base_<index> %tcarry_lo_<index>
          %tsum_hi_<index> = OpCompositeExtract %uint %tsum_hi_pair_<index> 0
          %tcarry_hi_extra_<index> = OpCompositeExtract %uint %tsum_hi_pair_<index> 1
          %tcarry_out_<index> = OpBitwiseOr %uint %tcarry_hi_base_<index> %tcarry_hi_extra_<index>
          %tresult_lo_<index> = OpBitcast %float %tsum_lo_<index>
          %tresult_hi_<index> = OpBitcast %float %tsum_hi_<index>
          %texec_mad_<index> = OpLoad %uint %exec_lo
          %tactive_mad_<index> = OpINotEqual %bool %texec_mad_<index> %uint_0
          %tdst_old_lo_<index> = OpLoad %float %<dst_lo>
          %tdst_old_hi_<index> = OpLoad %float %<dst_hi>
          %tdst_active_lo_<index> = OpSelect %float %tactive_mad_<index> %tresult_lo_<index> %tdst_old_lo_<index>
          %tdst_active_hi_<index> = OpSelect %float %tactive_mad_<index> %tresult_hi_<index> %tdst_old_hi_<index>
          OpStore %<dst_lo> %tdst_active_lo_<index>
          OpStore %<dst_hi> %tdst_active_hi_<index>
          %tcarry_active_<index> = OpSelect %uint %tactive_mad_<index> %tcarry_out_<index> %uint_0
          OpStore %<carry_lo> %tcarry_active_<index>
          OpStore %<carry_hi> %uint_0
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<load0>", load0)
	                   .ReplaceStr("<load1>", load1)
	                   .ReplaceStr("<load2_lo>", load2_lo)
	                   .ReplaceStr("<load2_hi>", load2_hi)
	                   .ReplaceStr("<dst_lo>", dst_lo.value)
	                   .ReplaceStr("<dst_hi>", dst_hi.value)
	                   .ReplaceStr("<carry_lo>", carry_lo.value)
	                   .ReplaceStr("<carry_hi>", carry_hi.value)
	                   .ReplaceStr("<index>", index_str);

	return true;
}

// V_LSHLREV_B64 / V_LSHRREV_B64 / V_ASHRREV_I64: D.u64 = S1.u64 shifted by S0.u[5:0] (RDNA2 ISA), in 32-bit halves.
// Bit 5 of the count moves a whole half; the cross-half term is zero for a count of 0 mod 32, which no 32-bit shift reaches.
KYTY_RECOMPILER_FUNC(Recompile_VShiftB64_Vdst2Vsrc0Vsrc1Pair)
{
	const auto& inst = code.GetInstructions().At(index);
	if (!operand_is_variable(inst.dst) || inst.dst.size != 2 || inst.src[1].size != 2)
	{
		return false;
	}
	const String8 index_str = String8::FromPrintf("%u", index);
	const auto    dst_lo    = operand_variable_to_str(inst.dst, 0);
	const auto    dst_hi    = operand_variable_to_str(inst.dst, 1);
	const auto    c0        = spirv->GetConstantUint(0u);
	const auto    c31       = spirv->GetConstantUint(31u);
	const auto    c32       = spirv->GetConstantUint(32u);
	if (dst_lo.type != SpirvType::Float || dst_hi.type != SpirvType::Float || c0 == "unknown_uint_constant" ||
	    c31 == "unknown_uint_constant" || c32 == "unknown_uint_constant")
	{
		return false;
	}
	String8 load_count;
	String8 load_lo;
	String8 load_hi;
	if (!operand_load_uint(spirv, inst.src[0], "tsh_c_<index>", index_str, &load_count) ||
	    !operand_load_uint(spirv, inst.src[1], "tsh_lo_<index>", index_str, &load_lo, 0) ||
	    !operand_load_uint(spirv, inst.src[1], "tsh_hi_<index>", index_str, &load_hi, 1))
	{
		return false;
	}
	static const char* prologue = R"(
          <load_count>
          <load_lo>
          <load_hi>
          %tsh_t_<index> = OpBitwiseAnd %uint %tsh_c_<index> %<c31>
          %tsh_bigm_<index> = OpBitwiseAnd %uint %tsh_c_<index> %<c32>
          %tsh_big_<index> = OpINotEqual %bool %tsh_bigm_<index> %<c0>
          %tsh_zero_<index> = OpIEqual %bool %tsh_t_<index> %<c0>
          %tsh_inv_<index> = OpISub %uint %<c32> %tsh_t_<index>
          %tsh_invm_<index> = OpBitwiseAnd %uint %tsh_inv_<index> %<c31>
)";
	// Each body leaves %tsh_rlo_<index> and %tsh_rhi_<index>.
	static const char* left = R"(
          %tsh_ls_<index> = OpShiftLeftLogical %uint %tsh_lo_<index> %tsh_t_<index>
          %tsh_hs_<index> = OpShiftLeftLogical %uint %tsh_hi_<index> %tsh_t_<index>
          %tsh_x_<index> = OpShiftRightLogical %uint %tsh_lo_<index> %tsh_invm_<index>
          %tsh_xz_<index> = OpSelect %uint %tsh_zero_<index> %<c0> %tsh_x_<index>
          %tsh_hsm_<index> = OpBitwiseOr %uint %tsh_hs_<index> %tsh_xz_<index>
          %tsh_rlo_<index> = OpSelect %uint %tsh_big_<index> %<c0> %tsh_ls_<index>
          %tsh_rhi_<index> = OpSelect %uint %tsh_big_<index> %tsh_ls_<index> %tsh_hsm_<index>
)";
	static const char* right = R"(
          %tsh_ls_<index> = OpShiftRightLogical %uint %tsh_lo_<index> %tsh_t_<index>
          %tsh_hs_<index> = <hi_shift> %uint %tsh_hi_<index> %tsh_t_<index>
          %tsh_x_<index> = OpShiftLeftLogical %uint %tsh_hi_<index> %tsh_invm_<index>
          %tsh_xz_<index> = OpSelect %uint %tsh_zero_<index> %<c0> %tsh_x_<index>
          %tsh_lsm_<index> = OpBitwiseOr %uint %tsh_ls_<index> %tsh_xz_<index>
          %tsh_fill_<index> = <fill>
          %tsh_rlo_<index> = OpSelect %uint %tsh_big_<index> %tsh_hs_<index> %tsh_lsm_<index>
          %tsh_rhi_<index> = OpSelect %uint %tsh_big_<index> %tsh_fill_<index> %tsh_hs_<index>
)";
	static const char* store = R"(
          %tsh_flo_<index> = OpBitcast %float %tsh_rlo_<index>
          %tsh_fhi_<index> = OpBitcast %float %tsh_rhi_<index>
          %tsh_exec_<index> = OpLoad %uint %exec_lo
          %tsh_active_<index> = OpINotEqual %bool %tsh_exec_<index> %<c0>
          %tsh_old_lo_<index> = OpLoad %float %<dst_lo>
          %tsh_old_hi_<index> = OpLoad %float %<dst_hi>
          %tsh_new_lo_<index> = OpSelect %float %tsh_active_<index> %tsh_flo_<index> %tsh_old_lo_<index>
          %tsh_new_hi_<index> = OpSelect %float %tsh_active_<index> %tsh_fhi_<index> %tsh_old_hi_<index>
          OpStore %<dst_lo> %tsh_new_lo_<index>
          OpStore %<dst_hi> %tsh_new_hi_<index>
)";
	const bool arithmetic = inst.type == ShaderInstructionType::VAshrrevI64;
	String8    body       = inst.type == ShaderInstructionType::VLshlrevB64 ? String8(left) : String8(right);
	body = body.ReplaceStr("<hi_shift>", arithmetic ? "OpShiftRightArithmetic" : "OpShiftRightLogical")
	           .ReplaceStr("<fill>", arithmetic ? "OpShiftRightArithmetic %uint %tsh_hi_<index> %<c31>" : "OpCopyObject %uint %<c0>");
	*dst_source += (String8(prologue) + body + String8(store))
	                   .ReplaceStr("<load_count>", load_count)
	                   .ReplaceStr("<load_lo>", load_lo)
	                   .ReplaceStr("<load_hi>", load_hi)
	                   .ReplaceStr("<dst_lo>", dst_lo.value)
	                   .ReplaceStr("<dst_hi>", dst_hi.value)
	                   .ReplaceStr("<c0>", c0)
	                   .ReplaceStr("<c31>", c31)
	                   .ReplaceStr("<c32>", c32)
	                   .ReplaceStr("<index>", index_str);
	return true;
}

KYTY_RECOMPILER_FUNC(Recompile_Fetch)
{
	const auto& inst = code.GetInstructions().At(index);

	const auto* input_info = spirv->GetVsInputInfo();

	if (input_info == nullptr || !input_info->fetch_embedded) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: input_info == nullptr || !input_info->fetch_embedded condition ignored (continuing)\n"); }

	if (input_info != nullptr && input_info->fetch_embedded && inst.dst.type == ShaderOperandType::Vgpr &&
	    inst.src[2].type == ShaderOperandType::IntegerInlineConstant)
	{
		int attrib_id = inst.src[2].constant.i;

		EXIT_IF(attrib_id < 0 || attrib_id >= input_info->resources_num || attrib_id >= ShaderVertexInputInfo::RES_MAX);

		const auto& r = input_info->resources_dst[attrib_id];
		const auto format = VulkanResolveGen5VertexInputFormat(input_info->resources[attrib_id].Format());

		if (inst.dst.size < 1 || inst.dst.size > 4 || r.registers_num < inst.dst.size || r.registers_num > 4)
		{
			KYTY_LOG_DEBUG("WARNING: invalid embedded fetch width in shader (continuing)\n");
		}

		if (format.numeric_class == VulkanVertexInputNumericClass::Uint)
		{
			// Integer attributes land in the VGPRs as raw bits.
			EXIT_IF(inst.dst.size < 1 || r.registers_num < inst.dst.size || r.registers_num > 4);
			if (r.registers_num == 1)
			{
				*dst_source += String8::FromPrintf("%%tfetch_uint_%u = OpLoad %%uint %%attr%d\n"
				                                  "%%tfetch_uint_bits_%u = OpBitcast %%float %%tfetch_uint_%u\n"
				                                  "OpStore %%v%d %%tfetch_uint_bits_%u\n",
				                                  index, attrib_id, index, index, inst.dst.register_id, index);
				return true;
			}
			*dst_source += String8::FromPrintf("%%tfetch_uvec_%u = OpLoad %%v%duint %%attr%d\n", index, r.registers_num, attrib_id);
			for (int component = 0; component < inst.dst.size; component++)
			{
				*dst_source += String8::FromPrintf("%%tfetch_uvec_%u_%d = OpCompositeExtract %%uint %%tfetch_uvec_%u %d\n"
				                                  "%%tfetch_uvec_bits_%u_%d = OpBitcast %%float %%tfetch_uvec_%u_%d\n"
				                                  "OpStore %%v%d %%tfetch_uvec_bits_%u_%d\n",
				                                  index, component, index, component, index, component, index, component,
				                                  inst.dst.register_id + component, index, component);
			}
			return true;
		}

		if (r.registers_num > inst.dst.size)
		{
			const String8 index_str = String8::FromPrintf("%d_%u", attrib_id, index);
			const String8 vector_type =
			    String8::FromPrintf("v%dfloat", r.registers_num);
			const String8 value_id = String8::FromPrintf("tfetch_prefix_%s", index_str.c_str());

			*dst_source += String8::FromPrintf("%%%s = OpLoad %%%s %%attr%d\n", value_id.c_str(), vector_type.c_str(), attrib_id);
			for (int component = 0; component < inst.dst.size; component++)
			{
				const String8 component_id =
				    String8::FromPrintf("tfetch_prefix_component_%s_%d", index_str.c_str(), component);
				*dst_source += String8::FromPrintf("%%%s = OpCompositeExtract %%float %%%s %d\n"
				                                  "OpStore %%v%d %%%s\n",
				                                  component_id.c_str(), value_id.c_str(), component,
				                                  inst.dst.register_id + component, component_id.c_str());
			}
			return true;
		}

		String8 text;

		switch (r.registers_num)
		{
			case 1:
				text = R"(
				         %t1_<index> = OpLoad %float %<attr>
				                       OpStore %temp_float %t1_<index>
				         %t2_<index> = OpFunctionCall %void %fetch_f1_f1_ %<p0> %temp_float
				)";
				break;
			case 2:
				text = R"(
				         %t1_<index> = OpLoad %v2float %<attr>
				                       OpStore %temp_v2float %t1_<index>
				         %t2_<index> = OpFunctionCall %void %fetch_f1_f1_vf2_ %<p0> %<p1> %temp_v2float
				)";
				break;
			case 3:
				text = R"(
				         %t1_<index> = OpLoad %v3float %<attr>
				                       OpStore %temp_v3float %t1_<index>
				         %t2_<index> = OpFunctionCall %void %fetch_f1_f1_f1_vf3_ %<p0> %<p1> %<p2> %temp_v3float
				)";
				break;
			case 4:
				text = R"(
				         %t1_<index> = OpLoad %v4float %<attr>
				                       OpStore %temp_v4float %t1_<index>
				         %t2_<index> = OpFunctionCall %void %fetch_f1_f1_f1_f1_vf4_ %<p0> %<p1> %<p2> %<p3> %temp_v4float
				)";
				break;
			default:
				KYTY_LOG_DEBUG("WARNING: invalid registers_num %d in shader (continuing)\n", r.registers_num);
				break;
		}

		*dst_source += String8(text)
		                   .ReplaceStr("<index>", String8::FromPrintf("%d_%u", attrib_id, index))
		                   .ReplaceStr("<p0>", String8::FromPrintf("v%d", inst.dst.register_id + 0))
		                   .ReplaceStr("<p1>", String8::FromPrintf("v%d", inst.dst.register_id + 1))
		                   .ReplaceStr("<p2>", String8::FromPrintf("v%d", inst.dst.register_id + 2))
		                   .ReplaceStr("<p3>", String8::FromPrintf("v%d", inst.dst.register_id + 3))
		                   .ReplaceStr("<attr>", String8::FromPrintf("attr%d", attrib_id));

		return true;
	}

	return false;
}

KYTY_RECOMPILER_FUNC(Recompile_Inject_Debug)
{
	const auto& inst = code.GetInstructions().At(index);

	String8 index_str = String8::FromPrintf("%u", index);

	bool injected = false;
	int  str_id   = 0;
	for (const auto& c: code.GetDebugPrintfs())
	{
		if (c.pc == inst.pc)
		{
			Core::StringList8 loads;
			Core::StringList8 params;
			int               arg_id = 0;
			EXIT_IF(c.args.Size() != c.types.Size());
			for (const auto& a: c.args)
			{
				auto    type = c.types.At(arg_id);
				String8 load;
				bool    ok        = false;
				String8 result_id = String8::FromPrintf("t_%d_<index>", arg_id);
				switch (type)
				{
					case ShaderDebugPrintf::Type::Uint: ok = operand_load_uint(spirv, a, result_id, index_str, &load); break;
					case ShaderDebugPrintf::Type::Int: ok = operand_load_int(spirv, a, result_id, index_str, &load); break;
					case ShaderDebugPrintf::Type::Float: ok = operand_load_float(spirv, a, result_id, index_str, &load); break;
				}
				if (!ok) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !ok condition ignored (continuing)\n"); }
				loads.Add(load);
				params.Add("%" + result_id);
				arg_id++;
			}

			static const char* text = R"(
                <loads>
     %tt_<index> = OpExtInst %void %NonSemantic_DebugPrintf 1 %printf_str_<str_id> <params>
		)";
			*dst_source += String8(text)
			                   .ReplaceStr("<loads>", loads.Concat("\n"))
			                   .ReplaceStr("<str_id>", String8::FromPrintf("%d", str_id))
			                   .ReplaceStr("<params>", params.Concat(" "))
			                   .ReplaceStr("<index>", index_str);
			injected = true;
		}
		str_id++;
	}

	return injected;
}

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
