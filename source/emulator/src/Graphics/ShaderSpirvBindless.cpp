#include "ShaderSpirvInternal.h"

#include "Emulator/Graphics/Shader.h"
#include "Emulator/Log.h"

#include <algorithm>
#include <cinttypes>
#include <set>
#include <vector>

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {

namespace {

struct BindlessTypeNames
{
	// Image & SampledImage names (reusing regular set types when already declared so SPIR-V never duplicates OpTypeImage).
	const char* img_2df      = "BindlessImg2DF";
	const char* smp_2df      = "BindlessSmp2DF";
	bool        decl_2df     = true;
	const char* img_2daf     = "BindlessImg2DAF";
	const char* smp_2daf     = "BindlessSmp2DAF";
	bool        decl_2daf    = true;
	const char* img_3df      = "BindlessImg3DF";
	const char* smp_3df      = "BindlessSmp3DF";
	bool        decl_3df     = true;
	const char* img_2du      = "BindlessImg2DU";
	const char* smp_2du      = "BindlessSmp2DU";
	bool        decl_2du     = true;
	const char* img_2dau     = "BindlessImg2DAU";
	const char* smp_2dau     = "BindlessSmp2DAU";
	bool        decl_2dau    = true;
	const char* img_3du      = "BindlessImg3DU";
	const char* smp_3du      = "BindlessSmp3DU";
	bool        decl_3du     = true;
	const char* img_2dd      = "BindlessImg2DD";
	const char* smp_2dd      = "BindlessSmp2DD";
	bool        decl_2dd     = true;
	const char* img_2dad     = "BindlessImg2DAD";
	const char* smp_2dad     = "BindlessSmp2DAD";
	bool        decl_2dad    = true;
	const char* sampler      = "BindlessSampler";
	bool        decl_sampler = true;
};

BindlessTypeNames ResolveBindlessTypes(const ShaderBindResources* bind)
{
	BindlessTypeNames t {};
	if (bind == nullptr)
	{
		return t;
	}
	const bool uint_images = UsesUnsignedIntegerImages(bind);
	const bool mixed       = UsesMixedSampledImageNumericTypes(bind);
	if (bind->textures2D.textures2d_sampled_num > 0)
	{
		if (uint_images)
		{
			t.img_2du  = "ImageS";
			t.smp_2du  = "SampledImage";
			t.decl_2du = false;
		} else
		{
			t.img_2df  = "ImageS";
			t.smp_2df  = "SampledImage";
			t.decl_2df = false;
			if (mixed)
			{
				t.img_2du  = "ImageU";
				t.smp_2du  = "SampledImageU";
				t.decl_2du = false;
			}
		}
	}
	if (bind->textures2D.textures2d_array_sampled_num > 0)
	{
		if (uint_images)
		{
			t.img_2dau  = "ImageSA";
			t.smp_2dau  = "SampledImageA";
			t.decl_2dau = false;
		} else
		{
			t.img_2daf  = "ImageSA";
			t.smp_2daf  = "SampledImageA";
			t.decl_2daf = false;
			if (mixed)
			{
				t.img_2dau  = "ImageUA";
				t.smp_2dau  = "SampledImageUA";
				t.decl_2dau = false;
			}
		}
	}
	if (bind->textures2D.textures3d_sampled_num > 0)
	{
		if (uint_images)
		{
			t.img_3du  = "ImageS3D";
			t.smp_3du  = "SampledImage3D";
			t.decl_3du = false;
		} else
		{
			t.img_3df  = "ImageS3D";
			t.smp_3df  = "SampledImage3D";
			t.decl_3df = false;
			if (mixed)
			{
				t.img_3du  = "ImageU3D";
				t.smp_3du  = "SampledImageU3D";
				t.decl_3du = false;
			}
		}
	}
	if (bind->textures2D.textures2d_sampled_depth_num > 0)
	{
		t.img_2dd  = "ImageSD";
		t.smp_2dd  = "SampledImageD";
		t.decl_2dd = false;
	}
	if (bind->samplers.samplers_num > 0)
	{
		t.sampler      = "Sampler";
		t.decl_sampler = false;
	}
	return t;
}

uint32_t BindlessEnabledComponents(const ShaderInstruction& inst)
{
	if (inst.type == ShaderInstructionType::ImageGather4 || inst.type == ShaderInstructionType::ImageGather4C)
	{
		return 0xfu;
	}
	if (inst.mimg_dmask != 0u)
	{
		return inst.mimg_dmask;
	}
	switch (inst.format)
	{
		case ShaderInstructionFormat::Vdata1Vaddr3StSsDmask1:
		case ShaderInstructionFormat::Vdata1Vaddr4StSsDmask1: return 0x1u;
		case ShaderInstructionFormat::Vdata1Vaddr3StSsDmask2: return 0x2u;
		case ShaderInstructionFormat::Vdata1Vaddr3StSsDmask4: return 0x4u;
		case ShaderInstructionFormat::Vdata1Vaddr3StSsDmask8: return 0x8u;
		case ShaderInstructionFormat::Vdata2Vaddr3StSsDmask3: return 0x3u;
		case ShaderInstructionFormat::Vdata2Vaddr3StSsDmask5: return 0x5u;
		case ShaderInstructionFormat::Vdata2Vaddr3StSsDmask9: return 0x9u;
		case ShaderInstructionFormat::Vdata2Vaddr3StSsDmaskA: return 0xau;
		case ShaderInstructionFormat::Vdata2Vaddr3StSsDmaskC: return 0xcu;
		case ShaderInstructionFormat::Vdata3Vaddr3StSsDmask7:
		case ShaderInstructionFormat::Vdata3Vaddr4StSsDmask7: return 0x7u;
		case ShaderInstructionFormat::Vdata3Vaddr3StSsDmaskB: return 0xbu;
		case ShaderInstructionFormat::Vdata3Vaddr3StSsDmaskD: return 0xdu;
		case ShaderInstructionFormat::Vdata4Vaddr3StSsDmaskF:
		case ShaderInstructionFormat::Vdata4Vaddr3StDmaskF: return 0xfu;
		default: return 0u;
	}
}

uint32_t BindlessGatherComponent(uint32_t dmask)
{
	for (uint32_t c = 0; c < 4u; ++c)
	{
		if ((dmask & (1u << c)) != 0u)
		{
			return c;
		}
	}
	return 0u;
}

bool HasAddressLane(const ShaderInstruction& inst, int lane)
{
	if (inst.mimg_address_num > 0)
	{
		return lane < inst.mimg_address_num && inst.mimg_address[lane].type == ShaderOperandType::Vgpr;
	}
	return inst.src_num > 0 && inst.src[0].type == ShaderOperandType::Vgpr && lane < inst.src[0].size;
}

// Emits deduplicated miss-reporting block for slot_meta[slot] == 0.
String8 EmitBindlessMissBlock(uint32_t index, const String8& slot_id, const String8& meta_ptr_id, const Spirv* spirv)
{
	const auto acq_rel = spirv->GetConstantUint(SPIRV_DEVICE_MEMORY_ACQ_REL);
	const auto u0      = spirv->GetConstantUint(0u);
	const auto u1      = spirv->GetConstantUint(1u);
	const auto u16383  = spirv->GetConstantUint(16383u);
	const auto u_hi    = spirv->GetConstantUint(0x80000000u);
	return String8::FromPrintf(R"(
%%bl_miss_prev_%u = OpAtomicCompareExchange %%uint %s %%%s %%%s %%%s %%%s %%%s
%%bl_miss_first_%u = OpIEqual %%bool %%bl_miss_prev_%u %%%s
               OpSelectionMerge %%bl_miss_done_%u None
               OpBranchConditional %%bl_miss_first_%u %%bl_miss_push_%u %%bl_miss_done_%u
%%bl_miss_push_%u = OpLabel
%%bl_miss_cur_ptr_%u = OpAccessChain %%_ptr_StorageBuffer_uint %%bindless_miss %%int_0 %%%s
%%bl_miss_pos_%u = OpAtomicIAdd %%uint %%bl_miss_cur_ptr_%u %%%s %%%s %%%s
%%bl_miss_ridx_%u = OpBitwiseAnd %%uint %%bl_miss_pos_%u %%%s
%%bl_miss_rent_%u = OpIAdd %%uint %%bl_miss_ridx_%u %%%s
%%bl_miss_ent_ptr_%u = OpAccessChain %%_ptr_StorageBuffer_uint %%bindless_miss %%int_0 %%bl_miss_rent_%u
%%bl_miss_tagged_%u = OpBitwiseOr %%uint %s %%%s
               OpStore %%bl_miss_ent_ptr_%u %%bl_miss_tagged_%u
               OpBranch %%bl_miss_done_%u
%%bl_miss_done_%u = OpLabel
)",
	                           index, meta_ptr_id.c_str(), u1.c_str(), acq_rel.c_str(), u0.c_str(), u_hi.c_str(), u0.c_str(),
	                           index, index, u0.c_str(),
	                           index,
	                           index, index, index,
	                           index,
	                           index, u0.c_str(),
	                           index, index, u1.c_str(), acq_rel.c_str(), u1.c_str(),
	                           index, index, u16383.c_str(),
	                           index, index, u1.c_str(),
	                           index, index,
	                           index, slot_id.c_str(), u_hi.c_str(),
	                           index, index,
	                           index,
	                           index);
}

// Emits float/uint (and packed D16) stores into the instruction's VGPR destinations according to dmask.
bool EmitBindlessStores(const ShaderInstruction& inst, uint32_t index, uint32_t dmask, const String8& vec4_id, bool is_uint_vec,
                        const String8& d16_is_uint_id, const Spirv* spirv, String8* dst_source)
{
	if (inst.mimg_d16)
	{
		uint32_t comps[4] = {};
		int      count    = 0;
		for (uint32_t c = 0; c < 4u; ++c)
		{
			if ((dmask & (1u << c)) != 0u)
			{
				comps[count++] = c;
			}
		}
		const int packed = (count + 1) / 2;
		if (count == 0 || packed != inst.dst.size || d16_is_uint_id.IsEmpty() || is_uint_vec)
		{
			return false;
		}
		const auto u0  = spirv->GetConstantUint(0u);
		const auto u16 = spirv->GetConstantUint(16u);
		for (int reg = 0; reg < packed; ++reg)
		{
			const auto dst = operand_variable_to_str(inst.dst, reg);
			if (dst.type != SpirvType::Float)
			{
				return false;
			}
			const uint32_t c0   = comps[reg * 2];
			const bool     pair = (reg * 2 + 1 < count);
			const uint32_t c1   = pair ? comps[reg * 2 + 1] : c0;
			*dst_source += String8::FromPrintf(
			    "%%bl_d16_lo_%u_%d = OpCompositeExtract %%float %s %u\n"
			    "%%bl_d16_hi_%u_%d = OpCompositeExtract %%float %s %u\n"
			    "%%bl_d16_v2_%u_%d = OpCompositeConstruct %%v2float %%bl_d16_lo_%u_%d %%bl_d16_hi_%u_%d\n"
			    "%%bl_d16_fpk_%u_%d = OpExtInst %%uint %%GLSL_std_450 PackHalf2x16 %%bl_d16_v2_%u_%d\n"
			    "%%bl_d16_lou_%u_%d = OpBitcast %%uint %%bl_d16_lo_%u_%d\n"
			    "%%bl_d16_hiu_%u_%d = OpBitcast %%uint %%bl_d16_hi_%u_%d\n"
			    "%%bl_d16_upk_%u_%d = OpBitFieldInsert %%uint %%bl_d16_lou_%u_%d %%bl_d16_hiu_%u_%d %%%s %%%s\n"
			    "%%bl_d16_both_%u_%d = OpSelect %%uint %s %%bl_d16_upk_%u_%d %%bl_d16_fpk_%u_%d\n",
			    index, reg, vec4_id.c_str(), c0, index, reg, vec4_id.c_str(), c1, index, reg, index, reg, index, reg, index, reg, index,
			    reg, index, reg, index, reg, index, reg, index, reg, index, reg, index, reg, index, reg, u16.c_str(), u16.c_str(), index,
			    reg, d16_is_uint_id.c_str(), index, reg, index, reg);
			if (!pair)
			{
				*dst_source += String8::FromPrintf(
				    "%%bl_d16_bits_%u_%d = OpBitFieldUExtract %%uint %%bl_d16_both_%u_%d %%%s %%%s\n", index, reg, index, reg, u0.c_str(),
				    u16.c_str());
			} else
			{
				*dst_source += String8::FromPrintf("%%bl_d16_bits_%u_%d = OpCopyObject %%uint %%bl_d16_both_%u_%d\n", index, reg, index, reg);
			}
			*dst_source += String8::FromPrintf(
			    "%%bl_out_f_%u_%d = OpBitcast %%float %%bl_d16_bits_%u_%d\n"
			    "               OpStore %%%s %%bl_out_f_%u_%d\n",
			    index, reg, index, reg, dst.value.c_str(), index, reg);
		}
		return true;
	}
	int destination = 0;
	for (uint32_t c = 0; c < 4u; ++c)
	{
		if ((dmask & (1u << c)) == 0u)
		{
			continue;
		}
		if (destination >= inst.dst.size)
		{
			return false;
		}
		const auto dst = operand_variable_to_str(inst.dst, destination++);
		if (dst.type != SpirvType::Float)
		{
			return false;
		}
		if (is_uint_vec)
		{
			*dst_source += String8::FromPrintf(
			    "%%bl_out_u_%u_%u = OpCompositeExtract %%uint %s %u\n"
			    "%%bl_out_f_%u_%u = OpBitcast %%float %%bl_out_u_%u_%u\n"
			    "               OpStore %%%s %%bl_out_f_%u_%u\n",
			    index, c, vec4_id.c_str(), c, index, c, index, c, dst.value.c_str(), index, c);
		} else
		{
			*dst_source += String8::FromPrintf(
			    "%%bl_out_f_%u_%u = OpCompositeExtract %%float %s %u\n"
			    "               OpStore %%%s %%bl_out_f_%u_%u\n",
			    index, c, vec4_id.c_str(), c, dst.value.c_str(), index, c);
		}
	}
	return destination == inst.dst.size;
}

// Emits a single bindless image_get_resinfo across all 6 sampled image classes.
bool EmitBindlessResinfo(const ShaderInstruction& inst, uint32_t index, Spirv* spirv, String8* dst_source)
{
	const auto* bind = spirv->GetBindInfo();
	const auto  t    = ResolveBindlessTypes(bind);
	const auto  lod  = mimg_address_to_str(inst, 0);
	if (lod.type != SpirvType::Float || inst.mimg_dmask == 0u)
	{
		return false;
	}
	const int  tex_reg  = inst.src[1].register_id;
	const auto u0       = spirv->GetConstantUint(0u);
	const auto u1       = spirv->GetConstantUint(1u);
	const auto u36      = spirv->GetConstantUint(36u);
	const auto idx_str  = String8::FromPrintf("%u", index);
	const auto slot_id  = String8::FromPrintf("%%bl_slot_%u", index);
	const auto mptr_id  = String8::FromPrintf("%%bl_mptr_%u", index);

	*dst_source += String8::FromPrintf(R"(
%%bl_zero_u4_%u = OpCompositeConstruct %%v4uint %%%s %%%s %%%s %%%s
%%bl_lod_f_%u = OpLoad %%float %%%s
%%bl_lod_%u = OpBitcast %%int %%bl_lod_f_%u
%%bl_slot_%u = OpLoad %%uint %%bindless_tex_s%d
%%bl_cnt_ptr_%u = OpAccessChain %%_ptr_StorageBuffer_uint %%bindless_meta %%int_0 %%%s
%%bl_cnt_%u = OpLoad %%uint %%bl_cnt_ptr_%u
%%bl_in_range_%u = OpULessThan %%bool %%bl_slot_%u %%bl_cnt_%u
               OpSelectionMerge %%bl_range_merge_%u None
               OpBranchConditional %%bl_in_range_%u %%bl_in_range_blk_%u %%bl_entry_oob_%u
%%bl_entry_oob_%u = OpLabel
               OpBranch %%bl_range_merge_%u
%%bl_in_range_blk_%u = OpLabel
%%bl_midx_%u = OpIAdd %%uint %%bl_slot_%u %%%s
%%bl_mptr_%u = OpAccessChain %%_ptr_StorageBuffer_uint %%bindless_meta %%int_0 %%bl_midx_%u
%%bl_meta_%u = OpLoad %%uint %%bl_mptr_%u
               OpSelectionMerge %%bl_sw_merge_%u None
               OpSwitch %%bl_meta_%u %%bl_sw_def_%u 0 %%bl_sw_miss_%u 1 %%bl_sw_c1_%u 2 %%bl_sw_c2_%u 3 %%bl_sw_c3_%u 4 %%bl_sw_c4_%u 5 %%bl_sw_c5_%u 6 %%bl_sw_c6_%u
)",
	                                   index, u0.c_str(), u0.c_str(), u0.c_str(), u0.c_str(),
	                                   index, lod.value.c_str(),
	                                   index, index,
	                                   index, tex_reg,
	                                   index, u0.c_str(),
	                                   index, index,
	                                   index, index, index,
	                                   index,
	                                   index, index, index,
	                                   index, index,
	                                   index,
	                                   index, index, u36.c_str(),
	                                   index, index,
	                                   index, index,
	                                   index,
	                                   index, index, index, index, index, index, index, index, index);

	const auto emit_case = [&](int cls, const char* var_name, const char* img_type, const char* ptr_type, bool has_z)
	{
		const auto nu_slot = String8::FromPrintf("bl_nu_%u_c%d", index, cls);
		const auto img_ptr = String8::FromPrintf("bl_iptr_%u_c%d", index, cls);
		spirv->AddNonUniformDecoration(nu_slot);
		spirv->AddNonUniformDecoration(img_ptr);
		*dst_source += String8::FromPrintf(
		    "%%bl_sw_c%d_%u = OpLabel\n"
		    "%%%s = OpCopyObject %%uint %%bl_slot_%u\n"
		    "%%%s = OpAccessChain %%%s %%%s %%%s\n"
		    "%%bl_img_%u_c%d = OpLoad %%%s %%%s\n"
		    "%%bl_lvls_%u_c%d = OpImageQueryLevels %%uint %%bl_img_%u_c%d\n",
		    cls, index, nu_slot.c_str(), index, img_ptr.c_str(), ptr_type, var_name, nu_slot.c_str(), index, cls, img_type,
		    img_ptr.c_str(), index, cls, index, cls);
		if (has_z)
		{
			*dst_source += String8::FromPrintf(
			    "%%bl_sz_%u_c%d = OpImageQuerySizeLod %%v3uint %%bl_img_%u_c%d %%bl_lod_%u\n"
			    "%%bl_sx_%u_c%d = OpCompositeExtract %%uint %%bl_sz_%u_c%d 0\n"
			    "%%bl_sy_%u_c%d = OpCompositeExtract %%uint %%bl_sz_%u_c%d 1\n"
			    "%%bl_szc_%u_c%d = OpCompositeExtract %%uint %%bl_sz_%u_c%d 2\n"
			    "%%bl_res_%u_c%d = OpCompositeConstruct %%v4uint %%bl_sx_%u_c%d %%bl_sy_%u_c%d %%bl_szc_%u_c%d %%bl_lvls_%u_c%d\n"
			    "               OpBranch %%bl_sw_merge_%u\n",
			    index, cls, index, cls, index, index, cls, index, cls, index, cls, index, cls, index, cls, index, cls, index, cls, index,
			    cls, index, cls, index, cls, index, cls, index);
		} else
		{
			*dst_source += String8::FromPrintf(
			    "%%bl_sz_%u_c%d = OpImageQuerySizeLod %%v2uint %%bl_img_%u_c%d %%bl_lod_%u\n"
			    "%%bl_sx_%u_c%d = OpCompositeExtract %%uint %%bl_sz_%u_c%d 0\n"
			    "%%bl_sy_%u_c%d = OpCompositeExtract %%uint %%bl_sz_%u_c%d 1\n"
			    "%%bl_res_%u_c%d = OpCompositeConstruct %%v4uint %%bl_sx_%u_c%d %%bl_sy_%u_c%d %%%s %%bl_lvls_%u_c%d\n"
			    "               OpBranch %%bl_sw_merge_%u\n",
			    index, cls, index, cls, index, index, cls, index, cls, index, cls, index, cls, index, cls, index, cls, index, cls,
			    u1.c_str(), index, cls, index);
		}
	};

	emit_case(1, "bindless_2d_f", t.img_2df, "_ptr_UC_bl_2df", false);
	emit_case(2, "bindless_2da_f", t.img_2daf, "_ptr_UC_bl_2daf", true);
	emit_case(3, "bindless_3d_f", t.img_3df, "_ptr_UC_bl_3df", true);
	emit_case(4, "bindless_2d_u", t.img_2du, "_ptr_UC_bl_2du", false);
	emit_case(5, "bindless_2da_u", t.img_2dau, "_ptr_UC_bl_2dau", true);
	emit_case(6, "bindless_3d_u", t.img_3du, "_ptr_UC_bl_3du", true);

	*dst_source += String8::FromPrintf("%%bl_sw_miss_%u = OpLabel\n", index);
	*dst_source += EmitBindlessMissBlock(index, slot_id, mptr_id, spirv);
	*dst_source += String8::FromPrintf(R"(
               OpBranch %%bl_sw_merge_%u
%%bl_sw_def_%u = OpLabel
               OpBranch %%bl_sw_merge_%u
%%bl_sw_merge_%u = OpLabel
%%bl_sw_res_%u = OpPhi %%v4uint %%bl_res_%u_c1 %%bl_sw_c1_%u %%bl_res_%u_c2 %%bl_sw_c2_%u %%bl_res_%u_c3 %%bl_sw_c3_%u %%bl_res_%u_c4 %%bl_sw_c4_%u %%bl_res_%u_c5 %%bl_sw_c5_%u %%bl_res_%u_c6 %%bl_sw_c6_%u %%bl_zero_u4_%u %%bl_miss_done_%u %%bl_zero_u4_%u %%bl_sw_def_%u
               OpBranch %%bl_range_merge_%u
%%bl_range_merge_%u = OpLabel
%%bl_final_%u = OpPhi %%v4uint %%bl_sw_res_%u %%bl_sw_merge_%u %%bl_zero_u4_%u %%bl_entry_oob_%u
)",
	                                   index, index, index, index, index,
	                                   index, index, index, index, index, index, index, index, index, index, index, index,
	                                   index, index, index, index,
	                                   index, index, index, index, index, index, index);
	return EmitBindlessStores(inst, index, inst.mimg_dmask, String8::FromPrintf("%%bl_final_%u", index), true, {}, spirv, dst_source);
}

