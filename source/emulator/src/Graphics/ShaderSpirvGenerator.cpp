#include "Kyty/Core/MagicEnum.h"
#include "ShaderSpirvInternal.h"

#include "ShaderLaneFlow.h"
#include "ShaderSpirvScJoin.h"
#include "Emulator/Graphics/ShaderBufferFormat.h"
#include "Emulator/Graphics/ShaderComputeWaveAnalysis.h"
#include "Emulator/Graphics/ShaderComputeWaveSdwa.h"

#include "ShaderSpirvEmitters.h"
#include "ShaderSpirvTemplates.h"
#include "ShaderNativeWaveInternal.h"
#include "ShaderSpirvSelectionCut.h"
#include "ShaderSpirvStorageWriteMask.h"
#include "ShaderStorageAnalysis.h"

#include "Emulator/Config.h"
#include "Emulator/Graphics/GdsRange.h"
#include "Emulator/Graphics/GraphicsState.h"
#include "Emulator/Graphics/Objects/GpuWritebackPageCache.h"
#include "Emulator/Graphics/Objects/VulkanImageFormat.h"
#include "Emulator/Graphics/ShaderMetadataResourceIndex.h"
#include "Emulator/Graphics/ShaderNggFront.h"
#include "Emulator/Graphics/ShaderStorageImage.h"
#include "Emulator/Graphics/ShaderTranslationCache.h"
#include "Emulator/Graphics/VulkanVertexInputFormat.h"
#include "Emulator/Log.h"

#include <atomic>
#include <cinttypes>
#include <cstdlib>
#include <cstring>

#ifdef KYTY_EMU_ENABLED

KYTY_ENUM_RANGE(Kyty::Libs::Graphics::ShaderInstructionType, 0, static_cast<int>(Kyty::Libs::Graphics::ShaderInstructionType::ZMax));

namespace Kyty::Libs::Graphics {


bool FragmentTapSelection(const ShaderCode& code, const ShaderFragmentTapConfig& config, uint32_t* pc, int* first_register,
                          uint32_t* instruction_index)
{
	if (!config.enabled || pc == nullptr || first_register == nullptr || code.GetType() != ShaderType::Pixel)
	{
		return false;
	}
	const uint64_t code_id = (static_cast<uint64_t>(code.GetHash0()) << 32u) | code.GetCrc32();
	uint32_t ordinal = 0;
	for (const auto& inst: code.GetInstructions())
	{
		if ((config.select_ordinal ? ordinal == config.selector : inst.pc == config.selector) &&
		    inst.dst.type == ShaderOperandType::Vgpr && inst.dst.size > 0)
		{
			static std::atomic_bool logged {false};
			if (!logged.exchange(true, std::memory_order_relaxed))
			{
				KYTY_LOG_DEBUG("KYTY_FS_TAP_SELECTED id=0x%016" PRIx64 " pc=%u ordinal=%u vgpr=%d\n", code_id,
				             inst.pc, ordinal, inst.dst.register_id);
			}
			*pc             = inst.pc;
			*first_register = inst.dst.register_id;
			if (instruction_index != nullptr)
			{
				*instruction_index = ordinal;
			}
			return true;
		}
		ordinal++;
	}
	return false;
}

bool FragmentTapQueryLodSelection(const ShaderCode& code, const ShaderFragmentTapConfig& config, uint32_t instruction_index)
{
	if (!config.query_lod_visualization || instruction_index >= code.GetInstructions().Size())
	{
		return false;
	}
	uint32_t tap_pc       = 0;
	uint32_t tap_index    = 0;
	int      tap_register = 0;
	return FragmentTapSelection(code, config, &tap_pc, &tap_register, &tap_index) && instruction_index == tap_index &&
	       code.GetInstructions().At(instruction_index).type == ShaderInstructionType::ImageSampleB;
}

static int ResolveVertexParameterCount(const ShaderCode& code, const ShaderVertexInputInfo* input_info)
{
	int count = input_info != nullptr ? input_info->export_count : 0;
	for (const auto& inst: code.GetInstructions())
	{
		// ParamN formats pack the Param0..Param31 token as the top byte; the
		// operand tokens are consecutive ordinals, so the tag minus Param0 is
		// the parameter index.
		const uint64_t tag      = inst.format >> 32u;
		const uint64_t channels = inst.format & 0xffffffffu;
		int            required = 0;
		if (tag >= ShaderInstructionFormat::Param0 && tag <= ShaderInstructionFormat::Param31 &&
		    channels == (ShaderInstructionFormat::Param0Vsrc0Vsrc1Vsrc2Vsrc3 & 0xffffffffu))
		{
			required = static_cast<int>(tag - ShaderInstructionFormat::Param0) + 1;
		}
		if (required > count)
		{
			count = required;
		}
	}
	return count;
}

uint32_t SpirvResolveVertexParameterCount(const ShaderCode& code, const ShaderVertexInputInfo* vs_input_info)
{
	return static_cast<uint32_t>(ResolveVertexParameterCount(code, vs_input_info));
}

static bool ShaderInstructionClearsExecLoToZero(const ShaderInstruction& inst)
{
	const bool width_matches =
	    (inst.type == ShaderInstructionType::SMovB32 && inst.format == ShaderInstructionFormat::SVdstSVsrc0) ||
	    (inst.type == ShaderInstructionType::SMovB64 && inst.format == ShaderInstructionFormat::Sdst2Ssrc02);
	return width_matches && inst.dst.type == ShaderOperandType::ExecLo && inst.src_num == 1 &&
	       inst.src[0].type == ShaderOperandType::IntegerInlineConstant && inst.src[0].constant.i == 0;
}

static bool ShaderInstructionClearsWholeExec(const ShaderInstruction& inst, const ShaderPixelInputInfo* pixel_input)
{
	if (!ShaderInstructionClearsExecLoToZero(inst)) { return false; }
	return inst.type == ShaderInstructionType::SMovB64 ||
	       (pixel_input != nullptr && pixel_input->native_wave.guest_wave_size == 32u);
}

static bool ShaderCodeCanDiscard(const ShaderCode& code)
{
	const auto& instructions = code.GetInstructions();
	for (uint32_t index = 0; index < instructions.Size(); ++index)
	{
		const auto& current  = instructions.At(index);
		if (current.type == ShaderInstructionType::Exp && current.format == ShaderInstructionFormat::NullVmDone)
		{
			return true;
		}
		if (index == 0 || index + 1 >= instructions.Size()) { continue; }
		const auto& previous = instructions.At(index - 1);
		const auto& next     = instructions.At(index + 1);
		if (ShaderInstructionClearsExecLoToZero(previous) && current.type == ShaderInstructionType::Exp &&
		    ShaderIsNullMrtDoneFormat(current.format) &&
		    next.type == ShaderInstructionType::SEndpgm)
		{
			return true;
		}
	}
	return false;
}

static bool ShaderIsPixelDepthExport(const ShaderInstruction& inst)
{
	return inst.type == ShaderInstructionType::Exp && (inst.format == ShaderInstructionFormat::PixelZVsrc0Vm ||
	                                                   inst.format == ShaderInstructionFormat::PixelZVsrc0VmDone);
}

bool ShaderHasPixelDepthExport(const ShaderCode& code)
{
	if (code.GetType() != ShaderType::Pixel)
	{
		return false;
	}
	for (const auto& inst: code.GetInstructions())
	{
		if (ShaderIsPixelDepthExport(inst))
		{
			return true;
		}
	}
	return false;
}

// FragDepth requires an exact depth write on every exit that keeps an
// invocation alive. Each S_ENDPGM must close a straight-line block that either
// holds the exact Pixel-Z export or is a discard tail (EXEC cleared, then a
// done export with no components). A branch target may be entered from any branch, so it
// starts a new block; a conditional branch's fall-through only continues its
// own block. Indirect jumps have no static target and are rejected.
static bool ShaderCodeHasSafePixelDepthExport(const ShaderCode& code, const ShaderPixelInputInfo* pixel_input)
{
	if (code.GetType() != ShaderType::Pixel)
	{
		return false;
	}

	const auto label_at = [&code](uint32_t pc)
	{
		for (const auto& label: code.GetLabels())
		{
			if (label.GetDst() == pc) { return true; }
		}
		return false;
	};
	const auto& instructions = code.GetInstructions();
	bool        any_depth    = false;
	bool        block_depth  = false;
	bool        exec_cleared = false;
	bool        exec_empty_or_unknown = false;
	for (uint32_t index = 0; index < instructions.Size(); ++index)
	{
		const auto& inst = instructions.At(index);
		if (label_at(inst.pc))
		{
			block_depth  = false;
			exec_cleared = false;
			exec_empty_or_unknown = false;
		}
		if (inst.type == ShaderInstructionType::Unknown || inst.type == ShaderInstructionType::SSetpcB64 ||
		    inst.type == ShaderInstructionType::SSwappcB64)
		{
			return false;
		}
		if (ShaderIsPixelDepthExport(inst))
		{
			if (inst.src_num != 1 || inst.exp_enable_mask != 0x1u || inst.src[0].type != ShaderOperandType::Vgpr || inst.src[0].size != 1)
			{
				return false;
			}
			any_depth = true;
			// An export issued under an empty EXEC mask proves nothing about
			// lanes that a later restore can make live. Keep a prior valid export
			// when the mask was only narrowed after that export.
			if (!exec_empty_or_unknown) { block_depth = true; }
		}
		if (ShaderInstructionWritesExec(inst))
		{
			const bool exec_zero = ShaderInstructionClearsExecLoToZero(inst);
			exec_cleared = ShaderInstructionClearsWholeExec(inst, pixel_input);
			exec_empty_or_unknown =
			    exec_zero && (inst.type == ShaderInstructionType::SMovB64 || pixel_input == nullptr ||
			                  pixel_input->native_wave.guest_wave_size == 0u || pixel_input->native_wave.guest_wave_size == 32u);
			// Directly assigning zero to EXEC only removes lanes; it cannot introduce
			// lanes that lacked an earlier depth write. Other updates may restore lanes,
			// so require a new Pixel-Z export after them.
			if (!exec_zero) { block_depth = false; }
		}
		if (inst.type == ShaderInstructionType::SEndpgm)
		{
			// With EXEC cleared, a done export of no components (null or an off-off
			// MRT, as ShaderCodeCanDiscard reads it) keeps no lane alive.
			const auto& previous     = instructions.At(index > 0 ? index - 1 : 0);
			const bool  discard_tail = exec_cleared && index > 0 && previous.type == ShaderInstructionType::Exp &&
			                          (previous.format == ShaderInstructionFormat::NullVmDone || ShaderIsNullMrtDoneFormat(previous.format));
			if (inst.format != ShaderInstructionFormat::Empty || (!block_depth && !discard_tail))
			{
				return false;
			}
			block_depth  = false;
			exec_cleared = false;
			exec_empty_or_unknown = false;
		}
	}

	return any_depth && !instructions.IsEmpty() && instructions.At(instructions.Size() - 1).type == ShaderInstructionType::SEndpgm;
}

uint32_t Spirv::GetGraphicsProbeDescriptorSet() const
{
	EXIT_IF(!UsesGraphicsProbeStorage());

	const uint32_t descriptor_set = UsesVertexClipProbe() ? m_vs_input_info->clip_probe_descriptor_set
	                                                    : m_ps_input_info->input0_probe_descriptor_set;
	EXIT_IF(descriptor_set == kVertexClipProbeInvalidDescriptorSet);

	return descriptor_set;
}

namespace {
struct SdwaSelect
{
	uint32_t width;
	uint32_t offset;
	uint32_t field;
};

// DST_SEL 0-3 = BYTE_0-3, 4-5 = WORD_0-1 (ISA table 88).
SdwaSelect SdwaDestinationSelect(const ShaderInstruction& instruction)
{
	static constexpr uint32_t kOffset[] = {0u, 8u, 16u, 24u, 0u, 16u};
	const uint32_t            dst_sel   = (instruction.vop_sdwa_ctrl >> 8u) & 7u;
	const uint32_t            width     = dst_sel < 4u ? 8u : 16u;
	return {width, kOffset[dst_sel], ((1u << width) - 1u) << kOffset[dst_sel]};
}
} // namespace

static int D16ReadComponents(const ShaderInstruction& inst)
{
	return __builtin_popcount(inst.mimg_dmask);
}

bool Spirv::EmitImageReadHalves(const RecompilerFunc* func, uint32_t index, String8* output)
{
	auto& instruction   = m_code.GetInstructions()[index];
	bool  returns_float = false;
	if (func == nullptr || func->type != instruction.type || func->format != instruction.format ||
	    !ImageReadNumericKnown(m_code, index, this, &returns_float))
	{
		return false;
	}
	// RDNA2 ISA 8.1: D16 returns the enabled components as packed 16-bit values, low half first.
	const int vgpr   = instruction.dst.register_id;
	const int count  = D16ReadComponents(instruction);
	const int packed = instruction.dst.size;
	for (int reg = 0; reg < count; reg++)
	{
		*output += String8::FromPrintf("%%d16_old_%u_%d = OpLoad %%float %%v%d\n", index, reg, vgpr + reg);
	}
	// The emitter fills one register per component.
	instruction.dst.size = count;
	String8    whole;
	const bool emitted = func->func(static_cast<int>(index), m_code, &whole, this, func->param, func->scc_check);
	instruction.dst.size = packed;
	if (!emitted)
	{
		return false;
	}
	*output += whole;
	*output += String8::FromPrintf("%%d16_exec_%u = OpLoad %%uint %%exec_lo\n"
	                               "%%d16_active_%u = OpINotEqual %%bool %%d16_exec_%u %%uint_0\n",
	                               index, index, index);
	String8 stores;
	for (int reg = 0; reg < packed; reg++)
	{
		const int low  = vgpr + reg * 2;
		const int high = reg * 2 + 1 < count ? low + 1 : low;
		*output += String8::FromPrintf("%%d16_low_%u_%d = OpLoad %%float %%v%d\n"
		                               "%%d16_high_%u_%d = OpLoad %%float %%v%d\n",
		                               index, reg, low, index, reg, high);
		// An integer format keeps the low 16 bits of each component; the rest convert to binary16.
		*output += returns_float
		               ? String8::FromPrintf("%%d16_pair_%u_%d = OpCompositeConstruct %%v2float %%d16_low_%u_%d %%d16_high_%u_%d\n"
		                                     "%%d16_both_%u_%d = OpExtInst %%uint %%GLSL_std_450 PackHalf2x16 %%d16_pair_%u_%d\n",
		                                     index, reg, index, reg, index, reg, index, reg, index, reg)
		               : String8::FromPrintf("%%d16_low_bits_%u_%d = OpBitcast %%uint %%d16_low_%u_%d\n"
		                                     "%%d16_high_bits_%u_%d = OpBitcast %%uint %%d16_high_%u_%d\n"
		                                     "%%d16_both_%u_%d = OpBitFieldInsert %%uint %%d16_low_bits_%u_%d %%d16_high_bits_%u_%d %%%s %%%s\n",
		                                     index, reg, index, reg, index, reg, index, reg, index, reg, index, reg, index, reg,
		                                     GetConstantUint(16u).c_str(), GetConstantUint(16u).c_str());
		// An odd component count leaves the top half of the last register without a value.
		*output += low == high ? String8::FromPrintf("%%d16_bits_%u_%d = OpBitFieldUExtract %%uint %%d16_both_%u_%d %%%s %%%s\n", index, reg, index,
		                                             reg, GetConstantUint(0u).c_str(), GetConstantUint(16u).c_str())
		                       : String8::FromPrintf("%%d16_bits_%u_%d = OpCopyObject %%uint %%d16_both_%u_%d\n", index, reg, index, reg);
		*output += String8::FromPrintf("%%d16_float_%u_%d = OpBitcast %%float %%d16_bits_%u_%d\n"
		                               "%%d16_value_%u_%d = OpSelect %%float %%d16_active_%u %%d16_float_%u_%d %%d16_old_%u_%d\n",
		                               index, reg, index, reg, index, reg, index, index, reg, index, reg);
		stores += String8::FromPrintf("OpStore %%v%d %%d16_value_%u_%d\n", vgpr + reg, index, reg);
	}
	for (int reg = packed; reg < count; reg++)
	{
		stores += String8::FromPrintf("OpStore %%v%d %%d16_old_%u_%d\n", vgpr + reg, index, reg);
	}
	*output += stores;
	return true;
}

static bool ShaderDppHasPartialWriteMask(const ShaderInstruction& instruction)
{
	return instruction.src[0].dpp && (instruction.src[0].dpp_row_mask != 0xfu || instruction.src[0].dpp_bank_mask != 0xfu);
}

bool Spirv::EmitDppMaskedDestinationInstruction(const RecompilerFunc* func, const ShaderInstruction& instruction, uint32_t index,
                                                String8* output)
{
	const bool single_vgpr = instruction.dst.type == ShaderOperandType::Vgpr && instruction.dst.size == 1 && instruction.dst2.size == 0 &&
	                         (instruction.dst2.type == ShaderOperandType::Unknown || instruction.dst2.type == ShaderOperandType::Null);
	if (output == nullptr || func == nullptr || func->type != instruction.type || func->format != instruction.format ||
	    !ShaderDppHasPartialWriteMask(instruction))
	{
		return false;
	}
	if (!single_vgpr || instruction.vop_sdwa || !UsesNativeComputeWave())
	{
		// Unmasked, the instruction's own emitter refuses the partial masks with its reason.
		return func->func(static_cast<int>(index), m_code, output, this, func->param, func->scc_check);
	}
	String8 whole;
	m_dpp_write_mask_applied = true;
	const bool emitted       = func->func(static_cast<int>(index), m_code, &whole, this, func->param, func->scc_check);
	m_dpp_write_mask_applied = false;
	if (!emitted)
	{
		return false;
	}
	// ISA DPP16 ROW_MASK/BANK_MASK: a lane of a disabled row (lane / 16) or bank (lane / 4 % 4) is not written.
	// gl_SubgroupInvocationID is the guest lane in a native or split compute wave.
	const int vgpr = instruction.dst.register_id;
	*output += String8::FromPrintf("%%dppw_old_%u = OpLoad %%float %%v%d\n", index, vgpr);
	*output += whole;
	*output += String8(R"(%dppw_lane_<i> = OpLoad %uint %gl_SubgroupInvocationID
%dppw_row_<i> = OpShiftRightLogical %uint %dppw_lane_<i> %<c4>
%dppw_bank_shift_<i> = OpShiftRightLogical %uint %dppw_lane_<i> %<c2>
%dppw_bank_<i> = OpBitwiseAnd %uint %dppw_bank_shift_<i> %<c3>
%dppw_row_bit_<i> = OpShiftRightLogical %uint %<row_mask> %dppw_row_<i>
%dppw_bank_bit_<i> = OpShiftRightLogical %uint %<bank_mask> %dppw_bank_<i>
%dppw_bits_<i> = OpBitwiseAnd %uint %dppw_row_bit_<i> %dppw_bank_bit_<i>
%dppw_bit_<i> = OpBitwiseAnd %uint %dppw_bits_<i> %<c1>
%dppw_on_<i> = OpINotEqual %bool %dppw_bit_<i> %<c0>
%dppw_new_<i> = OpLoad %float %v<vgpr>
%dppw_value_<i> = OpSelect %float %dppw_on_<i> %dppw_new_<i> %dppw_old_<i>
OpStore %v<vgpr> %dppw_value_<i>
)")
	               .ReplaceStr("<row_mask>", GetConstantUint(instruction.src[0].dpp_row_mask))
	               .ReplaceStr("<bank_mask>", GetConstantUint(instruction.src[0].dpp_bank_mask))
	               .ReplaceStr("<c0>", GetConstantUint(0u))
	               .ReplaceStr("<c1>", GetConstantUint(1u))
	               .ReplaceStr("<c2>", GetConstantUint(2u))
	               .ReplaceStr("<c3>", GetConstantUint(3u))
	               .ReplaceStr("<c4>", GetConstantUint(4u))
	               .ReplaceStr("<vgpr>", String8::FromPrintf("%d", vgpr))
	               .ReplaceStr("<i>", String8::FromPrintf("%u", index));
	return true;
}

bool Spirv::EmitSdwaPartialDestinationInstruction(const RecompilerFunc* func, const ShaderInstruction& instruction, uint32_t index,
                                              String8* output)
{
	if (output == nullptr || func == nullptr || func->type != instruction.type || func->format != instruction.format ||
	    !ShaderSdwaPartialDestinationSupported(instruction))
	{
		return false;
	}
	String8 whole;
	if (!func->func(static_cast<int>(index), m_code, &whole, this, func->param, func->scc_check))
	{
		return false;
	}
	// ISA table 88: DST_SEL places the result's low byte or word in its field; DST_U pads the other bits
	// with zeros (0), sign-extends above the field and zeroes below it (1), or keeps the prior bits (2).
	// An inactive lane keeps its prior value.
	const auto     select = SdwaDestinationSelect(instruction);
	const uint32_t width  = select.width;
	const uint32_t offset = select.offset;
	const uint32_t field  = select.field;
	const uint32_t dst_u  = (instruction.vop_sdwa_ctrl >> 11u) & 3u;
	const int      vgpr   = instruction.dst.register_id;

	String8 merged;
	if (dst_u == 1u)
	{
		merged = String8::FromPrintf("%%sdwa_sext_%u = OpBitFieldSExtract %%uint %%sdwa_new_bits_%u %%%s %%%s\n"
		                             "%%sdwa_merged_%u = OpShiftLeftLogical %%uint %%sdwa_sext_%u %%%s\n",
		                             index, index, GetConstantUint(0u).c_str(), GetConstantUint(width).c_str(), index, index,
		                             GetConstantUint(offset).c_str());
	} else
	{
		merged = String8::FromPrintf("%%sdwa_shifted_%u = OpShiftLeftLogical %%uint %%sdwa_new_bits_%u %%%s\n"
		                             "%%sdwa_field_%u = OpBitwiseAnd %%uint %%sdwa_shifted_%u %%%s\n",
		                             index, index, GetConstantUint(offset).c_str(), index, index, GetConstantUint(field).c_str());
		merged += dst_u == 0u ? String8::FromPrintf("%%sdwa_merged_%u = OpCopyObject %%uint %%sdwa_field_%u\n", index, index)
		                      : String8::FromPrintf("%%sdwa_kept_%u = OpBitwiseAnd %%uint %%sdwa_old_bits_%u %%%s\n"
		                                            "%%sdwa_merged_%u = OpBitwiseOr %%uint %%sdwa_kept_%u %%sdwa_field_%u\n",
		                                            index, index, GetConstantUint(~field).c_str(), index, index, index);
	}
	*output += String8::FromPrintf("%%sdwa_old_%u = OpLoad %%float %%v%d\n", index, vgpr);
	*output += whole;
	*output += String8::FromPrintf("%%sdwa_new_%u = OpLoad %%float %%v%d\n"
	                               "%%sdwa_new_bits_%u = OpBitcast %%uint %%sdwa_new_%u\n"
	                               "%%sdwa_old_bits_%u = OpBitcast %%uint %%sdwa_old_%u\n",
	                               index, vgpr, index, index, index, index);
	*output += merged;
	*output += String8::FromPrintf("%%sdwa_exec_%u = OpLoad %%uint %%exec_lo\n"
	                               "%%sdwa_active_%u = OpINotEqual %%bool %%sdwa_exec_%u %%uint_0\n"
	                               "%%sdwa_value_%u = OpSelect %%uint %%sdwa_active_%u %%sdwa_merged_%u %%sdwa_old_bits_%u\n"
	                               "%%sdwa_store_%u = OpBitcast %%float %%sdwa_value_%u\n"
	                               "OpStore %%v%d %%sdwa_store_%u\n",
	                               index, index, index, index, index, index, index, index, index, vgpr, index);
	return true;
}

// The error of a sum exists only while each step keeps its own rounding.
static String8 FmaErrorTermDecorations(const String8& body)
{
	// At the start of a line: the defining occurrence, not an operand.
	static const String8 first_term = "\n%hs_bb_";
	String8              decorations;
	for (uint32_t at = body.FindIndex(first_term); at != Core::STRING8_INVALID_INDEX; at = body.FindIndex(first_term, at + 1u))
	{
		const uint32_t index_begin = at + first_term.Size();
		const String8  index       = body.Mid(index_begin, body.FindIndex(' ', index_begin) - index_begin);
		for (const char* term: {"t_", "hs_bb_", "hs_rest_", "hs_da_", "hs_db_", "hs_err_"})
		{
			decorations += "       OpDecorate %" + String8(term) + index + " NoContraction\n";
		}
	}
	return decorations;
}

void Spirv::GenerateSource()
{
	m_source.Clear();
	m_nonuniform_ids.Clear();
	// Validate fixed-array counts and represented controls before either
	// strategy selection or discovery walks an instruction's operands. Do not
	// format malformed operands through the debug instruction printer here.
	for (const auto& inst: m_code.GetInstructions())
	{
		if (!ShaderInstructionPerLaneLoweringPreconditions(inst))
		{
			EXIT("shader emitter missing: stage=%u instruction=%u format=0x%016" PRIx64 " pc=0x%08" PRIx32
			     " reason=lowering-preconditions src_num=%d mimg_address_num=%d sopp=0x%02x raw=0x%08" PRIx32 " sdwa=0x%08" PRIx32 "\n",
			     static_cast<unsigned>(m_code.GetType()), static_cast<unsigned>(inst.type), static_cast<uint64_t>(inst.format), inst.pc,
			     inst.src_num, inst.mimg_address_num, static_cast<unsigned>(inst.sopp_opcode), inst.raw_word, inst.vop_sdwa_ctrl);
		}
	}
	if (UsesNativeComputeWave() && !NativeComputeWaveLayoutIsValid())
	{
		EXIT("native-wave compute coordinate layout unsupported or inconsistent\n");
	}

	if (ShaderHasPixelDepthExport(m_code) && !ShaderCodeHasSafePixelDepthExport(m_code, m_ps_input_info))
	{
		KYTY_LOG_LIMIT(Log::Level::Warn, 8,
		               "WARNING: pixel depth export rejected: control flow cannot prove a FragDepth write before every non-discard exit\n");
		// SpirvGenerateSource has no error result. Keep this a distinct invalid
		// assembly token so ShaderRecompilePS fails closed in ShaderToolchain;
		// an empty source can be assembled or served by its source cache.
		m_source = "OpKytyPixelDepthControlFlowRejected\n";
		return;
	}
	// Structured emission derives loops and merges from the guest CFG. Fail
	// closed on transfers it cannot express instead of emitting invalid SPIR-V.
	m_control_flow = ShaderBuildControlFlowGraph(m_code);
	if (!m_control_flow.Structurable())
	{
		KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: structured control flow rejected: pc=0x%08" PRIx32 " reason=%s\n",
		               m_control_flow.reject_pc, ShaderCfgRejectName(m_control_flow.reject));
		m_source = "OpKytyControlFlowRejected\n";
		return;
	}

	switch (m_code.GetType())
	{
		case ShaderType::Pixel: m_bind = (m_ps_input_info != nullptr ? &m_ps_input_info->bind : nullptr); break;
		case ShaderType::Vertex: m_bind = (m_vs_input_info != nullptr ? &m_vs_input_info->bind : nullptr); break;
		case ShaderType::Compute: m_bind = (m_cs_input_info != nullptr ? &m_cs_input_info->bind : nullptr); break;
		default: m_bind = nullptr; break;
	}
	PlanGuestWalks();
	if (UsesGraphicsProbeStorage())
	{
		// A selected diagnostic shader must never silently fall back to the
		// ordinary module when Task 5 has not yet assigned its host-only set.
		(void) GetGraphicsProbeDescriptorSet();
	}

	if (m_vs_input_info != nullptr)
	{
		if (m_vs_input_info->fetch_embedded || m_vs_input_info->fetch_inline)
		{
			DetectFetch();
		}
	}
	if (m_code.GetType() == ShaderType::Pixel && m_ps_input_info != nullptr)
	{
		if (!ResolvePixelInterpolationModes())
		{
			const uint64_t code_id = (static_cast<uint64_t>(m_code.GetHash0()) << 32u) | m_code.GetCrc32();
			KYTY_LOG_DEBUG(
			             "SHADER_INTERPOLATION_REJECT_ID id=0x%016" PRIx64 " input_num=%u ena=0x%08" PRIx32
			             " addr=0x%08" PRIx32 "\n",
			             code_id, m_ps_input_info->input_num, m_ps_input_info->system_input_enable,
			             m_ps_input_info->system_input_address);
			if (true) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: true condition ignored (continuing)\n"); }
		}
	}
	WriteHeader();
	WriteDebug();
	WriteAnnotations();
	const uint32_t annotations_end = m_source.Size();
	WriteTypes();
	WriteConstants();
	const uint32_t constants_end = m_source.Size();
	WriteGlobalVariables();
	uint32_t main_begin = m_source.Size();
	WriteMainProlog();
	WriteLocalVariables();
	m_source += GuestWalkEntryDefs();
	WriteInstructions();
	WriteMainEpilog();
	if (m_code.GetType() == ShaderType::Compute && m_bind != nullptr && m_bind->device_address_used && m_bind->push_constant_size > 0)
	{
		String8                       lrc_constants;
		String8                       lrc_body;
		const SpirvSelectionCutConfig lrc_cfg {m_bind->device_address_offset_dw / 4u, m_bind->vsharp_uniform_buffer};
		if (SpirvCutSelectionLiveRanges(m_source.Mid(main_begin), lrc_cfg, &lrc_constants, &lrc_body))
		{
			m_source   = m_source.Left(constants_end) + lrc_constants +
			             m_source.Mid(constants_end, main_begin - constants_end) + lrc_body;
			main_begin += lrc_constants.Size();
		}
	}
	if (UsesSplitComputeWave())
	{
		CheckSplitWaveCollectives(m_source.Mid(main_begin));
	}
	WriteFunctions();
	String8 extra_annotations = FmaErrorTermDecorations(m_source.Mid(main_begin));
	for (const auto& id: m_nonuniform_ids)
	{
		extra_annotations += "       OpDecorate %" + id + " NonUniform\n";
	}
	m_source = m_source.InsertAt(annotations_end, extra_annotations);
	MarkStorageWrites(annotations_end + extra_annotations.Size(), main_begin + extra_annotations.Size());
}

