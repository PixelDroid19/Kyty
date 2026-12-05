#include "ShaderParseInternal.h"

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {

namespace {

// S_SETREG_B32 SIMM16 is {size-1[15:11], offset[10:6], hwRegId[5:0]} (RDNA2 ISA, SOPK opcode 19);
// hardware registers 20 and 21 are FLAT_SCRATCH_LO and FLAT_SCRATCH_HI.
bool setreg_targets_flat_scratch(int16_t simm)
{
	const uint32_t id = static_cast<uint16_t>(simm) & 0x3fu;
	return id == 20u || id == 21u;
}

} // namespace

KYTY_SHADER_PARSER(shader_parse_sopk)
{
	EXIT_IF(dst == nullptr);
	EXIT_IF(src == nullptr);
	EXIT_IF(buffer == nullptr || buffer < src);

	KYTY_TYPE_STR("sopk");

	uint32_t opcode = (buffer[0] >> 23u) & 0x1fu;
	auto     imm    = static_cast<int16_t>(buffer[0] >> 0u & 0xffffu);
	uint32_t sdst   = (buffer[0] >> 16u) & 0x7fu;

	ShaderInstruction inst;
	inst.pc  = pc;
	inst.dst = operand_parse(sdst);

	inst.format            = ShaderInstructionFormat::SVdstSVsrc0;
	inst.src[0].type       = ShaderOperandType::IntegerInlineConstant;
	inst.src[0].constant.i = imm;
	inst.src_num           = 1;

	auto set_compare = [&inst, imm](ShaderInstructionType type, bool unsigned_immediate)
	{
		inst.src[1] = inst.src[0];
		if (unsigned_immediate)
		{
			// CMPK compares use a zero-extended SIMM16 for U32 and a sign-extended
			// SIMM16 for I32 (RDNA2 ISA, SOPK comparison semantics).
			inst.src[1].constant.i = static_cast<uint16_t>(imm);
		}
		inst.src[0]  = inst.dst;
		inst.dst     = {};
		inst.type    = type;
		inst.format  = ShaderInstructionFormat::Ssrc0Ssrc1;
		inst.src_num = 2;
	};

	switch (opcode)
	{
		case 0x00: inst.type = ShaderInstructionType::SMovkI32; break;

		case 0x02:
			// if (SCC) D.i32 = signext(SIMM16): s_cmov_b32 with the constant as S0 and the
			// old destination as the value kept when SCC is clear.
			inst.type    = ShaderInstructionType::SCmovB32;
			inst.format  = ShaderInstructionFormat::SVdstSVsrc0SVsrc1;
			inst.src[1]  = inst.dst;
			inst.src_num = 2;
			break;
		case 0x03: set_compare(ShaderInstructionType::SCmpEqI32, false); break;
		case 0x04: set_compare(ShaderInstructionType::SCmpLgI32, false); break;
		case 0x05: set_compare(ShaderInstructionType::SCmpGtI32, false); break;
		case 0x06: set_compare(ShaderInstructionType::SCmpGeI32, false); break;
		case 0x07: set_compare(ShaderInstructionType::SCmpLtI32, false); break;
		case 0x08: set_compare(ShaderInstructionType::SCmpLeI32, false); break;
		case 0x09: set_compare(ShaderInstructionType::SCmpEqU32, true); break;
		case 0x0A: set_compare(ShaderInstructionType::SCmpLgU32, true); break;
		case 0x0B: set_compare(ShaderInstructionType::SCmpGtU32, true); break;
		case 0x0C: set_compare(ShaderInstructionType::SCmpGeU32, true); break;
		case 0x0D: set_compare(ShaderInstructionType::SCmpLtU32, true); break;
		case 0x0E: set_compare(ShaderInstructionType::SCmpLeU32, true); break;
		case 0x0F:
			// RDNA2 ISA: tmp = D.i32; D.i32 += signext(SIMM16); SCC = (tmp[31] == SIMM16[15] &&
			// tmp[31] != D.i32[31]). That is s_add_i32 D, D, imm with its signed-overflow SCC.
			inst.type    = ShaderInstructionType::SAddI32;
			inst.format  = ShaderInstructionFormat::SVdstSVsrc0SVsrc1;
			inst.src[1]  = inst.src[0];
			inst.src[0]  = inst.dst;
			inst.src_num = 2;
			break;
		case 0x10: inst.type = ShaderInstructionType::SMulkI32; break;
		case 0x11:
			if (next_gen)
			{
				// The RDNA2 SOPK table has no opcode 17.
				KYTY_UNKNOWN_OP();
			}
			KYTY_NI("s_cbranch_i_fork");
			break;
		case 0x12:
			if (next_gen)
			{
				// Hardware-register access (MODE, STATUS, HW_ID, ...) is not modeled, and
				// dropping it would silently change rounding, denormal or ID behavior.
				KYTY_UNKNOWN_OP();
			}
			KYTY_NI("s_getreg_b32");
			break;
		case 0x13:
			if (next_gen && setreg_targets_flat_scratch(imm))
			{
				// FLAT_SCRATCH only bases scratch and private-aperture accesses, which the
				// recompiler keeps in per-lane private storage, so the write has no effect
				// there. The SIMM16 SGPR field is the source, so nothing is defined.
				inst.type              = ShaderInstructionType::SInstPrefetch;
				inst.dst               = {};
				inst.format            = ShaderInstructionFormat::Imm;
				inst.src[0].type       = ShaderOperandType::LiteralConstant;
				inst.src[0].constant.u = 0;
				inst.src_num           = 1;
				break;
			}
			if (next_gen)
			{
				// Hardware-register access (MODE, STATUS, HW_ID, ...) is not modeled, and
				// dropping it would silently change rounding, denormal or ID behavior.
				KYTY_UNKNOWN_OP();
			}
			KYTY_NI("s_setreg_b32");
			break;
		case 0x14:
			if (next_gen)
			{
				// The RDNA2 SOPK table has no opcode 20.
				KYTY_UNKNOWN_OP();
			}
			KYTY_NI("s_getreg_regrd_b32");
			break;
		case 0x15:
			if (next_gen)
			{
				// Hardware-register access (MODE, STATUS, HW_ID, ...) is not modeled, and
				// dropping it would silently change rounding, denormal or ID behavior.
				KYTY_UNKNOWN_OP();
			}
			KYTY_NI("s_setreg_imm32_b32");
			break;
		case 0x17:
			// s_waitcnt_depctr: VALU/VS dependency-counter wait; a scheduling
			// constraint on guest hardware with no host-side value semantics.
			inst.type              = ShaderInstructionType::SWaitcntDepctr;
			inst.format            = ShaderInstructionFormat::Imm;
			inst.src[0].type       = ShaderOperandType::LiteralConstant;
			inst.src[0].constant.u = static_cast<uint16_t>(buffer[0] & 0xffffu);
			inst.src_num           = 1;
			inst.dst               = {};
			break;

		default: KYTY_UNKNOWN_OP();
	}

	dst->GetInstructions().Add(inst);

	return 1;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