// Emits a single bindless image_load / image_load_mip across all 6 sampled image classes.
bool EmitBindlessLoad(const ShaderInstruction& inst, uint32_t index, Spirv* spirv, String8* dst_source)
{
	const auto* bind  = spirv->GetBindInfo();
	const auto  t     = ResolveBindlessTypes(bind);
	const auto  dmask = BindlessEnabledComponents(inst);
	if (dmask == 0u)
	{
		return false;
	}
	const auto x = mimg_address_to_str(inst, 0);
	const auto y = HasAddressLane(inst, 1) ? mimg_address_to_str(inst, 1) : SpirvValue {};
	const bool is_2d_dim = (inst.mimg_dimension == 1u);
	const bool has_z_lane = !is_2d_dim && HasAddressLane(inst, 2);
	const auto z = has_z_lane ? mimg_address_to_str(inst, 2) : SpirvValue {};
	if (x.type != SpirvType::Float)
	{
		return false;
	}
	const int  tex_reg = inst.src[1].register_id;
	const auto f0      = spirv->GetConstantFloat(0.0f);
	const auto u0      = spirv->GetConstantUint(0u);
	const auto u36     = spirv->GetConstantUint(36u);
	const auto slot_id = String8::FromPrintf("%%bl_slot_%u", index);
	const auto mptr_id = String8::FromPrintf("%%bl_mptr_%u", index);

	*dst_source += String8::FromPrintf(
	    "%%bl_zero_f4_%u = OpCompositeConstruct %%v4float %%%s %%%s %%%s %%%s\n"
	    "%%bl_xf_%u = OpLoad %%float %%%s\n"
	    "%%bl_x_%u = OpBitcast %%int %%bl_xf_%u\n",
	    index, f0.c_str(), f0.c_str(), f0.c_str(), f0.c_str(), index, x.value.c_str(), index, index);
	if (y.type == SpirvType::Float)
	{
		*dst_source += String8::FromPrintf("%%bl_yf_%u = OpLoad %%float %%%s\n%%bl_y_%u = OpBitcast %%int %%bl_yf_%u\n", index,
		                                   y.value.c_str(), index, index);
	} else
	{
		*dst_source += String8::FromPrintf("%%bl_y_%u = OpCopyObject %%int %%int_0\n", index);
	}
	if (z.type == SpirvType::Float)
	{
		*dst_source += String8::FromPrintf("%%bl_zf_%u = OpLoad %%float %%%s\n%%bl_z_%u = OpBitcast %%int %%bl_zf_%u\n", index,
		                                   z.value.c_str(), index, index);
	} else
	{
		*dst_source += String8::FromPrintf("%%bl_z_%u = OpCopyObject %%int %%int_0\n", index);
	}
	*dst_source += String8::FromPrintf(
	    "%%bl_c2_%u = OpCompositeConstruct %%v2int %%bl_x_%u %%bl_y_%u\n"
	    "%%bl_c3_%u = OpCompositeConstruct %%v3int %%bl_x_%u %%bl_y_%u %%bl_z_%u\n",
	    index, index, index, index, index, index, index);

	String8 lod_operand;
	if (inst.mimg_explicit_lod)
	{
		const int  lod_lane = is_2d_dim ? 2 : 3;
		const auto lod      = HasAddressLane(inst, lod_lane) ? mimg_address_to_str(inst, lod_lane) : SpirvValue {};
		if (lod.type != SpirvType::Float)
		{
			return false;
		}
		*dst_source += String8::FromPrintf("%%bl_lod_f_%u = OpLoad %%float %%%s\n%%bl_lod_%u = OpBitcast %%int %%bl_lod_f_%u\n", index,
		                                   lod.value.c_str(), index, index);
		lod_operand = String8::FromPrintf(" Lod %%bl_lod_%u", index);
	}

	*dst_source += String8::FromPrintf(R"(
%%bl_slot_%u = OpLoad %%uint %%bindless_tex_s%d
%%bl_cnt_ptr_%u = OpAccessChain %%_ptr_StorageBuffer_uint %%bindless_meta %%int_0 %%%s
%%bl_cnt_%u = OpLoad %%uint %%bl_cnt_ptr_%u
%%bl_in_range_%u = OpULessThan %%bool %%bl_slot_%u %%bl_cnt_%u
               OpSelectionMerge %%bl_range_merge_%u None
               OpBranchConditional %%bl_in_range_%u %%bl_in_range_blk_%u %%bl_entry_oob_%u
%%bl_entry_oob_%u = OpLabel
               OpBranch %%bl_range_merge_%u
%%bl_in_range_blk_%u = OpLabel
%%bl_midx_%u = OpIAdd %%uint %%bl_slot_%u %%%s
%%bl_mptr_%u = OpAccessChain %%_ptr_StorageBuffer_uint %%bindless_meta %%int_0 %%bl_midx_%u
%%bl_meta_%u = OpLoad %%uint %%bl_mptr_%u
               OpSelectionMerge %%bl_sw_merge_%u None
               OpSwitch %%bl_meta_%u %%bl_sw_def_%u 0 %%bl_sw_miss_%u 1 %%bl_sw_c1_%u 2 %%bl_sw_c2_%u 3 %%bl_sw_c3_%u 4 %%bl_sw_c4_%u 5 %%bl_sw_c5_%u 6 %%bl_sw_c6_%u
)",
	                                   index, tex_reg,
	                                   index, u0.c_str(),
	                                   index, index,
	                                   index, index, index,
	                                   index,
	                                   index, index, index,
	                                   index, index,
	                                   index,
	                                   index, index, u36.c_str(),
	                                   index, index,
	                                   index, index,
	                                   index,
	                                   index, index, index, index, index, index, index, index, index);

	const auto emit_case = [&](int cls, const char* var_name, const char* img_type, const char* ptr_type, bool has_z, bool is_uint)
	{
		const auto nu_slot = String8::FromPrintf("bl_nu_%u_c%d", index, cls);
		const auto img_ptr = String8::FromPrintf("bl_iptr_%u_c%d", index, cls);
		spirv->AddNonUniformDecoration(nu_slot);
		spirv->AddNonUniformDecoration(img_ptr);
		const auto coord_id = String8::FromPrintf("%%bl_%s_%u", has_z ? "c3" : "c2", index);
		*dst_source += String8::FromPrintf(
		    "%%bl_sw_c%d_%u = OpLabel\n"
		    "%%%s = OpCopyObject %%uint %%bl_slot_%u\n"
		    "%%%s = OpAccessChain %%%s %%%s %%%s\n"
		    "%%bl_img_%u_c%d = OpLoad %%%s %%%s\n",
		    cls, index, nu_slot.c_str(), index, img_ptr.c_str(), ptr_type, var_name, nu_slot.c_str(), index, cls, img_type,
		    img_ptr.c_str());
		if (is_uint)
		{
			*dst_source += String8::FromPrintf(
			    "%%bl_raw_%u_c%d = OpImageFetch %%v4uint %%bl_img_%u_c%d %s%s\n"
			    "%%bl_res_%u_c%d = OpBitcast %%v4float %%bl_raw_%u_c%d\n"
			    "               OpBranch %%bl_sw_merge_%u\n",
			    index, cls, index, cls, coord_id.c_str(), lod_operand.c_str(), index, cls, index, cls, index);
		} else
		{
			*dst_source += String8::FromPrintf(
			    "%%bl_res_%u_c%d = OpImageFetch %%v4float %%bl_img_%u_c%d %s%s\n"
			    "               OpBranch %%bl_sw_merge_%u\n",
			    index, cls, index, cls, coord_id.c_str(), lod_operand.c_str(), index);
		}
	};

	emit_case(1, "bindless_2d_f", t.img_2df, "_ptr_UC_bl_2df", false, false);
	emit_case(2, "bindless_2da_f", t.img_2daf, "_ptr_UC_bl_2daf", true, false);
	emit_case(3, "bindless_3d_f", t.img_3df, "_ptr_UC_bl_3df", true, false);
	emit_case(4, "bindless_2d_u", t.img_2du, "_ptr_UC_bl_2du", false, true);
	emit_case(5, "bindless_2da_u", t.img_2dau, "_ptr_UC_bl_2dau", true, true);
	emit_case(6, "bindless_3d_u", t.img_3du, "_ptr_UC_bl_3du", true, true);

	*dst_source += String8::FromPrintf("%%bl_sw_miss_%u = OpLabel\n", index);
	*dst_source += EmitBindlessMissBlock(index, slot_id, mptr_id, spirv);
	*dst_source += String8::FromPrintf(R"(
               OpBranch %%bl_sw_merge_%u
%%bl_sw_def_%u = OpLabel
               OpBranch %%bl_sw_merge_%u
%%bl_sw_merge_%u = OpLabel
%%bl_sw_res_%u = OpPhi %%v4float %%bl_res_%u_c1 %%bl_sw_c1_%u %%bl_res_%u_c2 %%bl_sw_c2_%u %%bl_res_%u_c3 %%bl_sw_c3_%u %%bl_res_%u_c4 %%bl_sw_c4_%u %%bl_res_%u_c5 %%bl_sw_c5_%u %%bl_res_%u_c6 %%bl_sw_c6_%u %%bl_zero_f4_%u %%bl_miss_done_%u %%bl_zero_f4_%u %%bl_sw_def_%u
)",
	                                   index, index, index, index, index,
	                                   index, index, index, index, index, index, index, index, index, index, index, index,
	                                   index, index, index, index);
	if (inst.mimg_d16)
	{
		*dst_source += String8::FromPrintf(
		    "%%bl_sw_is_u_%u = OpPhi %%bool %%false %%bl_sw_c1_%u %%false %%bl_sw_c2_%u %%false %%bl_sw_c3_%u %%true %%bl_sw_c4_%u %%true %%bl_sw_c5_%u %%true %%bl_sw_c6_%u %%false %%bl_miss_done_%u %%false %%bl_sw_def_%u\n",
		    index, index, index, index, index, index, index, index, index);
	}
	*dst_source += String8::FromPrintf(R"(
               OpBranch %%bl_range_merge_%u
%%bl_range_merge_%u = OpLabel
%%bl_final_%u = OpPhi %%v4float %%bl_sw_res_%u %%bl_sw_merge_%u %%bl_zero_f4_%u %%bl_entry_oob_%u
)",
	                                   index, index, index, index, index, index, index);
	String8 d16_is_u;
	if (inst.mimg_d16)
	{
		*dst_source += String8::FromPrintf("%%bl_final_u_%u = OpPhi %%bool %%bl_sw_is_u_%u %%bl_sw_merge_%u %%false %%bl_entry_oob_%u\n",
		                                   index, index, index, index);
		d16_is_u = String8::FromPrintf("%%bl_final_u_%u", index);
	}

	return EmitBindlessStores(inst, index, dmask, String8::FromPrintf("%%bl_final_%u", index), false, d16_is_u, spirv, dst_source);
}