// A completion write-back compares and copies only the pages flagged here. A
// module without storage writes is left unchanged and declares no mask.
static_assert((sizeof(uint32_t) << kStorageWriteMaskPageShift) == GpuWritebackPageCache::kDefaultPageSize);
void Spirv::MarkStorageWrites(uint32_t annotations_end, uint32_t main_begin)
{
	if (m_bind == nullptr || m_bind->storage_buffers.write_mask_binding_index < 0)
	{
		return;
	}
	String8  body;
	uint32_t writes = 0;
	if (!SpirvMarkStorageWrites(m_source.Mid(main_begin), &body, &writes))
	{
		EXIT("storage write through a pointer the write mask cannot trace\n");
	}
	if (writes == 0)
	{
		return;
	}
	static const char* annotations  = R"(
       OpDecorate %wmask_runtimearr_uint ArrayStride 4
       OpMemberDecorate %WriteMaskObject 0 Offset 0
       OpDecorate %WriteMaskObject Block
       OpDecorate %buf_write_mask DescriptorSet <DescriptorSet>
       OpDecorate %buf_write_mask Binding <BindingIndex>
)";
	static const char* declarations = R"(
                                %wmask_runtimearr_uint = OpTypeRuntimeArray %uint
                                      %WriteMaskObject = OpTypeStruct %wmask_runtimearr_uint
               %_arr_WriteMaskObject_uint_<buffers_num> = OpTypeArray %WriteMaskObject %buffers_num_uint_<buffers_num>
%_ptr_StorageBuffer__arr_WriteMaskObject_uint_<buffers_num> = OpTypePointer StorageBuffer %_arr_WriteMaskObject_uint_<buffers_num>
                                     %wmask_page_shift = OpConstant %uint <page_shift>
                                        %wmask_written = OpConstant %uint 1
                                       %buf_write_mask = OpVariable %_ptr_StorageBuffer__arr_WriteMaskObject_uint_<buffers_num> StorageBuffer
)";
	const auto         entry_point  = m_source.FindIndex("OpEntryPoint ");
	const auto         entry_end    = m_source.FindIndex('\n', entry_point);
	EXIT_IF(entry_point == Core::STRING8_INVALID_INDEX || entry_end == Core::STRING8_INVALID_INDEX || entry_end > annotations_end);
	const auto buffers_num = String8::FromPrintf("%d", m_bind->storage_buffers.buffers_num);
	m_source = m_source.Left(entry_end) + " %buf_write_mask" + m_source.Mid(entry_end, annotations_end - entry_end) +
	           String8(annotations)
	               .ReplaceStr("<DescriptorSet>", String8::FromPrintf("%u", m_bind->descriptor_set_slot))
	               .ReplaceStr("<BindingIndex>", String8::FromPrintf("%d", m_bind->storage_buffers.write_mask_binding_index)) +
	           m_source.Mid(annotations_end, main_begin - annotations_end) +
	           String8(declarations)
	               .ReplaceStr("<buffers_num>", buffers_num)
	               .ReplaceStr("<page_shift>", String8::FromPrintf("%u", kStorageWriteMaskPageShift)) +
	           body;
}

// A dual-source pixel module is exactly the MRT0 and MRT1 color pair, both with supported mode 4 (COMPR) or 9 (full).
// The program must have real color exports, and no other target may be declared.
static bool DualSourcePixelVariantMalformed(const ShaderPixelInputInfo& input, bool only_null_exports)
{
	const uint8_t mode = input.target_output_mode[0];
	if (only_null_exports || (mode != 4 && mode != 9) || input.target_output_mode[1] != mode)
	{
		return true;
	}
	uint8_t extra_modes = 0;
	for (int rt = 2; rt < 8; rt++)
	{
		extra_modes |= input.target_output_mode[rt];
	}
	return extra_modes != 0;
}

static bool spirv_uses_dpp(const ShaderCode& code)
{
	for (const auto& inst: code.GetInstructions())
	{
		for (int source = 0; source < inst.src_num; source++)
		{
			if (inst.src[source].dpp)
			{
				return true;
			}
		}
	}
	return false;
}

// Row-class DPP (controls >= 0x100: row shifts, mirrors, broadcasts) lowers to
// OpGroupNonUniformShuffle, unlike the quad permutations (controls < 0x100).
static bool spirv_uses_dpp_row(const ShaderCode& code)
{
	for (const auto& inst: code.GetInstructions())
	{
		for (int source = 0; source < inst.src_num; source++)
		{
			if (inst.src[source].dpp && inst.src[source].dpp_ctrl >= 0x100u)
			{
				return true;
			}
		}
	}
	return false;
}

// Gen5 format stores merge partial dwords with atomics, through %buf_uint too.
static bool spirv_uses_buffer_atomics(const ShaderCode& code)
{
	return (Config::IsNextGen() &&
	        code.HasAnyOf({ShaderInstructionType::BufferAtomicAdd, ShaderInstructionType::BufferAtomicSub, ShaderInstructionType::BufferAtomicSmin,
	                       ShaderInstructionType::BufferAtomicUmin, ShaderInstructionType::BufferAtomicSmax, ShaderInstructionType::BufferAtomicUmax,
	                       ShaderInstructionType::BufferAtomicAnd, ShaderInstructionType::BufferAtomicOr, ShaderInstructionType::BufferAtomicXor,
	                       ShaderInstructionType::BufferAtomicSwap, ShaderInstructionType::BufferAtomicCmpswap,
	                       ShaderInstructionType::BufferAtomicFmin, ShaderInstructionType::BufferAtomicFmax,
	                       ShaderInstructionType::BufferAtomicAndX2, ShaderInstructionType::BufferAtomicOrX2,
	                       ShaderInstructionType::BufferAtomicXorX2})) ||
	       SpirvUsesGen5BufferFormatStores(code);
}

// The 64-bit MUBUF swap and arithmetic atomics go through %buf_ulong.
static bool spirv_uses_buffer_atomics64(const ShaderCode& code)
{
	return Config::IsNextGen() &&
	       code.HasAnyOf({ShaderInstructionType::BufferAtomicSwapX2, ShaderInstructionType::BufferAtomicAddX2,
	                      ShaderInstructionType::BufferAtomicSubX2, ShaderInstructionType::BufferAtomicSminX2,
	                      ShaderInstructionType::BufferAtomicUminX2, ShaderInstructionType::BufferAtomicSmaxX2,
	                      ShaderInstructionType::BufferAtomicUmaxX2});
}

static bool spirv_uses_buffer_descriptor_addressing(const ShaderCode& code)
{
	if (!Config::IsNextGen())
	{
		return false;
	}
	return spirv_uses_buffer_atomics(code) || spirv_uses_buffer_atomics64(code) || code.HasAnyOf({ShaderInstructionType::BufferLoadUbyte, ShaderInstructionType::BufferLoadUshort, ShaderInstructionType::BufferLoadSbyte, ShaderInstructionType::BufferLoadSshort, ShaderInstructionType::BufferLoadDword,
	                      ShaderInstructionType::BufferLoadDwordx2, ShaderInstructionType::BufferLoadDwordx3,
	                      ShaderInstructionType::BufferLoadDwordx4, ShaderInstructionType::BufferLoadFormatX,
	                      ShaderInstructionType::BufferLoadFormatXy, ShaderInstructionType::BufferLoadFormatXyz,
	                      ShaderInstructionType::BufferLoadFormatXyzw, ShaderInstructionType::BufferLoadFormatD16X, ShaderInstructionType::BufferLoadFormatD16HiX, ShaderInstructionType::BufferLoadFormatD16Xy, ShaderInstructionType::BufferLoadFormatD16Xyz, ShaderInstructionType::BufferLoadFormatD16Xyzw, ShaderInstructionType::BufferStoreDword,
	                      ShaderInstructionType::BufferStoreDwordx2, ShaderInstructionType::BufferStoreDwordx3,
	                      ShaderInstructionType::BufferStoreDwordx4, ShaderInstructionType::BufferStoreFormatX,
	                      ShaderInstructionType::BufferStoreFormatXy, ShaderInstructionType::BufferStoreFormatXyzw,
	                      ShaderInstructionType::BufferStoreFormatD16X, ShaderInstructionType::BufferStoreFormatD16HiX, ShaderInstructionType::BufferStoreFormatD16Xy, ShaderInstructionType::BufferStoreFormatD16Xyz, ShaderInstructionType::BufferStoreFormatD16Xyzw, ShaderInstructionType::TBufferLoadFormatX, ShaderInstructionType::TBufferLoadFormatXy,
	                      ShaderInstructionType::TBufferLoadFormatXyz, ShaderInstructionType::TBufferLoadFormatXyzw});
}

static bool spirv_uses_mbcnt(const ShaderCode& code)
{
	return code.HasAnyOf({ShaderInstructionType::VMbcntLoU32B32, ShaderInstructionType::VMbcntHiU32B32});
}

// FP64 (double) is used when the shader has f64 ALU or 64-bit float compares.
static bool spirv_uses_f64(const ShaderCode& code)
{
	return code.HasAnyOf({ShaderInstructionType::VCmpFF64, ShaderInstructionType::VCmpLtF64, ShaderInstructionType::VCmpEqF64,
	                      ShaderInstructionType::VCmpLeF64, ShaderInstructionType::VCmpGtF64, ShaderInstructionType::VCmpLgF64,
	                      ShaderInstructionType::VCmpGeF64, ShaderInstructionType::VCmpTruF64, ShaderInstructionType::VCmpNgeF64,
	                      ShaderInstructionType::VCmpNlgF64, ShaderInstructionType::VCmpNgtF64, ShaderInstructionType::VCmpNleF64,
	                      ShaderInstructionType::VCmpNeqF64, ShaderInstructionType::VCmpNltF64, ShaderInstructionType::VCmpOF64,
	                      ShaderInstructionType::VCmpUF64, ShaderInstructionType::VCmpxLtF64, ShaderInstructionType::VCmpxEqF64, ShaderInstructionType::VCmpxLeF64, ShaderInstructionType::VCmpxGtF64, ShaderInstructionType::VCmpxLgF64, ShaderInstructionType::VCmpxGeF64, ShaderInstructionType::VCmpxOF64, ShaderInstructionType::VCmpxUF64, ShaderInstructionType::VCmpxNgeF64, ShaderInstructionType::VCmpxNlgF64, ShaderInstructionType::VCmpxNgtF64, ShaderInstructionType::VCmpxNleF64, ShaderInstructionType::VCmpxNeqF64, ShaderInstructionType::VCmpxNltF64, ShaderInstructionType::VCvtF64F32, ShaderInstructionType::VCvtF32F64,
	                      ShaderInstructionType::VCvtI32F64, ShaderInstructionType::VCvtU32F64, ShaderInstructionType::VCvtF64I32,
	                      ShaderInstructionType::VCvtF64U32, ShaderInstructionType::VAddF64, ShaderInstructionType::VSubF64,
	                      ShaderInstructionType::VMulF64, ShaderInstructionType::VSqrtF64, ShaderInstructionType::VMinF64,
	                      ShaderInstructionType::VMaxF64, ShaderInstructionType::VFmaF64});
}

// FP16 (half) is used when the shader has f16 ALU or 16-bit float compares.
// Every instruction that goes through the half conversions of F16Arithmetic.
static bool spirv_uses_half_arithmetic(const ShaderCode& code)
{
	for (const auto& inst: code.GetInstructions())
	{
		const auto name = magic_enum::enum_name(inst.type);
		// Comparisons and the packing conversions read halves through their own GLSL forms.
		if (name.rfind("VCmp", 0) == 0 || inst.type == ShaderInstructionType::VCvtPkrtzF16F32 ||
		    inst.type == ShaderInstructionType::VDot2cF32F16)
		{
			continue;
		}
		if (name.find("F16") != std::string_view::npos || name.find("Mix") != std::string_view::npos) { return true; }
	}
	return false;
}

static bool spirv_uses_f16(const ShaderCode& code)
{
	return code.HasAnyOf({ShaderInstructionType::VCmpFF16, ShaderInstructionType::VCmpLtF16, ShaderInstructionType::VCmpEqF16,
	                      ShaderInstructionType::VCmpLeF16, ShaderInstructionType::VCmpGtF16, ShaderInstructionType::VCmpLgF16,
	                      ShaderInstructionType::VCmpGeF16, ShaderInstructionType::VCmpTruF16, ShaderInstructionType::VCmpNgeF16,
	                      ShaderInstructionType::VCmpNlgF16, ShaderInstructionType::VCmpNgtF16, ShaderInstructionType::VCmpNleF16,
	                      ShaderInstructionType::VCmpNeqF16, ShaderInstructionType::VCmpNltF16, ShaderInstructionType::VCmpOF16,
	                      ShaderInstructionType::VCmpUF16, ShaderInstructionType::VAddF16, ShaderInstructionType::VSubF16,
	                      ShaderInstructionType::VMulF16, ShaderInstructionType::VMinF16, ShaderInstructionType::VMaxF16,
	                      ShaderInstructionType::VFmaF16, ShaderInstructionType::VCvtF16F32,
	                      ShaderInstructionType::VCvtF32F16, ShaderInstructionType::VTruncF16, ShaderInstructionType::VCeilF16,
	                      ShaderInstructionType::VFloorF16, ShaderInstructionType::VRndneF16, ShaderInstructionType::VSqrtF16,
	                      ShaderInstructionType::VRcpF16, ShaderInstructionType::VRsqF16, ShaderInstructionType::VLogF16,
	                      ShaderInstructionType::VExpF16, ShaderInstructionType::VSinF16, ShaderInstructionType::VCosF16});
}

// 16-bit integer ALU (i16/u16) without native Int16 capability, operated in
// 32-bit registers with truncation/extension.
static bool spirv_uses_i16(const ShaderCode& code)
{
	const auto& insts = code.GetInstructions();
	for (uint32_t i = 0; i < insts.Size(); i++)
	{
		const auto type = static_cast<int>(insts.At(i).type);
		if ((type >= static_cast<int>(ShaderInstructionType::VCmpLtI16) && type <= static_cast<int>(ShaderInstructionType::VCmpGeI16)) ||
		    (type >= static_cast<int>(ShaderInstructionType::VCmpLtU16) && type <= static_cast<int>(ShaderInstructionType::VCmpGeU16)))
		{
			return true;
		}
	}
	return code.HasAnyOf({ShaderInstructionType::VAddI16, ShaderInstructionType::VSubI16, ShaderInstructionType::VMulI16,
	                      ShaderInstructionType::VMadI16, ShaderInstructionType::VCvtI16F16, ShaderInstructionType::VCvtU16F16,
	                      ShaderInstructionType::VCvtF16I16, ShaderInstructionType::VCvtF16U16});
}

static bool spirv_uses_lane_exchange(const ShaderCode& code)
{
	return UsesNativeLaneExchange(code);
}

static bool spirv_uses_subgroup_invocation(const ShaderCode& code)
{
	// The native mask adapter derives a lane predicate from architectural EXEC.
	// One native subgroup is the admitted guest-wave mapping.
	(void)code;
	return true;
}

void Spirv::WriteHeader()
{
	static const char* header = R"(
                ; Header
                OpCapability Shader
                OpCapability ImageQuery
				<Capabilities>
                <Extensions>
                <Imports>
                OpMemoryModel Logical GLSL450
                OpEntryPoint <Type> %main "main" <Variables>
                <ExecutionModes>
)";

	String8 header_str;

	Core::StringList8 vars;
	Core::StringList8 capabilities;
	Core::StringList8 extensions;
	Core::StringList8 imports;
	const bool        native_half = ShaderNativeHalfConversion() && spirv_uses_half_arithmetic(m_code);
	Core::StringList8 execution_modes;
	if (native_half)
	{
		// Some hosts only accept one rounding mode across widths; nearest is what binary32 already uses.
		execution_modes.Add("OpExecutionMode %main RoundingModeRTE 32");
		execution_modes.Add("OpExecutionMode %main RoundingModeRTE 16");
		execution_modes.Add("OpExecutionMode %main DenormPreserve 16");
		execution_modes.Add("OpExecutionMode %main SignedZeroInfNanPreserve 16");
	}

	imports.Add("%GLSL_std_450 = OpExtInstImport \"GLSL.std.450\"");


	if (UsesVertexLayerExport())
	{
		capabilities.Add("OpCapability ShaderLayer");
		vars.Add("%gl_Layer");
	}
	if (SpirvUsesGen5BufferFormats(m_code))
	{
		vars.Add("%gen5_buffer_format_words");
	}
	if (m_ps_input_info != nullptr && m_ps_input_info->AncillaryEnabled())
	{
		capabilities.Add("OpCapability Geometry");
	}
	if (UsesVertexClipDistance0Export()) { capabilities.Add("OpCapability ClipDistance"); }

	if (Config::SpirvDebugPrintfEnabled())
	{
		extensions.Add("OpExtension \"SPV_KHR_non_semantic_info\"");
		imports.Add("%NonSemantic_DebugPrintf = OpExtInstImport \"NonSemantic.DebugPrintf\"");
	}

	if (spirv_uses_subgroup_invocation(m_code) || UsesSparsePixelSampleProbe() || UsesNativeComputeWave() || UsesFragmentWaveTier())
	{
		capabilities.Add("OpCapability GroupNonUniform");
		// ds_bpermute gathers one lane's value with a shuffle, and a pixel
		// append reads its leader's counter value the same way.
		const bool pixel_append =
		    m_code.GetType() == ShaderType::Pixel && m_code.HasAnyOf({ShaderInstructionType::DsAppend, ShaderInstructionType::DsConsume});
		if ((spirv_uses_dpp(m_code) && m_code.GetType() != ShaderType::Pixel) || spirv_uses_dpp_row(m_code) ||
		    spirv_uses_lane_exchange(m_code) || m_code.HasAnyOf({ShaderInstructionType::DsBpermuteB32, ShaderInstructionType::DsSwizzleB32}) || UsesFragmentWaveTier() ||
		    pixel_append)
		{
			capabilities.Add("OpCapability GroupNonUniformShuffle");
		}
		if (m_code.GetType() == ShaderType::Pixel)
		{
			capabilities.Add("OpCapability GroupNonUniformQuad");
			// The fragment-compute pass runs every guest lane as an active
			// invocation: helper state is carried by the transport flags.
			if (!UsesFragmentCompute())
			{
				vars.Add("%gl_HelperInvocation");
			}
		}
		if (spirv_uses_subgroup_invocation(m_code) || UsesNativeComputeWave())
		{
			capabilities.Add("OpCapability GroupNonUniformBallot");
		}
		if (m_code.GetType() == ShaderType::Pixel || !LaneReductions().reductions.empty())
		{
			capabilities.Add("OpCapability GroupNonUniformArithmetic");
		}
		if (spirv_uses_subgroup_invocation(m_code) || UsesNativeComputeWave() || UsesFragmentWaveTier())
		{
			vars.Add("%gl_SubgroupInvocationID");
		}
		if (UsesFragmentWaveTier() || spirv_uses_dpp_row(m_code))
		{
			vars.Add("%gl_SubgroupSize");
		}
		if (UsesNativeComputeWave())
		{
			vars.Add("%gl_SubgroupID");
		}
		if (UsesSplitComputeWave())
		{
			vars.Add("%split_host_lane");
			vars.Add("%split_exchange");
			vars.Add("%split_count");
			vars.Add("%split_read_word1");
			vars.Add("%split_read_word2");
			vars.Add("%split_read_word3");
			vars.Add("%split_ballot_packed");
			for (uint32_t part = 0; part < 8u; ++part)
			{
				vars.Add(String8::FromPrintf("%%split_ballot_part%u", part));
			}
		}
	}

	if (spirv_uses_f64(m_code))
	{
		capabilities.Add("OpCapability Float64");
		// The f64 lowering uses a 64-bit integer bitcast as its transport type.
		// Keep Int64 paired with Float64 so validators see the capability required
		// by the generated OpBitcast instructions.
		capabilities.Add("OpCapability Int64");
	}
	if (UsesPhysicalStorageBuffer())
	{
		if (!spirv_uses_f64(m_code))
		{
			capabilities.Add("OpCapability Int64");
		}
		capabilities.Add("OpCapability PhysicalStorageBufferAddresses");
		extensions.Add("OpExtension \"SPV_KHR_physical_storage_buffer\"");
	}
	if (spirv_uses_buffer_atomics64(m_code))
	{
		if (!spirv_uses_f64(m_code) && !UsesPhysicalStorageBuffer())
		{
			capabilities.Add("OpCapability Int64");
		}
		capabilities.Add("OpCapability Int64Atomics");
	}
	if (ShaderHasImageAtomic64(m_code))
	{
		if (!spirv_uses_f64(m_code) && !UsesPhysicalStorageBuffer() && !spirv_uses_buffer_atomics64(m_code))
		{
			capabilities.Add("OpCapability Int64");
		}
		if (!spirv_uses_buffer_atomics64(m_code))
		{
			capabilities.Add("OpCapability Int64Atomics");
		}
		capabilities.Add("OpCapability Int64ImageEXT");
		extensions.Add("OpExtension \"SPV_EXT_shader_image_int64\"");
	}
	if (spirv_uses_f16(m_code) || native_half)
	{
		capabilities.Add("OpCapability Float16");
	}
	if (spirv_uses_i16(m_code) || native_half)
	{
		capabilities.Add("OpCapability Int16");
	}
	if (native_half)
	{
		capabilities.Add("OpCapability RoundingModeRTE");
		capabilities.Add("OpCapability DenormPreserve");
		capabilities.Add("OpCapability SignedZeroInfNanPreserve");
	}

	if (m_bind != nullptr)
	{
		if (UsesExtendedStorageImageFormats(m_code, m_bind))
		{
			capabilities.Add("OpCapability StorageImageExtendedFormats");
		}
		if (UsesFormatlessStorageImages(m_code, m_bind))
		{
			capabilities.Add("OpCapability StorageImageReadWithoutFormat");
			capabilities.Add("OpCapability StorageImageWriteWithoutFormat");
		}
		if (m_bind->storage_buffers.buffers_num > 0)
		{
			vars.Add("%buf");
			if (spirv_uses_buffer_atomics(m_code))
			{
				vars.Add("%buf_uint");
			}
			if (spirv_uses_buffer_atomics64(m_code))
			{
				vars.Add("%buf_ulong");
			}
		}
		if (m_bind->textures2D.textures2d_sampled_num > 0)
		{
			vars.Add("%textures2D_S");
			// U-named descriptors are consumed by the uint image_load/sample
			// paths, which run for mixed and uint-only shaders alike.
			if (UsesMixedSampledImageNumericTypes(m_bind) || UsesUnsignedIntegerImages(m_bind))
			{
				vars.Add("%textures2D_U");
			}
		}
		if (m_bind->textures2D.textures2d_sampled_depth_num > 0)
		{
			vars.Add("%textures2D_SD");
		}
		if (m_bind->textures2D.textures2d_array_sampled_num > 0)
		{
			vars.Add("%textures2DA_S");
			if (UsesMixedSampledImageNumericTypes(m_bind) || UsesUnsignedIntegerImages(m_bind))
			{
				vars.Add("%textures2DA_U");
			}
		}
		if (m_bind->textures2D.textures3d_sampled_num > 0)
		{
			vars.Add("%textures3D_S");
			if (UsesMixedSampledImageNumericTypes(m_bind) || UsesUnsignedIntegerImages(m_bind))
			{
				vars.Add("%textures3D_U");
			}
		}
		if (m_bind->textures2D.textures2d_storage_num > 0)
		{
			for (const auto& view: ShaderStorageImageViews(m_code, m_bind))
			{
				vars.Add("%" + view.variable);
			}
		}
		if (m_bind->samplers.samplers_num > 0)
		{
			vars.Add("%samplers");
		}
		if (ShaderGdsBufferBound(m_bind->gds_pointers))
		{
			vars.Add("%gds");
		}
		if (m_bind->push_constant_size > 0)
		{
			vars.Add("%vsharp");
		}
		if (m_bind->bindless_heap.used)
		{
			capabilities.Add("OpCapability SampledImageArrayDynamicIndexing");
			capabilities.Add("OpCapability ShaderNonUniform");
			capabilities.Add("OpCapability SampledImageArrayNonUniformIndexing");
			capabilities.Add("OpCapability RuntimeDescriptorArray");
			if (SpirvBindlessUsesStorageWrite(m_code, m_bind))
			{
				capabilities.Add("OpCapability StorageImageArrayDynamicIndexing");
				capabilities.Add("OpCapability StorageImageArrayNonUniformIndexing");
				if (!UsesFormatlessStorageImages(m_code, m_bind))
				{
					capabilities.Add("OpCapability StorageImageWriteWithoutFormat");
				}
			}
			SpirvBindlessAppendHeaderVars(m_code, m_bind, &vars);
		}
	}

	if (UsesFragmentCompute())
	{
		// The transport shades 2x2 quads through compute derivative groups.
		capabilities.Add("OpCapability ComputeDerivativeGroupLinearKHR");
		extensions.Add("OpExtension \"SPV_KHR_compute_shader_derivatives\"");
		execution_modes.Add("OpExecutionMode %main DerivativeGroupLinearKHR");
		// Storage buffers used by the entry point are part of its interface.
		vars.Add("%fragment_input");
		vars.Add("%fragment_output");
		if (m_fragment_compute_info->control_binding != UINT32_MAX)
		{
			vars.Add("%fragment_control");
		}
	}

	switch (HostType())
	{
		case ShaderType::Pixel:
			// Location 0 always uses %outColor (legacy name). Additional RTs that
			// have a non-zero target_output_mode are declared as %outColorN.
			if (!ShaderHasOnlyNullPixelExports(m_code)) { vars.Add("%outColor"); }
			if (ShaderCodeHasSafePixelDepthExport(m_code, m_ps_input_info))
			{
				vars.Add("%fragDepth");
			}
			if (m_ps_input_info != nullptr)
			{
				for (int rt = 1; rt < 8; rt++)
				{
					if (m_ps_input_info->target_output_mode[rt] != 0 && !ShaderHasOnlyNullPixelExports(m_code))
					{
						vars.Add(String8::FromPrintf("%%outColor%d", rt));
					}
				}
				for (uint32_t i = 0; i < m_ps_input_info->input_num; i++)
				{
					if (ShaderPixelInputActive(*m_ps_input_info, i) && ShaderPixelCanonicalInterpolator(*m_ps_input_info, i) == i)
					{
						ShaderPixelInterpolator interpolator {};
						if (!ShaderDecodePixelInterpolator(m_ps_input_info->interpolator_settings[i], &interpolator)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !ShaderDecodePixelInterpolator(m_ps_input_info->interpolator_settings[i], &interpolator) condition ignored (continuing)\n"); }
						if (interpolator.source != ShaderPixelInterpolatorSource::Default)
						{
							vars.Add(String8::FromPrintf("%%attr%d", i));
						}
					}
				}
				WriteCustomPixelInterface(&vars);
				if (m_ps_input_info->FrontFaceEnabled()) { vars.Add("%gl_FrontFacing"); }
				if (m_ps_input_info->AncillaryEnabled()) { vars.Add("%gl_LayerIn"); }
				if (m_ps_input_info->ps_position || UsesPixelMrtProbe())
				{
					vars.Add("%gl_FragCoord");
				}
				// Guest EarlyZThenLateZ may reject occluded fragments early, but
				// depth is committed after shader kill. Vulkan EarlyFragmentTests
				// alone commits depth before OpKill, so use late tests for shaders
				// that can discard.
				const bool safe_late_input_probe = UsesPixelInput0Probe() && !ShaderPreventsNoopPixelElision(m_code);
				if (m_ps_input_info->ps_early_z && !m_ps_input_info->ps_pixel_kill_enable && !ShaderCodeCanDiscard(m_code) &&
				    !ShaderHasPixelDepthExport(m_code) && !safe_late_input_probe)
				{
					execution_modes.Add("OpExecutionMode %main EarlyFragmentTests\n");
				}
			}
			if (UsesGraphicsProbeStorage())
			{
				vars.Add("%vertex_clip_probe");
			}
			header_str = String8(header).ReplaceStr("<Type>", "Fragment");
			execution_modes.Add("OpExecutionMode %main OriginUpperLeft\n");
			// Lane-indexed ops rely on the wave staying converged so a masked
			// lane still participates in shuffles; require maximal reconvergence
			// unless a whole-program lane/quad-local proof rules out that dependency.
			if (m_ps_input_info != nullptr && m_ps_input_info->required_subgroup_size != 0u &&
			    m_ps_input_info->native_wave.proof != ShaderNativeWaveProof::LaneLocal &&
			    m_ps_input_info->native_wave.proof != ShaderNativeWaveProof::QuadLocal)
			{
				extensions.Add("OpExtension \"SPV_KHR_maximal_reconvergence\"");
				execution_modes.Add("OpExecutionMode %main MaximallyReconvergesKHR\n");
			}
			if (ShaderCodeHasSafePixelDepthExport(m_code, m_ps_input_info))
			{
				execution_modes.Add("OpExecutionMode %main DepthReplacing\n");
			}
			// TODO() do we need PixelCenterInteger mode?
			break;
		case ShaderType::Vertex:
			if (m_vs_input_info != nullptr)
			{
				for (int i = 0; i < m_vs_input_info->resources_num; i++)
				{
					vars.Add(String8::FromPrintf("%%attr%d", i));
				}
			}
			for (int i = 0; i < ResolveVertexParameterCount(m_code, m_vs_input_info); i++)
			{
				vars.Add(String8::FromPrintf("%%param%d", i));
			}
			vars.Add("%gl_VertexIndex");
			vars.Add("%gl_InstanceIndex");
			vars.Add("%outPerVertex");
			if (UsesVertexClipProbe())
			{
				vars.Add("%vertex_clip_probe");
			}
			// vars.Add("%param0");
			header_str = String8(header).ReplaceStr("<Type>", "Vertex");
			break;
		case ShaderType::Compute:
			if (m_cs_input_info != nullptr)
			{
				const auto* local_size =
				    UsesNativeComputeWave() ? m_cs_input_info->wave_layout.physical_local : m_cs_input_info->threads_num;
				execution_modes.Add(String8::FromPrintf("OpExecutionMode %%main LocalSize %u %u %u", local_size[0], local_size[1], local_size[2]));
				if (m_cs_input_info->lds_dwords > 0)
				{
					vars.Add("%lds");
				}
			}
			vars.Add("%gl_LocalInvocationID");
			vars.Add("%gl_WorkGroupID");
			if (UsesDsAddtidLds())
			{
				vars.Add("%gl_LocalInvocationIndex");
			}
			header_str = String8(header).ReplaceStr("<Type>", "GLCompute");
			break;
		default: KYTY_LOG_DEBUG("WARNING: unknown shader type (continuing)\n"); return;
	}

	m_source += header_str.ReplaceStr("<Variables>", vars.Concat(' '))
	                .ReplaceStr("<Capabilities>", capabilities.Concat("\n" + String8(' ', 15)))
	                .ReplaceStr("<ExecutionModes>", execution_modes.Concat("\n" + String8(' ', 15)))
	                .ReplaceStr("<Imports>", imports.Concat("\n" + String8(' ', 15)))
	                .ReplaceStr("<Extensions>", extensions.Concat("\n" + String8(' ', 15)))
	                .ReplaceStr("OpMemoryModel Logical GLSL450",
	                            UsesPhysicalStorageBuffer() ? "OpMemoryModel PhysicalStorageBuffer64 GLSL450"
	                                                        : "OpMemoryModel Logical GLSL450");
}

