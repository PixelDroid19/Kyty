#include "ShaderParseInternal.h"

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {

// RDNA2 ISA Table 85 plus the VOP2 carry opcodes promoted to VOP3: bits
// [14:8] hold SDST instead of OPSEL/ABS.
static bool is_gen5_vop3b(uint32_t opcode, bool next_gen)
{
	return next_gen && ((opcode >= 0x128u && opcode <= 0x12au) || opcode == 0x16du || opcode == 0x16eu || opcode == 0x176u ||
	                    opcode == 0x177u || opcode == 0x30fu || opcode == 0x310u || opcode == 0x319u);
}

KYTY_SHADER_PARSER(shader_parse_vop3)
{
	EXIT_IF(dst == nullptr);
	EXIT_IF(src == nullptr);
	EXIT_IF(buffer == nullptr || buffer < src);

	KYTY_TYPE_STR("vop3");

	uint32_t   opcode         = (next_gen ? (buffer[0] >> 16u) & 0x3ffu : (buffer[0] >> 17u) & 0x1ffu);
	uint32_t   clamp          = (next_gen ? (buffer[0] >> 15u) & 0x1u : (buffer[0] >> 11u) & 0x1u);
	const bool is_vop3b = is_gen5_vop3b(opcode, next_gen);
	uint32_t   op_sel   = (next_gen && !is_vop3b ? (buffer[0] >> 11u) & 0xfu : 0);
	uint32_t   abs      = (is_vop3b ? 0 : (buffer[0] >> 8u) & 0x7u);
	uint32_t   vdst           = (buffer[0] >> 0u) & 0xffu;
	uint32_t   sdst           = (buffer[0] >> 8u) & 0x7fu;
	uint32_t   neg            = (buffer[1] >> 29u) & 0x7u;
	uint32_t   omod           = (buffer[1] >> 27u) & 0x3u;
	uint32_t   src0           = (buffer[1] >> 0u) & 0x1ffu;
	uint32_t   src1           = (buffer[1] >> 9u) & 0x1ffu;
	uint32_t   src2           = (buffer[1] >> 18u) & 0x1ffu;
	const bool permlane = next_gen && (opcode == 0x377u || opcode == 0x378u);
	const bool half_opsel = next_gen && (opcode == 0x340u || opcode == 0x34bu || opcode == 0x351u || opcode == 0x354u || opcode == 0x357u ||
	                                     opcode == 0x35eu || (opcode >= 0x303u && opcode <= 0x30eu && opcode != 0x306u) || opcode == 0x311u ||
	                                     opcode == 0x314u);
	// OPSEL selects 16-bit halves; only these emitters read it.
	if (op_sel != 0 && !permlane && !half_opsel)
	{
		EXIT("unsupported VOP3 op_sel: opcode=0x%03" PRIx32 " op_sel=0x%" PRIx32 " pc=0x%08" PRIx32 " crc32=0x%08" PRIx32 "\n", opcode, op_sel, pc,
		     dst->GetCrc32());
	}

	ShaderInstruction inst;
	inst.pc      = pc;
	inst.vop3_op_sel = static_cast<uint8_t>(op_sel);
	inst.vop3_omod   = static_cast<uint8_t>(omod);
	inst.src[0]  = operand_parse(src0);
	inst.src[1]  = operand_parse(src1);
	inst.src[2]  = operand_parse(src2);
	inst.src_num = 3;
	inst.dst     = operand_parse(vdst + 256);

	switch (omod)
	{
		case 0: inst.dst.multiplier = 1.0f; break;
		case 1: inst.dst.multiplier = 2.0f; break;
		case 2: inst.dst.multiplier = 4.0f; break;
		case 3: inst.dst.multiplier = 0.5f; break;
		default: break;
	}

	if ((neg & 0x1u) != 0)
	{
		inst.src[0].negate = true;
	}
	if ((neg & 0x2u) != 0)
	{
		inst.src[1].negate = true;
	}
	if ((neg & 0x4u) != 0)
	{
		inst.src[2].negate = true;
	}

	uint32_t size = 2;

	inst.format = ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2;

	// The two-operand 16-bit integer opcodes keep their third encoded source field unused.
	const auto binary16 = [&inst](ShaderInstructionType type)
	{
		inst.type    = type;
		inst.format  = ShaderInstructionFormat::SVdstSVsrc0SVsrc1;
		inst.src_num = 2;
	};

	// The VOP3 form of an integer VOP1 op is the VOP1 op when it encodes no modifier; the ISA defines none for them.
	const auto unmodified_vop1 = [&](ShaderInstructionType type)
	{
		if (abs != 0u || neg != 0u || clamp != 0u || omod != 0u)
		{
			EXIT("unsupported VOP3 modifiers on an integer VOP1 op: opcode=0x%03" PRIx32 " abs=%u neg=%u clamp=%u omod=%u pc=0x%08" PRIx32
			     " crc32=0x%08" PRIx32 "\n",
			     opcode, abs, neg, clamp, omod, pc, dst->GetCrc32());
		}
		inst.type = type;
	};

	if (opcode >= 0 && opcode <= 0xff)
	{
		/* VOPC using VOP3 encoding */
		inst.format   = ShaderInstructionFormat::SmaskVsrc0Vsrc1;
		inst.src_num  = 2;
		inst.dst      = operand_parse(vdst);
		// VCC_HI names one scalar mask dword; VCC_LO can name the pair.
		inst.dst.size = next_gen && inst.dst.type == ShaderOperandType::VccHi ? 1 : 2;
	}

	if (opcode >= 0x100 && opcode <= 0x13d)
	{
		/* VOP2 using VOP3 encoding */
		inst.format  = ShaderInstructionFormat::SVdstSVsrc0SVsrc1;
		inst.src_num = 2;
	}

	if (opcode >= 0x180 && opcode <= 0x1e8)
	{
		/* VOP1 using VOP3 encoding */
		inst.format  = ShaderInstructionFormat::SVdstSVsrc0;
		inst.src_num = 1;
	}

	switch (opcode)
	{
		/* VOPC using VOP3 encoding */
		case 0x00: inst.type = ShaderInstructionType::VCmpFF32; break;
		case 0x01: inst.type = ShaderInstructionType::VCmpLtF32; break;
		case 0x02: inst.type = ShaderInstructionType::VCmpEqF32; break;
		case 0x03: inst.type = ShaderInstructionType::VCmpLeF32; break;
		case 0x04: inst.type = ShaderInstructionType::VCmpGtF32; break;
		case 0x05: inst.type = ShaderInstructionType::VCmpLgF32; break;
		case 0x06: inst.type = ShaderInstructionType::VCmpGeF32; break;
		case 0x07: inst.type = ShaderInstructionType::VCmpOF32; break;
		case 0x08: inst.type = ShaderInstructionType::VCmpUF32; break;
		case 0x09: inst.type = ShaderInstructionType::VCmpNgeF32; break;
		case 0x0a: inst.type = ShaderInstructionType::VCmpNlgF32; break;
		case 0x0b: inst.type = ShaderInstructionType::VCmpNgtF32; break;
		case 0x0c: inst.type = ShaderInstructionType::VCmpNleF32; break;
		case 0x0d: inst.type = ShaderInstructionType::VCmpNeqF32; break;
		case 0x0e: inst.type = ShaderInstructionType::VCmpNltF32; break;
		case 0x0f: inst.type = ShaderInstructionType::VCmpTruF32; break;
		case 0x10: inst.type = ShaderInstructionType::VCmpxFF32; break;
		case 0x11: inst.type = ShaderInstructionType::VCmpxLtF32; break;
		case 0x12: inst.type = ShaderInstructionType::VCmpxEqF32; break;
		case 0x13: inst.type = ShaderInstructionType::VCmpxLeF32; break;
		case 0x14: inst.type = ShaderInstructionType::VCmpxGtF32; break;
		case 0x15: inst.type = ShaderInstructionType::VCmpxLgF32; break;
		case 0x16: inst.type = ShaderInstructionType::VCmpxGeF32; break;
		case 0x17: inst.type = ShaderInstructionType::VCmpxOF32; break;
		case 0x18: inst.type = ShaderInstructionType::VCmpxUF32; break;
		case 0x19: inst.type = ShaderInstructionType::VCmpxNgeF32; break;
		case 0x1A: inst.type = ShaderInstructionType::VCmpxNlgF32; break;
		case 0x1B: inst.type = ShaderInstructionType::VCmpxNgtF32; break;
		case 0x1C: inst.type = ShaderInstructionType::VCmpxNleF32; break;
		case 0x1d: inst.type = ShaderInstructionType::VCmpxNeqF32; break;
		case 0x1E: inst.type = ShaderInstructionType::VCmpxNltF32; break;
		case 0x1F: inst.type = ShaderInstructionType::VCmpxTruF32; break;
		case 0x20: inst.type = ShaderInstructionType::VCmpFF64; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0x21: inst.type = ShaderInstructionType::VCmpLtF64; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0x22: inst.type = ShaderInstructionType::VCmpEqF64; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0x23: inst.type = ShaderInstructionType::VCmpLeF64; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0x24: inst.type = ShaderInstructionType::VCmpGtF64; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0x25: inst.type = ShaderInstructionType::VCmpLgF64; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0x26: inst.type = ShaderInstructionType::VCmpGeF64; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0x27: inst.type = ShaderInstructionType::VCmpOF64; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0x28: inst.type = ShaderInstructionType::VCmpUF64; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0x29: inst.type = ShaderInstructionType::VCmpNgeF64; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0x2A: inst.type = ShaderInstructionType::VCmpNlgF64; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0x2B: inst.type = ShaderInstructionType::VCmpNgtF64; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0x2C: inst.type = ShaderInstructionType::VCmpNleF64; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0x2D: inst.type = ShaderInstructionType::VCmpNeqF64; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0x2E: inst.type = ShaderInstructionType::VCmpNltF64; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0x2F: inst.type = ShaderInstructionType::VCmpTruF64; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0x30: inst.type = ShaderInstructionType::VCmpxFF32; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0x31: inst.type = ShaderInstructionType::VCmpxLtF64; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0x32: inst.type = ShaderInstructionType::VCmpxEqF64; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0x33: inst.type = ShaderInstructionType::VCmpxLeF64; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0x34: inst.type = ShaderInstructionType::VCmpxGtF64; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0x35: inst.type = ShaderInstructionType::VCmpxLgF64; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0x36: inst.type = ShaderInstructionType::VCmpxGeF64; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0x37: inst.type = ShaderInstructionType::VCmpxOF64; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0x38: inst.type = ShaderInstructionType::VCmpxUF64; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0x39: inst.type = ShaderInstructionType::VCmpxNgeF64; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0x3A: inst.type = ShaderInstructionType::VCmpxNlgF64; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0x3B: inst.type = ShaderInstructionType::VCmpxNgtF64; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0x3C: inst.type = ShaderInstructionType::VCmpxNleF64; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0x3D: inst.type = ShaderInstructionType::VCmpxNeqF64; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0x3E: inst.type = ShaderInstructionType::VCmpxNltF64; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0x3F: inst.type = ShaderInstructionType::VCmpxTruF32; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0x40: KYTY_NI("v_cmps_f_f32"); break;
		case 0x41: KYTY_NI("v_cmps_lt_f32"); break;
		case 0x42: KYTY_NI("v_cmps_eq_f32"); break;
		case 0x43: KYTY_NI("v_cmps_le_f32"); break;
		case 0x44: KYTY_NI("v_cmps_gt_f32"); break;
		case 0x45: KYTY_NI("v_cmps_lg_f32"); break;
		case 0x46: KYTY_NI("v_cmps_ge_f32"); break;
		case 0x47: KYTY_NI("v_cmps_o_f32"); break;
		case 0x48: KYTY_NI("v_cmps_u_f32"); break;
		case 0x49: KYTY_NI("v_cmps_nge_f32"); break;
		case 0x4A: KYTY_NI("v_cmps_nlg_f32"); break;
		case 0x4B: KYTY_NI("v_cmps_ngt_f32"); break;
		case 0x4C: KYTY_NI("v_cmps_nle_f32"); break;
		case 0x4D: KYTY_NI("v_cmps_neq_f32"); break;
		case 0x4E: KYTY_NI("v_cmps_nlt_f32"); break;
		case 0x4F: KYTY_NI("v_cmps_tru_f32"); break;
		case 0x50: KYTY_NI("v_cmpsx_f_f32"); break;
		case 0x51: KYTY_NI("v_cmpsx_lt_f32"); break;
		case 0x52: KYTY_NI("v_cmpsx_eq_f32"); break;
		case 0x53: KYTY_NI("v_cmpsx_le_f32"); break;
		case 0x54: KYTY_NI("v_cmpsx_gt_f32"); break;
		case 0x55: KYTY_NI("v_cmpsx_lg_f32"); break;
		case 0x56: KYTY_NI("v_cmpsx_ge_f32"); break;
		case 0x57: KYTY_NI("v_cmpsx_o_f32"); break;
		case 0x58: KYTY_NI("v_cmpsx_u_f32"); break;
		case 0x59: KYTY_NI("v_cmpsx_nge_f32"); break;
		case 0x5A: KYTY_NI("v_cmpsx_nlg_f32"); break;
		case 0x5B: KYTY_NI("v_cmpsx_ngt_f32"); break;
		case 0x5C: KYTY_NI("v_cmpsx_nle_f32"); break;
		case 0x5D: KYTY_NI("v_cmpsx_neq_f32"); break;
		case 0x5E: KYTY_NI("v_cmpsx_nlt_f32"); break;
		case 0x5F: KYTY_NI("v_cmpsx_tru_f32"); break;
		case 0x60: KYTY_NI("v_cmps_f_f64"); break;
		case 0x61: KYTY_NI("v_cmps_lt_f64"); break;
		case 0x62: KYTY_NI("v_cmps_eq_f64"); break;
		case 0x63: KYTY_NI("v_cmps_le_f64"); break;
		case 0x64: KYTY_NI("v_cmps_gt_f64"); break;
		case 0x65: KYTY_NI("v_cmps_lg_f64"); break;
		case 0x66: KYTY_NI("v_cmps_ge_f64"); break;
		case 0x67: KYTY_NI("v_cmps_o_f64"); break;
		case 0x68: KYTY_NI("v_cmps_u_f64"); break;
		case 0x69: KYTY_NI("v_cmps_nge_f64"); break;
		case 0x6A: KYTY_NI("v_cmps_nlg_f64"); break;
		case 0x6B: KYTY_NI("v_cmps_ngt_f64"); break;
		case 0x6C: KYTY_NI("v_cmps_nle_f64"); break;
		case 0x6D: KYTY_NI("v_cmps_neq_f64"); break;
		case 0x6E: KYTY_NI("v_cmps_nlt_f64"); break;
		case 0x6F: KYTY_NI("v_cmps_tru_f64"); break;
		case 0x70: KYTY_NI("v_cmpsx_f_f64"); break;
		case 0x71: KYTY_NI("v_cmpsx_lt_f64"); break;
		case 0x72: KYTY_NI("v_cmpsx_eq_f64"); break;
		case 0x73: KYTY_NI("v_cmpsx_le_f64"); break;
		case 0x74: KYTY_NI("v_cmpsx_gt_f64"); break;
		case 0x75: KYTY_NI("v_cmpsx_lg_f64"); break;
		case 0x76: KYTY_NI("v_cmpsx_ge_f64"); break;
		case 0x77: KYTY_NI("v_cmpsx_o_f64"); break;
		case 0x78: KYTY_NI("v_cmpsx_u_f64"); break;
		case 0x79: KYTY_NI("v_cmpsx_nge_f64"); break;
		case 0x7A: KYTY_NI("v_cmpsx_nlg_f64"); break;
		case 0x7B: KYTY_NI("v_cmpsx_ngt_f64"); break;
		case 0x7C: KYTY_NI("v_cmpsx_nle_f64"); break;
		case 0x7D: KYTY_NI("v_cmpsx_neq_f64"); break;
		case 0x7E: KYTY_NI("v_cmpsx_nlt_f64"); break;
		case 0x7F: KYTY_NI("v_cmpsx_tru_f64"); break;
		case 0x80: inst.type = ShaderInstructionType::VCmpFI32; break;
		case 0x81: inst.type = ShaderInstructionType::VCmpLtI32; break;
		case 0x82: inst.type = ShaderInstructionType::VCmpEqI32; break;
		case 0x83: inst.type = ShaderInstructionType::VCmpLeI32; break;
		case 0x84: inst.type = ShaderInstructionType::VCmpGtI32; break;
		case 0x85: inst.type = ShaderInstructionType::VCmpNeI32; break;
		case 0x86: inst.type = ShaderInstructionType::VCmpGeI32; break;
		case 0x87: inst.type = ShaderInstructionType::VCmpTI32; break;
		case 0x88: inst.type = ShaderInstructionType::VCmpClassF32; break;
		case 0x89: inst.type = ShaderInstructionType::VCmpLtI16; break;
		case 0x8A: inst.type = ShaderInstructionType::VCmpEqI16; break;
		case 0x8B: inst.type = ShaderInstructionType::VCmpLeI16; break;
		case 0x8C: inst.type = ShaderInstructionType::VCmpGtI16; break;
		case 0x8D: inst.type = ShaderInstructionType::VCmpNeI16; break;
		case 0x8E: inst.type = ShaderInstructionType::VCmpGeI16; break;
		case 0x8F: inst.type = ShaderInstructionType::VCmpClassF16; break;
		case 0x90: inst.type = ShaderInstructionType::VCmpxFF32; break;
		case 0x91: inst.type = ShaderInstructionType::VCmpxLtI32; break;
		case 0x92: inst.type = ShaderInstructionType::VCmpxEqI32; break;
		case 0x93: inst.type = ShaderInstructionType::VCmpxLeI32; break;
		case 0x94: inst.type = ShaderInstructionType::VCmpxGtI32; break;
		case 0x95: inst.type = ShaderInstructionType::VCmpxNeI32; break;
		case 0x96: inst.type = ShaderInstructionType::VCmpxGeI32; break;
		case 0x97: inst.type = ShaderInstructionType::VCmpxTruF32; break;
		case 0x98: inst.type = ShaderInstructionType::VCmpxClassF32; break;
		case 0x99: inst.type = ShaderInstructionType::VCmpxLtI16; break;
		case 0x9A: inst.type = ShaderInstructionType::VCmpxEqI16; break;
		case 0x9B: inst.type = ShaderInstructionType::VCmpxLeI16; break;
		case 0x9C: inst.type = ShaderInstructionType::VCmpxGtI16; break;
		case 0x9D: inst.type = ShaderInstructionType::VCmpxNeI16; break;
		case 0x9E: inst.type = ShaderInstructionType::VCmpxGeI16; break;
		case 0x9F: inst.type = ShaderInstructionType::VCmpxClassF16; break;
		case 0xA0:
			inst.type        = ShaderInstructionType::VCmpFU64;
			inst.format      = ShaderInstructionFormat::Sdst2Ssrc02Ssrc12;
			inst.src[0].size = 2;
			inst.src[1].size = 2;
			break;
		case 0xA1:
			inst.type        = ShaderInstructionType::VCmpLtI64;
			inst.format      = ShaderInstructionFormat::Sdst2Ssrc02Ssrc12;
			inst.src[0].size = 2;
			inst.src[1].size = 2;
			break;
		case 0xA2:
			inst.type        = ShaderInstructionType::VCmpEqI64;
			inst.format      = ShaderInstructionFormat::Sdst2Ssrc02Ssrc12;
			inst.src[0].size = 2;
			inst.src[1].size = 2;
			break;
		case 0xA3:
			inst.type        = ShaderInstructionType::VCmpLeI64;
			inst.format      = ShaderInstructionFormat::Sdst2Ssrc02Ssrc12;
			inst.src[0].size = 2;
			inst.src[1].size = 2;
			break;
		case 0xA4:
			inst.type        = ShaderInstructionType::VCmpGtI64;
			inst.format      = ShaderInstructionFormat::Sdst2Ssrc02Ssrc12;
			inst.src[0].size = 2;
			inst.src[1].size = 2;
			break;
		case 0xA5:
			inst.type        = ShaderInstructionType::VCmpNeI64;
			inst.format      = ShaderInstructionFormat::Sdst2Ssrc02Ssrc12;
			inst.src[0].size = 2;
			inst.src[1].size = 2;
			break;
		case 0xA6:
			inst.type        = ShaderInstructionType::VCmpGeI64;
			inst.format      = ShaderInstructionFormat::Sdst2Ssrc02Ssrc12;
			inst.src[0].size = 2;
			inst.src[1].size = 2;
			break;
		case 0xA7:
			inst.type        = ShaderInstructionType::VCmpTU64;
			inst.format      = ShaderInstructionFormat::Sdst2Ssrc02Ssrc12;
			inst.src[0].size = 2;
			inst.src[1].size = 2;
			break;
		case 0xA8: inst.type = ShaderInstructionType::VCmpClassF64; inst.src[0].size = 2; break;
		case 0xA9: inst.type = ShaderInstructionType::VCmpLtU16; break;
		case 0xAA: inst.type = ShaderInstructionType::VCmpEqU16; break;
		case 0xAB: inst.type = ShaderInstructionType::VCmpLeU16; break;
		case 0xAC: inst.type = ShaderInstructionType::VCmpGtU16; break;
		case 0xAD: inst.type = ShaderInstructionType::VCmpNeU16; break;
		case 0xAE: inst.type = ShaderInstructionType::VCmpGeU16; break;
		case 0xB0: inst.type = ShaderInstructionType::VCmpxFF32; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0xB1:
			inst.type        = ShaderInstructionType::VCmpxLtI64;
			inst.format      = ShaderInstructionFormat::Sdst2Ssrc02Ssrc12;
			inst.src[0].size = 2;
			inst.src[1].size = 2;
			break;
		case 0xB2:
			inst.type        = ShaderInstructionType::VCmpxEqI64;
			inst.format      = ShaderInstructionFormat::Sdst2Ssrc02Ssrc12;
			inst.src[0].size = 2;
			inst.src[1].size = 2;
			break;
		case 0xB3:
			inst.type        = ShaderInstructionType::VCmpxLeI64;
			inst.format      = ShaderInstructionFormat::Sdst2Ssrc02Ssrc12;
			inst.src[0].size = 2;
			inst.src[1].size = 2;
			break;
		case 0xB4:
			inst.type        = ShaderInstructionType::VCmpxGtI64;
			inst.format      = ShaderInstructionFormat::Sdst2Ssrc02Ssrc12;
			inst.src[0].size = 2;
			inst.src[1].size = 2;
			break;
		case 0xB5:
			inst.type        = ShaderInstructionType::VCmpxNeI64;
			inst.format      = ShaderInstructionFormat::Sdst2Ssrc02Ssrc12;
			inst.src[0].size = 2;
			inst.src[1].size = 2;
			break;
		case 0xB6:
			inst.type        = ShaderInstructionType::VCmpxGeI64;
			inst.format      = ShaderInstructionFormat::Sdst2Ssrc02Ssrc12;
			inst.src[0].size = 2;
			inst.src[1].size = 2;
			break;
		case 0xB7: inst.type = ShaderInstructionType::VCmpxTruF32; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0xB8: inst.type = ShaderInstructionType::VCmpxClassF64; inst.src[0].size = 2; break;
		case 0xB9: inst.type = ShaderInstructionType::VCmpxLtU16; break;
		case 0xBA: inst.type = ShaderInstructionType::VCmpxEqU16; break;
		case 0xBB: inst.type = ShaderInstructionType::VCmpxLeU16; break;
		case 0xBC: inst.type = ShaderInstructionType::VCmpxGtU16; break;
		case 0xBD: inst.type = ShaderInstructionType::VCmpxNeU16; break;
		case 0xBE: inst.type = ShaderInstructionType::VCmpxGeU16; break;
		case 0xc0: inst.type = ShaderInstructionType::VCmpFU32; break;
		case 0xc1: inst.type = ShaderInstructionType::VCmpLtU32; break;
		case 0xc2: inst.type = ShaderInstructionType::VCmpEqU32; break;
		case 0xc3: inst.type = ShaderInstructionType::VCmpLeU32; break;
		case 0xc4: inst.type = ShaderInstructionType::VCmpGtU32; break;
		case 0xc5: inst.type = ShaderInstructionType::VCmpNeU32; break;
		case 0xc6: inst.type = ShaderInstructionType::VCmpGeU32; break;
		case 0xc7: inst.type = ShaderInstructionType::VCmpTU32; break;
		case 0xC8: inst.type = ShaderInstructionType::VCmpFF16; break;
		case 0xC9: inst.type = ShaderInstructionType::VCmpLtF16; break;
		case 0xCA: inst.type = ShaderInstructionType::VCmpEqF16; break;
		case 0xCB: inst.type = ShaderInstructionType::VCmpLeF16; break;
		case 0xCC: inst.type = ShaderInstructionType::VCmpGtF16; break;
		case 0xCD: inst.type = ShaderInstructionType::VCmpLgF16; break;
		case 0xCE: inst.type = ShaderInstructionType::VCmpGeF16; break;
		case 0xCF: inst.type = ShaderInstructionType::VCmpOF16; break;
		case 0xD0: inst.type = ShaderInstructionType::VCmpxFF32; break;
		case 0xD1: inst.type = ShaderInstructionType::VCmpxLtU32; break;
		case 0xd2: inst.type = ShaderInstructionType::VCmpxEqU32; break;
		case 0xD3: inst.type = ShaderInstructionType::VCmpxLeU32; break;
		case 0xd4: inst.type = ShaderInstructionType::VCmpxGtU32; break;
		case 0xd5: inst.type = ShaderInstructionType::VCmpxNeU32; break;
		case 0xd6: inst.type = ShaderInstructionType::VCmpxGeU32; break;
		case 0xD7: inst.type = ShaderInstructionType::VCmpxTruF32; break;
		case 0xD8: inst.type = ShaderInstructionType::VCmpxFF32; break;
		case 0xD9: inst.type = ShaderInstructionType::VCmpxLtF16; break;
		case 0xDA: inst.type = ShaderInstructionType::VCmpxEqF16; break;
		case 0xDB: inst.type = ShaderInstructionType::VCmpxLeF16; break;
		case 0xDC: inst.type = ShaderInstructionType::VCmpxGtF16; break;
		case 0xDD: inst.type = ShaderInstructionType::VCmpxLgF16; break;
		case 0xDE: inst.type = ShaderInstructionType::VCmpxGeF16; break;
		case 0xDF: inst.type = ShaderInstructionType::VCmpxOF16; break;
		case 0xE0:
			inst.type        = ShaderInstructionType::VCmpFU64;
			inst.format      = ShaderInstructionFormat::Sdst2Ssrc02Ssrc12;
			inst.src[0].size = 2;
			inst.src[1].size = 2;
			break;
		case 0xE1:
			inst.type        = ShaderInstructionType::VCmpLtU64;
			inst.format      = ShaderInstructionFormat::Sdst2Ssrc02Ssrc12;
			inst.src[0].size = 2;
			inst.src[1].size = 2;
			break;
		case 0xE2:
			inst.type        = ShaderInstructionType::VCmpEqU64;
			inst.format      = ShaderInstructionFormat::Sdst2Ssrc02Ssrc12;
			inst.src[0].size = 2;
			inst.src[1].size = 2;
			break;
		case 0xE3:
			inst.type        = ShaderInstructionType::VCmpLeU64;
			inst.format      = ShaderInstructionFormat::Sdst2Ssrc02Ssrc12;
			inst.src[0].size = 2;
			inst.src[1].size = 2;
			break;
		case 0xE4:
			inst.type        = ShaderInstructionType::VCmpGtU64;
			inst.format      = ShaderInstructionFormat::Sdst2Ssrc02Ssrc12;
			inst.src[0].size = 2;
			inst.src[1].size = 2;
			break;
		case 0xE5:
			inst.type        = ShaderInstructionType::VCmpNeU64;
			inst.format      = ShaderInstructionFormat::Sdst2Ssrc02Ssrc12;
			inst.src[0].size = 2;
			inst.src[1].size = 2;
			break;
		case 0xE6:
			inst.type        = ShaderInstructionType::VCmpGeU64;
			inst.format      = ShaderInstructionFormat::Sdst2Ssrc02Ssrc12;
			inst.src[0].size = 2;
			inst.src[1].size = 2;
			break;
		case 0xE7:
			inst.type        = ShaderInstructionType::VCmpTU64;
			inst.format      = ShaderInstructionFormat::Sdst2Ssrc02Ssrc12;
			inst.src[0].size = 2;
			inst.src[1].size = 2;
			break;
		case 0xE8: inst.type = ShaderInstructionType::VCmpUF16; break;
		case 0xE9: inst.type = ShaderInstructionType::VCmpNgeF16; break;
		case 0xEA: inst.type = ShaderInstructionType::VCmpNlgF16; break;
		case 0xEB: inst.type = ShaderInstructionType::VCmpNgtF16; break;
		case 0xEC: inst.type = ShaderInstructionType::VCmpNleF16; break;
		case 0xED: inst.type = ShaderInstructionType::VCmpNeqF16; break;
		case 0xEE: inst.type = ShaderInstructionType::VCmpNltF16; break;
		case 0xEF: inst.type = ShaderInstructionType::VCmpTruF16; break;
		case 0xF0: inst.type = ShaderInstructionType::VCmpxFF32; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0xF1:
			inst.type        = ShaderInstructionType::VCmpxLtU64;
			inst.format      = ShaderInstructionFormat::Sdst2Ssrc02Ssrc12;
			inst.src[0].size = 2;
			inst.src[1].size = 2;
			break;
		case 0xF2:
			inst.type        = ShaderInstructionType::VCmpxEqU64;
			inst.format      = ShaderInstructionFormat::Sdst2Ssrc02Ssrc12;
			inst.src[0].size = 2;
			inst.src[1].size = 2;
			break;
		case 0xF3:
			inst.type        = ShaderInstructionType::VCmpxLeU64;
			inst.format      = ShaderInstructionFormat::Sdst2Ssrc02Ssrc12;
			inst.src[0].size = 2;
			inst.src[1].size = 2;
			break;
		case 0xF4:
			inst.type        = ShaderInstructionType::VCmpxGtU64;
			inst.format      = ShaderInstructionFormat::Sdst2Ssrc02Ssrc12;
			inst.src[0].size = 2;
			inst.src[1].size = 2;
			break;
		case 0xF5:
			inst.type        = ShaderInstructionType::VCmpxNeU64;
			inst.format      = ShaderInstructionFormat::Sdst2Ssrc02Ssrc12;
			inst.src[0].size = 2;
			inst.src[1].size = 2;
			break;
		case 0xF6:
			inst.type        = ShaderInstructionType::VCmpxGeU64;
			inst.format      = ShaderInstructionFormat::Sdst2Ssrc02Ssrc12;
			inst.src[0].size = 2;
			inst.src[1].size = 2;
			break;
		case 0xF7: inst.type = ShaderInstructionType::VCmpxTruF32; inst.src[0].size = 2; inst.src[1].size = 2; break;
		case 0xF8: inst.type = ShaderInstructionType::VCmpxUF16; break;
		case 0xF9: inst.type = ShaderInstructionType::VCmpxNgeF16; break;
		case 0xFA: inst.type = ShaderInstructionType::VCmpxNlgF16; break;
		case 0xFB: inst.type = ShaderInstructionType::VCmpxNgtF16; break;
		case 0xFC: inst.type = ShaderInstructionType::VCmpxNleF16; break;
		case 0xFD: inst.type = ShaderInstructionType::VCmpxNeqF16; break;
		case 0xFE: inst.type = ShaderInstructionType::VCmpxNltF16; break;
		case 0xFF: inst.type = ShaderInstructionType::VCmpxTruF32; break;

		/* VOP2 using VOP3 encoding */
		case 0x100:
			// VOP3 encoding of VOP2 OP=0 cndmask — same dual-encoding as e32.
			inst.type        = ShaderInstructionType::VCndmaskB32;
			inst.format      = ShaderInstructionFormat::VdstVsrc0Vsrc1Smask2;
			inst.src_num     = 3;
			inst.src[2].size = next_gen && inst.src[2].type == ShaderOperandType::VccHi ? 1 : 2;
			break;
		case 0x101:
			if (next_gen)
			{
				inst.type        = ShaderInstructionType::VCndmaskB32;
				inst.format      = ShaderInstructionFormat::VdstVsrc0Vsrc1Smask2;
				inst.src_num     = 3;
				inst.src[2].size = inst.src[2].type == ShaderOperandType::VccHi ? 1 : 2;
			} 			else
			{
				// v_readlane_b32 writes the SGPR encoded in VDST, not a VGPR.
				inst.type    = ShaderInstructionType::VReadlaneB32;
				inst.format  = ShaderInstructionFormat::SVdstSVsrc0SVsrc1;
				inst.src_num = 2;
				inst.dst     = operand_parse(vdst);
			};
			break;
		case 0x102:
			if (next_gen)
			{
				KYTY_UNKNOWN_OP();
			} else
			{
				// v_writelane_b32 writes one lane of the VGPR encoded in VDST.
				inst.type    = ShaderInstructionType::VWritelaneB32;
				inst.format  = ShaderInstructionFormat::SVdstSVsrc0SVsrc1;
				inst.src_num = 2;
			};
			break;
		case 0x103: inst.type = ShaderInstructionType::VAddF32; break;
		case 0x104: inst.type = ShaderInstructionType::VSubF32; break;
		case 0x105: inst.type = ShaderInstructionType::VSubrevF32; break;
		case 0x106:
			if (next_gen)
			{
				KYTY_UNKNOWN_OP();
			} else
			{
				KYTY_NI("v_mac_legacy_f32");
			};
			break;
		case 0x107: KYTY_NI("v_mul_legacy_f32"); break;
		case 0x108: inst.type = ShaderInstructionType::VMulF32; break;
		case 0x109: inst.type = ShaderInstructionType::VMulI32I24; break;
		case 0x10A: KYTY_NI("v_mul_hi_i32_i24"); break;
		case 0x10b: inst.type = ShaderInstructionType::VMulU32U24; break;
		case 0x10C: KYTY_NI("v_mul_hi_u32_u24"); break;
		case 0x10D:
			if (next_gen)
			{
				KYTY_UNKNOWN_OP();
			} else
			{
				KYTY_NI("v_min_legacy_f32");
			};
			break;
		case 0x10E: KYTY_NI("v_max_legacy_f32"); break;
		case 0x10f: inst.type = ShaderInstructionType::VMinF32; break;
		case 0x110: inst.type = ShaderInstructionType::VMaxF32; break;
		case 0x111: inst.type = ShaderInstructionType::VMinI32; break;
		case 0x112: inst.type = ShaderInstructionType::VMaxI32; break;
		case 0x113: inst.type = ShaderInstructionType::VMinU32; break;
		case 0x114: inst.type = ShaderInstructionType::VMaxU32; break;
		case 0x115: inst.type = ShaderInstructionType::VLshrB32; break;
		case 0x116: inst.type = ShaderInstructionType::VLshrrevB32; break;
		case 0x117: inst.type = ShaderInstructionType::VAshrI32; break;
		case 0x118: inst.type = ShaderInstructionType::VAshrrevI32; break;
		case 0x119: inst.type = ShaderInstructionType::VLshlB32; break;
		case 0x11a: inst.type = ShaderInstructionType::VLshlrevB32; break;
		case 0x11b: inst.type = ShaderInstructionType::VAndB32; break;
		case 0x11c: inst.type = ShaderInstructionType::VOrB32; break;
		case 0x11d: inst.type = ShaderInstructionType::VXorB32; break;
		case 0x11E:
			if (next_gen)
			{
				KYTY_UNKNOWN_OP();
			} else
			{
				inst.type = ShaderInstructionType::VBfmB32;
			};
			break;
		case 0x11f: inst.type = ShaderInstructionType::VMacF32; break;
		case 0x120: inst.type = ShaderInstructionType::VMadmkF32; break;
		case 0x121: inst.type = ShaderInstructionType::VMadakF32; break;
		case 0x122: inst.type = ShaderInstructionType::VBcntU32B32; break;
		case 0x123: inst.type = ShaderInstructionType::VMbcntLoU32B32; break;
		case 0x124: inst.type = ShaderInstructionType::VMbcntHiU32B32; break;
		case 0x125:
			if (next_gen)
			{
				KYTY_UNKNOWN_OP();
			} else
			{
				inst.type      = ShaderInstructionType::VAddI32;
				inst.format    = ShaderInstructionFormat::VdstSdst2Vsrc0Vsrc1;
				inst.dst2      = operand_parse(sdst);
				inst.dst2.size = 2;
			};
			break;
		case 0x126:
			// Gen5 VOP3 0x126 is the direct encoding of the same no-carry
			// subtraction contract as VOP2 0x26. Legacy keeps its VCC result.
			inst.type = ShaderInstructionType::VSubI32;
			if (!next_gen)
			{
				inst.format    = ShaderInstructionFormat::VdstSdst2Vsrc0Vsrc1;
				inst.dst2      = operand_parse(sdst);
				inst.dst2.size = 2;
			};
			break;
		case 0x127:
			// Gen5 VOP3 encoding of v_subrev_u32/v_subrev_nc_u32 (no VCC).
			inst.type = ShaderInstructionType::VSubrevI32;
			if (!next_gen)
			{
				inst.format    = ShaderInstructionFormat::VdstSdst2Vsrc0Vsrc1;
				inst.dst2      = operand_parse(sdst);
				inst.dst2.size = 2;
			};
			break;
		case 0x128:
			if (next_gen)
			{
				inst.type        = ShaderInstructionType::VAddCoCiU32;
				inst.format      = ShaderInstructionFormat::VdstSdst2Vsrc0Vsrc1Ssrc2A2;
				inst.src_num     = 3;
				inst.src[2].size = inst.src[2].type == ShaderOperandType::VccHi ? 1 : 2;
				inst.dst2        = operand_parse(sdst);
				inst.dst2.size   = inst.dst2.type == ShaderOperandType::VccHi ? 1 : 2;
			} else
			{
				KYTY_NI("v_addc_u32");
			};
			break;
		case 0x129:
			if (next_gen)
			{
				inst.type        = ShaderInstructionType::VSubCoCiU32;
				inst.format      = ShaderInstructionFormat::VdstSdst2Vsrc0Vsrc1Ssrc2A2;
				inst.src_num     = 3;
				inst.src[2].size = inst.src[2].type == ShaderOperandType::VccHi ? 1 : 2;
				inst.dst2        = operand_parse(sdst);
				inst.dst2.size   = inst.dst2.type == ShaderOperandType::VccHi ? 1 : 2;
			} else
			{
				KYTY_NI("v_subb_u32");
			};
			break;
		case 0x12A:
			if (next_gen)
			{
				inst.type        = ShaderInstructionType::VSubrevCoCiU32;
				inst.format      = ShaderInstructionFormat::VdstSdst2Vsrc0Vsrc1Ssrc2A2;
				inst.src_num     = 3;
				inst.src[2].size = inst.src[2].type == ShaderOperandType::VccHi ? 1 : 2;
				inst.dst2        = operand_parse(sdst);
				inst.dst2.size   = inst.dst2.type == ShaderOperandType::VccHi ? 1 : 2;
			} else
			{
				KYTY_NI("v_subbrev_u32");
			};
			break;
		case 0x12B:
			if (next_gen)
			{
				KYTY_UNKNOWN_OP();
			} else
			{
				KYTY_NI("v_ldexp_f32");
			};
			break;
		case 0x12C:
			if (next_gen)
			{
				KYTY_UNKNOWN_OP();
			} else
			{
				KYTY_NI("v_cvt_pkaccum_u8_f32");
			};
			break;
		case 0x12D:
			if (next_gen)
			{
				KYTY_UNKNOWN_OP();
			} else
			{
				inst.type = ShaderInstructionType::VCvtPknormI16F32;
			};
			break;
		case 0x12E: inst.type = ShaderInstructionType::VCvtPknormU16F32; break;
		case 0x12f: inst.type = ShaderInstructionType::VCvtPkrtzF16F32; break;
		case 0x130: inst.type = ShaderInstructionType::VCvtPkU16U32; break;
		case 0x131: inst.type = ShaderInstructionType::VCvtPkI16I32; break;
		case 0x132: inst.type = ShaderInstructionType::VAddF16; break;
		case 0x133: inst.type = ShaderInstructionType::VSubF16; break;
		case 0x134: inst.type = ShaderInstructionType::VSubrevF16; break;
		case 0x135: inst.type = ShaderInstructionType::VMulF16; break;
		case 0x136:
			if (next_gen)
			{
				KYTY_UNKNOWN_OP();
			} else
			{
				KYTY_NI("v_mac_f16");
			};
			break;
		case 0x137:
			if (next_gen)
			{
				KYTY_UNKNOWN_OP();
			} else
			{
				KYTY_NI("v_madmk_f16");
			};
			break;
		case 0x138:
			if (next_gen)
			{
				KYTY_UNKNOWN_OP();
			} else
			{
				KYTY_NI("v_madak_f16");
			};
			break;
		case 0x139: inst.type = ShaderInstructionType::VMaxF16; break;
		case 0x13A: inst.type = ShaderInstructionType::VMinF16; break;
		case 0x13B: KYTY_NI("v_ldexp_f16"); break;

		/* VOP3 instructions */
		case 0x140:
			if (next_gen)
			{
				KYTY_UNKNOWN_OP();
			} 			else
			{
				// v_mad_legacy_f32 has the same value operation as v_mad_f32.
				inst.type = ShaderInstructionType::VMadF32;
			};
			break;
		case 0x141: inst.type = ShaderInstructionType::VMadF32; break;
		case 0x142: inst.type = ShaderInstructionType::VMadI32I24; break;
		case 0x143: inst.type = ShaderInstructionType::VMadU32U24; break;
		case 0x144: inst.type = ShaderInstructionType::VCubeIdF32; break;
		case 0x145: inst.type = ShaderInstructionType::VCubescF32; break;
		case 0x146: inst.type = ShaderInstructionType::VCubetcF32; break;
		case 0x147: inst.type = ShaderInstructionType::VCubeMaF32; break;
		case 0x148: inst.type = ShaderInstructionType::VBfeU32; break;
		case 0x149: inst.type = ShaderInstructionType::VBfeI32; break;
		case 0x14A: inst.type = ShaderInstructionType::VBfiB32; break;
		case 0x14b: inst.type = ShaderInstructionType::VFmaF32; break;
		case 0x14C: KYTY_NI("v_fma_f64"); break;
		case 0x14D: inst.type = ShaderInstructionType::VLerpU8; break;
		case 0x14E: inst.type = ShaderInstructionType::VAlignbitB32; break;
		case 0x14F: inst.type = ShaderInstructionType::VAlignbyteB32; break;
		case 0x150: KYTY_NI("v_mullit_f32"); break;
		case 0x151: inst.type = ShaderInstructionType::VMin3F32; break;
		case 0x152: inst.type = ShaderInstructionType::VMin3I32; break;
		case 0x153: inst.type = ShaderInstructionType::VMin3U32; break;
		case 0x154: inst.type = ShaderInstructionType::VMax3F32; break;
		case 0x155: inst.type = ShaderInstructionType::VMax3I32; break;
		case 0x156: inst.type = ShaderInstructionType::VMax3U32; break;
		case 0x157: inst.type = ShaderInstructionType::VMed3F32; break;
		case 0x158: inst.type = ShaderInstructionType::VMed3I32; break;
		case 0x159: inst.type = ShaderInstructionType::VMed3U32; break;
		case 0x15A: inst.type = ShaderInstructionType::VSadU8; break;
		case 0x15B: inst.type = ShaderInstructionType::VSadHiU8; break;
		case 0x15C: inst.type = ShaderInstructionType::VSadU16; break;
		case 0x15d: inst.type = ShaderInstructionType::VSadU32; break;
		case 0x15E: inst.type = ShaderInstructionType::VCvtPkU8F32; break;
		case 0x15F: inst.type = ShaderInstructionType::VDivFixupF32; break;
		case 0x160: KYTY_NI("v_div_fixup_f64"); break;
		case 0x161: KYTY_NI("v_lshl_b64"); break;
		case 0x162: KYTY_NI("v_lshr_b64"); break;
		case 0x163: KYTY_NI("v_ashr_i64"); break;
		case 0x164: KYTY_NI("v_add_f64"); break;
		case 0x165: KYTY_NI("v_mul_f64"); break;
		case 0x166: KYTY_NI("v_min_f64"); break;
		case 0x167: KYTY_NI("v_max_f64"); break;
		case 0x168: KYTY_NI("v_ldexp_f64"); break;
		case 0x169:
			inst.type    = ShaderInstructionType::VMulLoU32;
			inst.format  = ShaderInstructionFormat::SVdstSVsrc0SVsrc1;
			inst.src_num = 2;
			break;
		case 0x16a:
			inst.type    = ShaderInstructionType::VMulHiU32;
			inst.format  = ShaderInstructionFormat::SVdstSVsrc0SVsrc1;
			inst.src_num = 2;
			break;
		case 0x16b:
			inst.type    = ShaderInstructionType::VMulLoI32;
			inst.format  = ShaderInstructionFormat::SVdstSVsrc0SVsrc1;
			inst.src_num = 2;
			break;
		case 0x16c:
			inst.type    = ShaderInstructionType::VMulHiI32;
			inst.format  = ShaderInstructionFormat::SVdstSVsrc0SVsrc1;
			inst.src_num = 2;
			break;
		case 0x16D:
			// VOP3B: the scale-quotient flag goes to SDST (VCC in compiled divides).
			inst.type      = ShaderInstructionType::VDivScaleF32;
			inst.format    = ShaderInstructionFormat::VdstSdst2Vsrc0Vsrc1Vsrc2;
			inst.dst2      = operand_parse(sdst);
			inst.dst2.size = inst.dst2.type == ShaderOperandType::VccHi ? 1 : 2;
			break;
		case 0x16E: KYTY_NI("v_div_scale_f64"); break;
		case 0x16F: inst.type = ShaderInstructionType::VDivFmasF32; break;
		case 0x170: KYTY_NI("v_div_fmas_f64"); break;
		case 0x171: inst.type = ShaderInstructionType::VMsadU8; break;
		case 0x174: KYTY_NI("v_trig_preop_f64"); break;
		case 0x175: KYTY_NI("v_mqsad_u32_u8"); break;
		case 0x176:
			inst.type        = ShaderInstructionType::VMadU64U32;
			inst.format      = ShaderInstructionFormat::Vdst2Sdst2Vsrc0Vsrc1Vsrc2Pair;
			inst.dst.size    = 2;
			inst.dst2        = operand_parse(sdst);
			inst.dst2.size   = 2;
			inst.src[2].size = 2;
			break;
		case 0x177: KYTY_NI("v_mad_i64_i32"); break;
		case 0x178:
			if (!next_gen)
			{
				KYTY_NI("v_xor3_b32");
			}
			inst.type = ShaderInstructionType::VXor3B32;
			break;
		case 0x2FF:
		case 0x300:
		case 0x301:
			inst.type = opcode == 0x2FF ? ShaderInstructionType::VLshlrevB64
			                            : (opcode == 0x300 ? ShaderInstructionType::VLshrrevB64 : ShaderInstructionType::VAshrrevI64);
			inst.format      = ShaderInstructionFormat::Vdst2Vsrc0Vsrc1Pair;
			inst.src_num     = 2;
			inst.dst.size    = 2;
			inst.src[1].size = 2;
			break;
		case 0x303: binary16(ShaderInstructionType::VAddU16); break;
		case 0x304: binary16(ShaderInstructionType::VSubU16); break;
		case 0x305: binary16(ShaderInstructionType::VMulU16); break;
		case 0x307: binary16(ShaderInstructionType::VLshrrevB16); break;
		case 0x308: binary16(ShaderInstructionType::VAshrrevI16); break;
		case 0x309: binary16(ShaderInstructionType::VMaxU16); break;
		case 0x30A: binary16(ShaderInstructionType::VMaxI16); break;
		case 0x30B: binary16(ShaderInstructionType::VMinU16); break;
		case 0x30C: binary16(ShaderInstructionType::VMinI16); break;
		case 0x30D: binary16(ShaderInstructionType::VAddI16); break;
		case 0x30E: binary16(ShaderInstructionType::VSubI16); break;
		case 0x30F:
			// Gen5 v_add_co_u32: VOP3B with the carry-out mask in SDST.
			if (!next_gen)
			{
				KYTY_NI("v_add_u32");
			}
			inst.type      = ShaderInstructionType::VAddI32;
			inst.format    = ShaderInstructionFormat::VdstSdst2Vsrc0Vsrc1;
			inst.src_num   = 2;
			inst.dst2      = operand_parse(sdst);
			inst.dst2.size = inst.dst2.type == ShaderOperandType::VccHi ? 1 : 2;
			break;
		case 0x310:
			// Gen5 v_sub_co_u32: D = S0 - S1, SDST = S1 > S0.
			if (!next_gen)
			{
				KYTY_NI("v_sub_u32");
			}
			inst.type      = ShaderInstructionType::VSubI32;
			inst.format    = ShaderInstructionFormat::VdstSdst2Vsrc0Vsrc1;
			inst.src_num   = 2;
			inst.dst2      = operand_parse(sdst);
			inst.dst2.size = inst.dst2.type == ShaderOperandType::VccHi ? 1 : 2;
			break;
		case 0x311: binary16(ShaderInstructionType::VPackB32F16); break;
		case 0x312: KYTY_NI("v_cvt_pknorm_i16_f16"); break;
		case 0x313: KYTY_NI("v_cvt_pknorm_u16_f16"); break;
		case 0x314: binary16(ShaderInstructionType::VLshlrevB16); break;
		case 0x316: KYTY_UNKNOWN_OP();
		case 0x319:
			// Gen5 v_subrev_co_u32: D = S1 - S0, SDST = S0 > S1.
			if (!next_gen)
			{
				KYTY_UNKNOWN_OP();
			}
			inst.type      = ShaderInstructionType::VSubrevI32;
			inst.format    = ShaderInstructionFormat::VdstSdst2Vsrc0Vsrc1;
			inst.src_num   = 2;
			inst.dst2      = operand_parse(sdst);
			inst.dst2.size = inst.dst2.type == ShaderOperandType::VccHi ? 1 : 2;
			break;
		// Mixed-precision FMA has a separate VOP3P encoding and modifiers.
		case 0x320:
		case 0x321:
		case 0x322: KYTY_UNKNOWN_OP();
		case 0x340: inst.type = ShaderInstructionType::VMadU16; break;
		// The ISA opcode table has no VOP3 opcode 833.
		case 0x341: KYTY_UNKNOWN_OP();
		case 0x342: KYTY_NI("v_interp_p1ll_f16"); break;
		case 0x343: KYTY_NI("v_interp_p1lv_f16"); break;
		case 0x344:
			if (!next_gen)
			{
				KYTY_NI("v_perm_b32");
			}
			inst.type = ShaderInstructionType::VPermB32;
			break;
		case 0x345: inst.type = ShaderInstructionType::VXadU32; break;
		case 0x346: inst.type = ShaderInstructionType::VLshlAddU32; break;
		case 0x347: inst.type = ShaderInstructionType::VAddLshlU32; break;
		case 0x34B: inst.type = ShaderInstructionType::VFmaF16; break;
		case 0x351: inst.type = ShaderInstructionType::VMin3F16; break;
		case 0x352: KYTY_NI("v_min3_i16"); break;
		case 0x353: KYTY_NI("v_min3_u16"); break;
		case 0x354: inst.type = ShaderInstructionType::VMax3F16; break;
		case 0x355: KYTY_NI("v_max3_i16"); break;
		case 0x356: KYTY_NI("v_max3_u16"); break;
		case 0x357: inst.type = ShaderInstructionType::VMed3F16; break;
		case 0x358: KYTY_NI("v_med3_i16"); break;
		case 0x359: KYTY_NI("v_med3_u16"); break;
		case 0x35A: KYTY_NI("v_interp_p2_f16"); break;
		case 0x35E: inst.type = ShaderInstructionType::VMadI16; break;
		case 0x35F: KYTY_NI("v_div_fixup_f16"); break;
		case 0x360:
			// v_readlane_b32 writes the SGPR encoded in VDST, not a VGPR.
			inst.type    = ShaderInstructionType::VReadlaneB32;
			inst.format  = ShaderInstructionFormat::SVdstSVsrc0SVsrc1;
			inst.src_num = 2;
			inst.dst     = operand_parse(vdst);
			break;
		case 0x361:
			// v_writelane_b32 writes one lane of the VGPR encoded in VDST.
			inst.type    = ShaderInstructionType::VWritelaneB32;
			inst.format  = ShaderInstructionFormat::SVdstSVsrc0SVsrc1;
			inst.src_num = 2;
			break;
		case 0x362:
			// v_ldexp_f32: dst.f = src0.f * 2**src1.i. The exponent operand is
			// signed int32, so ABS/NEG are only meaningful on the float src0;
			// OMOD stays rejected until its denormal contract is proven. CLAMP
			// is the generic result saturate and is emitted by FloatClampModifier.
			if (op_sel != 0u || omod != 0u || (abs & 0x6u) != 0u || (neg & 0x6u) != 0u)
			{
				EXIT("unsupported v_ldexp_f32 modifiers at addr 0x%08" PRIx32
				     " raw=0x%08" PRIx32 ":0x%08" PRIx32 " op_sel=%u abs=%u clamp=%u omod=%u neg=%u (hash0 = 0x%08" PRIx32
				     ", crc32 = 0x%08" PRIx32 ")\n",
				     pc, buffer[0], buffer[1], op_sel, abs, clamp, omod, neg, dst->GetHash0(), dst->GetCrc32());
			}
			inst.type    = ShaderInstructionType::VLdexpF32;
			inst.format  = ShaderInstructionFormat::SVdstSVsrc0SVsrc1;
			inst.src_num = 2;
			break;
		case 0x363:
			inst.type    = ShaderInstructionType::VBfmB32;
			inst.format  = ShaderInstructionFormat::SVdstSVsrc0SVsrc1;
			inst.src_num = 2;
			break;
		case 0x364:
			inst.type    = ShaderInstructionType::VBcntU32B32;
			inst.format  = ShaderInstructionFormat::SVdstSVsrc0SVsrc1;
			inst.src_num = 2;
			break;
		// RDNA2 VOP3 869/870: masked bit counts into a VGPR (mask, accumulator).
		case 0x365:
			inst.type    = ShaderInstructionType::VMbcntLoU32B32;
			inst.format  = ShaderInstructionFormat::SVdstSVsrc0SVsrc1;
			inst.src_num = 2;
			break;
		case 0x366:
			inst.type    = ShaderInstructionType::VMbcntHiU32B32;
			inst.format  = ShaderInstructionFormat::SVdstSVsrc0SVsrc1;
			inst.src_num = 2;
			break;
		case 0x368:
			if (op_sel != 0u || clamp != 0u || omod != 0u)
			{
				KYTY_UNKNOWN_OP();
			}
			inst.type    = ShaderInstructionType::VCvtPknormI16F32;
			inst.format  = ShaderInstructionFormat::SVdstSVsrc0SVsrc1;
			inst.src_num = 2;
			break;
		case 0x369:
			if (op_sel != 0u || clamp != 0u || omod != 0u)
			{
				KYTY_UNKNOWN_OP();
			}
			inst.type    = ShaderInstructionType::VCvtPknormU16F32;
			inst.format  = ShaderInstructionFormat::SVdstSVsrc0SVsrc1;
			inst.src_num = 2;
			break;
		case 0x36a:
			if (!next_gen || op_sel != 0u || abs != 0u || neg != 0u || omod != 0u || clamp != 0u)
			{
				KYTY_UNKNOWN_OP();
			}
			inst.type    = ShaderInstructionType::VCvtPkU16U32;
			inst.format  = ShaderInstructionFormat::SVdstSVsrc0SVsrc1;
			inst.src_num = 2;
			break;
		case 0x36b:
			if (!next_gen || op_sel != 0u || abs != 0u || neg != 0u || omod != 0u || clamp != 0u)
			{
				KYTY_UNKNOWN_OP();
			}
			inst.type    = ShaderInstructionType::VCvtPkI16I32;
			inst.format  = ShaderInstructionFormat::SVdstSVsrc0SVsrc1;
			inst.src_num = 2;
			break;
		case 0x36D: inst.type = ShaderInstructionType::VAdd3U32; break;
		case 0x36F: inst.type = ShaderInstructionType::VLshlOrB32; break;
		case 0x377:
		case 0x378:
			// OPSEL names FI and BC here, rather than source half selection.
			if (!next_gen || op_sel > 3u || abs != 0u || neg != 0u || omod != 0u || clamp != 0u ||
			    inst.src[0].type != ShaderOperandType::Vgpr || inst.src[1].type == ShaderOperandType::Vgpr ||
			    inst.src[2].type == ShaderOperandType::Vgpr)
			{
				KYTY_UNKNOWN_OP();
			}
			inst.type = opcode == 0x377u ? ShaderInstructionType::VPermlane16B32 : ShaderInstructionType::VPermlanex16B32;
			break;
		case 0x371: inst.type = ShaderInstructionType::VAndOrB32; break;
		case 0x372:
			if (next_gen)
			{
				// v_or3_b32: dst = src0 | src1 | src2 (three-source vector ALU).
				inst.type = ShaderInstructionType::VOr3B32;
			} else
			{
				KYTY_NI("v_or3_u32");
			};
			break;
		case 0x373:
			if (!next_gen)
			{
				KYTY_NI("v_mad_u32_u16");
			}
			inst.type = ShaderInstructionType::VMadU32U16;
			break;
		case 0x375:
			if (!next_gen)
			{
				KYTY_NI("v_mad_i32_i16");
			}
			inst.type = ShaderInstructionType::VMadI32I16;
			break;

		/* VOP1 using VOP3 encoding */
		case 0x180:
			inst.type    = ShaderInstructionType::VNop;
			inst.format  = ShaderInstructionFormat::Empty;
			inst.src_num = 0;
			break;
		case 0x181: unmodified_vop1(ShaderInstructionType::VMovB32); break;
		case 0x182:
			// VOP3 encoding of v_readfirstlane_b32: SGPR destination in VDST.
			inst.type    = ShaderInstructionType::VReadfirstlaneB32;
			inst.format  = ShaderInstructionFormat::SVdstSVsrc0;
			inst.src_num = 1;
			inst.dst     = operand_parse(vdst);
			break;
		case 0x183: inst.type = ShaderInstructionType::VCvtI32F64; inst.src[0].size = 2; break;
		case 0x184: KYTY_NI("v_cvt_f64_i32"); break;
		case 0x185: inst.type = ShaderInstructionType::VCvtF32I32; break;
		case 0x186: inst.type = ShaderInstructionType::VCvtF32U32; break;
		case 0x187: inst.type = ShaderInstructionType::VCvtU32F32; break;
		case 0x188: inst.type = ShaderInstructionType::VCvtI32F32; break;
		case 0x189: KYTY_NI("v_mov_fed_b32"); break;
		case 0x18A: inst.type = ShaderInstructionType::VCvtF16F32; break;
		case 0x18B: inst.type = ShaderInstructionType::VCvtF32F16; break;
		case 0x18C: inst.type = ShaderInstructionType::VCvtRpiI32F32; break;
		case 0x18D: inst.type = ShaderInstructionType::VCvtFlrI32F32; break;
		case 0x18E: inst.type = ShaderInstructionType::VCvtOffF32I4; break;
		case 0x18F: KYTY_NI("v_cvt_f32_f64"); break;
		case 0x190: KYTY_NI("v_cvt_f64_f32"); break;
		case 0x191: KYTY_NI("v_cvt_f32_ubyte0"); break;
		case 0x192: KYTY_NI("v_cvt_f32_ubyte1"); break;
		case 0x193: KYTY_NI("v_cvt_f32_ubyte2"); break;
		case 0x194: KYTY_NI("v_cvt_f32_ubyte3"); break;
		case 0x195: inst.type = ShaderInstructionType::VCvtU32F64; inst.src[0].size = 2; break;
		case 0x196: KYTY_NI("v_cvt_f64_u32"); break;
		case 0x197: KYTY_NI("v_trunc_f64"); break;
		case 0x198: KYTY_NI("v_ceil_f64"); break;
		case 0x199: KYTY_NI("v_rndne_f64"); break;
		case 0x19A: KYTY_NI("v_floor_f64"); break;
		case 0x1a0: inst.type = ShaderInstructionType::VFractF32; break;
		case 0x1a1: inst.type = ShaderInstructionType::VTruncF32; break;
		case 0x1a2: inst.type = ShaderInstructionType::VCeilF32; break;
		case 0x1a3: inst.type = ShaderInstructionType::VRndneF32; break;
		case 0x1a4: inst.type = ShaderInstructionType::VFloorF32; break;
		case 0x1a5: inst.type = ShaderInstructionType::VExpF32; break;
		case 0x1A6: KYTY_NI("v_log_clamp_f32"); break;
		case 0x1a7: inst.type = ShaderInstructionType::VLogF32; break;
		case 0x1A8: KYTY_NI("v_rcp_clamp_f32"); break;
		case 0x1A9: KYTY_NI("v_rcp_legacy_f32"); break;
		case 0x1aa: inst.type = ShaderInstructionType::VRcpF32; break;
		case 0x1AB:
			// VOP3 uses the same reciprocal value contract; modifiers remain in
			// the normalized instruction for the shared recompiler helper.
			inst.type = ShaderInstructionType::VRcpF32;
			break;
		case 0x1AC: KYTY_NI("v_rsq_clamp_f32"); break;
		case 0x1AD: KYTY_NI("v_rsq_legacy_f32"); break;
		case 0x1ae: inst.type = ShaderInstructionType::VRsqF32; break;
		case 0x1AF: KYTY_NI("v_rcp_f64"); break;
		case 0x1B0: KYTY_NI("v_rcp_clamp_f64"); break;
		case 0x1B1: KYTY_NI("v_rsq_f64"); break;
		case 0x1B2: KYTY_NI("v_rsq_clamp_f64"); break;
		case 0x1b3: inst.type = ShaderInstructionType::VSqrtF32; break;
		case 0x1B4: KYTY_NI("v_sqrt_f64"); break;
		case 0x1b5: inst.type = ShaderInstructionType::VSinF32; break;
		case 0x1b6: inst.type = ShaderInstructionType::VCosF32; break;
		case 0x1B7: unmodified_vop1(ShaderInstructionType::VNotB32); break;
		case 0x1B8: unmodified_vop1(ShaderInstructionType::VBfrevB32); break;
		case 0x1B9: unmodified_vop1(ShaderInstructionType::VFfbhU32); break;
		case 0x1BA: unmodified_vop1(ShaderInstructionType::VFfblB32); break;
		case 0x1BB: unmodified_vop1(ShaderInstructionType::VFfbhI32); break;
		case 0x1BC: KYTY_NI("v_frexp_exp_i32_f64"); break;
		case 0x1BD: KYTY_NI("v_frexp_mant_f64"); break;
		case 0x1BE: KYTY_NI("v_fract_f64"); break;
		case 0x1BF: KYTY_NI("v_frexp_exp_i32_f32"); break;
		case 0x1C0: KYTY_NI("v_frexp_mant_f32"); break;
		case 0x1C1: KYTY_NI("v_clrexcp"); break;
		case 0x1C2: KYTY_NI("v_movreld_b32"); break;
		case 0x1C3: KYTY_NI("v_movrels_b32"); break;
		case 0x1C4: KYTY_NI("v_movrelsd_b32"); break;
		case 0x1C5: KYTY_NI("v_log_legacy_f32"); break;
		case 0x1C6: KYTY_NI("v_exp_legacy_f32"); break;
		case 0x1D0: inst.type = ShaderInstructionType::VCvtF16U16; break;
		case 0x1D1: inst.type = ShaderInstructionType::VCvtF16I16; break;
		case 0x1D2: inst.type = ShaderInstructionType::VCvtU16F16; break;
		case 0x1D3: inst.type = ShaderInstructionType::VCvtI16F16; break;
		case 0x1D4: inst.type = ShaderInstructionType::VRcpF16; break;
		case 0x1D5: inst.type = ShaderInstructionType::VSqrtF16; break;
		case 0x1D6: inst.type = ShaderInstructionType::VRsqF16; break;
		case 0x1D7: inst.type = ShaderInstructionType::VLogF16; break;
		case 0x1D8: inst.type = ShaderInstructionType::VExpF16; break;
		case 0x1D9: KYTY_NI("v_frexp_mant_f16"); break;
		case 0x1DA: KYTY_NI("v_frexp_exp_i16_f16"); break;
		case 0x1DB: inst.type = ShaderInstructionType::VFloorF16; break;
		case 0x1DC: inst.type = ShaderInstructionType::VCeilF16; break;
		case 0x1DD: inst.type = ShaderInstructionType::VTruncF16; break;
		case 0x1DE: inst.type = ShaderInstructionType::VRndneF16; break;
		case 0x1DF: KYTY_NI("v_fract_f16"); break;
		case 0x1E0: inst.type = ShaderInstructionType::VSinF16; break;
		case 0x1E1: inst.type = ShaderInstructionType::VCosF16; break;
		case 0x1E2: KYTY_NI("v_sat_pk_u8_i16"); break;
		case 0x1E3: KYTY_NI("v_cvt_norm_i16_f16"); break;
		case 0x1E4: KYTY_NI("v_cvt_norm_u16_f16"); break;
		case 0x1E5: KYTY_NI("v_swap_b32"); break;

		default: KYTY_UNKNOWN_OP();
	}
	if (inst.dst2.type == ShaderOperandType::Unknown)
	{
		if ((abs & 0x1u) != 0)
		{
			inst.src[0].absolute = true;
		}
		if ((abs & 0x2u) != 0)
		{
			inst.src[1].absolute = true;
		}
		if ((abs & 0x4u) != 0)
		{
			inst.src[2].absolute = true;
		}

		if (!next_gen)
		{
			inst.dst.clamp = (clamp != 0);
		}
	}

	if (next_gen)
	{
		inst.dst.clamp = (clamp != 0);
	}

	// Decode the source count before resolving literals. Zero unused selector
	// fields encode padding, not live s0 operands. Retain strict refusal of
	// noncanonical unused selectors/modifiers instead of erasing their evidence.
	const uint32_t selectors[] = {src0, src1, src2};
	for (int source = inst.src_num; source < 3; ++source)
	{
		const uint32_t source_abs = inst.dst2.type == ShaderOperandType::Unknown ? ((abs >> source) & 1u) : 0u;
		const uint32_t source_neg = (neg >> source) & 1u;
		if (selectors[source] != 0u || source_abs != 0u || source_neg != 0u)
		{
			EXIT("unsupported vop3 unused source: opcode=0x%03" PRIx32 " pc=0x%08" PRIx32
			     " source=%d selector=%u abs=%u neg=%u\n", opcode, pc, source, selectors[source], source_abs, source_neg);
		}
		inst.src[source] = {};
	}
	bool has_literal = false;
	for (int source = 0; source < inst.src_num; ++source)
	{
		has_literal = has_literal || inst.src[source].type == ShaderOperandType::LiteralConstant;
	}
	if (has_literal)
	{
		const uint32_t literal = buffer[size++];
		for (int source = 0; source < inst.src_num; ++source)
		{
			if (inst.src[source].type == ShaderOperandType::LiteralConstant) { inst.src[source].constant.u = literal; }
		}
	}

	dst->GetInstructions().Add(inst);

	return size;
}

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