// Emits bindless image_sample* and image_gather4* (bindless T# and/or bindless S#).
bool EmitBindlessSampleOrGather(const ShaderInstruction& inst, uint32_t index, const ShaderBindlessHeapConsumer& consumer, Spirv* spirv,
                                String8* dst_source)
{
	const auto* bind  = spirv->GetBindInfo();
	const auto  t     = ResolveBindlessTypes(bind);
	const auto  dmask = BindlessEnabledComponents(inst);
	if (dmask == 0u || !consumer.bindless_texture)
	{
		// Bindless-sampler-only on a static T# is not yet needed; fail closed if ever hit.
		return false;
	}

	const bool is_gather = (inst.type == ShaderInstructionType::ImageGather4 || inst.type == ShaderInstructionType::ImageGather4C);
	const bool is_dref =
	    (inst.type == ShaderInstructionType::ImageSampleDrefLz || inst.type == ShaderInstructionType::ImageGather4C);
	const bool is_bias   = (inst.type == ShaderInstructionType::ImageSampleB);
	const bool is_offset = (inst.type == ShaderInstructionType::ImageSampleLzO || inst.type == ShaderInstructionType::ImageSampleO ||
	                        (is_gather && inst.mimg_offset));
	const bool is_grad   = (inst.type == ShaderInstructionType::ImageSampleD || inst.type == ShaderInstructionType::ImageSampleCd);
	const bool is_lod    = (inst.type == ShaderInstructionType::ImageSampleL || (is_gather && inst.mimg_explicit_lod));
	const bool is_lz = (inst.type == ShaderInstructionType::ImageSampleLz || inst.type == ShaderInstructionType::ImageSampleLzO ||
	                    inst.type == ShaderInstructionType::ImageSampleDrefLz);
	const bool is_implicit = (inst.type == ShaderInstructionType::ImageSample || inst.type == ShaderInstructionType::ImageSampleO ||
	                          inst.type == ShaderInstructionType::ImageSampleB);
	const bool is_cube     = (inst.mimg_dimension == 3u);
	const bool is_3coord =
	    (inst.mimg_dimension == 2u || inst.mimg_dimension == 3u || inst.mimg_dimension == 5u);

	// Decode RDNA2 MIMG address lane layout (Table 43):
	// [offset] [bias] [dref] [ddx, ddy] x, y[, z] [lod]
	int lane = 0;
	int offset_lane = -1;
	int bias_lane   = -1;
	int dref_lane   = -1;
	int grad_lane   = -1;
	if (is_offset) { offset_lane = lane++; }
	if (is_bias) { bias_lane = lane++; }
	if (is_dref) { dref_lane = lane++; }
	if (is_grad)
	{
		grad_lane = lane;
		lane += is_3coord ? 6 : 4;
	}
	const int x_lane = lane++;
	const int y_lane = lane++;
	const int z_lane = is_3coord ? lane++ : -1;
	const int lod_lane = is_lod ? lane++ : -1;

	if (!HasAddressLane(inst, x_lane) || !HasAddressLane(inst, y_lane))
	{
		return false;
	}
	const auto x_op = mimg_address_to_str(inst, x_lane);
	const auto y_op = mimg_address_to_str(inst, y_lane);
	if (x_op.type != SpirvType::Float || y_op.type != SpirvType::Float)
	{
		return false;
	}
	const auto f0    = spirv->GetConstantFloat(0.0f);
	const auto f1    = spirv->GetConstantFloat(1.0f);
	const auto u0    = spirv->GetConstantUint(0u);
	const auto u1    = spirv->GetConstantUint(1u);
	const auto u4    = spirv->GetConstantUint(4u);
	const auto u5    = spirv->GetConstantUint(5u);
	const auto u31   = spirv->GetConstantUint(31u);
	const auto u36   = spirv->GetConstantUint(36u);
	const int  treg  = inst.src[1].register_id;
	const int  sreg  = inst.src[2].register_id;

	*dst_source += String8::FromPrintf("%%bl_zero_f4_%u = OpCompositeConstruct %%v4float %%%s %%%s %%%s %%%s\n", index, f0.c_str(),
	                                   f0.c_str(), f0.c_str(), f0.c_str());
	if (is_cube)
	{
		*dst_source += String8::FromPrintf(
		    "%%bl_xraw_%u = OpLoad %%float %%%s\n%%bl_yraw_%u = OpLoad %%float %%%s\n"
		    "%%bl_cx_%u = OpFSub %%float %%bl_xraw_%u %%%s\n%%bl_cy_%u = OpFSub %%float %%bl_yraw_%u %%%s\n",
		    index, x_op.value.c_str(), index, y_op.value.c_str(), index, index, f1.c_str(), index, index, f1.c_str());
	} else
	{
		*dst_source += String8::FromPrintf("%%bl_cx_%u = OpLoad %%float %%%s\n%%bl_cy_%u = OpLoad %%float %%%s\n", index,
		                                   x_op.value.c_str(), index, y_op.value.c_str());
	}
	if (z_lane >= 0 && HasAddressLane(inst, z_lane))
	{
		const auto z_op = mimg_address_to_str(inst, z_lane);
		*dst_source += EmitSampledImageLayerLoad(spirv, inst, String8::FromPrintf("bl_cz_%u", index), z_op.value);
	} else
	{
		*dst_source += String8::FromPrintf("%%bl_cz_%u = OpCopyObject %%float %%%s\n", index, f0.c_str());
	}
	*dst_source += String8::FromPrintf(
	    "%%bl_uv2_%u = OpCompositeConstruct %%v2float %%bl_cx_%u %%bl_cy_%u\n"
	    "%%bl_uv3_%u = OpCompositeConstruct %%v3float %%bl_cx_%u %%bl_cy_%u %%bl_cz_%u\n",
	    index, index, index, index, index, index, index);

	// Optional operands evaluated ABOVE the per-lane bindless guard (especially derivatives!).
	if (dref_lane >= 0)
	{
		if (!HasAddressLane(inst, dref_lane))
		{
			return false;
		}
		const auto dref_op = mimg_address_to_str(inst, dref_lane);
		*dst_source += String8::FromPrintf("%%bl_dref_%u = OpLoad %%float %%%s\n", index, dref_op.value.c_str());
	}
	if (offset_lane >= 0)
	{
		if (!HasAddressLane(inst, offset_lane))
		{
			return false;
		}
		const auto off_op = mimg_address_to_str(inst, offset_lane);
		const auto i0     = spirv->GetConstantInt(0);
		const auto i6     = spirv->GetConstantInt(6);
		const auto i8     = spirv->GetConstantInt(8);
		*dst_source += String8::FromPrintf(
		    "%%bl_off_f_%u = OpLoad %%float %%%s\n"
		    "%%bl_off_i_%u = OpBitcast %%int %%bl_off_f_%u\n"
		    "%%bl_off_x_%u = OpBitFieldSExtract %%int %%bl_off_i_%u %%%s %%%s\n"
		    "%%bl_off_y_%u = OpBitFieldSExtract %%int %%bl_off_i_%u %%%s %%%s\n"
		    "%%bl_off_v2i_%u = OpCompositeConstruct %%v2int %%bl_off_x_%u %%bl_off_y_%u\n"
		    "%%bl_off_v2f_%u = OpConvertSToF %%v2float %%bl_off_v2i_%u\n",
		    index, off_op.value.c_str(), index, index, index, index, i0.c_str(), i6.c_str(), index, index, i8.c_str(), i6.c_str(), index,
		    index, index, index, index);
	}
	if (lod_lane >= 0)
	{
		if (!HasAddressLane(inst, lod_lane))
		{
			return false;
		}
		const auto lod_op = mimg_address_to_str(inst, lod_lane);
		*dst_source += String8::FromPrintf("%%bl_slod_%u = OpLoad %%float %%%s\n", index, lod_op.value.c_str());
	}
	if (is_grad)
	{
		const int  n = is_3coord ? 3 : 2;
		for (int c = 0; c < n; ++c)
		{
			if (!HasAddressLane(inst, grad_lane + c) || !HasAddressLane(inst, grad_lane + n + c))
			{
				return false;
			}
			const auto dx = mimg_address_to_str(inst, grad_lane + c);
			const auto dy = mimg_address_to_str(inst, grad_lane + n + c);
			*dst_source += String8::FromPrintf("%%bl_gdx_%u_%d = OpLoad %%float %%%s\n%%bl_gdy_%u_%d = OpLoad %%float %%%s\n", index, c,
			                                   dx.value.c_str(), index, c, dy.value.c_str());
		}
		*dst_source += String8::FromPrintf(
		    "%%bl_dpdx2_%u = OpCompositeConstruct %%v2float %%bl_gdx_%u_0 %%bl_gdx_%u_1\n"
		    "%%bl_dpdy2_%u = OpCompositeConstruct %%v2float %%bl_gdy_%u_0 %%bl_gdy_%u_1\n",
		    index, index, index, index, index, index);
		if (n == 3)
		{
			*dst_source += String8::FromPrintf(
			    "%%bl_dpdx3_%u = OpCompositeConstruct %%v3float %%bl_gdx_%u_0 %%bl_gdx_%u_1 %%bl_gdx_%u_2\n"
			    "%%bl_dpdy3_%u = OpCompositeConstruct %%v3float %%bl_gdy_%u_0 %%bl_gdy_%u_1 %%bl_gdy_%u_2\n",
			    index, index, index, index, index, index, index, index);
		} else
		{
			*dst_source += String8::FromPrintf(
			    "%%bl_dpdx3_%u = OpCompositeConstruct %%v3float %%bl_gdx_%u_0 %%bl_gdx_%u_1 %%%s\n"
			    "%%bl_dpdy3_%u = OpCompositeConstruct %%v3float %%bl_gdy_%u_0 %%bl_gdy_%u_1 %%%s\n",
			    index, index, index, f0.c_str(), index, index, index, f0.c_str());
		}
	} else if (is_implicit && spirv->HostType() == ShaderType::Pixel)
	{
		// Compute derivatives ABOVE the per-lane bindless guard so gradients are well-defined.
		*dst_source += String8::FromPrintf(
		    "%%bl_raw_dpdx2_%u = OpDPdx %%v2float %%bl_uv2_%u\n"
		    "%%bl_raw_dpdy2_%u = OpDPdy %%v2float %%bl_uv2_%u\n"
		    "%%bl_raw_dpdx3_%u = OpDPdx %%v3float %%bl_uv3_%u\n"
		    "%%bl_raw_dpdy3_%u = OpDPdy %%v3float %%bl_uv3_%u\n",
		    index, index, index, index, index, index, index, index);
		if (is_bias)
		{
			if (!HasAddressLane(inst, bias_lane))
			{
				return false;
			}
			const auto bias_op = mimg_address_to_str(inst, bias_lane);
			*dst_source += String8::FromPrintf(
			    "%%bl_bias_%u = OpLoad %%float %%%s\n"
			    "%%bl_bscale_%u = OpExtInst %%float %%GLSL_std_450 Exp2 %%bl_bias_%u\n"
			    "%%bl_dpdx2_%u = OpVectorTimesScalar %%v2float %%bl_raw_dpdx2_%u %%bl_bscale_%u\n"
			    "%%bl_dpdy2_%u = OpVectorTimesScalar %%v2float %%bl_raw_dpdy2_%u %%bl_bscale_%u\n"
			    "%%bl_dpdx3_%u = OpVectorTimesScalar %%v3float %%bl_raw_dpdx3_%u %%bl_bscale_%u\n"
			    "%%bl_dpdy3_%u = OpVectorTimesScalar %%v3float %%bl_raw_dpdy3_%u %%bl_bscale_%u\n",
			    index, bias_op.value.c_str(), index, index, index, index, index, index, index, index, index, index, index, index, index,
			    index);
		} else
		{
			*dst_source += String8::FromPrintf(
			    "%%bl_dpdx2_%u = OpCopyObject %%v2float %%bl_raw_dpdx2_%u\n"
			    "%%bl_dpdy2_%u = OpCopyObject %%v2float %%bl_raw_dpdy2_%u\n"
			    "%%bl_dpdx3_%u = OpCopyObject %%v3float %%bl_raw_dpdx3_%u\n"
			    "%%bl_dpdy3_%u = OpCopyObject %%v3float %%bl_raw_dpdy3_%u\n",
			    index, index, index, index, index, index, index, index);
		}
	}

	// Validate texture slot (and bindless sampler slot when bindless_sampler is true).
	*dst_source += String8::FromPrintf(
	    "%%bl_slot_%u = OpLoad %%uint %%bindless_tex_s%d\n"
	    "%%bl_cnt_ptr_%u = OpAccessChain %%_ptr_StorageBuffer_uint %%bindless_meta %%int_0 %%%s\n"
	    "%%bl_cnt_%u = OpLoad %%uint %%bl_cnt_ptr_%u\n"
	    "%%bl_t_ok_%u = OpULessThan %%bool %%bl_slot_%u %%bl_cnt_%u\n",
	    index, treg, index, u0.c_str(), index, index, index, index, index);

	if (consumer.bindless_sampler)
	{
		*dst_source += String8::FromPrintf(
		    "%%bl_sslot_%u = OpLoad %%uint %%bindless_samp_s%d\n"
		    "%%bl_scnt_ptr_%u = OpAccessChain %%_ptr_StorageBuffer_uint %%bindless_meta %%int_0 %%%s\n"
		    "%%bl_scnt_%u = OpLoad %%uint %%bl_scnt_ptr_%u\n"
		    "%%bl_s_rng_%u = OpULessThan %%bool %%bl_sslot_%u %%bl_scnt_%u\n"
		    "%%bl_in_range_%u = OpLogicalAnd %%bool %%bl_t_ok_%u %%bl_s_rng_%u\n",
		    index, sreg, index, u1.c_str(), index, index, index, index, index, index, index, index);
	} else
	{
		*dst_source += String8::FromPrintf("%%bl_in_range_%u = OpCopyObject %%bool %%bl_t_ok_%u\n", index, index);
	}

	const auto slot_id = String8::FromPrintf("%%bl_slot_%u", index);
	const auto mptr_id = String8::FromPrintf("%%bl_mptr_%u", index);

	*dst_source += String8::FromPrintf(R"(
               OpSelectionMerge %%bl_range_merge_%u None
               OpBranchConditional %%bl_in_range_%u %%bl_in_range_blk_%u %%bl_entry_oob_%u
%%bl_entry_oob_%u = OpLabel
               OpBranch %%bl_range_merge_%u
%%bl_in_range_blk_%u = OpLabel
)",
	                                   index, index, index, index, index, index, index);

	// Check sampler validity bit if bindless sampler; else load regular sampler directly.
	String8 sampler_id;
	if (consumer.bindless_sampler)
	{
		const auto nu_sslot = String8::FromPrintf("bl_snu_%u", index);
		const auto sptr     = String8::FromPrintf("bl_sptr_%u", index);
		spirv->AddNonUniformDecoration(nu_sslot);
		spirv->AddNonUniformDecoration(sptr);
		*dst_source += String8::FromPrintf(
		    "%%bl_sword_%u = OpShiftRightLogical %%uint %%bl_sslot_%u %%%s\n"
		    "%%bl_smidx_%u = OpIAdd %%uint %%bl_sword_%u %%%s\n"
		    "%%bl_smptr_%u = OpAccessChain %%_ptr_StorageBuffer_uint %%bindless_meta %%int_0 %%bl_smidx_%u\n"
		    "%%bl_smask_%u = OpLoad %%uint %%bl_smptr_%u\n"
		    "%%bl_sbit_%u = OpBitwiseAnd %%uint %%bl_sslot_%u %%%s\n"
		    "%%bl_sshift_%u = OpShiftRightLogical %%uint %%bl_smask_%u %%bl_sbit_%u\n"
		    "%%bl_sbit1_%u = OpBitwiseAnd %%uint %%bl_sshift_%u %%%s\n"
		    "%%bl_svalid_%u = OpINotEqual %%bool %%bl_sbit1_%u %%%s\n"
		    "               OpSelectionMerge %%bl_svalid_merge_%u None\n"
		    "               OpBranchConditional %%bl_svalid_%u %%bl_svalid_blk_%u %%bl_svalid_inv_%u\n"
		    "%%bl_svalid_inv_%u = OpLabel\n"
		    "               OpBranch %%bl_svalid_merge_%u\n"
		    "%%bl_svalid_blk_%u = OpLabel\n"
		    "%%%s = OpCopyObject %%uint %%bl_sslot_%u\n"
		    "%%%s = OpAccessChain %%_ptr_UC_bl_sampler %%bindless_samplers %%%s\n"
		    "%%bl_samp_%u = OpLoad %%%s %%%s\n",
		    index, index, u5.c_str(), index, index, u4.c_str(), index, index, index, index, index, index, u31.c_str(), index, index, index,
		    index, index, u1.c_str(), index, index, u0.c_str(), index, index, index, index, index, index, index, nu_sslot.c_str(), index,
		    sptr.c_str(), nu_sslot.c_str(), index, t.sampler, sptr.c_str());
		sampler_id = String8::FromPrintf("%%bl_samp_%u", index);
	} else
	{
		if (bind->samplers.samplers_num <= 0 || inst.src_num < 3)
		{
			return false;
		}
		const auto samp_op = operand_variable_to_str(inst.src[2], 0);
		*dst_source += String8::FromPrintf(
		    "%%bl_sidx_%u = OpLoad %%uint %%%s\n"
		    "%%bl_sptr_%u = OpAccessChain %%_ptr_UniformConstant_Sampler %%samplers %%bl_sidx_%u\n"
		    "%%bl_samp_%u = OpLoad %%Sampler %%bl_sptr_%u\n",
		    index, samp_op.value.c_str(), index, index, index, index);
		sampler_id = String8::FromPrintf("%%bl_samp_%u", index);
	}

	*dst_source += String8::FromPrintf(
	    "%%bl_midx_%u = OpIAdd %%uint %%bl_slot_%u %%%s\n"
	    "%%bl_mptr_%u = OpAccessChain %%_ptr_StorageBuffer_uint %%bindless_meta %%int_0 %%bl_midx_%u\n"
	    "%%bl_meta_%u = OpLoad %%uint %%bl_mptr_%u\n"
	    "               OpSelectionMerge %%bl_sw_merge_%u None\n",
	    index, index, u36.c_str(), index, index, index, index, index);

	const bool use_grad = is_grad || (is_implicit && spirv->HostType() == ShaderType::Pixel);

	if (is_dref)
	{
		*dst_source += String8::FromPrintf(
		    "               OpSwitch %%bl_meta_%u %%bl_sw_def_%u 0 %%bl_sw_miss_%u 1 %%bl_sw_c1_%u 2 %%bl_sw_c2_%u\n",
		    index, index, index, index, index);
		const auto emit_dref_case = [&](int cls, const char* var_name, const char* img_type, const char* smp_type, const char* ptr_type,
		                                bool arrayed)
		{
			const auto nu_slot = String8::FromPrintf("bl_nu_%u_c%d", index, cls);
			const auto img_ptr = String8::FromPrintf("bl_iptr_%u_c%d", index, cls);
			spirv->AddNonUniformDecoration(nu_slot);
			spirv->AddNonUniformDecoration(img_ptr);
			const auto uv = String8::FromPrintf("%%bl_%s_%u", arrayed ? "uv3" : "uv2", index);
			*dst_source += String8::FromPrintf(
			    "%%bl_sw_c%d_%u = OpLabel\n"
			    "%%%s = OpCopyObject %%uint %%bl_slot_%u\n"
			    "%%%s = OpAccessChain %%%s %%%s %%%s\n"
			    "%%bl_img_%u_c%d = OpLoad %%%s %%%s\n"
			    "%%bl_si_%u_c%d = OpSampledImage %%%s %%bl_img_%u_c%d %s\n",
			    cls, index, nu_slot.c_str(), index, img_ptr.c_str(), ptr_type, var_name, nu_slot.c_str(), index, cls, img_type,
			    img_ptr.c_str(), index, cls, smp_type, index, cls, sampler_id.c_str());
			if (is_gather)
			{
				*dst_source += String8::FromPrintf(
				    "%%bl_res_%u_c%d = OpImageDrefGather %%v4float %%bl_si_%u_c%d %s %%bl_dref_%u\n"
				    "               OpBranch %%bl_sw_merge_%u\n",
				    index, cls, index, cls, uv.c_str(), index, index);
			} else
			{
				*dst_source += String8::FromPrintf(
				    "%%bl_dres_%u_c%d = OpImageSampleDrefExplicitLod %%float %%bl_si_%u_c%d %s %%bl_dref_%u Lod %%%s\n"
				    "%%bl_res_%u_c%d = OpCompositeConstruct %%v4float %%bl_dres_%u_c%d %%%s %%%s %%%s\n"
				    "               OpBranch %%bl_sw_merge_%u\n",
				    index, cls, index, cls, uv.c_str(), index, f0.c_str(), index, cls, index, cls, f0.c_str(), f0.c_str(), f0.c_str(),
				    index);
			}
		};
		emit_dref_case(1, "bindless_2d_d", t.img_2dd, t.smp_2dd, "_ptr_UC_bl_2dd", false);
		emit_dref_case(2, "bindless_2da_d", t.img_2dad, t.smp_2dad, "_ptr_UC_bl_2dad", true);
		*dst_source += String8::FromPrintf("%%bl_sw_miss_%u = OpLabel\n", index);
		*dst_source += EmitBindlessMissBlock(index, slot_id, mptr_id, spirv);
		*dst_source += String8::FromPrintf(R"(
               OpBranch %%bl_sw_merge_%u
%%bl_sw_def_%u = OpLabel
               OpBranch %%bl_sw_merge_%u
%%bl_sw_merge_%u = OpLabel
%%bl_sw_res_%u = OpPhi %%v4float %%bl_res_%u_c1 %%bl_sw_c1_%u %%bl_res_%u_c2 %%bl_sw_c2_%u %%bl_zero_f4_%u %%bl_miss_done_%u %%bl_zero_f4_%u %%bl_sw_def_%u
)",
		                                   index, index, index, index, index, index, index, index, index, index, index, index, index);
	} else
	{
		const uint32_t gather_comp = BindlessGatherComponent(inst.mimg_dmask);
		*dst_source += String8::FromPrintf(
		    "               OpSwitch %%bl_meta_%u %%bl_sw_def_%u 0 %%bl_sw_miss_%u 1 %%bl_sw_c1_%u 2 %%bl_sw_c2_%u 3 %%bl_sw_c3_%u 4 %%bl_sw_c4_%u 5 %%bl_sw_c5_%u 6 %%bl_sw_c6_%u\n",
		    index, index, index, index, index, index, index, index, index);
		const auto emit_case = [&](int cls, const char* var_name, const char* img_type, const char* smp_type, const char* ptr_type,
		                           bool is_array, bool is_3d, bool is_uint)
		{
			const auto nu_slot = String8::FromPrintf("bl_nu_%u_c%d", index, cls);
			const auto img_ptr = String8::FromPrintf("bl_iptr_%u_c%d", index, cls);
			spirv->AddNonUniformDecoration(nu_slot);
			spirv->AddNonUniformDecoration(img_ptr);
			*dst_source += String8::FromPrintf(
			    "%%bl_sw_c%d_%u = OpLabel\n"
			    "%%%s = OpCopyObject %%uint %%bl_slot_%u\n"
			    "%%%s = OpAccessChain %%%s %%%s %%%s\n"
			    "%%bl_img_%u_c%d = OpLoad %%%s %%%s\n"
			    "%%bl_si_%u_c%d = OpSampledImage %%%s %%bl_img_%u_c%d %s\n",
			    cls, index, nu_slot.c_str(), index, img_ptr.c_str(), ptr_type, var_name, nu_slot.c_str(), index, cls, img_type,
			    img_ptr.c_str(), index, cls, smp_type, index, cls, sampler_id.c_str());

			String8 coord = String8::FromPrintf("%%bl_%s_%u", (is_array || is_3d) ? "uv3" : "uv2", index);
			if (offset_lane >= 0 && !is_3d)
			{
				// Shift normalized XY by signed texel offset / base level size.
				if (is_array)
				{
					*dst_source += String8::FromPrintf(
					    "%%bl_osz3_%u_c%d = OpImageQuerySizeLod %%v3int %%bl_img_%u_c%d %%int_0\n"
					    "%%bl_osz2_%u_c%d = OpVectorShuffle %%v2int %%bl_osz3_%u_c%d %%bl_osz3_%u_c%d 0 1\n"
					    "%%bl_oszf_%u_c%d = OpConvertSToF %%v2float %%bl_osz2_%u_c%d\n"
					    "%%bl_odelta_%u_c%d = OpFDiv %%v2float %%bl_off_v2f_%u %%bl_oszf_%u_c%d\n"
					    "%%bl_ouv2_%u_c%d = OpFAdd %%v2float %%bl_uv2_%u %%bl_odelta_%u_c%d\n"
					    "%%bl_oux_%u_c%d = OpCompositeExtract %%float %%bl_ouv2_%u_c%d 0\n"
					    "%%bl_ouy_%u_c%d = OpCompositeExtract %%float %%bl_ouv2_%u_c%d 1\n"
					    "%%bl_ouv_%u_c%d = OpCompositeConstruct %%v3float %%bl_oux_%u_c%d %%bl_ouy_%u_c%d %%bl_cz_%u\n",
					    index, cls, index, cls, index, cls, index, cls, index, cls, index, cls, index, cls, index, cls, index, index, cls,
					    index, cls, index, index, cls, index, cls, index, cls, index, cls, index, cls, index, cls, index, cls, index, cls,
					    index);
				} else
				{
					*dst_source += String8::FromPrintf(
					    "%%bl_osz2_%u_c%d = OpImageQuerySizeLod %%v2int %%bl_img_%u_c%d %%int_0\n"
					    "%%bl_oszf_%u_c%d = OpConvertSToF %%v2float %%bl_osz2_%u_c%d\n"
					    "%%bl_odelta_%u_c%d = OpFDiv %%v2float %%bl_off_v2f_%u %%bl_oszf_%u_c%d\n"
					    "%%bl_ouv_%u_c%d = OpFAdd %%v2float %%bl_uv2_%u %%bl_odelta_%u_c%d\n",
					    index, cls, index, cls, index, cls, index, cls, index, cls, index, index, cls, index, cls, index, index, cls);
				}
				coord = String8::FromPrintf("%%bl_ouv_%u_c%d", index, cls);
			}

			const char* ret_type = is_uint ? "v4uint" : "v4float";
			const auto  raw_id   = is_uint ? String8::FromPrintf("%%bl_raw_%u_c%d", index, cls)
			                               : String8::FromPrintf("%%bl_res_%u_c%d", index, cls);
			if (is_gather && !is_3d)
			{
				*dst_source += String8::FromPrintf("%s = OpImageGather %%%s %%bl_si_%u_c%d %s %%int_%u\n", raw_id.c_str(), ret_type, index,
				                                   cls, coord.c_str(), gather_comp);
			} else if (is_gather && is_3d)
			{
				// SPIR-V OpImageGather does not support 3D images; return zero.
				*dst_source += String8::FromPrintf("%s = OpBitcast %%%s %%bl_zero_f4_%u\n", raw_id.c_str(), ret_type, index);
			} else if (is_lod)
			{
				*dst_source += String8::FromPrintf("%s = OpImageSampleExplicitLod %%%s %%bl_si_%u_c%d %s Lod %%bl_slod_%u\n", raw_id.c_str(),
				                                   ret_type, index, cls, coord.c_str(), index);
			} else if (use_grad)
			{
				const char* gx = is_3d ? "bl_dpdx3" : "bl_dpdx2";
				const char* gy = is_3d ? "bl_dpdy3" : "bl_dpdy2";
				*dst_source += String8::FromPrintf("%s = OpImageSampleExplicitLod %%%s %%bl_si_%u_c%d %s Grad %%%s_%u %%%s_%u\n",
				                                   raw_id.c_str(), ret_type, index, cls, coord.c_str(), gx, index, gy, index);
			} else
			{
				(void)is_lz;
				*dst_source += String8::FromPrintf("%s = OpImageSampleExplicitLod %%%s %%bl_si_%u_c%d %s Lod %%%s\n", raw_id.c_str(),
				                                   ret_type, index, cls, coord.c_str(), f0.c_str());
			}
			if (is_uint)
			{
				*dst_source += String8::FromPrintf("%%bl_res_%u_c%d = OpBitcast %%v4float %%bl_raw_%u_c%d\n", index, cls, index, cls);
			}
			*dst_source += String8::FromPrintf("               OpBranch %%bl_sw_merge_%u\n", index);
		};
		emit_case(1, "bindless_2d_f", t.img_2df, t.smp_2df, "_ptr_UC_bl_2df", false, false, false);
		emit_case(2, "bindless_2da_f", t.img_2daf, t.smp_2daf, "_ptr_UC_bl_2daf", true, false, false);
		emit_case(3, "bindless_3d_f", t.img_3df, t.smp_3df, "_ptr_UC_bl_3df", false, true, false);
		emit_case(4, "bindless_2d_u", t.img_2du, t.smp_2du, "_ptr_UC_bl_2du", false, false, true);
		emit_case(5, "bindless_2da_u", t.img_2dau, t.smp_2dau, "_ptr_UC_bl_2dau", true, false, true);
		emit_case(6, "bindless_3d_u", t.img_3du, t.smp_3du, "_ptr_UC_bl_3du", false, true, true);

		*dst_source += String8::FromPrintf("%%bl_sw_miss_%u = OpLabel\n", index);
		*dst_source += EmitBindlessMissBlock(index, slot_id, mptr_id, spirv);
		*dst_source += String8::FromPrintf(R"(
               OpBranch %%bl_sw_merge_%u
%%bl_sw_def_%u = OpLabel
               OpBranch %%bl_sw_merge_%u
%%bl_sw_merge_%u = OpLabel
%%bl_sw_res_%u = OpPhi %%v4float %%bl_res_%u_c1 %%bl_sw_c1_%u %%bl_res_%u_c2 %%bl_sw_c2_%u %%bl_res_%u_c3 %%bl_sw_c3_%u %%bl_res_%u_c4 %%bl_sw_c4_%u %%bl_res_%u_c5 %%bl_sw_c5_%u %%bl_res_%u_c6 %%bl_sw_c6_%u %%bl_zero_f4_%u %%bl_miss_done_%u %%bl_zero_f4_%u %%bl_sw_def_%u
)",
		                                   index, index, index, index, index,
		                                   index, index, index, index, index, index, index, index, index, index, index, index,
		                                   index, index, index, index);
	}

	if (inst.mimg_d16)
	{
		if (is_dref)
		{
			*dst_source += String8::FromPrintf("%%bl_sw_is_u_%u = OpCopyObject %%bool %%false\n", index);
		} else
		{
			*dst_source += String8::FromPrintf(
			    "%%bl_sw_is_u_%u = OpPhi %%bool %%false %%bl_sw_c1_%u %%false %%bl_sw_c2_%u %%false %%bl_sw_c3_%u %%true %%bl_sw_c4_%u %%true %%bl_sw_c5_%u %%true %%bl_sw_c6_%u %%false %%bl_miss_done_%u %%false %%bl_sw_def_%u\n",
			    index, index, index, index, index, index, index, index, index);
		}
	}

	String8 d16_is_u;
	if (consumer.bindless_sampler)
	{
		*dst_source += String8::FromPrintf(
		    "               OpBranch %%bl_svalid_merge_%u\n"
		    "%%bl_svalid_merge_%u = OpLabel\n"
		    "%%bl_sv_res_%u = OpPhi %%v4float %%bl_sw_res_%u %%bl_sw_merge_%u %%bl_zero_f4_%u %%bl_svalid_inv_%u\n",
		    index, index, index, index, index, index, index);
		if (inst.mimg_d16)
		{
			*dst_source += String8::FromPrintf(
			    "%%bl_sv_is_u_%u = OpPhi %%bool %%bl_sw_is_u_%u %%bl_sw_merge_%u %%false %%bl_svalid_inv_%u\n", index, index, index, index);
		}
		*dst_source += String8::FromPrintf(
		    "               OpBranch %%bl_range_merge_%u\n"
		    "%%bl_range_merge_%u = OpLabel\n"
		    "%%bl_final_%u = OpPhi %%v4float %%bl_sv_res_%u %%bl_svalid_merge_%u %%bl_zero_f4_%u %%bl_entry_oob_%u\n",
		    index, index, index, index, index, index, index);
		if (inst.mimg_d16)
		{
			*dst_source += String8::FromPrintf(
			    "%%bl_final_u_%u = OpPhi %%bool %%bl_sv_is_u_%u %%bl_svalid_merge_%u %%false %%bl_entry_oob_%u\n", index, index, index,
			    index);
			d16_is_u = String8::FromPrintf("%%bl_final_u_%u", index);
		}
	} else
	{
		*dst_source += String8::FromPrintf(
		    "               OpBranch %%bl_range_merge_%u\n"
		    "%%bl_range_merge_%u = OpLabel\n"
		    "%%bl_final_%u = OpPhi %%v4float %%bl_sw_res_%u %%bl_sw_merge_%u %%bl_zero_f4_%u %%bl_entry_oob_%u\n",
		    index, index, index, index, index, index, index);
		if (inst.mimg_d16)
		{
			*dst_source += String8::FromPrintf(
			    "%%bl_final_u_%u = OpPhi %%bool %%bl_sw_is_u_%u %%bl_sw_merge_%u %%false %%bl_entry_oob_%u\n", index, index, index, index);
			d16_is_u = String8::FromPrintf("%%bl_final_u_%u", index);
		}
	}

	return EmitBindlessStores(inst, index, dmask, String8::FromPrintf("%%bl_final_%u", index), false, d16_is_u, spirv, dst_source);
}