void Spirv::WriteDebug()
{
	if (Config::SpirvDebugPrintfEnabled())
	{
		int index = 0;
		for (const auto& p: m_code.GetDebugPrintfs())
		{
			m_source += String8::FromPrintf("%%printf_str_%d = OpString \"%s\"\n", index, p.format.C_Str());
			index++;
		}
	}
}

void Spirv::WriteAnnotations()
{
	static const char* pixel_annotations   = R"(
               ; Annotations
               <Variables>
)";
	static const char* vertex_annotations  = R"(
               ; Annotations
               OpDecorate %gl_VertexIndex BuiltIn VertexIndex
               OpDecorate %gl_InstanceIndex BuiltIn InstanceIndex
               OpMemberDecorate %gl_PerVertex 0 BuiltIn Position
               OpMemberDecorate %gl_PerVertex 1 BuiltIn PointSize
               OpMemberDecorate %gl_PerVertex 2 BuiltIn ClipDistance
               OpMemberDecorate %gl_PerVertex 3 BuiltIn CullDistance
               OpDecorate %gl_PerVertex Block
               ; OpDecorate %param0 Location 0
               <Variables>
)";
	static const char* compute_annotations = R"(
               ; Annotations
               OpDecorate %gl_LocalInvocationID BuiltIn LocalInvocationId
               OpDecorate %gl_WorkGroupID BuiltIn WorkgroupId
               OpDecorate %gl_WorkGroupSize BuiltIn WorkgroupSize
               <Variables>
)";
	static const char* vertex_clip_probe_annotations = R"(
       OpMemberDecorate %VertexClipProbeRawStats 0 Offset 0
       OpMemberDecorate %VertexClipProbeRawStats 1 Offset 4
       OpMemberDecorate %VertexClipProbeRawStats 2 Offset 8
       OpMemberDecorate %VertexClipProbeRawStats 3 Offset 12
       OpMemberDecorate %VertexClipProbeRawStats 4 Offset 16
       OpMemberDecorate %VertexClipProbeRawStats 5 Offset 20
       OpMemberDecorate %VertexClipProbeRawStats 6 Offset 24
       OpMemberDecorate %VertexClipProbeRawStats 7 Offset 28
       OpMemberDecorate %VertexClipProbeRawStats 8 Offset 32
       OpMemberDecorate %VertexClipProbeRawStats 9 Offset 36
       OpMemberDecorate %VertexClipProbeRawStats 10 Offset 40
       OpMemberDecorate %VertexClipProbeRawStats 11 Offset 44
       OpMemberDecorate %VertexClipProbeRawStats 12 Offset 48
       OpMemberDecorate %VertexClipProbeRawStats 13 Offset 52
       OpMemberDecorate %VertexClipProbeRawStats 14 Offset 56
       OpMemberDecorate %VertexClipProbeRawStats 15 Offset 60
       OpMemberDecorate %VertexClipProbeRawStats 16 Offset 64
       OpMemberDecorate %VertexClipProbeRawStats 17 Offset 68
       OpMemberDecorate %VertexClipProbeRawStats 18 Offset 72
       OpMemberDecorate %VertexClipProbeRawStats 19 Offset 76
       OpMemberDecorate %VertexClipProbeRawStats 20 Offset 80
       OpMemberDecorate %VertexClipProbeRawStats 21 Offset 84
       OpMemberDecorate %VertexClipProbeRawStats 22 Offset 88
       OpMemberDecorate %VertexClipProbeRawStats 23 Offset 92
       OpMemberDecorate %VertexClipProbeRawStats 24 Offset 96
       OpMemberDecorate %VertexClipProbeRawStats 25 Offset 100
       OpMemberDecorate %VertexClipProbeRawStats 26 Offset 104
       OpMemberDecorate %VertexClipProbeRawStats 27 Offset 108
       OpMemberDecorate %VertexClipProbeRawStats 28 Offset 112
       OpMemberDecorate %VertexClipProbeRawStats 29 Offset 116
       OpMemberDecorate %VertexClipProbeRawStats 30 Offset 120
       OpMemberDecorate %VertexClipProbeRawStats 31 Offset 124
       OpMemberDecorate %VertexClipProbeRawStats 32 Offset 128
       OpMemberDecorate %VertexClipProbeRawStats 33 Offset 132
       OpMemberDecorate %VertexClipProbeRawStats 34 Offset 136
       OpMemberDecorate %VertexClipProbeRawStats 35 Offset 140
       OpMemberDecorate %VertexClipProbeRawStats 36 Offset 144
       OpMemberDecorate %VertexClipProbeRawStats 37 Offset 148
       OpMemberDecorate %VertexClipProbeRawStats 38 Offset 152
       OpMemberDecorate %VertexClipProbeRawStats 39 Offset 156
       OpMemberDecorate %VertexClipProbeRawStats 40 Offset 160
       OpMemberDecorate %VertexClipProbeRawStats 41 Offset 164
       OpMemberDecorate %VertexClipProbeRawStats 42 Offset 168
       OpMemberDecorate %VertexClipProbeRawStats 43 Offset 172
       OpMemberDecorate %VertexClipProbeRawStats 44 Offset 176
       OpMemberDecorate %VertexClipProbeRawStats 45 Offset 180
       OpMemberDecorate %VertexClipProbeRawStats 46 Offset 184
       OpMemberDecorate %VertexClipProbeRawStats 47 Offset 188
       OpMemberDecorate %VertexClipProbeRawStats 48 Offset 192
       OpMemberDecorate %VertexClipProbeRawStats 49 Offset 196
       OpMemberDecorate %VertexClipProbeRawStats 50 Offset 200
       OpMemberDecorate %VertexClipProbeRawStats 51 Offset 204
       OpDecorate %VertexScalarBufferProbeWords ArrayStride 4
       OpDecorate %VertexClipProbeRawStats Block
       OpDecorate %vertex_clip_probe DescriptorSet <DescriptorSet>
       OpDecorate %vertex_clip_probe Binding 0
)";

	Core::StringList8 vars;
	if (UsesDsAddtidLds())
	{
		// ds_*_addtid_b32 addresses by the flat workgroup lane, so the slot
		// stays unique even when the host subgroup is narrower than the wave.
		vars.Add("OpDecorate %gl_LocalInvocationIndex BuiltIn LocalInvocationIndex");
	}
	if (spirv_uses_subgroup_invocation(m_code) || UsesFragmentWaveTier() || UsesSplitComputeWave())
	{
		vars.Add("OpDecorate %" + HostLaneVariable() + " BuiltIn SubgroupLocalInvocationId");
		if (m_code.GetType() == ShaderType::Pixel && !UsesFragmentCompute())
		{
			vars.Add("OpDecorate %gl_HelperInvocation BuiltIn HelperInvocation");
		}
		if (m_code.GetType() == ShaderType::Pixel && !UsesFragmentCompute())
		{
			vars.Add("OpDecorate %gl_SubgroupInvocationID Flat");
		}
	}
	if (UsesFragmentWaveTier() || spirv_uses_dpp_row(m_code))
	{
		vars.Add("OpDecorate %gl_SubgroupSize BuiltIn SubgroupSize");
		// Flat applies to fragment inputs only; a vertex input carrying it fails validation.
		if (m_code.GetType() == ShaderType::Pixel)
		{
			vars.Add("OpDecorate %gl_SubgroupSize Flat");
		}
	}
	if (UsesNativeComputeWave())
	{
		vars.Add("OpDecorate %gl_SubgroupID BuiltIn SubgroupId");
	}

	switch (HostType())
	{
		case ShaderType::Pixel:
			if (!ShaderHasOnlyNullPixelExports(m_code)) { vars.Add("OpDecorate %outColor Location 0"); }
			if (m_ps_input_info != nullptr && m_ps_input_info->dual_source_blend &&
			    DualSourcePixelVariantMalformed(*m_ps_input_info, ShaderHasOnlyNullPixelExports(m_code)))
			{
				EXIT("dual-source pixel module requires MRT0 and MRT1 color exports only\n");
			}
			if (ShaderCodeHasSafePixelDepthExport(m_code, m_ps_input_info))
			{
				vars.Add("OpDecorate %fragDepth BuiltIn FragDepth");
			}
			if (m_ps_input_info != nullptr)
			{
				for (int rt = 1; rt < 8; rt++)
				{
					if (m_ps_input_info->target_output_mode[rt] != 0 && !ShaderHasOnlyNullPixelExports(m_code))
					{
						// SRC1 consumers read MRT1 as the secondary color of Location 0.
						const bool secondary = rt == 1 && m_ps_input_info->dual_source_blend;
						vars.Add(String8::FromPrintf("OpDecorate %%outColor%d Location %d", rt, secondary ? 0 : rt));
						if (secondary) { vars.Add("OpDecorate %outColor1 Index 1"); }
					}
				}
				for (uint32_t i = 0; i < m_ps_input_info->input_num; i++)
				{
					if (!ShaderPixelInputActive(*m_ps_input_info, i) || ShaderPixelCanonicalInterpolator(*m_ps_input_info, i) != i)
					{
						continue;
					}

					ShaderPixelInterpolator interpolator {};
					if (!ShaderDecodePixelInterpolator(m_ps_input_info->interpolator_settings[i], &interpolator)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !ShaderDecodePixelInterpolator(m_ps_input_info->interpolator_settings[i], &interpolator) condition ignored (continuing)\n"); }
					if (interpolator.source == ShaderPixelInterpolatorSource::Default)
					{
						continue;
					}

					if (interpolator.flat)
					{
						vars.Add(String8::FromPrintf("OpDecorate %%attr%u Flat", i));
					} else {
						switch (GetPixelInterpolationMode(i))
						{
							case PixelInterpolationMode::PerspectiveCenter:
							case PixelInterpolationMode::Unused: break;
							case PixelInterpolationMode::PerspectiveCentroid:
								vars.Add(String8::FromPrintf("OpDecorate %%attr%u Centroid", i));
								break;
							case PixelInterpolationMode::LinearCenter:
								vars.Add(String8::FromPrintf("OpDecorate %%attr%u NoPerspective", i));
								break;
							case PixelInterpolationMode::LinearCentroid:
								vars.Add(String8::FromPrintf("OpDecorate %%attr%u NoPerspective", i));
								vars.Add(String8::FromPrintf("OpDecorate %%attr%u Centroid", i));
								break;
							case PixelInterpolationMode::Unsupported: EXIT_IF(true); break;
						}
					}
					const auto location = m_ps_input_info->custom_interpolation.Enabled()
					                          ? m_ps_input_info->custom_interpolation.locations[i] : interpolator.location;
					vars.Add(String8::FromPrintf("OpDecorate %%attr%u Location %u", i, location));
				}
				WriteCustomPixelAnnotations(&vars);
				if (m_ps_input_info->FrontFaceEnabled()) { vars.Add("OpDecorate %gl_FrontFacing BuiltIn FrontFacing"); }
				if (m_ps_input_info->AncillaryEnabled())
				{
					vars.Add("OpDecorate %gl_LayerIn BuiltIn Layer");
					vars.Add("OpDecorate %gl_LayerIn Flat");
				}
				if (m_ps_input_info->ps_position || UsesPixelMrtProbe())
				{
					vars.Add("OpDecorate %gl_FragCoord BuiltIn FragCoord");
				}
			}
			m_source += String8(pixel_annotations).ReplaceStr("<Variables>", vars.Concat("\n" + String8(' ', 15)));
			break;
		case ShaderType::Vertex:
			if (m_vs_input_info != nullptr)
			{
				for (int i = 0; i < m_vs_input_info->resources_num; i++)
				{
					vars.Add(String8::FromPrintf("OpDecorate %%attr%d Location %d", i, i));
				}
			}
			for (int i = 0; i < ResolveVertexParameterCount(m_code, m_vs_input_info); i++)
			{
				vars.Add(String8::FromPrintf("OpDecorate %%param%d Location %d", i, i));
			}
			if (UsesVertexLayerExport())
			{
				vars.Add("OpDecorate %gl_Layer BuiltIn Layer");
			}
			m_source += String8(vertex_annotations).ReplaceStr("<Variables>", vars.Concat("\n" + String8(' ', 15)));
			break;
		case ShaderType::Compute:
			m_source += String8(compute_annotations).ReplaceStr("<Variables>", vars.Concat("\n" + String8(' ', 15)));
			break;
		default: KYTY_LOG_DEBUG("WARNING: unknown shader type (continuing)\n"); return;
	}
	if (UsesFragmentCompute())
	{
		m_source += FragmentTransportAnnotations();
	}

	if (UsesGraphicsProbeStorage())
	{
		m_source += String8(vertex_clip_probe_annotations)
		                .ReplaceStr("<DescriptorSet>", String8::FromPrintf("%u", GetGraphicsProbeDescriptorSet()));
	}

	static const char* storage_buffers_annotations = R"(
       OpDecorate %buffers_runtimearr_float ArrayStride 4
       OpMemberDecorate %BufferObject 0 Offset 0
       OpDecorate %BufferObject Block
       OpDecorate %buf DescriptorSet <DescriptorSet>
       OpDecorate %buf Binding <BindingIndex>
)";
	static const char* storage_buffer_uint_annotations = R"(
       OpDecorate %buffers_runtimearr_uint ArrayStride 4
       OpMemberDecorate %BufferObjectUint 0 Offset 0
       OpDecorate %BufferObjectUint Block
       OpDecorate %buf_uint DescriptorSet <DescriptorSet>
       OpDecorate %buf_uint Binding <BindingIndex>
)";
	static const char* storage_buffer_ulong_annotations = R"(
       OpDecorate %buffers_runtimearr_ulong ArrayStride 8
       OpMemberDecorate %BufferObjectUlong 0 Offset 0
       OpDecorate %BufferObjectUlong Block
       OpDecorate %buf_ulong DescriptorSet <DescriptorSet>
       OpDecorate %buf_ulong Binding <BindingIndex>
)";

	static const char* textures_annotations_s = R"(
       OpDecorate %textures2D_S DescriptorSet <DescriptorSet>
       OpDecorate %textures2D_S Binding <BindingIndex>
)";
	static const char* textures_annotations_s_depth = R"(
       OpDecorate %textures2D_SD DescriptorSet <DescriptorSet>
       OpDecorate %textures2D_SD Binding <BindingIndex>
)";
	static const char* textures_annotations_s_3d = R"(
       OpDecorate %textures3D_S DescriptorSet <DescriptorSet>
       OpDecorate %textures3D_S Binding <BindingIndex>
)";
	static const char* textures_annotations_s_array = R"(
       OpDecorate %textures2DA_S DescriptorSet <DescriptorSet>
       OpDecorate %textures2DA_S Binding <BindingIndex>
)";
	static const char* textures_annotations_u = R"(
       OpDecorate %textures2D_U DescriptorSet <DescriptorSet>
       OpDecorate %textures2D_U Binding <BindingIndex>
)";
	static const char* textures_annotations_u_3d = R"(
       OpDecorate %textures3D_U DescriptorSet <DescriptorSet>
       OpDecorate %textures3D_U Binding <BindingIndex>
)";
	static const char* textures_annotations_u_array = R"(
       OpDecorate %textures2DA_U DescriptorSet <DescriptorSet>
       OpDecorate %textures2DA_U Binding <BindingIndex>
)";

	static const char* textures_annotations_l = R"(
       OpDecorate %textures2D_L DescriptorSet <DescriptorSet>
       OpDecorate %textures2D_L Binding <BindingIndex>
)";

	static const char* samplers_annotations = R"(
       OpDecorate %samplers DescriptorSet <DescriptorSet>
       OpDecorate %samplers Binding <BindingIndex>
)";
	static const char* gds_annotations      = R"(
               OpDecorate %gds_runtimearr_uint ArrayStride 4
               OpMemberDecorate %GDS 0 Coherent
               OpMemberDecorate %GDS 0 Offset 0
               OpDecorate %GDS Block
               OpDecorate %gds DescriptorSet <DescriptorSet>
               OpDecorate %gds Binding <BindingIndex>
)";

	static const char* vsharp_annotations = R"(
       OpDecorate %vsharp_arr_uint_uint_4 ArrayStride 4
       OpDecorate %vsharp_arr__arr_uint_uint_4_uint_<buffers_num> ArrayStride 16
	   OpMemberDecorate %BufferResource 0 Offset <Offset>
       OpDecorate %BufferResource Block
)";
	static const char* vsharp_uniform_annotations = R"(
	   OpDecorate %vsharp_arr_v4uint_uint_<buffers_num> ArrayStride 16
		OpMemberDecorate %BufferResource 0 Offset 0
		OpDecorate %BufferResource Block
       OpDecorate %vsharp DescriptorSet <DescriptorSet>
       OpDecorate %vsharp Binding <BindingIndex>
)";

	if (m_bind != nullptr)
	{
		if (m_bind->storage_buffers.buffers_num > 0)
		{
			m_source += String8(storage_buffers_annotations)
			                .ReplaceStr("<DescriptorSet>", String8::FromPrintf("%u", m_bind->descriptor_set_slot))
			                .ReplaceStr("<BindingIndex>", String8::FromPrintf("%d", m_bind->storage_buffers.binding_index));
			// A GLC or DLC buffer load misses the per-CU caches and rereads L2 (RDNA2 ISA 8.1.10). Every slot shares
			// the one binding, so such a load makes all of them coherent.
			const auto& instructions = m_code.GetInstructions();
			if (std::any_of(instructions.begin(), instructions.end(),
			                [](const ShaderInstruction& inst)
			                {
				                return (ShaderInstructionIsBufferLoad(inst.type) || ShaderInstructionIsTypedBufferLoad(inst.type)) &&
				                       (inst.buffer_return_old_value || (inst.buffer_flags & 0x08u) != 0u);
			                }))
			{
				m_source += "       OpMemberDecorate %BufferObject 0 Coherent\n";
			}
			if (spirv_uses_buffer_atomics(m_code))
			{
				m_source += String8(storage_buffer_uint_annotations)
				                .ReplaceStr("<DescriptorSet>", String8::FromPrintf("%u", m_bind->descriptor_set_slot))
				                .ReplaceStr("<BindingIndex>", String8::FromPrintf("%d", m_bind->storage_buffers.binding_index));
			}
			if (spirv_uses_buffer_atomics64(m_code))
			{
				m_source += String8(storage_buffer_ulong_annotations)
				                .ReplaceStr("<DescriptorSet>", String8::FromPrintf("%u", m_bind->descriptor_set_slot))
				                .ReplaceStr("<BindingIndex>", String8::FromPrintf("%d", m_bind->storage_buffers.binding_index));
			}
		}
		if (m_bind->textures2D.textures2d_sampled_num > 0)
		{
			m_source += String8(textures_annotations_s)
			                .ReplaceStr("<DescriptorSet>", String8::FromPrintf("%u", m_bind->descriptor_set_slot))
			                .ReplaceStr("<BindingIndex>", String8::FromPrintf("%d", m_bind->textures2D.binding_sampled_index));
			if (UsesMixedSampledImageNumericTypes(m_bind) || UsesUnsignedIntegerImages(m_bind))
			{
				m_source += String8(textures_annotations_u)
				                .ReplaceStr("<DescriptorSet>", String8::FromPrintf("%u", m_bind->descriptor_set_slot))
				                .ReplaceStr("<BindingIndex>", String8::FromPrintf("%d", m_bind->textures2D.binding_sampled_uint_index));
			}
		}
		if (m_bind->textures2D.textures2d_sampled_depth_num > 0)
		{
			m_source += String8(textures_annotations_s_depth)
			                .ReplaceStr("<DescriptorSet>", String8::FromPrintf("%u", m_bind->descriptor_set_slot))
			                .ReplaceStr("<BindingIndex>", String8::FromPrintf("%d", m_bind->textures2D.binding_sampled_depth_index));
		}
		if (m_bind->textures2D.textures2d_array_sampled_num > 0)
		{
			m_source += String8(textures_annotations_s_array)
			                .ReplaceStr("<DescriptorSet>", String8::FromPrintf("%u", m_bind->descriptor_set_slot))
			                .ReplaceStr("<BindingIndex>", String8::FromPrintf("%d", m_bind->textures2D.binding_sampled_array_index));
			if (UsesMixedSampledImageNumericTypes(m_bind) || UsesUnsignedIntegerImages(m_bind))
			{
				m_source += String8(textures_annotations_u_array)
				                .ReplaceStr("<DescriptorSet>", String8::FromPrintf("%u", m_bind->descriptor_set_slot))
				                .ReplaceStr("<BindingIndex>", String8::FromPrintf("%d", m_bind->textures2D.binding_sampled_array_uint_index));
			}
		}
		if (m_bind->textures2D.textures3d_sampled_num > 0)
		{
			m_source += String8(textures_annotations_s_3d)
			                .ReplaceStr("<DescriptorSet>", String8::FromPrintf("%u", m_bind->descriptor_set_slot))
			                .ReplaceStr("<BindingIndex>", String8::FromPrintf("%d", m_bind->textures2D.binding_sampled_3d_index));
			if (UsesMixedSampledImageNumericTypes(m_bind) || UsesUnsignedIntegerImages(m_bind))
			{
				m_source += String8(textures_annotations_u_3d)
				                .ReplaceStr("<DescriptorSet>", String8::FromPrintf("%u", m_bind->descriptor_set_slot))
				                .ReplaceStr("<BindingIndex>", String8::FromPrintf("%d", m_bind->textures2D.binding_sampled_3d_uint_index));
			}
		}
		if (m_bind->textures2D.textures2d_storage_num > 0)
		{
			// Every view aliases the one storage binding, so one globally coherent guest access makes them all coherent.
			bool coherent = false;
			for (const auto& inst: m_code.GetInstructions())
			{
				coherent = coherent || inst.mimg_coherent;
			}
			for (const auto& view: ShaderStorageImageViews(m_code, m_bind))
			{
				m_source += String8(textures_annotations_l).ReplaceStr("textures2D_L", view.variable)
				                .ReplaceStr("<DescriptorSet>", String8::FromPrintf("%u", m_bind->descriptor_set_slot))
				                .ReplaceStr("<BindingIndex>", String8::FromPrintf("%d", m_bind->textures2D.binding_storage_index));
				if (coherent) { m_source += String8("       OpDecorate %") + view.variable + " Coherent\n"; }
			}
		}
		if (m_bind->samplers.samplers_num > 0)
		{
			m_source += String8(samplers_annotations)
			                .ReplaceStr("<DescriptorSet>", String8::FromPrintf("%u", m_bind->descriptor_set_slot))
			                .ReplaceStr("<BindingIndex>", String8::FromPrintf("%d", m_bind->samplers.binding_index));
		}
		if (ShaderGdsBufferBound(m_bind->gds_pointers))
		{
			m_source += String8(gds_annotations)
			                .ReplaceStr("<DescriptorSet>", String8::FromPrintf("%u", m_bind->descriptor_set_slot))
			                .ReplaceStr("<BindingIndex>", String8::FromPrintf("%d", m_bind->gds_pointers.binding_index));
		}
		if (m_bind->push_constant_size > 0)
		{
			if (m_bind->vsharp_uniform_buffer)
			{
				m_source += String8(vsharp_uniform_annotations)
				                .ReplaceStr("<buffers_num>", String8::FromPrintf("%d", m_bind->push_constant_size / 16))
				                .ReplaceStr("<DescriptorSet>", String8::FromPrintf("%u", m_bind->descriptor_set_slot))
				                .ReplaceStr("<BindingIndex>", String8::FromPrintf("%d", m_bind->vsharp_binding_index));
			} else
			{
				m_source += String8(vsharp_annotations)
				                .ReplaceStr("<buffers_num>", String8::FromPrintf("%d", m_bind->push_constant_size / 16))
				                .ReplaceStr("<Offset>", String8::FromPrintf("%u", m_bind->push_constant_offset));
			}
		}
		if (m_bind->bindless_heap.used)
		{
			m_source += SpirvBindlessAnnotations(m_code, m_bind);
		}
	}
	if (UsesPhysicalStorageBuffer())
	{
		m_source += GuestDeviceAddressAnnotations();
	}
	if (UsesGuestDeviceAddress() && m_bind != nullptr && m_bind->program_base_used && ShaderProgramWindowRequiredBytes(m_code) > 0u)
	{
		m_source += "\n       OpDecorate %gda_pw_covers SpecId 0\n";
	}
}

