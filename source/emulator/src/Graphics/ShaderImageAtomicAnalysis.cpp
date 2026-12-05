#include "Emulator/Graphics/Shader.h"

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {
namespace {

bool PlainRegister(const ShaderOperand& operand, ShaderOperandType type, int count, int limit)
{
	return operand.type == type && operand.size == count && operand.register_id >= 0 && operand.register_id <= limit - count &&
	       operand.multiplier == 1.0f && !operand.absolute && !operand.negate && !operand.clamp && operand.swizzle == 6u &&
	       !operand.dpp && operand.dpp_ctrl == 0u && operand.dpp_row_mask == 0u && operand.dpp_bank_mask == 0u &&
	       !operand.dpp_fetch_inactive && !operand.dpp_bound_ctrl;
}

} // namespace

bool ShaderIsImageAtomic(ShaderInstructionType type)
{
	switch (type)
	{
		case ShaderInstructionType::ImageAtomicAdd:
		case ShaderInstructionType::ImageAtomicSwap:
		case ShaderInstructionType::ImageAtomicSub:
		case ShaderInstructionType::ImageAtomicSMin:
		case ShaderInstructionType::ImageAtomicUMin:
		case ShaderInstructionType::ImageAtomicSMax:
		case ShaderInstructionType::ImageAtomicUMax:
		case ShaderInstructionType::ImageAtomicAnd:
		case ShaderInstructionType::ImageAtomicOr:
		case ShaderInstructionType::ImageAtomicXor:
			return true;
		default: return false;
	}
}

bool ShaderHasImageAtomic(const ShaderCode& code)
{
	for (const auto& inst: code.GetInstructions())
	{
		if (ShaderIsImageAtomic(inst.type)) { return true; }
	}
	return false;
}

bool ShaderHasImageAtomic64(const ShaderCode& code)
{
	for (const auto& inst: code.GetInstructions())
	{
		if (ShaderIsImageAtomic(inst.type) && inst.mimg_dmask == 3u) { return true; }
	}
	return false;
}

bool ShaderImageAtomicSupported(const ShaderInstruction& instruction)
{
	const uint8_t dim = instruction.mimg_dimension;
	const int     coords =
	    dim == 0u ? 1 : (dim == 1u || dim == 4u ? 2 : (dim == 2u || dim == 3u || dim == 5u ? 3 : 0));
	if (coords == 0) { return false; }
	const int data_dwords = instruction.mimg_dmask == 3u ? 2 : (instruction.mimg_dmask == 1u ? 1 : 0);
	if (data_dwords == 0) { return false; }
	bool addresses_ok = false;
	if (instruction.mimg_address_num == 0)
	{
		addresses_ok = PlainRegister(instruction.src[0], ShaderOperandType::Vgpr, coords, 256);
	} else if (instruction.mimg_address_num == coords && PlainRegister(instruction.src[0], ShaderOperandType::Vgpr, 1, 256))
	{
		addresses_ok = true;
		for (int i = 0; i < coords; ++i)
		{
			addresses_ok = addresses_ok && PlainRegister(instruction.mimg_address[i], ShaderOperandType::Vgpr, 1, 256);
		}
	}
	return ShaderIsImageAtomic(instruction.type) &&
	       instruction.format == ShaderInstructionFormat::Vdata1Vaddr2StVsrc2Dmask1 && instruction.src_num == 3 &&
	       !instruction.mimg_explicit_lod &&
	       PlainRegister(instruction.dst, ShaderOperandType::Vgpr, data_dwords, 256) && addresses_ok &&
	       PlainRegister(instruction.src[1], ShaderOperandType::Sgpr, 8, 104) && instruction.src[1].register_id % 4 == 0 &&
	       PlainRegister(instruction.src[2], ShaderOperandType::Vgpr, data_dwords, 256) &&
	       instruction.src[2].register_id == instruction.dst.register_id &&
	       (instruction.dst2.type == ShaderOperandType::Unknown || instruction.dst2.type == ShaderOperandType::Null);
}

bool ShaderImageAtomicResourceSupported(const ShaderCode& code, uint32_t index, const ShaderBindResources& bind)
{
	const int descriptor = ShaderFindImageStorageTextureDescriptor(code, index, bind, 0);
	if (descriptor < 0) { return false; }
	const auto& inst    = code.GetInstructions().At(index);
	const auto& texture = bind.textures2D.desc[descriptor].texture;
	const auto  type    = texture.Type();
	// Require the bound resource dimensionality to match the instruction DIM (8+dim: 1D..2DArray).
	const bool format_ok = inst.mimg_dmask == 3u ? (texture.Format() == 62u)
	                                             : (texture.Format() == 20u || texture.Format() == 21u);
	return inst.mimg_dimension <= 5u && type == 8u + inst.mimg_dimension && format_ok;
}

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