// Emits bindless image_store (bindings 9..14: storage image arrays with formatless Unknown).
bool EmitBindlessStore(const ShaderInstruction& inst, uint32_t index, Spirv* spirv, String8* dst_source)
{
	const uint8_t dmask = inst.format == ShaderInstructionFormat::Vdata4Vaddr3StDmaskF ? 0xfu : inst.mimg_dmask;
	if (dmask == 0u || inst.src_num < 2 || inst.src[1].type != ShaderOperandType::Sgpr || inst.src[1].size != 8)
	{
		return false;
	}
	const bool is_1d_dim = (inst.mimg_dimension == 0u);
	const bool is_2d_dim = (inst.mimg_dimension == 1u || inst.mimg_dimension == 4u);
	const bool has_y_lane = !is_1d_dim && HasAddressLane(inst, 1);
	const bool has_z_lane = !is_1d_dim && !is_2d_dim && HasAddressLane(inst, 2);
	const auto x          = mimg_address_to_str(inst, 0);
	const auto y          = has_y_lane ? mimg_address_to_str(inst, 1) : SpirvValue {};
	const auto z          = has_z_lane ? mimg_address_to_str(inst, 2) : SpirvValue {};
	if (x.type != SpirvType::Float)
	{
		return false;
	}
	const int  tex_reg = inst.src[1].register_id;
	const auto f0      = spirv->GetConstantFloat(0.0f);
	const auto u0      = spirv->GetConstantUint(0u);
	const auto u36     = spirv->GetConstantUint(36u);
	if (f0.StartsWith("unknown_") || u0.StartsWith("unknown_") || u36.StartsWith("unknown_"))
	{
		return false;
	}

	String8 comp_loads;
	String8 float_vals[4];
	String8 uint_vals[4];
	int     source_component = 0;
	for (uint32_t component = 0; component < 4; ++component)
	{
		if ((dmask & (1u << component)) == 0u)
		{
			float_vals[component] = String8::FromPrintf("%%%s", f0.c_str());
			uint_vals[component]  = String8::FromPrintf("%%%s", u0.c_str());
			continue;
		}
		const auto src = operand_variable_to_str(inst.dst, inst.mimg_d16 ? source_component / 2 : source_component);
		if (src.type != SpirvType::Float)
		{
			return false;
		}
		if (inst.mimg_d16)
		{
			const int  packed_half = source_component % 2;
			const auto half_offset = spirv->GetConstantUint(packed_half == 0 ? 0u : 16u);
			const auto half_bits   = spirv->GetConstantUint(16u);
			if (half_offset.StartsWith("unknown_") || half_bits.StartsWith("unknown_"))
			{
				return false;
			}
			comp_loads += String8::FromPrintf(
			    "%%bl_st_raw_%u_%u = OpLoad %%float %%%s\n"
			    "%%bl_st_pack_%u_%u = OpBitcast %%uint %%bl_st_raw_%u_%u\n"
			    "%%bl_st_u_%u_%u = OpBitFieldUExtract %%uint %%bl_st_pack_%u_%u %%%s %%%s\n"
			    "%%bl_st_f2_%u_%u = OpExtInst %%v2float %%1 UnpackHalf2x16 %%bl_st_pack_%u_%u\n"
			    "%%bl_st_f_%u_%u = OpCompositeExtract %%float %%bl_st_f2_%u_%u %d\n",
			    index, component, src.value.c_str(),
			    index, component, index, component,
			    index, component, index, component, half_offset.c_str(), half_bits.c_str(),
			    index, component, index, component,
			    index, component, index, component, packed_half);
		} else
		{
			comp_loads += String8::FromPrintf(
			    "%%bl_st_f_%u_%u = OpLoad %%float %%%s\n"
			    "%%bl_st_u_%u_%u = OpBitcast %%uint %%bl_st_f_%u_%u\n",
			    index, component, src.value.c_str(),
			    index, component, index, component);
		}
		float_vals[component] = String8::FromPrintf("%%bl_st_f_%u_%u", index, component);
		uint_vals[component]  = String8::FromPrintf("%%bl_st_u_%u_%u", index, component);
		source_component++;
	}

	const auto slot_id = String8::FromPrintf("%%bl_slot_%u", index);
	const auto mptr_id = String8::FromPrintf("%%bl_mptr_%u", index);

	*dst_source += comp_loads;
	*dst_source += String8::FromPrintf(
	    "%%bl_st_vf_%u = OpCompositeConstruct %%v4float %s %s %s %s\n"
	    "%%bl_st_vu_%u = OpCompositeConstruct %%v4uint %s %s %s %s\n"
	    "%%bl_xf_%u = OpLoad %%float %%%s\n"
	    "%%bl_x_%u = OpBitcast %%uint %%bl_xf_%u\n",
	    index, float_vals[0].c_str(), float_vals[1].c_str(), float_vals[2].c_str(), float_vals[3].c_str(),
	    index, uint_vals[0].c_str(), uint_vals[1].c_str(), uint_vals[2].c_str(), uint_vals[3].c_str(),
	    index, x.value.c_str(), index, index);
	if (y.type == SpirvType::Float)
	{
		*dst_source += String8::FromPrintf("%%bl_yf_%u = OpLoad %%float %%%s\n%%bl_y_%u = OpBitcast %%uint %%bl_yf_%u\n", index,
		                                   y.value.c_str(), index, index);
	} else
	{
		*dst_source += String8::FromPrintf("%%bl_y_%u = OpCopyObject %%uint %%%s\n", index, u0.c_str());
	}
	if (z.type == SpirvType::Float)
	{
		*dst_source += String8::FromPrintf("%%bl_zf_%u = OpLoad %%float %%%s\n%%bl_z_%u = OpBitcast %%uint %%bl_zf_%u\n", index,
		                                   z.value.c_str(), index, index);
	} else
	{
		*dst_source += String8::FromPrintf("%%bl_z_%u = OpCopyObject %%uint %%%s\n", index, u0.c_str());
	}
	*dst_source += String8::FromPrintf(
	    "%%bl_c2_%u = OpCompositeConstruct %%v2uint %%bl_x_%u %%bl_y_%u\n"
	    "%%bl_c3_%u = OpCompositeConstruct %%v3uint %%bl_x_%u %%bl_y_%u %%bl_z_%u\n",
	    index, index, index, index, index, index, index);

	*dst_source += String8::FromPrintf(R"(
%%bl_exec_%u = OpLoad %%uint %%exec_lo
%%bl_exec_on_%u = OpINotEqual %%bool %%bl_exec_%u %%%s
%%bl_slot_%u = OpLoad %%uint %%bindless_tex_s%d
%%bl_cnt_ptr_%u = OpAccessChain %%_ptr_StorageBuffer_uint %%bindless_meta %%int_0 %%%s
%%bl_cnt_%u = OpLoad %%uint %%bl_cnt_ptr_%u
%%bl_in_range_%u = OpULessThan %%bool %%bl_slot_%u %%bl_cnt_%u
%%bl_st_go_%u = OpLogicalAnd %%bool %%bl_exec_on_%u %%bl_in_range_%u
               OpSelectionMerge %%bl_range_merge_%u None
               OpBranchConditional %%bl_st_go_%u %%bl_in_range_blk_%u %%bl_range_merge_%u
%%bl_in_range_blk_%u = OpLabel
%%bl_midx_%u = OpIAdd %%uint %%bl_slot_%u %%%s
%%bl_mptr_%u = OpAccessChain %%_ptr_StorageBuffer_uint %%bindless_meta %%int_0 %%bl_midx_%u
%%bl_meta_%u = OpLoad %%uint %%bl_mptr_%u
               OpSelectionMerge %%bl_sw_merge_%u None
               OpSwitch %%bl_meta_%u %%bl_sw_def_%u 0 %%bl_sw_miss_%u 1 %%bl_sw_c1_%u 2 %%bl_sw_c2_%u 3 %%bl_sw_c3_%u 4 %%bl_sw_c4_%u 5 %%bl_sw_c5_%u 6 %%bl_sw_c6_%u
)",
	                                   index,
	                                   index, index, u0.c_str(),
	                                   index, tex_reg,
	                                   index, u0.c_str(),
	                                   index, index,
	                                   index, index, index,
	                                   index, index, index,
	                                   index,
	                                   index, index, index,
	                                   index,
	                                   index, index, u36.c_str(),
	                                   index, index,
	                                   index, index,
	                                   index,
	                                   index, index, index, index, index, index, index, index, index);

	const auto emit_case = [&](int cls, const char* var_name, const char* img_type, const char* ptr_type, bool has_z, bool is_uint)
	{
		const auto nu_slot = String8::FromPrintf("bl_nu_%u_c%d", index, cls);
		const auto img_ptr = String8::FromPrintf("bl_iptr_%u_c%d", index, cls);
		spirv->AddNonUniformDecoration(nu_slot);
		spirv->AddNonUniformDecoration(img_ptr);
		const char* val_id   = is_uint ? "bl_st_vu" : "bl_st_vf";
		const char* coord_id = has_z ? "bl_c3" : "bl_c2";
		*dst_source += String8::FromPrintf(
		    "%%bl_sw_c%d_%u = OpLabel\n"
		    "%%%s = OpCopyObject %%uint %%bl_slot_%u\n"
		    "%%%s = OpAccessChain %%%s %%%s %%%s\n"
		    "%%bl_img_%u_c%d = OpLoad %%%s %%%s\n",
		    cls, index, nu_slot.c_str(), index, img_ptr.c_str(), ptr_type, var_name, nu_slot.c_str(), index, cls, img_type,
		    img_ptr.c_str());
		if (has_z)
		{
			*dst_source += String8::FromPrintf(
			    "%%bl_ext_%u_c%d = OpImageQuerySize %%v3uint %%bl_img_%u_c%d\n"
			    "%%bl_ex_%u_c%d = OpCompositeExtract %%uint %%bl_ext_%u_c%d 0\n"
			    "%%bl_ey_%u_c%d = OpCompositeExtract %%uint %%bl_ext_%u_c%d 1\n"
			    "%%bl_ez_%u_c%d = OpCompositeExtract %%uint %%bl_ext_%u_c%d 2\n"
			    "%%bl_bx_%u_c%d = OpULessThan %%bool %%bl_x_%u %%bl_ex_%u_c%d\n"
			    "%%bl_by_%u_c%d = OpULessThan %%bool %%bl_y_%u %%bl_ey_%u_c%d\n"
			    "%%bl_bz_%u_c%d = OpULessThan %%bool %%bl_z_%u %%bl_ez_%u_c%d\n"
			    "%%bl_bxy_%u_c%d = OpLogicalAnd %%bool %%bl_bx_%u_c%d %%bl_by_%u_c%d\n"
			    "%%bl_bok_%u_c%d = OpLogicalAnd %%bool %%bl_bxy_%u_c%d %%bl_bz_%u_c%d\n",
			    index, cls, index, cls,
			    index, cls, index, cls,
			    index, cls, index, cls,
			    index, cls, index, cls,
			    index, cls, index, index, cls,
			    index, cls, index, index, cls,
			    index, cls, index, index, cls,
			    index, cls, index, cls, index, cls,
			    index, cls, index, cls, index, cls);
		} else
		{
			*dst_source += String8::FromPrintf(
			    "%%bl_ext_%u_c%d = OpImageQuerySize %%v2uint %%bl_img_%u_c%d\n"
			    "%%bl_ex_%u_c%d = OpCompositeExtract %%uint %%bl_ext_%u_c%d 0\n"
			    "%%bl_ey_%u_c%d = OpCompositeExtract %%uint %%bl_ext_%u_c%d 1\n"
			    "%%bl_bx_%u_c%d = OpULessThan %%bool %%bl_x_%u %%bl_ex_%u_c%d\n"
			    "%%bl_by_%u_c%d = OpULessThan %%bool %%bl_y_%u %%bl_ey_%u_c%d\n"
			    "%%bl_bok_%u_c%d = OpLogicalAnd %%bool %%bl_bx_%u_c%d %%bl_by_%u_c%d\n",
			    index, cls, index, cls,
			    index, cls, index, cls,
			    index, cls, index, cls,
			    index, cls, index, index, cls,
			    index, cls, index, index, cls,
			    index, cls, index, cls, index, cls);
		}
		*dst_source += String8::FromPrintf(
		    "               OpSelectionMerge %%bl_st_done_%u_c%d None\n"
		    "               OpBranchConditional %%bl_bok_%u_c%d %%bl_st_wr_%u_c%d %%bl_st_done_%u_c%d\n"
		    "%%bl_st_wr_%u_c%d = OpLabel\n"
		    "               OpImageWrite %%bl_img_%u_c%d %%%s_%u %%%s_%u\n"
		    "               OpBranch %%bl_st_done_%u_c%d\n"
		    "%%bl_st_done_%u_c%d = OpLabel\n"
		    "               OpBranch %%bl_sw_merge_%u\n",
		    index, cls,
		    index, cls, index, cls, index, cls,
		    index, cls,
		    index, cls, coord_id, index, val_id, index,
		    index, cls,
		    index, cls,
		    index);
	};

	emit_case(1, "bindless_s2d_f", "BindlessSImg2DF", "_ptr_UC_bl_s2df", false, false);
	emit_case(2, "bindless_s2da_f", "BindlessSImg2DAF", "_ptr_UC_bl_s2daf", true, false);
	emit_case(3, "bindless_s3d_f", "BindlessSImg3DF", "_ptr_UC_bl_s3df", true, false);
	emit_case(4, "bindless_s2d_u", "BindlessSImg2DU", "_ptr_UC_bl_s2du", false, true);
	emit_case(5, "bindless_s2da_u", "BindlessSImg2DAU", "_ptr_UC_bl_s2dau", true, true);
	emit_case(6, "bindless_s3d_u", "BindlessSImg3DU", "_ptr_UC_bl_s3du", true, true);

	*dst_source += String8::FromPrintf("%%bl_sw_miss_%u = OpLabel\n", index);
	*dst_source += EmitBindlessMissBlock(index, slot_id, mptr_id, spirv);
	*dst_source += String8::FromPrintf(R"(
               OpBranch %%bl_sw_merge_%u
%%bl_sw_def_%u = OpLabel
               OpBranch %%bl_sw_merge_%u
%%bl_sw_merge_%u = OpLabel
               OpBranch %%bl_range_merge_%u
%%bl_range_merge_%u = OpLabel
)",
	                                   index, index, index, index, index, index);
	return true;
}

} // namespace