void Spirv::WriteTypes()
{
	static const char* types = R"(
                               ; Types
                         %void = OpTypeVoid
                        %float = OpTypeFloat 32
                          %int = OpTypeInt 32 1
                         %uint = OpTypeInt 32 0
                         %bool = OpTypeBool
                      %v2float = OpTypeVector %float 2
                      %v3float = OpTypeVector %float 3
                      %v4float = OpTypeVector %float 4
                       %v2uint = OpTypeVector %uint 2
                       %v3uint = OpTypeVector %uint 3
                       %v4uint = OpTypeVector %uint 4
                        %v2int = OpTypeVector %int 2
						%v3int = OpTypeVector %int 3
                 %undef_v2uint = OpUndef %v2uint
               %_ptr_Input_int = OpTypePointer Input %int
              %_ptr_Input_uint = OpTypePointer Input %uint
            %_ptr_Input_v2uint = OpTypePointer Input %v2uint
            %_ptr_Input_v4uint = OpTypePointer Input %v4uint
             %_ptr_Input_float = OpTypePointer Input %float
           %_ptr_Input_v2float = OpTypePointer Input %v2float
           %_ptr_Input_v3float = OpTypePointer Input %v3float
           %_ptr_Input_v4float = OpTypePointer Input %v4float
            %_ptr_Input_v3uint = OpTypePointer Input %v3uint
          %_ptr_Output_v4float = OpTypePointer Output %v4float
           %_ptr_Output_v4uint = OpTypePointer Output %v4uint
            %_ptr_Output_uint = OpTypePointer Output %uint
           %_ptr_Output_float = OpTypePointer Output %float
             %_ptr_Output_int = OpTypePointer Output %int
          %_ptr_Function_float = OpTypePointer Function %float
           %_ptr_Function_bool = OpTypePointer Function %bool
            %_ptr_Function_int = OpTypePointer Function %int
           %_ptr_Function_uint = OpTypePointer Function %uint
        %_ptr_Function_v2float = OpTypePointer Function %v2float
        %_ptr_Function_v3float = OpTypePointer Function %v3float
        %_ptr_Function_v4float = OpTypePointer Function %v4float
           %_ptr_Uniform_float = OpTypePointer Uniform %float
     %_ptr_StorageBuffer_float = OpTypePointer StorageBuffer %float
      %_ptr_StorageBuffer_uint = OpTypePointer StorageBuffer %uint
                     %ResTypeI = OpTypeStruct %int %int
                     %ResTypeU = OpTypeStruct %uint %uint
                %function_void = OpTypeFunction %void
              %function_fetch1 = OpTypeFunction %void %_ptr_Function_float %_ptr_Function_float
              %function_fetch2 = OpTypeFunction %void %_ptr_Function_float %_ptr_Function_float %_ptr_Function_v2float
              %function_fetch3 = OpTypeFunction %void %_ptr_Function_float %_ptr_Function_float %_ptr_Function_float %_ptr_Function_v3float
              %function_fetch4 = OpTypeFunction %void %_ptr_Function_float %_ptr_Function_float %_ptr_Function_float %_ptr_Function_float %_ptr_Function_v4float
               %function_u_u = OpTypeFunction %uint %uint %uint
             %function_u_u_u = OpTypeFunction %uint %uint %uint %uint
            %function_u2_u_u_u = OpTypeFunction %v2uint %uint %uint %uint
               %function_b_f_f = OpTypeFunction %bool %float %float
                 %function_b_i = OpTypeFunction %bool %int
                 %function_i_i = OpTypeFunction %int %int %int
               %function_shift = OpTypeFunction %void %_ptr_Function_uint %_ptr_Function_uint %_ptr_Function_uint %_ptr_Function_uint %_ptr_Function_uint
%function_tbuffer_load_store_format_xyzw = OpTypeFunction %void %_ptr_Function_float %_ptr_Function_float %_ptr_Function_float %_ptr_Function_float %_ptr_Function_int %_ptr_Function_int %_ptr_Function_int %_ptr_Function_int %_ptr_Function_int
    %function_buffer_load_store_float1 = OpTypeFunction %void %_ptr_Function_float %_ptr_Function_int %_ptr_Function_int %_ptr_Function_int %_ptr_Function_int
		%function_buffer_raw_address = OpTypeFunction %uint %uint %uint %uint %uint %uint
   %function_buffer_load_store_ubyte = OpTypeFunction %void %_ptr_Function_uint %_ptr_Function_int %_ptr_Function_int %_ptr_Function_int %_ptr_Function_int
    %function_buffer_load_store_float2 = OpTypeFunction %void %_ptr_Function_float %_ptr_Function_float %_ptr_Function_int %_ptr_Function_int %_ptr_Function_int %_ptr_Function_int
     %function_buffer_load_store_float4 = OpTypeFunction %void %_ptr_Function_float %_ptr_Function_float %_ptr_Function_float %_ptr_Function_float %_ptr_Function_int %_ptr_Function_int %_ptr_Function_int %_ptr_Function_int
 %function_tbuffer_load_store_format_x = OpTypeFunction %void %_ptr_Function_float %_ptr_Function_int %_ptr_Function_int %_ptr_Function_int %_ptr_Function_int %_ptr_Function_int
%function_tbuffer_load_store_format_xy = OpTypeFunction %void %_ptr_Function_float %_ptr_Function_float %_ptr_Function_int %_ptr_Function_int %_ptr_Function_int %_ptr_Function_int %_ptr_Function_int
%function_tbuffer_load_store_format_xyz = OpTypeFunction %void %_ptr_Function_float %_ptr_Function_float %_ptr_Function_float %_ptr_Function_int %_ptr_Function_int %_ptr_Function_int %_ptr_Function_int %_ptr_Function_int
%function_gen5_buffer_format_bytes = OpTypeFunction %uint %uint
%function_gen5_buffer_element = OpTypeFunction %v4uint %v4uint %uint %uint
%function_gen5_buffer_load_words = OpTypeFunction %v4uint %uint %uint %uint
%function_gen5_buffer_store_words = OpTypeFunction %void %uint %uint %uint %v4uint
          %function_sbuffer_load_dword = OpTypeFunction %void %_ptr_Function_uint %_ptr_Function_int %_ptr_Function_int
        %function_sbuffer_load_dword_2 = OpTypeFunction %void %_ptr_Function_uint %_ptr_Function_uint %_ptr_Function_int %_ptr_Function_int
        %function_sbuffer_load_dword_4 = OpTypeFunction %void %_ptr_Function_uint %_ptr_Function_uint %_ptr_Function_uint %_ptr_Function_uint %_ptr_Function_int %_ptr_Function_int
        %function_sbuffer_load_dword_8 = OpTypeFunction %void %_ptr_Function_uint %_ptr_Function_uint %_ptr_Function_uint %_ptr_Function_uint %_ptr_Function_uint %_ptr_Function_uint %_ptr_Function_uint %_ptr_Function_uint %_ptr_Function_int %_ptr_Function_int
       %function_sbuffer_load_dword_16 = OpTypeFunction %void %_ptr_Function_uint %_ptr_Function_uint %_ptr_Function_uint %_ptr_Function_uint %_ptr_Function_uint %_ptr_Function_uint %_ptr_Function_uint %_ptr_Function_uint %_ptr_Function_uint %_ptr_Function_uint %_ptr_Function_uint %_ptr_Function_uint %_ptr_Function_uint %_ptr_Function_uint %_ptr_Function_uint %_ptr_Function_uint %_ptr_Function_int %_ptr_Function_int
)";

	static const char* pixel_types = R"(
)";

	static const char* vertex_types = R"(
            %array_length = OpConstant %uint 1
        %int_per_vertex_0 = OpConstant %int 0
       %_arr_float_uint_1 = OpTypeArray %float %array_length
            %gl_PerVertex = OpTypeStruct %v4float %float %_arr_float_uint_1 %_arr_float_uint_1
%_ptr_Output_gl_PerVertex = OpTypePointer Output %gl_PerVertex
)";
	static const char* vertex_types_clip4 = R"(
            %array_length = OpConstant %uint 1
       %clip_array_length = OpConstant %uint 4
        %int_per_vertex_0 = OpConstant %int 0
       %_arr_float_uint_1 = OpTypeArray %float %array_length
       %_arr_float_uint_4 = OpTypeArray %float %clip_array_length
            %gl_PerVertex = OpTypeStruct %v4float %float %_arr_float_uint_4 %_arr_float_uint_1
%_ptr_Output_gl_PerVertex = OpTypePointer Output %gl_PerVertex
)";
	static const char* vertex_clip_probe_types = R"(
	               %VertexClipProbeRawStats = OpTypeStruct %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint %uint
%_ptr_StorageBuffer_VertexClipProbeRawStats = OpTypePointer StorageBuffer %VertexClipProbeRawStats
)";

static const char* compute_types = R"(
)";

	// Optional scalar types must be emitted only when the shader uses them.
	// Keeping unused OpTypeFloat 64/OpTypeFloat 16 declarations in every module
	// forces capabilities that ordinary shaders do not declare (and validators
	// correctly reject the resulting module).
	String8 optional_types;
	if (spirv_uses_f64(m_code))
	{
		optional_types += "\n %double = OpTypeFloat 64\n";
	}
	const bool native_half = ShaderNativeHalfConversion() && spirv_uses_half_arithmetic(m_code);
	if (spirv_uses_f16(m_code) || native_half)
	{
		optional_types += "\n  %half = OpTypeFloat 16\n";
	}
	if (spirv_uses_i16(m_code) || native_half)
	{
		optional_types += "\n %short = OpTypeInt 16 1\n %ushort = OpTypeInt 16 0\n";
	}
	if (spirv_uses_f64(m_code) || spirv_uses_buffer_atomics64(m_code) || ShaderHasImageAtomic64(m_code))
	{
		optional_types += "\n %ulong = OpTypeInt 64 0\n %slong = OpTypeInt 64 1\n";
	}
	m_source += optional_types;
	m_source += types;
	// Guest addressing types build on %uint from the base types.
	if (UsesPhysicalStorageBuffer())
	{
		m_source += GuestDeviceAddressTypes(spirv_uses_f64(m_code) || spirv_uses_buffer_atomics64(m_code) ||
		                                    ShaderHasImageAtomic64(m_code));
	}

	switch (HostType())
	{
		case ShaderType::Vertex: m_source += (VertexClipDistanceCount() == 4u ? vertex_types_clip4 : vertex_types); break;
		case ShaderType::Pixel:
			m_source += pixel_types;
			m_source += "%_ptr_Input_bool = OpTypePointer Input %bool\n";
			if (m_ps_input_info != nullptr && m_ps_input_info->custom_interpolation.Enabled())
			{
				m_source += "%custom_vertex_count = OpConstant %uint 3\n"
				            "%custom_vertices = OpTypeArray %v4uint %custom_vertex_count\n"
				            "%_ptr_Input_custom_vertices = OpTypePointer Input %custom_vertices\n";
			}
			break;
		case ShaderType::Compute: m_source += compute_types; break;
		default: KYTY_LOG_DEBUG("WARNING: unknown shader type (continuing)\n"); return;
	}
	m_source += SplitWaveTypes();
	if (UsesFragmentCompute())
	{
		m_source += FragmentTransportTypes();
	}
	if (UsesGraphicsProbeStorage())
	{
		m_source += String8::FromPrintf("%%vertex_scalar_probe_word_count = OpConstant %%uint %u\n"
		                               "%%VertexScalarBufferProbeWords = OpTypeArray %%uint %%vertex_scalar_probe_word_count\n",
		                               kVertexScalarBufferProbeSites * kVertexScalarBufferProbeWords);
		m_source += String8(vertex_clip_probe_types).ReplaceStr("%uint\n%_ptr_StorageBuffer_VertexClipProbeRawStats",
		                                                       "%uint %VertexScalarBufferProbeWords\n%_ptr_StorageBuffer_VertexClipProbeRawStats");
	}

	if (HostType() == ShaderType::Compute && m_cs_input_info != nullptr && m_cs_input_info->lds_dwords > 0)
	{
		m_source += String8(R"(
                  %lds_length = OpConstant %uint <lds_dwords>
              %lds_array_uint = OpTypeArray %uint %lds_length
          %_ptr_Workgroup_uint = OpTypePointer Workgroup %uint
%_ptr_Workgroup_lds_array_uint = OpTypePointer Workgroup %lds_array_uint
)")
		                .ReplaceStr("<lds_dwords>", String8::FromPrintf("%u", m_cs_input_info->lds_dwords));
	}

	if (UsesLaneScratch())
	{
		m_source += String8::FromPrintf(R"(
            %%lane_scratch_length = OpConstant %%uint %u
        %%lane_scratch_array = OpTypeArray %%uint %%lane_scratch_length
  %%_ptr_Function_lane_scratch_array = OpTypePointer Function %%lane_scratch_array
)",
		                                m_cs_input_info->scratch_dwords);
	}

	if (UsesDsAddtid() && !UsesDsAddtidLds())
	{
		m_source += String8::FromPrintf(R"(
            %%lds_addtid_length = OpConstant %%uint %u
        %%lds_addtid_array_float = OpTypeArray %%float %%lds_addtid_length
  %%_ptr_Function_lds_addtid_array = OpTypePointer Function %%lds_addtid_array_float
)",
		                                kDsAddtidSpillDwords);
	}


static const char* storage_buffers_types = R"(
                               %buffers_runtimearr_float = OpTypeRuntimeArray %float
                                           %BufferObject = OpTypeStruct %buffers_runtimearr_float
                         %buffers_num_uint_<buffers_num> = OpConstant %uint <buffers_num>
                   %_arr_BufferObject_uint_<buffers_num> = OpTypeArray %BufferObject %buffers_num_uint_<buffers_num>
%_ptr_StorageBuffer__arr_BufferObject_uint_<buffers_num> = OpTypePointer StorageBuffer %_arr_BufferObject_uint_<buffers_num>
)";
	static const char* storage_buffer_uint_types = R"(
                               %buffers_runtimearr_uint = OpTypeRuntimeArray %uint
                                       %BufferObjectUint = OpTypeStruct %buffers_runtimearr_uint
               %_arr_BufferObjectUint_uint_<buffers_num> = OpTypeArray %BufferObjectUint %buffers_num_uint_<buffers_num>
%_ptr_StorageBuffer__arr_BufferObjectUint_uint_<buffers_num> = OpTypePointer StorageBuffer %_arr_BufferObjectUint_uint_<buffers_num>
)";
	static const char* storage_buffer_ulong_types = R"(
                              %buffers_runtimearr_ulong = OpTypeRuntimeArray %ulong
                                      %BufferObjectUlong = OpTypeStruct %buffers_runtimearr_ulong
              %_arr_BufferObjectUlong_uint_<buffers_num> = OpTypeArray %BufferObjectUlong %buffers_num_uint_<buffers_num>
%_ptr_StorageBuffer__arr_BufferObjectUlong_uint_<buffers_num> = OpTypePointer StorageBuffer %_arr_BufferObjectUlong_uint_<buffers_num>
     %_ptr_StorageBuffer_ulong = OpTypePointer StorageBuffer %ulong
)";

static const char* textures_sampled_types = R"(
                                             %ImageS = OpTypeImage %<image_scalar> <image_dimension> 0 <arrayed> 0 1 Unknown
                    %textures2D_S_uint_<buffers_num> = OpConstant %uint <buffers_num>
                     %_arr_ImageS_uint_<buffers_num> = OpTypeArray %ImageS %textures2D_S_uint_<buffers_num>
%_ptr_UniformConstant__arr_ImageS_uint_<buffers_num> = OpTypePointer UniformConstant %_arr_ImageS_uint_<buffers_num>
                        %_ptr_UniformConstant_ImageS = OpTypePointer UniformConstant %ImageS
                                       %SampledImage = OpTypeSampledImage %ImageS
)";
	static const char* textures_sampled_types_depth = R"(
                                            %ImageSD = OpTypeImage %<image_scalar> 2D 1 0 0 1 Unknown
                   %textures2D_SD_uint_<buffers_num> = OpConstant %uint <buffers_num>
                    %_arr_ImageSD_uint_<buffers_num> = OpTypeArray %ImageSD %textures2D_SD_uint_<buffers_num>
%_ptr_UniformConstant__arr_ImageSD_uint_<buffers_num> = OpTypePointer UniformConstant %_arr_ImageSD_uint_<buffers_num>
                       %_ptr_UniformConstant_ImageSD = OpTypePointer UniformConstant %ImageSD
                                      %SampledImageD = OpTypeSampledImage %ImageSD
)";

static const char* textures_sampled_types_3d = R"(
                                             %ImageS3D = OpTypeImage %<image_scalar> 3D 0 0 0 1 Unknown
                    %textures3D_S_uint_<buffers_num> = OpConstant %uint <buffers_num>
                     %_arr_ImageS3D_uint_<buffers_num> = OpTypeArray %ImageS3D %textures3D_S_uint_<buffers_num>
%_ptr_UniformConstant__arr_ImageS3D_uint_<buffers_num> = OpTypePointer UniformConstant %_arr_ImageS3D_uint_<buffers_num>
                        %_ptr_UniformConstant_ImageS3D = OpTypePointer UniformConstant %ImageS3D
                                       %SampledImage3D = OpTypeSampledImage %ImageS3D
)";

static const char* textures_sampled_types_array = R"(
                                             %ImageSA = OpTypeImage %<image_scalar> 2D 0 1 0 1 Unknown
                   %textures2DA_S_uint_<buffers_num> = OpConstant %uint <buffers_num>
                    %_arr_ImageSA_uint_<buffers_num> = OpTypeArray %ImageSA %textures2DA_S_uint_<buffers_num>
%_ptr_UniformConstant__arr_ImageSA_uint_<buffers_num> = OpTypePointer UniformConstant %_arr_ImageSA_uint_<buffers_num>
                       %_ptr_UniformConstant_ImageSA = OpTypePointer UniformConstant %ImageSA
                                      %SampledImageA = OpTypeSampledImage %ImageSA
)";

	static const char* textures_sampled_uint_types = R"(
<image_type_declaration>
                    %textures2D_U_uint_<buffers_num> = OpConstant %uint <buffers_num>
                     %_arr_ImageU_uint_<buffers_num> = OpTypeArray %<image_type> %textures2D_U_uint_<buffers_num>
%_ptr_UniformConstant__arr_ImageU_uint_<buffers_num> = OpTypePointer UniformConstant %_arr_ImageU_uint_<buffers_num>
                        %_ptr_UniformConstant_ImageU = OpTypePointer UniformConstant %<image_type>
<sampled_type_declaration>
)";

	static const char* textures_sampled_uint_types_3d = R"(
<image_type_declaration>
                    %textures3D_U_uint_<buffers_num> = OpConstant %uint <buffers_num>
                     %_arr_ImageU3D_uint_<buffers_num> = OpTypeArray %<image_type> %textures3D_U_uint_<buffers_num>
%_ptr_UniformConstant__arr_ImageU3D_uint_<buffers_num> = OpTypePointer UniformConstant %_arr_ImageU3D_uint_<buffers_num>
                        %_ptr_UniformConstant_ImageU3D = OpTypePointer UniformConstant %<image_type>
<sampled_type_declaration>
)";

	static const char* textures_sampled_uint_types_array = R"(
<image_type_declaration>
                   %textures2DA_U_uint_<buffers_num> = OpConstant %uint <buffers_num>
                    %_arr_ImageUA_uint_<buffers_num> = OpTypeArray %<image_type> %textures2DA_U_uint_<buffers_num>
%_ptr_UniformConstant__arr_ImageUA_uint_<buffers_num> = OpTypePointer UniformConstant %_arr_ImageUA_uint_<buffers_num>
                       %_ptr_UniformConstant_ImageUA = OpTypePointer UniformConstant %<image_type>
<sampled_type_declaration>
)";

static const char* textures_loaded_types = R"(
<image_type_declaration>
                    %textures2D_L_uint_<buffers_num> = OpConstant %uint <buffers_num>
                     %_arr_ImageL_uint_<buffers_num> = OpTypeArray %<image_type> %textures2D_L_uint_<buffers_num>
%_ptr_UniformConstant__arr_ImageL_uint_<buffers_num> = OpTypePointer UniformConstant %_arr_ImageL_uint_<buffers_num>
                        %_ptr_UniformConstant_ImageL = OpTypePointer UniformConstant %<image_type>
)";

	static const char* samplers_types = R"(
                                             %Sampler = OpTypeSampler
                         %samplers_uint_<buffers_num> = OpConstant %uint <buffers_num>
                     %_arr_Sampler_uint_<buffers_num> = OpTypeArray %Sampler %samplers_uint_<buffers_num>
%_ptr_UniformConstant__arr_Sampler_uint_<buffers_num> = OpTypePointer UniformConstant %_arr_Sampler_uint_<buffers_num>
                        %_ptr_UniformConstant_Sampler = OpTypePointer UniformConstant %Sampler
)";

	static const char* gds_types = R"(
            %gds_runtimearr_uint = OpTypeRuntimeArray %uint
                    %GDS = OpTypeStruct %gds_runtimearr_uint
            %_ptr_StorageBuffer_GDS = OpTypePointer StorageBuffer %GDS
)";

	static const char* vsharp_types = R"(
         %vsharp_buffers_num_uint_<buffers_num> = OpConstant %uint <buffers_num>
                             %vsharp_num_uint_4 = OpConstant %uint 4
                        %vsharp_arr_uint_uint_4 = OpTypeArray %uint %vsharp_num_uint_4
%vsharp_arr__arr_uint_uint_4_uint_<buffers_num> = OpTypeArray %vsharp_arr_uint_uint_4 %vsharp_buffers_num_uint_<buffers_num>
                                %BufferResource = OpTypeStruct %vsharp_arr__arr_uint_uint_4_uint_<buffers_num>
              %_ptr_PushConstant_BufferResource = OpTypePointer PushConstant %BufferResource
                        %_ptr_PushConstant_uint = OpTypePointer PushConstant %uint
)";
	static const char* vsharp_uniform_types = R"(
	         %vsharp_buffers_num_uint_<buffers_num> = OpConstant %uint <buffers_num>
	     %vsharp_arr_v4uint_uint_<buffers_num> = OpTypeArray %v4uint %vsharp_buffers_num_uint_<buffers_num>
	                                %BufferResource = OpTypeStruct %vsharp_arr_v4uint_uint_<buffers_num>
	                    %_ptr_Uniform_BufferResource = OpTypePointer Uniform %BufferResource
	                              %_ptr_Uniform_uint = OpTypePointer Uniform %uint
)";

	if (m_bind != nullptr)
	{
		const bool uint_images = UsesUnsignedIntegerImages(m_bind);
		const bool mixed_sampled_image_types = UsesMixedSampledImageNumericTypes(m_bind);
		const char* image_scalar = uint_images ? "uint" : "float";
		const char* image_dimension = "2D";
		// SPIR-V prohibits duplicate OpTypeImage/OpTypeSampledImage declarations.
		// In a uint-only sampled domain the S and U banks have identical element
		// types. Retain both descriptor variables/arrays but share the S types.
		const auto sampled_uint_types = [uint_images](const char* text, int count, const char* primary_image, const char* uint_image,
		                                             const char* uint_sampled, const char* dimension, uint32_t arrayed)
		{
			const auto image_declaration = uint_images ? String8("") :
			    String8::FromPrintf("%%%s = OpTypeImage %%uint %s 0 %u 0 1 Unknown", uint_image, dimension, arrayed);
			const auto sampled_declaration = uint_images ? String8("") :
			    String8::FromPrintf("%%%s = OpTypeSampledImage %%%s", uint_sampled, uint_image);
			return String8(text).ReplaceStr("<buffers_num>", String8::FromPrintf("%d", count))
			                    .ReplaceStr("<image_type>", uint_images ? primary_image : uint_image)
			                    .ReplaceStr("<image_type_declaration>", image_declaration)
			                    .ReplaceStr("<sampled_type_declaration>", sampled_declaration);
		};
		if (m_bind->storage_buffers.buffers_num > 0)
		{
			m_source +=
			    String8(storage_buffers_types).ReplaceStr("<buffers_num>", String8::FromPrintf("%d", m_bind->storage_buffers.buffers_num));
			if (spirv_uses_buffer_atomics(m_code))
			{
				m_source += String8(storage_buffer_uint_types)
				                .ReplaceStr("<buffers_num>", String8::FromPrintf("%d", m_bind->storage_buffers.buffers_num));
			}
			if (spirv_uses_buffer_atomics64(m_code))
			{
				m_source += String8(storage_buffer_ulong_types)
				                .ReplaceStr("<buffers_num>", String8::FromPrintf("%d", m_bind->storage_buffers.buffers_num));
			}
		}
		if (m_bind->textures2D.textures2d_sampled_num > 0)
		{
			m_source += String8(textures_sampled_types)
			                .ReplaceStr("<buffers_num>", String8::FromPrintf("%d", m_bind->textures2D.textures2d_sampled_num))
			                .ReplaceStr("<image_scalar>", image_scalar)
			                .ReplaceStr("<image_dimension>", image_dimension)
			                .ReplaceStr("<arrayed>", "0");
			if (mixed_sampled_image_types || uint_images)
			{
				m_source += sampled_uint_types(textures_sampled_uint_types, m_bind->textures2D.textures2d_sampled_num,
				                               "ImageS", "ImageU", "SampledImageU", "2D", 0u);
			}
		}
		if (m_bind->textures2D.textures2d_sampled_depth_num > 0)
		{
			m_source += String8(textures_sampled_types_depth)
			                .ReplaceStr("<buffers_num>", String8::FromPrintf("%d", m_bind->textures2D.textures2d_sampled_depth_num))
			                .ReplaceStr("<image_scalar>", "float");
		}
		if (m_bind->textures2D.textures2d_array_sampled_num > 0)
		{
			m_source += String8(textures_sampled_types_array)
			                .ReplaceStr("<buffers_num>", String8::FromPrintf("%d", m_bind->textures2D.textures2d_array_sampled_num))
			                .ReplaceStr("<image_scalar>", image_scalar);
			if (mixed_sampled_image_types || uint_images)
			{
				m_source += sampled_uint_types(textures_sampled_uint_types_array, m_bind->textures2D.textures2d_array_sampled_num,
				                               "ImageSA", "ImageUA", "SampledImageUA", "2D", 1u);
			}
		}
		if (m_bind->textures2D.textures3d_sampled_num > 0)
		{
			m_source += String8(textures_sampled_types_3d)
			                .ReplaceStr("<buffers_num>", String8::FromPrintf("%d", m_bind->textures2D.textures3d_sampled_num))
			                .ReplaceStr("<image_scalar>", image_scalar);
			if (mixed_sampled_image_types || uint_images)
			{
				m_source += sampled_uint_types(textures_sampled_uint_types_3d, m_bind->textures2D.textures3d_sampled_num,
				                               "ImageS3D", "ImageU3D", "SampledImageU3D", "3D", 0u);
			}
		}
		if (m_bind->textures2D.textures2d_storage_num > 0)
		{
			// Views have pairwise distinct image types, so no declaration repeats.
			for (const auto& view: ShaderStorageImageViews(m_code, m_bind))
			{
				const bool arrayed = view.shape == ShaderGen5SampledTextureShape::TwoDimensionalArray;
				const bool volume = view.shape == ShaderGen5SampledTextureShape::ThreeDimensional;
				m_source += String8(textures_loaded_types)
				                .ReplaceStr("<image_type_declaration>",
				                            "%ImageL = OpTypeImage %<image_scalar> <image_dimension> 0 <arrayed> 0 2 <image_format>")
				                .ReplaceStr("<image_type>", "ImageL")
				                .ReplaceStr("<buffers_num>", String8::FromPrintf("%d", m_bind->textures2D.textures2d_storage_num))
				                .ReplaceStr("<image_scalar>", view.uint64 ? "ulong" : (view.unsigned_integer ? "uint" : "float"))
				                .ReplaceStr("<image_format>", view.image_format)
				                .ReplaceStr("<image_dimension>", volume ? "3D" : "2D")
				                .ReplaceStr("<arrayed>", arrayed ? "1" : "0")
				                .ReplaceStr("ImageL", view.image_type)
				                .ReplaceStr("textures2D_L", view.variable);
			}
			if (ShaderHasImageAtomic(m_code))
			{
				m_source += "%_ptr_Image_uint = OpTypePointer Image %uint\n";
			}
			if (ShaderHasImageAtomic64(m_code))
			{
				m_source += "%_ptr_Image_ulong = OpTypePointer Image %ulong\n";
			}
		}
		if (m_bind->samplers.samplers_num > 0)
		{
			m_source += String8(samplers_types).ReplaceStr("<buffers_num>", String8::FromPrintf("%d", m_bind->samplers.samplers_num));
		}
		if (ShaderGdsBufferBound(m_bind->gds_pointers))
		{
			m_source += String8(gds_types);
		}
		if (m_bind->push_constant_size > 0)
		{
			m_source += String8(m_bind->vsharp_uniform_buffer ? vsharp_uniform_types : vsharp_types)
			                .ReplaceStr("<buffers_num>", String8::FromPrintf("%d", m_bind->push_constant_size / 16));
		}
		if (m_bind->bindless_heap.used)
		{
			m_source += SpirvBindlessTypes(m_code, m_bind);
		}
	}

}

void Spirv::WriteConstants()
{
	FindConstants();

	static const char* comment = R"(
    ; Constants
         %true = OpConstantTrue %bool
        %false = OpConstantFalse %bool
    %float_2pi = OpConstant %float 6.283185307179586476925286766559
)";

	m_source += comment;

	for (const auto& c: m_constants)
	{
		m_source += String8::FromPrintf("%%%s = OpConstant %%%s %s\n", c.id.c_str(), c.type_str.c_str(), c.literal_str.c_str());
	}
	if (UsesGuestDeviceAddress() && m_bind != nullptr && m_bind->program_base_used && ShaderProgramWindowRequiredBytes(m_code) > 0u)
	{
		m_source += "%gda_pw_covers = OpSpecConstantFalse %bool\n";
	}
	if (SpirvUsesGen5BufferFormats(m_code))
	{
		m_source += SpirvGen5BufferFormatTable(*this);
	}
}

