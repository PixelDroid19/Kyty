#include "ShaderSpirvInternal.h"

#include "ShaderSpirvEmitters.h"
#include "ShaderSpirvTemplates.h"

#include "Emulator/Config.h"
#include "Emulator/Graphics/Objects/VulkanImageFormat.h"

#include <cstdlib>
#include <cstring>

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {

// The ISA entries of these integer operations name no input or output modifier, so an encoded one is refused, not ignored.
static bool HasNoVectorModifiers(const ShaderInstruction& inst)
{
	if (inst.dst.clamp || inst.dst.multiplier != 1.0f || inst.vop3_op_sel != 0u || inst.vop3_omod != 0u || inst.vop_sdwa)
	{
		return false;
	}
	for (int source = 0; source < inst.src_num; ++source)
	{
		if (inst.src[source].absolute || inst.src[source].negate || inst.src[source].dpp || inst.src[source].swizzle != 6u)
		{
			return false;
		}
	}
	return true;
}

static KYTY_RECOMPILER_FUNC(RecompileBitfieldExtract32)
{
	const auto& inst = code.GetInstructions().At(index);
	if (!HasNoVectorModifiers(inst))
	{
		return false;
	}
	return inst.type == ShaderInstructionType::SBfeU32 || inst.type == ShaderInstructionType::SBfeI32 ?
	           Recompile_S_XXX_U32_SVdstSVsrc0SVsrc1(index, code, dst_source, spirv, param, scc_check) :
	           Recompile_V_XXX_U32_VdstVsrc0Vsrc1Vsrc2(index, code, dst_source, spirv, param, scc_check);
}

static KYTY_RECOMPILER_FUNC(RecompileIntegerTernary32)
{
	if (!HasNoVectorModifiers(code.GetInstructions().At(index)))
	{
		return false;
	}
	return Recompile_V_XXX_U32_VdstVsrc0Vsrc1Vsrc2(index, code, dst_source, spirv, param, scc_check);
}

// Integer 16-bit MAD: OPSEL picks the source and destination halves; clamp and the float input/output modifiers are
// refused (ISA 6.2.5 saturation is not translated).
static KYTY_RECOMPILER_FUNC(RecompileIntegerMad16)
{
	const auto& inst = code.GetInstructions().At(index);
	if (inst.dst.clamp || inst.dst.multiplier != 1.0f || inst.vop3_omod != 0u || inst.vop_sdwa) { return false; }
	for (int source = 0; source < inst.src_num; ++source)
	{
		if (inst.src[source].absolute || inst.src[source].negate || inst.src[source].dpp || inst.src[source].swizzle != 6u) { return false; }
	}
	return Recompile_V16_XXX_VdstVsrc0Vsrc1(index, code, dst_source, spirv, param, scc_check);
}

// v_perm_b32: each result byte k is byte_permute({src0, src1}, src2 byte k). Selectors 0-7 pick a byte
// (src1 holds bytes 0-3), 8-11 replicate the sign bit of byte 1, 3, 5 or 7, 12 gives 0x00 and 13+ 0xff.
static KYTY_RECOMPILER_FUNC(RecompileVPermB32)
{
	if (!HasNoVectorModifiers(code.GetInstructions().At(index)))
	{
		return false;
	}
	static constexpr const char* permute_byte = R"(
%pm_sel<k>_<index> = OpBitFieldUExtract %uint %t2_<index> %uint_<shift> %uint_8
%pm_high<k>_<index> = OpUGreaterThanEqual %bool %pm_sel<k>_<index> %uint_4
%pm_word<k>_<index> = OpSelect %uint %pm_high<k>_<index> %t0_<index> %t1_<index>
%pm_lane<k>_<index> = OpBitwiseAnd %uint %pm_sel<k>_<index> %uint_3
%pm_shift<k>_<index> = OpShiftLeftLogical %uint %pm_lane<k>_<index> %uint_3
%pm_byte<k>_<index> = OpBitFieldUExtract %uint %pm_word<k>_<index> %pm_shift<k>_<index> %uint_8
%pm_sign_src<k>_<index> = OpBitwiseAnd %uint %pm_sel<k>_<index> %uint_2
%pm_sign_high<k>_<index> = OpINotEqual %bool %pm_sign_src<k>_<index> %uint_0
%pm_sign_word<k>_<index> = OpSelect %uint %pm_sign_high<k>_<index> %t0_<index> %t1_<index>
%pm_sign_odd<k>_<index> = OpBitwiseAnd %uint %pm_sel<k>_<index> %uint_1
%pm_sign_top<k>_<index> = OpINotEqual %bool %pm_sign_odd<k>_<index> %uint_0
%pm_sign_pos<k>_<index> = OpSelect %uint %pm_sign_top<k>_<index> %uint_31 %uint_15
%pm_sign_bit<k>_<index> = OpBitFieldUExtract %uint %pm_sign_word<k>_<index> %pm_sign_pos<k>_<index> %uint_1
%pm_sign_set<k>_<index> = OpINotEqual %bool %pm_sign_bit<k>_<index> %uint_0
%pm_sign<k>_<index> = OpSelect %uint %pm_sign_set<k>_<index> %uint_255 %uint_0
%pm_is_zero<k>_<index> = OpIEqual %bool %pm_sel<k>_<index> %uint_12
%pm_const<k>_<index> = OpSelect %uint %pm_is_zero<k>_<index> %uint_0 %uint_255
%pm_is_sign<k>_<index> = OpULessThan %bool %pm_sel<k>_<index> %uint_12
%pm_tail<k>_<index> = OpSelect %uint %pm_is_sign<k>_<index> %pm_sign<k>_<index> %pm_const<k>_<index>
%pm_is_byte<k>_<index> = OpULessThan %bool %pm_sel<k>_<index> %uint_8
%pm_value<k>_<index> = OpSelect %uint %pm_is_byte<k>_<index> %pm_byte<k>_<index> %pm_tail<k>_<index>
%pm_put<k>_<index> = OpShiftLeftLogical %uint %pm_value<k>_<index> %uint_<shift>
)";
	String8                      text;
	for (uint32_t k = 0; k < 4u; k++)
	{
		text +=
		    String8(permute_byte).ReplaceStr("<k>", String8::FromPrintf("%u", k)).ReplaceStr("<shift>", String8::FromPrintf("%u", 8u * k));
	}
	text += R"(
%pm_low_<index> = OpBitwiseOr %uint %pm_put0_<index> %pm_put1_<index>
%pm_high_<index> = OpBitwiseOr %uint %pm_put2_<index> %pm_put3_<index>
%t_<index> = OpBitwiseOr %uint %pm_low_<index> %pm_high_<index>
)";
	const char* const permute[4] = {text.c_str(), "", nullptr, nullptr};
	return Recompile_V_XXX_U32_VdstVsrc0Vsrc1Vsrc2(index, code, dst_source, spirv, permute, scc_check);
}

// v_lerp_u8: result byte k is (src0 byte k + src1 byte k + bit 8k of src2) >> 1.
static KYTY_RECOMPILER_FUNC(RecompileVLerpU8)
{
	if (!HasNoVectorModifiers(code.GetInstructions().At(index)))
	{
		return false;
	}
	static constexpr const char* average_byte = R"(
%lp_a<k>_<index> = OpBitFieldUExtract %uint %t0_<index> %uint_<shift> %uint_8
%lp_b<k>_<index> = OpBitFieldUExtract %uint %t1_<index> %uint_<shift> %uint_8
%lp_round<k>_<index> = OpBitFieldUExtract %uint %t2_<index> %uint_<shift> %uint_1
%lp_ab<k>_<index> = OpIAdd %uint %lp_a<k>_<index> %lp_b<k>_<index>
%lp_sum<k>_<index> = OpIAdd %uint %lp_ab<k>_<index> %lp_round<k>_<index>
%lp_half<k>_<index> = OpShiftRightLogical %uint %lp_sum<k>_<index> %uint_1
%lp_put<k>_<index> = OpShiftLeftLogical %uint %lp_half<k>_<index> %uint_<shift>
)";
	String8                      text;
	for (uint32_t k = 0; k < 4u; k++)
	{
		text +=
		    String8(average_byte).ReplaceStr("<k>", String8::FromPrintf("%u", k)).ReplaceStr("<shift>", String8::FromPrintf("%u", 8u * k));
	}
	text += R"(
%lp_low_<index> = OpBitwiseOr %uint %lp_put0_<index> %lp_put1_<index>
%lp_high_<index> = OpBitwiseOr %uint %lp_put2_<index> %lp_put3_<index>
%t_<index> = OpBitwiseOr %uint %lp_low_<index> %lp_high_<index>
)";
	const char* const average[4] = {text.c_str(), "", nullptr, nullptr};
	return Recompile_V_XXX_U32_VdstVsrc0Vsrc1Vsrc2(index, code, dst_source, spirv, average, scc_check);
}

const RecompilerFunc* RecompFunc(ShaderInstructionType type, ShaderInstructionFormat::Format format)
{
	// Both BFM_B32 forms shift a low-bit mask and truncate at the dword boundary.
	// BitFieldInsert has undefined results when offset + count exceeds 32.
	static constexpr const char* bitfield_mask_b32 = R"(
%tcount_<index> = OpBitwiseAnd %uint %t0_<index> %uint_31
%toffset_<index> = OpBitwiseAnd %uint %t1_<index> %uint_31
%tlimit_<index> = OpShiftLeftLogical %uint %uint_1 %tcount_<index>
%tmask_<index> = OpISub %uint %tlimit_<index> %uint_1
%t_<index> = OpShiftLeftLogical %uint %tmask_<index> %toffset_<index>
)";
	// The ISA truncates a field crossing the source MSB. SPIR-V extraction
	// requires offset + count <= 32, including for the signed and zero-width
	// forms. Scalar width is seven bits; vector width is five bits.
	static constexpr const char* bitfield_extract_limit_b32 = R"(
%tbfe_remaining_<index> = OpISub %uint %uint_32 %to_<index>
%tbfe_count_<index> = OpExtInst %uint %GLSL_std_450 UMin %ts_<index> %tbfe_remaining_<index>
)";

// Part k of a SAD: %sd<k> = |src0[offset +: width] - src1[offset +: width]|, the src1 part kept in %sb<k>.
#define KYTY_SAD_PART(k, offset, width)                                                                     \
	"%sa" #k "_<index> = OpBitFieldUExtract %uint %t0_<index> %uint_" #offset " %uint_" #width "\n"          \
	"%sb" #k "_<index> = OpBitFieldUExtract %uint %t1_<index> %uint_" #offset " %uint_" #width "\n"          \
	"%sd" #k "_<index> = OpFunctionCall %uint %abs_diff %sa" #k "_<index> %sb" #k "_<index>\n"
// %sm<k> = %sd<k>, or 0 when the src1 byte is zero (v_msad_u8).
#define KYTY_SAD_MASK(k)                                                                                    \
	"%sz" #k "_<index> = OpIEqual %bool %sb" #k "_<index> %uint_0\n"                                       \
	"%sm" #k "_<index> = OpSelect %uint %sz" #k "_<index> %uint_0 %sd" #k "_<index>\n"