bool SpirvBindlessUsesStorageWrite(const ShaderCode& /*code*/, const ShaderBindResources* bind)
{
	return bind != nullptr && bind->bindless_heap.used && bind->bindless_heap.uses_storage_write;
}

bool SpirvBindlessUsesDepthCompare(const ShaderCode& code, const ShaderBindResources* bind)
{
	if (bind == nullptr || !bind->bindless_heap.used)
	{
		return false;
	}
	for (const auto& inst: code.GetInstructions())
	{
		if ((inst.type == ShaderInstructionType::ImageSampleDrefLz || inst.type == ShaderInstructionType::ImageGather4C) &&
		    ShaderFindBindlessHeapConsumer(*bind, inst.pc) != nullptr)
		{
			return true;
		}
	}
	return false;
}

void SpirvBindlessAppendHeaderVars(const ShaderCode& code, const ShaderBindResources* bind, Core::StringList8* vars)
{
	if (bind == nullptr || !bind->bindless_heap.used || vars == nullptr)
	{
		return;
	}
	vars->Add("%bindless_2d_f");
	vars->Add("%bindless_2da_f");
	vars->Add("%bindless_3d_f");
	vars->Add("%bindless_2d_u");
	vars->Add("%bindless_2da_u");
	vars->Add("%bindless_3d_u");
	if (SpirvBindlessUsesDepthCompare(code, bind))
	{
		vars->Add("%bindless_2d_d");
		vars->Add("%bindless_2da_d");
	}
	if (SpirvBindlessUsesStorageWrite(code, bind))
	{
		vars->Add("%bindless_s2d_f");
		vars->Add("%bindless_s2da_f");
		vars->Add("%bindless_s3d_f");
		vars->Add("%bindless_s2d_u");
		vars->Add("%bindless_s2da_u");
		vars->Add("%bindless_s3d_u");
	}
	vars->Add("%bindless_samplers");
	vars->Add("%bindless_meta");
	vars->Add("%bindless_miss");
}