void Spirv::WriteGlobalVariables()
{
	static const char* pixel_variables   = R"(
              ;Variables
               <Variables>
)";
	static const char* vertex_variables  = R"(
              ;Variables
    %gl_VertexIndex = OpVariable %_ptr_Input_int Input
  %gl_InstanceIndex = OpVariable %_ptr_Input_int Input
      %outPerVertex = OpVariable %_ptr_Output_gl_PerVertex Output
            ; %param0 = OpVariable %_ptr_Output_v4float Output
               <Variables>
)";	static const char* compute_variables = R"(
              ;Variables
%gl_LocalInvocationID = OpVariable %_ptr_Input_v3uint Input
      %gl_WorkGroupID = OpVariable %_ptr_Input_v3uint Input
               <Variables>
)";

	Core::StringList8 vars;
	if (UsesDsAddtidLds())
	{
		vars.Add("%gl_LocalInvocationIndex = OpVariable %_ptr_Input_uint Input");
	}
	if (spirv_uses_subgroup_invocation(m_code) || UsesFragmentWaveTier() || UsesSplitComputeWave())
	{
		vars.Add(UsesSplitComputeWave() ? SplitWaveVariables() : String8("%gl_SubgroupInvocationID = OpVariable %_ptr_Input_uint Input"));
		if (m_code.GetType() == ShaderType::Pixel && !UsesFragmentCompute())
		{
			vars.Add("%gl_HelperInvocation = OpVariable %_ptr_Input_bool Input");
		}
	}
	if (UsesFragmentWaveTier() || spirv_uses_dpp_row(m_code))
	{
		vars.Add("%gl_SubgroupSize = OpVariable %_ptr_Input_uint Input");
	}
	if (UsesNativeComputeWave())
	{
		vars.Add("%gl_SubgroupID = OpVariable %_ptr_Input_uint Input");
	}
	if (UsesGraphicsProbeStorage())
	{
		vars.Add("%vertex_clip_probe = OpVariable %_ptr_StorageBuffer_VertexClipProbeRawStats StorageBuffer");
	}

	if (m_code.GetType() == ShaderType::Pixel && !UsesFragmentCompute() && !ShaderHasOnlyNullPixelExports(m_code))
	{
		const char* pointer_type = ShaderIsUint16MrtOutput(m_ps_input_info, 0u) ? "%_ptr_Output_v4uint" : "%_ptr_Output_v4float";
		vars.Add(String8::FromPrintf("%%outColor = OpVariable %s Output", pointer_type));
	}
	if (m_code.GetType() == ShaderType::Pixel && !UsesFragmentCompute() && m_ps_input_info != nullptr && !ShaderHasOnlyNullPixelExports(m_code))
	{
		for (int rt = 1; rt < 8; rt++)
		{
			if (m_ps_input_info->target_output_mode[rt] != 0)
			{
				const char* pointer_type =
				    ShaderIsUint16MrtOutput(m_ps_input_info, static_cast<uint32_t>(rt)) ? "%_ptr_Output_v4uint" : "%_ptr_Output_v4float";
				vars.Add(String8::FromPrintf("%%outColor%d = OpVariable %s Output", rt, pointer_type));
			}
		}
	}
	if (m_code.GetType() == ShaderType::Pixel && !UsesFragmentCompute() && ShaderCodeHasSafePixelDepthExport(m_code, m_ps_input_info))
	{
		vars.Add("%fragDepth = OpVariable %_ptr_Output_float Output");
	}

	if (m_bind != nullptr)
	{
		if (m_bind->storage_buffers.buffers_num > 0)
		{
			vars.Add(String8::FromPrintf("%%buf = OpVariable %%_ptr_StorageBuffer__arr_BufferObject_uint_%d StorageBuffer",
			                             m_bind->storage_buffers.buffers_num));
			if (spirv_uses_buffer_atomics(m_code))
			{
				vars.Add(String8::FromPrintf("%%buf_uint = OpVariable %%_ptr_StorageBuffer__arr_BufferObjectUint_uint_%d StorageBuffer",
				                             m_bind->storage_buffers.buffers_num));
			}
			if (spirv_uses_buffer_atomics64(m_code))
			{
				vars.Add(String8::FromPrintf("%%buf_ulong = OpVariable %%_ptr_StorageBuffer__arr_BufferObjectUlong_uint_%d StorageBuffer",
				                             m_bind->storage_buffers.buffers_num));
			}
		}
		if (m_bind->textures2D.textures2d_sampled_num > 0)
		{
			vars.Add(String8::FromPrintf("%%textures2D_S = OpVariable %%_ptr_UniformConstant__arr_ImageS_uint_%d UniformConstant",
			                             m_bind->textures2D.textures2d_sampled_num));
			if (UsesMixedSampledImageNumericTypes(m_bind) || UsesUnsignedIntegerImages(m_bind))
			{
				vars.Add(String8::FromPrintf("%%textures2D_U = OpVariable %%_ptr_UniformConstant__arr_ImageU_uint_%d UniformConstant",
				                             m_bind->textures2D.textures2d_sampled_num));
			}
		}
		if (m_bind->textures2D.textures2d_sampled_depth_num > 0)
		{
			vars.Add(String8::FromPrintf("%%textures2D_SD = OpVariable %%_ptr_UniformConstant__arr_ImageSD_uint_%d UniformConstant",
			                             m_bind->textures2D.textures2d_sampled_depth_num));
		}
		if (m_bind->textures2D.textures2d_array_sampled_num > 0)
		{
			vars.Add(String8::FromPrintf("%%textures2DA_S = OpVariable %%_ptr_UniformConstant__arr_ImageSA_uint_%d UniformConstant",
			                             m_bind->textures2D.textures2d_array_sampled_num));
			if (UsesMixedSampledImageNumericTypes(m_bind) || UsesUnsignedIntegerImages(m_bind))
			{
				vars.Add(String8::FromPrintf("%%textures2DA_U = OpVariable %%_ptr_UniformConstant__arr_ImageUA_uint_%d UniformConstant",
				                             m_bind->textures2D.textures2d_array_sampled_num));
			}
		}
		if (m_bind->textures2D.textures3d_sampled_num > 0)
		{
			vars.Add(String8::FromPrintf("%%textures3D_S = OpVariable %%_ptr_UniformConstant__arr_ImageS3D_uint_%d UniformConstant",
			                             m_bind->textures2D.textures3d_sampled_num));
			if (UsesMixedSampledImageNumericTypes(m_bind) || UsesUnsignedIntegerImages(m_bind))
			{
				vars.Add(String8::FromPrintf("%%textures3D_U = OpVariable %%_ptr_UniformConstant__arr_ImageU3D_uint_%d UniformConstant",
				                             m_bind->textures2D.textures3d_sampled_num));
			}
		}
		if (m_bind->textures2D.textures2d_storage_num > 0)
		{
			for (const auto& view: ShaderStorageImageViews(m_code, m_bind))
			{
				vars.Add(String8::FromPrintf("%%%s = OpVariable %%_ptr_UniformConstant__arr_%s_uint_%d UniformConstant",
				                             view.variable.c_str(), view.image_type.c_str(), m_bind->textures2D.textures2d_storage_num));
			}
		}
		if (m_bind->samplers.samplers_num > 0)
		{
			vars.Add(String8::FromPrintf("%%samplers = OpVariable %%_ptr_UniformConstant__arr_Sampler_uint_%d UniformConstant",
			                             m_bind->samplers.samplers_num));
		}
		if (ShaderGdsBufferBound(m_bind->gds_pointers))
		{
			vars.Add("%gds = OpVariable %_ptr_StorageBuffer_GDS StorageBuffer");
		}
		if (m_bind->push_constant_size > 0)
		{
			vars.Add(m_bind->vsharp_uniform_buffer ? "%vsharp = OpVariable %_ptr_Uniform_BufferResource Uniform"
			                                          : "%vsharp = OpVariable %_ptr_PushConstant_BufferResource PushConstant");
		}
		if (m_bind->bindless_heap.used)
		{
			SpirvBindlessAppendGlobalVars(m_code, m_bind, &vars);
		}
	}

	// The host stage, as for its types and the entry-point interface: a transported pixel shader runs as compute.
	if (HostType() == ShaderType::Compute && m_cs_input_info != nullptr && m_cs_input_info->lds_dwords > 0)
	{
		vars.Add("%lds = OpVariable %_ptr_Workgroup_lds_array_uint Workgroup");
	}

	switch (HostType())
	{
		case ShaderType::Pixel:
			if (m_ps_input_info != nullptr)
			{
				for (uint32_t i = 0; i < m_ps_input_info->input_num; i++)
				{
					if (ShaderPixelInputActive(*m_ps_input_info, i) && ShaderPixelCanonicalInterpolator(*m_ps_input_info, i) == i)
					{
						ShaderPixelInterpolator interpolator {};
						if (!ShaderDecodePixelInterpolator(m_ps_input_info->interpolator_settings[i], &interpolator)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !ShaderDecodePixelInterpolator(m_ps_input_info->interpolator_settings[i], &interpolator) condition ignored (continuing)\n"); }
						if (interpolator.source != ShaderPixelInterpolatorSource::Default)
						{
							vars.Add(String8::FromPrintf("%%attr%d = OpVariable %%%s Input", i,
							    interpolator.source == ShaderPixelInterpolatorSource::PerVertex
							        ? "_ptr_Input_custom_vertices" : "_ptr_Input_v4float"));
						}
					}
				}
				WriteCustomPixelVariables(&vars);
				if (m_ps_input_info->FrontFaceEnabled()) { vars.Add("%gl_FrontFacing = OpVariable %_ptr_Input_bool Input"); }
				if (m_ps_input_info->AncillaryEnabled()) { vars.Add("%gl_LayerIn = OpVariable %_ptr_Input_int Input"); }
				if (m_ps_input_info->ps_position || UsesPixelMrtProbe())
				{
					vars.Add("%gl_FragCoord = OpVariable %_ptr_Input_v4float Input");
				}
			}
			m_source += String8(pixel_variables).ReplaceStr("<Variables>", vars.Concat("\n" + String8(' ', 15)));
			break;
		case ShaderType::Vertex:
			if (m_vs_input_info != nullptr)
			{
				for (int i = 0; i < m_vs_input_info->resources_num; i++)
				{
					const auto format = VulkanResolveGen5VertexInputFormat(m_vs_input_info->resources[i].Format());
					const bool uint_input = format.numeric_class == VulkanVertexInputNumericClass::Uint;
					const int width = m_vs_input_info->resources_dst[i].registers_num;
					if (width < 1 || width > 4)
					{
						KYTY_LOG_DEBUG("WARNING: invalid registers_num %d in shader (continuing)\n", width);
						continue;
					}
					const String8 type = width == 1 ? String8(uint_input ? "uint" : "float")
					                                : String8::FromPrintf("v%d%s", width, uint_input ? "uint" : "float");
					vars.Add(String8::FromPrintf("%%attr%d = OpVariable %%_ptr_Input_%s Input", i, type.c_str()));
				}
			}
			for (int i = 0; i < ResolveVertexParameterCount(m_code, m_vs_input_info); i++)
			{
				vars.Add(String8::FromPrintf("%%param%d = OpVariable %%_ptr_Output_v4float Output", i));
			}
			if (UsesVertexLayerExport())
			{
				vars.Add("%gl_Layer = OpVariable %_ptr_Output_int Output");
			}
			m_source += String8(vertex_variables).ReplaceStr("<Variables>", vars.Concat("\n" + String8(' ', 15)));
			break;
		case ShaderType::Compute:
			if (m_cs_input_info != nullptr)
			{
				// WorkgroupSize takes precedence over LocalSize in Vulkan;
				// both must describe physical invocations, not guest lanes.
				const auto* local =
				    UsesNativeComputeWave() ? m_cs_input_info->wave_layout.physical_local : m_cs_input_info->threads_num;
				vars.Add(String8::FromPrintf("%%gl_WorkGroupSize = OpConstantComposite %%v3uint %%%s %%%s %%%s",
				                             GetConstantUint(local[0]).c_str(), GetConstantUint(local[1]).c_str(),
				                             GetConstantUint(local[2]).c_str()));
			}
			m_source += String8(compute_variables).ReplaceStr("<Variables>", vars.Concat("\n" + String8(' ', 15)));
			break;
		default: KYTY_LOG_DEBUG("WARNING: unknown shader type (continuing)\n"); return;
	}
	if (UsesFragmentCompute())
	{
		m_source += FragmentTransportVariables();
	}
}

void Spirv::WriteMainProlog()
{
	static const char* text = R"(
                   ; Function main
                   ; Prolog
       %main       = OpFunction %void None %function_void
       %main_label = OpLabel
)";

	m_source += text;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