// %ss = sum of the four parts %<d>0..%<d>3.
#define KYTY_SAD_SUM4(d)                                                                                    \
	"%ss01_<index> = OpIAdd %uint %" d "0_<index> %" d "1_<index>\n"                                       \
	"%ss23_<index> = OpIAdd %uint %" d "2_<index> %" d "3_<index>\n"                                       \
	"%ss_<index> = OpIAdd %uint %ss01_<index> %ss23_<index>"

	static const RecompilerFunc g_recomp_func[] = {
	    // clang-format off
    {Recompile_BufferLoadUbyte_Vdata1VaddrSvSoffsIdxen,  ShaderInstructionType::BufferLoadUbyte,     ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen,        {""}},
    {Recompile_BufferLoadUbyte_Vdata1VaddrSvSoffsIdxen,  ShaderInstructionType::BufferLoadSbyte,     ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen,        {""}},
    {Recompile_BufferLoadUshort_Vdata1VaddrSvSoffsIdxen, ShaderInstructionType::BufferLoadUshort,    ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen,        {""}},
    {Recompile_BufferLoadUshort_Vdata1VaddrSvSoffsIdxen, ShaderInstructionType::BufferLoadSshort,    ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen,        {""}},
    {Recompile_BufferLoadDword,                             ShaderInstructionType::BufferLoadDword,      ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen,        {""}},
    {Recompile_BufferLoadDword,                             ShaderInstructionType::BufferLoadDword,      ShaderInstructionFormat::Vdata1Vaddr2SvSoffsOffenIdxen, {""}},
    {Recompile_BufferLoadDwordx2_Vdata2VaddrSvSoffsIdxen,   ShaderInstructionType::BufferLoadDwordx2,    ShaderInstructionFormat::Vdata2VaddrSvSoffsIdxen,        {""}},
    {Recompile_BufferLoadDwordx3_Vdata3VaddrSvSoffsIdxen,   ShaderInstructionType::BufferLoadDwordx3,    ShaderInstructionFormat::Vdata3VaddrSvSoffsIdxen,        {""}},
    {Recompile_BufferLoadDwordx4_Vdata4VaddrSvSoffsIdxen,   ShaderInstructionType::BufferLoadDwordx4,    ShaderInstructionFormat::Vdata4VaddrSvSoffsIdxen,        {""}},
    {Recompile_GlobalLoad,                                  ShaderInstructionType::GlobalLoadDword, ShaderInstructionFormat::VdataVaddr2Off, {""}},
    {Recompile_GlobalLoad,                                  ShaderInstructionType::GlobalLoadDword, ShaderInstructionFormat::VdataVaddrSaddr2, {""}},
    {Recompile_GlobalLoad,                                  ShaderInstructionType::GlobalLoadDwordx2, ShaderInstructionFormat::VdataVaddr2Off, {""}},
    {Recompile_GlobalLoad,                                  ShaderInstructionType::GlobalLoadDwordx2, ShaderInstructionFormat::VdataVaddrSaddr2, {""}},
    {Recompile_GlobalLoad,                                  ShaderInstructionType::GlobalLoadDwordx3, ShaderInstructionFormat::VdataVaddr2Off, {""}},
    {Recompile_GlobalLoad,                                  ShaderInstructionType::GlobalLoadDwordx3, ShaderInstructionFormat::VdataVaddrSaddr2, {""}},
    {Recompile_GlobalLoad,                                  ShaderInstructionType::GlobalLoadDwordx4, ShaderInstructionFormat::VdataVaddr2Off, {""}},
    {Recompile_GlobalLoad,                                  ShaderInstructionType::GlobalLoadDwordx4, ShaderInstructionFormat::VdataVaddrSaddr2, {""}},
    {Recompile_GlobalLoadD16Hi,                             ShaderInstructionType::GlobalLoadUbyteD16Hi, ShaderInstructionFormat::VdataVaddr2Off, {""}},
    {Recompile_GlobalLoadD16Hi,                             ShaderInstructionType::GlobalLoadUbyteD16Hi, ShaderInstructionFormat::VdataVaddrSaddr2, {""}},
    {Recompile_GlobalLoadD16Hi,                             ShaderInstructionType::GlobalLoadSbyteD16Hi, ShaderInstructionFormat::VdataVaddr2Off, {""}},
    {Recompile_GlobalLoadD16Hi,                             ShaderInstructionType::GlobalLoadSbyteD16Hi, ShaderInstructionFormat::VdataVaddrSaddr2, {""}},
    {Recompile_ScratchLoadDword,                            ShaderInstructionType::ScratchLoadDword, ShaderInstructionFormat::VdataVaddrOff, {""}},
    {Recompile_FlatStoreDword,                              ShaderInstructionType::FlatStoreDword, ShaderInstructionFormat::Vaddr2VdataOff, {""}},
	{Recompile_BufferAtomicAdd_Vdata1VaddrSvSoffsIdxen,     ShaderInstructionType::BufferAtomicAdd,     ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen,        {""}},
    {Recompile_BufferAtomic_XXX_Vdata1VaddrSvSoffsIdxen,    ShaderInstructionType::BufferAtomicSub,     ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen,        {"OpAtomicISub"}},
    {Recompile_BufferAtomic_XXX_Vdata1VaddrSvSoffsIdxen,    ShaderInstructionType::BufferAtomicSmin,    ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen,        {"OpAtomicSMin"}},
    {Recompile_BufferAtomic_XXX_Vdata1VaddrSvSoffsIdxen,    ShaderInstructionType::BufferAtomicUmin,    ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen,        {"OpAtomicUMin"}},
    {Recompile_BufferAtomic_XXX_Vdata1VaddrSvSoffsIdxen,    ShaderInstructionType::BufferAtomicFmin,    ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen,        {"OpFOrdLessThan"}},
    {Recompile_BufferAtomic_XXX_Vdata1VaddrSvSoffsIdxen,    ShaderInstructionType::BufferAtomicFmax,    ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen,        {"OpFOrdGreaterThan"}},
    {Recompile_BufferAtomic_XXX_Vdata1VaddrSvSoffsIdxen,    ShaderInstructionType::BufferAtomicSmax,    ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen,        {"OpAtomicSMax"}},
    {Recompile_BufferAtomic_XXX_Vdata1VaddrSvSoffsIdxen,    ShaderInstructionType::BufferAtomicUmax,    ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen,        {"OpAtomicUMax"}},
    {Recompile_BufferAtomic_XXX_Vdata1VaddrSvSoffsIdxen,    ShaderInstructionType::BufferAtomicAnd,     ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen,        {"OpAtomicAnd"}},
    {Recompile_BufferAtomic_XXX_Vdata1VaddrSvSoffsIdxen,    ShaderInstructionType::BufferAtomicOr,      ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen,        {"OpAtomicOr"}},
    {Recompile_BufferAtomic_XXX_Vdata1VaddrSvSoffsIdxen,    ShaderInstructionType::BufferAtomicXor,     ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen,        {"OpAtomicXor"}},
    {Recompile_BufferAtomic_XXX_Vdata1VaddrSvSoffsIdxen,    ShaderInstructionType::BufferAtomicSwap,    ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen,        {"OpAtomicExchange"}},
    {Recompile_BufferAtomicCmpswap_Vdata2VaddrSvSoffsIdxen, ShaderInstructionType::BufferAtomicCmpswap, ShaderInstructionFormat::Vdata2VaddrSvSoffsIdxen,        {""}},
    {Recompile_BufferAtomicBitwiseX2_Vdata2VaddrSvSoffsIdxen, ShaderInstructionType::BufferAtomicAndX2, ShaderInstructionFormat::Vdata2VaddrSvSoffsIdxen,      {"OpAtomicAnd"}},
    {Recompile_BufferAtomicBitwiseX2_Vdata2VaddrSvSoffsIdxen, ShaderInstructionType::BufferAtomicOrX2,  ShaderInstructionFormat::Vdata2VaddrSvSoffsIdxen,      {"OpAtomicOr"}},
    {Recompile_BufferAtomicBitwiseX2_Vdata2VaddrSvSoffsIdxen, ShaderInstructionType::BufferAtomicXorX2, ShaderInstructionFormat::Vdata2VaddrSvSoffsIdxen,      {"OpAtomicXor"}},
    {Recompile_BufferAtomic64_Vdata2VaddrSvSoffsIdxen, ShaderInstructionType::BufferAtomicSwapX2, ShaderInstructionFormat::Vdata2VaddrSvSoffsIdxen, {"OpAtomicExchange"}},
    {Recompile_BufferAtomic64_Vdata2VaddrSvSoffsIdxen, ShaderInstructionType::BufferAtomicAddX2, ShaderInstructionFormat::Vdata2VaddrSvSoffsIdxen, {"OpAtomicIAdd"}},
    {Recompile_BufferAtomic64_Vdata2VaddrSvSoffsIdxen, ShaderInstructionType::BufferAtomicSubX2, ShaderInstructionFormat::Vdata2VaddrSvSoffsIdxen, {"OpAtomicISub"}},
    {Recompile_BufferAtomic64_Vdata2VaddrSvSoffsIdxen, ShaderInstructionType::BufferAtomicSminX2, ShaderInstructionFormat::Vdata2VaddrSvSoffsIdxen, {"OpAtomicSMin"}},
    {Recompile_BufferAtomic64_Vdata2VaddrSvSoffsIdxen, ShaderInstructionType::BufferAtomicUminX2, ShaderInstructionFormat::Vdata2VaddrSvSoffsIdxen, {"OpAtomicUMin"}},
    {Recompile_BufferAtomic64_Vdata2VaddrSvSoffsIdxen, ShaderInstructionType::BufferAtomicSmaxX2, ShaderInstructionFormat::Vdata2VaddrSvSoffsIdxen, {"OpAtomicSMax"}},
    {Recompile_BufferAtomic64_Vdata2VaddrSvSoffsIdxen, ShaderInstructionType::BufferAtomicUmaxX2, ShaderInstructionFormat::Vdata2VaddrSvSoffsIdxen, {"OpAtomicUMax"}},
    {Recompile_BufferLoadFormatX_Vdata1VaddrSvSoffsIdxen,   ShaderInstructionType::BufferLoadFormatX,    ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen,        {""}},
    {Recompile_BufferLoadFormatXy_Vdata2VaddrSvSoffsIdxen,  ShaderInstructionType::BufferLoadFormatXy,   ShaderInstructionFormat::Vdata2VaddrSvSoffsIdxen,        {""}},
    {Recompile_BufferLoadFormatXyz_Vdata3VaddrSvSoffsIdxen, ShaderInstructionType::BufferLoadFormatXyz,  ShaderInstructionFormat::Vdata3VaddrSvSoffsIdxen,        {""}},
    {Recompile_BufferLoadFormatXyzw_Vdata4VaddrSvSoffsIdxen, ShaderInstructionType::BufferLoadFormatXyzw, ShaderInstructionFormat::Vdata4VaddrSvSoffsIdxen,        {""}},
    {Recompile_BufferLoadFormatD16_VdataVaddrSvSoffsIdxen, ShaderInstructionType::BufferLoadFormatD16X, ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen, {""}},
    {Recompile_BufferLoadFormatD16_VdataVaddrSvSoffsIdxen, ShaderInstructionType::BufferLoadFormatD16HiX, ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen, {""}},
    {Recompile_BufferLoadFormatD16_VdataVaddrSvSoffsIdxen, ShaderInstructionType::BufferLoadFormatD16Xy, ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen, {""}},
    {Recompile_BufferLoadFormatD16_VdataVaddrSvSoffsIdxen, ShaderInstructionType::BufferLoadFormatD16Xyz, ShaderInstructionFormat::Vdata2VaddrSvSoffsIdxen, {""}},
    {Recompile_BufferLoadFormatD16_VdataVaddrSvSoffsIdxen, ShaderInstructionType::BufferLoadFormatD16Xyzw, ShaderInstructionFormat::Vdata2VaddrSvSoffsIdxen, {""}},
    {Recompile_BufferStoreByte_Vdata1VaddrSvSoffsIdxen,     ShaderInstructionType::BufferStoreByte, ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen, {""}},
    {Recompile_BufferStoreByte_Vdata1VaddrSvSoffsIdxen,     ShaderInstructionType::BufferStoreByte, ShaderInstructionFormat::Vdata1VaddrSvSoffsOffen, {""}},
    {Recompile_BufferStoreByte_Vdata1VaddrSvSoffsIdxen,     ShaderInstructionType::BufferStoreShort, ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen, {""}},
    {Recompile_BufferStoreByte_Vdata1VaddrSvSoffsIdxen,     ShaderInstructionType::BufferStoreShort, ShaderInstructionFormat::Vdata1VaddrSvSoffsOffen, {""}},
    {Recompile_BufferStoreDword_Vdata1VaddrSvSoffsIdxen,    ShaderInstructionType::BufferStoreDword,     ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen,        {""}},
    {Recompile_BufferStoreDword_Vdata1VaddrSvSoffsIdxen,    ShaderInstructionType::BufferStoreDword,     ShaderInstructionFormat::Vdata1VaddrSvSoffsOffen,        {""}},
    {Recompile_BufferStoreDwordx2_Vdata2VaddrSvSoffsIdxen,  ShaderInstructionType::BufferStoreDwordx2,   ShaderInstructionFormat::Vdata2VaddrSvSoffsIdxen,        {""}},
    {Recompile_BufferStoreDwordx3_Vdata3VaddrSvSoffsIdxen,  ShaderInstructionType::BufferStoreDwordx3,   ShaderInstructionFormat::Vdata3VaddrSvSoffsIdxen,        {""}},
    {Recompile_BufferStoreDwordx4_Vdata4VaddrSvSoffsIdxen,  ShaderInstructionType::BufferStoreDwordx4,   ShaderInstructionFormat::Vdata4VaddrSvSoffsIdxen,        {""}},
    {Recompile_BufferStoreFormatX_Vdata1VaddrSvSoffsIdxen,  ShaderInstructionType::BufferStoreFormatX,   ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen,        {""}},
    {Recompile_BufferStoreFormatXy_Vdata2VaddrSvSoffsIdxen, ShaderInstructionType::BufferStoreFormatXy,  ShaderInstructionFormat::Vdata2VaddrSvSoffsIdxen,        {""}},
    {Recompile_BufferStoreFormatXyzw_Vdata4VaddrSvSoffsIdxen, ShaderInstructionType::BufferStoreFormatXyzw, ShaderInstructionFormat::Vdata4VaddrSvSoffsIdxen,      {""}},
    {Recompile_BufferStoreFormatD16_VdataVaddrSvSoffsIdxen, ShaderInstructionType::BufferStoreFormatD16X, ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen, {""}},
    {Recompile_BufferStoreFormatD16_VdataVaddrSvSoffsIdxen, ShaderInstructionType::BufferStoreFormatD16HiX, ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen, {""}},
    {Recompile_BufferStoreFormatD16_VdataVaddrSvSoffsIdxen, ShaderInstructionType::BufferStoreFormatD16Xy, ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen, {""}},
    {Recompile_BufferStoreFormatD16_VdataVaddrSvSoffsIdxen, ShaderInstructionType::BufferStoreFormatD16Xyz, ShaderInstructionFormat::Vdata2VaddrSvSoffsIdxen, {""}},
    {Recompile_BufferStoreFormatD16_VdataVaddrSvSoffsIdxen, ShaderInstructionType::BufferStoreFormatD16Xyzw, ShaderInstructionFormat::Vdata2VaddrSvSoffsIdxen, {""}},

    {Recompile_Fetch,                                       ShaderInstructionType::FetchX,               ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen,        {""}},
    {Recompile_Fetch,                                       ShaderInstructionType::FetchXy,              ShaderInstructionFormat::Vdata2VaddrSvSoffsIdxen,        {""}},
    {Recompile_Fetch,                                       ShaderInstructionType::FetchXyz,             ShaderInstructionFormat::Vdata3VaddrSvSoffsIdxen,        {""}},
    {Recompile_Fetch,                                       ShaderInstructionType::FetchXyzw,            ShaderInstructionFormat::Vdata4VaddrSvSoffsIdxen,        {""}},

    {Recompile_DsAppend_VdstGds,                           ShaderInstructionType::DsAppend,            ShaderInstructionFormat::VdstGds,                        {""}},
    {Recompile_DsConsume_VdstGds,                          ShaderInstructionType::DsConsume,           ShaderInstructionFormat::VdstGds,                        {""}},
	{Recompile_DsAddU32_VaddrVdataOffset,                  ShaderInstructionType::DsAddU32,            ShaderInstructionFormat::VaddrVdataOffset,               {""}},
    {Recompile_DsAtomicRtn_VdstVaddrVdataOffset,            ShaderInstructionType::DsAddRtnU32,         ShaderInstructionFormat::VdstVaddrVdataOffset,           {"OpAtomicIAdd"}},
    {Recompile_DsAtomicRtn_VdstVaddrVdataOffset,            ShaderInstructionType::DsWrxchgRtnB32,      ShaderInstructionFormat::VdstVaddrVdataOffset,           {"OpAtomicExchange"}},
    {Recompile_DsCmpstRtn_VdstVaddrVdata2Offset,            ShaderInstructionType::DsCmpstRtnB32,       ShaderInstructionFormat::VdstVaddrVdata2Offset,          {""}},
    {Recompile_DsCmpst_VaddrVdata2Offset,                   ShaderInstructionType::DsCmpstB32,          ShaderInstructionFormat::VaddrVdata2Offset,              {""}},
    {Recompile_DsAtomic_XXX_VaddrVdataOffset,              ShaderInstructionType::DsSubU32,            ShaderInstructionFormat::VaddrVdataOffset,               {"OpAtomicISub"}},
    {Recompile_DsAtomic_XXX_VaddrVdataOffset,              ShaderInstructionType::DsMinU32,            ShaderInstructionFormat::VaddrVdataOffset,               {"OpAtomicUMin"}},
    {Recompile_DsAtomic_XXX_VaddrVdataOffset,              ShaderInstructionType::DsMaxU32,            ShaderInstructionFormat::VaddrVdataOffset,               {"OpAtomicUMax"}},
    {Recompile_DsAtomicFloat_VaddrVdataOffset,              ShaderInstructionType::DsMinF32,            ShaderInstructionFormat::VaddrVdataOffset,               {"NMin"}},
    {Recompile_DsAtomicFloat_VaddrVdataOffset,              ShaderInstructionType::DsMaxF32,            ShaderInstructionFormat::VaddrVdataOffset,               {"NMax"}},
    {Recompile_DsAtomic_XXX_VaddrVdataOffset,              ShaderInstructionType::DsMinI32,            ShaderInstructionFormat::VaddrVdataOffset,               {"OpAtomicSMin"}},
    {Recompile_DsAtomic_XXX_VaddrVdataOffset,              ShaderInstructionType::DsMaxI32,            ShaderInstructionFormat::VaddrVdataOffset,               {"OpAtomicSMax"}},
    {Recompile_DsAtomic_XXX_VaddrVdataOffset,              ShaderInstructionType::DsAndB32,            ShaderInstructionFormat::VaddrVdataOffset,               {"OpAtomicAnd"}},
    {Recompile_DsAtomic_XXX_VaddrVdataOffset,              ShaderInstructionType::DsOrB32,             ShaderInstructionFormat::VaddrVdataOffset,               {"OpAtomicOr"}},
    {Recompile_DsAtomic_XXX_VaddrVdataOffset,              ShaderInstructionType::DsXorB32,            ShaderInstructionFormat::VaddrVdataOffset,               {"OpAtomicXor"}},
	{Recompile_DsReadB32_VdstVaddrOffset,                  ShaderInstructionType::DsReadB32,           ShaderInstructionFormat::VdstVaddrOffset,                {""}},
	{Recompile_DsReadNarrow_VdstVaddrOffset,               ShaderInstructionType::DsReadI8, ShaderInstructionFormat::VdstVaddrOffset, {""}},
	{Recompile_DsReadNarrow_VdstVaddrOffset,               ShaderInstructionType::DsReadU8, ShaderInstructionFormat::VdstVaddrOffset, {""}},
	{Recompile_DsReadNarrow_VdstVaddrOffset,               ShaderInstructionType::DsReadI16, ShaderInstructionFormat::VdstVaddrOffset, {""}},
	{Recompile_DsReadNarrow_VdstVaddrOffset,               ShaderInstructionType::DsReadU16, ShaderInstructionFormat::VdstVaddrOffset, {""}},
	{Recompile_DsReadNarrow_VdstVaddrOffset,               ShaderInstructionType::DsReadU16D16, ShaderInstructionFormat::VdstVaddrOffset, {""}},
	{Recompile_DsReadNarrow_VdstVaddrOffset,               ShaderInstructionType::DsReadU16D16Hi, ShaderInstructionFormat::VdstVaddrOffset, {""}},
	{Recompile_DsWriteNarrow_VaddrVdataOffset,             ShaderInstructionType::DsWriteB8, ShaderInstructionFormat::VaddrVdataOffset, {""}},
	{Recompile_DsWriteNarrow_VaddrVdataOffset,             ShaderInstructionType::DsWriteB16, ShaderInstructionFormat::VaddrVdataOffset, {""}},
	{Recompile_DsWriteNarrow_VaddrVdataOffset,             ShaderInstructionType::DsWriteB16D16Hi, ShaderInstructionFormat::VaddrVdataOffset, {""}},
    {Recompile_DsBpermuteB32_VdstVsrc0Vsrc1,          ShaderInstructionType::DsBpermuteB32,       ShaderInstructionFormat::SVdstSVsrc0SVsrc1,             {""}},
    {Recompile_DsSwizzleB32_VdstVsrc0,                ShaderInstructionType::DsSwizzleB32,        ShaderInstructionFormat::SVdstSVsrc0,                   {""}},
    {Recompile_DsWriteB32_VaddrVdataOffset,                ShaderInstructionType::DsWriteB32,          ShaderInstructionFormat::VaddrVdataOffset,                {""}},
    {Recompile_DsWriteB32_VaddrVdataOffsetGds,             ShaderInstructionType::DsWriteB32,          ShaderInstructionFormat::VaddrVdataOffsetGds,             {""}},
    {Recompile_DsRead2B32_Vdst2VaddrOffset01,              ShaderInstructionType::DsRead2B32,          ShaderInstructionFormat::Vdst2VaddrOffset01,              {""}},
    {Recompile_DsRead2B32_Vdst2VaddrOffset01,              ShaderInstructionType::DsRead2St64B32,      ShaderInstructionFormat::Vdst2VaddrOffset01,              {"64"}},
    {Recompile_DsWrite2B32_VaddrVdata2Offset01,            ShaderInstructionType::DsWrite2B32,         ShaderInstructionFormat::VaddrVdata2Offset01,             {""}},
    {Recompile_DsWrite2B32_VaddrVdata2Offset01,            ShaderInstructionType::DsWrite2St64B32,     ShaderInstructionFormat::VaddrVdata2Offset01,             {"64"}},
    {Recompile_DsWrite2B64_VaddrVdata2Offset01,            ShaderInstructionType::DsWrite2B64,         ShaderInstructionFormat::VaddrVdata2Offset01,             {""}},
    {Recompile_DsWrite2B64_VaddrVdata2Offset01,            ShaderInstructionType::DsWrite2St64B64,     ShaderInstructionFormat::VaddrVdata2Offset01,             {"64"}},
    {Recompile_DsRead2B64_Vdst2VaddrOffset01,              ShaderInstructionType::DsRead2B64,          ShaderInstructionFormat::Vdst2VaddrOffset01,              {""}},
    {Recompile_DsRead2B64_Vdst2VaddrOffset01,              ShaderInstructionType::DsRead2St64B64,      ShaderInstructionFormat::Vdst2VaddrOffset01,              {"64"}},
    {Recompile_DsWriteAddtidB32_VdataOffset,               ShaderInstructionType::DsWriteAddtidB32,    ShaderInstructionFormat::VdataOffset,                     {""}},
    {Recompile_DsReadAddtidB32_VdstOffset,                 ShaderInstructionType::DsReadAddtidB32,     ShaderInstructionFormat::VdstOffset,                      {""}},
    {Recompile_SBarrier_Empty,                             ShaderInstructionType::SBarrier,             ShaderInstructionFormat::Empty,                            {""}},
    // SOPP pseudo-ops (s_setkill, s_sethalt, s_sleep, s_setprio, s_sendmsghalt,
    // s_icache_inv, perf levels, cdbg branches) carry no architectural effect
    // without an attached debugger, so they emit nothing at any stage. A real
    // s_barrier stays Empty and still fails visibly outside compute.
    {Recompile_Skip,                                       ShaderInstructionType::SBarrier,             ShaderInstructionFormat::Imm,                              {""}},

    {Recompile_Exp_NullVmDone,                            ShaderInstructionType::Exp,                 ShaderInstructionFormat::NullVmDone,                    {""}},
    {Recompile_Exp_MrtNullDone,                            ShaderInstructionType::Exp,                 ShaderInstructionFormat::Mrt0OffOffComprVmDone,          {""}},
    {Recompile_Exp_MrtNullDone,                            ShaderInstructionType::Exp,                 ShaderInstructionFormat::Mrt1OffOffComprVmDone,          {""}},
    {Recompile_Exp_MrtNullDone,                            ShaderInstructionType::Exp,                 ShaderInstructionFormat::Mrt2OffOffComprVmDone,          {""}},
    {Recompile_Exp_MrtNullDone,                            ShaderInstructionType::Exp,                 ShaderInstructionFormat::Mrt3OffOffComprVmDone,          {""}},
    {Recompile_Exp_MrtNullDone,                            ShaderInstructionType::Exp,                 ShaderInstructionFormat::Mrt4OffOffComprVmDone,          {""}},
    {Recompile_Exp_MrtNullDone,                            ShaderInstructionType::Exp,                 ShaderInstructionFormat::Mrt5OffOffComprVmDone,          {""}},
    {Recompile_Exp_MrtNullDone,                            ShaderInstructionType::Exp,                 ShaderInstructionFormat::Mrt6OffOffComprVmDone,          {""}},
    {Recompile_Exp_MrtNullDone,                            ShaderInstructionType::Exp,                 ShaderInstructionFormat::Mrt7OffOffComprVmDone,          {""}},
    {Recompile_Exp_Mrt_Compr_Vsrc0Vsrc1,                   ShaderInstructionType::Exp,                 ShaderInstructionFormat::Mrt0Vsrc0Vsrc1ComprVmDone,      {"outColor"}},
    {Recompile_Exp_Mrt_Compr_Vsrc0Vsrc1,                   ShaderInstructionType::Exp,                 ShaderInstructionFormat::Mrt1Vsrc0Vsrc1ComprVm,          {"outColor1"}},
    {Recompile_Exp_Mrt_Compr_Vsrc0Vsrc1,                   ShaderInstructionType::Exp,                 ShaderInstructionFormat::Mrt2Vsrc0Vsrc1ComprVm,          {"outColor2"}},
    {Recompile_Exp_Mrt_Compr_Vsrc0Vsrc1,                   ShaderInstructionType::Exp,                 ShaderInstructionFormat::Mrt3Vsrc0Vsrc1ComprVm,          {"outColor3"}},
    {Recompile_Exp_Mrt_Compr_Vsrc0Vsrc1,                   ShaderInstructionType::Exp,                 ShaderInstructionFormat::Mrt4Vsrc0Vsrc1ComprVm,          {"outColor4"}},
    {Recompile_Exp_Mrt_Compr_Vsrc0Vsrc1,                   ShaderInstructionType::Exp,                 ShaderInstructionFormat::Mrt5Vsrc0Vsrc1ComprVm,          {"outColor5"}},
    {Recompile_Exp_Mrt_Compr_Vsrc0Vsrc1,                   ShaderInstructionType::Exp,                 ShaderInstructionFormat::Mrt6Vsrc0Vsrc1ComprVm,          {"outColor6"}},
    {Recompile_Exp_Mrt_Compr_Vsrc0Vsrc1,                   ShaderInstructionType::Exp,                 ShaderInstructionFormat::Mrt7Vsrc0Vsrc1ComprVm,          {"outColor7"}},
    {Recompile_Exp_Mrt_Full_Vsrc0Vsrc1Vsrc2Vsrc3,          ShaderInstructionType::Exp,                 ShaderInstructionFormat::Mrt0Vsrc0Vsrc1Vsrc2Vsrc3VmDone, {"outColor"}},
    {Recompile_Exp_Mrt_Full_Vsrc0Vsrc1Vsrc2Vsrc3,          ShaderInstructionType::Exp,                 ShaderInstructionFormat::Mrt1Vsrc0Vsrc1Vsrc2Vsrc3Vm,     {"outColor1"}},
    {Recompile_Exp_Mrt_Full_Vsrc0Vsrc1Vsrc2Vsrc3,          ShaderInstructionType::Exp,                 ShaderInstructionFormat::Mrt2Vsrc0Vsrc1Vsrc2Vsrc3Vm,     {"outColor2"}},
    {Recompile_Exp_Mrt_Full_Vsrc0Vsrc1Vsrc2Vsrc3,          ShaderInstructionType::Exp,                 ShaderInstructionFormat::Mrt3Vsrc0Vsrc1Vsrc2Vsrc3Vm,     {"outColor3"}},
    {Recompile_Exp_Mrt_Full_Vsrc0Vsrc1Vsrc2Vsrc3,          ShaderInstructionType::Exp,                 ShaderInstructionFormat::Mrt4Vsrc0Vsrc1Vsrc2Vsrc3Vm,     {"outColor4"}},
    {Recompile_Exp_Mrt_Full_Vsrc0Vsrc1Vsrc2Vsrc3,          ShaderInstructionType::Exp,                 ShaderInstructionFormat::Mrt5Vsrc0Vsrc1Vsrc2Vsrc3Vm,     {"outColor5"}},
    {Recompile_Exp_Mrt_Full_Vsrc0Vsrc1Vsrc2Vsrc3,          ShaderInstructionType::Exp,                 ShaderInstructionFormat::Mrt6Vsrc0Vsrc1Vsrc2Vsrc3Vm,     {"outColor6"}},
    {Recompile_Exp_Mrt_Full_Vsrc0Vsrc1Vsrc2Vsrc3,          ShaderInstructionType::Exp,                 ShaderInstructionFormat::Mrt7Vsrc0Vsrc1Vsrc2Vsrc3Vm,     {"outColor7"}},
    {Recompile_Exp_PixelZ_Vsrc0Vm,                         ShaderInstructionType::Exp,                 ShaderInstructionFormat::PixelZVsrc0Vm,                  {"fragDepth"}},
    {Recompile_Exp_PixelZ_Vsrc0Vm,                         ShaderInstructionType::Exp,                 ShaderInstructionFormat::PixelZVsrc0VmDone,              {"fragDepth"}},
    {Recompile_Exp_Param_XXX_Vsrc0Vsrc1Vsrc2Vsrc3,         ShaderInstructionType::Exp,                 ShaderInstructionFormat::Param0Vsrc0Vsrc1Vsrc2Vsrc3,     {"param0"}},
    {Recompile_Exp_Param_XXX_Vsrc0Vsrc1Vsrc2Vsrc3,         ShaderInstructionType::Exp,                 ShaderInstructionFormat::Param1Vsrc0Vsrc1Vsrc2Vsrc3,     {"param1"}},
    {Recompile_Exp_Param_XXX_Vsrc0Vsrc1Vsrc2Vsrc3,         ShaderInstructionType::Exp,                 ShaderInstructionFormat::Param2Vsrc0Vsrc1Vsrc2Vsrc3,     {"param2"}},
    {Recompile_Exp_Param_XXX_Vsrc0Vsrc1Vsrc2Vsrc3,         ShaderInstructionType::Exp,                 ShaderInstructionFormat::Param3Vsrc0Vsrc1Vsrc2Vsrc3,     {"param3"}},
	{Recompile_Exp_Param_XXX_Vsrc0Vsrc1Vsrc2Vsrc3,         ShaderInstructionType::Exp,                 ShaderInstructionFormat::Param4Vsrc0Vsrc1Vsrc2Vsrc3,     {"param4"}},
	{Recompile_Exp_Param_XXX_Vsrc0Vsrc1Vsrc2Vsrc3,         ShaderInstructionType::Exp,                 ShaderInstructionFormat::Param5Vsrc0Vsrc1Vsrc2Vsrc3,     {"param5"}},
	{Recompile_Exp_Param_XXX_Vsrc0Vsrc1Vsrc2Vsrc3,         ShaderInstructionType::Exp,                 ShaderInstructionFormat::Param6Vsrc0Vsrc1Vsrc2Vsrc3,     {"param6"}},
	{Recompile_Exp_Param_XXX_Vsrc0Vsrc1Vsrc2Vsrc3,         ShaderInstructionType::Exp,                 ShaderInstructionFormat::Param7Vsrc0Vsrc1Vsrc2Vsrc3,     {"param7"}},
	{Recompile_Exp_Param_XXX_Vsrc0Vsrc1Vsrc2Vsrc3,         ShaderInstructionType::Exp,                 ShaderInstructionFormat::Param8Vsrc0Vsrc1Vsrc2Vsrc3,     {"param8"}},
	{Recompile_Exp_Param_XXX_Vsrc0Vsrc1Vsrc2Vsrc3,         ShaderInstructionType::Exp,                 ShaderInstructionFormat::Param9Vsrc0Vsrc1Vsrc2Vsrc3,     {"param9"}},
	{Recompile_Exp_Param_XXX_Vsrc0Vsrc1Vsrc2Vsrc3,         ShaderInstructionType::Exp,                 ShaderInstructionFormat::Param10Vsrc0Vsrc1Vsrc2Vsrc3,    {"param10"}},
	{Recompile_Exp_Param_XXX_Vsrc0Vsrc1Vsrc2Vsrc3,         ShaderInstructionType::Exp,                 ShaderInstructionFormat::Param11Vsrc0Vsrc1Vsrc2Vsrc3,    {"param11"}},
	{Recompile_Exp_Param_XXX_Vsrc0Vsrc1Vsrc2Vsrc3,         ShaderInstructionType::Exp,                 ShaderInstructionFormat::Param12Vsrc0Vsrc1Vsrc2Vsrc3,    {"param12"}},
	{Recompile_Exp_Param_XXX_Vsrc0Vsrc1Vsrc2Vsrc3,         ShaderInstructionType::Exp,                 ShaderInstructionFormat::Param13Vsrc0Vsrc1Vsrc2Vsrc3,    {"param13"}},
	{Recompile_Exp_Param_XXX_Vsrc0Vsrc1Vsrc2Vsrc3,         ShaderInstructionType::Exp,                 ShaderInstructionFormat::Param14Vsrc0Vsrc1Vsrc2Vsrc3,    {"param14"}},
	{Recompile_Exp_Param_XXX_Vsrc0Vsrc1Vsrc2Vsrc3,         ShaderInstructionType::Exp,                 ShaderInstructionFormat::Param15Vsrc0Vsrc1Vsrc2Vsrc3,    {"param15"}},
	{Recompile_Exp_Param_XXX_Vsrc0Vsrc1Vsrc2Vsrc3,         ShaderInstructionType::Exp,                 ShaderInstructionFormat::Param16Vsrc0Vsrc1Vsrc2Vsrc3,    {"param16"}},
	{Recompile_Exp_Param_XXX_Vsrc0Vsrc1Vsrc2Vsrc3,         ShaderInstructionType::Exp,                 ShaderInstructionFormat::Param17Vsrc0Vsrc1Vsrc2Vsrc3,    {"param17"}},
	{Recompile_Exp_Param_XXX_Vsrc0Vsrc1Vsrc2Vsrc3,         ShaderInstructionType::Exp,                 ShaderInstructionFormat::Param18Vsrc0Vsrc1Vsrc2Vsrc3,    {"param18"}},
	{Recompile_Exp_Param_XXX_Vsrc0Vsrc1Vsrc2Vsrc3,         ShaderInstructionType::Exp,                 ShaderInstructionFormat::Param19Vsrc0Vsrc1Vsrc2Vsrc3,    {"param19"}},
	{Recompile_Exp_Param_XXX_Vsrc0Vsrc1Vsrc2Vsrc3,         ShaderInstructionType::Exp,                 ShaderInstructionFormat::Param20Vsrc0Vsrc1Vsrc2Vsrc3,    {"param20"}},
	{Recompile_Exp_Param_XXX_Vsrc0Vsrc1Vsrc2Vsrc3,         ShaderInstructionType::Exp,                 ShaderInstructionFormat::Param21Vsrc0Vsrc1Vsrc2Vsrc3,    {"param21"}},
	{Recompile_Exp_Param_XXX_Vsrc0Vsrc1Vsrc2Vsrc3,         ShaderInstructionType::Exp,                 ShaderInstructionFormat::Param22Vsrc0Vsrc1Vsrc2Vsrc3,    {"param22"}},
	{Recompile_Exp_Param_XXX_Vsrc0Vsrc1Vsrc2Vsrc3,         ShaderInstructionType::Exp,                 ShaderInstructionFormat::Param23Vsrc0Vsrc1Vsrc2Vsrc3,    {"param23"}},
	{Recompile_Exp_Param_XXX_Vsrc0Vsrc1Vsrc2Vsrc3,         ShaderInstructionType::Exp,                 ShaderInstructionFormat::Param24Vsrc0Vsrc1Vsrc2Vsrc3,    {"param24"}},
	{Recompile_Exp_Param_XXX_Vsrc0Vsrc1Vsrc2Vsrc3,         ShaderInstructionType::Exp,                 ShaderInstructionFormat::Param25Vsrc0Vsrc1Vsrc2Vsrc3,    {"param25"}},
	{Recompile_Exp_Param_XXX_Vsrc0Vsrc1Vsrc2Vsrc3,         ShaderInstructionType::Exp,                 ShaderInstructionFormat::Param26Vsrc0Vsrc1Vsrc2Vsrc3,    {"param26"}},
	{Recompile_Exp_Param_XXX_Vsrc0Vsrc1Vsrc2Vsrc3,         ShaderInstructionType::Exp,                 ShaderInstructionFormat::Param27Vsrc0Vsrc1Vsrc2Vsrc3,    {"param27"}},
	{Recompile_Exp_Param_XXX_Vsrc0Vsrc1Vsrc2Vsrc3,         ShaderInstructionType::Exp,                 ShaderInstructionFormat::Param28Vsrc0Vsrc1Vsrc2Vsrc3,    {"param28"}},
	{Recompile_Exp_Param_XXX_Vsrc0Vsrc1Vsrc2Vsrc3,         ShaderInstructionType::Exp,                 ShaderInstructionFormat::Param29Vsrc0Vsrc1Vsrc2Vsrc3,    {"param29"}},
	{Recompile_Exp_Param_XXX_Vsrc0Vsrc1Vsrc2Vsrc3,         ShaderInstructionType::Exp,                 ShaderInstructionFormat::Param30Vsrc0Vsrc1Vsrc2Vsrc3,    {"param30"}},
	{Recompile_Exp_Param_XXX_Vsrc0Vsrc1Vsrc2Vsrc3,         ShaderInstructionType::Exp,                 ShaderInstructionFormat::Param31Vsrc0Vsrc1Vsrc2Vsrc3,    {"param31"}},
    {Recompile_Exp_Pos0Vsrc0Vsrc1Vsrc2Vsrc3Done,           ShaderInstructionType::Exp,                 ShaderInstructionFormat::Pos0Vsrc0Vsrc1Vsrc2Vsrc3Done,   {""}},
    {Recompile_Exp_Pos0Vsrc0Vsrc1Vsrc2Vsrc3Done,           ShaderInstructionType::Exp,                 ShaderInstructionFormat::Pos0Vsrc0Vsrc1Vsrc2Vsrc3,       {""}},
    {Recompile_Exp_Pos1OffOffVsrc0Off,                   ShaderInstructionType::Exp,                 ShaderInstructionFormat::Pos1OffOffVsrc0Off,            {""}},
    {Recompile_Exp_Pos1OffOffVsrc0Off,                   ShaderInstructionType::Exp,                 ShaderInstructionFormat::Pos1Vsrc0OffOffOff,             {""}},
    {Recompile_Exp_Pos1OffOffVsrc0Off,                   ShaderInstructionType::Exp,                 ShaderInstructionFormat::Pos1Vsrc0OffOffOffDone,         {""}},
    {Recompile_Exp_Pos1OffOffVsrc0Off,                   ShaderInstructionType::Exp,                 ShaderInstructionFormat::Pos1Vsrc0Vsrc1Vsrc2Vsrc3,       {""}},
    {Recompile_Exp_Pos1OffOffVsrc0Off,                   ShaderInstructionType::Exp,                 ShaderInstructionFormat::Pos1Vsrc0Vsrc1Vsrc2Vsrc3Done,   {""}},
    {Recompile_Exp_PrimVsrc0OffOffOffDone,                 ShaderInstructionType::Exp,                 ShaderInstructionFormat::PrimVsrc0OffOffOffDone,         {""}},

	{Recompile_ImageLoad_VdataVaddr3StDmask,                ShaderInstructionType::ImageLoad,           ShaderInstructionFormat::VdataVaddr3StDmask,             {""}},
	{Recompile_ImageLoad_VdataVaddr3StDmask,                ShaderInstructionType::ImageLoad,           ShaderInstructionFormat::VdataVaddr4StDmask,             {""}},
	{Recompile_ImageLoad_VdataVaddr3StDmask,                ShaderInstructionType::ImageLoad,           ShaderInstructionFormat::Vdata4Vaddr3StDmaskF,           {""}},
	{Recompile_ImageGetResinfo_VdataVaddrStDmask,           ShaderInstructionType::ImageGetResinfo,     ShaderInstructionFormat::VdataVaddrStDmask,              {""}},
	{Recompile_ImageGather4_Vdata4Vaddr3StSsMimgDmask,      ShaderInstructionType::ImageGather4,        ShaderInstructionFormat::Vdata4Vaddr3StSsMimgDmask,      {""}},
	{Recompile_ImageGather4_Vdata4Vaddr3StSsMimgDmask,      ShaderInstructionType::ImageGather4,        ShaderInstructionFormat::VdataVaddr4StSsMimgDmask,       {""}},
	{Recompile_ImageGather4_Vdata4Vaddr3StSsMimgDmask,      ShaderInstructionType::ImageGather4C,       ShaderInstructionFormat::VdataVaddr4StSsMimgDmask,       {""}},
	{Recompile_ImageGather4_Vdata4Vaddr3StSsMimgDmask,      ShaderInstructionType::ImageGather4C,       ShaderInstructionFormat::VdataVaddr6StSsMimgDmask,       {""}},
	{Recompile_ImageSample_Vdata1Vaddr3StSsDmask1,         ShaderInstructionType::ImageSample,         ShaderInstructionFormat::Vdata1Vaddr3StSsDmask1,         {""}},
    {Recompile_ImageSample_Vdata1Vaddr3StSsDmask2,         ShaderInstructionType::ImageSample,         ShaderInstructionFormat::Vdata1Vaddr3StSsDmask2,         {""}},
    {Recompile_ImageSample_Vdata1Vaddr3StSsDmask4,         ShaderInstructionType::ImageSample,         ShaderInstructionFormat::Vdata1Vaddr3StSsDmask4,         {""}},
    {Recompile_ImageSample_Vdata1Vaddr3StSsDmask8,         ShaderInstructionType::ImageSample,         ShaderInstructionFormat::Vdata1Vaddr3StSsDmask8,         {""}},
    {Recompile_ImageSample_Vdata2Vaddr3StSsDmask3,         ShaderInstructionType::ImageSample,         ShaderInstructionFormat::Vdata2Vaddr3StSsDmask3,         {""}},
    {Recompile_ImageSample_Vdata2Vaddr3StSsDmask5,         ShaderInstructionType::ImageSample,         ShaderInstructionFormat::Vdata2Vaddr3StSsDmask5,         {""}},
    {Recompile_ImageSample_Vdata2Vaddr3StSsDmask9,         ShaderInstructionType::ImageSample,         ShaderInstructionFormat::Vdata2Vaddr3StSsDmask9,         {""}},
    {Recompile_ImageSample_Vdata2Vaddr3StSsDmaskA,         ShaderInstructionType::ImageSample,         ShaderInstructionFormat::Vdata2Vaddr3StSsDmaskA,         {""}},
    {Recompile_ImageSample_Vdata2Vaddr3StSsDmaskC,         ShaderInstructionType::ImageSample,         ShaderInstructionFormat::Vdata2Vaddr3StSsDmaskC,         {""}},
    {Recompile_ImageSample_Vdata3Vaddr3StSsDmask7,         ShaderInstructionType::ImageSample,         ShaderInstructionFormat::Vdata3Vaddr3StSsDmask7,         {""}},
    {Recompile_ImageSample_Vdata3Vaddr3StSsDmaskD,         ShaderInstructionType::ImageSample,         ShaderInstructionFormat::Vdata3Vaddr3StSsDmaskD,         {""}},
    {Recompile_ImageSample_Vdata3Vaddr3StSsDmaskB,         ShaderInstructionType::ImageSample,         ShaderInstructionFormat::Vdata3Vaddr3StSsDmaskB,         {""}},
	{Recompile_ImageSample_Vdata4Vaddr3StSsDmaskF,         ShaderInstructionType::ImageSample,         ShaderInstructionFormat::Vdata4Vaddr3StSsDmaskF,         {""}},
    {Recompile_ImageSample_VdataVaddr3StSsMimgDmask,       ShaderInstructionType::ImageSample,         ShaderInstructionFormat::VdataVaddr3StSsMimgDmask,       {""}},
	{Recompile_ImageSampleL_Vdata3Vaddr3StSsDmask7,        ShaderInstructionType::ImageSampleL,        ShaderInstructionFormat::Vdata3Vaddr3StSsDmask7,         {""}},
	{Recompile_ImageSampleL_VdataVaddrStSsMimgDmask,      ShaderInstructionType::ImageSampleL,        ShaderInstructionFormat::Vdata1Vaddr3StSsDmask1,         {""}},
	{Recompile_ImageSampleL_VdataVaddrStSsMimgDmask,      ShaderInstructionType::ImageSampleL,        ShaderInstructionFormat::VdataVaddr3StSsMimgDmask,       {""}},
	{Recompile_ImageSampleL_VdataVaddrStSsMimgDmask,      ShaderInstructionType::ImageSampleL,        ShaderInstructionFormat::VdataVaddr4StSsMimgDmask,       {""}},
	{Recompile_ImageSampleL_Vdata4Vaddr3StSsDmaskF,        ShaderInstructionType::ImageSampleL,        ShaderInstructionFormat::Vdata4Vaddr3StSsDmaskF,         {""}},
	{Recompile_ImageSampleL_Vdata3Vaddr3StSsDmask7,        ShaderInstructionType::ImageSampleL,        ShaderInstructionFormat::Vdata3Vaddr4StSsDmask7,         {""}},
	{Recompile_ImageSampleL_Vdata3Vaddr3StSsDmask7,        ShaderInstructionType::ImageSampleL,        ShaderInstructionFormat::Vdata3Vaddr4StSsDmaskB,         {""}},
	{Recompile_ImageSampleL_Vdata4Vaddr3StSsDmaskF,        ShaderInstructionType::ImageSampleL,        ShaderInstructionFormat::Vdata4Vaddr4StSsDmaskF,         {""}},
    {Recompile_ImageSampleLz_VdataVaddr3StSsMimgDmask,     ShaderInstructionType::ImageSampleLz,       ShaderInstructionFormat::VdataVaddr3StSsMimgDmask,       {""}},
    {Recompile_ImageSampleB_VdataVaddrStSsMimgDmask,      ShaderInstructionType::ImageSampleB,          ShaderInstructionFormat::VdataVaddr2StSsMimgDmask,       {""}},
    {Recompile_ImageSampleB_VdataVaddrStSsMimgDmask,      ShaderInstructionType::ImageSampleB,          ShaderInstructionFormat::VdataVaddr3StSsMimgDmask,       {""}},
    {Recompile_ImageSampleB_VdataVaddrStSsMimgDmask,      ShaderInstructionType::ImageSampleB,          ShaderInstructionFormat::VdataVaddr4StSsMimgDmask,       {""}},
	{Recompile_ImageSampleCd_VdataVaddr6StSsMimgDmask,   ShaderInstructionType::ImageSampleCd,       ShaderInstructionFormat::VdataVaddr6StSsMimgDmask,       {""}},
	{Recompile_ImageSampleD_VdataVaddr6StSsMimgDmask,    ShaderInstructionType::ImageSampleD,        ShaderInstructionFormat::VdataVaddr6StSsMimgDmask,       {""}},
    {Recompile_ImageSampleDrefLz_Vdata1Vaddr3StSsDmask1,  ShaderInstructionType::ImageSampleDrefLz,   ShaderInstructionFormat::Vdata1Vaddr2StSsDmask1,         {""}},
    {Recompile_ImageSampleDrefLz_Vdata1Vaddr3StSsDmask1,  ShaderInstructionType::ImageSampleDrefLz,   ShaderInstructionFormat::Vdata1Vaddr3StSsDmask1,         {""}},
    {Recompile_ImageSampleDrefLz_Vdata1Vaddr3StSsDmask1,  ShaderInstructionType::ImageSampleDrefLz,   ShaderInstructionFormat::Vdata1Vaddr4StSsDmask1,         {""}},

    {Recompile_ImageSampleLz_Vdata4Vaddr3StSsDmaskF,       ShaderInstructionType::ImageSampleLz,       ShaderInstructionFormat::Vdata4Vaddr3StSsDmaskF,         {""}},
    {Recompile_ImageSampleLzO_Vdata1Vaddr4StSsDmask1,      ShaderInstructionType::ImageSampleLzO,      ShaderInstructionFormat::Vdata1Vaddr4StSsDmask1,         {""}},
    {Recompile_ImageSampleLzO_Vdata3Vaddr4StSsDmask7,      ShaderInstructionType::ImageSampleLzO,      ShaderInstructionFormat::Vdata3Vaddr4StSsDmask7,         {""}},
    {Recompile_ImageSampleLzO_VdataVaddr4StSsMimgDmask,    ShaderInstructionType::ImageSampleLzO,      ShaderInstructionFormat::VdataVaddr4StSsMimgDmask,       {""}},
    {Recompile_ImageSampleLzO_Vdata1Vaddr4StSsDmask1,      ShaderInstructionType::ImageSampleO,        ShaderInstructionFormat::Vdata1Vaddr4StSsDmask1,         {""}},
    {Recompile_ImageSampleLzO_Vdata3Vaddr4StSsDmask7,      ShaderInstructionType::ImageSampleO,        ShaderInstructionFormat::Vdata3Vaddr4StSsDmask7,         {""}},
    {Recompile_ImageSampleLzO_VdataVaddr4StSsMimgDmask,    ShaderInstructionType::ImageSampleO,        ShaderInstructionFormat::VdataVaddr4StSsMimgDmask,       {""}},
    {Recompile_ImageStore_VdataVaddr3StDmask,              ShaderInstructionType::ImageStore,          ShaderInstructionFormat::VdataVaddr3StDmask,             {""}},
    {Recompile_ImageAtomic,                               ShaderInstructionType::ImageAtomicAdd,      ShaderInstructionFormat::Vdata1Vaddr2StVsrc2Dmask1,       {""}},
    {Recompile_ImageAtomic,                               ShaderInstructionType::ImageAtomicSwap,     ShaderInstructionFormat::Vdata1Vaddr2StVsrc2Dmask1,       {""}},
    {Recompile_ImageAtomic,                               ShaderInstructionType::ImageAtomicSub,     ShaderInstructionFormat::Vdata1Vaddr2StVsrc2Dmask1,       {""}},
    {Recompile_ImageAtomic,                               ShaderInstructionType::ImageAtomicSMin,    ShaderInstructionFormat::Vdata1Vaddr2StVsrc2Dmask1,       {""}},
    {Recompile_ImageAtomic,                               ShaderInstructionType::ImageAtomicUMin,    ShaderInstructionFormat::Vdata1Vaddr2StVsrc2Dmask1,       {""}},
    {Recompile_ImageAtomic,                               ShaderInstructionType::ImageAtomicSMax,    ShaderInstructionFormat::Vdata1Vaddr2StVsrc2Dmask1,       {""}},
    {Recompile_ImageAtomic,                               ShaderInstructionType::ImageAtomicUMax,    ShaderInstructionFormat::Vdata1Vaddr2StVsrc2Dmask1,       {""}},
    {Recompile_ImageAtomic,                               ShaderInstructionType::ImageAtomicAnd,     ShaderInstructionFormat::Vdata1Vaddr2StVsrc2Dmask1,       {""}},
    {Recompile_ImageAtomic,                               ShaderInstructionType::ImageAtomicOr,      ShaderInstructionFormat::Vdata1Vaddr2StVsrc2Dmask1,       {""}},
    {Recompile_ImageAtomic,                               ShaderInstructionType::ImageAtomicXor,     ShaderInstructionFormat::Vdata1Vaddr2StVsrc2Dmask1,       {""}},
	{Recompile_ImageStore_VdataVaddr3StDmask,              ShaderInstructionType::ImageStore,          ShaderInstructionFormat::Vdata4Vaddr3StDmaskF,           {""}},
    {Recompile_ImageStoreMip_Vdata4Vaddr4StDmaskF,         ShaderInstructionType::ImageStoreMip,       ShaderInstructionFormat::Vdata4Vaddr4StDmaskF,           {""}},
    {Recompile_ImageStoreMip_Vdata4Vaddr4StDmaskF,         ShaderInstructionType::ImageStoreMip,       ShaderInstructionFormat::VdataVaddr4StDmask,           {""}},

    {Recompile_SBufferLoadDword_SdstSvSoffset,             ShaderInstructionType::SBufferLoadDword,    ShaderInstructionFormat::SdstSvSoffset,                  {""}},
    {Recompile_SBufferLoadDwordx2_Sdst2SvSoffset,          ShaderInstructionType::SBufferLoadDwordx2,  ShaderInstructionFormat::Sdst2SvSoffset,                 {""}},
    {Recompile_SBufferLoadDwordx4_Sdst4SvSoffset,          ShaderInstructionType::SBufferLoadDwordx4,  ShaderInstructionFormat::Sdst4SvSoffset,                 {""}},
    {Recompile_SBufferLoadDwordx8_Sdst8SvSoffset,          ShaderInstructionType::SBufferLoadDwordx8,  ShaderInstructionFormat::Sdst8SvSoffset,                 {""}},
    {Recompile_SBufferLoadDwordx16_Sdst16SvSoffset,        ShaderInstructionType::SBufferLoadDwordx16, ShaderInstructionFormat::Sdst16SvSoffset,                {""}},

    {Recompile_SCbranch_XXX_Label,                         ShaderInstructionType::SCbranchExecz,       ShaderInstructionFormat::Label,                          {"%cc_u_<index> = OpLoad %uint %exec_lo\n%cc_lane_b_<index> = OpINotEqual %bool %cc_u_<index> %uint_0\n%cc_any_<index> = OpGroupNonUniformAny %bool %uint_3 %cc_lane_b_<index>",  "%cc_b_<index> = OpLogicalNot %bool %cc_any_<index>"}},
    {Recompile_SCbranch_XXX_Label,                         ShaderInstructionType::SCbranchExecnz,      ShaderInstructionFormat::Label,                          {"%cc_u_<index> = OpLoad %uint %exec_lo\n%cc_lane_b_<index> = OpINotEqual %bool %cc_u_<index> %uint_0\n%cc_any_<index> = OpGroupNonUniformAny %bool %uint_3 %cc_lane_b_<index>", "%cc_b_<index> = OpCopyObject %bool %cc_any_<index>"}},
    {Recompile_SCbranch_XXX_Label,                         ShaderInstructionType::SCbranchScc0,        ShaderInstructionFormat::Label,                          {"%cc_u_<index> = OpLoad %uint %scc",    "%cc_b_<index> = OpIEqual    %bool %cc_u_<index> %uint_0"}},
    {Recompile_SCbranch_XXX_Label,                         ShaderInstructionType::SCbranchScc1,        ShaderInstructionFormat::Label,                          {"%cc_u_<index> = OpLoad %uint %scc",    "%cc_b_<index> = OpIEqual    %bool %cc_u_<index> %uint_1"}},
    {Recompile_SCbranch_XXX_Label,                         ShaderInstructionType::SCbranchVccz,        ShaderInstructionFormat::Label,                          {"%cc_u_<index> = OpLoad %uint %vcc_lo\n%cc_lane_b_<index> = OpINotEqual %bool %cc_u_<index> %uint_0\n%cc_any_<index> = OpGroupNonUniformAny %bool %uint_3 %cc_lane_b_<index>", "%cc_b_<index> = OpLogicalNot %bool %cc_any_<index>"}},
    {Recompile_SCbranch_XXX_Label,                         ShaderInstructionType::SCbranchVccnz,       ShaderInstructionFormat::Label,                          {"%cc_u_<index> = OpLoad %uint %vcc_lo\n%cc_lane_b_<index> = OpINotEqual %bool %cc_u_<index> %uint_0\n%cc_any_<index> = OpGroupNonUniformAny %bool %uint_3 %cc_lane_b_<index>", "%cc_b_<index> = OpCopyObject %bool %cc_any_<index>"}},
    {Recompile_SBranch_Label,                              ShaderInstructionType::SBranch,             ShaderInstructionFormat::Label,                          {""}},

    {Recompile_SEndpgm_Empty,                              ShaderInstructionType::SEndpgm,             ShaderInstructionFormat::Empty,                          {""}},
    {Recompile_SSetpcB64_Saddr,                            ShaderInstructionType::SSetpcB64,           ShaderInstructionFormat::Saddr,                          {""}},

	{Recompile_SLoadDword_SdstSbaseSoffset,                ShaderInstructionType::SLoadDword,          ShaderInstructionFormat::SdstSbaseSoffset,               {""}},
	{Recompile_SLoadDwordx2_Sdst2Ssrc02Ssrc1,              ShaderInstructionType::SLoadDwordx2,        ShaderInstructionFormat::Sdst2Ssrc02Ssrc1,               {""}},
    {Recompile_SLoadDwordx4_Sdst4SbaseSoffset,             ShaderInstructionType::SLoadDwordx4,        ShaderInstructionFormat::Sdst4SbaseSoffset,              {""}},
    {Recompile_SLoadDwordx8_Sdst8SbaseSoffset,             ShaderInstructionType::SLoadDwordx8,        ShaderInstructionFormat::Sdst8SbaseSoffset,              {""}},
    {Recompile_ImageBvhIntersectRay_Vdata4BvhAddressSrsrc4, ShaderInstructionType::ImageBvhIntersectRay, ShaderInstructionFormat::Vdata4BvhAddressSrsrc4, {""}},
    {Recompile_SLoadDwordx16_Sdst16SbaseSoffset,           ShaderInstructionType::SLoadDwordx16,       ShaderInstructionFormat::Sdst16SbaseSoffset,             {""}},

    {Recompile_S_XXX_B64_Sdst2Ssrc02Ssrc12, ShaderInstructionType::SAndn2B64,   ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"%ta_<index> = OpNot %uint %t2_<index>",
                                                                                                                             "%tb_<index> = OpBitwiseAnd %uint %t0_<index> %ta_<index>",
                                                                                                                             "%tc_<index> = OpNot %uint %t3_<index>",
                                                                                                                             "%td_<index> = OpBitwiseAnd %uint %t1_<index> %tc_<index>"}, SccCheck::NonZero},
    {Recompile_S_XXX_B64_Sdst2Ssrc02Ssrc12, ShaderInstructionType::SOrn2B64,    ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"%ta_<index> = OpNot %uint %t2_<index>",
                                                                                                                             "%tb_<index> = OpBitwiseOr %uint %t0_<index> %ta_<index>",
                                                                                                                             "%tc_<index> = OpNot %uint %t3_<index>",
                                                                                                                             "%td_<index> = OpBitwiseOr %uint %t1_<index> %tc_<index>"}, SccCheck::NonZero},
    {Recompile_S_XXX_B64_Sdst2Ssrc02Ssrc12, ShaderInstructionType::SAndB64,     ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"%tb_<index> = OpBitwiseAnd %uint %t0_<index> %t2_<index>",
                                                                                                                             "%td_<index> = OpBitwiseAnd %uint %t1_<index> %t3_<index>"}, SccCheck::NonZero},
    {Recompile_S_XXX_B64_Sdst2Ssrc02Ssrc12, ShaderInstructionType::SNorB64,     ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"%ta_<index> = OpBitwiseOr %uint %t0_<index> %t2_<index>",
                                                                                                                             "%tb_<index> = OpNot %uint %ta_<index>",
                                                                                                                             "%tc_<index> = OpBitwiseOr %uint %t1_<index> %t3_<index>",
                                                                                                                             "%td_<index> = OpNot %uint %tc_<index>"}, SccCheck::NonZero},
    {Recompile_S_XXX_B64_Sdst2Ssrc02Ssrc12, ShaderInstructionType::SNandB64,    ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"%ta_<index> = OpBitwiseAnd %uint %t0_<index> %t2_<index>",
                                                                                                                             "%tb_<index> = OpNot %uint %ta_<index>",
                                                                                                                             "%tc_<index> = OpBitwiseAnd %uint %t1_<index> %t3_<index>",
                                                                                                                             "%td_<index> = OpNot %uint %tc_<index>"}, SccCheck::NonZero},
    {Recompile_S_XXX_B64_Sdst2Ssrc02Ssrc12, ShaderInstructionType::SXnorB64,    ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"%ta_<index> = OpBitwiseXor %uint %t0_<index> %t2_<index>",
                                                                                                                             "%tb_<index> = OpNot %uint %ta_<index>",
                                                                                                                             "%tc_<index> = OpBitwiseXor %uint %t1_<index> %t3_<index>",
                                                                                                                             "%td_<index> = OpNot %uint %tc_<index>"}, SccCheck::NonZero},
    {Recompile_S_XXX_B64_Sdst2Ssrc02Ssrc12, ShaderInstructionType::SOrB64,      ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"%tb_<index> = OpBitwiseOr %uint %t0_<index> %t2_<index>",
                                                                                                                             "%td_<index> = OpBitwiseOr %uint %t1_<index> %t3_<index>"}, SccCheck::NonZero},
    {Recompile_S_XXX_B64_Sdst2Ssrc02Ssrc12, ShaderInstructionType::SXorB64,     ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"%tb_<index> = OpBitwiseXor %uint %t0_<index> %t2_<index>",
                                                                                                                             "%td_<index> = OpBitwiseXor %uint %t1_<index> %t3_<index>"}, SccCheck::NonZero},
    {Recompile_S_XXX_B64_Sdst2Ssrc02Ssrc12, ShaderInstructionType::SCselectB64, ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"%ts_<index> = OpLoad %uint %scc",
                                                                                                                             "%tsb_<index> = OpINotEqual %bool %ts_<index> %uint_0",
                                                                                                                             "%tb_<index> = OpSelect %uint %tsb_<index> %t0_<index> %t2_<index>",
                                                                                                                             "%td_<index> = OpSelect %uint %tsb_<index> %t1_<index> %t3_<index>" }, SccCheck::None},
    {Recompile_S_XXX_B64_Sdst2Ssrc02Ssrc12, ShaderInstructionType::SCmovB64,    ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"%ts_<index> = OpLoad %uint %scc",
                                                                                                                             "%tsb_<index> = OpINotEqual %bool %ts_<index> %uint_0",
                                                                                                                             "%tb_<index> = OpSelect %uint %tsb_<index> %t0_<index> %t2_<index>",
                                                                                                                             "%td_<index> = OpSelect %uint %tsb_<index> %t1_<index> %t3_<index>" }, SccCheck::None},

    {Recompile_S_Bfe_U64_Sdst2Ssrc02Ssrc1,  ShaderInstructionType::SBfeU64,     ShaderInstructionFormat::Sdst2Ssrc02Ssrc1,  {"", ""} , SccCheck::NonZero},
    {Recompile_S_Bfe_I64_Sdst2Ssrc02Ssrc1,  ShaderInstructionType::SBfeI64,     ShaderInstructionFormat::Sdst2Ssrc02Ssrc1,  {"", ""} , SccCheck::NonZero},
    {Recompile_S_Bfm_B64_Sdst2Ssrc0Ssrc1,   ShaderInstructionType::SBfmB64,     ShaderInstructionFormat::SmaskVsrc0Vsrc1, {"", ""}, SccCheck::None},
    {Recompile_S_Bitreplicate_B64_B32_Sdst2Ssrc0, ShaderInstructionType::SBitreplicateB64B32, ShaderInstructionFormat::Sdst2Ssrc0, {""}, SccCheck::None},
    {Recompile_S_Quadmask_B32_SVdstSVsrc0, ShaderInstructionType::SQuadmaskB32, ShaderInstructionFormat::SVdstSVsrc0, {""}, SccCheck::NonZero},
    {Recompile_S_Quadmask_B64_Sdst2Ssrc02, ShaderInstructionType::SQuadmaskB64, ShaderInstructionFormat::Sdst2Ssrc02, {""}, SccCheck::NonZero},
    {Recompile_S_Lshl_B64_Sdst2Ssrc02Ssrc1, ShaderInstructionType::SLshlB64,    ShaderInstructionFormat::Sdst2Ssrc02Ssrc1,  {"", ""} , SccCheck::NonZero},
    {Recompile_S_Lshr_B64_Sdst2Ssrc02Ssrc1, ShaderInstructionType::SLshrB64,    ShaderInstructionFormat::Sdst2Ssrc02Ssrc1,  {"", ""} , SccCheck::NonZero},
    {Recompile_SAshrI64_Sdst2Ssrc02Ssrc1,   ShaderInstructionType::SAshrI64,     ShaderInstructionFormat::Sdst2Ssrc02Ssrc1,  {"", ""}},

    {Recompile_S_XXX_B32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::SAndB32,         ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t_<index> = OpBitwiseAnd %uint %t0_<index> %t1_<index>"}, SccCheck::NonZero},
    {Recompile_S_XXX_B32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::SBfmB32,         ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {bitfield_mask_b32}, SccCheck::None},
    {Recompile_S_XXX_B32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::SCselectB32,     ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t22_<index> = OpLoad %uint %scc", "%t2_<index> = OpINotEqual %bool %t22_<index> %uint_0", "%t_<index> = OpSelect %uint %t2_<index> %t0_<index> %t1_<index>"}, SccCheck::None},
    {Recompile_S_XXX_B32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::SCmovB32,        ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t22_<index> = OpLoad %uint %scc", "%t2_<index> = OpINotEqual %bool %t22_<index> %uint_0", "%t_<index> = OpSelect %uint %t2_<index> %t0_<index> %t1_<index>"}, SccCheck::None},
    {Recompile_S_XXX_B32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::SLshlB32,        ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%ts_<index> = OpBitwiseAnd %uint %t1_<index> %uint_31", "%t_<index> = OpShiftLeftLogical %uint %t0_<index> %ts_<index>"}, SccCheck::NonZero},
    {Recompile_S_XXX_B32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::SLshrB32,        ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%ts_<index> = OpBitwiseAnd %uint %t1_<index> %uint_31", "%t_<index> = OpShiftRightLogical %uint %t0_<index> %ts_<index>"}, SccCheck::NonZero},
    {Recompile_S_XXX_B32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::SOrB32,          ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t_<index> = OpBitwiseOr %uint %t0_<index> %t1_<index>"}, SccCheck::NonZero},
    {Recompile_S_XXX_B32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::SXorB32,         ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t_<index> = OpBitwiseXor %uint %t0_<index> %t1_<index>"}, SccCheck::NonZero},
    {Recompile_S_XXX_B32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::SAndn2B32,       ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%ta_<index> = OpNot %uint %t1_<index>", "%t_<index> = OpBitwiseAnd %uint %t0_<index> %ta_<index>"}, SccCheck::NonZero},
    {Recompile_S_XXX_B32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::SOrn2B32,        ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%ta_<index> = OpNot %uint %t1_<index>", "%t_<index> = OpBitwiseOr %uint %t0_<index> %ta_<index>"}, SccCheck::NonZero},
    {Recompile_S_XXX_B32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::SNandB32,        ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%ta_<index> = OpBitwiseAnd %uint %t0_<index> %t1_<index>", "%t_<index> = OpNot %uint %ta_<index>"}, SccCheck::NonZero},
    {Recompile_S_XXX_B32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::SNorB32,         ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%ta_<index> = OpBitwiseOr %uint %t0_<index> %t1_<index>", "%t_<index> = OpNot %uint %ta_<index>"}, SccCheck::NonZero},
    {Recompile_S_XXX_B32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::SXnorB32,        ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%ta_<index> = OpBitwiseXor %uint %t0_<index> %t1_<index>", "%t_<index> = OpNot %uint %ta_<index>"}, SccCheck::NonZero},
    {Recompile_S_XXX_B32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::SAshrI32,        ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%ts_<index> = OpBitwiseAnd %uint %t1_<index> %uint_31", "%t_<index> = OpShiftRightArithmetic %uint %t0_<index> %ts_<index>"}, SccCheck::NonZero},
    {Recompile_S_XXX_I32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::SMinI32,         ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t_<index> = OpExtInst %int %GLSL_std_450 SMin %t0_<index> %t1_<index>\n    %tsel_<index> = OpSLessThan %bool %t0_<index> %t1_<index>\n    %carry_<index> = OpSelect %uint %tsel_<index> %uint_1 %uint_0"}, SccCheck::CarryOut},
    {Recompile_S_XXX_I32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::SMaxI32,         ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t_<index> = OpExtInst %int %GLSL_std_450 SMax %t0_<index> %t1_<index>\n    %tsel_<index> = OpSGreaterThan %bool %t0_<index> %t1_<index>\n    %carry_<index> = OpSelect %uint %tsel_<index> %uint_1 %uint_0"}, SccCheck::CarryOut},
    {Recompile_S_XXX_U32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::SMinU32,         ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t_<index> = OpExtInst %uint %GLSL_std_450 UMin %t0_<index> %t1_<index>\n    %tsel_<index> = OpULessThan %bool %t0_<index> %t1_<index>\n    %carry_<index> = OpSelect %uint %tsel_<index> %uint_1 %uint_0"}, SccCheck::CarryOut},
    {Recompile_S_XXX_U32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::SMaxU32,         ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t_<index> = OpExtInst %uint %GLSL_std_450 UMax %t0_<index> %t1_<index>\n    %tsel_<index> = OpUGreaterThan %bool %t0_<index> %t1_<index>\n    %carry_<index> = OpSelect %uint %tsel_<index> %uint_1 %uint_0"}, SccCheck::CarryOut},
    {Recompile_S_XXX_I32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::SAddI32,         ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t_<index> = OpIAdd %int %t0_<index> %t1_<index>"}, SccCheck::OverflowAdd},
    {Recompile_S_XXX_I32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::SMulI32,         ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t_<index> = OpIMul %int %t0_<index> %t1_<index>"}, SccCheck::None},
    {Recompile_S_XXX_I32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::SAbsdiffI32,     ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%td_<index> = OpISub %int %t0_<index> %t1_<index>\n%tneg_<index> = OpSLessThan %bool %td_<index> %int_0\n%tn_<index> = OpSNegate %int %td_<index>\n%t_<index> = OpSelect %int %tneg_<index> %tn_<index> %td_<index>"}, SccCheck::NonZero},
    {Recompile_S_XXX_I32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::SSubI32,         ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t_<index> = OpISub %int %t0_<index> %t1_<index>"}, SccCheck::OverflowSub},
    {Recompile_S_XXX_U32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::SSubU32,         ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%ts_<index> = OpISubBorrow %ResTypeU %t0_<index> %t1_<index>", "%t_<index> = OpCompositeExtract %uint %ts_<index> 0", "%carry_<index> = OpCompositeExtract %uint %ts_<index> 1"}, SccCheck::CarryOut},
    {Recompile_S_XXX_U32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::SAddcU32,        ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%tscc_<index> = OpLoad %uint %scc", "%ts_<index> = OpFunctionCall %v2uint %addc %t0_<index> %t1_<index> %tscc_<index>", "%t_<index> = OpCompositeExtract %uint %ts_<index> 0", "%carry_<index> = OpCompositeExtract %uint %ts_<index> 1"}, SccCheck::CarryOut},
    {Recompile_SSubbU32_SVdstSVsrc0SVsrc1,  ShaderInstructionType::SSubbU32,      ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {""}},
    {Recompile_S_XXX_U32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::SAddU32,         ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%ts_<index> = OpIAddCarry %ResTypeU %t0_<index> %t1_<index>", "%t_<index> = OpCompositeExtract %uint %ts_<index> 0", "%carry_<index> = OpCompositeExtract %uint %ts_<index> 1"}, SccCheck::CarryOut},
    {RecompileBitfieldExtract32,                ShaderInstructionType::SBfeU32,         ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%to_<index> = OpBitFieldUExtract %uint %t1_<index> %uint_0  %uint_5", "%ts_<index> = OpBitFieldUExtract %uint %t1_<index> %uint_16 %uint_7", bitfield_extract_limit_b32, "%t_<index> = OpBitFieldUExtract %uint %t0_<index> %to_<index> %tbfe_count_<index>"}, SccCheck::NonZero},
	// s_bfe_i32: signed form of s_bfe_u32 (same S1[4:0] offset and S1[22:16] width).
	{RecompileBitfieldExtract32, ShaderInstructionType::SBfeI32, ShaderInstructionFormat::SVdstSVsrc0SVsrc1,
	 {"%to_<index> = OpBitFieldUExtract %uint %t1_<index> %uint_0  %uint_5", "%ts_<index> = OpBitFieldUExtract %uint %t1_<index> %uint_16 %uint_7",
	  bitfield_extract_limit_b32,
	  "%ti0_<index> = OpBitcast %int %t0_<index>\n"
	  "%tr_<index> = OpBitFieldSExtract %int %ti0_<index> %to_<index> %tbfe_count_<index>\n"
	  "%t_<index> = OpBitcast %uint %tr_<index>"},
	 SccCheck::NonZero},
    {Recompile_S_XXX_U32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::SLshl4AddU32,    ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%ts_<index> = OpFunctionCall %v2uint %lshl_add %t0_<index> %t1_<index> %uint_4", "%t_<index> = OpCompositeExtract %uint %ts_<index> 0", "%carry_<index> = OpCompositeExtract %uint %ts_<index> 1"}, SccCheck::CarryOut},
    {Recompile_S_XXX_U32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::SLshl1AddU32,    ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%ts_<index> = OpFunctionCall %v2uint %lshl_add %t0_<index> %t1_<index> %uint_1", "%t_<index> = OpCompositeExtract %uint %ts_<index> 0", "%carry_<index> = OpCompositeExtract %uint %ts_<index> 1"}, SccCheck::CarryOut},
    {Recompile_S_XXX_U32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::SLshl2AddU32,    ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%ts_<index> = OpFunctionCall %v2uint %lshl_add %t0_<index> %t1_<index> %uint_2", "%t_<index> = OpCompositeExtract %uint %ts_<index> 0", "%carry_<index> = OpCompositeExtract %uint %ts_<index> 1"}, SccCheck::CarryOut},
    {Recompile_S_XXX_U32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::SLshl3AddU32,    ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%ts_<index> = OpFunctionCall %v2uint %lshl_add %t0_<index> %t1_<index> %uint_3", "%t_<index> = OpCompositeExtract %uint %ts_<index> 0", "%carry_<index> = OpCompositeExtract %uint %ts_<index> 1"}, SccCheck::CarryOut},
    {Recompile_S_XXX_U32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::SMulHiU32,       ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t_<index> = OpFunctionCall %uint %mul_hi_uint %t0_<index> %t1_<index>"}, SccCheck::None},
    {Recompile_V_XXX_B32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::VAndB32,         ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t_<index> = OpBitwiseAnd %uint %t0_<index> %t1_<index>"}},
    {Recompile_V_XXX_B32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::VAddI32,         ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t_<index> = OpIAdd %uint %t0_<index> %t1_<index>"}},
    {Recompile_V_XXX_B32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::VSubI32,         ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t_<index> = OpISub %uint %t0_<index> %t1_<index>"}},
    {Recompile_V_XXX_B32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::VSubrevI32,      ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t_<index> = OpISub %uint %t1_<index> %t0_<index>"}},
    {Recompile_V_XXX_B32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::VBcntU32B32,     ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%tb_<index> = OpBitCount %int %t0_<index>", "%tbu_<index> = OpBitcast %uint %tb_<index>", "%t_<index> = OpIAdd %uint %tbu_<index> %t1_<index>"}},
    // v_bcnt_i32_b32: broadcast the sign bit, xor (bits differing from the
    // sign), popcount, then accumulate src1.
    {Recompile_V_XXX_B32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::VBfmB32,         ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {bitfield_mask_b32}},
    {Recompile_V_XXX_B32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::VLshlB32,        ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%ts_<index> = OpBitwiseAnd %uint %t1_<index> %uint_31", "%t_<index> = OpShiftLeftLogical %uint %t0_<index> %ts_<index>"}},
    {Recompile_V_XXX_B32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::VLshlrevB32,     ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%ts_<index> = OpBitwiseAnd %uint %t0_<index> %uint_31", "%t_<index> = OpShiftLeftLogical %uint %t1_<index> %ts_<index>"}},
    {Recompile_V_XXX_B32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::VLshrB32,        ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%ts_<index> = OpBitwiseAnd %uint %t1_<index> %uint_31", "%t_<index> = OpShiftRightLogical %uint %t0_<index> %ts_<index>"}},
    {Recompile_V_XXX_B32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::VLshrrevB32,     ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%ts_<index> = OpBitwiseAnd %uint %t0_<index> %uint_31", "%t_<index> = OpShiftRightLogical %uint %t1_<index> %ts_<index>"}},
    {Recompile_V_XXX_B32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::VMulHiU32,       ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t_<index> = OpFunctionCall %uint %mul_hi_uint %t0_<index> %t1_<index>"}},
    {Recompile_V_XXX_B32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::VMulLoU32,       ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t_<index> = OpFunctionCall %uint %mul_lo_uint %t0_<index> %t1_<index>"}},
    {Recompile_V_XXX_B32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::VMulU32U24,      ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%tu0_<index> = OpBitwiseAnd %uint %t0_<index> %uint_0x00ffffff", "%tu1_<index> = OpBitwiseAnd %uint %t1_<index> %uint_0x00ffffff", "%t_<index> = OpFunctionCall %uint %mul_lo_uint %tu0_<index> %tu1_<index>"}},
    {Recompile_V_XXX_B32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::VMulI32I24,      ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%ts0_<index> = OpBitFieldSExtract %uint %t0_<index> %uint_0 %uint_24", "%ts1_<index> = OpBitFieldSExtract %uint %t1_<index> %uint_0 %uint_24", "%t_<index> = OpFunctionCall %uint %mul_lo_uint %ts0_<index> %ts1_<index>"}},
    {Recompile_V_XXX_B32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::VMinU32,          ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t_<index> = OpExtInst %uint %GLSL_std_450 UMin %t0_<index> %t1_<index>"}},
	{Recompile_V_XXX_B32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::VMaxU32,          ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t_<index> = OpExtInst %uint %GLSL_std_450 UMax %t0_<index> %t1_<index>"}},
    {Recompile_V_XXX_B32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::VOrB32,          ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t_<index> = OpBitwiseOr %uint %t0_<index> %t1_<index>"}},
    {Recompile_V_XXX_B32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::VXnorB32,        ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%tx_<index> = OpBitwiseXor %uint %t0_<index> %t1_<index>", "%t_<index> = OpNot %uint %tx_<index>"}},
    {Recompile_V_XXX_B32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::VXorB32,         ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t_<index> = OpBitwiseXor %uint %t0_<index> %t1_<index>"}},
    {Recompile_V_XXX_F32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::VAddF32,         ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t_<index> = OpFAdd %float %t0_<index> %t1_<index>"}},
    {Recompile_V_XXX_F32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::VMacF32,         ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t_<index> = OpExtInst %float %GLSL_std_450 Fma %t0_<index> %t1_<index> %tdst_<index>"}},
    {Recompile_VMinMaxF32_SVdstSVsrc0SVsrc1,      ShaderInstructionType::VMaxF32,         ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"FMax"}},
    {Recompile_VMinMaxF32_SVdstSVsrc0SVsrc1,      ShaderInstructionType::VMinF32,         ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"FMin"}},
    {Recompile_V_XXX_F32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::VMulF32,         ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t_<index> = OpFMul %float %t0_<index> %t1_<index>"}},
    {Recompile_V_XXX_F32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::VSubF32,         ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t_<index> = OpFSub %float %t0_<index> %t1_<index>"}},
    {Recompile_VF16_XXX_VdstVsrc0Vsrc1,            ShaderInstructionType::VAddF16,         ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t_<index> = OpFAdd %float %hf0_<index> %hf1_<index>"}},
    {Recompile_VF16_XXX_VdstVsrc0Vsrc1,            ShaderInstructionType::VSubF16,         ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t_<index> = OpFSub %float %hf0_<index> %hf1_<index>"}},
    {Recompile_VF16_XXX_VdstVsrc0Vsrc1,            ShaderInstructionType::VSubrevF16,      ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t_<index> = OpFSub %float %hf1_<index> %hf0_<index>"}},
    {Recompile_VF16_XXX_VdstVsrc0Vsrc1,            ShaderInstructionType::VMulF16,         ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t_<index> = OpFMul %float %hf0_<index> %hf1_<index>"}},
    // The shared half helper owns the ISA's NaN/signed-zero selection.
    {Recompile_VF16_XXX_VdstVsrc0Vsrc1,            ShaderInstructionType::VMaxF16,         ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {""}},
    {Recompile_VF16_XXX_VdstVsrc0Vsrc1,            ShaderInstructionType::VMinF16,         ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {""}},
    {Recompile_V_XXX_F32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::VSubrevF32,      ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t_<index> = OpFSub %float %t1_<index> %t0_<index>"}},
    // v_ldexp_f32: src1 is a signed integer exponent; the dedicated emitter
    // loads it as %int because GLSL.std.450 Ldexp rejects a float 'exp'.
    {Recompile_VLdexpF32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::VLdexpF32,       ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {""}},
    {Recompile_V_XXX_I32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::VAshrI32,        ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%ts_<index> = OpBitwiseAnd %int %t1_<index> %int_31", "%t_<index> = OpShiftRightArithmetic %int %t0_<index> %ts_<index>"}},
    {Recompile_V_XXX_I32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::VAshrrevI32,     ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%ts_<index> = OpBitwiseAnd %int %t0_<index> %int_31", "%t_<index> = OpShiftRightArithmetic %int %t1_<index> %ts_<index>"}},
	{Recompile_V_XXX_I32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::VMulHiI32,       ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t_<index> = OpFunctionCall %int %mul_hi_int %t0_<index> %t1_<index>"}},
    {Recompile_V_XXX_I32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::VMulLoI32,       ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t_<index> = OpFunctionCall %int %mul_lo_int %t0_<index> %t1_<index>"}},
	{Recompile_V_XXX_I32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::VMinI32,         ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t_<index> = OpExtInst %int %GLSL_std_450 SMin %t0_<index> %t1_<index>"}},
	{Recompile_V_XXX_I32_SVdstSVsrc0SVsrc1,       ShaderInstructionType::VMaxI32,         ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {"%t_<index> = OpExtInst %int %GLSL_std_450 SMax %t0_<index> %t1_<index>"}},
    {Recompile_VCvtPkrtzF16F32_SVdstSVsrc0SVsrc1, ShaderInstructionType::VCvtPkrtzF16F32, ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {""}},
    {Recompile_VMbcntHiU32B32_SVdstSVsrc0SVsrc1,  ShaderInstructionType::VMbcntHiU32B32,  ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {""}},
    {Recompile_VMbcntLoU32B32_SVdstSVsrc0SVsrc1,  ShaderInstructionType::VMbcntLoU32B32,  ShaderInstructionFormat::SVdstSVsrc0SVsrc1,  {""}},


    {Recompile_SMovB32_SVdstSVsrc0,            ShaderInstructionType::SMovB32,             ShaderInstructionFormat::SVdstSVsrc0, {""}},
    {Recompile_SMovB32_SVdstSVsrc0,            ShaderInstructionType::SMovkI32,            ShaderInstructionFormat::SVdstSVsrc0, {""}},
    {Recompile_SMulkI32_SVdstSVsrc0,           ShaderInstructionType::SMulkI32,            ShaderInstructionFormat::SVdstSVsrc0, {""}},
    {Recompile_V_XXX_B32_SVdstSVsrc0,          ShaderInstructionType::VBfrevB32,           ShaderInstructionFormat::SVdstSVsrc0, {"%t_<index> = OpBitReverse %uint %t0_<index>"}},
    // FindILsb of a zero word is -1, the no-ones result of V_FFBL_B32.
    {Recompile_V_XXX_B32_SVdstSVsrc0,          ShaderInstructionType::VFfblB32,            ShaderInstructionFormat::SVdstSVsrc0, {"%t_<index> = OpExtInst %uint %GLSL_std_450 FindILsb %t0_<index>"}},
    // V_FFBH_U32 counts the zeros above the first one from the MSB: 31 - FindUMsb, and -1 for a zero word.
    {Recompile_V_XXX_B32_SVdstSVsrc0,          ShaderInstructionType::VFfbhU32,            ShaderInstructionFormat::SVdstSVsrc0, {"%ffbh_msb_<index> = OpExtInst %uint %GLSL_std_450 FindUMsb %t0_<index>\n%ffbh_count_<index> = OpISub %uint %uint_31 %ffbh_msb_<index>\n%ffbh_zero_<index> = OpIEqual %bool %t0_<index> %uint_0\n%t_<index> = OpSelect %uint %ffbh_zero_<index> %uint_0xffffffff %ffbh_count_<index>"}},
    // V_FFBH_I32 counts the bits below the sign that equal it: 31 - FindSMsb, and -1 when every bit does.
    {Recompile_V_XXX_B32_SVdstSVsrc0,          ShaderInstructionType::VFfbhI32,            ShaderInstructionFormat::SVdstSVsrc0, {"%ffbh_signed_<index> = OpBitcast %int %t0_<index>\n%ffbh_smsb_<index> = OpExtInst %int %GLSL_std_450 FindSMsb %ffbh_signed_<index>\n%ffbh_msb_<index> = OpBitcast %uint %ffbh_smsb_<index>\n%ffbh_count_<index> = OpISub %uint %uint_31 %ffbh_msb_<index>\n%ffbh_none_<index> = OpIEqual %bool %ffbh_msb_<index> %uint_0xffffffff\n%t_<index> = OpSelect %uint %ffbh_none_<index> %uint_0xffffffff %ffbh_count_<index>"}},
    {Recompile_V_XXX_B32_SVdstSVsrc0,          ShaderInstructionType::VNotB32,             ShaderInstructionFormat::SVdstSVsrc0, {"%t_<index> = OpNot %uint %t0_<index>"}},
    {Recompile_V_XXX_F32_SVdstSVsrc0,          ShaderInstructionType::VCeilF32,            ShaderInstructionFormat::SVdstSVsrc0, {"%t_<index> = OpExtInst %float %GLSL_std_450 Ceil %t0_<index>"}},
    {Recompile_V_XXX_F32_SVdstSVsrc0,          ShaderInstructionType::VCosF32,             ShaderInstructionFormat::SVdstSVsrc0, {V_COS_F32_TURNS}},
    {Recompile_V_XXX_F32_SVdstSVsrc0,          ShaderInstructionType::VExpF32,             ShaderInstructionFormat::SVdstSVsrc0, {"%t_<index> = OpExtInst %float %GLSL_std_450 Exp2 %t0_<index>"}},
    {Recompile_V_XXX_F32_SVdstSVsrc0,          ShaderInstructionType::VFloorF32,           ShaderInstructionFormat::SVdstSVsrc0, {"%t_<index> = OpExtInst %float %GLSL_std_450 Floor %t0_<index>"}},
    {Recompile_V_XXX_F32_SVdstSVsrc0,          ShaderInstructionType::VFractF32,           ShaderInstructionFormat::SVdstSVsrc0, {"%t_<index> = OpExtInst %float %GLSL_std_450 Fract %t0_<index>"}},
    {Recompile_V_XXX_F32_SVdstSVsrc0,          ShaderInstructionType::VLogF32,             ShaderInstructionFormat::SVdstSVsrc0, {"%t_log2_<index> = OpExtInst %float %GLSL_std_450 Log2 %t0_<index>\n%t_zero_<index> = OpFOrdEqual %bool %t0_<index> %float_0_000000\n%t_ninf_<index> = OpBitcast %float %uint_0xff800000\n%t_<index> = OpSelect %float %t_zero_<index> %t_ninf_<index> %t_log2_<index>"}},
    {Recompile_V_XXX_F32_SVdstSVsrc0,          ShaderInstructionType::VRcpF32,             ShaderInstructionFormat::SVdstSVsrc0, {"%t_<index> = OpFDiv %float %float_1_000000 %t0_<index>"}},
    {Recompile_V_XXX_F32_SVdstSVsrc0,          ShaderInstructionType::VRndneF32,           ShaderInstructionFormat::SVdstSVsrc0, {"%t_<index> = OpExtInst %float %GLSL_std_450 RoundEven %t0_<index>"}},
    {Recompile_V_XXX_F32_SVdstSVsrc0,          ShaderInstructionType::VRsqF32,             ShaderInstructionFormat::SVdstSVsrc0, {"%t_<index> = OpExtInst %float %GLSL_std_450 InverseSqrt %t0_<index>"}},
    {Recompile_V_XXX_F32_SVdstSVsrc0,          ShaderInstructionType::VSinF32,             ShaderInstructionFormat::SVdstSVsrc0, {V_SIN_F32_TURNS}},
    {Recompile_V_XXX_F32_SVdstSVsrc0,          ShaderInstructionType::VSqrtF32,            ShaderInstructionFormat::SVdstSVsrc0, {"%t_<index> = OpExtInst %float %GLSL_std_450 Sqrt %t0_<index>"}},
    {Recompile_V_XXX_F32_SVdstSVsrc0,          ShaderInstructionType::VTruncF32,           ShaderInstructionFormat::SVdstSVsrc0, {"%t_<index> = OpExtInst %float %GLSL_std_450 Trunc %t0_<index>"}},
    {Recompile_VCvtF32ToInteger_SVdstSVsrc0,   ShaderInstructionType::VCvtU32F32,          ShaderInstructionFormat::SVdstSVsrc0, {"U32"}},
    {Recompile_VCvtF32ToInteger_SVdstSVsrc0,   ShaderInstructionType::VCvtI32F32,          ShaderInstructionFormat::SVdstSVsrc0, {"I32"}},
    {Recompile_VCvt_XXX_F32_SVdstSVsrc0,       ShaderInstructionType::VCvtFlrI32F32,       ShaderInstructionFormat::SVdstSVsrc0, {""}},
    {Recompile_VCvt_XXX_F32_SVdstSVsrc0,       ShaderInstructionType::VCvtRpiI32F32,       ShaderInstructionFormat::SVdstSVsrc0, {""}},
    {Recompile_VCvtOffF32I4_SVdstSVsrc0,        ShaderInstructionType::VCvtOffF32I4,       ShaderInstructionFormat::SVdstSVsrc0, {""}},
    {Recompile_VCvtF16F32_SVdstSVsrc0,         ShaderInstructionType::VCvtF32F16,          ShaderInstructionFormat::SVdstSVsrc0, {""}},
    {Recompile_VCvtF32_XXX_SVdstSVsrc0,        ShaderInstructionType::VCvtF32I32,          ShaderInstructionFormat::SVdstSVsrc0, {"%ti_<index> = OpBitcast %int %t0_<index>", "%t_<index> = OpConvertSToF %float %ti_<index>"}},
    {Recompile_VCvtF32_XXX_SVdstSVsrc0,        ShaderInstructionType::VCvtF32U32,          ShaderInstructionFormat::SVdstSVsrc0, {"%t_<index> = OpConvertUToF %float %t0_<index>"}},
    {Recompile_VCvtF32_XXX_SVdstSVsrc0,        ShaderInstructionType::VCvtF32Ubyte0,       ShaderInstructionFormat::SVdstSVsrc0, {"%tb_<index> = OpBitFieldUExtract %uint %t0_<index> %uint_0 %uint_8", "%t_<index> = OpConvertUToF %float %tb_<index>"}},
    {Recompile_VCvtF32_XXX_SVdstSVsrc0,        ShaderInstructionType::VCvtF32Ubyte1,       ShaderInstructionFormat::SVdstSVsrc0, {"%tb_<index> = OpBitFieldUExtract %uint %t0_<index> %uint_8 %uint_8", "%t_<index> = OpConvertUToF %float %tb_<index>"}},
    {Recompile_VCvtF32_XXX_SVdstSVsrc0,        ShaderInstructionType::VCvtF32Ubyte2,       ShaderInstructionFormat::SVdstSVsrc0, {"%tb_<index> = OpBitFieldUExtract %uint %t0_<index> %uint_16 %uint_8", "%t_<index> = OpConvertUToF %float %tb_<index>"}},
    {Recompile_VCvtF32_XXX_SVdstSVsrc0,        ShaderInstructionType::VCvtF32Ubyte3,       ShaderInstructionFormat::SVdstSVsrc0, {"%tb_<index> = OpBitFieldUExtract %uint %t0_<index> %uint_24 %uint_8", "%t_<index> = OpConvertUToF %float %tb_<index>"}},
    {Recompile_VCvtF32F64_SVdstSVsrc0,         ShaderInstructionType::VCvtF32F64,          ShaderInstructionFormat::SVdstSVsrc0, {""}},
    {Recompile_VCvtF64F32_SVdst2SVsrc0,        ShaderInstructionType::VCvtF64F32,          ShaderInstructionFormat::SVdstSVsrc0, {""}},
    {Recompile_VCvtI32F64_SVdstSVsrc0,         ShaderInstructionType::VCvtI32F64,          ShaderInstructionFormat::SVdstSVsrc0, {""}},
    {Recompile_VCvtF64I32_SVdst2SVsrc0,        ShaderInstructionType::VCvtF64I32,          ShaderInstructionFormat::SVdstSVsrc0, {""}},
    {Recompile_VCvtF16F32_SVdstSVsrc0,         ShaderInstructionType::VCvtF16F32,          ShaderInstructionFormat::SVdstSVsrc0, {""}},
    {Recompile_VF16_Unary_SVdstSVsrc0,         ShaderInstructionType::VTruncF16,          ShaderInstructionFormat::SVdstSVsrc0, {"%t_<index> = OpExtInst %float %GLSL_std_450 Trunc %h0_<index>"}},
    {Recompile_VF16_Unary_SVdstSVsrc0,         ShaderInstructionType::VCeilF16,           ShaderInstructionFormat::SVdstSVsrc0, {"%t_<index> = OpExtInst %float %GLSL_std_450 Ceil %h0_<index>"}},
    {Recompile_VF16_Unary_SVdstSVsrc0,         ShaderInstructionType::VFloorF16,          ShaderInstructionFormat::SVdstSVsrc0, {"%t_<index> = OpExtInst %float %GLSL_std_450 Floor %h0_<index>"}},
    {Recompile_VF16_Unary_SVdstSVsrc0,         ShaderInstructionType::VRndneF16,          ShaderInstructionFormat::SVdstSVsrc0, {"%t_<index> = OpExtInst %float %GLSL_std_450 RoundEven %h0_<index>"}},
    {Recompile_VF16_Unary_SVdstSVsrc0,         ShaderInstructionType::VSqrtF16,           ShaderInstructionFormat::SVdstSVsrc0, {"%t_<index> = OpExtInst %float %GLSL_std_450 Sqrt %h0_<index>"}},
    {Recompile_VF16_Unary_SVdstSVsrc0,         ShaderInstructionType::VRcpF16,            ShaderInstructionFormat::SVdstSVsrc0, {"%t_<index> = OpFDiv %float %<float_one> %h0_<index>"}},
    {Recompile_VF16_Unary_SVdstSVsrc0,         ShaderInstructionType::VRsqF16,            ShaderInstructionFormat::SVdstSVsrc0, {"%t_<index> = OpExtInst %float %GLSL_std_450 InverseSqrt %h0_<index>"}},
    // Trig reduces turns before converting to radians and fixes quadrant axes.
    {Recompile_VF16_Unary_SVdstSVsrc0,         ShaderInstructionType::VSinF16,            ShaderInstructionFormat::SVdstSVsrc0, {""}},
    {Recompile_VF16_Unary_SVdstSVsrc0,         ShaderInstructionType::VCosF16,            ShaderInstructionFormat::SVdstSVsrc0, {""}},
    {Recompile_VF16_Unary_SVdstSVsrc0,         ShaderInstructionType::VExpF16,            ShaderInstructionFormat::SVdstSVsrc0, {"%t_<index> = OpExtInst %float %GLSL_std_450 Exp2 %h0_<index>"}},
    {Recompile_VF16_Unary_SVdstSVsrc0,         ShaderInstructionType::VLogF16,            ShaderInstructionFormat::SVdstSVsrc0, {"%t_<index> = OpExtInst %float %GLSL_std_450 Log2 %h0_<index>"}},
    {Recompile_VCvtF16I16_SVdstSVsrc0,         ShaderInstructionType::VCvtF16I16,         ShaderInstructionFormat::SVdstSVsrc0, {""}},
    {Recompile_VCvtF16U16_SVdstSVsrc0,         ShaderInstructionType::VCvtF16U16,         ShaderInstructionFormat::SVdstSVsrc0, {""}},
    {Recompile_VCvtI16F16_SVdstSVsrc0,         ShaderInstructionType::VCvtI16F16,         ShaderInstructionFormat::SVdstSVsrc0, {""}},
    {Recompile_VCvtU16F16_SVdstSVsrc0,         ShaderInstructionType::VCvtU16F16,         ShaderInstructionFormat::SVdstSVsrc0, {""}},
    {Recompile_VCvtPkU16U32_SVdstSVsrc0SVsrc1, ShaderInstructionType::VCvtPkU16U32,       ShaderInstructionFormat::SVdstSVsrc0SVsrc1, {""}},
    {Recompile_VCvtPkI16I32_SVdstSVsrc0SVsrc1, ShaderInstructionType::VCvtPkI16I32,       ShaderInstructionFormat::SVdstSVsrc0SVsrc1, {""}},
    {Recompile_VCvtPknormU16F32_SVdstSVsrc0SVsrc1, ShaderInstructionType::VCvtPknormU16F32, ShaderInstructionFormat::SVdstSVsrc0SVsrc1, {""}},
    {Recompile_VCvtPknormI16F32_SVdstSVsrc0SVsrc1, ShaderInstructionType::VCvtPknormI16F32, ShaderInstructionFormat::SVdstSVsrc0SVsrc1, {""}},
    {Recompile_VCvtU32F64_SVdstSVsrc0,         ShaderInstructionType::VCvtU32F64,          ShaderInstructionFormat::SVdstSVsrc0, {""}},
    {Recompile_VCvtF64U32_SVdst2SVsrc0,        ShaderInstructionType::VCvtF64U32,          ShaderInstructionFormat::SVdstSVsrc0, {""}},
    {Recompile_VF64_Unary_SVdst2SVsrc0,        ShaderInstructionType::VTruncF64,          ShaderInstructionFormat::SVdstSVsrc0, {"%t_<index> = OpExtInst %double %GLSL_std_450 Trunc %d0_<index>"}},
    {Recompile_VF64_Unary_SVdst2SVsrc0,        ShaderInstructionType::VCeilF64,           ShaderInstructionFormat::SVdstSVsrc0, {"%t_<index> = OpExtInst %double %GLSL_std_450 Ceil %d0_<index>"}},
    {Recompile_VF64_Unary_SVdst2SVsrc0,        ShaderInstructionType::VFloorF64,          ShaderInstructionFormat::SVdstSVsrc0, {"%t_<index> = OpExtInst %double %GLSL_std_450 Floor %d0_<index>"}},
    {Recompile_VF64_Unary_SVdst2SVsrc0,        ShaderInstructionType::VRndneF64,          ShaderInstructionFormat::SVdstSVsrc0, {"%t_<index> = OpExtInst %double %GLSL_std_450 RoundEven %d0_<index>"}},
    {Recompile_VF64_Unary_SVdst2SVsrc0,        ShaderInstructionType::VRsqF64,            ShaderInstructionFormat::SVdstSVsrc0, {"%t_<index> = OpExtInst %double %GLSL_std_450 InverseSqrt %d0_<index>"}},
    {Recompile_VF64_Unary_SVdst2SVsrc0,        ShaderInstructionType::VSqrtF64,           ShaderInstructionFormat::SVdstSVsrc0, {"%t_<index> = OpExtInst %double %GLSL_std_450 Sqrt %d0_<index>"}},
    {Recompile_VFractF64_SVdst2SVsrc0,         ShaderInstructionType::VFractF64,          ShaderInstructionFormat::SVdstSVsrc0, {""}},
    {Recompile_VMovB32_SVdstSVsrc0,            ShaderInstructionType::VMovB32,             ShaderInstructionFormat::SVdstSVsrc0, {""}},
    {Recompile_VMovrelsB32_SVdstSVsrc0,        ShaderInstructionType::VMovrelsB32,         ShaderInstructionFormat::SVdstSVsrc0, {""}},
    {Recompile_VMovrelsB32_SVdstSVsrc0,        ShaderInstructionType::VMovrelsB32,         ShaderInstructionFormat::SVdstSVsrc0SVsrc1, {""}},
    {Recompile_VMovreldB32_SVdstSVsrc0,        ShaderInstructionType::VMovreldB32,         ShaderInstructionFormat::SVdstSVsrc0, {""}},
    {Recompile_VMovreldB32_SVdstSVsrc0,        ShaderInstructionType::VMovreldB32,         ShaderInstructionFormat::SVdstSVsrc0SVsrc1, {""}},
    {Recompile_VMovrelsdB32_SVdstSVsrc0,       ShaderInstructionType::VMovrelsdB32,        ShaderInstructionFormat::SVdstSVsrc0, {""}},
    {Recompile_VReadfirstlaneB32_SVdstSVsrc0,  ShaderInstructionType::VReadfirstlaneB32,   ShaderInstructionFormat::SVdstSVsrc0, {""}},
    {Recompile_VReadlaneB32_SVdstSVsrc0SVsrc1,  ShaderInstructionType::VReadlaneB32,      ShaderInstructionFormat::SVdstSVsrc0SVsrc1, {""}},
    {Recompile_VWritelaneB32_SVdstSVsrc0SVsrc1, ShaderInstructionType::VWritelaneB32,     ShaderInstructionFormat::SVdstSVsrc0SVsrc1, {""}},
    {Recompile_VPermlane16B32_VdstVsrc0Vsrc1Vsrc2,  ShaderInstructionType::VPermlane16B32,    ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2, {""}},
    {Recompile_VPermlanex16B32_VdstVsrc0Vsrc1Vsrc2, ShaderInstructionType::VPermlanex16B32,   ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2, {""}},
    {Recompile_VNop,                           ShaderInstructionType::VNop,                ShaderInstructionFormat::Empty,       {""}},

    {Recompile_SSaveexecB32_SVdstSVsrc0,       ShaderInstructionType::SAndSaveexecB32, ShaderInstructionFormat::SVdstSVsrc0, {"%saveexec_new_<index> = OpBitwiseAnd %uint %saveexec_source_<index> %saveexec_old_<index>"}},
    {Recompile_SSaveexecB32_SVdstSVsrc0,       ShaderInstructionType::SOrSaveexecB32, ShaderInstructionFormat::SVdstSVsrc0, {"%saveexec_new_<index> = OpBitwiseOr %uint %saveexec_source_<index> %saveexec_old_<index>"}},
    {Recompile_SSaveexecB32_SVdstSVsrc0,       ShaderInstructionType::SXorSaveexecB32, ShaderInstructionFormat::SVdstSVsrc0, {"%saveexec_new_<index> = OpBitwiseXor %uint %saveexec_source_<index> %saveexec_old_<index>"}},
    {Recompile_SSaveexecB32_SVdstSVsrc0,       ShaderInstructionType::SAndn2SaveexecB32, ShaderInstructionFormat::SVdstSVsrc0, {"%saveexec_not_<index> = OpNot %uint %saveexec_old_<index>\n%saveexec_new_<index> = OpBitwiseAnd %uint %saveexec_source_<index> %saveexec_not_<index>"}},
    {Recompile_SSaveexecB32_SVdstSVsrc0,       ShaderInstructionType::SOrn2SaveexecB32, ShaderInstructionFormat::SVdstSVsrc0, {"%saveexec_not_<index> = OpNot %uint %saveexec_old_<index>\n%saveexec_new_<index> = OpBitwiseOr %uint %saveexec_source_<index> %saveexec_not_<index>"}},
    {Recompile_SSaveexecB32_SVdstSVsrc0,       ShaderInstructionType::SNandSaveexecB32, ShaderInstructionFormat::SVdstSVsrc0, {"%saveexec_temp_<index> = OpBitwiseAnd %uint %saveexec_source_<index> %saveexec_old_<index>\n%saveexec_new_<index> = OpNot %uint %saveexec_temp_<index>"}},
    {Recompile_SSaveexecB32_SVdstSVsrc0,       ShaderInstructionType::SNorSaveexecB32, ShaderInstructionFormat::SVdstSVsrc0, {"%saveexec_temp_<index> = OpBitwiseOr %uint %saveexec_source_<index> %saveexec_old_<index>\n%saveexec_new_<index> = OpNot %uint %saveexec_temp_<index>"}},
    {Recompile_SSaveexecB32_SVdstSVsrc0,       ShaderInstructionType::SXnorSaveexecB32, ShaderInstructionFormat::SVdstSVsrc0, {"%saveexec_temp_<index> = OpBitwiseXor %uint %saveexec_source_<index> %saveexec_old_<index>\n%saveexec_new_<index> = OpNot %uint %saveexec_temp_<index>"}},
    {Recompile_SSaveexecB32_SVdstSVsrc0,       ShaderInstructionType::SAndn1SaveexecB32, ShaderInstructionFormat::SVdstSVsrc0, {"%saveexec_not_<index> = OpNot %uint %saveexec_source_<index>\n%saveexec_new_<index> = OpBitwiseAnd %uint %saveexec_not_<index> %saveexec_old_<index>"}},
    {Recompile_SSaveexecB32_SVdstSVsrc0,       ShaderInstructionType::SOrn1SaveexecB32, ShaderInstructionFormat::SVdstSVsrc0, {"%saveexec_not_<index> = OpNot %uint %saveexec_source_<index>\n%saveexec_new_<index> = OpBitwiseOr %uint %saveexec_not_<index> %saveexec_old_<index>"}},
    {Recompile_SSaveexecB64_Sdst2Ssrc02,       ShaderInstructionType::SAndSaveexecB64,     ShaderInstructionFormat::Sdst2Ssrc02, {""}, SccCheck::ExecNonZero},
    {Recompile_SSaveexecB64_Sdst2Ssrc02,       ShaderInstructionType::SAndn1SaveexecB64,   ShaderInstructionFormat::Sdst2Ssrc02, {""}, SccCheck::ExecNonZero},
    {Recompile_SSaveexecB64_Sdst2Ssrc02,       ShaderInstructionType::SOrSaveexecB64,      ShaderInstructionFormat::Sdst2Ssrc02, {""}, SccCheck::ExecNonZero},
    {Recompile_SSaveexecB64_Sdst2Ssrc02,       ShaderInstructionType::SXorSaveexecB64,     ShaderInstructionFormat::Sdst2Ssrc02, {""}, SccCheck::ExecNonZero},
    {Recompile_SSaveexecB64_Sdst2Ssrc02,       ShaderInstructionType::SAndn2SaveexecB64,   ShaderInstructionFormat::Sdst2Ssrc02, {""}, SccCheck::ExecNonZero},
    {Recompile_SSaveexecB64_Sdst2Ssrc02,       ShaderInstructionType::SOrn2SaveexecB64,    ShaderInstructionFormat::Sdst2Ssrc02, {""}, SccCheck::ExecNonZero},
    {Recompile_SSaveexecB64_Sdst2Ssrc02,       ShaderInstructionType::SNandSaveexecB64,    ShaderInstructionFormat::Sdst2Ssrc02, {""}, SccCheck::ExecNonZero},
    {Recompile_SSaveexecB64_Sdst2Ssrc02,       ShaderInstructionType::SNorSaveexecB64,     ShaderInstructionFormat::Sdst2Ssrc02, {""}, SccCheck::ExecNonZero},
    {Recompile_SSaveexecB64_Sdst2Ssrc02,       ShaderInstructionType::SXnorSaveexecB64,    ShaderInstructionFormat::Sdst2Ssrc02, {""}, SccCheck::ExecNonZero},
    {Recompile_SMovB64_Sdst2Ssrc02,            ShaderInstructionType::SMovB64,             ShaderInstructionFormat::Sdst2Ssrc02, {""}},
    {Recompile_SUnaryB32_SVdstSVsrc0,          ShaderInstructionType::SNotB32,             ShaderInstructionFormat::SVdstSVsrc0, {""}, SccCheck::NonZero},
    {Recompile_SUnaryB32_SVdstSVsrc0,          ShaderInstructionType::SBrevB32,            ShaderInstructionFormat::SVdstSVsrc0, {""}, SccCheck::NonZero},
    {Recompile_SAbsI32,                      ShaderInstructionType::SAbsI32,             ShaderInstructionFormat::SVdstSVsrc0, {""}},
    {Recompile_SNotB64_Sdst2Ssrc02,            ShaderInstructionType::SNotB64,             ShaderInstructionFormat::Sdst2Ssrc02, {""}, SccCheck::NonZero},
    {Recompile_SSwappcB64_Sdst2Ssrc02,         ShaderInstructionType::SSwappcB64,          ShaderInstructionFormat::Sdst2Ssrc02, {""}},
    {Recompile_SWqmB32_SVdstSVsrc0,            ShaderInstructionType::SWqmB32,             ShaderInstructionFormat::SVdstSVsrc0, {""}, SccCheck::NonZero},
    {Recompile_SWqmB64_Sdst2Ssrc02,            ShaderInstructionType::SWqmB64,             ShaderInstructionFormat::Sdst2Ssrc02, {""}, SccCheck::NonZero},

	{Recompile_Skip,                           ShaderInstructionType::SInstPrefetch,       ShaderInstructionFormat::Imm,         {""}},
	{Recompile_SSendmsg,                       ShaderInstructionType::SSendmsg,            ShaderInstructionFormat::Imm,         {""}},
    {Recompile_Skip,                           ShaderInstructionType::SWaitcnt,            ShaderInstructionFormat::Imm,         {""}},
    {Recompile_VCmp_XXX_64,                    ShaderInstructionType::VCmpLtU64,           ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"lt"}},
    {Recompile_VCmp_XXX_64,                    ShaderInstructionType::VCmpEqU64,           ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"eq"}},
    {Recompile_VCmp_XXX_64,                    ShaderInstructionType::VCmpLeU64,           ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"le"}},
    {Recompile_VCmp_XXX_64,                    ShaderInstructionType::VCmpGtU64,           ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"gt"}},
    {Recompile_VCmp_XXX_64,                    ShaderInstructionType::VCmpNeU64,           ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"ne"}},
    {Recompile_VCmp_XXX_64,                    ShaderInstructionType::VCmpGeU64,           ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"ge"}},
    {Recompile_VCmp_XXX_64,                    ShaderInstructionType::VCmpLtI64,           ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"lt", "s"}},
    {Recompile_VCmp_XXX_64,                    ShaderInstructionType::VCmpEqI64,           ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"eq", "s"}},
    {Recompile_VCmp_XXX_64,                    ShaderInstructionType::VCmpLeI64,           ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"le", "s"}},
    {Recompile_VCmp_XXX_64,                    ShaderInstructionType::VCmpGtI64,           ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"gt", "s"}},
    {Recompile_VCmp_XXX_64,                    ShaderInstructionType::VCmpNeI64,           ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"ne", "s"}},
    {Recompile_VCmp_XXX_64,                    ShaderInstructionType::VCmpGeI64,           ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"ge", "s"}},
    {Recompile_VCmp_XXX_64,                    ShaderInstructionType::VCmpFU64,            ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"f"}},
    {Recompile_VCmp_XXX_64,                    ShaderInstructionType::VCmpTU64,            ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"t"}},
    {Recompile_VCmp_XXX_64,                    ShaderInstructionType::VCmpxLtI64,          ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"lt", "s"}},
    {Recompile_VCmp_XXX_64,                    ShaderInstructionType::VCmpxEqI64,          ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"eq", "s"}},
    {Recompile_VCmp_XXX_64,                    ShaderInstructionType::VCmpxLeI64,          ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"le", "s"}},
    {Recompile_VCmp_XXX_64,                    ShaderInstructionType::VCmpxGtI64,          ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"gt", "s"}},
    {Recompile_VCmp_XXX_64,                    ShaderInstructionType::VCmpxNeI64,          ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"ne", "s"}},
    {Recompile_VCmp_XXX_64,                    ShaderInstructionType::VCmpxGeI64,          ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"ge", "s"}},
    {Recompile_VCmp_XXX_64,                    ShaderInstructionType::VCmpxLtU64,          ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"lt"}},
    {Recompile_VCmp_XXX_64,                    ShaderInstructionType::VCmpxEqU64,          ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"eq"}},
    {Recompile_VCmp_XXX_64,                    ShaderInstructionType::VCmpxLeU64,          ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"le"}},
    {Recompile_VCmp_XXX_64,                    ShaderInstructionType::VCmpxGtU64,          ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"gt"}},
    {Recompile_VCmp_XXX_64,                    ShaderInstructionType::VCmpxNeU64,          ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"ne"}},
    {Recompile_VCmp_XXX_64,                    ShaderInstructionType::VCmpxGeU64,          ShaderInstructionFormat::Sdst2Ssrc02Ssrc12, {"ge"}},
    {Recompile_Skip,                           ShaderInstructionType::STrap,               ShaderInstructionFormat::Imm,         {""}},
    {Recompile_SBitcmp_XXX,                    ShaderInstructionType::SBitcmp0B32,         ShaderInstructionFormat::Ssrc0Ssrc1,  {"0"}},
    {Recompile_SBitcmp_XXX,                    ShaderInstructionType::SBitcmp1B32,         ShaderInstructionFormat::Ssrc0Ssrc1,  {"1"}},
    {Recompile_SBitcmp_XXX,                    ShaderInstructionType::SBitcmp0B64,         ShaderInstructionFormat::Ssrc02Ssrc1, {"0"}},
    {Recompile_SBitcmp_XXX,                    ShaderInstructionType::SBitcmp1B64,         ShaderInstructionFormat::Ssrc02Ssrc1, {"1"}},
    {Recompile_SBcnt_XXX,                      ShaderInstructionType::SBcnt0I32B32,        ShaderInstructionFormat::SVdstSVsrc0, {"0"}, SccCheck::NonZero},
    {Recompile_SBcnt_XXX,                      ShaderInstructionType::SBcnt0I32B64,        ShaderInstructionFormat::SVdstSVsrc02, {"0"}, SccCheck::NonZero},
    {Recompile_SBcnt_XXX,                      ShaderInstructionType::SBcnt1I32B32,        ShaderInstructionFormat::SVdstSVsrc0, {"1"}, SccCheck::NonZero},
    {Recompile_SBcnt_XXX,                      ShaderInstructionType::SBcnt1I32B64,        ShaderInstructionFormat::SVdstSVsrc02, {"1"}, SccCheck::NonZero},
    {Recompile_SFf1I32_XXX,                    ShaderInstructionType::SFf1I32B32,          ShaderInstructionFormat::SVdstSVsrc0, {""}},
    {Recompile_SFf1I32_XXX,                    ShaderInstructionType::SFf1I32B64,          ShaderInstructionFormat::SVdstSVsrc02, {""}},
    {Recompile_SFlbitI32_XXX,                  ShaderInstructionType::SFlbitI32B32,        ShaderInstructionFormat::SVdstSVsrc0, {""}},
    {Recompile_SFlbitI32_XXX,                  ShaderInstructionType::SFlbitI32B64,        ShaderInstructionFormat::SVdstSVsrc02, {""}},
    {Recompile_Skip,                           ShaderInstructionType::SWaitcntDepctr,    ShaderInstructionFormat::Imm,         {""}},

    {Recompile_TBufferLoadFormatX_Vdata1VaddrSvSoffsIdxenFloat1,          ShaderInstructionType::TBufferLoadFormatX,    ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxenFloat1,  {""}},
    {Recompile_TBufferLoadFormatXy_Vdata2VaddrSvSoffsIdxenFloat2,         ShaderInstructionType::TBufferLoadFormatXy,   ShaderInstructionFormat::Vdata2VaddrSvSoffsIdxenFloat2,  {""}},
    {Recompile_TBufferLoadFormatXyz_Vdata3VaddrSvSoffsIdxenFloat3,        ShaderInstructionType::TBufferLoadFormatXyz,  ShaderInstructionFormat::Vdata3VaddrSvSoffsIdxenFloat3,  {""}},
    {Recompile_TBufferLoadFormatXyzw_Vdata4Vaddr2SvSoffsOffenIdxenFloat4, ShaderInstructionType::TBufferLoadFormatXyzw, ShaderInstructionFormat::Vdata4Vaddr2SvSoffsOffenIdxenFloat4,  {""}},
    {Recompile_TBufferLoadFormatXyzw_Vdata4VaddrSvSoffsIdxenFloat4,       ShaderInstructionType::TBufferLoadFormatXyzw, ShaderInstructionFormat::Vdata4VaddrSvSoffsIdxenFloat4,  {""}},

    {Recompile_V_XXX_U32_VdstSdst2Vsrc0Vsrc1,  ShaderInstructionType::VAddI32,    ShaderInstructionFormat::VdstSdst2Vsrc0Vsrc1,  {"%t_<index> = OpIAddCarry %ResTypeU %t0_<index> %t1_<index>"}},
    {Recompile_V_XXX_U32_VdstSdst2Vsrc0Vsrc1,  ShaderInstructionType::VSubI32,    ShaderInstructionFormat::VdstSdst2Vsrc0Vsrc1,  {"%t_<index> = OpISubBorrow %ResTypeU %t0_<index> %t1_<index>"}},
    {Recompile_V_XXX_U32_VdstSdst2Vsrc0Vsrc1,  ShaderInstructionType::VSubrevI32, ShaderInstructionFormat::VdstSdst2Vsrc0Vsrc1,  {"%t_<index> = OpISubBorrow %ResTypeU %t1_<index> %t0_<index>"}},
    {Recompile_V_XXX_U32_VdstSdst2Vsrc0Vsrc1Ssrc2, ShaderInstructionType::VAddCoCiU32, ShaderInstructionFormat::VdstSdst2Vsrc0Vsrc1Ssrc2A2, {""}},
    {Recompile_V_XXX_U32_VdstSdst2Vsrc0Vsrc1Ssrc2, ShaderInstructionType::VSubrevCoCiU32, ShaderInstructionFormat::VdstSdst2Vsrc0Vsrc1Ssrc2A2, {""}},
    {Recompile_V_XXX_U32_VdstSdst2Vsrc0Vsrc1Ssrc2, ShaderInstructionType::VSubCoCiU32, ShaderInstructionFormat::VdstSdst2Vsrc0Vsrc1Ssrc2A2, {""}},
    {Recompile_VMadU64U32_Vdst2Sdst2Vsrc0Vsrc1Vsrc2Pair, ShaderInstructionType::VMadU64U32, ShaderInstructionFormat::Vdst2Sdst2Vsrc0Vsrc1Vsrc2Pair, {""}},
    {Recompile_VShiftB64_Vdst2Vsrc0Vsrc1Pair, ShaderInstructionType::VLshlrevB64, ShaderInstructionFormat::Vdst2Vsrc0Vsrc1Pair, {""}},
    {Recompile_VShiftB64_Vdst2Vsrc0Vsrc1Pair, ShaderInstructionType::VLshrrevB64, ShaderInstructionFormat::Vdst2Vsrc0Vsrc1Pair, {""}},
    {Recompile_VShiftB64_Vdst2Vsrc0Vsrc1Pair, ShaderInstructionType::VAshrrevI64, ShaderInstructionFormat::Vdst2Vsrc0Vsrc1Pair, {""}},

    {Recompile_VCmp_XXX_F32_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpEqF32,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdEqual"}},
    {Recompile_VCmp_XXX_F32_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpFF32,     ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpIEqual %bool %uint_0 %uint_1 ; "}},
    {Recompile_VCmp_XXX_F32_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpGeF32,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdGreaterThanEqual"}},
    {Recompile_VCmp_XXX_F32_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpGtF32,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdGreaterThan"}},
    {Recompile_VCmp_XXX_F32_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpLeF32,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdLessThanEqual"}},
    {Recompile_VCmp_XXX_F32_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpLgF32,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdNotEqual"}},
    {Recompile_VCmp_XXX_F32_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpLtF32,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdLessThan"}},
    {Recompile_VCmp_XXX_F32_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpNeqF32,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordNotEqual"}},
    {Recompile_VCmp_XXX_F32_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpNgeF32,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordLessThan"}},
    {Recompile_VCmp_XXX_F32_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpNgtF32,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordLessThanEqual"}},
    {Recompile_VCmp_XXX_F32_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpNleF32,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordGreaterThan"}},
    {Recompile_VCmp_XXX_F32_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpNlgF32,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordEqual"}},
    {Recompile_VCmp_XXX_F32_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpNltF32,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordGreaterThanEqual"}},
    {Recompile_VCmp_XXX_F32_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpOF32,     ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFunctionCall %bool %ordered %t0_<index> %t1_<index> ; "}},
    {Recompile_VCmp_XXX_F32_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpTruF32,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpIEqual %bool %uint_0 %uint_0 ; "}},
    {Recompile_VCmp_XXX_F32_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpUF32,     ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFunctionCall %bool %unordered %t0_<index> %t1_<index> ; "}},
    {Recompile_VCmpF16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpNeqF16,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordNotEqual"}},
    {Recompile_VCmpF16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpLtF16,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdLessThan"}},
    {Recompile_VCmpF16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpEqF16,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdEqual"}},
    {Recompile_VCmpF16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpLeF16,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdLessThanEqual"}},
    {Recompile_VCmpF16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpGtF16,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdGreaterThan"}},
    {Recompile_VCmpF16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpLgF16,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdNotEqual"}},
    {Recompile_VCmpF16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpGeF16,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdGreaterThanEqual"}},
    {Recompile_VCmpF16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpNgeF16,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordLessThan"}},
    {Recompile_VCmpF16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpNlgF16,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordEqual"}},
    {Recompile_VCmpF16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpNgtF16,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordLessThanEqual"}},
    {Recompile_VCmpF16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpNleF16,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordGreaterThan"}},
    {Recompile_VCmpF16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpNltF16,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordGreaterThanEqual"}},
    {Recompile_VCmpF16_Special_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpFF16,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,  {"%t2_<index> = OpIEqual %bool %uint_0 %uint_1"}},
    {Recompile_VCmpF16_Special_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpTruF16, ShaderInstructionFormat::SmaskVsrc0Vsrc1,  {"%t2_<index> = OpINotEqual %bool %uint_0 %uint_1"}},
    {Recompile_VCmpF16_Special_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpOF16,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,  {"%n0_<index> = OpIsNan %bool %hc0_<index>", "%n1_<index> = OpIsNan %bool %hc1_<index>", "%u_<index> = OpLogicalOr %bool %n0_<index> %n1_<index>", "%t2_<index> = OpLogicalNot %bool %u_<index>"}},
    {Recompile_VCmpF16_Special_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpUF16,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,  {"%n0_<index> = OpIsNan %bool %hc0_<index>", "%n1_<index> = OpIsNan %bool %hc1_<index>", "%t2_<index> = OpLogicalOr %bool %n0_<index> %n1_<index>"}},
    {Recompile_VCmpF16_Special_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpxOF16,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,  {"%n0_<index> = OpIsNan %bool %hc0_<index>", "%n1_<index> = OpIsNan %bool %hc1_<index>", "%u_<index> = OpLogicalOr %bool %n0_<index> %n1_<index>", "%t2_<index> = OpLogicalNot %bool %u_<index>"}},
    {Recompile_VCmpF16_Special_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpxUF16,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,  {"%n0_<index> = OpIsNan %bool %hc0_<index>", "%n1_<index> = OpIsNan %bool %hc1_<index>", "%t2_<index> = OpLogicalOr %bool %n0_<index> %n1_<index>"}},
    {Recompile_VCmpF64_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpLtF64,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdLessThan"}},
    {Recompile_VCmpF64_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpEqF64,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdEqual"}},
    {Recompile_VCmpF64_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpLeF64,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdLessThanEqual"}},
    {Recompile_VCmpF64_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpGtF64,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdGreaterThan"}},
    {Recompile_VCmpF64_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpLgF64,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdNotEqual"}},
    {Recompile_VCmpF64_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpGeF64,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdGreaterThanEqual"}},
    {Recompile_VCmpF64_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpNgeF64,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordLessThan"}},
    {Recompile_VCmpF64_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpNlgF64,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordEqual"}},
    {Recompile_VCmpF64_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpNgtF64,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordLessThanEqual"}},
    {Recompile_VCmpF64_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpNleF64,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordGreaterThan"}},
    {Recompile_VCmpF64_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpNeqF64,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordNotEqual"}},
    {Recompile_VCmpF64_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpNltF64,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordGreaterThanEqual"}},
    {Recompile_VCmpF64_Special_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpFF64,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,  {"%t2_<index> = OpIEqual %bool %uint_0 %uint_1"}},
    {Recompile_VCmpF64_Special_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpTruF64, ShaderInstructionFormat::SmaskVsrc0Vsrc1,  {"%t2_<index> = OpINotEqual %bool %uint_0 %uint_1"}},
    {Recompile_VCmpF64_Special_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpOF64,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,  {"%n0_<index> = OpIsNan %bool %d0_<index>", "%n1_<index> = OpIsNan %bool %d1_<index>", "%u_<index> = OpLogicalOr %bool %n0_<index> %n1_<index>", "%t2_<index> = OpLogicalNot %bool %u_<index>"}},
    {Recompile_VCmpF64_Special_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpUF64,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,  {"%n0_<index> = OpIsNan %bool %d0_<index>", "%n1_<index> = OpIsNan %bool %d1_<index>", "%t2_<index> = OpLogicalOr %bool %n0_<index> %n1_<index>"}},
    {Recompile_VCmpF64_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpxLtF64,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdLessThan"}},
    {Recompile_VCmpF64_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpxEqF64,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdEqual"}},
    {Recompile_VCmpF64_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpxLeF64,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdLessThanEqual"}},
    {Recompile_VCmpF64_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpxGtF64,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdGreaterThan"}},
    {Recompile_VCmpF64_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpxLgF64,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdNotEqual"}},
    {Recompile_VCmpF64_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpxGeF64,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdGreaterThanEqual"}},
    {Recompile_VCmpF64_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpxNgeF64,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordLessThan"}},
    {Recompile_VCmpF64_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpxNlgF64,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordEqual"}},
    {Recompile_VCmpF64_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpxNgtF64,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordLessThanEqual"}},
    {Recompile_VCmpF64_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpxNleF64,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordGreaterThan"}},
    {Recompile_VCmpF64_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpxNeqF64,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordNotEqual"}},
    {Recompile_VCmpF64_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpxNltF64,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordGreaterThanEqual"}},
    {Recompile_VCmpF64_Special_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpxOF64,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,  {"%n0_<index> = OpIsNan %bool %d0_<index>", "%n1_<index> = OpIsNan %bool %d1_<index>", "%u_<index> = OpLogicalOr %bool %n0_<index> %n1_<index>", "%t2_<index> = OpLogicalNot %bool %u_<index>"}},
    {Recompile_VCmpF64_Special_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpxUF64,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,  {"%n0_<index> = OpIsNan %bool %d0_<index>", "%n1_<index> = OpIsNan %bool %d1_<index>", "%t2_<index> = OpLogicalOr %bool %n0_<index> %n1_<index>"}},
    {Recompile_VCmpI16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpLtI16,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpSLessThan"}},
    {Recompile_VCmpI16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpEqI16,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpIEqual"}},
    {Recompile_VCmpI16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpLeI16,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpSLessThanEqual"}},
    {Recompile_VCmpI16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpGtI16,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpSGreaterThan"}},
    {Recompile_VCmpI16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpNeI16,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpINotEqual"}},
    {Recompile_VCmpI16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpGeI16,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpSGreaterThanEqual"}},
    {Recompile_VCmpU16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpLtU16,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpULessThan"}},
    {Recompile_VCmpU16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpEqU16,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpIEqual"}},
    {Recompile_VCmpU16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpLeU16,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpULessThanEqual"}},
    {Recompile_VCmpU16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpGtU16,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpUGreaterThan"}},
    {Recompile_VCmpU16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpNeU16,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpINotEqual"}},
    {Recompile_VCmpU16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpGeU16,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpUGreaterThanEqual"}},
    {Recompile_VCmpx16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpxLtI16,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpSLessThan", "s"}},
    {Recompile_VCmpx16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpxEqI16,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpIEqual", "s"}},
    {Recompile_VCmpx16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpxLeI16,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpSLessThanEqual", "s"}},
    {Recompile_VCmpx16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpxGtI16,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpSGreaterThan", "s"}},
    {Recompile_VCmpx16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpxNeI16,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpINotEqual", "s"}},
    {Recompile_VCmpx16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpxGeI16,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpSGreaterThanEqual", "s"}},
    {Recompile_VCmpx16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpxLtU16,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpULessThan"}},
    {Recompile_VCmpx16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpxEqU16,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpIEqual"}},
    {Recompile_VCmpx16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpxLeU16,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpULessThanEqual"}},
    {Recompile_VCmpx16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpxGtU16,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpUGreaterThan"}},
    {Recompile_VCmpx16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpxNeU16,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpINotEqual"}},
    {Recompile_VCmpx16_XXX_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpxGeU16,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpUGreaterThanEqual"}},
    // FMA uses a single half rounding; MED3 implements selection, not FClamp.
    // Legacy MAD stays explicitly refused by the shared half helper.
    // v_mad_u16 / v_mad_i16: D.16 = S0.16 * S1.16 + S2.16; the low 16 bits do not depend on signedness.
    {RecompileIntegerMad16,                    ShaderInstructionType::VMadU16,     ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,    {"%tm_<index> = OpIMul %uint %i0x_<index> %i1x_<index>\n%t_<index> = OpIAdd %uint %tm_<index> %i2x_<index>"}},
    {RecompileIntegerMad16,                    ShaderInstructionType::VMadI16,     ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,    {"%tm_<index> = OpIMul %uint %i0x_<index> %i1x_<index>\n%t_<index> = OpIAdd %uint %tm_<index> %i2x_<index>", "s"}},
    {Recompile_VF16_3Src_VdstVsrc0Vsrc1Vsrc2, ShaderInstructionType::VFmaF16,     ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2, {""}},
    {Recompile_VF16_3Src_VdstVsrc0Vsrc1Vsrc2, ShaderInstructionType::VMin3F16,    ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2, {""}},
    {Recompile_VF16_3Src_VdstVsrc0Vsrc1Vsrc2, ShaderInstructionType::VMax3F16,    ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2, {""}},
    {Recompile_VF16_3Src_VdstVsrc0Vsrc1Vsrc2, ShaderInstructionType::VMed3F16,    ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2, {""}},
    {Recompile_VCmpxF16_XXX_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpxLtF16,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdLessThan"}},
    {Recompile_VCmpxF16_XXX_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpxEqF16,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdEqual"}},
    {Recompile_VCmpxF16_XXX_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpxLeF16,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdLessThanEqual"}},
    {Recompile_VCmpxF16_XXX_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpxGtF16,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdGreaterThan"}},
    {Recompile_VCmpxF16_XXX_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpxLgF16,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdNotEqual"}},
    {Recompile_VCmpxF16_XXX_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpxGeF16,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdGreaterThanEqual"}},
    {Recompile_VCmpxF16_XXX_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpxNgeF16,  ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordLessThan"}},
    {Recompile_VCmpxF16_XXX_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpxNlgF16,  ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordEqual"}},
    {Recompile_VCmpxF16_XXX_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpxNgtF16,  ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordLessThanEqual"}},
    {Recompile_VCmpxF16_XXX_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpxNleF16,  ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordGreaterThan"}},
    {Recompile_VCmpxF16_XXX_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpxNeqF16,  ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordNotEqual"}},
    {Recompile_VCmpxF16_XXX_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpxNltF16,  ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordGreaterThanEqual"}},
    {Recompile_V16_XXX_VdstVsrc0Vsrc1,        ShaderInstructionType::VAddI16,     ShaderInstructionFormat::SVdstSVsrc0SVsrc1,      {"%t_<index> = OpIAdd %uint %i0x_<index> %i1x_<index>", "s"}},
    {Recompile_V16_XXX_VdstVsrc0Vsrc1,        ShaderInstructionType::VAddU16,     ShaderInstructionFormat::SVdstSVsrc0SVsrc1,      {"%t_<index> = OpIAdd %uint %i0x_<index> %i1x_<index>"}},
    {Recompile_V16_XXX_VdstVsrc0Vsrc1,        ShaderInstructionType::VSubI16,     ShaderInstructionFormat::SVdstSVsrc0SVsrc1,      {"%t_<index> = OpISub %uint %i0x_<index> %i1x_<index>", "s"}},
    {Recompile_V16_XXX_VdstVsrc0Vsrc1,        ShaderInstructionType::VSubU16,     ShaderInstructionFormat::SVdstSVsrc0SVsrc1,      {"%t_<index> = OpISub %uint %i0x_<index> %i1x_<index>"}},
    {Recompile_V16_XXX_VdstVsrc0Vsrc1,        ShaderInstructionType::VMulI16,     ShaderInstructionFormat::SVdstSVsrc0SVsrc1,      {"%t_<index> = OpIMul %uint %i0x_<index> %i1x_<index>", "s"}},
    {Recompile_V16_XXX_VdstVsrc0Vsrc1,        ShaderInstructionType::VMulU16,     ShaderInstructionFormat::SVdstSVsrc0SVsrc1,      {"%t_<index> = OpIMul %uint %i0x_<index> %i1x_<index>"}},
    {Recompile_V16_XXX_VdstVsrc0Vsrc1,        ShaderInstructionType::VMinI16,     ShaderInstructionFormat::SVdstSVsrc0SVsrc1,      {"%t_<index> = OpExtInst %uint %GLSL_std_450 SMin %i0x_<index> %i1x_<index>", "s"}},
    {Recompile_V16_XXX_VdstVsrc0Vsrc1,        ShaderInstructionType::VMinU16,     ShaderInstructionFormat::SVdstSVsrc0SVsrc1,      {"%t_<index> = OpExtInst %uint %GLSL_std_450 UMin %i0x_<index> %i1x_<index>"}},
    {Recompile_V16_XXX_VdstVsrc0Vsrc1,        ShaderInstructionType::VMaxI16,     ShaderInstructionFormat::SVdstSVsrc0SVsrc1,      {"%t_<index> = OpExtInst %uint %GLSL_std_450 SMax %i0x_<index> %i1x_<index>", "s"}},
    {Recompile_V16_XXX_VdstVsrc0Vsrc1,        ShaderInstructionType::VMaxU16,     ShaderInstructionFormat::SVdstSVsrc0SVsrc1,      {"%t_<index> = OpExtInst %uint %GLSL_std_450 UMax %i0x_<index> %i1x_<index>"}},
    {Recompile_V16_XXX_VdstVsrc0Vsrc1,        ShaderInstructionType::VLshrrevB16, ShaderInstructionFormat::SVdstSVsrc0SVsrc1,      {"%count_<index> = OpBitwiseAnd %uint %i0x_<index> %<uint_15>\n%t_<index> = OpShiftRightLogical %uint %i1x_<index> %count_<index>"}},
    {Recompile_V16_XXX_VdstVsrc0Vsrc1,        ShaderInstructionType::VAshrrevI16, ShaderInstructionFormat::SVdstSVsrc0SVsrc1,      {"%count_<index> = OpBitwiseAnd %uint %i0x_<index> %<uint_15>\n%t_<index> = OpShiftRightArithmetic %uint %i1x_<index> %count_<index>", "s"}},
    {Recompile_V16_XXX_VdstVsrc0Vsrc1,        ShaderInstructionType::VLshlrevB16, ShaderInstructionFormat::SVdstSVsrc0SVsrc1,      {"%count_<index> = OpBitwiseAnd %uint %i0x_<index> %<uint_15>\n%t_<index> = OpShiftLeftLogical %uint %i1x_<index> %count_<index>"}},
    {Recompile_VCmpClass,                    ShaderInstructionType::VCmpClassF32, ShaderInstructionFormat::SmaskVsrc0Vsrc1, {}},
    {Recompile_VCmpClass,                    ShaderInstructionType::VCmpClassF16, ShaderInstructionFormat::SmaskVsrc0Vsrc1, {}},
    {Recompile_VCmpClass,                    ShaderInstructionType::VCmpClassF64, ShaderInstructionFormat::SmaskVsrc0Vsrc1, {}},
    {Recompile_VCmpClass,                    ShaderInstructionType::VCmpxClassF16, ShaderInstructionFormat::SmaskVsrc0Vsrc1, {}},
    {Recompile_VCmpClass,                    ShaderInstructionType::VCmpxClassF32, ShaderInstructionFormat::SmaskVsrc0Vsrc1, {}},
    {Recompile_VCmpClass,                    ShaderInstructionType::VCmpxClassF64, ShaderInstructionFormat::SmaskVsrc0Vsrc1, {}},
    {Recompile_VCmp_XXX_I32_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpEqI32,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpIEqual"}},
    {Recompile_VCmp_XXX_I32_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpEqU32,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpIEqual"}},
    {Recompile_VCmp_XXX_I32_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpFI32,     ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpIEqual %bool %uint_0 %uint_1 ; "}},
    {Recompile_VCmp_XXX_I32_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpGeI32,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpSGreaterThanEqual"}},
    {Recompile_VCmp_XXX_I32_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpGtI32,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpSGreaterThan"}},
    {Recompile_VCmp_XXX_I32_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpLeI32,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpSLessThanEqual"}},
    {Recompile_VCmp_XXX_I32_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpLtI32,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpSLessThan"}},
    {Recompile_VCmp_XXX_I32_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpNeI32,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpINotEqual"}},
    {Recompile_VCmp_XXX_I32_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpNeU32,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpINotEqual"}},
    {Recompile_VCmp_XXX_I32_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpTI32,     ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpIEqual %bool %uint_0 %uint_0 ; "}},
    {Recompile_VCmp_XXX_U32_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpFU32,     ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpIEqual %bool %uint_0 %uint_1 ; "}},
    {Recompile_VCmp_XXX_U32_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpGeU32,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpUGreaterThanEqual"}},
    {Recompile_VCmp_XXX_U32_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpGtU32,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpUGreaterThan"}},
    {Recompile_VCmp_XXX_U32_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpLeU32,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpULessThanEqual"}},
    {Recompile_VCmp_XXX_U32_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpLtU32,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpULessThan"}},
    {Recompile_VCmp_XXX_U32_SmaskVsrc0Vsrc1,  ShaderInstructionType::VCmpTU32,     ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpIEqual %bool %uint_0 %uint_0 ; "}},
    {Recompile_VCmpx_XXX_F32_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpxNeqF32,  ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordNotEqual"}},
	{Recompile_VCmpx_XXX_F32_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpxEqF32,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdEqual"}},
	{Recompile_VCmpx_XXX_F32_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpxLeF32,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdLessThanEqual"}},
    {Recompile_VCmpx_XXX_F32_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpxGtF32,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdGreaterThan"}},
	{Recompile_VCmpx_XXX_F32_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpxLgF32,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdNotEqual"}},
	{Recompile_VCmpx_XXX_F32_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpxGeF32,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdGreaterThanEqual"}},
    {Recompile_VCmpx_XXX_F32_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpxLtF32,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFOrdLessThan"}},
	{Recompile_VCmpx_XXX_F32_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpxNgeF32,  ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordLessThan"}},
	{Recompile_VCmpx_XXX_F32_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpxNlgF32,  ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordEqual"}},
	{Recompile_VCmpx_XXX_F32_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpxNgtF32,  ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordLessThanEqual"}},
    {Recompile_VCmpx_XXX_F32_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpxNleF32,  ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordGreaterThan"}},
    {Recompile_VCmpx_XXX_F32_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpxNltF32,  ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpFUnordGreaterThanEqual"}},
    {Recompile_VCmpx_XXX_I32_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpxEqU32,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpIEqual"}},
    {Recompile_VCmpx_XXX_I32_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpxNeU32,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpINotEqual"}},
    {Recompile_VCmpx_XXX_I32_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpxLtI32,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpSLessThan"}},
    {Recompile_VCmpx_XXX_I32_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpxEqI32,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpIEqual"}},
    {Recompile_VCmpx_XXX_I32_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpxLeI32,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpSLessThanEqual"}},
    {Recompile_VCmpx_XXX_I32_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpxGtI32,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpSGreaterThan"}},
    {Recompile_VCmpx_XXX_I32_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpxNeI32,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpINotEqual"}},
    {Recompile_VCmpx_XXX_I32_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpxGeI32,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpSGreaterThanEqual"}},
    {Recompile_VCmpx_XXX_U32_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpxGeU32,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpUGreaterThanEqual"}},
    {Recompile_VCmpx_XXX_U32_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpxGtU32,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpUGreaterThan"}},
    {Recompile_VCmpx_XXX_U32_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpxLeU32,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpULessThanEqual"}},
    {Recompile_VCmpx_XXX_U32_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpxLtU32,   ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {"OpULessThan"}},
    {Recompile_VCmpx_F_F32_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpxFF32,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {""}},
    {Recompile_VCmpx_Tru_F32_SmaskVsrc0Vsrc1, ShaderInstructionType::VCmpxTruF32,  ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {""}},
    {Recompile_VCmpx_O_F32_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpxOF32,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {""}},
    {Recompile_VCmpx_U_F32_SmaskVsrc0Vsrc1,   ShaderInstructionType::VCmpxUF32,    ShaderInstructionFormat::SmaskVsrc0Vsrc1,      {""}},

    {Recompile_SCmp_XXX_I32_Ssrc0Ssrc1,  ShaderInstructionType::SCmpEqI32,    ShaderInstructionFormat::Ssrc0Ssrc1,      {"OpIEqual"}},
    {Recompile_SCmp_XXX_I32_Ssrc0Ssrc1,  ShaderInstructionType::SCmpGeI32,    ShaderInstructionFormat::Ssrc0Ssrc1,      {"OpSGreaterThanEqual"}},
    {Recompile_SCmp_XXX_I32_Ssrc0Ssrc1,  ShaderInstructionType::SCmpGtI32,    ShaderInstructionFormat::Ssrc0Ssrc1,      {"OpSGreaterThan"}},
    {Recompile_SCmp_XXX_I32_Ssrc0Ssrc1,  ShaderInstructionType::SCmpLgI32,    ShaderInstructionFormat::Ssrc0Ssrc1,      {"OpINotEqual"}},
    {Recompile_SCmp_XXX_I32_Ssrc0Ssrc1,  ShaderInstructionType::SCmpLtI32,    ShaderInstructionFormat::Ssrc0Ssrc1,      {"OpSLessThan"}},
    {Recompile_SCmp_XXX_I32_Ssrc0Ssrc1,  ShaderInstructionType::SCmpLeI32,    ShaderInstructionFormat::Ssrc0Ssrc1,      {"OpSLessThanEqual"}},
    {Recompile_SCmp_XXX_U32_Ssrc0Ssrc1,  ShaderInstructionType::SCmpEqU32,    ShaderInstructionFormat::Ssrc0Ssrc1,      {"OpIEqual"}},
    {Recompile_SCmp_XXX_U32_Ssrc0Ssrc1,  ShaderInstructionType::SCmpGeU32,    ShaderInstructionFormat::Ssrc0Ssrc1,      {"OpUGreaterThanEqual"}},
    {Recompile_SCmp_XXX_U32_Ssrc0Ssrc1,  ShaderInstructionType::SCmpGtU32,    ShaderInstructionFormat::Ssrc0Ssrc1,      {"OpUGreaterThan"}},
    {Recompile_SCmp_XXX_U32_Ssrc0Ssrc1,  ShaderInstructionType::SCmpLeU32,    ShaderInstructionFormat::Ssrc0Ssrc1,      {"OpULessThanEqual"}},
    {Recompile_SCmp_XXX_U32_Ssrc0Ssrc1,  ShaderInstructionType::SCmpLtU32,    ShaderInstructionFormat::Ssrc0Ssrc1,      {"OpULessThan"}},
    {Recompile_SCmp_XXX_U32_Ssrc0Ssrc1,  ShaderInstructionType::SCmpLgU32,    ShaderInstructionFormat::Ssrc0Ssrc1,      {"OpINotEqual"}},
    {Recompile_SCmpEqLgU64, ShaderInstructionType::SCmpEqU64, ShaderInstructionFormat::Ssrc02Ssrc12, {""}},
    {Recompile_SCmpEqLgU64, ShaderInstructionType::SCmpLgU64, ShaderInstructionFormat::Ssrc02Ssrc12, {""}},
    {Recompile_SPackB32B16, ShaderInstructionType::SPackLlB32B16, ShaderInstructionFormat::SVdstSVsrc0SVsrc1, {""}},
    {Recompile_SPackB32B16, ShaderInstructionType::SPackLhB32B16, ShaderInstructionFormat::SVdstSVsrc0SVsrc1, {""}},
    {Recompile_SPackB32B16, ShaderInstructionType::SPackHhB32B16, ShaderInstructionFormat::SVdstSVsrc0SVsrc1, {""}},
    {Recompile_SBitset0B32, ShaderInstructionType::SBitset0B32, ShaderInstructionFormat::SVdstSVsrc0SVsrc1, {""}},
    {Recompile_SBitset1B32, ShaderInstructionType::SBitset1B32, ShaderInstructionFormat::SVdstSVsrc0SVsrc1, {""}},
    {Recompile_SGetpcB64, ShaderInstructionType::SGetpcB64, ShaderInstructionFormat::Sdst2, {""}},

    {Recompile_VCndmaskB32_VdstVsrc0Vsrc1Smask2,   ShaderInstructionType::VCndmaskB32,  ShaderInstructionFormat::VdstVsrc0Vsrc1Smask2, {""}},

    {Recompile_VInterpMovF32_VdstVsrcAttrChan,     ShaderInstructionType::VInterpMovF32, ShaderInstructionFormat::VdstVsrcAttrChan,    {""}},
    {Recompile_VInterpP1F32_VdstVsrcAttrChan,      ShaderInstructionType::VInterpP1F32, ShaderInstructionFormat::VdstVsrcAttrChan,     {""}},
    {Recompile_VInterpP2F32_VdstVsrcAttrChan,      ShaderInstructionType::VInterpP2F32, ShaderInstructionFormat::VdstVsrcAttrChan,     {""}},

    {Recompile_V_XXX_F32_VdstVsrc0Vsrc1Vsrc2,  ShaderInstructionType::VMadF32,    ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,  {"%t_<index> = OpExtInst %float %GLSL_std_450 Fma %t0_<index> %t1_<index> %t2_<index>"}},
    {Recompile_VDiv_F32_VdstVsrc0Vsrc1Vsrc2, ShaderInstructionType::VDivScaleF32, ShaderInstructionFormat::VdstSdst2Vsrc0Vsrc1Vsrc2, {""}},
    {Recompile_VDiv_F32_VdstVsrc0Vsrc1Vsrc2, ShaderInstructionType::VDivFmasF32, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2, {""}},
    {Recompile_VDiv_F32_VdstVsrc0Vsrc1Vsrc2, ShaderInstructionType::VDivFixupF32, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2, {""}},
    {Recompile_V_XXX_F32_VdstVsrc0Vsrc1Vsrc2,  ShaderInstructionType::VFmaF32,    ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,  {"%t_<index> = OpExtInst %float %GLSL_std_450 Fma %t0_<index> %t1_<index> %t2_<index>"}},
    {Recompile_VFmaMixF32, ShaderInstructionType::VFmaMixF32, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2, {}},
    {Recompile_VFmaMixLoF16, ShaderInstructionType::VFmaMixLoF16, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2, {}},
    {Recompile_VFmaMixLoF16, ShaderInstructionType::VFmaMixHiF16, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2, {"hi"}},
    {Recompile_VPkF16, ShaderInstructionType::VPkFmaF16, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2, {"fma"}},
    {Recompile_VPkF16, ShaderInstructionType::VPkAddF16, ShaderInstructionFormat::SVdstSVsrc0SVsrc1, {"%t_<index> = OpFAdd %float %h0_<index> %h1_<index>"}},
    {Recompile_VPkF16, ShaderInstructionType::VPkMulF16, ShaderInstructionFormat::SVdstSVsrc0SVsrc1, {"%t_<index> = OpFMul %float %h0_<index> %h1_<index>"}},
    {Recompile_VPkF16, ShaderInstructionType::VPkMinF16, ShaderInstructionFormat::SVdstSVsrc0SVsrc1, {""}},
    {Recompile_VPackB32F16, ShaderInstructionType::VPackB32F16, ShaderInstructionFormat::SVdstSVsrc0SVsrc1, {""}},
    {Recompile_VPkF16, ShaderInstructionType::VPkMaxF16, ShaderInstructionFormat::SVdstSVsrc0SVsrc1, {""}},
    {Recompile_VPkI16, ShaderInstructionType::VPkMulLoU16, ShaderInstructionFormat::SVdstSVsrc0SVsrc1, {"%t_<index> = OpIMul %uint %i0x_<index> %i1x_<index>"}},
    {Recompile_VPkI16, ShaderInstructionType::VPkAddI16, ShaderInstructionFormat::SVdstSVsrc0SVsrc1, {"%t_<index> = OpIAdd %uint %i0x_<index> %i1x_<index>", "s"}},
    {Recompile_VPkI16, ShaderInstructionType::VPkSubI16, ShaderInstructionFormat::SVdstSVsrc0SVsrc1, {"%t_<index> = OpISub %uint %i0x_<index> %i1x_<index>", "s"}},
    {Recompile_VPkI16, ShaderInstructionType::VPkLshlrevB16, ShaderInstructionFormat::SVdstSVsrc0SVsrc1, {"%count_<index> = OpBitwiseAnd %uint %i0x_<index> %<uint_15>\n%t_<index> = OpShiftLeftLogical %uint %i1x_<index> %count_<index>"}},
    {Recompile_VPkI16, ShaderInstructionType::VPkLshrrevB16, ShaderInstructionFormat::SVdstSVsrc0SVsrc1, {"%count_<index> = OpBitwiseAnd %uint %i0x_<index> %<uint_15>\n%t_<index> = OpShiftRightLogical %uint %i1x_<index> %count_<index>"}},
    {Recompile_VPkI16, ShaderInstructionType::VPkAshrrevI16, ShaderInstructionFormat::SVdstSVsrc0SVsrc1, {"%count_<index> = OpBitwiseAnd %uint %i0x_<index> %<uint_15>\n%t_<index> = OpShiftRightArithmetic %uint %i1x_<index> %count_<index>", "s"}},
    {Recompile_VPkI16, ShaderInstructionType::VPkMaxI16, ShaderInstructionFormat::SVdstSVsrc0SVsrc1, {"%t_<index> = OpExtInst %uint %GLSL_std_450 SMax %i0x_<index> %i1x_<index>", "s"}},
    {Recompile_VPkI16, ShaderInstructionType::VPkMinI16, ShaderInstructionFormat::SVdstSVsrc0SVsrc1, {"%t_<index> = OpExtInst %uint %GLSL_std_450 SMin %i0x_<index> %i1x_<index>", "s"}},
    {Recompile_VPkI16, ShaderInstructionType::VPkAddU16, ShaderInstructionFormat::SVdstSVsrc0SVsrc1, {"%t_<index> = OpIAdd %uint %i0x_<index> %i1x_<index>"}},
    {Recompile_VPkI16, ShaderInstructionType::VPkSubU16, ShaderInstructionFormat::SVdstSVsrc0SVsrc1, {"%t_<index> = OpISub %uint %i0x_<index> %i1x_<index>"}},
    {Recompile_VPkI16, ShaderInstructionType::VPkMaxU16, ShaderInstructionFormat::SVdstSVsrc0SVsrc1, {"%t_<index> = OpExtInst %uint %GLSL_std_450 UMax %i0x_<index> %i1x_<index>"}},
    {Recompile_VPkI16, ShaderInstructionType::VPkMinU16, ShaderInstructionFormat::SVdstSVsrc0SVsrc1, {"%t_<index> = OpExtInst %uint %GLSL_std_450 UMin %i0x_<index> %i1x_<index>"}},
    {Recompile_VDot2cF32F16_VdstVsrc0Vsrc1Vsrc2, ShaderInstructionType::VDot2cF32F16, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2, {""}},
    {Recompile_VDot4cI32I8_VdstVsrc0Vsrc1Vsrc2,  ShaderInstructionType::VDot4cI32I8,  ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2, {""}},
	{Recompile_VCubetcF32_VdstVsrc0Vsrc1Vsrc2,   ShaderInstructionType::VCubetcF32, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,  {""}},
	{Recompile_VCubescF32_VdstVsrc0Vsrc1Vsrc2,   ShaderInstructionType::VCubescF32, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,  {""}},
	{Recompile_VCubeIdF32_VdstVsrc0Vsrc1Vsrc2,   ShaderInstructionType::VCubeIdF32, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,  {""}},
	{Recompile_VCubeMaF32_VdstVsrc0Vsrc1Vsrc2,   ShaderInstructionType::VCubeMaF32, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,  {""}},
    {Recompile_V_XXX_F32_VdstVsrc0Vsrc1Vsrc2,  ShaderInstructionType::VMadakF32,  ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,  {"%t_<index> = OpExtInst %float %GLSL_std_450 Fma %t0_<index> %t1_<index> %t2_<index>"}},
    {Recompile_V_XXX_F32_VdstVsrc0Vsrc1Vsrc2,  ShaderInstructionType::VMadmkF32,  ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,  {"%t_<index> = OpExtInst %float %GLSL_std_450 Fma %t0_<index> %t1_<index> %t2_<index>"}},
    {Recompile_VMinMax3F32_VdstVsrc0Vsrc1Vsrc2, ShaderInstructionType::VMax3F32,   ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,  {"FMax"}},
    {Recompile_VMinMax3F32_VdstVsrc0Vsrc1Vsrc2, ShaderInstructionType::VMin3F32,   ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,  {"FMin"}},
	{Recompile_V_XXX_I32_VdstVsrc0Vsrc1Vsrc2, ShaderInstructionType::VMin3I32, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,
	 {"%tm_<index> = OpExtInst %int %GLSL_std_450 SMin %t0_<index> %t1_<index>",
	  "%t_<index> = OpExtInst %int %GLSL_std_450 SMin %tm_<index> %t2_<index>"}},
	{Recompile_V_XXX_U32_VdstVsrc0Vsrc1Vsrc2, ShaderInstructionType::VMin3U32, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,
	 {"%tm_<index> = OpExtInst %uint %GLSL_std_450 UMin %t0_<index> %t1_<index>",
	  "%t_<index> = OpExtInst %uint %GLSL_std_450 UMin %tm_<index> %t2_<index>"}},
    {Recompile_VMinMax3F32_VdstVsrc0Vsrc1Vsrc2, ShaderInstructionType::VMed3F32,   ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,  {"Med3"}},
	{Recompile_V_XXX_I32_VdstVsrc0Vsrc1Vsrc2, ShaderInstructionType::VMed3I32, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,
	 {"%t3_<index> = OpExtInst %int %GLSL_std_450 SMin %t0_<index> %t1_<index>",
	  "%t4_<index> = OpExtInst %int %GLSL_std_450 SMax %t0_<index> %t1_<index>",
	  "%t5_<index> = OpExtInst %int %GLSL_std_450 SMin %t4_<index> %t2_<index>",
	  "%t_<index> = OpExtInst %int %GLSL_std_450 SMax %t3_<index> %t5_<index>"}},
	{Recompile_V_XXX_U32_VdstVsrc0Vsrc1Vsrc2, ShaderInstructionType::VMed3U32, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,
	 {"%t3_<index> = OpExtInst %uint %GLSL_std_450 UMin %t0_<index> %t1_<index>",
	  "%t4_<index> = OpExtInst %uint %GLSL_std_450 UMax %t0_<index> %t1_<index>",
	  "%t5_<index> = OpExtInst %uint %GLSL_std_450 UMin %t4_<index> %t2_<index>",
	  "%t_<index> = OpExtInst %uint %GLSL_std_450 UMax %t3_<index> %t5_<index>"}},
	{Recompile_V_XXX_I32_VdstVsrc0Vsrc1Vsrc2, ShaderInstructionType::VMax3I32, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,
	 {"%tm_<index> = OpExtInst %int %GLSL_std_450 SMax %t0_<index> %t1_<index>",
	  "%t_<index> = OpExtInst %int %GLSL_std_450 SMax %tm_<index> %t2_<index>"}},
	{Recompile_V_XXX_U32_VdstVsrc0Vsrc1Vsrc2, ShaderInstructionType::VMax3U32, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,
	 {"%tm_<index> = OpExtInst %uint %GLSL_std_450 UMax %t0_<index> %t1_<index>",
	  "%t_<index> = OpExtInst %uint %GLSL_std_450 UMax %tm_<index> %t2_<index>"}},
    {Recompile_V_XXX_U32_VdstVsrc0Vsrc1Vsrc2,  ShaderInstructionType::VSadU32,    ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,  {"%td_<index> = OpFunctionCall %uint %abs_diff %t0_<index> %t1_<index>",
                                                                                                                                  "%t_<index> = OpIAdd %uint %td_<index> %t2_<index>"}},
	// SAD family (RDNA2 ISA 12.12): unsigned absolute differences of the bytes or halves of src0 and src1,
	// summed and accumulated into src2; v_msad_u8 drops the bytes whose src1 (reference) byte is zero.
	{Recompile_V_XXX_U32_VdstVsrc0Vsrc1Vsrc2, ShaderInstructionType::VSadU8, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,
	 {KYTY_SAD_PART(0, 0, 8) KYTY_SAD_PART(1, 8, 8), KYTY_SAD_PART(2, 16, 8) KYTY_SAD_PART(3, 24, 8), KYTY_SAD_SUM4("sd"),
	  "%t_<index> = OpIAdd %uint %ss_<index> %t2_<index>"}},
	{Recompile_V_XXX_U32_VdstVsrc0Vsrc1Vsrc2, ShaderInstructionType::VSadHiU8, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,
	 {KYTY_SAD_PART(0, 0, 8) KYTY_SAD_PART(1, 8, 8), KYTY_SAD_PART(2, 16, 8) KYTY_SAD_PART(3, 24, 8), KYTY_SAD_SUM4("sd"),
	  "%sh_<index> = OpShiftLeftLogical %uint %ss_<index> %uint_16\n"
	  "%t_<index> = OpIAdd %uint %sh_<index> %t2_<index>"}},
	{Recompile_V_XXX_U32_VdstVsrc0Vsrc1Vsrc2, ShaderInstructionType::VMsadU8, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,
	 {KYTY_SAD_PART(0, 0, 8) KYTY_SAD_MASK(0) KYTY_SAD_PART(1, 8, 8) KYTY_SAD_MASK(1),
	  KYTY_SAD_PART(2, 16, 8) KYTY_SAD_MASK(2) KYTY_SAD_PART(3, 24, 8) KYTY_SAD_MASK(3), KYTY_SAD_SUM4("sm"),
	  "%t_<index> = OpIAdd %uint %ss_<index> %t2_<index>"}},
	{Recompile_V_XXX_U32_VdstVsrc0Vsrc1Vsrc2, ShaderInstructionType::VSadU16, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,
	 {KYTY_SAD_PART(0, 0, 16) KYTY_SAD_PART(1, 16, 16), "%ss_<index> = OpIAdd %uint %sd0_<index> %sd1_<index>",
	  "%t_<index> = OpIAdd %uint %ss_<index> %t2_<index>"}},
    {RecompileBitfieldExtract32,             ShaderInstructionType::VBfeU32,    ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,  {"%to_<index> = OpBitwiseAnd %uint %t1_<index> %uint_31",
                                                                                                                                   "%ts_<index> = OpBitwiseAnd %uint %t2_<index> %uint_31",
                                                                                                                                   bitfield_extract_limit_b32,
                                                                                                                                   "%t_<index> = OpBitFieldUExtract %uint %t0_<index> %to_<index> %tbfe_count_<index>"}},
	// v_bfe_i32: signed bitfield extract; offset/width masked to 5 bits like u32 form.
	// RecompilerFunc param array is fixed at 4 strings — pack intermediate ops.
	{RecompileBitfieldExtract32, ShaderInstructionType::VBfeI32, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,
	 {"%to_<index> = OpBitwiseAnd %uint %t1_<index> %uint_31", "%ts_<index> = OpBitwiseAnd %uint %t2_<index> %uint_31",
	  bitfield_extract_limit_b32,
	  "%ti0_<index> = OpBitcast %int %t0_<index>\n"
	  "%tr_<index> = OpBitFieldSExtract %int %ti0_<index> %to_<index> %tbfe_count_<index>\n"
	  "%t_<index> = OpBitcast %uint %tr_<index>"}},
	// v_bfi_b32: dst = (src0 & src1) | (~src0 & src2)
	{Recompile_V_XXX_U32_VdstVsrc0Vsrc1Vsrc2, ShaderInstructionType::VBfiB32, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,
	 {"%ta_<index> = OpBitwiseAnd %uint %t0_<index> %t1_<index>", "%tn_<index> = OpNot %uint %t0_<index>",
	  "%tb_<index> = OpBitwiseAnd %uint %tn_<index> %t2_<index>",
	  "%t_<index> = OpBitwiseOr %uint %ta_<index> %tb_<index>"}},
	{Recompile_VCvtPkU8F32_VdstVsrc0Vsrc1Vsrc2, ShaderInstructionType::VCvtPkU8F32, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2, {""}},
	{Recompile_V_XXX_U32_VdstVsrc0Vsrc1Vsrc2, ShaderInstructionType::VLshlAddU32, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,
	 {"%ts_<index> = OpBitwiseAnd %uint %t1_<index> %uint_31", "%tm_<index> = OpShiftLeftLogical %uint %t0_<index> %ts_<index>",
	  "%t_<index> = OpIAdd %uint %tm_<index> %t2_<index>"}},
	{Recompile_V_XXX_U32_VdstVsrc0Vsrc1Vsrc2, ShaderInstructionType::VAddLshlU32, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,
	 {"%tm_<index> = OpIAdd %uint %t0_<index> %t1_<index>", "%ts_<index> = OpBitwiseAnd %uint %t2_<index> %uint_31",
	  "%t_<index> = OpShiftLeftLogical %uint %tm_<index> %ts_<index>"}},
	{Recompile_V_XXX_U32_VdstVsrc0Vsrc1Vsrc2, ShaderInstructionType::VXadU32, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,
	 {"%tx_<index> = OpBitwiseXor %uint %t0_<index> %t1_<index>", "%t_<index> = OpIAdd %uint %tx_<index> %t2_<index>"}},
	{Recompile_V_XXX_U32_VdstVsrc0Vsrc1Vsrc2, ShaderInstructionType::VAndOrB32, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,
	 {"%tm_<index> = OpBitwiseAnd %uint %t0_<index> %t1_<index>", "%t_<index> = OpBitwiseOr %uint %tm_<index> %t2_<index>"}},
	// v_or3_b32: dst = src0 | src1 | src2 (chained binary ors).
	{Recompile_V_XXX_U32_VdstVsrc0Vsrc1Vsrc2, ShaderInstructionType::VOr3B32, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,
	 {"%ts_<index> = OpBitwiseOr %uint %t0_<index> %t1_<index>", "%t_<index> = OpBitwiseOr %uint %ts_<index> %t2_<index>"}},
	{Recompile_V_XXX_U32_VdstVsrc0Vsrc1Vsrc2, ShaderInstructionType::VLshlOrB32, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,
	 {"%ts_<index> = OpBitwiseAnd %uint %t1_<index> %uint_31", "%tm_<index> = OpShiftLeftLogical %uint %t0_<index> %ts_<index>",
	  "%t_<index> = OpBitwiseOr %uint %tm_<index> %t2_<index>"}},
	// v_add3_u32: dst = src0 + src1 + src2 (wraps as uint).
	{Recompile_V_XXX_U32_VdstVsrc0Vsrc1Vsrc2, ShaderInstructionType::VAdd3U32, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,
	 {"%ts_<index> = OpIAdd %uint %t0_<index> %t1_<index>", "%t_<index> = OpIAdd %uint %ts_<index> %t2_<index>"}},
    {Recompile_V_XXX_U32_VdstVsrc0Vsrc1Vsrc2,  ShaderInstructionType::VMadU32U24, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,  {"%tu0_<index> = OpBitwiseAnd %uint %t0_<index> %uint_0x00ffffff",
                                                                                                                                  "%tu1_<index> = OpBitwiseAnd %uint %t1_<index> %uint_0x00ffffff",
                                                                                                                                  "%tm_<index> = OpFunctionCall %uint %mul_lo_uint %tu0_<index> %tu1_<index>",
                                                                                                                                  "%t_<index> = OpIAdd %uint %tm_<index> %t2_<index>"}},
	{RecompileIntegerTernary32, ShaderInstructionType::VXor3B32, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,
	 {"%tx_<index> = OpBitwiseXor %uint %t0_<index> %t1_<index>", "%t_<index> = OpBitwiseXor %uint %tx_<index> %t2_<index>"}},
	// v_alignbit_b32: dst = low dword of ({src0, src1} >> src2[4:0]); a zero shift returns src1.
	{RecompileIntegerTernary32, ShaderInstructionType::VAlignbitB32, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,
	 {"%ts_<index> = OpBitwiseAnd %uint %t2_<index> %uint_31\n"
	  "%tz_<index> = OpIEqual %bool %ts_<index> %uint_0",
	  "%tr_<index> = OpISub %uint %uint_32 %ts_<index>\n"
	  "%tl_<index> = OpBitwiseAnd %uint %tr_<index> %uint_31",
	  "%tlo_<index> = OpShiftRightLogical %uint %t1_<index> %ts_<index>\n"
	  "%thi_<index> = OpShiftLeftLogical %uint %t0_<index> %tl_<index>\n"
	  "%to_<index> = OpBitwiseOr %uint %tlo_<index> %thi_<index>",
	  "%t_<index> = OpSelect %uint %tz_<index> %t1_<index> %to_<index>"}},
	// v_alignbyte_b32: the same funnel shift by whole bytes, 8 * src2[1:0].
	{RecompileIntegerTernary32, ShaderInstructionType::VAlignbyteB32, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,
	 {"%tb_<index> = OpBitwiseAnd %uint %t2_<index> %uint_3\n"
	  "%ts_<index> = OpShiftLeftLogical %uint %tb_<index> %uint_3\n"
	  "%tz_<index> = OpIEqual %bool %ts_<index> %uint_0",
	  "%tr_<index> = OpISub %uint %uint_32 %ts_<index>\n"
	  "%tl_<index> = OpBitwiseAnd %uint %tr_<index> %uint_31",
	  "%tlo_<index> = OpShiftRightLogical %uint %t1_<index> %ts_<index>\n"
	  "%thi_<index> = OpShiftLeftLogical %uint %t0_<index> %tl_<index>\n"
	  "%to_<index> = OpBitwiseOr %uint %tlo_<index> %thi_<index>",
	  "%t_<index> = OpSelect %uint %tz_<index> %t1_<index> %to_<index>"}},
	{RecompileVPermB32, ShaderInstructionType::VPermB32, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2, {""}},
	// v_mad_i32_i24: dst = sext(src0[23:0]) * sext(src1[23:0]) + src2, low 32 bits.
	{RecompileIntegerTernary32, ShaderInstructionType::VMadI32I24, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,
	 {"%ti0_<index> = OpBitFieldSExtract %uint %t0_<index> %uint_0 %uint_24",
	  "%ti1_<index> = OpBitFieldSExtract %uint %t1_<index> %uint_0 %uint_24",
	  "%tm_<index> = OpIMul %uint %ti0_<index> %ti1_<index>", "%t_<index> = OpIAdd %uint %tm_<index> %t2_<index>"}},
	// v_mad_u32_u16: dst = src0[15:0] * src1[15:0] + src2.
	{RecompileIntegerTernary32, ShaderInstructionType::VMadU32U16, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,
	 {"%tu0_<index> = OpBitwiseAnd %uint %t0_<index> %uint_0x0000ffff",
	  "%tu1_<index> = OpBitwiseAnd %uint %t1_<index> %uint_0x0000ffff",
	  "%tm_<index> = OpIMul %uint %tu0_<index> %tu1_<index>", "%t_<index> = OpIAdd %uint %tm_<index> %t2_<index>"}},
	// v_mad_i32_i16: dst = sext(src0[15:0]) * sext(src1[15:0]) + src2.
	{RecompileIntegerTernary32, ShaderInstructionType::VMadI32I16, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2,
	 {"%ti0_<index> = OpBitFieldSExtract %uint %t0_<index> %uint_0 %uint_16",
	  "%ti1_<index> = OpBitFieldSExtract %uint %t1_<index> %uint_0 %uint_16",
	  "%tm_<index> = OpIMul %uint %ti0_<index> %ti1_<index>", "%t_<index> = OpIAdd %uint %tm_<index> %t2_<index>"}},
	{RecompileVLerpU8, ShaderInstructionType::VLerpU8, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2, {""}},

	    // clang-format on
	};

	static Core::Hashmap<ShaderInstructionTypeFormat, const RecompilerFunc*>* map = nullptr;

	if (map == nullptr)
	{
		map = new Core::Hashmap<ShaderInstructionTypeFormat, const RecompilerFunc*>();

		for (const auto& func: g_recomp_func)
		{
			ShaderInstructionTypeFormat p = {func.type, func.format};
			EXIT_IF(map->Contains(p));
			map->Put(p, &func);
		}
	}

	ShaderInstructionTypeFormat p = {type, format};

	return map->Get(p, nullptr);
}

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