String8 SpirvBindlessAnnotations(const ShaderCode& code, const ShaderBindResources* bind)
{
	if (bind == nullptr || !bind->bindless_heap.used)
	{
		return {};
	}
	const uint32_t set = bind->bindless_heap.descriptor_set_slot;
	String8        out = String8::FromPrintf(R"(
       OpDecorate %%bindless_2d_f DescriptorSet %u
       OpDecorate %%bindless_2d_f Binding 0
       OpDecorate %%bindless_2da_f DescriptorSet %u
       OpDecorate %%bindless_2da_f Binding 1
       OpDecorate %%bindless_3d_f DescriptorSet %u
       OpDecorate %%bindless_3d_f Binding 2
       OpDecorate %%bindless_2d_u DescriptorSet %u
       OpDecorate %%bindless_2d_u Binding 3
       OpDecorate %%bindless_2da_u DescriptorSet %u
       OpDecorate %%bindless_2da_u Binding 4
       OpDecorate %%bindless_3d_u DescriptorSet %u
       OpDecorate %%bindless_3d_u Binding 5
       OpDecorate %%bindless_samplers DescriptorSet %u
       OpDecorate %%bindless_samplers Binding 6
       OpDecorate %%bindless_uint_arr ArrayStride 4
       OpMemberDecorate %%BindlessMetaBlock 0 Offset 0
       OpMemberDecorate %%BindlessMetaBlock 0 Coherent
       OpDecorate %%BindlessMetaBlock Block
       OpDecorate %%bindless_meta DescriptorSet %u
       OpDecorate %%bindless_meta Binding 7
       OpMemberDecorate %%BindlessMissBlock 0 Offset 0
       OpMemberDecorate %%BindlessMissBlock 0 Coherent
       OpDecorate %%BindlessMissBlock Block
       OpDecorate %%bindless_miss DescriptorSet %u
       OpDecorate %%bindless_miss Binding 8
)",
	                                         set, set, set, set, set, set, set, set, set);
	if (SpirvBindlessUsesDepthCompare(code, bind))
	{
		out += String8::FromPrintf(R"(
       OpDecorate %%bindless_2d_d DescriptorSet %u
       OpDecorate %%bindless_2d_d Binding 0
       OpDecorate %%bindless_2da_d DescriptorSet %u
       OpDecorate %%bindless_2da_d Binding 1
)",
		                           set, set);
	}
	if (SpirvBindlessUsesStorageWrite(code, bind))
	{
		out += String8::FromPrintf(R"(
       OpDecorate %%bindless_s2d_f DescriptorSet %u
       OpDecorate %%bindless_s2d_f Binding 9
       OpDecorate %%bindless_s2da_f DescriptorSet %u
       OpDecorate %%bindless_s2da_f Binding 10
       OpDecorate %%bindless_s3d_f DescriptorSet %u
       OpDecorate %%bindless_s3d_f Binding 11
       OpDecorate %%bindless_s2d_u DescriptorSet %u
       OpDecorate %%bindless_s2d_u Binding 12
       OpDecorate %%bindless_s2da_u DescriptorSet %u
       OpDecorate %%bindless_s2da_u Binding 13
       OpDecorate %%bindless_s3d_u DescriptorSet %u
       OpDecorate %%bindless_s3d_u Binding 14
)",
		                           set, set, set, set, set, set);
	}
	return out;
}