void Spirv::WriteLocalVariables()
{
	FindVariables();

	Vector<int> packed_half_regs;
	for (const auto& inst: m_code.GetInstructions())
	{
		if (inst.type == ShaderInstructionType::VCvtPkrtzF16F32 && inst.dst.type == ShaderOperandType::Vgpr && inst.dst.size == 1)
		{
			bool exists = false;
			for (auto reg: packed_half_regs)
			{
				if (reg == inst.dst.register_id)
				{
					exists = true;
					break;
				}
			}
			if (!exists)
			{
				packed_half_regs.Add(inst.dst.register_id);
			}
		}
	}

	static const char* comment = R"(
    ; Registers
)";

	m_source += comment;
	m_source += "%exec_lane_lo = OpVariable %_ptr_Function_uint Function\n"
	            "%exec_lane_hi = OpVariable %_ptr_Function_uint Function\n";
	if (KeepsEndedWavesAtBarriers())
	{
		m_source += "%wave_ended = OpVariable %_ptr_Function_uint Function %uint_0\n";
	}
	for (const auto& skip: ScJoinSkips(m_code))
	{
		m_source += String8::FromPrintf("%%join_skip_%04" PRIx32 " = OpVariable %%_ptr_Function_bool Function %%false\n", skip.branch);
	}
	m_source += HeapRecordVariables();
	m_source += GuestWalkGroupVariables();

	for (const auto& c: m_variables)
	{
		auto value = operand_variable_to_str(c.op);
		m_source += String8::FromPrintf("%%%s = OpVariable %%_ptr_Function_%s Function\n", value.value.c_str(),
		                                Core::EnumName(value.type).ToLower().C_Str());
	}
	for (auto reg: packed_half_regs)
	{
		m_source += String8::FromPrintf("%%v%d_packed_half = OpVariable %%_ptr_Function_uint Function\n", reg);
	}
	std::set<std::pair<int, int>> scalar_spill_slots;
	for (const auto& inst: m_code.GetInstructions())
	{
		int register_id = 0;
		int lane        = 0;
		if (IsStaticScalarSpillWrite(inst, &register_id, &lane))
		{
			scalar_spill_slots.emplace(register_id, lane);
		}
	}
	for (const auto& slot: scalar_spill_slots)
	{
		m_source += String8::FromPrintf("%%%s = OpVariable %%_ptr_Function_float Function\n",
		                                ScalarSpillSlotName(slot.first, slot.second).c_str());
	}
	uint32_t tap_pc = 0;
	int      tap_register = 0;
	const bool fragment_tap = m_ps_input_info != nullptr &&
	                          FragmentTapSelection(m_code, m_ps_input_info->fragment_tap, &tap_pc, &tap_register);
	if (fragment_tap)
	{
		for (uint32_t component = 0; component < 4u; component++)
		{
			m_source += String8::FromPrintf("%%fs_tap_%u = OpVariable %%_ptr_Function_float Function\n", component);
		}
	}

	if (UsesDsAddtid() && !UsesDsAddtidLds())
	{
		m_source += "          %lds_addtid = OpVariable %_ptr_Function_lds_addtid_array Function\n";
	}
	if (UsesLaneScratch())
	{
		m_source += "          %lane_scratch = OpVariable %_ptr_Function_lane_scratch_array Function\n";
	}
	static const char* common_vars = R"(
             %temp_float = OpVariable %_ptr_Function_float Function
           %temp_v2float = OpVariable %_ptr_Function_v2float Function
           %temp_v3float = OpVariable %_ptr_Function_v3float Function
	       %temp_v4float = OpVariable %_ptr_Function_v4float Function
           %temp_int_0 = OpVariable %_ptr_Function_int Function
           %temp_int_1 = OpVariable %_ptr_Function_int Function
           %temp_int_2 = OpVariable %_ptr_Function_int Function
           %temp_int_3 = OpVariable %_ptr_Function_int Function
           %temp_int_4 = OpVariable %_ptr_Function_int Function
           %temp_int_5 = OpVariable %_ptr_Function_int Function
           %temp_uint_0 = OpVariable %_ptr_Function_uint Function
           %temp_uint_1 = OpVariable %_ptr_Function_uint Function
           %temp_uint_2 = OpVariable %_ptr_Function_uint Function
           %temp_uint_3 = OpVariable %_ptr_Function_uint Function
           %temp_uint_4 = OpVariable %_ptr_Function_uint Function
           %temp_uint_5 = OpVariable %_ptr_Function_uint Function
)";

	m_source += common_vars;
	if (UsesFragmentCompute())
	{
		m_source += FragmentLocalVariables();
	}
	m_source += SpirvBindlessLocalVariables(m_bind);
	if (fragment_tap)
	{
		for (uint32_t component = 0; component < 4u; component++)
		{
			m_source += String8::FromPrintf("               OpStore %%fs_tap_%u %%float_0_000000\n", component);
		}
	}
	for (auto reg: packed_half_regs)
	{
		m_source += String8::FromPrintf("OpStore %%v%d_packed_half %%uint_0\n", reg);
	}
	m_source += SpirvBindlessPrologInit(m_bind, this);

	if (m_code.GetType() == ShaderType::Vertex)
	{
		static const char* text = R"(
       %vertex_index_int = OpLoad %int %gl_VertexIndex
           %vertex_index = OpBitcast %float %vertex_index_int
                           OpStore %<v> %vertex_index
       %instance_index_int = OpLoad %int %gl_InstanceIndex
           %instance_index = OpBitcast %float %instance_index_int
                           OpStore %<i> %instance_index
)";
		if (m_vs_input_info != nullptr && m_vs_input_info->gs_prolog)
		{
			m_source += String8(text).ReplaceStr("<v>", "v5").ReplaceStr("<i>", "v8");
		} else
		{
			m_source += String8(text).ReplaceStr("<v>", "v0").ReplaceStr("<i>", "v3");
		}
	}

	if (!UsesFragmentCompute())
	{
		WritePixelPositionProlog();
		WriteCustomPixelProlog();
		WritePixelFrontFaceProlog();
		WritePixelAncillaryProlog();
	}

	if (HostType() == ShaderType::Compute)
	{
		static const char* text_thread_id = R"(
		%LocalInvocationID_114_<i> = OpAccessChain %_ptr_Input_uint %gl_LocalInvocationID %uint_<i>
        %LocalInvocationID_115_<i> = OpLoad %uint %LocalInvocationID_114_<i>
        %LocalInvocationID_116_<i> = OpBitcast %float %LocalInvocationID_115_<i>
               OpStore %v<i> %LocalInvocationID_116_<i>
)";

		static const char* text_group_id = R"(
        %WorkGroupID_120_<i> = OpAccessChain %_ptr_Input_uint %gl_WorkGroupID %uint_<i>
        %WorkGroupID_121_<i> = OpLoad %uint %WorkGroupID_120_<i>
               OpStore %<WorkGroupReg> %WorkGroupID_121_<i>
)";
		if (m_cs_input_info != nullptr)
		{
			if (UsesNativeComputeWave())
			{
				if (!EmitNativeComputeWaveProlog(&m_source))
				{
					EXIT("native-wave compute prolog contract unsupported\n");
				}
				if (UsesGeometryCompute() && !EmitGeometryProlog(&m_source))
				{
					EXIT("geometry compute prolog contract unsupported\n");
				}
			} else
			{
				for (int i = 0; i < m_cs_input_info->thread_ids_num; i++)
				{
					m_source += String8(text_thread_id).ReplaceStr("<i>", String8::FromPrintf("%d", i));
				}
			}

			int reg = 0;
			for (int i = 0; i < 3; i++)
			{
				if (m_cs_input_info->group_id[i])
				{
					m_source += String8(text_group_id)
					                .ReplaceStr("<WorkGroupReg>", String8::FromPrintf("s%u", m_cs_input_info->workgroup_register + reg))
					                .ReplaceStr("<i>", String8::FromPrintf("%d", i));
					reg++;
				}
			}
		}
	}

	if (m_bind != nullptr)
	{

		int buffer_index = 0;

		int shift_regs = (m_vs_input_info != nullptr && m_vs_input_info->gs_prolog ? 8 : 0);

		m_extended_mapping.clear();

		for (int i = 0; i < m_bind->storage_buffers.buffers_num; i++)
		{
			int  start_reg = m_bind->storage_buffers.start_register[i];
			bool extended  = m_bind->storage_buffers.extended[i];

			EXIT_IF(buffer_index + i >= static_cast<int>(m_bind->push_constant_size) / 16);
			if (m_bind->storage_buffers.dynamic_sload[i] || start_reg < 0)
			{
				// Dynamic S_LOAD and vertex-stream SSBOs have no user-SGPR home.
				// Writing them here would clobber live scalars (start_reg < 0).
				continue;
			}

			for (int f = 0; f < 4; f++)
			{
				if (extended)
				{
					EXIT_IF(start_reg < 16);
					if (shift_regs != 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: shift_regs != 0 condition ignored (continuing)\n"); }
					EXIT_IF(!SetMappedIndex(static_cast<int64_t>(start_reg) - 16 + f, buffer_index + i, f));
				} else
				{
					String8 reg = String8::FromPrintf("s%d", start_reg + f + shift_regs);
					m_source += EmitMetadataStore(buffer_index + i, f, reg);
				}
			}
		}

		buffer_index += m_bind->storage_buffers.buffers_num;

		for (int i = 0; i < m_bind->textures2D.textures_num; i++)
		{
			int  start_reg = m_bind->textures2D.desc[i].start_register;
			bool extended  = m_bind->textures2D.desc[i].extended;
			if (m_bind->textures2D.desc[i].dynamic_sload)
			{
				continue;
			}

			for (int ti = 0; ti < 2; ti++)
			{
				EXIT_IF(buffer_index + i * 2 + ti >= static_cast<int>(m_bind->push_constant_size) / 16);

				for (int f = 0; f < 4; f++)
				{
					if (extended)
					{
						EXIT_IF(start_reg < 16);
						if (shift_regs != 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: shift_regs != 0 condition ignored (continuing)\n"); }
						EXIT_IF(!SetMappedIndex(static_cast<int64_t>(start_reg) - 16 + 4 * ti + f, buffer_index + i * 2 + ti, f));
					} else
					{
						String8 reg = String8::FromPrintf("s%d", start_reg + 4 * ti + f + shift_regs);
						m_source += EmitMetadataStore(buffer_index + i * 2 + ti, f, reg);
					}
				}
			}
		}

		buffer_index += m_bind->textures2D.textures_num * 2;

		for (int i = 0; i < m_bind->samplers.samplers_num; i++)
		{
			int  start_reg = m_bind->samplers.start_register[i];
			bool extended  = m_bind->samplers.extended[i];
			if (m_bind->samplers.dynamic_sload[i])
			{
				continue;
			}

			EXIT_IF(buffer_index + i >= static_cast<int>(m_bind->push_constant_size) / 16);

			for (int f = 0; f < 4; f++)
			{
				if (extended)
				{
					EXIT_IF(start_reg < 16);
					if (shift_regs != 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: shift_regs != 0 condition ignored (continuing)\n"); }
					EXIT_IF(!SetMappedIndex(static_cast<int64_t>(start_reg) - 16 + f, buffer_index + i, f));
				} else
				{
					String8 reg = String8::FromPrintf("s%d", start_reg + f + shift_regs);
					m_source += EmitMetadataStore(buffer_index + i, f, reg);
				}
			}
		}

		buffer_index += m_bind->samplers.samplers_num;

		for (int i = 0; i < m_bind->gds_pointers.pointers_num; i++)
		{
			int  start_reg = m_bind->gds_pointers.start_register[i];
			bool extended  = m_bind->gds_pointers.extended[i];

			EXIT_IF(buffer_index + i / 4 >= static_cast<int>(m_bind->push_constant_size) / 16);

			if (extended)
			{
				EXIT_IF(start_reg < 16);
				if (shift_regs != 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: shift_regs != 0 condition ignored (continuing)\n"); }
				EXIT_IF(!SetMappedIndex(static_cast<int64_t>(start_reg) - 16, buffer_index + i / 4, i % 4));
			} else
			{
				String8 reg = String8::FromPrintf("s%d", start_reg + shift_regs);
				m_source += EmitMetadataStore(buffer_index + i / 4, i % 4, reg);
			}
		}

		buffer_index += (m_bind->gds_pointers.pointers_num > 0 ? (m_bind->gds_pointers.pointers_num - 1) / 4 + 1 : 0);

		auto is_descriptor_register = [this](int reg)
		{
			for (int i = 0; i < m_bind->storage_buffers.buffers_num; ++i)
			{
				if (!m_bind->storage_buffers.extended[i] && !m_bind->storage_buffers.dynamic_sload[i] &&
				    m_bind->storage_buffers.start_register[i] >= 0 && reg >= m_bind->storage_buffers.start_register[i] &&
				    reg < m_bind->storage_buffers.start_register[i] + 4)
				{
					return true;
				}
			}
			for (int i = 0; i < m_bind->textures2D.textures_num; ++i)
			{
				if (!m_bind->textures2D.desc[i].extended && !m_bind->textures2D.desc[i].dynamic_sload &&
				    m_bind->textures2D.desc[i].start_register >= 0 && reg >= m_bind->textures2D.desc[i].start_register &&
				    reg < m_bind->textures2D.desc[i].start_register + 8)
				{
					return true;
				}
			}
			for (int i = 0; i < m_bind->samplers.samplers_num; ++i)
			{
				if (!m_bind->samplers.extended[i] && !m_bind->samplers.dynamic_sload[i] &&
				    m_bind->samplers.start_register[i] >= 0 && reg >= m_bind->samplers.start_register[i] &&
				    reg < m_bind->samplers.start_register[i] + 4)
				{
					return true;
				}
			}
			return false;
		};

		for (int i = 0; i < m_bind->direct_sgprs.sgprs_num; i++)
		{
			int start_reg = m_bind->direct_sgprs.start_register[i];
			const bool absolute = m_bind->direct_sgprs.absolute_register[i];
			if (!absolute && is_descriptor_register(start_reg))
			{
				continue;
			}

			EXIT_IF(buffer_index + i / 4 >= static_cast<int>(m_bind->push_constant_size) / 16);

			String8 reg = String8::FromPrintf("s%d", start_reg + (absolute ? 0 : shift_regs));
			m_source += EmitMetadataStore(buffer_index + i / 4, i % 4, reg);
		}

		/* buffer_index += (m_bind->direct_sgprs.sgprs_num > 0 ? (m_bind->direct_sgprs.sgprs_num - 1) / 4 + 1 : 0); */

		if (m_bind->extended.used)
		{
			// TODO() load pointer

			KYTY_LOG_DEBUG("Extended mapping: ");
			for (const auto& [offset, mapping]: m_extended_mapping)
			{
				KYTY_LOG_DEBUG("%d={%d, %d} ", offset, mapping[0], mapping[1]);
			}
			KYTY_LOG_DEBUG("\n");
		}
	}

	if (UsesNativeComputeWave())
	{
		m_source += "%native_wave_in_group_exec = OpSelect %uint %native_wave_in_group %uint_1 %uint_0\n"
		            "OpStore %exec_lane_lo %native_wave_in_group_exec\n";
	} else
	{
		m_source += "OpStore %exec_lane_lo %uint_1\n";
	}
	m_source += "OpStore %exec_lane_hi %uint_0\nOpStore %scc %uint_0\n";
	if (m_cs_input_info != nullptr && m_bind != nullptr && m_bind->thread_limits_used)
	{
		m_source += EmitNativeThreadLimitExec();
	}
	m_source += "%native_initial_exec = OpLoad %uint %exec_lane_lo\n"
	            "%native_initial_live = OpINotEqual %bool %native_initial_exec %uint_0\n";
	if (UsesLanePrivateMasks())
	{
		const auto all_ones = GetConstantUint(0xffffffffu);
		m_source += String8("%native_initial_mask = OpSelect %uint %native_initial_live %<all_ones> %uint_0\n"
		                    "OpStore %exec_lo %native_initial_mask\n"
		                    "OpStore %exec_hi %native_initial_mask\n")
		                .ReplaceStr("<all_ones>", all_ones);
	} else
	{
		m_source += NativeMaskBallot("native_initial_live", "native_initial_ballot");
		m_source += "%native_initial_lo = OpCompositeExtract %uint %native_initial_ballot 0\n"
		            "%native_initial_hi = OpCompositeExtract %uint %native_initial_ballot 1\n"
		            "OpStore %exec_lo %native_initial_lo\nOpStore %exec_hi %native_initial_hi\n";
	}
	// Non-compute waves start with every lane live (`OpStore %exec_lane_lo %uint_1` above),
	// and whole-wave compute dispatches have every membership bit set.
	const bool whole_waves = UsesNativeComputeWave() && !(m_bind != nullptr && m_bind->thread_limits_used) &&
	                         (m_cs_input_info->wave_layout.guest_local[0] * m_cs_input_info->wave_layout.guest_local[1] *
	                          m_cs_input_info->wave_layout.guest_local[2]) %
	                                 m_cs_input_info->wave_layout.guest_wave_size ==
	                             0u;
	const bool all_lanes_live = whole_waves || HasFusedVertexLanes() ||
	                            ((m_code.GetType() == ShaderType::Pixel ||
	                              (m_code.GetType() == ShaderType::Compute && !UsesNativeComputeWave())) &&
	                             !UsesFragmentCompute() && !UsesGeometryCompute() &&
	                             !(m_bind != nullptr && m_bind->thread_limits_used));
	m_source += all_lanes_live ? NativeExecAllLanes() : NativeExecRefresh("initial");
	if (m_vs_input_info != nullptr && m_vs_input_info->gs_prolog && !UsesGeometryCompute())
	{
		// One host subgroup is one guest wave (see ShaderNggFront.h): s3 counts every lane
		// up to the highest live one, as vertices [7:0] and as primitives [15:8]; s2 holds
		// the same counts as the subgroup's, vertices [20:12] and primitives [30:22].
		m_source += "%ngg_wave_msb = OpGroupNonUniformBallotFindMSB %uint %uint_3 %native_initial_ballot\n"
		            "%ngg_wave_lanes = OpIAdd %uint %ngg_wave_msb %uint_1\n"
		            "%ngg_wave_primitives = OpShiftLeftLogical %uint %ngg_wave_lanes %uint_8\n"
		            "%ngg_wave_info = OpBitwiseOr %uint %ngg_wave_primitives %ngg_wave_lanes\n"
		            "OpStore %s3 %ngg_wave_info\n"
		            "%ngg_group_vertices = OpShiftLeftLogical %uint %ngg_wave_lanes %uint_12\n"
		            "%ngg_group_primitives = OpShiftLeftLogical %uint %ngg_wave_lanes %uint_22\n"
		            "%ngg_group_info = OpBitwiseOr %uint %ngg_group_primitives %ngg_group_vertices\n"
		            "OpStore %s2 %ngg_group_info\n";
	}
	if (UsesFragmentCompute())
	{
		m_source += FragmentProlog();
	}
	m_source += "\n";
}

// Pixel exports depend on the color-format state of every target (mode:number:order per MRT).
String8 Spirv::ExportBindingSummary(const ShaderInstruction& inst) const
{
	if (m_ps_input_info == nullptr || inst.type != ShaderInstructionType::Exp)
	{
		return {};
	}
	String8 summary = " targets=";
	for (uint32_t target = 0; target < 8u; ++target)
	{
		summary += String8::FromPrintf("%s%u:%u:%u", target == 0u ? "" : ",", m_ps_input_info->target_output_mode[target],
		                               m_ps_input_info->target_output_number[target], m_ps_input_info->target_output_order[target]);
	}
	return summary;
}

String8 Spirv::ImageBindingSummary(const ShaderInstruction& inst) const
{
	if (m_bind == nullptr || !IsImageInstruction(inst))
	{
		return {};
	}
	const int base    = m_vs_input_info != nullptr && m_vs_input_info->gs_prolog ? 8 : 0;
	String8   summary = String8::FromPrintf(" tex_index=%d sampler_index=%d sloads=%u tex=", ShaderFindImageSampledTextureDescriptor(inst, *m_bind, base),
	                                        ShaderFindImageSamplerDescriptor(inst, *m_bind, base), m_bind->dynamic_sloads.records.Size());
	for (int i = 0; i < m_bind->textures2D.textures_num; ++i)
	{
		const auto& desc = m_bind->textures2D.desc[i];
		summary += String8::FromPrintf("%ss%d%s:u%u:sh%u:t%u%s", i == 0 ? "" : ",", desc.start_register, desc.extended ? "e" : "",
		                               static_cast<unsigned>(desc.usage), static_cast<unsigned>(ShaderResolvedSampledTextureShape(desc)),
		                               static_cast<unsigned>(desc.texture.Type()), desc.dynamic_sload ? ":dyn" : "");
	}
	return summary;
}

String8 Spirv::EmitMetadataLoad(int row, int field, const String8&id) const
{
	uint32_t value = 0;
	if (m_bind != nullptr && ShaderKnownMetadataResourceIndex(*m_bind, Config::IsNextGen(), row, field, &value))
	{
		return String8::FromPrintf("%%%s = OpCopyObject %%uint %%%s\n", id.c_str(), GetConstantUint(value).c_str());
	}
	return String8::FromPrintf("%%%s_ptr = OpAccessChain %%%s %%vsharp %%int_0 %%%s %%%s\n%%%s = OpLoad %%uint %%%s_ptr\n", id.c_str(),
							   m_bind->vsharp_uniform_buffer ? "_ptr_Uniform_uint" : "_ptr_PushConstant_uint", GetConstantInt(row).c_str(),
							   GetConstantInt(field).c_str(), id.c_str(), id.c_str());
}

String8 Spirv::EmitMetadataStore(int row, int field, const String8&reg) const
{
	const auto id = String8::FromPrintf("vsharp_value_%s_%d_%d", reg.c_str(), row, field);
	return EmitMetadataLoad(row, field, id) + String8::FromPrintf("OpStore %%%s %%%s\n", reg.c_str(), id.c_str());
}

// Loads dispatch thread limit word `axis` from the per-dispatch metadata.
String8 Spirv::EmitThreadLimitLoad(uint32_t axis, const String8&id) const
{
	return String8::FromPrintf("%%%s_ptr = OpAccessChain %%%s %%vsharp %%int_0 %%%s %%%s\n%%%s = OpLoad %%uint %%%s_ptr\n", id.c_str(),
	                           m_bind->vsharp_uniform_buffer ? "_ptr_Uniform_uint" : "_ptr_PushConstant_uint",
	                           GetConstantInt(static_cast<int>(m_bind->thread_limits_offset_dw / 4u)).c_str(),
	                           GetConstantInt(static_cast<int>(axis)).c_str(), id.c_str(), id.c_str());
}

// Native compute: an invocation whose global ID is past a thread limit starts
// with EXEC clear, like the lanes the hardware never launches.
String8 Spirv::EmitNativeThreadLimitExec() const
{
	String8 source;
	static const char* const coordinate_names[3] = {"x", "y", "z"};
	for (uint32_t axis = 0; axis < 3u; axis++)
	{
		const auto a = String8::FromPrintf("tl_native_%u", axis);
		source += EmitThreadLimitLoad(axis, a + "_limit");
		source += String8::FromPrintf("%%%s_group_ptr = OpAccessChain %%_ptr_Input_uint %%gl_WorkGroupID %%uint_%u\n"
		                              "%%%s_group = OpLoad %%uint %%%s_group_ptr\n"
		                              "%%%s_base = OpIMul %%uint %%%s_group %%%s\n",
		                              a.c_str(), axis, a.c_str(), a.c_str(), a.c_str(), a.c_str(),
		                              GetConstantUint(m_cs_input_info->threads_num[axis]).c_str());
		if (UsesNativeComputeWave())
		{
			source += String8::FromPrintf("%%%s_local = OpCopyObject %%uint %%native_wave_coord_%s\n", a.c_str(), coordinate_names[axis]);
		} else
		{
			source += String8::FromPrintf("%%%s_local_ptr = OpAccessChain %%_ptr_Input_uint %%gl_LocalInvocationID %%uint_%u\n"
			                              "%%%s_local = OpLoad %%uint %%%s_local_ptr\n",
			                              a.c_str(), axis, a.c_str(), a.c_str());
		}
		source += String8::FromPrintf("%%%s_global = OpIAdd %%uint %%%s_base %%%s_local\n"
		                              "%%%s_ok = OpULessThan %%bool %%%s_global %%%s_limit\n",
		                              a.c_str(), a.c_str(), a.c_str(), a.c_str(), a.c_str(), a.c_str());
	}
	source += "%tl_native_xy = OpLogicalAnd %bool %tl_native_0_ok %tl_native_1_ok\n"
	          "%tl_native_ok = OpLogicalAnd %bool %tl_native_xy %tl_native_2_ok\n";
	// Padding lanes of a partial trailing wave stay inactive under any limit.
	source += UsesNativeComputeWave() ? "%tl_native_live = OpLogicalAnd %bool %tl_native_ok %native_wave_in_group\n"
	                                  : "%tl_native_live = OpCopyObject %bool %tl_native_ok\n";
	source += "%tl_native_exec = OpSelect %uint %tl_native_live %uint_1 %uint_0\n"
	          "OpStore %exec_lane_lo %tl_native_exec\n";
	return source;
}

// Format loads of a fetch-embedded vertex program that the attribute and buffer table
// registers type as vertex-attribute fetches, with the attribute semantic each one reads.
static Vector<std::pair<ShaderInstruction, int>> DetectVertexFetchSemantics(const ShaderCode& code, int fetch_attrib_reg,
                                                                           int fetch_buffer_reg)
{
	enum class Type
	{
		Unknown,
		Attrib,
		Buffer,
		Index
	};

	struct VgprInfo
	{
		Type type = Type::Unknown;
	};

	struct SgprInfo
	{
		Type type      = Type::Unknown;
		int  attrib_id = 0;
	};

	auto is_sgpr = [](const ShaderOperand& op)
	{ return op.type == ShaderOperandType::Sgpr || op.type == ShaderOperandType::VccLo || op.type == ShaderOperandType::VccHi; };
	auto sgpr_reg = [](const ShaderOperand& op)
	{ return (op.type == ShaderOperandType::VccLo ? 106 : (op.type == ShaderOperandType::VccHi ? 107 : op.register_id)); };
	auto is_vgpr  = [](const ShaderOperand& op) { return op.type == ShaderOperandType::Vgpr; };
	auto vgpr_reg = [](const ShaderOperand& op) { return op.register_id; };

	int shift_regs = 8;
	int attrib_reg = fetch_attrib_reg + shift_regs;
	int buffer_reg = fetch_buffer_reg + shift_regs;

	Vector<ShaderControlFlowBlock> blocks;

	blocks.Add(code.ReadBlock(0));

	for (const auto& label: code.GetLabels())
	{
		blocks.Add(code.ReadBlock(label.GetDst()));
	}

	for (const auto& label: code.GetIndirectLabels())
	{
		blocks.Add(code.ReadBlock(label.GetDst()));
	}

	Vector<std::pair<ShaderInstruction, int>> load_instructions;

	for (const auto& block: blocks)
	{
		auto block_code = code.ReadIntructions(block);

		Core::Array<SgprInfo, 108> sgprs;
		Core::Array<VgprInfo, 256> vgprs;

		// A register keeps its role only until another instruction writes it.
		auto clear_dst = [&](const ShaderOperand& dst)
		{
			if (is_sgpr(dst))
			{
				for (int i = 0; i < std::max(dst.size, 1) && sgpr_reg(dst) + i < 108; i++)
				{
					sgprs[sgpr_reg(dst) + i] = {};
				}
			} else if (is_vgpr(dst))
			{
				for (int i = 0; i < std::max(dst.size, 1) && vgpr_reg(dst) + i < 256; i++)
				{
					vgprs[vgpr_reg(dst) + i] = {};
				}
			}
		};

		for (const auto& inst: block_code)
		{
			const auto prior_sgprs = sgprs;
			const auto index_type  = is_vgpr(inst.src[0]) ? vgprs[vgpr_reg(inst.src[0])].type : Type::Unknown;
			clear_dst(inst.dst);
			clear_dst(inst.dst2);

			switch (inst.type)
			{
				case ShaderInstructionType::SLoadDword:
				case ShaderInstructionType::SLoadDwordx2:
				case ShaderInstructionType::SLoadDwordx4:
				case ShaderInstructionType::SLoadDwordx8:
				case ShaderInstructionType::SLoadDwordx16:
					if (is_sgpr(inst.src[0]) && sgpr_reg(inst.src[0]) == attrib_reg && operand_is_constant(inst.src[1]) &&
					    inst.src[1].constant.i >= 0)
					{
						int register_id = sgpr_reg(inst.dst);
						int index       = inst.src[1].constant.i / 4;
						for (int i = 0; i < inst.dst.size; i++)
						{
							sgprs[register_id + i].type      = Type::Attrib;
							sgprs[register_id + i].attrib_id = i + index;
						}
					}
					if (is_sgpr(inst.src[0]) && sgpr_reg(inst.src[0]) == buffer_reg && is_sgpr(inst.src[1]) &&
					    prior_sgprs[sgpr_reg(inst.src[1])].type == Type::Attrib)
					{
						int register_id = sgpr_reg(inst.dst);
						for (int i = 0; i < inst.dst.size; i++)
						{
							sgprs[register_id + i].type      = Type::Buffer;
							sgprs[register_id + i].attrib_id = prior_sgprs[sgpr_reg(inst.src[1])].attrib_id;
						}
					}
					break;

				case ShaderInstructionType::VCndmaskB32:
					if (is_vgpr(inst.src[0]) && vgpr_reg(inst.src[0]) == 8 && is_vgpr(inst.src[1]) && vgpr_reg(inst.src[1]) == 5)
					{
						vgprs[vgpr_reg(inst.dst)].type = Type::Index;
					}
					break;

				case ShaderInstructionType::SBfeU32:
				case ShaderInstructionType::SAndB32:
				case ShaderInstructionType::SLshlB32:
					if (is_sgpr(inst.src[0]) && prior_sgprs[sgpr_reg(inst.src[0])].type == Type::Attrib && operand_is_constant(inst.src[1]))
					{
						sgprs[sgpr_reg(inst.dst)] = prior_sgprs[sgpr_reg(inst.src[0])];
					}
					break;

				case ShaderInstructionType::BufferLoadFormatX:
				case ShaderInstructionType::BufferLoadFormatXy:
				case ShaderInstructionType::BufferLoadFormatXyz:
				case ShaderInstructionType::BufferLoadFormatXyzw:
					// Only a load indexed by the vertex or instance id, through a V# of the buffer
					// table at an attribute's offset, is an attribute fetch. Any other format load
					// (a user-data V#, a computed index) stays a buffer load.
					if (index_type == Type::Index && is_sgpr(inst.src[1]) &&
					    prior_sgprs[sgpr_reg(inst.src[1])].type == Type::Buffer && is_sgpr(inst.src[2]) &&
					    prior_sgprs[sgpr_reg(inst.src[2])].type == Type::Attrib)
					{
						load_instructions.Add({inst, prior_sgprs[sgpr_reg(inst.src[1])].attrib_id});
					}
					break;
				default: break;
			}
		}
	}

	return load_instructions;
}

static int FindVertexInputResource(const ShaderVertexInputInfo& info, int semantic)
{
	for (int i = 0; i < info.resources_num; i++)
	{
		if (info.resources_dst[i].semantic == semantic)
		{
			return i;
		}
	}
	return -1;
}

Vector<std::pair<ShaderInstruction, int>> ShaderDetectVertexFetchLoads(const ShaderCode& code, const ShaderVertexInputInfo& info)
{
	Vector<std::pair<ShaderInstruction, int>> load_instructions;
	for (const auto& [inst, semantic]: DetectVertexFetchSemantics(code, info.fetch_attrib_reg, info.fetch_buffer_reg))
	{
		const int resource = FindVertexInputResource(info, semantic);
		if (resource < 0)
		{
			// No attribute-table semantic: keep BufferLoadFormat and
			// address through the live V# / vertex-stream SSBO.
			KYTY_LOG_DEBUG("WARNING: vertex fetch semantic missing input resource (continuing)\n");
			continue;
		}
		load_instructions.Add({inst, resource});
	}
	return load_instructions;
}

static int AttribTableLoadDwords(ShaderInstructionType type)
{
	switch (type)
	{
		case ShaderInstructionType::SLoadDword: return 1;
		case ShaderInstructionType::SLoadDwordx2: return 2;
		case ShaderInstructionType::SLoadDwordx4: return 4;
		case ShaderInstructionType::SLoadDwordx8: return 8;
		case ShaderInstructionType::SLoadDwordx16: return 16;
		default: return 0;
	}
}

// Dwords of the attribute table that scalar loads of the fused-front attribute register
// read. A load with a non-constant offset may reach any dword.
static bool OperandCoversScalar(const ShaderOperand& op, unsigned word)
{
	unsigned first = 0;
	unsigned count = 0;
	return LaneFlow::ScalarRange(op, &first, &count) && word >= first && word < first + count;
}

static bool EndsStraightLine(ShaderInstructionType type)
{
	return LaneFlow::AnyPrefix(type, {"SBranch", "SCbranch", "SSetpc", "SSwappc", "SCall", "SEndpgm"});
}

// SCC of the instruction before `first` cannot be read: a definite SCC writer comes first.
static bool SccDeadFrom(const ShaderCode& code, uint32_t first)
{
	const auto& instructions = code.GetInstructions();
	for (uint32_t i = first; i < instructions.Size(); i++)
	{
		const auto& inst = instructions.At(i);
		if (inst.type == ShaderInstructionType::SEndpgm)
		{
			return true;
		}
		if (EndsStraightLine(inst.type) || LaneFlow::ReadsSccImplicitly(inst.type) ||
		    std::any_of(inst.src, inst.src + inst.src_num, [](const auto& op) { return op.type == ShaderOperandType::Scc; }))
		{
			return false;
		}
		if (LaneFlow::AnyPrefix(inst.type, {"SCmp", "SAnd", "SOr", "SXor", "SLsh", "SBfe"}))
		{
			return true;
		}
	}
	return false;
}

// Bits of scalar `word` that code from instruction `first` on can observe. Only a straight
// line of field extractions is followed; any other reader demands the whole word.
static uint32_t ScalarDemandedBits(const ShaderCode& code, uint32_t first, unsigned word, int depth)
{
	if (depth > 8 || word > LaneFlow::kVccLoWord + 1u)
	{
		return ~0u;
	}
	const bool  is_vcc       = word >= LaneFlow::kVccLoWord;
	const auto& instructions = code.GetInstructions();
	uint32_t    demanded     = 0;
	for (uint32_t i = first; i < instructions.Size(); i++)
	{
		const auto& inst = instructions.At(i);
		if (inst.type == ShaderInstructionType::SEndpgm)
		{
			return demanded;
		}
		if (EndsStraightLine(inst.type) || (is_vcc && LaneFlow::MayReadVcc(inst.type)))
		{
			return ~0u;
		}
		for (int s = 0; s < inst.src_num; s++)
		{
			if (!OperandCoversScalar(inst.src[s], word))
			{
				continue;
			}
			const bool     constant_other = inst.src_num == 2 && operand_is_constant(inst.src[1 - s]);
			const uint32_t other          = constant_other ? inst.src[1 - s].constant.u : 0u;
			unsigned       dst_word       = 0;
			unsigned       dst_count      = 0;
			const bool     dst_scalar     = LaneFlow::ScalarRange(inst.dst, &dst_word, &dst_count) && dst_count == 1u;
			if (inst.type == ShaderInstructionType::SAndB32 && constant_other)
			{
				demanded |= other;
			} else if (inst.type == ShaderInstructionType::SBfeU32 && s == 0 && constant_other)
			{
				const uint32_t width = (other >> 16u) & 0x7fu;
				demanded |= (width >= 32u ? ~0u : (1u << width) - 1u) << (other & 31u);
			} else if (inst.type == ShaderInstructionType::SLshlB32 && s == 0 && constant_other && dst_scalar && SccDeadFrom(code, i + 1))
			{
				demanded |= ScalarDemandedBits(code, i + 1, dst_word, depth + 1) >> (other & 31u);
			} else if (inst.type == ShaderInstructionType::SMovB32 && dst_scalar)
			{
				demanded |= ScalarDemandedBits(code, i + 1, dst_word, depth + 1);
			} else
			{
				return ~0u;
			}
		}
		if (OperandCoversScalar(inst.dst, word))
		{
			const bool always_written =
			    (LaneFlow::IsScalarAlu(inst.type) && !LaneFlow::StartsWith(inst.type, "SCmov")) || LaneFlow::IsScalarLoad(inst.type);
			return always_written ? demanded : ~0u;
		}
	}
	return ~0u;
}

static void ScanAttribTableLoads(const ShaderCode& code, int fetch_attrib_reg, ShaderVertexStreamAccessScan* scan)
{
	constexpr int kGsFrontUserDataBase = 8;
	constexpr int kDwords              = ShaderVertexInputInfo::RES_MAX;
	auto&         demanded             = scan->attrib_demanded_bits;
	const auto&   instructions         = code.GetInstructions();
	for (uint32_t index = 0; index < instructions.Size(); index++)
	{
		const auto& inst  = instructions.At(index);
		const int   count = AttribTableLoadDwords(inst.type);
		if (count == 0 || inst.src[0].type != ShaderOperandType::Sgpr || inst.src[0].register_id != fetch_attrib_reg + kGsFrontUserDataBase)
		{
			continue;
		}
		scan->attrib_load_pcs.Add(inst.pc);
		if (!operand_is_constant(inst.src[1]) || inst.src[1].constant.i < 0)
		{
			std::fill(std::begin(demanded), std::end(demanded), ~0u);
			continue;
		}
		const int first = inst.src[1].constant.i / 4;
		for (int i = first; i < first + count && i < kDwords; i++)
		{
			demanded[i] |= inst.dst.type == ShaderOperandType::Sgpr
			                   ? ScalarDemandedBits(code, index + 1, static_cast<unsigned>(inst.dst.register_id + i - first), 0)
			                   : ~0u;
		}
	}
}

ShaderVertexStreamAccessScan ShaderScanVertexStreamAccesses(const ShaderCode& code, int fetch_attrib_reg, int fetch_buffer_reg)
{
	ShaderVertexStreamAccessScan scan;
	scan.fetch_attrib_reg   = fetch_attrib_reg;
	scan.fetch_buffer_reg   = fetch_buffer_reg;
	ScanAttribTableLoads(code, fetch_attrib_reg, &scan);
	for (const auto& [inst, semantic]: DetectVertexFetchSemantics(code, fetch_attrib_reg, fetch_buffer_reg))
	{
		scan.fetch_candidates.Add(std::pair<uint32_t, int> {inst.pc, semantic});
	}
	for (const auto& inst: code.GetInstructions())
	{
		const auto name = Core::EnumName8(inst.type);
		if (!name.StartsWith("Buffer") && !name.StartsWith("TBuffer") && !name.StartsWith("Tbuffer"))
		{
			continue;
		}
		if (!scan.fetch_candidates.Contains(inst.pc, [](const auto& candidate, uint32_t pc) { return candidate.first == pc; }))
		{
			scan.unconditional_reader = true;
			break;
		}
	}
	return scan;
}

bool ShaderVertexStreamStorageHasReader(const ShaderVertexStreamAccessScan& scan, const ShaderVertexInputInfo& info)
{
	if (scan.unconditional_reader)
	{
		return true;
	}
	const auto fetched = [&](uint32_t pc)
	{
		for (const auto& [candidate_pc, semantic]: scan.fetch_candidates)
		{
			if (candidate_pc == pc && FindVertexInputResource(info, semantic) >= 0)
			{
				return true;
			}
		}
		return false;
	};
	for (const auto& candidate: scan.fetch_candidates)
	{
		if (!fetched(candidate.first))
		{
			return true;
		}
	}
	return false;
}

void Spirv::DetectFetch()
{
	EXIT_IF(m_vs_input_info == nullptr);
	EXIT_IF(!m_vs_input_info->fetch_embedded);

	if (!m_vs_input_info->gs_prolog) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !m_vs_input_info->gs_prolog condition ignored (continuing)\n"); }
	if (m_vs_input_info->fetch_inline) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: m_vs_input_info->fetch_inline condition ignored (continuing)\n"); }

	const auto load_instructions = ShaderDetectVertexFetchLoads(m_code, *m_vs_input_info);

	for (auto& inst: m_code.GetInstructions())
	{
		if (auto index = load_instructions.Find(inst.pc, [](auto i, auto pc) { return i.first.pc == pc; });
		    load_instructions.IndexValid(index))
		{
			const auto& p = load_instructions.At(index);

			KYTY_LOG_DEBUG("load vertex: pc = 0x%08" PRIx32 ", size = %d, attrib_id = %d\n", p.first.pc, p.first.dst.size, p.second);

			EXIT_IF(inst.type != p.first.type);
			EXIT_IF(inst.format != p.first.format);

			switch (inst.type)
			{
				case ShaderInstructionType::BufferLoadFormatX: inst.type = ShaderInstructionType::FetchX; break;
				case ShaderInstructionType::BufferLoadFormatXy: inst.type = ShaderInstructionType::FetchXy; break;
				case ShaderInstructionType::BufferLoadFormatXyz: inst.type = ShaderInstructionType::FetchXyz; break;
				case ShaderInstructionType::BufferLoadFormatXyzw: inst.type = ShaderInstructionType::FetchXyzw; break;
				default: break;
			}

			inst.src[2].type       = ShaderOperandType::IntegerInlineConstant;
			inst.src[2].size       = 0;
			inst.src[2].constant.i = p.second;
		}
	}
}

void Spirv::WriteInstructions()
{
	ModifyCode();

	const bool  uses_arrayed_2d_sampled_images = UsesArrayed2dImages(m_bind, ShaderTextureUsage::ReadOnly);
	const bool  uses_arrayed_2d_storage_images = UsesArrayed2dImages(m_bind, ShaderTextureUsage::ReadWrite);
	const bool  uses_uint_images                = UsesUnsignedIntegerImages(m_bind);
	int         index        = -1;
	uint32_t    scalar_probe_site = 0;
	const auto& instructions = m_code.GetInstructions();
	bool        need_debug   = (Config::SpirvDebugPrintfEnabled() && !m_code.GetDebugPrintfs().IsEmpty());
	for (const auto& inst: instructions)
	{
		index++;
		const uint32_t emitted_from = m_source.Size();
		if (uses_arrayed_2d_sampled_images && IsSampledImageInstruction(inst) &&
		                     !SupportsArrayed2dImageInstruction(inst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: uses_arrayed_2d_sampled_images && IsSampledImageInstruction(inst) && condition ignored (continuing)\n"); }
		if (uses_arrayed_2d_storage_images && IsStorageImageInstruction(inst) &&
		                     !SupportsArrayed2dImageInstruction(inst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: uses_arrayed_2d_storage_images && IsStorageImageInstruction(inst) && condition ignored (continuing)\n"); }
		// Mixed 2D/3D sampled descriptors carry an explicit runtime tag. Image
		// operations that have not yet needed a 3D coordinate keep their 2D
		// path; ImageSampleL below consumes the tagged 3D path used by the
		// captured material shader.
		if (uses_uint_images && IsImageInstruction(inst) && !SupportsArrayed2dImageInstruction(inst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: uses_uint_images && IsImageInstruction(inst) && !SupportsArrayed2dImageInstruction(inst) condition ignored (continuing)\n"); }

		WriteLabel(index);
		if (HasLdsOrderBarriers())
		{
			const auto& barriers = m_cs_input_info->lds_order_barriers;
			if (std::find(barriers.begin(), barriers.end(), static_cast<uint32_t>(index)) != barriers.end() &&
			    !Recompile_SBarrier_Empty(static_cast<uint32_t>(index), m_code, &m_source, this, nullptr, SccCheck::None))
			{
				EXIT("host LDS-order barrier failed: pc=0x%08" PRIx32 "\n", inst.pc);
			}
		}
		if (LaneReductions().IsStep(static_cast<uint32_t>(index)))
		{
			m_source += String8::FromPrintf("; reduction step: %s\n", ShaderCode::DbgInstructionToStr(inst).c_str());
			AppendGuestWalkDefs(static_cast<uint32_t>(index), emitted_from);
			continue;
		}
		const auto* ballot_group = SplitBallotGroup(static_cast<uint32_t>(index));
		if (ballot_group != nullptr && ballot_group->front() != static_cast<uint32_t>(index))
		{
			// Its vote went out in the head's exchange.
			m_source += String8::FromPrintf("; %s\n%s\n", ShaderCode::DbgInstructionToStr(inst).c_str(),
			                                SplitBallotGroupMask(*ballot_group, static_cast<uint32_t>(index)).c_str());
			AppendGuestWalkDefs(static_cast<uint32_t>(index), emitted_from);
			continue;
		}

		String8 restore_assembled;
		String8 dst = MaterializeAssembledDescriptors(inst, &restore_assembled);
		if (m_bind != nullptr && m_bind->bindless_heap.used)
		{
			dst += SpirvBindlessMaterializeLoad(inst, static_cast<uint32_t>(index), this);
		}
		String8 dst_debug;

		bool ok = false;

		const auto* func = RecompFunc(inst.type, inst.format);
		const bool  fragment_emitted = UsesFragmentCompute() && EmitFragmentInstruction(inst, static_cast<uint32_t>(index), &dst);

		const auto wave_kind =
		    UsesGeometryCompute() ? ShaderClassifyGeometryWaveInstruction(inst) : ShaderComputeWaveInstructionKind::Unsupported;
		const bool low_destination = ShaderSdwaPartialDestinationSupported(inst);
		if (low_destination && wave_kind != ShaderComputeWaveInstructionKind::Unsupported)
		{
			EXIT("SDWA partial destination select outside the per-lane emitter: pc=0x%08" PRIx32 "\n", inst.pc);
		}
		if (fragment_emitted)
		{
			// The per-lane fragment emitter has no packed D16 form.
			ok = !inst.mimg_d16;
		} else if (UsesFragmentCompute() && inst.type == ShaderInstructionType::Exp)
		{
			// A pixel export the per-lane emitter refuses has no compute form.
			ok = false;
		} else if (wave_kind == ShaderComputeWaveInstructionKind::GeometryExport)
		{
			ok = EmitGeometryExport(inst, static_cast<uint32_t>(index), &dst);
		} else if (wave_kind == ShaderComputeWaveInstructionKind::GeometryAlloc)
		{
			ok = EmitGeometryAlloc(static_cast<uint32_t>(index), &dst);
		} else if (m_bind != nullptr && ShaderImageReadsZeroResource(*m_bind, inst))
		{
			ok = EmitZeroImageRead(inst, this, &dst);
		} else if (m_bind != nullptr && ShaderImageWriteTargetsZeroResource(*m_bind, inst))
		{
			// The write is discarded; an atomic with GLC returns zero, like a read of the unbound resource.
			ok = !ShaderIsImageAtomic(inst.type) || !inst.mimg_return_old_value || EmitZeroImageRead(inst, this, &dst);
		} else if (m_bind != nullptr && ShaderScalarLoadIsZero(*m_bind, inst))
		{
			ok = EmitZeroScalarLoad(inst, this, &dst);
		} else if (m_bind != nullptr && m_bind->bindless_heap.used &&
		           ShaderFindBindlessHeapLoad(*m_bind, inst.pc) != nullptr &&
		           ShaderFindBindlessHeapLoad(*m_bind, inst.pc)->skip_raw_load)
		{
			ok = EmitZeroScalarLoad(inst, this, &dst);
		} else if (m_bind != nullptr && m_bind->bindless_heap.used &&
		           ShaderFindBindlessHeapConsumer(*m_bind, inst.pc) != nullptr)
		{
			ok = SpirvBindlessEmitImageInstruction(m_code, static_cast<uint32_t>(index), this, &dst);
		} else if (func != nullptr)
		{
			EXIT_IF(func->type != inst.type);
			EXIT_IF(func->format != inst.format);
			if (inst.mimg_d16 && inst.type != ShaderInstructionType::ImageStore)
			{
				ok = EmitImageReadHalves(func, static_cast<uint32_t>(index), &dst);
			} else
			{
				ok = low_destination                    ? EmitSdwaPartialDestinationInstruction(func, inst, static_cast<uint32_t>(index), &dst)
				     : ShaderDppHasPartialWriteMask(inst) ? EmitDppMaskedDestinationInstruction(func, inst, static_cast<uint32_t>(index), &dst)
				                                          : func->func(index, m_code, &dst, this, func->param, func->scc_check);
			}
		}

		if (!ok)
		{
			const int sampled_2d    = m_bind == nullptr ? 0 : m_bind->textures2D.textures2d_sampled_num;
			const int sampled_array = m_bind == nullptr ? 0 : m_bind->textures2D.textures2d_array_sampled_num;
			const int sampled_3d    = m_bind == nullptr ? 0 : m_bind->textures2D.textures3d_sampled_num;
			const char* inst_text = "format-unknown";
			String8     inst_dump;
			if (inst.format != ShaderInstructionFormat::Unknown)
			{
				inst_dump = ShaderCode::DbgInstructionToStr(inst);
				inst_text = inst_dump.c_str();
			}
			EXIT("shader emitter missing: stage=%u instruction=%u format=0x%016" PRIx64 " pc=0x%08" PRIx32
			     " sampled=%d/%d/%d inst=%s sopp=0x%02x raw=0x%08" PRIx32 " crc=%08" PRIx32 "%s\n",
			     static_cast<unsigned>(m_code.GetType()), static_cast<unsigned>(inst.type), static_cast<uint64_t>(inst.format), inst.pc,
			     sampled_2d, sampled_array, sampled_3d, inst_text, static_cast<unsigned>(inst.sopp_opcode), inst.raw_word,
			     m_code.GetCrc32(), (ImageBindingSummary(inst) + ExportBindingSummary(inst)).c_str());
		}
		if (IsImageInstruction(inst) && (fragment_emitted || !SkipDestinationExecGuard(static_cast<uint32_t>(index))))
		{
			dst = GuardImageDestinationStores(dst, inst, static_cast<uint32_t>(index));
		}
		dst = GuardVectorLoadDestinations(dst, inst, static_cast<uint32_t>(index));
		dst += restore_assembled;
		if (UsesSplitComputeWave())
		{
			dst = SplitWaveDsOrder(static_cast<uint32_t>(index), dst);
		}
		if (UsesVertexClipProbe() && ShaderInstructionIsScalarBufferLoad(inst))
		{
			dst = WrapVertexScalarBufferProbe(inst, static_cast<uint32_t>(index), scalar_probe_site++, dst);
		}
		if (!fragment_emitted)
		{
			dst = ResolveMaskAccesses(inst, static_cast<uint32_t>(index), dst);
		}
		if (ballot_group != nullptr)
		{
			dst += SplitBallotGroupVotes(*ballot_group) + SplitBallotGroupMask(*ballot_group, static_cast<uint32_t>(index));
		}
		CheckSplitWavePartSkip(static_cast<uint32_t>(index), dst);
		if (UsesFragmentCompute() && inst.type == ShaderInstructionType::SEndpgm)
		{
			// A kill tail (exec=0, null export, s_endpgm) leaves the program end
			// without a terminator: the export already accounts for every lane.
			if (dst.IsEmpty())
			{
				dst = "OpReturn\n";
			}
			dst = FragmentEpilog(index) + dst;
		}

		// Unknown parser formats must reach the actionable missing-emitter
		// diagnostic above, not an assertion inside the debug formatter.
		const String8 src = ShaderCode::DbgInstructionToStr(inst);
		m_source += String8::FromPrintf("; %s\n", src.c_str());
		m_source += String8::FromPrintf("%s\n", dst.c_str());

		uint32_t tap_pc = 0;
		uint32_t tap_index = 0;
		int      tap_register = 0;
		if (m_ps_input_info != nullptr &&
		    FragmentTapSelection(m_code, m_ps_input_info->fragment_tap, &tap_pc, &tap_register, &tap_index) &&
		    static_cast<uint32_t>(index) == tap_index)
		{
			const bool query_lod_tap = FragmentTapQueryLodSelection(m_code, m_ps_input_info->fragment_tap,
			                                                             static_cast<uint32_t>(index));
			if (!query_lod_tap)
			{
				const bool signed_tap = m_ps_input_info->fragment_tap.signed_visualization;
				for (uint32_t component = 0; component < 4u; component++)
				{
					const int register_id = tap_register + static_cast<int>(component);
					const bool instruction_writes_register =
					    inst.dst.type == ShaderOperandType::Vgpr && register_id >= inst.dst.register_id &&
					    register_id < inst.dst.register_id + inst.dst.size;
					if (!instruction_writes_register)
					{
						m_source += String8::FromPrintf("               OpStore %%fs_tap_%u %%float_0_000000\n", component);
						continue;
					}
					m_source += String8::FromPrintf("%%fs_tap_value_%u = OpLoad %%float %%v%d\n", component,
					                                register_id);
					if (signed_tap)
					{
						m_source += String8::FromPrintf(
						    "%%fs_tap_signed_%u = OpExtInst %%float %%GLSL_std_450 Fma %%fs_tap_value_%u %%float_0_500000 "
						    "%%float_0_500000\n",
						    component, component);
						m_source += String8::FromPrintf("               OpStore %%fs_tap_%u %%fs_tap_signed_%u\n", component,
						                                component);
					} else
					{
						m_source += String8::FromPrintf("               OpStore %%fs_tap_%u %%fs_tap_value_%u\n", component,
						                                component);
					}
				}
			}
		}

		if (need_debug && Recompile_Inject_Debug(index, m_code, &dst_debug, this, nullptr, SccCheck::None))
		{
			m_source += dst_debug.ReplaceStr("%packed_exec_", "%exec_") + "\n";
		}
		AppendGuestWalkDefs(static_cast<uint32_t>(index), emitted_from);
	}
}

void Spirv::WriteMainEpilog()
{
	static const char* text = R"(
                   ; Epilog
                   OpFunctionEnd
)";

	m_source += text;
}

void Spirv::WriteFunctions()
{
	// Guest-addressed raw loads need no legacy SSBO helper. Even an uncalled
	// helper must not reference %buf when that interface was not declared.
	const bool has_storage_buffers = m_bind != nullptr && m_bind->storage_buffers.buffers_num > 0;
	if (UsesGuestDeviceAddress())
	{
		m_source += GuestDeviceAddressFunction();
	}
	if (!m_guest_walk_groups.empty())
	{
		m_source += GuestDeviceRangeFunction();
	}
	if (UsesGuestDeviceStore())
	{
		m_source += GuestDeviceStoreFunction() + SpirvGen5GuestStoreWords(*this);
	}
	m_source += SplitWaveFunctions();

	if (spirv_uses_buffer_descriptor_addressing(m_code))
	{
		m_source += BUFFER_RAW_ADDRESS;
	}

	if (has_storage_buffers && m_code.HasAnyOf({ShaderInstructionType::BufferLoadUbyte, ShaderInstructionType::BufferLoadSbyte}))
	{
		m_source += BUFFER_LOAD_UBYTE;
	}
	if (has_storage_buffers && m_code.HasAnyOf({ShaderInstructionType::BufferLoadUshort, ShaderInstructionType::BufferLoadSshort}))
	{
		m_source += BUFFER_LOAD_USHORT;
	}

	if (m_code.HasAnyOf({ShaderInstructionType::VSadU32, ShaderInstructionType::VSadU8, ShaderInstructionType::VSadHiU8,
	                     ShaderInstructionType::VSadU16, ShaderInstructionType::VMsadU8}))
	{
		m_source += FUNC_ABS_DIFF;
	}

	if (m_code.HasAnyOf({ShaderInstructionType::SAddcU32, ShaderInstructionType::VAddCoCiU32}))
	{
		m_source += FUNC_ADDC;
	}

	if (m_code.HasAnyOf({ShaderInstructionType::SLshl1AddU32, ShaderInstructionType::SLshl2AddU32, ShaderInstructionType::SLshl3AddU32,
	                     ShaderInstructionType::SLshl4AddU32}))
	{
		m_source += FUNC_LSHL_ADD;
	}

	if (m_code.HasAnyOf({ShaderInstructionType::ImageStoreMip}))
	{
		m_source += FUNC_MIPMAP;
	}

	if (m_code.HasAnyOf({ShaderInstructionType::VCmpOF32, ShaderInstructionType::VCmpUF32}))
	{
		m_source += FUNC_ORDERED;
	}

	if (m_code.HasAnyOf({ShaderInstructionType::VMulHiI32, ShaderInstructionType::VMulLoI32, ShaderInstructionType::VMulLoU32, ShaderInstructionType::VMulHiU32,
	                     ShaderInstructionType::VMadU32U24, ShaderInstructionType::VMadI32I24, ShaderInstructionType::VMulU32U24, ShaderInstructionType::VMulI32I24,
	                     ShaderInstructionType::SMulHiU32}))
	{
		m_source += FUNC_MUL_EXTENDED;
	}

	if (m_code.HasAnyOf({ShaderInstructionType::SLshrB64, ShaderInstructionType::SBfeU64}))
	{
		m_source += FUNC_SHIFT_RIGHT;
	}

	if (m_code.HasAnyOf({ShaderInstructionType::SLshlB64, ShaderInstructionType::SBfeU64, ShaderInstructionType::SBfmB64}))
	{
		m_source += FUNC_SHIFT_LEFT;
	}

	if (m_code.HasAnyOf({ShaderInstructionType::SSwappcB64, ShaderInstructionType::FetchX, ShaderInstructionType::FetchXy,
	                     ShaderInstructionType::FetchXyz, ShaderInstructionType::FetchXyzw}))
	{
		m_source += FUNC_FETCH_1;
		m_source += FUNC_FETCH_2;
		m_source += FUNC_FETCH_3;
		m_source += FUNC_FETCH_4;
	}

	const bool needs_buffer_load_helpers = m_code.HasAnyOf({
	    ShaderInstructionType::BufferLoadDword, ShaderInstructionType::BufferLoadDwordx2, ShaderInstructionType::BufferLoadDwordx3,
	    ShaderInstructionType::BufferLoadDwordx4, ShaderInstructionType::BufferLoadFormatX, ShaderInstructionType::BufferLoadFormatXy,
	    ShaderInstructionType::BufferLoadFormatXyz, ShaderInstructionType::BufferLoadFormatXyzw, ShaderInstructionType::BufferLoadFormatD16X, ShaderInstructionType::BufferLoadFormatD16HiX, ShaderInstructionType::BufferLoadFormatD16Xy, ShaderInstructionType::BufferLoadFormatD16Xyz, ShaderInstructionType::BufferLoadFormatD16Xyzw,
	    ShaderInstructionType::TBufferLoadFormatX, ShaderInstructionType::TBufferLoadFormatXy, ShaderInstructionType::TBufferLoadFormatXyz,
	    ShaderInstructionType::TBufferLoadFormatXyzw});
	// Gen5 BUFFER_LOAD_FORMAT and BUFFER_STORE_FORMAT go through the shared
	// format functions; the format helpers serve typed TBUFFER loads and the
	// legacy encoding.
	const bool gen5_formats               = SpirvUsesGen5BufferFormats(m_code);
	const bool needs_tbuffer_load_helpers = m_code.HasAnyOf({ShaderInstructionType::TBufferLoadFormatX,
	                                                         ShaderInstructionType::TBufferLoadFormatXy,
	                                                         ShaderInstructionType::TBufferLoadFormatXyz,
	                                                         ShaderInstructionType::TBufferLoadFormatXyzw}) ||
	                                        (!gen5_formats &&
	                                         m_code.HasAnyOf({ShaderInstructionType::BufferLoadFormatX, ShaderInstructionType::BufferLoadFormatXy,
	                                                          ShaderInstructionType::BufferLoadFormatXyz,
	                                                          ShaderInstructionType::BufferLoadFormatXyzw}));
	const bool needs_buffer_store_helpers = m_code.HasAnyOf({
	    ShaderInstructionType::BufferStoreDword, ShaderInstructionType::BufferStoreDwordx2, ShaderInstructionType::BufferStoreDwordx3,
	    ShaderInstructionType::BufferStoreDwordx4, ShaderInstructionType::BufferStoreFormatX, ShaderInstructionType::BufferStoreFormatXy,
	    ShaderInstructionType::BufferStoreFormatXyzw, ShaderInstructionType::BufferStoreFormatD16X, ShaderInstructionType::BufferStoreFormatD16HiX, ShaderInstructionType::BufferStoreFormatD16Xy, ShaderInstructionType::BufferStoreFormatD16Xyz, ShaderInstructionType::BufferStoreFormatD16Xyzw});
	const bool needs_tbuffer_store_helpers = !gen5_formats && m_code.HasAnyOf({ShaderInstructionType::BufferStoreFormatX,
	                                                                           ShaderInstructionType::BufferStoreFormatXy,
	                                                                           ShaderInstructionType::BufferStoreFormatXyzw});

	// The scalar format predicate is a dependency of the typed buffer helper
	// families only. Raw dword operations use the buffer helpers directly and
	// must not emit function bodies that reference an omitted typed predicate.
	if (has_storage_buffers && (needs_tbuffer_load_helpers || needs_tbuffer_store_helpers))
	{
		m_source += TBUFFER_FORMAT_SCALAR32;
	}

	if (gen5_formats && (has_storage_buffers || UsesGuestDeviceAddress()))
	{
		m_source += SpirvGen5BufferFormatFunctions(*this, m_code, has_storage_buffers);
	}

	if (has_storage_buffers && needs_buffer_load_helpers)
	{
		m_source += BUFFER_LOAD_FLOAT1;
		m_source += BUFFER_LOAD_FLOAT4;
	}
	if (has_storage_buffers && needs_tbuffer_load_helpers)
	{
		m_source += TBUFFER_LOAD_FORMAT_X;
		m_source += TBUFFER_LOAD_FORMAT_XY;
		m_source += TBUFFER_LOAD_FORMAT_XYZ;
		m_source += TBUFFER_LOAD_FORMAT_XYZW;
	}

	if (has_storage_buffers && needs_buffer_store_helpers)
	{
		m_source += BUFFER_STORE_FLOAT1;
		m_source += BUFFER_STORE_FLOAT2;
		m_source += BUFFER_STORE_FLOAT4;
	}
	if (has_storage_buffers && needs_tbuffer_store_helpers)
	{
		m_source += TBUFFER_STORE_FORMAT_X;
		m_source += TBUFFER_STORE_FORMAT_XY;
		m_source += TBUFFER_STORE_FORMAT_XYZW;
	}

	if (has_storage_buffers &&
	    m_code.HasAnyOf({ShaderInstructionType::SBufferLoadDword, ShaderInstructionType::SBufferLoadDwordx2,
	                     ShaderInstructionType::SBufferLoadDwordx4, ShaderInstructionType::SBufferLoadDwordx8,
	                     ShaderInstructionType::SBufferLoadDwordx16}))
	{
		m_source += SBUFFER_LOAD_DWORD;
		m_source += SBUFFER_LOAD_DWORD_2;
		m_source += SBUFFER_LOAD_DWORD_4;
		m_source += SBUFFER_LOAD_DWORD_8;
		m_source += SBUFFER_LOAD_DWORD_16;
	}
}

void Spirv::FindConstants()
{
	m_constants.Clear();
	if (UsesFragmentCompute())
	{
		FindFragmentConstants();
	}
	for (const auto& inst: m_code.GetInstructions())
	{
		if (inst.mimg_d16)
		{
			AddConstantUint(0u);
			AddConstantUint(16u);
		}
		if (!ShaderSdwaPartialDestinationSupported(inst)) { continue; }
		const auto select = SdwaDestinationSelect(inst);
		for (const uint32_t value: {0u, select.width, select.offset, select.field, ~select.field})
		{
			AddConstantUint(value);
		}
	}
	if (m_code.HasAnyOf({ShaderInstructionType::VCvtPkU16U32}) || spirv_uses_i16(m_code)) { AddConstantUint(0xffffu); }
	if (m_code.HasAnyOf({ShaderInstructionType::BufferLoadUshort, ShaderInstructionType::BufferLoadSshort}))
	{
		for (const uint32_t value: {0u, 2u, 3u, 4u, 8u, 16u, 24u, 0xffffu}) { AddConstantUint(value); }
		AddConstantInt(1);
		AddConstantInt(4);
	}
	// Byte loads through guest device addressing (emit_guest_buffer_load_ubyte).
	if (UsesGuestDeviceAddress() && m_code.HasAnyOf({ShaderInstructionType::BufferLoadUbyte, ShaderInstructionType::BufferLoadSbyte}))
	{
		for (const uint32_t value: {0u, 1u, 3u, 8u, 0xffu}) { AddConstantUint(value); }
	}
	if (spirv_uses_buffer_atomics64(m_code)) { AddConstantUint(3u); }
	if (ShaderHasImageAtomic64(m_code)) { AddConstantUint(32u); }
	if (m_code.HasAnyOf({ShaderInstructionType::BufferLoadSbyte}))
	{
		for (const uint32_t value: {0u, 8u}) { AddConstantUint(value); }
	}
	if (m_code.HasAnyOf({ShaderInstructionType::VSadU8, ShaderInstructionType::VSadHiU8, ShaderInstructionType::VSadU16,
	                     ShaderInstructionType::VMsadU8}))
	{
		for (const uint32_t value: {0u, 8u, 16u, 24u}) { AddConstantUint(value); }
	}
	if (m_code.HasAnyOf({ShaderInstructionType::VAlignbitB32, ShaderInstructionType::VAlignbyteB32, ShaderInstructionType::VPermB32, ShaderInstructionType::VMadI32I24,
	                     ShaderInstructionType::VMadU32U16, ShaderInstructionType::VMadI32I16, ShaderInstructionType::VLerpU8}))
	{
		for (uint32_t value: {0u, 1u, 2u, 3u, 4u, 8u, 12u, 15u, 16u, 24u, 31u, 32u, 255u, 0xffffu})
		{
			AddConstantUint(value);
		}
	}
	if (m_code.HasAnyOf({ShaderInstructionType::VAddI16, ShaderInstructionType::VAddU16, ShaderInstructionType::VSubI16,
	                     ShaderInstructionType::VSubU16, ShaderInstructionType::VMulI16, ShaderInstructionType::VMulU16,
	                     ShaderInstructionType::VMadU16, ShaderInstructionType::VMadI16,
	                     ShaderInstructionType::VMinI16, ShaderInstructionType::VMinU16, ShaderInstructionType::VMaxI16,
	                     ShaderInstructionType::VMaxU16, ShaderInstructionType::VLshrrevB16, ShaderInstructionType::VAshrrevI16,
	                     ShaderInstructionType::VLshlrevB16,
	                     ShaderInstructionType::VPkMulLoU16,
	                     ShaderInstructionType::VPkAddI16,
	                     ShaderInstructionType::VPkSubI16,
	                     ShaderInstructionType::VPkLshlrevB16,
	                     ShaderInstructionType::VPkLshrrevB16,
	                     ShaderInstructionType::VPkAshrrevI16,
	                     ShaderInstructionType::VPkMaxI16,
	                     ShaderInstructionType::VPkMinI16,
	                     ShaderInstructionType::VPkAddU16,
	                     ShaderInstructionType::VPkSubU16,
	                     ShaderInstructionType::VPkMaxU16,
	                     ShaderInstructionType::VPkMinU16}))
	{
		AddConstantUint(15u);
		AddConstantUint(16u);
		AddConstantUint(0xffffu);
	}
	// GLOBAL D16_HI byte loads: the byte shift and the merge offset.
	if (m_code.HasAnyOf({ShaderInstructionType::GlobalLoadUbyteD16Hi, ShaderInstructionType::GlobalLoadSbyteD16Hi}))
	{
		AddConstantUint(8u);
		AddConstantUint(16u);
	}
	if (m_code.HasAnyOf({ShaderInstructionType::BufferStoreFormatD16X, ShaderInstructionType::BufferStoreFormatD16HiX, ShaderInstructionType::BufferStoreFormatD16Xy, ShaderInstructionType::BufferStoreFormatD16Xyz, ShaderInstructionType::BufferStoreFormatD16Xyzw, ShaderInstructionType::BufferLoadFormatD16X, ShaderInstructionType::BufferLoadFormatD16HiX, ShaderInstructionType::BufferLoadFormatD16Xy, ShaderInstructionType::BufferLoadFormatD16Xyz, ShaderInstructionType::BufferLoadFormatD16Xyzw}))
	{
		for (uint32_t value: {0u, 16u, static_cast<uint32_t>(ShaderBufferNumber::Uint), static_cast<uint32_t>(ShaderBufferNumber::Sint)})
		{
			AddConstantUint(value);
		}
	}
	if (m_code.HasAnyOf({ShaderInstructionType::VLshlrevB64, ShaderInstructionType::VLshrrevB64, ShaderInstructionType::VAshrrevI64}))
	{
		for (uint32_t value: {0u, 31u, 32u})
		{
			AddConstantUint(value);
		}
	}
	if (m_code.HasAnyOf({ShaderInstructionType::VFfbhU32, ShaderInstructionType::VFfbhI32, ShaderInstructionType::SFlbitI32B32,
	                     ShaderInstructionType::SFlbitI32B64})) { AddConstantUint(31u); }
	if (m_code.HasAnyOf({ShaderInstructionType::VCvtPkI16I32}))
	{
		AddConstantUint(0x7fffu);
		AddConstantUint(0xffff8000u);
	}
	if (m_code.HasAnyOf({ShaderInstructionType::VCvtPkU8F32}))
	{
		AddConstantUint(3u);
		AddConstantUint(0xffu);
		AddConstantFloat(255.0f);
	}
	if (m_bind != nullptr)
	{
		constexpr int rows = ShaderStorageResources::BUFFERS_MAX + ShaderTextureResources::RES_MAX * 2 + ShaderSamplerResources::RES_MAX;
		for (int row = 0; row < rows; ++row)
		{
			uint32_t value = 0;
			if (ShaderKnownMetadataResourceIndex(*m_bind, Config::IsNextGen(), row, 0, &value))
			{
				AddConstantUint(value);
			}
		}
	}

	if (m_vs_input_info != nullptr && m_vs_input_info->gs_prolog) { for (uint32_t value: {8u, 12u, 22u}) { AddConstantUint(value); } }
	if (UsesGeometryCompute() && m_bind != nullptr)
	{
		const auto& geometry = *m_geometry_compute_info;
		for (uint32_t value: {0u, 1u, 2u, 3u, 8u, 16u, 24u, 32u, geometry.waves << 28u, geometry.primitives_per_group, geometry.GroupDwords(),
		                      geometry.RecordDwords(), geometry.Corners(), ShaderGeometryComputeInfo::kLanes,
		                      ShaderGeometryComputeInfo::kVertexOffsetScale,
		                      ShaderGeometryComputeInfo::kVertexOffsetScale * geometry.Corners(),
		                      ShaderGeometryComputeInfo::kPrimitiveWordsOffset, geometry.RecordsOffset()})
		{
			AddConstantUint(value);
		}
		for (uint32_t slot = 0; slot < geometry.RecordDwords(); slot++)
		{
			AddConstantUint(slot);
		}
		for (int field = 0; field < 4; field++)
		{
			AddConstantInt(field);
		}
		AddConstantInt(static_cast<int>(m_bind->geometry_offset_dw / 4u));
		AddConstantInt(static_cast<int>(m_bind->geometry_offset_dw / 4u + 1u));
	}
	if (m_bind != nullptr && m_bind->storage_address_used)
	{
		// Loads by device address: address mask and shift, dword alignment, scalar stride extent, partial-OOB loop and
		// access sizes.
		for (uint32_t value: {0u, 1u, 2u, 0xffffu, 0xfffffffcu, 32u, 16u, 0x3fffu, 0xffffffffu})
		{
			AddConstantUint(value);
		}
		for (uint32_t bytes = 4u; bytes <= 64u; bytes += 4u)
		{
			AddConstantUint(bytes);
		}
	}
	if (UsesGuestDeviceAddress())
	{
		// Guest-pointer S_LOAD and GLOBAL lowering name their offsets, the
		// sign extension of a negative immediate, the 48-bit address mask and
		// the dword alignment mask.
		AddConstantUint(0u);
		AddConstantUint(0xffffu);
		AddConstantUint(0xfffffffcu);
		AddConstantUint(0xffffffffu);
		// Loads through an unbound V#: element sizes.
		for (uint32_t value: {4u, 8u, 12u, 16u})
		{
			AddConstantUint(value);
		}
		for (const auto& inst: m_code.GetInstructions())
		{
			const auto name = Core::EnumName8(inst.type);
			if (name.StartsWith("SLoad"))
			{
				const auto& offset = inst.src[1];
				if (inst.src_num > 1 &&
				    (offset.type == ShaderOperandType::LiteralConstant || offset.type == ShaderOperandType::IntegerInlineConstant))
				{
					AddConstantUint(offset.constant.u);
				}
				AddConstantUint(static_cast<uint32_t>(inst.smem_imm_offset));
			} else if (name.StartsWith("GlobalLoad"))
			{
				AddConstantUint(static_cast<uint32_t>(static_cast<int32_t>(inst.flat_offset)));
			}
		}
	}
	// Guest stores write through the format helpers' word store.
	if (SpirvUsesGen5BufferFormats(m_code) || UsesGuestDeviceStore())
	{
		SpirvAddGen5BufferFormatConstants(this);
	}
	if (ShaderNativeHalfConversion() && spirv_uses_half_arithmetic(m_code))
	{
		AddConstantUint(0x00007e00u);
		AddConstantInt(-1);
	}
	AddConstantFloat(0.0f);
	AddConstantFloat(0.5f);
	AddConstantFloat(1.0f);
	AddConstantFloat(2.0f);
	AddConstantFloat(3.0f);
	AddConstantFloat(4.0f);
	AddConstantFloat(5.0f);
	AddConstantFloat(0.0625f);
	AddConstantFloat(0.125f);
	AddConstantUint(0x1fffffffu);
	AddConstantUint(0x20000000u);
	AddConstantUint(0x40000000u);
	AddConstantUint(0x7fffffffu);
	AddConstantUint(0x80000000u);
	// Float min/max NaN selection, single-precision output modifiers and float-to-integer
	// conversion boundaries work on bit patterns. The predecessor f32 values keep SPIR-V
	// conversion inputs in range where the next f32 would already exceed the integer limit.
	// Float min/max ordering keys take the sign with a shift by 31.
	for (uint32_t value: {31u, 0x003fffffu, 0x00400000u, 0x00800000u, 0x01000000u, 0x4effffffu, 0x4f000000u, 0x4f7fffffu, 0x7e800000u,
	                      0x7f000000u, 0x7f7fffffu, 0x7f800000u, 0x7fc00000u, 0xcf000000u, 0xffffffffu})
	{
		AddConstantUint(value);
	}
	if (spirv_uses_mbcnt(m_code))
	{
		// Numeric MBCNT constructs a prefix even in metadata-free fixtures.
		AddConstantUint(0xffffffffu);
	}
	if (m_code.HasAnyOf({ShaderInstructionType::SQuadmaskB32, ShaderInstructionType::SQuadmaskB64}))
	{
		for (uint32_t value: {0u, 1u, 2u, 3u, 6u, 8u, 12u, 0xffu, 0x11111111u, 0x03030303u, 0x000f000fu}) { AddConstantUint(value); }
	}
	if (m_code.HasAnyOf({ShaderInstructionType::SBitreplicateB64B32}))
	{
		for (uint32_t value: {0u, 1u, 2u, 4u, 8u, 16u, 0xffffu, 0x00ff00ffu, 0x0f0f0f0fu, 0x33333333u, 0x55555555u}) { AddConstantUint(value); }
	}
	if (m_code.HasAnyOf({ShaderInstructionType::SWqmB32, ShaderInstructionType::SWqmB64}))
	{
		for (uint32_t value: {1u, 2u, 0x55555555u, 0xaaaaaaaau, 0x33333333u, 0xccccccccu}) { AddConstantUint(value); }
	}
	// A runtime-M0 relative move lowers to select chains whose comparisons
	// name every register-file offset the chain covers.
	bool has_dynamic_movrel = false;
	for (const auto& inst: m_code.GetInstructions())
	{
		if (inst.type == ShaderInstructionType::VMovrelsB32 || inst.type == ShaderInstructionType::VMovreldB32 ||
		    inst.type == ShaderInstructionType::VMovrelsdB32)
		{
			has_dynamic_movrel = true;
			break;
		}
	}
	if (has_dynamic_movrel)
	{
		for (uint32_t offset = 0; offset <= 255u; ++offset)
		{
			AddConstantUint(offset);
		}
	}
	if (m_bind != nullptr && m_bind->gds_pointers.memory_used)
	{
		// GDS stores split M0 into base[31:16] and size[15:0] and bound the
		// address by that size and by the host GDS window.
		AddConstantUint(16u);
		AddConstantUint(0xffffu);
		AddConstantUint(static_cast<uint32_t>(kGraphicsGdsDwords));
	}
	if (UsesLaneScratch())
	{
		AddLaneScratchConstants();
	}
	if (UsesDsAddtid())
	{
		// M0[15:0] mask, word shift, per-bank lane delta, spill bound, LDS bound.
		AddConstantUint(0xffffu);
		AddConstantUint(32u);
		AddConstantUint(63u);
		AddConstantUint(kDsAddtidSpillDwords);
		if (m_cs_input_info != nullptr && m_cs_input_info->lds_dwords > 0)
		{
			AddConstantUint(m_cs_input_info->lds_dwords);
		}
	}
	if (UsesFragmentWaveTier())
	{
		// The row-DPP, permlane and readlane lowering resolves its masks, bounds
		// and per-instruction shift step through named constants.
		AddConstantUint(15u);
		AddConstantUint(16u);
		AddConstantUint(0xfffffff0u);
		for (const auto& inst: m_code.GetInstructions())
		{
			for (int source = 0; source < inst.src_num; ++source)
			{
				if (inst.src[source].dpp)
				{
					AddConstantUint(inst.src[source].dpp_ctrl & 15u);
				}
			}
		}
	}
	for (const auto& reduction: LaneReductions().reductions)
	{
		AddConstantUint(ShaderLaneReductionIdentity(reduction.op)); // the subgroup reduction's value for a lane a read does not select
		// Each read selects the seeds of its guest lanes by a two-word lane set.
		for (const auto& read: reduction.reads)
		{
			AddConstantUint(static_cast<uint32_t>(read.lanes));
			AddConstantUint(static_cast<uint32_t>(read.lanes >> 32u));
		}
	}
	if (!UsesFragmentWaveTier() && spirv_uses_dpp_row(m_code))
	{
		// The same row-DPP lowering outside the tier still resolves the row
		// base mask; 15/16 and the shift step are covered by the fixed range
		// and the per-source dpp registration below.
		AddConstantUint(0xfffffff0u);
	}
	if (UsesGraphicsProbeStorage() || spirv_uses_buffer_atomics(m_code) || spirv_uses_buffer_atomics64(m_code))
	{
		AddConstantUint(SPIRV_DEVICE_MEMORY_ACQ_REL);
	}
	// The compute barrier emitter picks this value with the same predicate, so both must agree.
	if ((m_code.HasAnyOf({ShaderInstructionType::SBarrier}) || HasLdsOrderBarriers()) && ShaderCodeWritesStorage(m_code))
	{
		AddConstantUint(SPIRV_WORKGROUP_STORE_BARRIER_MEMORY);
	}
	if (HasLdsOrderBarriers())
	{
		AddConstantUint(SPIRV_WORKGROUP_MEMORY_ACQ_REL);
	}
	if (UsesVertexLayerExport())
	{
		AddConstantUint(0x7ffu);
	}
	const int fixed_integer_limit = UsesGraphicsProbeStorage()
	                                    ? static_cast<int>(kVertexScalarBufferProbeSites * kVertexScalarBufferProbeWords) - 1
	                                    : 32;
	for (int i = 0; i <= fixed_integer_limit; i++)
	{
		AddConstantInt(i);
		AddConstantUint(i);
	}
	if (m_bind != nullptr)
	{
		const uint32_t binding_dwords = m_bind->push_constant_size / 4u;
		const uint32_t binding_vec4s  = (binding_dwords + 3u) / 4u;
		for (uint32_t i = 33u; i <= binding_vec4s; ++i)
		{
			AddConstantInt(static_cast<int>(i));
			AddConstantUint(i);
		}
		for (int i = 33; i < m_bind->textures2D.textures2d_storage_num; ++i)
		{
			AddConstantUint(static_cast<uint32_t>(i));
		}
		bool has_explicit_lod_gather = false;
		for (const auto& inst: m_code.GetInstructions())
		{
			if (inst.type == ShaderInstructionType::ImageGather4 && inst.mimg_explicit_lod)
			{
				has_explicit_lod_gather = true;
				break;
			}
		}
		if (has_explicit_lod_gather)
		{
			for (int i = 0; i < m_bind->samplers.samplers_num; ++i)
			{
				const auto& s         = m_bind->samplers.samplers[i];
				const auto  lod_range = State::ResolveSamplerLodRange(s.MinLod(), s.MaxLod(), s.LodBias(), s.MipFilter());
				AddConstantFloat(lod_range.min_lod);
				AddConstantFloat(lod_range.max_lod);
			}
		}
		if (m_bind->bindless_heap.used)
		{
			for (const int value: {0, 1, 2, 3, 6, 8})
			{
				AddConstantInt(value);
			}
			for (const uint32_t value: {0u, 1u, 2u, 3u, 4u, 5u, 15u, 16u, 31u, 36u, 16383u, 0x7fffffffu, 0x80000000u, 0xffffffffu,
			                            SPIRV_DEVICE_MEMORY_ACQ_REL})
			{
				AddConstantUint(value);
			}
			AddConstantFloat(0.0f);
			AddConstantFloat(1.0f);
			for (const auto& inst: m_code.GetInstructions())
			{
				const auto* load = ShaderFindBindlessHeapLoad(*m_bind, inst.pc);
				if (load == nullptr || inst.src_num < 2)
				{
					continue;
				}
				if (operand_is_constant(inst.src[1]))
				{
					AddConstantUint(inst.src[1].constant.u + static_cast<uint32_t>(inst.smem_imm_offset));
				} else if (inst.smem_imm_offset != 0)
				{
					AddConstantUint(static_cast<uint32_t>(inst.smem_imm_offset));
				}
			}
		}
	}
	if (UsesGuestDeviceAddress() && m_bind != nullptr && m_bind->program_base_used)
	{
		// Offsets and extents of the loads that read through the program window.
		for (uint32_t index = 0; index < m_code.GetInstructions().Size(); index++)
		{
			ProgramRelativeScalarDescriptor descriptor;
			if (!ShaderProgramRelativeScalarDescriptor(m_code, index, &descriptor))
			{
				continue;
			}
			const auto words = static_cast<uint32_t>(m_code.GetInstructions().At(index).dst.size);
			AddConstantUint(descriptor.offset);
			AddConstantUint(descriptor.offset + 4u * words);
			AddConstantUint(descriptor.records);
			for (uint32_t word = 0; word < words && 4u * word < descriptor.records; word++)
			{
				AddConstantUint(descriptor.records - 4u * word);
			}
		}
	}
	for (const auto& inst: m_code.GetInstructions())
	{
		if (UsesVertexClipProbe())
		{
			AddConstantUint(inst.pc);
		}
		if (inst.type == ShaderInstructionType::SGetpcB64 && inst.pc <= UINT32_MAX - 4u)
		{
			AddConstantUint(inst.pc + 4u);
		}
		if (inst.buffer_imm_offset != 0)
		{
			AddConstantUint(inst.buffer_imm_offset);
		}
		if (inst.type == ShaderInstructionType::TBufferLoadFormatXy)
		{
			AddConstantInt(64);
		}
		if (inst.type == ShaderInstructionType::TBufferLoadFormatXyz)
		{
			AddConstantInt(inst.mtbuf_format);
		}
		if (SpirvGen5TBufferLoadDecodes(inst))
		{
			// emit_tbuffer_format_load names the format, its element size and identity DST_SEL.
			AddConstantUint(inst.mtbuf_format);
			AddConstantUint(ShaderGen5BufferFormat(inst.mtbuf_format)->bytes);
			AddConstantUint(kSpirvIdentityDstSel);
		}
		switch (inst.type)
		{
			case ShaderInstructionType::DsAddRtnU32:
			case ShaderInstructionType::DsWrxchgRtnB32:
			{
				AddConstantUint(SPIRV_WORKGROUP_MEMORY_ACQ_REL);
				AddConstantUint(1u);
				const uint32_t lanes =
				    UsesSplitComputeWave()
				        ? SplitWavePartLanes()
				        : (m_cs_input_info != nullptr && m_cs_input_info->wave_layout.guest_wave_size != 0u
				               ? m_cs_input_info->wave_layout.guest_wave_size
				               : 64u);
				AddConstantUint(lanes);
				break;
			}
			case ShaderInstructionType::SBarrier:
			case ShaderInstructionType::DsAddU32:
			case ShaderInstructionType::DsSubU32:
			case ShaderInstructionType::DsMinI32:
			case ShaderInstructionType::DsMaxI32:
			case ShaderInstructionType::DsMinU32:
			case ShaderInstructionType::DsMaxU32:
			case ShaderInstructionType::DsMinF32:
			case ShaderInstructionType::DsMaxF32:
			case ShaderInstructionType::DsAndB32:
			case ShaderInstructionType::DsOrB32:
			case ShaderInstructionType::DsXorB32:
			case ShaderInstructionType::DsCmpstB32:
			case ShaderInstructionType::DsCmpstRtnB32:
				// Atomics also require AcquireRelease|WorkgroupMemory (0x108)
				// in native modules that contain no SBarrier.
				AddConstantUint(SPIRV_WORKGROUP_MEMORY_ACQ_REL);
				break;
			default: break;
		}
		for (int i = 0; i < inst.src_num; i++)
		{
			if (inst.src[i].dpp)
			{
				AddConstantUint(inst.src[i].dpp_ctrl);
				AddConstantUint(0xfffffffcu);
				AddConstantUint(inst.src[i].dpp_ctrl & 15u);
				AddConstantUint(inst.src[i].dpp_row_mask);
				AddConstantUint(inst.src[i].dpp_bank_mask);
				// EmitDppMaskedDestinationInstruction's row and bank arithmetic.
				for (uint32_t value: {0u, 1u, 2u, 3u, 4u})
				{
					AddConstantUint(value);
				}
			}
			if (inst.src[i].size == 2 && (inst.src[i].absolute || inst.src[i].negate))
			{
				AddConstantUint(0x7fffffffu);
				AddConstantUint(0x80000000u);
			}
			if (inst.src[i].type == ShaderOperandType::MemoryAperture)
			{
				AddConstantUint(ShaderApertureBaseDword(inst.src[i], 0));
				AddConstantUint(ShaderApertureBaseDword(inst.src[i], 1));
			}
			if (operand_is_constant(inst.src[i]))
			{
				AddConstant(inst.src[i]);
				if (inst.src[i].size == 2)
				{
					const uint64_t f64_bits = operand_f64_constant_bits(inst.src[i]);
					AddConstantUint(static_cast<uint32_t>(f64_bits));
					AddConstantUint(static_cast<uint32_t>(f64_bits >> 32u));
					AddConstantUint(0xffffffffu);
				}
				// MUBUF/MTBUF soffset is OpStore'd into %temp_int_* (signed).
				// LiteralConstant only registers as Uint via AddConstant; also
				// emit the Int twin so GetConstantInt succeeds at recompile.
				// Offsets such as 56/80/136 appear as folded 12-bit+imm values.
				if (inst.src[i].type == ShaderOperandType::LiteralConstant)
				{
					AddConstantInt(static_cast<int>(inst.src[i].constant.u));
				}
			}
		}
		// SMEM dual-offset path adds SGPR soffset + signed imm in SPIR-V.
		if (inst.smem_imm_offset != 0)
		{
			AddConstantUint(static_cast<uint32_t>(inst.smem_imm_offset));
		}
		if (inst.type == ShaderInstructionType::VLogF32)
		{
			// V_LOG_F32 of +-0 is -infinity; GLSL Log2 leaves it undefined.
			AddConstantUint(0xff800000u);
		}
		if (const int width = ShaderFloatClassWidth(inst.type); width != 0)
		{
			for (uint32_t value = 0; value < 10u; ++value) { AddConstantUint(value); }
			if (width == 16)
			{
				for (const uint32_t mask: {0x7c00u, 0x03ffu, 0x0200u, 0x8000u, 0x7fffu}) { AddConstantUint(mask); }
			} else
			{
				for (const uint32_t mask: {0x7f800000u, 0x007fffffu, 0x00400000u, 0x80000000u, 0x7fffffffu}) { AddConstantUint(mask); }
			}
			if (width == 64)
			{
				for (const uint32_t mask: {0x7ff00000u, 0x000fffffu, 0x00080000u}) { AddConstantUint(mask); }
			}
		}
		if (inst.type == ShaderInstructionType::ImageBvhIntersectRay)
		{
			AddConstantUint(0u);
			AddConstantUint(3u);
			AddConstantUint(255u);
			AddConstantUint(0x3ffu);
			AddConstantUint(0x3f800000u);
			AddConstantUint(0xfffffff8u);
			AddConstantUint(0xffffffffu);
			AddConstantUint(0x33800000u);
			AddConstantUint(0x7f800000u);
			AddConstantUint(0xff800000u);
			AddConstantFloat(1.0f);
		}
		if (UsesGuestDeviceAddress())
		{
			AddConstantUint(0xffffu);
			AddConstantUint(0xfffffffcu);
			AddConstantUint(static_cast<uint32_t>(inst.smem_imm_offset));
			AddConstantInt(static_cast<int>(m_bind->device_address_offset_dw / 4u));
			// Guest-addressed MUBUF loads: stride field, access sizes, offset.
			for (const uint32_t value: {1u, 16u, 0x3fffu, 4u, 8u, 12u, 16u, static_cast<uint32_t>(inst.buffer_imm_offset)})
			{
				AddConstantUint(value);
			}
		}
		if (UsesGuestDeviceStore())
		{
			// The report block, raw store sizes and the V# format field.
			AddConstantInt(static_cast<int>(m_bind->device_address_offset_dw / 4u) + 1);
			for (const uint32_t value: {0u, 1u, 2u, 12u, 127u})
			{
				AddConstantUint(value);
			}
		}
		if (m_cs_input_info != nullptr && m_bind != nullptr && m_bind->thread_limits_used)
		{
			for (int axis = 0; axis < 3; axis++)
			{
				AddConstantInt(axis);
				AddConstantUint(m_cs_input_info->threads_num[axis]);
			}
			AddConstantInt(static_cast<int>(m_bind->thread_limits_offset_dw / 4u));
		}
		// SDWA extract emitters resolve the field mask through GetConstantUint.
		if (inst.vop_sdwa)
		{
			AddConstantUint(0xffu);
			AddConstantUint(0xffffu);
		}
		// LDS-bit buffer loads address LDS like ds_*_addtid_b32 and store zero out of range.
		if (inst.type == ShaderInstructionType::BufferLoadDword && (inst.buffer_flags & 1u) != 0 && m_cs_input_info != nullptr &&
		    m_cs_input_info->lds_dwords > 0)
		{
			AddConstantUint(0xffffu);
			AddConstantUint(63u);
			AddConstantUint(inst.buffer_imm_offset);
			AddConstantUint(m_cs_input_info->lds_dwords);
			AddConstantFloat(0.0f);
		}
		// DS emitters resolve inst.ds_offset through GetConstantUint: the
		// read2 pair is dword-scaled while single-offset DS ops carry bytes.
		// Undeclared offsets would assemble into an orphan id that the driver
		// rejects at pipeline creation.
		// 64-bit compares sign-extend negative inline constants.
		if (inst.src[0].size == 2 || inst.src[1].size == 2)
		{
			AddConstantUint(0xffffffffu);
		}
		if (inst.type == ShaderInstructionType::SBitcmp0B64 || inst.type == ShaderInstructionType::SBitcmp1B64)
		{
			AddConstantUint(63u);
		}
		// V_DIV_SCALE/FMAS/FIXUP_F32 test float fields on their bits and scale by 2^+-64.
		if (inst.type == ShaderInstructionType::VDivScaleF32 || inst.type == ShaderInstructionType::VDivFmasF32 ||
		    inst.type == ShaderInstructionType::VDivFixupF32)
		{
			for (uint32_t value: {127u, 0x007fffffu, 0x00800000u, 0x00400000u, 0x7e800000u, 0x7f800000u, 0x7fc00000u, 0x7fffffffu,
			                      0x80000000u, 0xffc00000u})
			{
				AddConstantUint(value);
			}
			for (int value: {64, -64, 96, -126, -150})
			{
				AddConstantInt(value);
			}
		}
		// 8/16-bit DS reads/writes: field masks and the LDS atomic semantics (small values are always declared).
		if (inst.type == ShaderInstructionType::DsReadI8 || inst.type == ShaderInstructionType::DsReadU8 ||
		    inst.type == ShaderInstructionType::DsReadI16 || inst.type == ShaderInstructionType::DsReadU16 ||
		    inst.type == ShaderInstructionType::DsReadU16D16 || inst.type == ShaderInstructionType::DsReadU16D16Hi ||
		    inst.type == ShaderInstructionType::DsWriteB8 || inst.type == ShaderInstructionType::DsWriteB16 ||
		    inst.type == ShaderInstructionType::DsWriteB16D16Hi)
		{
			for (uint32_t value: {16u, 0xffu, 0xffffu, 0xffff0000u, 0x108u})
			{
				AddConstantUint(value);
			}
		}
		// Multi-dword DS reads/writes index consecutive words 0..3.
		if (inst.type == ShaderInstructionType::DsReadB32 || inst.type == ShaderInstructionType::DsWriteB32)
		{
			for (uint32_t word = 0; word < 4u; word++)
			{
				AddConstantUint(word);
			}
		}
		if (inst.type == ShaderInstructionType::DsRead2B32 || inst.type == ShaderInstructionType::DsRead2St64B32 ||
		    inst.type == ShaderInstructionType::DsWrite2B32 || inst.type == ShaderInstructionType::DsWrite2St64B32)
		{
			const uint32_t stride = (inst.type == ShaderInstructionType::DsRead2St64B32 || inst.type == ShaderInstructionType::DsWrite2St64B32) ? 64u : 1u;
			AddConstantUint((inst.ds_offset & 0xffu) * 4u * stride);
			AddConstantUint(((inst.ds_offset >> 8u) & 0xffu) * 4u * stride);
			AddConstantUint(1u);
		}
		else if (inst.type == ShaderInstructionType::DsWrite2B64 || inst.type == ShaderInstructionType::DsWrite2St64B64 ||
		         inst.type == ShaderInstructionType::DsRead2B64 || inst.type == ShaderInstructionType::DsRead2St64B64)
		{
			const uint32_t stride = (inst.type == ShaderInstructionType::DsWrite2St64B64 ||
			                         inst.type == ShaderInstructionType::DsRead2St64B64)
			                            ? 64u
			                            : 1u;
			for (uint32_t operand = 0; operand < 2u; operand++)
			{
				const uint32_t base = ((inst.ds_offset >> (operand * 8u)) & 0xffu) * 8u * stride;
				AddConstantUint(base);
				AddConstantUint(base + 4u);
			}
			AddConstantUint(1u);
		}
		else if (inst.type == ShaderInstructionType::DsSwizzleB32)
		{
			for (uint32_t value: ShaderDsSwizzleConstants(inst.ds_offset)) { AddConstantUint(value); }
		}
		else if (inst.ds_offset != 0)
		{
			AddConstantUint(inst.ds_offset);
		}
	}
	// Attribute-table dwords materialized by SLoad from fetch_attrib_reg.
	if (m_vs_input_info != nullptr)
	{
		for (int i = 0; i < m_vs_input_info->fetch_attrib_data_num; i++)
		{
			AddConstantUint(m_vs_input_info->fetch_attrib_data[i]);
		}
	}
	if (m_vs_input_info != nullptr)
	{
		for (int i = 0; i < m_vs_input_info->buffers_num; i++)
		{
			const auto& stream = m_vs_input_info->buffers[i];
			AddConstantUint(static_cast<uint32_t>(stream.addr));
			AddConstantUint(stream.stride);
			AddConstantUint(stream.num_records);
			if (stream.storage_slot >= 0)
			{
				AddConstantInt(stream.storage_slot);
				AddConstantUint(static_cast<uint32_t>(stream.storage_slot));
			}
		}
		if (m_bind != nullptr)
		{
			AddConstantUint(static_cast<uint32_t>(m_bind->storage_buffers.buffers_num));
		}
	}
	if (m_vs_input_info != nullptr || m_ps_input_info != nullptr || m_cs_input_info != nullptr)
	{
		AddConstantInt(12);
		AddConstantInt(16);
		AddConstantInt(31);
		AddConstantInt(29);
		AddConstantInt(36);
		AddConstantInt(39);
		AddConstantInt(71);
		AddConstantInt(75);
		AddConstantInt(76);
		AddConstantInt(77);
		AddConstantInt(92);
		AddConstantInt(95);
		AddConstantInt(119);
		AddConstantUint(24);
		AddConstantUint(1);
		AddConstantUint(3);
		AddConstantUint(31);
		// Buffer bounds: access sizes and the OOB_SELECT shift.
		for (uint32_t value: {2u, 4u, 8u, 12u, 16u, 28u})
		{
			AddConstantUint(value);
		}
		AddConstantUint(32);
		AddConstantUint(63);
		AddConstantUint(64);
		AddConstantUint(72);
		AddConstantUint(127);
		AddConstantUint(103);
		AddConstantUint(112);
		AddConstantUint(126);
		AddConstantUint(143);
		AddConstantUint(255);
		AddConstantUint(0x00008000);
		AddConstantUint(0x000000ff);
		AddConstantUint(0x007fffff);
		AddConstantUint(0x00800000);
		AddConstantUint(0x00000200);
		AddConstantUint(0x00007c00);
		AddConstantUint(0x00007bff);
		AddConstantUint(0x0000ffff);
		// Buffer addressing keeps V# word 1's fields without its address bits unless the V# is a bound slot.
		AddConstantUint(0xffff0000);
		if (m_bind != nullptr)
		{
			AddConstantUint(static_cast<uint32_t>(m_bind->storage_buffers.buffers_num));
		}
		AddConstantUint(0x3fff);
		AddConstantUint(0xffffff);
		AddConstantUint(0xffffffff);
		AddConstantUint(0x0000000f);
		AddConstantUint(0x000000f0);
		AddConstantUint(0x00000f00);
		AddConstantUint(0x0000f000);
		AddConstantUint(0x000f0000);
		AddConstantUint(0x00f00000);
		AddConstantUint(0x0f000000);
		AddConstantUint(0xf0000000);
	}
	if (m_ps_input_info != nullptr && m_ps_input_info->FrontFaceEnabled())
	{
		AddConstantUint(m_ps_input_info->front_face_all_bits ? 1u : 0x3f800000u);
		AddConstantUint(m_ps_input_info->front_face_all_bits ? 0u : 0xbf800000u);
	}
	if (m_ps_input_info != nullptr && m_ps_input_info->AncillaryEnabled())
	{
		AddConstantUint(0x7ffu);
		AddConstantUint(16u);
	}
	if (m_ps_input_info != nullptr)
	{
		for (uint32_t target = 0; target < 8u; ++target)
		{
			if (ShaderIsUint16MrtOutput(m_ps_input_info, target))
			{
				AddConstantUint(0u);
				AddConstantUint(1u);
				AddConstantUint(2u);
				AddConstantUint(3u);
				AddConstantUint(16u);
				break;
			}
		}
	}
	if (m_ps_input_info != nullptr && (m_ps_input_info->system_input_enable & 0x300u) != 0 &&
	    !m_ps_input_info->host_to_guest_scale.IsIdentity())
	{
		const auto& scale = m_ps_input_info->host_to_guest_scale;
		AddConstantFloat(static_cast<float>(scale.x_guest_numerator));
		AddConstantFloat(static_cast<float>(scale.x_host_denominator));
		AddConstantFloat(static_cast<float>(scale.y_guest_numerator));
		AddConstantFloat(static_cast<float>(scale.y_host_denominator));
	}
	if (m_cs_input_info != nullptr)
	{
		AddConstantUint(m_cs_input_info->threads_num[0]);
		AddConstantUint(m_cs_input_info->threads_num[1]);
		AddConstantUint(m_cs_input_info->threads_num[2]);
		if (UsesNativeComputeWave())
		{
			for (const auto dimension: m_cs_input_info->wave_layout.physical_local)
			{
				AddConstantUint(dimension);
			}
		}
		if (UsesNativeComputeWave())
		{
			const auto& local = m_cs_input_info->wave_layout.guest_local;
			AddConstantUint(32u);
			AddConstantUint(local[0] * local[1]);
			AddConstantUint(local[0] * local[1] * local[2]);
		}
	}
}

void Spirv::FindVariables()
{
	m_variables.Clear();

	AddVariable(ShaderOperandType::Vgpr, 0, 1);
	AddVariable(ShaderOperandType::ExecLo, 0, 2);
	AddVariable(ShaderOperandType::ExecZ, 0, 1);
	AddVariable(ShaderOperandType::Scc, 0, 1);
	if (m_code.HasAnyOf({ShaderInstructionType::SCbranchVccz, ShaderInstructionType::SCbranchVccnz, ShaderInstructionType::VDivFmasF32}))
	{
		// VCC branches and V_DIV_FMAS_F32 name the architectural pair implicitly.
		AddVariable(ShaderOperandType::VccLo, 0, 2);
	}

	if (UsesDsAddtid() || (m_bind != nullptr && m_bind->gds_pointers.memory_used))
	{
		// ds_*_addtid_b32 and GDS memory instructions address through M0
		// without listing it as an operand.
		AddVariable(ShaderOperandType::M0, 0, 1);
	}

	for (uint32_t index = 0; index < m_code.GetInstructions().Size(); ++index)
	{
		const auto& inst = m_code.GetInstructions().At(index);
		AddVariable(inst.dst);
		AddVariable(inst.dst2);
		if (inst.mimg_d16 && inst.type != ShaderInstructionType::ImageStore)
		{
			AddVariable(ShaderOperandType::Vgpr, inst.dst.register_id, D16ReadComponents(inst));
		}
		for (int i = 0; i < inst.src_num; i++)
		{
			AddVariable(inst.src[i]);
		}
		for (int address = 0; address < inst.mimg_address_num; ++address)
		{
			AddVariable(inst.mimg_address[address]);
		}
		if (inst.type == ShaderInstructionType::BufferLoadDword && (inst.buffer_flags & 1u) != 0)
		{
			// LDS-bit loads address LDS through M0 without listing it as an operand.
			AddVariable(ShaderOperandType::M0, 0, 1);
		}
		uint32_t m0 = 0;
		if ((inst.type == ShaderInstructionType::VMovrelsB32 || inst.type == ShaderInstructionType::VMovreldB32 ||
		     inst.type == ShaderInstructionType::VMovrelsdB32) &&
		    MovrelProvenLiteralM0(m_code, index, &m0))
		{
			// The relative registers named at emit time must exist even though
			// the parsed operands still carry their base indices.
			if (inst.type != ShaderInstructionType::VMovreldB32 && inst.src_num > 0 &&
			    inst.src[0].type == ShaderOperandType::Vgpr)
			{
				AddVariable(ShaderOperandType::Vgpr, inst.src[0].register_id + static_cast<int>(m0), 1);
			}
			if (inst.type != ShaderInstructionType::VMovrelsB32 && inst.dst.type == ShaderOperandType::Vgpr)
			{
				AddVariable(ShaderOperandType::Vgpr, inst.dst.register_id + static_cast<int>(m0), 1);
			}
		}
	}

	if (m_vs_input_info != nullptr)
	{
		if (m_vs_input_info->gs_prolog)
		{
			// The fused vertex prolog always initializes its packed system SGPRs s2
			// and s3, even if no guest instruction otherwise names those registers.
			AddVariable(ShaderOperandType::Sgpr, 2, 2);
			AddVariable(ShaderOperandType::Vgpr, 5, 1);
			AddVariable(ShaderOperandType::Vgpr, 8, 1);
		} else
		{
			AddVariable(ShaderOperandType::Vgpr, 3, 1);
		}
		for (int i = 0; i < m_vs_input_info->resources_num; i++)
		{
			AddVariable(ShaderOperandType::Vgpr, m_vs_input_info->resources_dst[i].register_start,
			            m_vs_input_info->resources_dst[i].registers_num);
		}
	}

	if (m_ps_input_info != nullptr)
	{
		if (m_ps_input_info->FrontFaceEnabled())
		{
			AddVariable(ShaderOperandType::Vgpr, ShaderPixelSystemInputRegister(*m_ps_input_info, 12u), 1);
		}
		if (m_ps_input_info->AncillaryEnabled())
		{
			AddVariable(ShaderOperandType::Vgpr, ShaderPixelSystemInputRegister(*m_ps_input_info, 13u), 1);
		}
		if (m_ps_input_info->custom_interpolation.Enabled())
		{
			for (uint32_t field = 0; field < 8u; ++field)
			{
				if ((m_ps_input_info->system_input_enable & (1u << field)) == 0) { continue; }
				AddVariable(ShaderOperandType::Vgpr, ShaderPixelSystemInputRegister(*m_ps_input_info, field), field < 7u ? 2 : 1);
			}
		}
		if (m_ps_input_info->ps_position)
		{
			if (!m_ps_input_info->host_to_guest_scale.IsValid()) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !m_ps_input_info->host_to_guest_scale.IsValid() condition ignored (continuing)\n"); }
			for (uint32_t field = 8u; field < 12u; ++field)
			{
				if ((m_ps_input_info->system_input_enable & m_ps_input_info->system_input_address & (1u << field)) == 0) { continue; }
				AddVariable(ShaderOperandType::Vgpr, ShaderPixelSystemInputRegister(*m_ps_input_info, field), 1);
			}
		}
	}

	if (UsesGeometryCompute())
	{
		// The geometry prolog writes the ES-GS system VGPRs v0..v4.
		AddVariable(ShaderOperandType::Vgpr, 0, 5);
	}
	if (m_cs_input_info != nullptr)
	{
		AddVariable(ShaderOperandType::Vgpr, 0, 3);
		AddVariable(ShaderOperandType::Sgpr, m_cs_input_info->workgroup_register, 3);
	}
	if (UsesFragmentCompute())
	{
		// The captured record initializes the first VGPRs before the first guest
		// instruction; the normalized selector lives in one user SGPR. The
		// compare mask is named by instructions without listing it as an operand.
		// A draw that carries no interpolated or system input has no such VGPRs.
		if (m_fragment_compute_info->initial_vgpr_count > 0u)
		{
			AddVariable(ShaderOperandType::Vgpr, 0, m_fragment_compute_info->initial_vgpr_count);
		}
		AddVariable(ShaderOperandType::Sgpr, m_fragment_compute_info->user_sgpr_count, 1);
		AddVariable(ShaderOperandType::VccLo, 0, 2);
	}

	if (m_bind != nullptr)
	{
		int shift_regs = (m_vs_input_info != nullptr && m_vs_input_info->gs_prolog ? 8 : 0);

		for (int i = 0; i < m_bind->storage_buffers.buffers_num; i++)
		{
			int storage_start = m_bind->storage_buffers.start_register[i] + shift_regs;
			AddVariable(ShaderOperandType::Sgpr, storage_start, 4);
		}
		for (int i = 0; i < m_bind->textures2D.textures_num; i++)
		{
			int storage_start = m_bind->textures2D.desc[i].start_register + shift_regs;
			AddVariable(ShaderOperandType::Sgpr, storage_start, 8);
		}
		for (int i = 0; i < m_bind->samplers.samplers_num; i++)
		{
			int storage_start = m_bind->samplers.start_register[i] + shift_regs;
			AddVariable(ShaderOperandType::Sgpr, storage_start, 8);
		}
		for (int i = 0; i < m_bind->direct_sgprs.sgprs_num; i++)
		{
			int direct_start = m_bind->direct_sgprs.start_register[i] +
			                   (m_bind->direct_sgprs.absolute_register[i] ? 0 : shift_regs);
			AddVariable(ShaderOperandType::Sgpr, direct_start, 1);
		}
	}
}

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
