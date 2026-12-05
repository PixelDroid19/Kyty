#include "Emulator/Graphics/ShaderComputeWaveNativeEquivalence.h"

#include "Kyty/Core/MagicEnum.h"

#include "ShaderLaneFlow.h"
#include "ShaderNativeWaveInternal.h"

#include <algorithm>
#include <bitset>
#include <optional>
#include <string_view>
#include <vector>

#ifdef KYTY_EMU_ENABLED

KYTY_ENUM_RANGE(Kyty::Libs::Graphics::ShaderInstructionType, 0, static_cast<int>(Kyty::Libs::Graphics::ShaderInstructionType::ZMax));

namespace Kyty::Libs::Graphics {
namespace {

// Scalar state units: s0..s105, then vcc_lo, vcc_hi, m0 and scc. EXEC is
// deliberately absent: the native path keeps it per lane, so a stale EXEC in a
// skipped host subgroup is exactly the all-inactive state the guest had there.
constexpr int kSgprUnits = 106;
constexpr int kVccLo     = 106;
constexpr int kVccHi     = 107;
constexpr int kM0        = 108;
constexpr int kScc       = 109;
constexpr int kUnits     = 110;

// LDS bytes one workgroup can address (RDNA2 ISA 10.1).
constexpr uint64_t kLdsBytesMax = 64u * 1024u;

using UnitSet = std::bitset<kUnits>;

// Per-unit value class at a program point.
constexpr uint8_t kMask = 1u;
constexpr uint8_t kData = 2u;

struct UnitState
{
	uint8_t units[kUnits] {};
	bool    reached = false;
};

ShaderComputeWaveAnalysisResult Failure(uint32_t pc, const char* reason)
{
	ShaderComputeWaveAnalysisResult result {};
	result.unsupported_pc = pc;
	result.reason         = reason;
	return result;
}

bool NameStartsWith(std::string_view name, std::string_view prefix)
{
	return name.substr(0, prefix.size()) == prefix;
}

bool IsVectorType(ShaderInstructionType type)
{
	const auto name = magic_enum::enum_name(type);
	return !name.empty() && name.front() == 'V';
}

bool IsLaneCrossingType(ShaderInstructionType type)
{
	switch (type)
	{
		case ShaderInstructionType::VPermlane16B32:
		case ShaderInstructionType::VPermlanex16B32:
		case ShaderInstructionType::VReadfirstlaneB32:
		case ShaderInstructionType::VReadlaneB32:
		case ShaderInstructionType::VWritelaneB32:
		case ShaderInstructionType::VMbcntHiU32B32:
		case ShaderInstructionType::VMbcntLoU32B32:
		case ShaderInstructionType::SWqmB64:
		case ShaderInstructionType::DsAppend:
		case ShaderInstructionType::DsConsume:
		case ShaderInstructionType::SSetpcB64:
		case ShaderInstructionType::SSwappcB64:
		case ShaderInstructionType::SSendmsg: return true;
		default: return false;
	}
}

bool IsMaskLogicType(ShaderInstructionType type)
{
	switch (type)
	{
		case ShaderInstructionType::SAndB64:
		case ShaderInstructionType::SOrB64:
		case ShaderInstructionType::SXorB64:
		case ShaderInstructionType::SAndn2B64:
		case ShaderInstructionType::SOrn2B64:
		case ShaderInstructionType::SNandB64:
		case ShaderInstructionType::SNorB64:
		case ShaderInstructionType::SXnorB64:
		case ShaderInstructionType::SNotB64:
		case ShaderInstructionType::SMovB64:
		// Selects between two 64-bit values by a uniform SCC.
		case ShaderInstructionType::SCselectB64: return true;
		default: return false;
	}
}

bool IsSaveexecType(ShaderInstructionType type)
{
	switch (type)
	{
		case ShaderInstructionType::SAndSaveexecB64:
		case ShaderInstructionType::SAndn1SaveexecB64:
		case ShaderInstructionType::SAndn2SaveexecB64:
		case ShaderInstructionType::SNandSaveexecB64:
		case ShaderInstructionType::SNorSaveexecB64:
		case ShaderInstructionType::SOrSaveexecB64:
		case ShaderInstructionType::SOrn2SaveexecB64:
		case ShaderInstructionType::SXnorSaveexecB64:
		case ShaderInstructionType::SXorSaveexecB64: return true;
		default: return false;
	}
}

bool IsSccReaderType(ShaderInstructionType type)
{
	switch (type)
	{
		case ShaderInstructionType::SCbranchScc0:
		case ShaderInstructionType::SCbranchScc1:
		case ShaderInstructionType::SCselectB32:
		case ShaderInstructionType::SCselectB64:
		case ShaderInstructionType::SCmovB32:
		case ShaderInstructionType::SCmovB64:
		case ShaderInstructionType::SAddcU32:
		case ShaderInstructionType::SSubbU32: return true;
		default: return false;
	}
}

bool IsLaneConditionalBranch(ShaderInstructionType type)
{
	return type == ShaderInstructionType::SCbranchExecz || type == ShaderInstructionType::SCbranchExecnz ||
	       type == ShaderInstructionType::SCbranchVccz || type == ShaderInstructionType::SCbranchVccnz;
}

bool IsBranchType(ShaderInstructionType type)
{
	return type == ShaderInstructionType::SBranch || type == ShaderInstructionType::SCbranchScc0 ||
	       type == ShaderInstructionType::SCbranchScc1 || IsLaneConditionalBranch(type);
}

// Vector instructions whose src[2] is a per-lane carry or select mask.
bool IsVectorMaskConsumer(ShaderInstructionType type)
{
	return type == ShaderInstructionType::VCndmaskB32 || type == ShaderInstructionType::VAddCoCiU32 ||
	       type == ShaderInstructionType::VSubrevCoCiU32 || type == ShaderInstructionType::VSubCoCiU32;
}

// Instructions that read M0 without naming it (RDNA2 ISA 6.4, 10.4, 12.x): the
// ADD_TID LDS base, relative VGPR moves, interpolation, messages, GDS and
// buffer loads into LDS.
bool ReadsM0Implicitly(const ShaderInstruction& instruction)
{
	const auto name = magic_enum::enum_name(instruction.type);
	if (NameStartsWith(name, "VMovrel") || NameStartsWith(name, "VInterp") || NameStartsWith(name, "SSendmsg"))
	{
		return true;
	}
	if (instruction.type == ShaderInstructionType::DsWriteAddtidB32 || instruction.type == ShaderInstructionType::DsReadAddtidB32)
	{
		return true;
	}
	if (instruction.format == ShaderInstructionFormat::VdstGds || instruction.format == ShaderInstructionFormat::VaddrVdataOffsetGds)
	{
		return true;
	}
	return (NameStartsWith(name, "Buffer") || NameStartsWith(name, "TBuffer")) && (instruction.buffer_flags & 1u) != 0u;
}

// Scalar memory side effects are not gated by EXEC.
bool HasScalarSideEffect(const ShaderInstruction& instruction)
{
	const auto name = magic_enum::enum_name(instruction.type);
	return NameStartsWith(name, "SStore") || NameStartsWith(name, "SBufferStore") || NameStartsWith(name, "SAtomic") ||
	       NameStartsWith(name, "SBufferAtomic") || NameStartsWith(name, "SDcache");
}

enum class OperandUnits
{
	None,
	Units,
	Exec,
	Invalid,
};

// Maps one operand to the scalar units it names. EXEC is reported separately.
OperandUnits CollectUnits(const ShaderOperand& operand, UnitSet* units)
{
	switch (operand.type)
	{
		case ShaderOperandType::Unknown:
		case ShaderOperandType::Null:
		case ShaderOperandType::LiteralConstant:
		case ShaderOperandType::IntegerInlineConstant:
		case ShaderOperandType::FloatInlineConstant:
		case ShaderOperandType::MemoryAperture:
		case ShaderOperandType::Vgpr: return OperandUnits::None;
		case ShaderOperandType::Sgpr:
		{
			const int count = operand.size > 0 ? operand.size : 1;
			if (operand.register_id < 0 || count > kSgprUnits || operand.register_id > kSgprUnits - count)
			{
				return OperandUnits::Invalid;
			}
			for (int unit = 0; unit < count; ++unit)
			{
				units->set(static_cast<size_t>(operand.register_id + unit));
			}
			return OperandUnits::Units;
		}
		case ShaderOperandType::VccLo:
			units->set(kVccLo);
			if (operand.size >= 2)
			{
				units->set(kVccHi);
			}
			return OperandUnits::Units;
		case ShaderOperandType::VccHi: units->set(kVccHi); return OperandUnits::Units;
		case ShaderOperandType::M0: units->set(kM0); return OperandUnits::Units;
		case ShaderOperandType::ExecLo:
		case ShaderOperandType::ExecHi: return OperandUnits::Exec;
		case ShaderOperandType::Scc: units->set(kScc); return OperandUnits::Units;
		default: return OperandUnits::Invalid;
	}
}

// Full-mask quad_perm with FI=0 and BOUND_CTRL=1 (RDNA2 ISA 6.2.2): each lane reads a lane of its
// own quad, or 0 when that lane is inactive. A guest quad is four consecutive local invocations, and
// the per-lane emitter shuffles within the host quad holding them.
bool OperandIsQuadPermute(const ShaderOperand& operand)
{
	return operand.type == ShaderOperandType::Vgpr && operand.swizzle == 6u && operand.dpp_ctrl <= 0xffu &&
	       operand.dpp_row_mask == 0xfu && operand.dpp_bank_mask == 0xfu && !operand.dpp_fetch_inactive && operand.dpp_bound_ctrl &&
	       operand.dpp_unmodeled_bits == 0u;
}

bool OperandIsMaskConstant(const ShaderOperand& operand)
{
	return operand.type == ShaderOperandType::IntegerInlineConstant && (operand.constant.i == 0 || operand.constant.i == -1);
}

bool OperandIsConstant(const ShaderOperand& operand)
{
	return operand.type == ShaderOperandType::LiteralConstant || operand.type == ShaderOperandType::IntegerInlineConstant ||
	       operand.type == ShaderOperandType::FloatInlineConstant;
}

struct DecodedInstruction
{
	UnitSet  uses;
	UnitSet  defs;
	UnitSet  mask_uses; // units that must hold masks here
	UnitSet  data_uses; // units that must hold uniform data here
	UnitSet  mask_defs;
	UnitSet  data_defs;
	UnitSet  copy_defs; // SMovB64/mask logic over data: inherits source class
	bool     writes_scc_from_mask = false;
	bool     writes_scc_data      = false;
	bool     vector               = false;
	bool     reads_quad           = false;
	uint32_t target               = 0;
	bool     has_target           = false;
};

// Destinations (SCC included) of a scalar instruction whose only effect is to write them; empty
// otherwise. S_MOVREL* is excluded because its indirect register is not among the decoded units.
UnitSet PureScalarDefs(const ShaderInstruction& instruction, const DecodedInstruction& decoded)
{
	if (decoded.vector || decoded.has_target || HasScalarSideEffect(instruction) || ShaderInstructionWritesExec(instruction) ||
	    NameStartsWith(magic_enum::enum_name(instruction.type), "SMovrel"))
	{
		return {};
	}
	UnitSet defs = decoded.defs;
	if (defs.any() || decoded.writes_scc_data)
	{
		defs.set(kScc);
	}
	return defs;
}

// uniform_copy: a READFIRSTLANE whose source every active lane shares under the launch EXEC; each
// lane then reads the word the guest's first active lane holds.
ShaderComputeWaveAnalysisResult Decode(const ShaderInstruction& instruction, bool uniform_copy, DecodedInstruction* out)
{
	out->vector = IsVectorType(instruction.type);
	const auto name = magic_enum::enum_name(instruction.type);
	// V_CMPX writes only EXEC; the decoder's VCC destination is a placeholder.
	const bool exec_compare = out->vector && NameStartsWith(name, "VCmpx");
	out->writes_scc_data    = NameStartsWith(name, "SCmp") || instruction.type == ShaderInstructionType::SAbsI32 ||
	                          instruction.type == ShaderInstructionType::SAbsdiffI32 ||
	                          instruction.type == ShaderInstructionType::SSubbU32 || instruction.type == ShaderInstructionType::SAshrI64;
	if (IsLaneCrossingType(instruction.type) && !uniform_copy)
	{
		return Failure(instruction.pc, "instruction reads another lane or a wave-wide count");
	}
	// GDS is shared by every wave, so the order in which lanes reach it is
	// observable.
	if (instruction.format == ShaderInstructionFormat::VdstGds || instruction.format == ShaderInstructionFormat::VaddrVdataOffsetGds)
	{
		return Failure(instruction.pc, "GDS access depends on wave lane order");
	}
	if (instruction.type >= ShaderInstructionType::SAndSaveexecB32 && instruction.type <= ShaderInstructionType::SOrn1SaveexecB32)
	{
		return Failure(instruction.pc, "32-bit SAVEEXEC changes only the lower half of a wave64 mask");
	}
	if (instruction.src_num < 0 || instruction.src_num > 4 || instruction.mimg_address_num < 0 || instruction.mimg_address_num > 13)
	{
		return Failure(instruction.pc, "instruction operand count is outside the analyzed range");
	}

	const bool mask_logic = IsMaskLogicType(instruction.type);
	const bool saveexec   = IsSaveexecType(instruction.type);
	bool       any_mask   = false;
	bool       any_data   = false;
	UnitSet    logic_sources;

	auto use_operand = [&](const ShaderOperand& operand, int source) -> bool
	{
		if (operand.type == ShaderOperandType::VccZ || operand.type == ShaderOperandType::ExecZ)
		{
			return false;
		}
		if (operand.dpp)
		{
			if (!out->vector || source != 0 || !OperandIsQuadPermute(operand))
			{
				return false;
			}
			out->reads_quad = true;
		}
		UnitSet    units;
		const auto kind = CollectUnits(operand, &units);
		if (kind == OperandUnits::Invalid)
		{
			return false;
		}
		out->uses |= units;
		const bool mask_source = (mask_logic || saveexec) || (out->vector && source == 2 && IsVectorMaskConsumer(instruction.type));
		if (kind == OperandUnits::Exec)
		{
			// EXEC is only a mask, so only a per-lane mask consumer may read it.
			if (!mask_source)
			{
				return false;
			}
			any_mask = true;
			return true;
		}
		if (mask_logic)
		{
			if (OperandIsConstant(operand))
			{
				any_data = any_data || !OperandIsMaskConstant(operand);
			}
			logic_sources |= units;
			return true;
		}
		if (mask_source)
		{
			if (OperandIsConstant(operand) && !OperandIsMaskConstant(operand))
			{
				return false;
			}
			out->mask_uses |= units;
			return true;
		}
		out->data_uses |= units;
		return true;
	};

	for (int source = 0; source < instruction.src_num; ++source)
	{
		if (!use_operand(instruction.src[source], source))
		{
			return Failure(instruction.pc, "operand is not representable per lane");
		}
	}
	for (int address = 0; address < instruction.mimg_address_num; ++address)
	{
		if (!use_operand(instruction.mimg_address[address], -1))
		{
			return Failure(instruction.pc, "image address operand is not representable per lane");
		}
	}
	if (IsSccReaderType(instruction.type))
	{
		out->uses.set(kScc);
		out->data_uses.set(kScc);
	}
	if (ReadsM0Implicitly(instruction))
	{
		out->uses.set(kM0);
		out->data_uses.set(kM0);
	}
	if (instruction.type == ShaderInstructionType::SCbranchVccz || instruction.type == ShaderInstructionType::SCbranchVccnz)
	{
		out->uses.set(kVccLo);
		out->uses.set(kVccHi);
		out->mask_uses.set(kVccLo);
		out->mask_uses.set(kVccHi);
	}

	for (const auto* destination: {&instruction.dst, &instruction.dst2})
	{
		if (exec_compare && destination == &instruction.dst)
		{
			continue;
		}
		if (destination->dpp || destination->type == ShaderOperandType::VccZ || destination->type == ShaderOperandType::ExecZ ||
		    destination->type == ShaderOperandType::Scc)
		{
			return Failure(instruction.pc, "destination is not representable per lane");
		}
		UnitSet    units;
		const auto kind = CollectUnits(*destination, &units);
		if (kind == OperandUnits::Invalid)
		{
			return Failure(instruction.pc, "destination is not representable per lane");
		}
		if (kind == OperandUnits::Exec)
		{
			// Only per-lane mask writers may target EXEC.
			if (!(mask_logic || saveexec || out->vector))
			{
				return Failure(instruction.pc, "EXEC written by a non-mask scalar instruction");
			}
			continue;
		}
		out->defs |= units;
		if (uniform_copy)
		{
			out->data_defs |= units;
		} else if (out->vector || saveexec)
		{
			// Vector results in scalar registers are compare/carry masks.
			out->mask_defs |= units;
		} else if (mask_logic)
		{
			out->copy_defs |= units;
		} else
		{
			out->data_defs |= units;
		}
	}

	if (mask_logic)
	{
		out->mask_uses |= logic_sources; // provisional; resolved by the lattice
		out->writes_scc_from_mask =
		    instruction.type != ShaderInstructionType::SMovB64 && instruction.type != ShaderInstructionType::SCselectB64;
		// Keep the class hint: a constant outside {0, -1} forces data.
		if (any_data)
		{
			out->copy_defs.reset();
			out->data_defs |= out->defs;
			out->data_uses |= logic_sources;
			out->mask_uses &= ~logic_sources;
		}
		if (any_mask)
		{
			// An EXEC source makes the whole operation a mask operation.
			if (any_data)
			{
				return Failure(instruction.pc, "mask operation mixes EXEC with a non-mask constant");
			}
			out->copy_defs.reset();
			out->mask_defs |= out->defs;
		}
	}
	if (IsBranchType(instruction.type))
	{
		if (instruction.format != ShaderInstructionFormat::Label || instruction.src_num != 1)
		{
			return Failure(instruction.pc, "branch is not a decoded PC-relative label");
		}
		const int64_t value = static_cast<int64_t>(instruction.pc) + 4 + instruction.src[0].constant.i;
		if (value < 0 || value > static_cast<int64_t>(UINT32_MAX))
		{
			return Failure(instruction.pc, "branch target is outside the program");
		}
		out->target     = static_cast<uint32_t>(value);
		out->has_target = true;
		out->uses.reset();
		out->data_uses.reset();
		out->mask_uses.reset();
		if (IsSccReaderType(instruction.type))
		{
			out->uses.set(kScc);
			out->data_uses.set(kScc);
		}
		if (instruction.type == ShaderInstructionType::SCbranchVccz || instruction.type == ShaderInstructionType::SCbranchVccnz)
		{
			out->uses.set(kVccLo);
			out->uses.set(kVccHi);
			out->mask_uses.set(kVccLo);
			out->mask_uses.set(kVccHi);
		}
	}
	return {true, 0, {}};
}


// Wave-uniformity of VGPRs and VCC under a known-full EXEC. A VCC branch is only a lane-conditional
// branch when some lane can disagree with the others; when every lane computes VCC from values all
// lanes share, the wave takes one path and a back edge is an ordinary loop. Only what the loop
// counters of guest shaders need is modelled: a lane that is inactive when a VGPR is written keeps
// its old value, so a write is uniform only under a full EXEC; a lane-indexed input, a memory
// result or anything read through a mask is not uniform.
struct UniformityState
{
	std::bitset<256> uniform;
	bool             exec_full   = false;
	std::bitset<2>   vcc_uniform;
	bool             reached     = false;

