#include "ShaderSpirvInternal.h"
#include "ShaderSpirvEmitters.h"

#include "Emulator/Config.h"

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {

static const char* ImageAtomicOp(ShaderInstructionType type)
{
	switch (type)
	{
		case ShaderInstructionType::ImageAtomicSwap: return "OpAtomicExchange";
		case ShaderInstructionType::ImageAtomicAdd: return "OpAtomicIAdd";
		case ShaderInstructionType::ImageAtomicSub: return "OpAtomicISub";
		case ShaderInstructionType::ImageAtomicSMin: return "OpAtomicSMin";
		case ShaderInstructionType::ImageAtomicUMin: return "OpAtomicUMin";
		case ShaderInstructionType::ImageAtomicSMax: return "OpAtomicSMax";
		case ShaderInstructionType::ImageAtomicUMax: return "OpAtomicUMax";
		case ShaderInstructionType::ImageAtomicAnd: return "OpAtomicAnd";
		case ShaderInstructionType::ImageAtomicOr: return "OpAtomicOr";
		case ShaderInstructionType::ImageAtomicXor: return "OpAtomicXor";
		default: EXIT("not an image atomic\n");
	}
	return nullptr;
}

// One integer read-modify-write on one R32 texel; GLC returns the pre-op value (RDNA2 8.1.10).
KYTY_RECOMPILER_FUNC(Recompile_ImageAtomic)
{
	const auto& instruction = code.GetInstructions().At(index);
	const auto* bind = spirv->GetBindInfo();
	const bool  stage = code.GetType() == ShaderType::Compute || code.GetType() == ShaderType::Pixel;
	if (!Config::IsNextGen() || !stage || !ShaderImageAtomicSupported(instruction) || bind == nullptr ||
	    !ShaderImageAtomicResourceSupported(code, index, *bind)) { return false; }
	const int descriptor = ResolveStorageTextureArrayIndex(code, index, *bind, 0);
	ShaderStorageImageView view;
	if (descriptor < 0 || !ResolveStorageImageView(code, index, *bind, 0, &view)) { return false; }
	const auto binding = spirv->GetConstantUint(static_cast<uint32_t>(descriptor));
	const uint8_t dim             = instruction.mimg_dimension;
	const bool    one_dimensional = dim == 0u;
	const bool    one_d_array     = dim == 4u;
	const bool    three_coord     = dim == 2u || dim == 3u || dim == 5u;
	const bool    use_vec3        = three_coord || one_d_array;
	const auto    x               = mimg_address_to_str(instruction, 0);
	const auto    y               = (one_dimensional || one_d_array) ? x : mimg_address_to_str(instruction, 1);
	const auto    z               = one_d_array ? mimg_address_to_str(instruction, 1)
	                                            : (three_coord ? mimg_address_to_str(instruction, 2) : x);
	const bool    is_64bit        = instruction.mimg_dmask == 3u;
	if (is_64bit != view.uint64) { return false; }
	ShaderOperand lo_operand = instruction.src[2];
	lo_operand.size          = 1;
	ShaderOperand hi_operand = lo_operand;
	hi_operand.register_id   = lo_operand.register_id + 1;
	const auto    value_lo   = operand_variable_to_str(lo_operand);
	const auto    value_hi   = is_64bit ? operand_variable_to_str(hi_operand) : value_lo;
	if (binding.StartsWith("unknown_") || x.type != SpirvType::Float || y.type != SpirvType::Float ||
	    z.type != SpirvType::Float || value_lo.type != SpirvType::Float || value_hi.type != SpirvType::Float)
	{
		return false;
	}
	const char* y_source = (one_dimensional || one_d_array)
	                           ? "%image_atomic_y_<index> = OpCopyObject %uint %uint_0\n"
	                           : "%image_atomic_y_f_<index> = OpLoad %float %<y>\n"
	                             "%image_atomic_y_<index> = OpBitcast %uint %image_atomic_y_f_<index>\n";
	const char* coord_and_bounds =
	    use_vec3 ? "%image_atomic_z_f_<index> = OpLoad %float %<z>\n"
	               "%image_atomic_z_<index> = OpBitcast %uint %image_atomic_z_f_<index>\n"
	               "%image_atomic_coord_<index> = OpCompositeConstruct %v3uint %image_atomic_x_<index> %image_atomic_y_<index> %image_atomic_z_<index>\n"
	               "%image_atomic_extent_<index> = OpImageQuerySize %v3uint %image_atomic_image_<index>\n"
	               "%image_atomic_width_<index> = OpCompositeExtract %uint %image_atomic_extent_<index> 0\n"
	               "%image_atomic_height_<index> = OpCompositeExtract %uint %image_atomic_extent_<index> 1\n"
	               "%image_atomic_depth_<index> = OpCompositeExtract %uint %image_atomic_extent_<index> 2\n"
	               "%image_atomic_x_valid_<index> = OpULessThan %bool %image_atomic_x_<index> %image_atomic_width_<index>\n"
	               "%image_atomic_y_valid_<index> = OpULessThan %bool %image_atomic_y_<index> %image_atomic_height_<index>\n"
	               "%image_atomic_z_valid_<index> = OpULessThan %bool %image_atomic_z_<index> %image_atomic_depth_<index>\n"
	               "%image_atomic_xy_valid_<index> = OpLogicalAnd %bool %image_atomic_x_valid_<index> %image_atomic_y_valid_<index>\n"
	               "%image_atomic_in_bounds_<index> = OpLogicalAnd %bool %image_atomic_xy_valid_<index> %image_atomic_z_valid_<index>\n"
	             : "%image_atomic_coord_<index> = OpCompositeConstruct %v2uint %image_atomic_x_<index> %image_atomic_y_<index>\n"
	               "%image_atomic_extent_<index> = OpImageQuerySize %v2uint %image_atomic_image_<index>\n"
	               "%image_atomic_width_<index> = OpCompositeExtract %uint %image_atomic_extent_<index> 0\n"
	               "%image_atomic_height_<index> = OpCompositeExtract %uint %image_atomic_extent_<index> 1\n"
	               "%image_atomic_x_valid_<index> = OpULessThan %bool %image_atomic_x_<index> %image_atomic_width_<index>\n"
	               "%image_atomic_y_valid_<index> = OpULessThan %bool %image_atomic_y_<index> %image_atomic_height_<index>\n"
	               "%image_atomic_in_bounds_<index> = OpLogicalAnd %bool %image_atomic_x_valid_<index> %image_atomic_y_valid_<index>\n";
	String8 atomic_body;
	if (is_64bit)
	{
		const auto shift32 = spirv->GetConstantUint(32u);
		if (shift32.StartsWith("unknown_")) { return false; }
		atomic_body = String8(
		                  "%image_atomic_lo_f_<index> = OpLoad %float %<value_lo>\n"
		                  "%image_atomic_hi_f_<index> = OpLoad %float %<value_hi>\n"
		                  "%image_atomic_lo_<index> = OpBitcast %uint %image_atomic_lo_f_<index>\n"
		                  "%image_atomic_hi_<index> = OpBitcast %uint %image_atomic_hi_f_<index>\n"
		                  "%image_atomic_lo64_<index> = OpUConvert %ulong %image_atomic_lo_<index>\n"
		                  "%image_atomic_hi64_<index> = OpUConvert %ulong %image_atomic_hi_<index>\n"
		                  "%image_atomic_hi_s_<index> = OpShiftLeftLogical %ulong %image_atomic_hi64_<index> %<shift32>\n"
		                  "%image_atomic_value_<index> = OpBitwiseOr %ulong %image_atomic_lo64_<index> %image_atomic_hi_s_<index>\n"
		                  "%image_atomic_texel_<index> = OpImageTexelPointer %_ptr_Image_ulong %image_atomic_resource_<index> %image_atomic_coord_<index> %uint_0\n"
		                  "%image_atomic_old_<index> = <atomic> %ulong %image_atomic_texel_<index> %uint_1 %uint_0 %image_atomic_value_<index>\n")
		                  .ReplaceStr("<shift32>", shift32);
		if (instruction.mimg_return_old_value)
		{
			atomic_body += String8(
			                   "%image_atomic_old_lo_<index> = OpUConvert %uint %image_atomic_old_<index>\n"
			                   "%image_atomic_old_hi64_<index> = OpShiftRightLogical %ulong %image_atomic_old_<index> %<shift32>\n"
			                   "%image_atomic_old_hi_<index> = OpUConvert %uint %image_atomic_old_hi64_<index>\n"
			                   "%image_atomic_old_lo_f_<index> = OpBitcast %float %image_atomic_old_lo_<index>\n"
			                   "%image_atomic_old_hi_f_<index> = OpBitcast %float %image_atomic_old_hi_<index>\n"
			                   "OpStore %<value_lo> %image_atomic_old_lo_f_<index>\n"
			                   "OpStore %<value_hi> %image_atomic_old_hi_f_<index>\n")
			                   .ReplaceStr("<shift32>", shift32);
		}
	} else
	{
		atomic_body = "%image_atomic_value_f_<index> = OpLoad %float %<value_lo>\n"
		              "%image_atomic_value_<index> = OpBitcast %uint %image_atomic_value_f_<index>\n"
		              "%image_atomic_texel_<index> = OpImageTexelPointer %_ptr_Image_uint %image_atomic_resource_<index> %image_atomic_coord_<index> %uint_0\n"
		              "%image_atomic_old_<index> = <atomic> %uint %image_atomic_texel_<index> %uint_1 %uint_0 %image_atomic_value_<index>\n";
		if (instruction.mimg_return_old_value)
		{
			atomic_body += "%image_atomic_old_f_<index> = OpBitcast %float %image_atomic_old_<index>\n"
			               "OpStore %<value_lo> %image_atomic_old_f_<index>\n";
		}
	}
	// Keep both the atomic side effect and its optional return inside EXEC and
	// coordinate guards. The banked path preserves this branch around atomics.
	static const char* text = R"(
%image_atomic_resource_<index> = OpAccessChain %_ptr_UniformConstant_ImageLU %textures2D_LU %<binding>
%image_atomic_image_<index> = OpLoad %ImageLU %image_atomic_resource_<index>
%image_atomic_x_f_<index> = OpLoad %float %<x>
%image_atomic_x_<index> = OpBitcast %uint %image_atomic_x_f_<index>
<y_source><coord_and_bounds>%image_atomic_exec_<index> = OpLoad %uint %exec_lo
%image_atomic_active_<index> = OpINotEqual %bool %image_atomic_exec_<index> %uint_0
%image_atomic_enabled_<index> = OpLogicalAnd %bool %image_atomic_active_<index> %image_atomic_in_bounds_<index>
OpSelectionMerge %image_atomic_merge_<index> None
OpBranchConditional %image_atomic_enabled_<index> %image_atomic_update_<index> %image_atomic_merge_<index>
%image_atomic_update_<index> = OpLabel
<atomic_body>OpBranch %image_atomic_merge_<index>
%image_atomic_merge_<index> = OpLabel
)";
	const char* atomic = ImageAtomicOp(instruction.type);
	*dst_source += String8(text).ReplaceStr("<y_source>", y_source)
	                          .ReplaceStr("<coord_and_bounds>", coord_and_bounds)
	                          .ReplaceStr("<atomic_body>", atomic_body)
	                          .ReplaceStr("ImageLU", view.image_type)
	                          .ReplaceStr("textures2D_LU", view.variable)
	                          .ReplaceStr("<atomic>", atomic)
	                          .ReplaceStr("<index>", String8::FromPrintf("%u", index))
	                          .ReplaceStr("<binding>", binding)
	                          .ReplaceStr("<x>", x.value)
	                          .ReplaceStr("<y>", y.value)
	                          .ReplaceStr("<z>", z.value)
	                          .ReplaceStr("<value_lo>", value_lo.value)
	                          .ReplaceStr("<value_hi>", value_hi.value);
	return true;
}

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
