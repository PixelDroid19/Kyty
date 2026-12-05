#include "ShaderParseInternal.h"

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {

static void SetBufferFormatD16(ShaderInstruction* inst, ShaderInstructionType type, int vgprs)
{
	inst->type        = type;
	inst->format      = vgprs == 1 ? ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen : ShaderInstructionFormat::Vdata2VaddrSvSoffsIdxen;
	inst->src[1].size = 4;
	inst->dst.size    = vgprs;
}

// The 64-bit atomics take the data pair in vdata[0:1].
static void SetBufferAtomicX2(ShaderInstruction* inst, ShaderInstructionType type)
{
	inst->type        = type;
	inst->format      = ShaderInstructionFormat::Vdata2VaddrSvSoffsIdxen;
	inst->src[1].size = 4;
	inst->dst.size    = 2;
}

KYTY_SHADER_PARSER(shader_parse_mubuf)
{
	EXIT_IF(dst == nullptr);
	EXIT_IF(src == nullptr);
	EXIT_IF(buffer == nullptr || buffer < src);

	KYTY_TYPE_STR("mubuf");

	uint32_t opcode = (buffer[0] >> 18u) & 0xffu;
	uint32_t lds    = (buffer[0] >> 16u) & 0x1u;
	uint32_t bit15  = (buffer[0] >> 15u) & 0x1u;
	uint32_t glc    = (buffer[0] >> 14u) & 0x1u;
	uint32_t idxen  = (buffer[0] >> 13u) & 0x1u;
	uint32_t offen  = (buffer[0] >> 12u) & 0x1u;
	uint32_t offset = (buffer[0] >> 0u) & 0xfffu;

	uint32_t soffset = (buffer[1] >> 24u) & 0xffu;
	uint32_t tfe     = (buffer[1] >> 23u) & 0x1u;
	uint32_t slc     = (buffer[1] >> 22u) & 0x1u;
	uint32_t srsrc   = (buffer[1] >> 16u) & 0x1fu;
	uint32_t vdata   = (buffer[1] >> 8u) & 0xffu;
	uint32_t vaddr   = (buffer[1] >> 0u) & 0xffu;

	uint32_t size = 2;

	ShaderInstruction inst;
	inst.pc      = pc;
	inst.dst     = operand_parse(vdata + 256);
	inst.src_num = 3;
	inst.src[0]  = operand_parse(vaddr + 256);
	inst.src[1]  = operand_parse(srsrc * 4);
	inst.src[2]  = operand_parse(soffset);
	inst.buffer_imm_offset = static_cast<uint16_t>(offset);
	inst.buffer_idxen      = idxen == 1;
	inst.buffer_offen      = offen == 1;
	inst.buffer_return_old_value = glc == 1;
	// RDNA2 table 98: bit 15 is DLC. The legacy GCN encoding uses ADDR64
	// there, which this address tuple cannot represent; retain its rejection.
	const uint32_t dlc = next_gen ? bit15 : 0u;
	const uint32_t unmodeled = (next_gen ? 0u : bit15) | ((buffer[0] >> 17u) & 1u) | ((buffer[1] >> 21u) & 1u);
	inst.buffer_flags = static_cast<uint8_t>(lds | (slc << 1u) | (tfe << 2u) | (dlc << 3u) | (unmodeled << 7u));
	inst.src[0].size += static_cast<int>(offen);

	if (inst.src[2].type == ShaderOperandType::LiteralConstant)
	{
		inst.src[2].constant.u = buffer[size];
		size++;
	}

	// Legacy recompiler paths still encode the immediate in the scalar offset.
	// Gen5 takes the split path above so the immediate remains inside the
	// descriptor swizzle and S_OFFSET remains outside it.
	if (!next_gen && offset != 0u)
	{
		if (inst.src[2].type == ShaderOperandType::IntegerInlineConstant)
		{
			inst.src[2].type       = ShaderOperandType::LiteralConstant;
			inst.src[2].constant.u = static_cast<uint32_t>(inst.src[2].constant.i) + offset;
			inst.src[2].size       = 0;
		} else if (inst.src[2].type == ShaderOperandType::LiteralConstant)
		{
			inst.src[2].constant.u += offset;
		} else
		{
			// The legacy paths read only the scalar offset, so a register S_OFFSET would drop the immediate.
			EXIT("unsupported legacy mubuf immediate offset with register soffset: opcode=0x%02" PRIx32 " pc=0x%08" PRIx32 "\n", opcode,
			     pc);
		}
		inst.buffer_imm_offset = 0;
	}

	switch (opcode)
	{
		case 0x00:
			inst.type        = ShaderInstructionType::BufferLoadFormatX;
			inst.format      = ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen;
			inst.src[1].size = 4;
			break;
		case 0x01:
			inst.type        = ShaderInstructionType::BufferLoadFormatXy;
			inst.format      = ShaderInstructionFormat::Vdata2VaddrSvSoffsIdxen;
			inst.src[1].size = 4;
			inst.dst.size    = 2;
			break;
		case 0x02:
			inst.type        = ShaderInstructionType::BufferLoadFormatXyz;
			inst.format      = ShaderInstructionFormat::Vdata3VaddrSvSoffsIdxen;
			inst.src[1].size = 4;
			inst.dst.size    = 3;
			break;
		case 0x03:
			inst.type        = ShaderInstructionType::BufferLoadFormatXyzw;
			inst.format      = ShaderInstructionFormat::Vdata4VaddrSvSoffsIdxen;
			inst.src[1].size = 4;
			inst.dst.size    = 4;
			break;
		case 0x04:
			inst.type        = ShaderInstructionType::BufferStoreFormatX;
			inst.format      = ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen;
			inst.src[1].size = 4;
			break;
		case 0x05:
			inst.type        = ShaderInstructionType::BufferStoreFormatXy;
			inst.format      = ShaderInstructionFormat::Vdata2VaddrSvSoffsIdxen;
			inst.src[1].size = 4;
			inst.dst.size    = 2;
			break;
		case 0x06: KYTY_NI("buffer_store_format_xyz"); break;
		case 0x07:
			inst.type        = ShaderInstructionType::BufferStoreFormatXyzw;
			inst.format      = ShaderInstructionFormat::Vdata4VaddrSvSoffsIdxen;
			inst.src[1].size = 4;
			inst.dst.size    = 4;
			break;
		case 0x08:
			inst.type        = ShaderInstructionType::BufferLoadUbyte;
			inst.format      = ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen;
			inst.src[1].size = 4;
			break;
		case 0x09:
			inst.type        = ShaderInstructionType::BufferLoadSbyte;
			inst.format      = ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen;
			inst.src[1].size = 4;
			break;
		case 0x0A:
			inst.type        = ShaderInstructionType::BufferLoadUshort;
			inst.format      = ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen;
			inst.src[1].size = 4;
			break;
		case 0x0B:
			inst.type        = ShaderInstructionType::BufferLoadSshort;
			inst.format      = ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen;
			inst.src[1].size = 4;
			break;
		case 0x0c:
			inst.type = ShaderInstructionType::BufferLoadDword;
			inst.format =
			    (offen == 1 ? ShaderInstructionFormat::Vdata1Vaddr2SvSoffsOffenIdxen : ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen);
			inst.src[1].size = 4;
			// With LDS=1 the dword goes to LDS and VDATA is not written.
			if (next_gen && lds == 1u)
			{
				inst.dst = operand_parse(125);
			}
			break;
		case 0x0D:
			inst.type        = ShaderInstructionType::BufferLoadDwordx2;
			inst.format      = ShaderInstructionFormat::Vdata2VaddrSvSoffsIdxen;
			inst.src[1].size = 4;
			inst.dst.size    = 2;
			break;
		case 0x0E:
			inst.type        = ShaderInstructionType::BufferLoadDwordx4;
			inst.format      = ShaderInstructionFormat::Vdata4VaddrSvSoffsIdxen;
			inst.src[1].size = 4;
			inst.dst.size    = 4;
			break;
		case 0x0F:
			inst.type        = ShaderInstructionType::BufferLoadDwordx3;
			inst.format      = ShaderInstructionFormat::Vdata3VaddrSvSoffsIdxen;
			inst.src[1].size = 4;
			inst.dst.size    = 3;
			break;
		case 0x18:
			inst.type        = ShaderInstructionType::BufferStoreByte;
			inst.format      = (offen == 1 ? ShaderInstructionFormat::Vdata1VaddrSvSoffsOffen
			                              : ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen);
			inst.src[1].size = 4;
			break;
		case 0x1A:
			inst.type        = ShaderInstructionType::BufferStoreShort;
			inst.format      = (offen == 1 ? ShaderInstructionFormat::Vdata1VaddrSvSoffsOffen
			                              : ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen);
			inst.src[1].size = 4;
			break;
		case 0x1c:
			inst.type        = ShaderInstructionType::BufferStoreDword;
			inst.format      = (offen == 1 ? ShaderInstructionFormat::Vdata1VaddrSvSoffsOffen
			                              : ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen);
			inst.src[1].size = 4;
			break;
		case 0x1D:
			inst.type        = ShaderInstructionType::BufferStoreDwordx2;
			inst.format      = ShaderInstructionFormat::Vdata2VaddrSvSoffsIdxen;
			inst.src[1].size = 4;
			inst.dst.size    = 2;
			break;
		case 0x1E:
			inst.type        = ShaderInstructionType::BufferStoreDwordx4;
			inst.format      = ShaderInstructionFormat::Vdata4VaddrSvSoffsIdxen;
			inst.src[1].size = 4;
			inst.dst.size    = 4;
			break;
		case 0x1F:
			inst.type        = ShaderInstructionType::BufferStoreDwordx3;
			inst.format      = ShaderInstructionFormat::Vdata3VaddrSvSoffsIdxen;
			inst.src[1].size = 4;
			inst.dst.size    = 3;
			break;
		case 0x30:
			inst.type        = ShaderInstructionType::BufferAtomicSwap;
			inst.format      = ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen;
			inst.src[1].size = 4;
			break;
		case 0x31:
			inst.type        = ShaderInstructionType::BufferAtomicCmpswap;
			inst.format      = ShaderInstructionFormat::Vdata2VaddrSvSoffsIdxen;
			inst.src[1].size = 4;
			inst.dst.size    = 2;
			break;
		case 0x32:
			inst.type        = ShaderInstructionType::BufferAtomicAdd;
			inst.format      = ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen;
			inst.src[1].size = 4;
			break;
		case 0x33:
			inst.type        = ShaderInstructionType::BufferAtomicSub;
			inst.format      = ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen;
			inst.src[1].size = 4;
			break;
		case 0x34:
			if (next_gen)
			{
				KYTY_UNKNOWN_OP();
			} else
			{
				KYTY_NI("buffer_atomic_rsub");
			}
			break;
		case 0x35:
			inst.type        = ShaderInstructionType::BufferAtomicSmin;
			inst.format      = ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen;
			inst.src[1].size = 4;
			break;
		case 0x36:
			inst.type        = ShaderInstructionType::BufferAtomicUmin;
			inst.format      = ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen;
			inst.src[1].size = 4;
			break;
		case 0x37:
			inst.type        = ShaderInstructionType::BufferAtomicSmax;
			inst.format      = ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen;
			inst.src[1].size = 4;
			break;
		case 0x38:
			inst.type        = ShaderInstructionType::BufferAtomicUmax;
			inst.format      = ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen;
			inst.src[1].size = 4;
			break;
		case 0x39:
			inst.type        = ShaderInstructionType::BufferAtomicAnd;
			inst.format      = ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen;
			inst.src[1].size = 4;
			break;
		case 0x3A:
			inst.type        = ShaderInstructionType::BufferAtomicOr;
			inst.format      = ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen;
			inst.src[1].size = 4;
			break;
		case 0x3B:
			inst.type        = ShaderInstructionType::BufferAtomicXor;
			inst.format      = ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen;
			inst.src[1].size = 4;
			break;
		case 0x3C: KYTY_NI("buffer_atomic_inc"); break;
		case 0x3D: KYTY_NI("buffer_atomic_dec"); break;
		case 0x3E: KYTY_NI("buffer_atomic_fcmpswap"); break;
		case 0x3F:
		case 0x40:
			inst.type        = opcode == 0x3F ? ShaderInstructionType::BufferAtomicFmin : ShaderInstructionType::BufferAtomicFmax;
			inst.format      = ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen;
			inst.src[1].size = 4;
			break;
		case 0x50: SetBufferAtomicX2(&inst, ShaderInstructionType::BufferAtomicSwapX2); break;
		case 0x51: KYTY_NI("buffer_atomic_cmpswap_x2"); break;
		case 0x52: SetBufferAtomicX2(&inst, ShaderInstructionType::BufferAtomicAddX2); break;
		case 0x53: SetBufferAtomicX2(&inst, ShaderInstructionType::BufferAtomicSubX2); break;
		case 0x54: KYTY_NI("buffer_atomic_rsub_x2"); break;
		case 0x55: SetBufferAtomicX2(&inst, ShaderInstructionType::BufferAtomicSminX2); break;
		case 0x56: SetBufferAtomicX2(&inst, ShaderInstructionType::BufferAtomicUminX2); break;
		case 0x57: SetBufferAtomicX2(&inst, ShaderInstructionType::BufferAtomicSmaxX2); break;
		case 0x58: SetBufferAtomicX2(&inst, ShaderInstructionType::BufferAtomicUmaxX2); break;
		case 0x59: SetBufferAtomicX2(&inst, ShaderInstructionType::BufferAtomicAndX2); break;
		case 0x5A: SetBufferAtomicX2(&inst, ShaderInstructionType::BufferAtomicOrX2); break;
		case 0x5B: SetBufferAtomicX2(&inst, ShaderInstructionType::BufferAtomicXorX2); break;
		case 0x5C: KYTY_NI("buffer_atomic_inc_x2"); break;
		case 0x5D: KYTY_NI("buffer_atomic_dec_x2"); break;
		case 0x5E: KYTY_NI("buffer_atomic_fcmpswap_x2"); break;
		case 0x5F: KYTY_NI("buffer_atomic_fmin_x2"); break;
		case 0x60: KYTY_NI("buffer_atomic_fmax_x2"); break;
		case 0x26: SetBufferFormatD16(&inst, ShaderInstructionType::BufferLoadFormatD16HiX, 1); break;
		case 0x27: SetBufferFormatD16(&inst, ShaderInstructionType::BufferStoreFormatD16HiX, 1); break;
		case 0x71:
			if (next_gen)
			{
				KYTY_UNKNOWN_OP();
			} else
			{
				KYTY_NI("buffer_wbinvl1");
			}
			break;
		// D16 formats pack two 16-bit components per VGPR, low half first; an odd count uses the low half of the last.
		case 0x80: SetBufferFormatD16(&inst, ShaderInstructionType::BufferLoadFormatD16X, 1); break;
		case 0x81: SetBufferFormatD16(&inst, ShaderInstructionType::BufferLoadFormatD16Xy, 1); break;
		case 0x82: SetBufferFormatD16(&inst, ShaderInstructionType::BufferLoadFormatD16Xyz, 2); break;
		case 0x83: SetBufferFormatD16(&inst, ShaderInstructionType::BufferLoadFormatD16Xyzw, 2); break;
		case 0x84: SetBufferFormatD16(&inst, ShaderInstructionType::BufferStoreFormatD16X, 1); break;
		case 0x85: SetBufferFormatD16(&inst, ShaderInstructionType::BufferStoreFormatD16Xy, 1); break;
		case 0x86: SetBufferFormatD16(&inst, ShaderInstructionType::BufferStoreFormatD16Xyz, 2); break;
		case 0x87: SetBufferFormatD16(&inst, ShaderInstructionType::BufferStoreFormatD16Xyzw, 2); break;

		default: KYTY_UNKNOWN_OP();
	}

	dst->GetInstructions().Add(inst);

	return size;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