	bool Merge(const UniformityState& other)
	{
		if (!other.reached) { return false; }
		if (!reached)
		{
			*this = other;
			return true;
		}
		const auto merged_uniform = uniform & other.uniform;
		const bool merged_exec    = exec_full && other.exec_full;
		const auto merged_vcc     = vcc_uniform & other.vcc_uniform;
		const bool changed        = merged_uniform != uniform || merged_exec != exec_full || merged_vcc != vcc_uniform;
		uniform                   = merged_uniform;
		exec_full                 = merged_exec;
		vcc_uniform               = merged_vcc;
		return changed;
	}
};

// VCC_LO may name one dword or the full pair; VCC_HI names only the high
// dword. Keep the uniformity proof at that same granularity.
bool VccRange(const ShaderOperand& operand, unsigned* first, unsigned* count)
{
	if (operand.type == ShaderOperandType::VccLo)
	{
		*first = 0u;
	} else if (operand.type == ShaderOperandType::VccHi)
	{
		*first = 1u;
	} else
	{
		return false;
	}
	const unsigned available = 2u - *first;
	if (operand.size <= 0 || static_cast<unsigned>(operand.size) > available) { return false; }
	*count = static_cast<unsigned>(operand.size);
	return true;
}

bool IsUniformVccOperand(const ShaderOperand& operand, const UniformityState& state)
{
	unsigned first = 0u;
	unsigned count = 0u;
	if (!VccRange(operand, &first, &count)) { return false; }
	for (unsigned word = 0u; word < count; ++word)
	{
		if (!state.vcc_uniform.test(first + word)) { return false; }
	}
	return true;
}

bool IsUniformVccPair(const UniformityState& state)
{
	return state.vcc_uniform.all();
}

bool WritesExecOperand(const ShaderInstruction& instruction)
{
	for (const auto* destination: {&instruction.dst, &instruction.dst2})
	{
		if (destination->type == ShaderOperandType::ExecLo || destination->type == ShaderOperandType::ExecHi) { return true; }
	}
	return false;
}

// True when every source of a vector instruction holds the same value in every lane.
bool SourcesAreWaveUniform(const ShaderInstruction& instruction, const UniformityState& state, const UnitState& classes)
{
	for (int source = 0; source < instruction.src_num; ++source)
	{
		const auto& operand = instruction.src[source];
		if (operand.dpp || operand.type == ShaderOperandType::ExecLo || operand.type == ShaderOperandType::ExecHi)
		{
			return false;
		}
		unsigned first = 0;
		unsigned count = 0;
		if (LaneFlow::VgprRange(operand, &first, &count))
		{
			for (unsigned word = 0; word < count; ++word)
			{
				if (first + word >= state.uniform.size() || !state.uniform[first + word]) { return false; }
			}
			continue;
		}
		if (operand.type == ShaderOperandType::VccLo || operand.type == ShaderOperandType::VccHi)
		{
			if (!IsUniformVccOperand(operand, state)) { return false; }
			continue;
		}
		UnitSet    units;
		const auto kind = CollectUnits(operand, &units);
		if (kind == OperandUnits::Invalid || kind == OperandUnits::Exec) { return false; }
		for (int unit = 0; unit < kUnits; ++unit)
		{
			if (units.test(static_cast<size_t>(unit)) && classes.units[unit] != kData) { return false; }
		}
	}
	return true;
}

void ApplyUniformity(const ShaderInstruction& instruction, const DecodedInstruction& decoded, const UnitState& classes,
                     UniformityState* state)
{
	const auto name          = magic_enum::enum_name(instruction.type);
	const bool exec_compare  = decoded.vector && NameStartsWith(name, "VCmpx");
	const bool pure_vector   = decoded.vector && !exec_compare && !instruction.vop_sdwa;
	const bool uniform_value = pure_vector && state->exec_full && SourcesAreWaveUniform(instruction, *state, classes);
	for (const auto* destination: {&instruction.dst, &instruction.dst2})
	{
		unsigned first = 0;
		unsigned count = 0;
		if (LaneFlow::VgprRange(*destination, &first, &count))
		{
			for (unsigned word = 0; word < count && first + word < state->uniform.size(); ++word)
			{
				state->uniform.set(first + word, uniform_value);
			}
		} else if (destination->type == ShaderOperandType::VccLo || destination->type == ShaderOperandType::VccHi)
		{
			// A compare or carry defines VCC from its sources; any other writer of VCC is not modelled.
			unsigned first = 0u;
			unsigned count = 0u;
			if (!VccRange(*destination, &first, &count))
			{
				state->vcc_uniform.reset();
				continue;
			}
			const bool uniform_mask = pure_vector && uniform_value;
			for (unsigned word = 0u; word < count; ++word) { state->vcc_uniform.set(first + word, uniform_mask); }
		}
	}
	// SAVEEXEC forms and V_CMPX rewrite EXEC implicitly; the rest name it as a destination.
	if (WritesExecOperand(instruction) || exec_compare || ShaderInstructionTypeChangesExec(instruction.type))
	{
		const bool full_constant = instruction.type == ShaderInstructionType::SMovB64 && instruction.src_num == 1 &&
		                           instruction.src[0].type == ShaderOperandType::IntegerInlineConstant && instruction.src[0].constant.i == -1;
		state->exec_full = full_constant;
	}
}

// Forward fixpoint of UniformityState over the CFG the main analysis already built.
std::vector<UniformityState> SolveUniformity(const Vector<ShaderInstruction>& instructions, const std::vector<DecodedInstruction>& decoded,
                                             const std::vector<UnitState>& classes, const std::vector<std::vector<uint32_t>>& successors)
{
	const auto                   count = instructions.Size();
	std::vector<UniformityState> in(count);
	in[0].reached = true; // entry: no VGPR is known to be uniform, EXEC may be partial
	bool changed  = true;
	while (changed)
	{
		changed = false;
		for (uint32_t index = 0; index < count; ++index)
		{
			if (!in[index].reached) { continue; }
			UniformityState state = in[index];
			ApplyUniformity(instructions.At(index), decoded[index], classes[index], &state);
			for (auto successor: successors[index])
			{
				changed = in[successor].Merge(state) || changed;
			}
		}
	}
	return in;
}

// ds_swizzle and ds_bpermute exchange registers without touching LDS; ADD_TID
// accesses were proven to stay in lane-private planes.
bool AccessesSharedLds(ShaderInstructionType type)
{
	return NameStartsWith(magic_enum::enum_name(type), "Ds") && type != ShaderInstructionType::DsSwizzleB32 &&
	       type != ShaderInstructionType::DsBpermuteB32 && type != ShaderInstructionType::DsWriteAddtidB32 &&
	       type != ShaderInstructionType::DsReadAddtidB32;
}

// An instruction outside every branch's span is passed exactly once by every invocation whatever its EXEC: a
// forward branch skips the instructions strictly between it and its target, a back edge repeats the ones
// from its target through itself, and an earlier S_ENDPGM ends some invocations before it.
std::vector<bool> ExecutedOncePerInvocation(const Vector<ShaderInstruction>& instructions, const std::vector<int64_t>& target_index)
{
	const auto        count = static_cast<uint32_t>(instructions.Size());
	std::vector<bool> once(count, true);
	for (uint32_t index = 0; index < count; ++index)
	{
		if (instructions.At(index).type == ShaderInstructionType::SEndpgm)
		{
			std::fill(once.begin() + index + 1, once.end(), false);
			break;
		}
	}
	for (uint32_t index = 0; index < count; ++index)
	{
		const auto target = target_index[index];
		if (target < 0)
		{
			continue;
		}
		const auto first = target > static_cast<int64_t>(index) ? static_cast<int64_t>(index) + 1 : target;
		const auto last  = target > static_cast<int64_t>(index) ? target : static_cast<int64_t>(index) + 1;
		std::fill(once.begin() + first, once.begin() + last, false);
	}
	return once;
}

// The LDS accesses of one guest wave complete in program order for all its lanes. One
// invocation per lane keeps that order only across S_BARRIER, so an LDS read reachable
// from an LDS write without a barrier between them may miss another lane's write.
// Returns the index of the first such read; a host barrier orders like S_BARRIER.
std::optional<uint32_t> FindLdsReadAfterUnorderedWrite(const Vector<ShaderInstruction>&          instructions,
                                                       const std::vector<std::vector<uint32_t>>& successors,
                                                       const std::vector<bool>&                  host_barrier)
{
	const auto        count = static_cast<uint32_t>(instructions.Size());
	std::vector<bool> pending(count, false);
	std::vector<bool> reached(count, false);
	std::vector<uint32_t> work {0u};
	reached[0] = true;
	while (!work.empty())
	{
		const uint32_t index = work.back();
		work.pop_back();
		const auto type = instructions.At(index).type;
		const bool lds  = AccessesSharedLds(type);
		const auto name = magic_enum::enum_name(type);
		if (host_barrier[index])
		{
			pending[index] = false;
		}
		if (lds && pending[index] && !NameStartsWith(name, "DsWrite"))
		{
			return index;
		}
		const bool out = type != ShaderInstructionType::SBarrier && (pending[index] || (lds && !NameStartsWith(name, "DsRead")));
		for (auto successor: successors[index])
		{
			if (reached[successor] && (pending[successor] || !out)) { continue; }
			reached[successor] = true;
			pending[successor] = pending[successor] || out;
			work.push_back(successor);
		}
	}
	return std::nullopt;
}
} // namespace

ShaderComputeWaveAnalysisResult ShaderAnalyzeComputeWaveNativeEquivalence(const ShaderCode& code)
{
	const auto& instructions = code.GetInstructions();
	const auto  count        = instructions.Size();
	if (code.GetType() != ShaderType::Compute || count == 0)
	{
		return Failure(count != 0 ? instructions.At(0).pc : 0u, "native-equivalence analysis requires non-empty compute code");
	}
	// Decoded PCs normally follow byte order. Keep the linear path for manually
	// constructed or reordered IR, and preserve the first match for duplicate PCs.
	const auto* first = instructions.GetDataConst();
	const auto* last  = first + count;
	const bool ordered = std::is_sorted(first, last, [](const auto& a, const auto& b) { return a.pc < b.pc; });
	auto find = [&](uint32_t pc) -> int64_t
	{
		if (ordered)
		{
			const auto* match = std::lower_bound(first, last, pc, [](const auto& instruction, uint32_t value)
			                                    { return instruction.pc < value; });
			return match != last && match->pc == pc ? static_cast<int64_t>(match - first) : -1;
		}
		for (uint32_t index = 0; index < count; ++index)
		{
			if (instructions.At(index).pc == pc) { return index; }
		}
		return -1;
	};

	// The decoder records each conditional branch's fallthrough edge as an
	// indirect label; the CFG below already contains those edges. Anything else
	// would be control flow this analysis does not model.
	for (const auto& label: code.GetIndirectLabels())
	{
		if (label.IsDisabled())
		{
			continue;
		}
		const auto index = find(label.GetSrc());
		const bool fallthrough = index >= 0 && IsBranchType(instructions.At(static_cast<uint32_t>(index)).type) &&
		                         instructions.At(static_cast<uint32_t>(index)).type != ShaderInstructionType::SBranch &&
		                         label.GetDst() == instructions.At(static_cast<uint32_t>(index)).pc + 4;
		if (!fallthrough)
		{
			return Failure(label.GetSrc(), "indirect-label metadata is not a conditional-branch fallthrough");
		}
	}

	std::vector<DecodedInstruction>    decoded(count);
	std::vector<std::vector<uint32_t>> successors(count);
	for (uint32_t index = 0; index < count; ++index)
	{
		const auto& instruction = instructions.At(index);
		const bool  uniform_copy =
		    instruction.type == ShaderInstructionType::VReadfirstlaneB32 && ShaderReadfirstlaneCanUseUniformCopy(code, index);
		const auto  result      = Decode(instruction, uniform_copy, &decoded[index]);
		if (!result.supported)
		{
			return result;
		}
	}

	std::vector<int64_t> target_index(count, -1);
	for (uint32_t index = 0; index < count; ++index)
	{
		const auto& instruction = instructions.At(index);
		if (instruction.type == ShaderInstructionType::SEndpgm)
		{
			continue;
		}
		if (decoded[index].has_target)
		{
			target_index[index] = find(decoded[index].target);
			if (target_index[index] < 0)
			{
				return Failure(instruction.pc, "branch target is not an instruction boundary");
			}
			successors[index].push_back(static_cast<uint32_t>(target_index[index]));
			if (instruction.type == ShaderInstructionType::SBranch)
			{
				continue;
			}
		}
		if (index + 1 >= count)
		{
			return Failure(instruction.pc, "control reaches the end of the program without SEndpgm");
		}
		successors[index].push_back(index + 1);
	}

	// ADD_TID addresses LDS by the lane's index in its wave. One host invocation per guest lane keeps
	// that index, but the two halves of a guest wave are no longer in lockstep, so each lane may only
	// address dwords no other lane of its wave can reach.
	const auto addtid = std::find_if(first, last, [](const ShaderInstruction& instruction) {
		return instruction.type == ShaderInstructionType::DsWriteAddtidB32 || instruction.type == ShaderInstructionType::DsReadAddtidB32;
	});
	if (addtid != last && !ShaderAddtidAccessesArePrivatePlanes(code, -1, kLdsBytesMax))
	{
		return Failure(addtid->pc, "ADD_TID LDS access is not a lane-private plane");
	}

	// Forward mask/data classification. Entry SGPRs, VCC and M0 are data.
	std::vector<UnitState> in(count);
	for (int unit = 0; unit < kUnits; ++unit)
	{
		in[0].units[unit] = kData;
	}
	in[0].reached = true;
	bool changed  = true;
	while (changed)
	{
		changed = false;
		for (uint32_t index = 0; index < count; ++index)
		{
			if (!in[index].reached)
			{
				continue;
			}
			const auto& d     = decoded[index];
			UnitState   state = in[index];
			uint8_t     copy  = 0;
			for (int unit = 0; unit < kUnits; ++unit)
			{
				if (d.mask_uses.test(unit) && !d.copy_defs.none())
				{
					copy |= state.units[unit];
				}
			}
			for (int unit = 0; unit < kUnits; ++unit)
			{
				if (d.mask_defs.test(unit))
				{
					state.units[unit] = kMask;
				} else if (d.data_defs.test(unit))
				{
					state.units[unit] = kData;
				} else if (d.copy_defs.test(unit))
				{
					state.units[unit] = copy != 0 ? copy : kMask;
				}
			}
			if (!d.vector && !d.defs.none() && !IsBranchType(instructions.At(index).type))
			{
				// Scalar ALU results conservatively clobber SCC; mask logic makes it mask-derived.
				state.units[kScc] = d.writes_scc_from_mask ? static_cast<uint8_t>(kMask) : state.units[kScc];
			}
			if (d.writes_scc_data)
			{
				state.units[kScc] = kData;
			}
			for (auto successor: successors[index])
			{
				auto& next = in[successor];
				if (!next.reached)
				{
					next    = state;
					changed = true;
					continue;
				}
				for (int unit = 0; unit < kUnits; ++unit)
				{
					const uint8_t merged = next.units[unit] | state.units[unit];
					if (merged != next.units[unit])
					{
						next.units[unit] = merged;
						changed          = true;
					}
				}
			}
		}
	}
	for (uint32_t index = 0; index < count; ++index)
	{
		if (!in[index].reached)
		{
			continue;
		}
		const auto& d  = decoded[index];
		const auto& st = in[index];
		uint8_t     logic_class = 0;
		for (int unit = 0; unit < kUnits; ++unit)
		{
			if (d.data_uses.test(unit) && st.units[unit] != kData)
			{
				return Failure(instructions.At(index).pc, "a scalar register that may hold a lane mask is read as uniform data");
			}
			if (d.mask_uses.test(unit))
			{
				if (!d.copy_defs.none())
				{
					logic_class |= st.units[unit];
				} else if (st.units[unit] != kMask)
				{
					return Failure(instructions.At(index).pc, "a per-lane mask consumer reads a register that may hold uniform data");
				}
			}
		}
		if (logic_class == (kMask | kData))
		{
			return Failure(instructions.At(index).pc, "a 64-bit scalar operation mixes lane masks with uniform data");
		}
	}

	// Backward strong scalar liveness: an instruction that only writes scalar destinations keeps its
	// operands live only while one of them is, so a save/restore of a value nothing reads stays dead.
	std::vector<UnitSet> pure_defs(count);
	for (uint32_t index = 0; index < count; ++index)
	{
		pure_defs[index] = PureScalarDefs(instructions.At(index), decoded[index]);
	}
	std::vector<UnitSet> live_in(count);
	changed = true;
	while (changed)
	{
		changed = false;
		for (uint32_t index = count; index-- > 0;)
		{
			UnitSet out;
			for (auto successor: successors[index])
			{
				out |= live_in[successor];
			}
			UnitSet kills = decoded[index].defs;
			if (decoded[index].writes_scc_data)
			{
				kills.set(kScc);
			}
			const bool dead     = pure_defs[index].any() && (out & pure_defs[index]).none();
			const auto updated  = (dead ? UnitSet {} : decoded[index].uses) | (out & ~kills);
			if (updated != live_in[index])
			{
				live_in[index] = updated;
				changed        = true;
			}
		}
	}

	std::vector<UniformityState> uniformity;
	for (uint32_t index = 0; index < count; ++index)
	{
		const auto& instruction = instructions.At(index);
		if (!IsLaneConditionalBranch(instruction.type))
		{
			continue;
		}
		const auto target = target_index[index];
		if (target <= static_cast<int64_t>(index))
		{
			// A back edge on VCC is a loop every lane leaves together when VCC is wave-uniform. A back edge on
			// EXEC relies on narrowing that keeps finished lanes idle, which this proof does not model.
			const bool vcc_branch = instruction.type == ShaderInstructionType::SCbranchVccz ||
			                        instruction.type == ShaderInstructionType::SCbranchVccnz;
			if (!vcc_branch)
			{
				return Failure(instruction.pc, "lane-conditional branch is not a forward region");
			}
			if (uniformity.empty())
			{
				uniformity = SolveUniformity(instructions, decoded, in, successors);
			}
			if (!uniformity[index].reached || !IsUniformVccPair(uniformity[index]))
			{
				return Failure(instruction.pc, "loop condition is not provably wave-uniform");
			}
			continue;
		}
		UnitSet written;
		for (auto inner = static_cast<int64_t>(index) + 1; inner < target; ++inner)
		{
			const auto& region_instruction = instructions.At(static_cast<uint32_t>(inner));
			if (HasScalarSideEffect(region_instruction))
			{
				return Failure(region_instruction.pc, "scalar memory side effect inside a lane-conditional region");
			}
			const auto& region_decoded = decoded[static_cast<size_t>(inner)];
			written |= region_decoded.defs;
			// Any scalar ALU result may also write SCC.
			if ((!region_decoded.vector && !region_decoded.defs.none()) || region_decoded.writes_scc_data)
			{
				written.set(kScc);
			}
		}
		if ((written & live_in[static_cast<size_t>(target)]).any())
		{
			return Failure(instruction.pc, "a scalar value written inside a lane-conditional region is live at its join");
		}
	}
	std::vector<bool> host_barrier(count, false);
	const auto        once = ExecutedOncePerInvocation(instructions, target_index);
	while (const auto read = FindLdsReadAfterUnorderedWrite(instructions, successors, host_barrier))
	{
		// The latest point every invocation passes exactly once before the read separates it from writes
		// that precede that point. A barrier already there, or none at all, leaves the read unordered.
		auto point = static_cast<int64_t>(*read);
		while (point >= 0 && !once[static_cast<size_t>(point)])
		{
			--point;
		}
		if (point < 0 || host_barrier[static_cast<size_t>(point)])
		{
			return Failure(instructions.At(*read).pc, "LDS read may miss another lane's write with no S_BARRIER between them");
		}
		host_barrier[static_cast<size_t>(point)] = true;
	}
	ShaderComputeWaveAnalysisResult result {true, 0, {}};
	for (uint32_t index = 0; index < count; ++index)
	{
		if (host_barrier[index])
		{
			result.lds_order_barriers.push_back(index);
		}
	}
	result.reads_quad_lanes = std::any_of(decoded.begin(), decoded.end(), [](const auto& entry) { return entry.reads_quad; });
	return result;
}

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