String8 SpirvBindlessTypes(const ShaderCode& code, const ShaderBindResources* bind)
{
	if (bind == nullptr || !bind->bindless_heap.used)
	{
		return {};
	}
	const auto t = ResolveBindlessTypes(bind);
	String8    out;
	const auto emit_img = [&](const char* img, const char* smp, bool decl, const char* scalar, const char* dim, uint32_t depth,
	                          uint32_t arrayed, const char* suffix)
	{
		if (decl)
		{
			out += String8::FromPrintf("%%%s = OpTypeImage %%%s %s %u %u 0 1 Unknown\n%%%s = OpTypeSampledImage %%%s\n", img, scalar, dim,
			                           depth, arrayed, smp, img);
		}
		out += String8::FromPrintf(
		    "%%_rtarr_bl_%s = OpTypeRuntimeArray %%%s\n"
		    "%%_ptr_UC_bl_arr_%s = OpTypePointer UniformConstant %%_rtarr_bl_%s\n"
		    "%%_ptr_UC_bl_%s = OpTypePointer UniformConstant %%%s\n",
		    suffix, img, suffix, suffix, suffix, img);
	};
	emit_img(t.img_2df, t.smp_2df, t.decl_2df, "float", "2D", 0u, 0u, "2df");
	emit_img(t.img_2daf, t.smp_2daf, t.decl_2daf, "float", "2D", 0u, 1u, "2daf");
	emit_img(t.img_3df, t.smp_3df, t.decl_3df, "float", "3D", 0u, 0u, "3df");
	emit_img(t.img_2du, t.smp_2du, t.decl_2du, "uint", "2D", 0u, 0u, "2du");
	emit_img(t.img_2dau, t.smp_2dau, t.decl_2dau, "uint", "2D", 0u, 1u, "2dau");
	emit_img(t.img_3du, t.smp_3du, t.decl_3du, "uint", "3D", 0u, 0u, "3du");
	if (SpirvBindlessUsesDepthCompare(code, bind))
	{
		emit_img(t.img_2dd, t.smp_2dd, t.decl_2dd, "float", "2D", 1u, 0u, "2dd");
		emit_img(t.img_2dad, t.smp_2dad, t.decl_2dad, "float", "2D", 1u, 1u, "2dad");
	}
	if (SpirvBindlessUsesStorageWrite(code, bind))
	{
		const auto emit_simg = [&](const char* img, const char* scalar, const char* dim, uint32_t arrayed, const char* suffix)
		{
			out += String8::FromPrintf(
			    "%%%s = OpTypeImage %%%s %s 0 %u 0 2 Unknown\n"
			    "%%_rtarr_bl_%s = OpTypeRuntimeArray %%%s\n"
			    "%%_ptr_UC_bl_arr_%s = OpTypePointer UniformConstant %%_rtarr_bl_%s\n"
			    "%%_ptr_UC_bl_%s = OpTypePointer UniformConstant %%%s\n",
			    img, scalar, dim, arrayed, suffix, img, suffix, suffix, suffix, img);
		};
		emit_simg("BindlessSImg2DF", "float", "2D", 0u, "s2df");
		emit_simg("BindlessSImg2DAF", "float", "2D", 1u, "s2daf");
		emit_simg("BindlessSImg3DF", "float", "3D", 0u, "s3df");
		emit_simg("BindlessSImg2DU", "uint", "2D", 0u, "s2du");
		emit_simg("BindlessSImg2DAU", "uint", "2D", 1u, "s2dau");
		emit_simg("BindlessSImg3DU", "uint", "3D", 0u, "s3du");
	}
	if (t.decl_sampler)
	{
		out += String8::FromPrintf("%%%s = OpTypeSampler\n", t.sampler);
	}
	out += String8::FromPrintf(R"(
%%_rtarr_bl_sampler = OpTypeRuntimeArray %%%s
%%_ptr_UC_bl_arr_sampler = OpTypePointer UniformConstant %%_rtarr_bl_sampler
%%_ptr_UC_bl_sampler = OpTypePointer UniformConstant %%%s
%%bindless_uint_arr = OpTypeRuntimeArray %%uint
%%BindlessMetaBlock = OpTypeStruct %%bindless_uint_arr
%%_ptr_SB_BindlessMetaBlock = OpTypePointer StorageBuffer %%BindlessMetaBlock
%%BindlessMissBlock = OpTypeStruct %%bindless_uint_arr
%%_ptr_SB_BindlessMissBlock = OpTypePointer StorageBuffer %%BindlessMissBlock
)",
	                           t.sampler, t.sampler);
	return out;
}

