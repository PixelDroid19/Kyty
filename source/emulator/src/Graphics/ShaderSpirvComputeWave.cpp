#include "ShaderSpirvInternal.h"
#include "ShaderDeadVgprMask.h"
#include "ShaderSpirvScJoin.h"
#include "Emulator/Graphics/ShaderVertexExecFlow.h"

#include "Emulator/Graphics/ShaderComputeWaveAnalysis.h"
#include "Emulator/Graphics/ShaderComputeWaveLayout.h"
#include "Emulator/Graphics/ShaderNggFrontBody.h"

#include <limits>

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {
namespace {

constexpr uint32_t kGuestWaveSize      = 64u;
constexpr uint32_t kNativeSubgroupSize = 32u;

bool NativeComputeWaveInputIsValid(const ShaderComputeInputInfo* input)
{
	if (input == nullptr || !input->native_wave_sensitive || input->thread_ids_num < 0 || input->thread_ids_num > 3 ||
	    input->thread_limits_used != input->bind.thread_limits_used)
	{
		return false;
	}

	const auto& layout = input->wave_layout;
	const bool  split  = layout.strategy == ShaderComputeWaveStrategy::Split64On32;
	if (input->required_subgroup_size != (split ? layout.native_subgroup_size : kNativeSubgroupSize))
	{
		return false;
	}
	if (split ? (layout.guest_wave_size != kGuestWaveSize && (layout.guest_wave_size != kNativeSubgroupSize || (layout.native_subgroup_size != 8u && layout.native_subgroup_size != 16u))) || (layout.native_subgroup_size != 8u && layout.native_subgroup_size != 16u && layout.native_subgroup_size != 32u) ||
	                layout.waves == 0u
	          : layout.strategy != ShaderComputeWaveStrategy::Native || layout.guest_wave_size != kNativeSubgroupSize ||
	                (layout.native_subgroup_size != 0u && layout.native_subgroup_size != kNativeSubgroupSize) || layout.waves != 0u)
	{
		return false;
	}
	if (layout.banks != 1u || layout.lds_dwords != input->lds_dwords)
	{
		return false;
	}

	uint32_t physical_local[3] {};
	if (!ShaderNativeWave32PhysicalLocal(layout.guest_local, physical_local))
	{
		return false;
	}
	if (split)
	{
		// Whole guest waves: the trailing one keeps its padding lanes inactive.
		const uint64_t waves = (static_cast<uint64_t>(physical_local[0]) + layout.guest_wave_size - 1u) / layout.guest_wave_size;
		if (waves != layout.waves || waves * layout.guest_wave_size > UINT32_MAX)
		{
			return false;
		}
		physical_local[0] = static_cast<uint32_t>(waves * layout.guest_wave_size);
	}

	for (uint32_t axis = 0; axis < 3u; axis++)
	{
		if (layout.guest_local[axis] != input->threads_num[axis] || layout.physical_local[axis] != physical_local[axis])
		{
			return false;
		}
	}

	if (input->thread_limits_used)
	{
		const uint32_t push_constant_dwords = input->bind.push_constant_size / sizeof(uint32_t);
		if ((input->bind.push_constant_size & 15u) != 0u || (input->bind.thread_limits_offset_dw & 3u) != 0u ||
		    push_constant_dwords < 4u ||
		    input->bind.thread_limits_offset_dw > push_constant_dwords - 4u)
		{
			return false;
		}
	}

	return true;
}

bool IsKnownUintConstant(const String8& value)
{
	return !value.IsEmpty() && value != "unknown_uint_constant";
}

void AppendNativeComputeWaveCoordinate(String8* output, const char* coordinate_name, uint32_t register_id)
{
	*output += String8::FromPrintf("%%native_wave_coord_%s_float = OpBitcast %%float %%native_wave_coord_%s\n"
	                               "               OpStore %%v%u %%native_wave_coord_%s_float\n",
	                               coordinate_name, coordinate_name, register_id, coordinate_name);
}

} // namespace

bool Spirv::UsesNativeComputeWave() const
{
	return UsesSplitComputeWave() ||
	       (m_code.GetType() == ShaderType::Compute && m_cs_input_info != nullptr && m_cs_input_info->native_wave_sensitive &&
	        m_cs_input_info->wave_layout.strategy == ShaderComputeWaveStrategy::Native &&
	        m_cs_input_info->wave_layout.guest_wave_size == kNativeSubgroupSize);
}

bool Spirv::UsesLanePrivateMasks() const
{
	return m_code.GetType() == ShaderType::Compute && m_cs_input_info != nullptr && m_cs_input_info->lane_private_masks &&
	       !UsesNativeComputeWave() && !UsesGeometryCompute();
}

bool Spirv::NativeComputeWaveLayoutIsValid() const
{
	return UsesNativeComputeWave() && NativeComputeWaveInputIsValid(m_cs_input_info);
}

bool Spirv::EmitNativeComputeWaveProlog(String8* output) const
{
	if (output == nullptr || !NativeComputeWaveLayoutIsValid())
	{
		return false;
	}

	const auto& local   = m_cs_input_info->wave_layout.guest_local;
	const auto  wave    = GetConstantUint(UsesSplitComputeWave() ? SplitWavePartLanes() : kNativeSubgroupSize);
	const auto  size_x  = GetConstantUint(local[0]);
	const auto  size_y  = GetConstantUint(local[1]);
	const auto  size_xy = GetConstantUint(local[0] * local[1]);
	const auto  lanes   = GetConstantUint(local[0] * local[1] * local[2]);
	if (!IsKnownUintConstant(wave) || !IsKnownUintConstant(size_x) || !IsKnownUintConstant(size_y) || !IsKnownUintConstant(size_xy) ||
	    !IsKnownUintConstant(lanes))
	{
		return false;
	}

	*output += String8(R"(
%native_wave_lane_id = OpLoad %uint %<host_lane>
%native_wave_subgroup_id = OpLoad %uint %gl_SubgroupID
%native_wave_logical_base = OpIMul %uint %native_wave_subgroup_id %<wave>
%native_wave_logical_index = OpIAdd %uint %native_wave_logical_base %native_wave_lane_id
%native_wave_coord_x = OpUMod %uint %native_wave_logical_index %<size_x>
%native_wave_coord_y_div = OpUDiv %uint %native_wave_logical_index %<size_x>
%native_wave_coord_y = OpUMod %uint %native_wave_coord_y_div %<size_y>
%native_wave_coord_z = OpUDiv %uint %native_wave_logical_index %<size_xy>
%native_wave_in_group = OpULessThan %bool %native_wave_logical_index %<lanes>
)")
	                .ReplaceStr("<host_lane>", HostLaneVariable())
	                .ReplaceStr("<wave>", wave)
	                .ReplaceStr("<size_x>", size_x)
	                .ReplaceStr("<size_y>", size_y)
	                .ReplaceStr("<size_xy>", size_xy)
	                .ReplaceStr("<lanes>", lanes);
	if (m_cs_input_info->thread_ids_num >= 1) { AppendNativeComputeWaveCoordinate(output, "x", 0u); }
	if (m_cs_input_info->thread_ids_num >= 2) { AppendNativeComputeWaveCoordinate(output, "y", 1u); }
	if (m_cs_input_info->thread_ids_num >= 3) { AppendNativeComputeWaveCoordinate(output, "z", 2u); }
	if (UsesSplitComputeWave()) { *output += SplitWaveProlog(); }
	return true;
}

bool Spirv::UsesFragmentWaveTier() const
{
	if (UsesFragmentCompute() || m_code.GetType() != ShaderType::Pixel)
	{
		return false;
	}
	if (m_native_wave_tier < 0)
	{
		m_native_wave_tier = m_ps_input_info != nullptr &&
		                     m_ps_input_info->native_wave.proof == ShaderNativeWaveProof::FragmentNeutral32 &&
		                     m_ps_input_info->native_wave.refusal_reason == nullptr ? 1 : 0;
	}
	return m_native_wave_tier != 0;
}

bool Spirv::UsesFragmentPartialWave() const
{
	return !UsesFragmentCompute() && m_code.GetType() == ShaderType::Pixel && m_ps_input_info != nullptr &&
	       m_ps_input_info->native_wave.proof == ShaderNativeWaveProof::FragmentPartialWave &&
	       m_ps_input_info->native_wave.refusal_reason == nullptr;
}

const ShaderFragmentMaskFlow& Spirv::FragmentMaskFlow() const
{
	if (!m_fragment_mask_flow_ready)
	{
		m_fragment_mask_flow_ready = true;
		m_fragment_mask_flow       = ShaderAnalyzeFragmentMaskFlow(m_code, m_ps_input_info->native_wave.guest_wave_size);
	}
	return m_fragment_mask_flow;
}

bool Spirv::ExitEdgeKeepsWaveAtBarriers(const ShaderInstruction& inst) const
{
	// Split-wave parts also meet at workgroup barriers wherever they exchange lanes.
	return m_code.GetType() == ShaderType::Compute && m_cs_input_info != nullptr && ScJoinIsProgramExitEdge(m_code, inst) &&
	       (UsesSplitComputeWave() || ScJoinExitPrecedesBarrier(m_code, inst));
}

bool Spirv::KeepsEndedWavesAtBarriers() const
{
	if (m_keeps_ended_waves < 0)
	{
		m_keeps_ended_waves = 0;
		for (const auto& inst: m_code.GetInstructions())
		{
			if (ExitEdgeKeepsWaveAtBarriers(inst))
			{
				m_keeps_ended_waves = 1;
				break;
			}
		}
	}
	return m_keeps_ended_waves != 0;
}

bool Spirv::EndedWaveLeavesLoop(uint32_t latch_pc) const
{
	// On the console an ended wave runs nothing more. Here it runs on with EXEC empty only to meet barriers,
	// and a loop whose exit waits on values its masked vector work no longer produces would never end.
	if (!KeepsEndedWavesAtBarriers())
	{
		return false;
	}
	uint32_t header_pc = latch_pc + 1;
	for (const auto& inst: m_code.GetInstructions())
	{
		if (inst.pc == latch_pc)
		{
			header_pc = ShaderLabel(inst).GetDst();
		}
	}
	EXIT_IF(header_pc > latch_pc);
	for (const auto& inst: m_code.GetInstructions())
	{
		if (inst.pc >= header_pc && inst.pc <= latch_pc && inst.type == ShaderInstructionType::SBarrier)
		{
			return false;
		}
	}
	return true;
}

String8 Spirv::LoopHeaderBranch(const String8& merge, const String8& cont, const String8& body, uint32_t latch_pc) const
{
	String8 ended;
	String8 branch = String8::FromPrintf("OpBranch %%%s\n", body.c_str());
	if (EndedWaveLeavesLoop(latch_pc))
	{
		ended  = String8("%<body>_ended = OpLoad %uint %wave_ended\n%<body>_ended_b = OpINotEqual %bool %<body>_ended %uint_0\n")
		            .ReplaceStr("<body>", body);
		branch = String8::FromPrintf("OpBranchConditional %%%s_ended_b %%%s %%%s\n", body.c_str(), merge.c_str(), body.c_str());
	}
	return ended + String8::FromPrintf("OpLoopMerge %%%s %%%s None\n", merge.c_str(), cont.c_str()) + branch +
	       String8::FromPrintf("%%%s = OpLabel\n", body.c_str());
}

bool Spirv::ExecFullAfter(uint32_t index) const
{
	if (HasFusedVertexLanes())
	{
		if (!m_vertex_exec_full_ready)
		{
			m_vertex_exec_full_ready = true;
			m_vertex_exec_full       = ShaderAnalyzeVertexExecFull(m_code, NativeWave32());
		}
		return index + 1u < m_vertex_exec_full.size() && m_vertex_exec_full[index + 1u];
	}
	// A transported lane starts from its captured EXEC bit, not from a live host invocation.
	if (UsesFragmentCompute() || m_code.GetType() != ShaderType::Pixel || m_ps_input_info == nullptr ||
	    m_ps_input_info->native_wave.refusal_reason != nullptr)
	{
		return false;
	}
	const auto& flow = FragmentMaskFlow();
	return flow.lane_local && index + 1u < flow.exec_full.size() && flow.exec_full[index + 1u];
}

bool Spirv::HasWholeComputeWavesAtEntry() const
{
	return UsesNativeComputeWave() && !UsesGeometryCompute() && m_cs_input_info != nullptr &&
	       !(m_bind != nullptr && m_bind->thread_limits_used) &&
	       (m_cs_input_info->wave_layout.guest_local[0] * m_cs_input_info->wave_layout.guest_local[1] *
	        m_cs_input_info->wave_layout.guest_local[2]) %
	               m_cs_input_info->wave_layout.guest_wave_size ==
	           0u;
}

bool Spirv::SkipDestinationExecGuard(uint32_t index) const
{
	if (UsesFragmentCompute()) { return false; }
	if (!m_dead_vgpr_guards_ready)
	{
		m_dead_vgpr_guards_ready = true;
		std::vector<bool> exec_full;
		std::vector<bool> quad_mask_gather;
		bool              entry_exec_full = false;
		if (HasFusedVertexLanes())
		{
			if (!m_vertex_exec_full_ready)
			{
				m_vertex_exec_full_ready = true;
				m_vertex_exec_full       = ShaderAnalyzeVertexExecFull(m_code, NativeWave32());
			}
			exec_full = m_vertex_exec_full;
		} else if (HasWholeComputeWavesAtEntry() ||
		           (m_code.GetType() == ShaderType::Compute && !UsesNativeComputeWave() && !UsesGeometryCompute() &&
		            !(m_bind != nullptr && m_bind->thread_limits_used)))
		{
			entry_exec_full = true;
		} else if (m_code.GetType() == ShaderType::Pixel && !UsesFragmentCompute() &&
		           !(m_bind != nullptr && m_bind->thread_limits_used))
		{
			entry_exec_full = true;
			if (m_ps_input_info != nullptr && m_ps_input_info->native_wave.refusal_reason == nullptr &&
			    FragmentMaskFlow().lane_local)
			{
				exec_full = FragmentMaskFlow().exec_full;
			}
			if (m_ps_input_info != nullptr && m_ps_input_info->native_wave.refusal_reason == nullptr && GathersMasksInQuad())
			{
				quad_mask_gather.resize(m_code.GetInstructions().Size());
				for (uint32_t i = 0; i < quad_mask_gather.size(); ++i) { quad_mask_gather[i] = IsLaneMaskGather(i); }
			}
		}
		m_dead_vgpr_guards =
		    ShaderAnalyzeDeadVgprDstGuards(m_code, exec_full, entry_exec_full, UsesLanePrivateMasks(), quad_mask_gather);
	}
	return index < m_dead_vgpr_guards.size() && m_dead_vgpr_guards[index];
}

const ShaderLaneReductions& Spirv::LaneReductions() const
{
	if (!m_lane_reductions_ready)
	{
		m_lane_reductions_ready = true;
		const auto* vertex = m_code.GetType() == ShaderType::Vertex ? m_vs_input_info : nullptr;
		if (UsesFragmentPartialWave())
		{
			m_lane_reductions = ShaderFindFragmentLaneReductions(m_code, FragmentMaskFlow());
		} else if (vertex != nullptr && vertex->native_wave.proof == ShaderNativeWaveProof::LaneLocal && vertex->native_wave.refusal_reason == nullptr)
		{
			// The NGG front proof admitted the program with these wave maxima in it.
			m_lane_reductions = ShaderFindNggFrontMaxReductions(m_code, vertex->native_wave.guest_wave_size);
		}
	}
	return m_lane_reductions;
}

bool Spirv::UsesDsAddtid() const
{
	for (const auto& inst: m_code.GetInstructions())
	{
		if (inst.type == ShaderInstructionType::DsWriteAddtidB32 || inst.type == ShaderInstructionType::DsReadAddtidB32)
		{
			return true;
		}
	}
	return false;
}

bool Spirv::UsesDsAddtidLds() const
{
	return UsesDsAddtid() && m_code.GetType() == ShaderType::Compute && m_cs_input_info != nullptr && m_cs_input_info->lds_dwords > 0;
}


} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