void SpirvBindlessAppendGlobalVars(const ShaderCode& code, const ShaderBindResources* bind, Core::StringList8* vars)
{
	if (bind == nullptr || !bind->bindless_heap.used || vars == nullptr)
	{
		return;
	}
	vars->Add("%bindless_2d_f = OpVariable %_ptr_UC_bl_arr_2df UniformConstant");
	vars->Add("%bindless_2da_f = OpVariable %_ptr_UC_bl_arr_2daf UniformConstant");
	vars->Add("%bindless_3d_f = OpVariable %_ptr_UC_bl_arr_3df UniformConstant");
	vars->Add("%bindless_2d_u = OpVariable %_ptr_UC_bl_arr_2du UniformConstant");
	vars->Add("%bindless_2da_u = OpVariable %_ptr_UC_bl_arr_2dau UniformConstant");
	vars->Add("%bindless_3d_u = OpVariable %_ptr_UC_bl_arr_3du UniformConstant");
	if (SpirvBindlessUsesDepthCompare(code, bind))
	{
		vars->Add("%bindless_2d_d = OpVariable %_ptr_UC_bl_arr_2dd UniformConstant");
		vars->Add("%bindless_2da_d = OpVariable %_ptr_UC_bl_arr_2dad UniformConstant");
	}
	if (SpirvBindlessUsesStorageWrite(code, bind))
	{
		vars->Add("%bindless_s2d_f = OpVariable %_ptr_UC_bl_arr_s2df UniformConstant");
		vars->Add("%bindless_s2da_f = OpVariable %_ptr_UC_bl_arr_s2daf UniformConstant");
		vars->Add("%bindless_s3d_f = OpVariable %_ptr_UC_bl_arr_s3df UniformConstant");
		vars->Add("%bindless_s2d_u = OpVariable %_ptr_UC_bl_arr_s2du UniformConstant");
		vars->Add("%bindless_s2da_u = OpVariable %_ptr_UC_bl_arr_s2dau UniformConstant");
		vars->Add("%bindless_s3d_u = OpVariable %_ptr_UC_bl_arr_s3du UniformConstant");
	}
	vars->Add("%bindless_samplers = OpVariable %_ptr_UC_bl_arr_sampler UniformConstant");
	vars->Add("%bindless_meta = OpVariable %_ptr_SB_BindlessMetaBlock StorageBuffer");
	vars->Add("%bindless_miss = OpVariable %_ptr_SB_BindlessMissBlock StorageBuffer");
}

String8 SpirvBindlessLocalVariables(const ShaderBindResources* bind)
{
	if (bind == nullptr || !bind->bindless_heap.used)
	{
		return {};
	}
	std::set<int> tex_regs;
	std::set<int> samp_regs;
	for (const auto& l: bind->bindless_heap.loads)
	{
		if (l.sampler) { samp_regs.insert(l.dst_register); }
		else { tex_regs.insert(l.dst_register); }
	}
	String8 out;
	for (int r: tex_regs)
	{
		out += String8::FromPrintf("%%bindless_tex_s%d = OpVariable %%_ptr_Function_uint Function\n", r);
	}
	for (int r: samp_regs)
	{
		out += String8::FromPrintf("%%bindless_samp_s%d = OpVariable %%_ptr_Function_uint Function\n", r);
	}
	return out;
}

String8 SpirvBindlessPrologInit(const ShaderBindResources* bind, const Spirv* spirv)
{
	if (bind == nullptr || !bind->bindless_heap.used || spirv == nullptr)
	{
		return {};
	}
	std::set<int> tex_regs;
	std::set<int> samp_regs;
	for (const auto& l: bind->bindless_heap.loads)
	{
		if (l.sampler) { samp_regs.insert(l.dst_register); }
		else { tex_regs.insert(l.dst_register); }
	}
	const auto u_inv = spirv->GetConstantUint(0xffffffffu);
	String8    out;
	for (int r: tex_regs)
	{
		out += String8::FromPrintf("               OpStore %%bindless_tex_s%d %%%s\n", r, u_inv.c_str());
	}
	for (int r: samp_regs)
	{
		out += String8::FromPrintf("               OpStore %%bindless_samp_s%d %%%s\n", r, u_inv.c_str());
	}
	return out;
}

String8 SpirvBindlessMaterializeLoad(const ShaderInstruction& inst, uint32_t index, const Spirv* spirv)
{
	const auto* bind = spirv != nullptr ? spirv->GetBindInfo() : nullptr;
	if (bind == nullptr || !bind->bindless_heap.used)
	{
		return {};
	}
	const auto* load = ShaderFindBindlessHeapLoad(*bind, inst.pc);
	if (load == nullptr || inst.src_num < 2)
	{
		return {};
	}
	const uint32_t align_mask = load->sampler ? 15u : 31u;
	const uint32_t shift      = load->sampler ? 4u : 5u;
	const auto     u_mask     = spirv->GetConstantUint(align_mask);
	const auto     u_shift    = spirv->GetConstantUint(shift);
	const auto     u_zero     = spirv->GetConstantUint(0u);
	const auto     u_invalid  = spirv->GetConstantUint(0xffffffffu);
	const auto     var_name =
	    String8::FromPrintf("bindless_%s_s%d", load->sampler ? "samp" : "tex", load->dst_register);

	String8 out;
	String8 off_id;
	// Slots count from the heap's base (header word 2, or 3 for samplers): a draw may load through a
	// window that starts inside a heap another window created.
	const auto base_word = operand_variable_to_str(inst.src[0], 0);
	const auto u_header  = spirv->GetConstantUint(load->sampler ? 3u : 2u);
	out += String8::FromPrintf(
	    "%%bl_ld_wb_%u = OpLoad %%uint %%%s\n"
	    "%%bl_ld_hptr_%u = OpAccessChain %%_ptr_StorageBuffer_uint %%bindless_meta %%int_0 %%%s\n"
	    "%%bl_ld_hb_%u = OpLoad %%uint %%bl_ld_hptr_%u\n"
	    "%%bl_ld_wd_%u = OpISub %%uint %%bl_ld_wb_%u %%bl_ld_hb_%u\n",
	    index, base_word.value.c_str(), index, u_header.c_str(), index, index, index, index, index);
	if (operand_is_constant(inst.src[1]))
	{
		const auto u_total = spirv->GetConstantUint(inst.src[1].constant.u + static_cast<uint32_t>(inst.smem_imm_offset));
		out += String8::FromPrintf("%%bl_ld_off_%u = OpIAdd %%uint %%bl_ld_wd_%u %%%s\n", index, index, u_total.c_str());
		off_id = String8::FromPrintf("%%bl_ld_off_%u", index);
	} else
	{
		const auto off_var = operand_variable_to_str(inst.src[1]);
		out += String8::FromPrintf("%%bl_ld_raw_%u = OpLoad %%uint %%%s\n%%bl_ld_woff_%u = OpIAdd %%uint %%bl_ld_wd_%u %%bl_ld_raw_%u\n",
		                           index, off_var.value.c_str(), index, index, index);
		off_id = String8::FromPrintf("%%bl_ld_woff_%u", index);
		if (inst.smem_imm_offset != 0)
		{
			const auto u_imm = spirv->GetConstantUint(static_cast<uint32_t>(inst.smem_imm_offset));
			out += String8::FromPrintf("%%bl_ld_off_%u = OpIAdd %%uint %s %%%s\n", index, off_id.c_str(), u_imm.c_str());
			off_id = String8::FromPrintf("%%bl_ld_off_%u", index);
		}
	}
	out += String8::FromPrintf(
	    "%%bl_ld_rem_%u = OpBitwiseAnd %%uint %s %%%s\n"
	    "%%bl_ld_aln_%u = OpIEqual %%bool %%bl_ld_rem_%u %%%s\n"
	    "%%bl_ld_idx_%u = OpShiftRightLogical %%uint %s %%%s\n"
	    "%%bl_ld_slot_%u = OpSelect %%uint %%bl_ld_aln_%u %%bl_ld_idx_%u %%%s\n"
	    "               OpStore %%%s %%bl_ld_slot_%u\n",
	    index, off_id.c_str(), u_mask.c_str(), index, index, u_zero.c_str(), index, off_id.c_str(), u_shift.c_str(), index, index, index,
	    u_invalid.c_str(), var_name.c_str(), index);
	return out;
}

bool SpirvBindlessEmitImageInstruction(const ShaderCode& code, uint32_t index, Spirv* spirv, String8* dst_source)
{
	const auto* bind = spirv != nullptr ? spirv->GetBindInfo() : nullptr;
	if (bind == nullptr || !bind->bindless_heap.used || dst_source == nullptr)
	{
		return false;
	}
	const auto& inst     = code.GetInstructions().At(index);
	const auto* consumer = ShaderFindBindlessHeapConsumer(*bind, inst.pc);
	if (consumer == nullptr)
	{
		return false;
	}
	if (inst.type == ShaderInstructionType::ImageGetResinfo)
	{
		return EmitBindlessResinfo(inst, index, spirv, dst_source);
	}
	if (inst.type == ShaderInstructionType::ImageLoad)
	{
		return EmitBindlessLoad(inst, index, spirv, dst_source);
	}
	if (inst.type == ShaderInstructionType::ImageStore)
	{
		return EmitBindlessStore(inst, index, spirv, dst_source);
	}
	return EmitBindlessSampleOrGather(inst, index, *consumer, spirv, dst_source);
}

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
