#ifndef EMULATOR_SRC_GRAPHICS_SHADERSPIRVINTERNAL_H_
#define EMULATOR_SRC_GRAPHICS_SHADERSPIRVINTERNAL_H_

// Shader SPIR-V recompiler module map (edit the smallest file that owns the
// contract you are changing):
//
//   ShaderSpirv.cpp           public entry: SpirvGenerateSource / embedded
//   ShaderSpirvInternal.h     Spirv class, operand helpers, recompiler macros
//   ShaderSpirvEmitters.h     KYTY_RECOMPILER_FUNC declarations (table symbols)
//   ShaderSpirvDispatch.cpp   recompiler function table (type+format → emit)
//   ShaderSpirvGenerator.cpp  Spirv::GenerateSource pipeline + Write* skeleton
//   ShaderSpirvControlFlow.cpp SBranch / SCbranch emission
//   ShaderSpirvWriteLabel.cpp label materialization (loop-merge → sc_join → guest)
//   ShaderSpirvScJoin.h/.cpp  multi-join ownership analysis (no SPIR-V text)
//   ShaderSpirvOperands.cpp   operand load/store helpers, interpolation
//   ShaderSpirvScalar.cpp     scalar ALU recompilers
//   ShaderSpirvVector.cpp     vector / export recompilers
//   ShaderSpirvBuffer.cpp     buffer / DS / SLoad recompilers
//   ShaderSpirvImage.cpp      image sample / load / store recompilers
//   ShaderSpirvTemplates.h/.cpp embedded SPIR-V text blobs (fetch, helpers)
//
// CFG / spirv-val work for PS multi-join cascades: ScJoin* then ControlFlow.

#include "Kyty/Core/ArrayWrapper.h"
#include "Kyty/Core/Common.h"
#include "Kyty/Core/DbgAssert.h"
#include "Kyty/Core/Hashmap.h"
#include "Kyty/Core/MagicEnum.h"
#include "Kyty/Core/String8.h"
#include "Kyty/Core/Vector.h"

#include <array>
#include <cstdint>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "Emulator/Graphics/Shader.h"
#include "Emulator/Graphics/FragmentTransportCapture.h"
#include "Emulator/Graphics/ShaderFragmentLaneReduction.h"
#include "Emulator/Graphics/ShaderStorageImage.h"
#include "Emulator/Graphics/ShaderSpirv.h"

#include "ShaderControlFlowGraph.h"
#include "ShaderMaskAnalysis.h"
#include "ShaderSplitLdsOrder.h"

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {

// VA[63:32] of the Gen5 shared (LDS) and private (scratch) apertures. Gen5 shaders select
// between exactly these two values when they compose flat stack addresses, so the
// SRC_SHARED_BASE and SRC_PRIVATE_BASE operands return them as their high dword.
constexpr uint32_t kSharedApertureHigh  = 0x80000000u;
constexpr uint32_t kPrivateApertureHigh = 0x70000000u;

// Dword `shift` of an aperture base operand: the base is 4 GiB aligned, so the low dword,
// which is also what a 32-bit read returns, is zero.
[[nodiscard]] constexpr uint32_t ShaderApertureBaseDword(const ShaderOperand& op, int shift)
{
	if (shift != 1)
	{
		return 0u;
	}
	return op.register_id == 235 ? kSharedApertureHigh : kPrivateApertureHigh;
}

constexpr uint8_t kShaderColorExportModeUint16Abgr = 7u;
constexpr uint8_t kShaderColorExportNumberUint     = 4u;

[[nodiscard]] constexpr bool ShaderIsUint16MrtOutput(const ShaderPixelInputInfo* input, uint32_t target)
{
	return input != nullptr && target < 8u && input->target_output_mode[target] == kShaderColorExportModeUint16Abgr &&
	       input->target_output_number[target] == kShaderColorExportNumberUint && input->target_output_order[target] == 0u;
}

// GLSL.std.450 unpack of a COMPR color export pair, by SPI_SHADER_COL_FORMAT:
// 5 UNORM16_ABGR and 6 SNORM16_ABGR are normalized; 4 FP16_ABGR is half.
[[nodiscard]] constexpr const char* ShaderCompressedColorExportUnpack(uint8_t mode)
{
	return mode == 5u ? "UnpackUnorm2x16" : mode == 6u ? "UnpackSnorm2x16" : "UnpackHalf2x16";
}

// Function-local array backing ds_*_addtid_b32 spill slots in non-compute
// stages: indexed by (M0[15:0] + offset) >> 2 and private to each invocation.
constexpr uint32_t kDsAddtidSpillDwords = 1024u;

class Spirv;

enum class SccCheck
{
	None,
	NonZero,
	ExecNonZero,
	OverflowAdd,
	OverflowSub,
	CarryOut,
};

#define KYTY_RECOMPILER_ARGS                                                                                                               \
	[[maybe_unused]] uint32_t index, [[maybe_unused]] const ShaderCode &code, [[maybe_unused]] String8 *dst_source,                        \
	    [[maybe_unused]] Spirv *spirv, [[maybe_unused]] const char *const *param, [[maybe_unused]] SccCheck scc_check
#define KYTY_RECOMPILER_FUNC(f) bool f(KYTY_RECOMPILER_ARGS)

using inst_recompile_func_t = bool (*)(KYTY_RECOMPILER_ARGS);

enum class SpirvType
{
	Unknown,
	Float,
	Int,
	Uint
};

// Scalar loads at constant offsets from one SGPR base share one translation of
// that base (Spirv::FindGuestWalkGroups).
struct GuestWalkGroup
{
	int                   base_register = 0;     // the pair holding the 48-bit base
	bool                  buffer        = false; // the pair is words 0-1 of a V# (S_BUFFER_LOAD)
	uint64_t              first         = 0;     // lowest dword-aligned offset
	uint64_t              length        = 0;     // bytes from `first` through the farthest load's last byte
	std::vector<uint32_t> offsets;               // distinct offsets in ascending order
};

struct GuestWalkSite
{
	uint32_t group  = 0;
	uint32_t slot   = 0; // its offset's index in GuestWalkGroup::offsets
	uint32_t dwords = 0;
};

struct SpirvValue
{
	SpirvType type = SpirvType::Unknown;
	String8   value;
};

enum class PixelInterpolationMode
{
	Unused,
	PerspectiveCenter,
	PerspectiveCentroid,
	LinearCenter,
	LinearCentroid,
	Unsupported
};

struct PixelSystemInputField
{
	uint32_t               bit;
	uint32_t               width;
	PixelInterpolationMode mode;
};

class Spirv
{
public:
	Spirv()          = default;
	virtual ~Spirv() = default;
	KYTY_CLASS_DEFAULT_COPY(Spirv);

	[[nodiscard]] const ShaderCode& GetCode() const { return m_code; }
	ShaderCode&                     GetCode() { return m_code; }
	void                            SetCode(const ShaderCode& m_code) { this->m_code = m_code; }

	void GenerateSource();

	[[nodiscard]] const String8& GetSource() const { return m_source; }
	// Built by GenerateSource.
	[[nodiscard]] const ShaderControlFlowGraph& GetControlFlow() const { return m_control_flow; }
	[[nodiscard]] bool UsesNativeComputeWave() const;
	// Wave-width-independent compute program with no cross-lane or barrier ops:
	// masks live as per-lane {0, 0xffffffff} values instead of subgroup ballots.
	[[nodiscard]] bool UsesLanePrivateMasks() const;
	// Split wave64 (ShaderSpirvSplitWave.cpp): two or four host subgroups per guest wave on the native per-lane path.
	[[nodiscard]] bool UsesSplitComputeWave() const;
	// Split compute wave: a mask producer whose result each lane reads only
	// for itself, so its parts skip the wave-wide gather.
	[[nodiscard]] bool IsLaneLocalMaskResult(uint32_t index) const;
	[[nodiscard]] const ShaderLaneMaskPlan* LaneMaskPlan() const;
	// Split compute wave: pointwise mask algebra that gathers its own result
	// from the lane-local masks it combines.
	[[nodiscard]] bool IsLaneMaskGather(uint32_t index) const;
	// Lane-local fragment program: every mask is gathered over this invocation's quad only.
	[[nodiscard]] bool GathersMasksInQuad() const;
	// Split compute wave: the run of V_READLANE instructions that shares one exchange with the one at index, head
	// first; nullptr when it exchanges alone.
	[[nodiscard]] const std::vector<uint32_t>* SplitReadGroup(uint32_t index) const;
	// Split compute wave: the run of V_CMP instructions whose ballots share one exchange with the one at index,
	// tail last; nullptr when it exchanges alone.
	[[nodiscard]] const std::vector<uint32_t>* SplitBallotGroup(uint32_t index) const;
	[[nodiscard]] String8                      SplitBallotGroupVotes(const std::vector<uint32_t>& group);
	[[nodiscard]] String8                      SplitBallotGroupMask(const std::vector<uint32_t>& group, uint32_t index) const;
	[[nodiscard]] uint32_t                     SplitBallotGroupLimit() const;
	// Guest lanes per host subgroup of a split wave: 32 or 16.
	[[nodiscard]] uint32_t SplitWavePartLanes() const;
	// The SubgroupLocalInvocationId builtin. A split wave keeps the guest lane in %gl_SubgroupInvocationID.
	[[nodiscard]] String8 HostLaneVariable() const;
	[[nodiscard]] String8 SplitWaveTypes() const;
	[[nodiscard]] String8 SplitWaveVariables() const;
	[[nodiscard]] String8 SplitWaveProlog() const;
	[[nodiscard]] const ShaderSplitLdsOrder& SplitLdsOrder() const;
	// The instruction's text with the rendezvous that order its LDS access around it.
	[[nodiscard]] String8 SplitWaveDsOrder(uint32_t index, const String8& body) const;
	[[nodiscard]] String8 SplitWaveFunctions() const;
	void                  CheckSplitWaveCollectives(const String8& body) const;
	// An instruction one part may skip alone must not rendezvous with the others.
	void                  CheckSplitWavePartSkip(uint32_t index, const String8& body) const;
	void                  MarkStorageWrites(uint32_t annotations_end, uint32_t main_begin);
	[[nodiscard]] bool NativeComputeWaveLayoutIsValid() const;
	[[nodiscard]] bool EmitNativeComputeWaveProlog(String8* output) const;
	// Architectural EXEC/VCC and SGPR mask destinations always contain packed
	// words. Native templates' implicit EXEC loads use a separate lane view;
	// explicit numeric operand loads are marked until the strategy is resolved.
	[[nodiscard]] bool NativeWave32() const;
	[[nodiscard]] String8 NativeExecRefresh(const String8& tag) const;
	[[nodiscard]] static String8 NativeExecAllLanes();
	// Clears EXEC after an EXEC write when the wave already took a program exit edge (KeepsEndedWavesAtBarriers).
	[[nodiscard]] static String8 EndedWaveExecClear(const String8& tag);
	[[nodiscard]] String8 NativeQuadUniform(const String8& value, const String8& type, const String8& result) const;
	[[nodiscard]] String8 NativeMaskBallot(const String8& predicate, const String8& result) const;
	// A mask result only ever read one lane bit at a time by its owner: each invocation holds its own bit.
	[[nodiscard]] String8 NativeOwnBitMask(const String8& predicate, const String8& result) const;
	// Pixel: ballot of the wave's valid pixels under the launch EXEC, the non-helper invocations with EXEC set.
	// `result` is the v4uint ballot and `result`_valid this invocation's membership.
	[[nodiscard]] String8 NativeValidPixelBallot(const String8& result) const;
	[[nodiscard]] String8 ResolveMaskAccesses(const ShaderInstruction& instruction, uint32_t index, const String8& source) const;
	[[nodiscard]] bool EmitNativeMaskBit(const ShaderOperand& mask, const String8& result, String8* output) const;
	// A guest Wave64 pixel program admitted as a partially populated wave on a
	// host subgroup of at most 32 lanes: lane-indexed ops (row DPP, PERMLANE,
	// READLANE over the ghost half) run only inside proven neutral regions or
	// against proven-neutral sources.
	[[nodiscard]] bool UsesFragmentWaveTier() const;
	// A pixel program admitted as FragmentPartialWave: each host subgroup is a partially populated guest wave.
	[[nodiscard]] bool UsesFragmentPartialWave() const;
	// The whole-wave idempotent reductions of a pixel program admitted as FragmentPartialWave; empty otherwise.
	// Their network steps are not emitted and each read lowers to one subgroup reduction of the seed.
	[[nodiscard]] const ShaderLaneReductions& LaneReductions() const;
	// The mask proof of a pixel program, computed once.
	[[nodiscard]] const ShaderFragmentMaskFlow& FragmentMaskFlow() const;
	// A pixel program's EXEC write at index leaves every host invocation live: the proof says EXEC is full before the next instruction.
	[[nodiscard]] bool ExecFullAfter(uint32_t index) const;
	// True when all guest lanes in each dispatched compute wave start live without masking.
	[[nodiscard]] bool HasWholeComputeWavesAtEntry() const;
	// A guest S_BARRIER waits only for the waves still running; a host barrier waits for every
	// invocation of the workgroup. A compute wave that takes this program exit edge therefore
	// stays alive with EXEC empty and reaches the barriers its workgroup executes.
	[[nodiscard]] bool ExitEdgeKeepsWaveAtBarriers(const ShaderInstruction& inst) const;
	// True when some program exit edge keeps its wave alive: every EXEC write must then keep an ended wave empty.
	[[nodiscard]] bool KeepsEndedWavesAtBarriers() const;
	// True when an ended wave leaves the loop closed by the back edge at `latch_pc` at once: no S_BARRIER
	// lies between its header and that latch, so the wave has nothing left to meet there.
	[[nodiscard]] bool EndedWaveLeavesLoop(uint32_t latch_pc) const;
	// The loop header's OpLoopMerge and its branch into `body`, or to `merge` for a wave EndedWaveLeavesLoop lets go.
	[[nodiscard]] String8 LoopHeaderBranch(const String8& merge, const String8& cont, const String8& body, uint32_t latch_pc) const;
	// True when instruction `index` writes only VGPRs whose inactive lanes can never be observed.
	[[nodiscard]] bool SkipDestinationExecGuard(uint32_t index) const;
	// A fused vertex program run by the graphics pipeline: every lane of a host subgroup is a live vertex.
	[[nodiscard]] bool HasFusedVertexLanes() const { return m_vs_input_info != nullptr && m_vs_input_info->gs_prolog && !UsesGeometryCompute(); }
	// ds_*_addtid_b32: a per-lane LDS slot at M0[15:0] + offset + TID*4.
	// Compute lowers it onto the shared %lds array; other stages carry it in
	// a function-local spill array since only the writing lane can observe it.
	[[nodiscard]] bool UsesDsAddtid() const;
	[[nodiscard]] bool UsesDsAddtidLds() const;
	// Compute with a per-lane scratch array (ShaderSpirvLaneScratch.cpp).
	[[nodiscard]] bool UsesLaneScratch() const;
	[[nodiscard]] bool UsesGeometryCompute() const { return m_geometry_compute_info != nullptr; }
	void SetGeometryComputeInfo(const ShaderGeometryComputeInfo* info) { m_geometry_compute_info = info; }
	// A guest pixel program emitted as a split Wave64 compute module: inputs are
	// read from the captured per-lane record and results are written to a lane
	// output buffer. The guest stage stays Pixel for classification.
	[[nodiscard]] bool UsesFragmentCompute() const { return m_fragment_compute_info != nullptr; }
	void SetFragmentComputeInfo(const ShaderFragmentComputeInfo* info) { m_fragment_compute_info = info; }
	[[nodiscard]] const ShaderFragmentComputeInfo* GetFragmentComputeInfo() const { return m_fragment_compute_info; }
	[[nodiscard]] ShaderType HostType() const { return UsesFragmentCompute() ? ShaderType::Compute : m_code.GetType(); }
	[[nodiscard]] bool EmitGeometryProlog(String8* output) const;
	[[nodiscard]] bool EmitGeometryExport(const ShaderInstruction& instruction, uint32_t index, String8* output) const;
	[[nodiscard]] bool EmitGeometryAlloc(uint32_t index, String8* output) const;
	// " tex=...": the resolved T#/S# indices and the bound textures of an image instruction, for a refusal report.
	[[nodiscard]] String8 ImageBindingSummary(const ShaderInstruction& inst) const;
	[[nodiscard]] String8 ExportBindingSummary(const ShaderInstruction& inst) const;
	// Emits a per-lane instruction whose SDWA destination selects one byte or word of its VGPR
	// (ShaderSdwaPartialDestinationSupported): the whole-dword result, then the merge into the prior bits.
	[[nodiscard]] bool EmitSdwaPartialDestinationInstruction(const struct RecompilerFunc* func, const ShaderInstruction& instruction,
	                                                     uint32_t index, String8* output);
	// Emits a VOP1/VOP2 instruction whose DPP ROW_MASK or BANK_MASK disables lanes: the emitter's result, then the
	// prior value restored in every lane of a disabled row or bank. Requires a known guest lane (UsesNativeComputeWave).
	[[nodiscard]] bool EmitDppMaskedDestinationInstruction(const struct RecompilerFunc* func, const ShaderInstruction& instruction,
	                                                   uint32_t index, String8* output);
	// True while EmitDppMaskedDestinationInstruction runs the emitter: the DPP source lowering may ignore the masks.
	[[nodiscard]] bool DppWriteMaskApplied() const { return m_dpp_write_mask_applied; }
	// A D16 image read: the whole-width emitter's components, packed by pairs into half-float VGPRs. The
	// registers it wrote above those keep their prior value.
	[[nodiscard]] bool EmitImageReadHalves(const RecompilerFunc* func, uint32_t index, String8* output);
	[[nodiscard]] String8 EmitMetadataLoad(int row, int field, const String8& id) const;
	// Writes the metadata of each assembled V# the instruction consumes into its
	// descriptor SGPRs (see ShaderAssembledDescriptor).
	[[nodiscard]] String8 MaterializeAssembledDescriptors(const ShaderInstruction& inst, String8* restore = nullptr) const;
	// Keeps the record index of each heap read and writes the metadata of the
	// texture its record binds into its T# SGPRs (see ShaderHeapTexture).
	[[nodiscard]] String8 MaterializeHeapTextures(const ShaderInstruction& inst) const;
	[[nodiscard]] String8 HeapRecordVariables() const;
	[[nodiscard]] String8 EmitMetadataStore(int row, int field, const String8& reg) const;
	[[nodiscard]] String8 EmitThreadLimitLoad(uint32_t axis, const String8& id) const;
	[[nodiscard]] bool    UsesGuestDeviceAddress() const;
	[[nodiscard]] bool    UsesGuestDeviceStore() const;
	// Guest device addressing or storage buffers read by device address.
	[[nodiscard]] bool    UsesPhysicalStorageBuffer() const;
	[[nodiscard]] static String8 GuestDeviceAddressAnnotations();
	[[nodiscard]] String8 GuestDeviceAddressTypes(bool ulong_declared) const;
	[[nodiscard]] String8 GuestDeviceAddressFunction() const;
	[[nodiscard]] String8 GuestDeviceStoreFunction() const;
	[[nodiscard]] String8 GuestDeviceRangeFunction() const;
	static constexpr uint32_t kNoGuestWalkSite = 0xffffffffu;
	// `coherent`: a GLC/DLC load that must reread memory other invocations write.
	// `guest_walk_site`: the load's instruction index, for a load that may translate through its walk group.
	[[nodiscard]] bool    EmitGuestLoad(const String8& lo, const String8& hi, int dwords, const String8& prefix, String8* output,
	                                    bool coherent = false, uint32_t guest_walk_site = kNoGuestWalkSite) const;
	[[nodiscard]] bool    EmitGuestLoad64Aligned(const String8& lo, const String8& hi, int dwords, const String8& prefix, String8* output) const;
	// Groups scalar loads by base when their walks exceed the driver's budget, and folds the rest.
	void                  PlanGuestWalks();
	// Address walks the scalar loads outside walk groups inline.
	[[nodiscard]] uint32_t GuestScalarWalks() const;
	void                  FindGuestWalkGroups();
	[[nodiscard]] String8 GuestWalkGroupTypes() const;
	[[nodiscard]] String8 GuestWalkGroupVariables() const;
	[[nodiscard]] String8 GuestWalkEntryDefs() const;
	// Retranslates each group whose base the text emitted since `emitted_from` stores.
	void                  AppendGuestWalkDefs(uint32_t index, uint32_t emitted_from);
	[[nodiscard]] const GuestWalkSite* GuestWalkSiteAt(uint32_t index, int dwords) const;
	[[nodiscard]] String8 GuestWalkSiteDevices(const GuestWalkSite& site, int dwords, const String8& prefix) const;
	[[nodiscard]] String8 WrapVertexScalarBufferProbe(const ShaderInstruction& inst, uint32_t index,
	                                                 uint32_t site, const String8& original);
	[[nodiscard]] String8 EmitNativeThreadLimitExec() const;
	[[nodiscard]] String8 EmitGdsCounterPointer(uint16_t byte_offset, const String8& prefix) const;
	[[nodiscard]] bool           CanLoadPackedHalfForExport(int export_index, ShaderOperand op) const;
	[[nodiscard]] String8        FragmentTransportAnnotations() const;
	[[nodiscard]] String8        FragmentTransportTypes() const;
	[[nodiscard]] String8        FragmentTransportVariables() const;
	// Attribute words the captured lane record holds for this program.
	[[nodiscard]] const FragmentTransport::LanePacking& FragmentLanePacking() const;
	[[nodiscard]] String8        FragmentLocalVariables() const;
	void                         FindFragmentConstants();
	[[nodiscard]] String8        FragmentProlog() const;
	[[nodiscard]] String8        FragmentEpilog(uint32_t index) const;
	[[nodiscard]] bool EmitFragmentInterpolation(const ShaderInstruction& instruction, const String8& exec, const String8& tag,
	                                             String8* output) const;
	[[nodiscard]] bool EmitFragmentExport(const ShaderInstruction& instruction, uint32_t index, const String8& exec, const String8& tag,
	                                      String8* output);
	[[nodiscard]] bool EmitFragmentInstruction(const ShaderInstruction& instruction, uint32_t index, String8* output);
	[[nodiscard]] bool UsesVertexClipProbe() const
	{
		return m_code.GetType() == ShaderType::Vertex && m_vs_input_info != nullptr && m_vs_input_info->clip_probe.enabled;
	}
	[[nodiscard]] bool UsesPixelInput0Probe() const
	{
		return m_code.GetType() == ShaderType::Pixel && m_ps_input_info != nullptr && m_ps_input_info->input0_probe.enabled &&
		       (m_ps_input_info->input0_probe.kind == ShaderPixelProbeKind::Input0 ||
		        m_ps_input_info->input0_probe.kind == ShaderPixelProbeKind::None);
	}
	[[nodiscard]] bool UsesPixelSampleProbe() const
	{
		return m_code.GetType() == ShaderType::Pixel && m_ps_input_info != nullptr && m_ps_input_info->input0_probe.enabled &&
		       m_ps_input_info->input0_probe.kind == ShaderPixelProbeKind::SampleResult;
	}
	[[nodiscard]] bool UsesSparsePixelSampleProbe() const
	{
		return UsesPixelSampleProbe() && m_ps_input_info->input0_probe.sparse_subgroup;
	}
	[[nodiscard]] bool UsesPixelMrtProbe() const
	{
		return m_code.GetType() == ShaderType::Pixel && m_ps_input_info != nullptr && m_ps_input_info->input0_probe.enabled &&
		       m_ps_input_info->input0_probe.kind == ShaderPixelProbeKind::FinalMrtResult;
	}
	[[nodiscard]] bool UsesGraphicsProbeStorage() const
	{
		return UsesVertexClipProbe() || UsesPixelInput0Probe() || UsesPixelSampleProbe() || UsesPixelMrtProbe();
	}
	[[nodiscard]] bool UsesVertexLayerExport() const
	{
		if (m_code.GetType() != ShaderType::Vertex || m_vs_input_info == nullptr ||
		    m_vs_input_info->position1_usage != ShaderVertexPosition1Usage::RenderTargetLayer)
		{
			return false;
		}
		for (const auto& inst: m_code.GetInstructions())
		{
			if (inst.type == ShaderInstructionType::Exp &&
			    (inst.format == ShaderInstructionFormat::Pos1OffOffVsrc0Off ||
			     inst.format == ShaderInstructionFormat::Pos1Vsrc0Vsrc1Vsrc2Vsrc3 ||
			     inst.format == ShaderInstructionFormat::Pos1Vsrc0Vsrc1Vsrc2Vsrc3Done))
			{
				return true;
			}
		}
		return false;
	}
	[[nodiscard]] uint32_t VertexClipDistanceCount() const
	{
		if (m_code.GetType() != ShaderType::Vertex || m_vs_input_info == nullptr)
		{
			return 0u;
		}
		const uint32_t count = m_vs_input_info->position1_usage == ShaderVertexPosition1Usage::ClipDistance0
		                           ? 1u
		                           : (m_vs_input_info->position1_usage == ShaderVertexPosition1Usage::ClipDistances4 ? 4u : 0u);
		if (count == 0u)
		{
			return 0u;
		}
		for (const auto& inst: m_code.GetInstructions())
		{
			if (inst.type == ShaderInstructionType::Exp &&
			    (inst.format == ShaderInstructionFormat::Pos1Vsrc0OffOffOff ||
			     inst.format == ShaderInstructionFormat::Pos1Vsrc0OffOffOffDone ||
			     inst.format == ShaderInstructionFormat::Pos1Vsrc0Vsrc1Vsrc2Vsrc3 ||
			     inst.format == ShaderInstructionFormat::Pos1Vsrc0Vsrc1Vsrc2Vsrc3Done))
			{
				return count;
			}
		}
		return 0u;
	}
	[[nodiscard]] bool UsesVertexClipDistance0Export() const { return VertexClipDistanceCount() > 0u; }
	[[nodiscard]] uint32_t GetGraphicsProbeDescriptorSet() const;

	void                                       SetVsInputInfo(const ShaderVertexInputInfo* input_info) { m_vs_input_info = input_info; }
	[[nodiscard]] const ShaderVertexInputInfo* GetVsInputInfo() const { return m_vs_input_info; }

	void                                        SetCsInputInfo(const ShaderComputeInputInfo* input_info) { m_cs_input_info = input_info; }
	[[nodiscard]] const ShaderComputeInputInfo* GetCsInputInfo() const { return m_cs_input_info; }
	// The native-equivalent layout precedes these instructions with a workgroup barrier.
	[[nodiscard]] bool HasLdsOrderBarriers() const { return m_cs_input_info != nullptr && !m_cs_input_info->lds_order_barriers.empty(); }

	void                                      SetPsInputInfo(const ShaderPixelInputInfo* input_info) { m_ps_input_info = input_info; }
	[[nodiscard]] const ShaderPixelInputInfo* GetPsInputInfo() const { return m_ps_input_info; }
	// Effective MODE controls of the translated stage: the initial RSRC1 controls of a
	// graphics stage, or the recorded launch controls of a compute program. Unknown
	// compute controls keep the emitters' long-standing assumption (no DX10 clamp, no
	// IEEE mode, single-precision denormals flushed); the half-precision emitters refuse
	// that case themselves.
	struct FloatModeControls
	{
		uint8_t float_mode = 0;
		bool    dx10_clamp = false;
		bool    ieee_mode  = false;
	};
	[[nodiscard]] FloatModeControls GetFloatModeControls() const
	{
		FloatModeControls controls {};
		switch (m_code.GetType())
		{
			case ShaderType::Vertex:
				if (m_vs_input_info != nullptr)
				{
					controls = {m_vs_input_info->float_mode, m_vs_input_info->dx10_clamp, m_vs_input_info->ieee_mode};
				}
				break;
			case ShaderType::Pixel:
				if (m_ps_input_info != nullptr)
				{
					controls = {m_ps_input_info->float_mode, m_ps_input_info->dx10_clamp, m_ps_input_info->ieee_mode};
				}
				break;
			case ShaderType::Compute:
				if (m_cs_input_info != nullptr && m_cs_input_info->fp_mode_known)
				{
					controls = {m_cs_input_info->float_mode, m_cs_input_info->dx10_clamp, m_cs_input_info->ieee_mode};
				}
				break;
			default: break;
		}
		return controls;
	}
	[[nodiscard]] bool IsDx10ClampEnabled() const { return GetFloatModeControls().dx10_clamp; }
	[[nodiscard]] bool IsIeeeModeEnabled() const { return GetFloatModeControls().ieee_mode; }
	// MODE.FP_DENORM single-precision field (bits 5:4): bit 5 clear flushes output denormals.
	[[nodiscard]] bool Float32InputDenormalsFlushed() const { return (GetFloatModeControls().float_mode & 0x10u) == 0u; }
	[[nodiscard]] bool Float32OutputDenormalsFlushed() const { return (GetFloatModeControls().float_mode & 0x20u) == 0u; }
	// MODE.FP_DENORM double/half field (bits 7:6): bit 7 clear flushes output denormals.
	[[nodiscard]] bool Float64Float16OutputDenormalsFlushed() const { return (GetFloatModeControls().float_mode & 0x80u) == 0u; }

	[[nodiscard]] bool EmitPixelRgbaProbe(String8* dst_source, uint32_t index, const String8& value_id,
	                                      const char* symbol_prefix, bool include_frag_coord = false) const;

	[[nodiscard]] const ShaderBindResources* GetBindInfo() const { return m_bind; }
	//[[nodiscard]] const ShaderBindParameters& GetBindParams() const { return m_bind_params; }

	void                  AddConstantUint(uint32_t u);
	void                  AddLaneScratchConstants();
	void                  AddConstantInt(int i);
	void                  AddConstantFloat(float f);
	void                  AddConstant(ShaderOperand op);
	[[nodiscard]] String8 GetConstantUint(uint32_t u) const;
	[[nodiscard]] String8 GetConstantInt(int i) const;
	[[nodiscard]] String8 GetConstantFloat(float f) const;
	[[nodiscard]] String8 GetConstant(ShaderOperand op) const;
	void                  AddNonUniformDecoration(const String8& id) const { m_nonuniform_ids.Add(id); }
	[[nodiscard]] const Vector<String8>& GetNonUniformDecorations() const { return m_nonuniform_ids; }

	[[nodiscard]] bool SetMappedIndex(int64_t offset, int buffer, int field)
	{
		if (offset < 0 || offset >= SHADER_GEN5_EUD_MAX_DWORDS || buffer < 0 || field < 0 || field >= 4)
		{
			return false;
		}
		// Overlapping descriptor rows retain the last resource in binding order.
		m_extended_mapping[static_cast<int>(offset)] = {buffer, field};
		return true;
	}

	[[nodiscard]] bool GetMappedIndex(int offset, int* buffer, int* field) const
	{
		EXIT_IF(buffer == nullptr || field == nullptr);
		if (offset < 0 || offset >= SHADER_GEN5_EUD_MAX_DWORDS)
		{
			return false;
		}
		const auto mapped = m_extended_mapping.find(offset);
		if (mapped == m_extended_mapping.end())
		{
			return false;
		}
		*buffer = mapped->second[0];
		*field  = mapped->second[1];
		return true;
	}

	// Table dword that the first destination register (dst_register) of the
	// PC-keyed descriptor S_LOAD at instruction_pc reads; a record may cover only
	// a later block of the load. False when that load has no mapping.
	[[nodiscard]] bool GetDynamicSLoadOffset(uint32_t instruction_pc, int dst_register, int* offset_dw) const
	{
		EXIT_IF(offset_dw == nullptr);
		if (m_bind == nullptr)
		{
			return false;
		}
		bool found = false;
		for (uint32_t mapping = 0; mapping < m_bind->dynamic_sloads.records.Size(); ++mapping)
		{
			const auto& record = m_bind->dynamic_sloads.records.At(mapping);
			const int   first  = record.offset_dw - (record.destination_register - dst_register);
			if (record.instruction_pc == instruction_pc && !record.guest_load && (!found || first < *offset_dw))
			{
				*offset_dw = first;
				found      = true;
			}
		}
		return found;
	}

	[[nodiscard]] bool GetDynamicSLoadMappedIndex(uint32_t instruction_pc, int offset, int* buffer, int* field) const
	{
		EXIT_IF(buffer == nullptr || field == nullptr);
		if (m_bind == nullptr || offset < 0)
		{
			return false;
		}
		const auto& dynamic_sloads = m_bind->dynamic_sloads;
		for (uint32_t mapping = 0; mapping < dynamic_sloads.records.Size(); ++mapping)
		{
			const auto& record = dynamic_sloads.records.At(mapping);
			if (record.instruction_pc != instruction_pc || record.guest_load)
			{
				continue;
			}
			const int first_dword = record.offset_dw;
			if (offset < first_dword || offset >= first_dword + record.dword_count)
			{
				continue;
			}
			GetDynamicSLoadRecordField(record, offset - first_dword, buffer, field);
			return true;
		}
		return false;
	}

	// Metadata row and field holding one dword of a mapped load's resource.
	void GetDynamicSLoadRecordField(const ShaderDynamicSLoadMapping& record, int word, int* buffer, int* field) const
	{
		const int resource_index = record.resource_index;
		const int resource_field = record.resource_field_offset + word;
		switch (record.kind)
		{
			case ShaderDynamicSLoadResourceKind::StorageBuffer:
				if (resource_index < 0 || resource_index >= m_bind->storage_buffers.buffers_num) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: resource_index < 0 || resource_index >= m_bind->storage_buffers.buffers_num condition ignored (continuing)\n"); }
				*buffer = resource_index;
				*field  = resource_field;
				break;
			case ShaderDynamicSLoadResourceKind::Texture:
				if (resource_index < 0 || resource_index >= m_bind->textures2D.textures_num || resource_field >= 8) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: resource_index < 0 || resource_index >= m_bind->textures2D.textures_num || resource_field >= 8 condition ignored (continuing)\n"); }
				*buffer = m_bind->storage_buffers.buffers_num + resource_index * 2 + resource_field / 4;
				*field  = resource_field % 4;
				break;
			case ShaderDynamicSLoadResourceKind::Sampler:
				if (resource_index < 0 || resource_index >= m_bind->samplers.samplers_num) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: resource_index < 0 || resource_index >= m_bind->samplers.samplers_num condition ignored (continuing)\n"); }
				*buffer = m_bind->storage_buffers.buffers_num + m_bind->textures2D.textures_num * 2 + resource_index;
				*field  = resource_field;
				break;
		}
	}

private:
	// Block dispatcher state (sorted guest block start PCs).
	std::vector<uint32_t> m_block_starts;
	bool                  m_block_terminated = false;
	bool                  m_dpp_write_mask_applied = false;
	// Multi-dword guest loads walk their first and next page in one loop (see EmitGuestLoad).
	bool                  m_guest_walk_fold = false;
	std::vector<GuestWalkGroup> m_guest_walk_groups;
	std::vector<GuestWalkSite>  m_guest_walk_sites; // by instruction index; group == groups.size() when none

	struct Variable
	{
		ShaderOperand op;
	};

	struct Constant
	{
		SpirvType      type     = SpirvType::Unknown;
		ShaderConstant constant = {0};
		String8        type_str;
		String8        value_str;
		String8        literal_str;
		String8        id;
	};

	void AddConstant(SpirvType type, ShaderConstant constant);
	void AddVariable(ShaderOperand op);
	void AddVariable(ShaderOperandType type, int register_id, int size);

	void WriteHeader();
	void WriteDebug();
	void WriteAnnotations();
	void WriteTypes();
	void WriteConstants();
	void WriteGlobalVariables();
	void WriteMainProlog();
	void WriteLocalVariables();
	void WriteCustomPixelInterface(Core::StringList8* variables) const;
	void WriteCustomPixelAnnotations(Core::StringList8* annotations) const;
	void WriteCustomPixelVariables(Core::StringList8* variables) const;
	void WriteCustomPixelProlog();
	void WritePixelPositionProlog();
	void WritePixelFrontFaceProlog();
	void WritePixelAncillaryProlog();
	void WriteInstructions();
	void WriteMainEpilog();
	void WriteFunctions();
	void WriteLabel(int index);

	void FindConstants();
	void FindVariables();
	bool ResolvePixelInterpolationModes();
	[[nodiscard]] PixelInterpolationMode GetPixelInterpolationMode(uint32_t input) const;

	void ModifyCode();

	void DetectFetch();

	String8                       m_source;
	ShaderCode                    m_code;
	// A guest join PC shared by several instructions materializes the same
	// sc_join block once per WriteLabel call. Emitting the label a second time
	// creates a duplicate SPIR-V Id that drivers reject during module creation.
	// Emit each sc_join name once; later
	// writers keep their guest body labels, which are reachable only through
	// the already-emitted join (discard tails are dead code after the first
	// OpKill anyway).
	std::set<std::string>         m_emitted_sc_joins;
	ShaderControlFlowGraph        m_control_flow;
	Vector<Constant>              m_constants;
	Vector<Variable>              m_variables;
	const ShaderVertexInputInfo*  m_vs_input_info = nullptr;
	const ShaderComputeInputInfo* m_cs_input_info = nullptr;
	const ShaderPixelInputInfo*   m_ps_input_info = nullptr;
	const ShaderGeometryComputeInfo* m_geometry_compute_info = nullptr;
	const ShaderFragmentComputeInfo* m_fragment_compute_info = nullptr;
	mutable FragmentTransport::LanePacking m_fragment_lane_packing {};
	mutable bool                  m_fragment_lane_packing_valid = false;
	mutable int                   m_native_wave_tier = -1;
	mutable bool                  m_lane_reductions_ready = false;
	mutable ShaderLaneReductions m_lane_reductions;
	mutable bool                  m_fragment_mask_flow_ready = false;
	mutable ShaderFragmentMaskFlow m_fragment_mask_flow;
	mutable bool                  m_vertex_exec_full_ready = false;
	mutable std::vector<bool>     m_vertex_exec_full;
	mutable int                   m_keeps_ended_waves = -1;
	mutable bool                  m_dead_vgpr_guards_ready = false;
	mutable std::vector<bool>     m_dead_vgpr_guards;
	mutable bool                  m_lane_mask_plan_ready = false;
	mutable ShaderLaneMaskPlan    m_lane_mask_plan;
	mutable bool                  m_split_lds_order_ready = false;
	mutable ShaderSplitLdsOrder   m_split_lds_order;
	mutable bool                  m_split_read_groups_ready = false;
	mutable std::vector<uint32_t> m_split_read_group_of;
	mutable std::vector<std::vector<uint32_t>> m_split_read_groups;
	mutable bool                  m_split_ballot_groups_ready = false;
	mutable std::vector<uint32_t> m_split_ballot_group_of;
	mutable std::vector<std::vector<uint32_t>> m_split_ballot_groups;
	const ShaderBindResources*    m_bind          = nullptr;
	mutable Vector<String8>       m_nonuniform_ids;
	PixelInterpolationMode        m_pixel_interpolation[32] {};
	// ShaderBindParameters          m_bind_params;

	// Extended user data is addressed relative to SGPR 16. Sparse descriptor
	// fields avoid coupling translation to the snapshot's bounded dword count.
	std::unordered_map<int, std::array<int, 2>> m_extended_mapping;
};

// NOLINTNEXTLINE(clang-analyzer-optin.performance.Padding)
struct RecompilerFunc
{
	inst_recompile_func_t           func      = nullptr;
	ShaderInstructionType           type      = ShaderInstructionType::Unknown;
	ShaderInstructionFormat::Format format    = ShaderInstructionFormat::Unknown;
	const char*                     param[4]  = {nullptr, nullptr, nullptr, nullptr};
	SccCheck                        scc_check = SccCheck::None;
};

KYTY_RECOMPILER_FUNC(Recompile_S_Bfe_I64_Sdst2Ssrc02Ssrc1);

bool operand_is_constant(ShaderOperand op);
bool operand_is_variable(ShaderOperand op);
bool operand_covers_vgpr(ShaderOperand op, int reg);
bool instruction_writes_vgpr(const ShaderInstruction& inst, int reg);
bool FragmentTapSelection(const ShaderCode& code, const ShaderFragmentTapConfig& config, uint32_t* pc, int* first_register,
                          uint32_t* instruction_index = nullptr);
bool FragmentTapQueryLodSelection(const ShaderCode& code, const ShaderFragmentTapConfig& config, uint32_t instruction_index);
String8 packed_half_shadow_to_str(ShaderOperand op);
SpirvValue operand_variable_to_str(ShaderOperand op);
SpirvValue operand_variable_to_str(ShaderOperand op, int shift);
// Read-only numeric pointer: protects packed EXEC words from lane adaptation.
SpirvValue operand_numeric_variable_to_str(ShaderOperand op, int shift = -1);
SpirvValue buffer_index_variable_to_str(const ShaderInstruction& inst);
SpirvValue mimg_address_to_str(const ShaderInstruction& inst, int address);
bool operand_is_exec(ShaderOperand op);
bool operand_load_int(Spirv* spirv, ShaderOperand op, const String8& result_id, const String8& index, String8* load);
bool operand_load_uint(Spirv* spirv, ShaderOperand op, const String8& result_id, const String8& index, String8* load, int shift = -1);
bool operand_load_float(Spirv* spirv, ShaderOperand op, const String8& result_id, const String8& index, String8* load);
uint64_t operand_f64_constant_bits(const ShaderOperand& op);
// One word (shift 0 low, 1 high) of a 64-bit float source, with its constant expansion and sign modifiers applied.
bool operand_load_f64_word(Spirv* spirv, const ShaderOperand& op, const String8& result_id, const String8& index, String8* load, int shift);
// One word of a signed 64-bit integer source; a literal is sign extended.
bool operand_load_i64_word(Spirv* spirv, const ShaderOperand& op, const String8& result_id, const String8& index, String8* load, int shift);
String8 get_scc_check(SccCheck scc_check, int dst_num);
bool UsesArrayed2dImages(const ShaderBindResources* bind, ShaderTextureUsage usage);
bool UsesUnsignedIntegerImages(const ShaderBindResources* bind);
int ResolveStorageTextureArrayIndex(const ShaderCode& code, uint32_t instruction_index,
                                   const ShaderBindResources& bind, int user_data_register_base);
bool UsesMixedSampledImageNumericTypes(const ShaderBindResources* bind);
// Whether the image read at index returns floats in its registers; integer texels have no D16 layout here yet.
// False when the read mixes numeric types with no descriptor to tell which one it fetches.
bool ImageReadNumericKnown(const ShaderCode& code, uint32_t index, const Spirv* spirv, bool* returns_float);
bool UsesFormatlessStorageImages(const ShaderCode& code, const ShaderBindResources* bind);
bool UsesExtendedStorageImageFormats(const ShaderCode& code, const ShaderBindResources* bind);
// The aliased views WriteHeader declares over the storage binding, in view order.
Vector<ShaderStorageImageView> ShaderStorageImageViews(const ShaderCode& code, const ShaderBindResources* bind);
// The view through which the writable descriptor of an image instruction is accessed.
bool ResolveStorageImageView(const ShaderCode& code, uint32_t index, const ShaderBindResources& bind, int user_data_register_base,
                             ShaderStorageImageView* view);
bool IsImageInstruction(const ShaderInstruction& inst);
// Loads the array layer of a sampled image instruction into %result; a cube face id becomes its 2D-array layer.
String8 EmitSampledImageLayerLoad(const Spirv* spirv, const ShaderInstruction& inst, const String8& result, const String8& source);
bool IsSampledImageInstruction(const ShaderInstruction& inst);
bool IsStorageImageInstruction(const ShaderInstruction& inst);
bool SupportsArrayed2dImageInstruction(const ShaderInstruction& inst);
String8 GuardImageDestinationStores(const String8& source, const ShaderInstruction& inst, uint32_t index);
String8 GuardVectorLoadDestinations(const String8& source, const ShaderInstruction& inst, uint32_t index);
bool EmitZeroImageRead(const ShaderInstruction& inst, const Spirv* spirv, String8* dst_source);
bool EmitZeroScalarLoad(const ShaderInstruction& inst, const Spirv* spirv, String8* dst_source);
// Bindless descriptor heap SPIR-V helpers (ShaderSpirvBindless.cpp).
bool    SpirvBindlessUsesDepthCompare(const ShaderCode& code, const ShaderBindResources* bind);
bool    SpirvBindlessUsesStorageWrite(const ShaderCode& code, const ShaderBindResources* bind);
void    SpirvBindlessAppendHeaderVars(const ShaderCode& code, const ShaderBindResources* bind, Core::StringList8* vars);
String8 SpirvBindlessAnnotations(const ShaderCode& code, const ShaderBindResources* bind);
String8 SpirvBindlessTypes(const ShaderCode& code, const ShaderBindResources* bind);
void    SpirvBindlessAppendGlobalVars(const ShaderCode& code, const ShaderBindResources* bind, Core::StringList8* vars);
String8 SpirvBindlessLocalVariables(const ShaderBindResources* bind);
String8 SpirvBindlessPrologInit(const ShaderBindResources* bind, const Spirv* spirv);
String8 SpirvBindlessMaterializeLoad(const ShaderInstruction& inst, uint32_t index, const Spirv* spirv);
bool    SpirvBindlessEmitImageInstruction(const ShaderCode& code, uint32_t index, Spirv* spirv, String8* dst_source);
bool IsStaticScalarSpillWrite(const ShaderInstruction& inst, int* register_id, int* lane);
bool IsStaticScalarSpillRead(const ShaderInstruction& inst, int* register_id, int* lane);
String8 ScalarSpillSlotName(int register_id, int lane);
bool HasLiveScalarSpill(const ShaderCode& code, uint32_t instruction_index, int register_id, int lane);
bool HasInvalidatedScalarSpill(const ShaderCode& code, uint32_t instruction_index, int register_id, int lane);
bool HasFutureScalarSpillRead(const ShaderCode& code, uint32_t instruction_index, int register_id, int lane);
bool IsScalarSpillStore(const ShaderCode& code, uint32_t instruction_index, int register_id, int lane);
bool UsesNativeLaneExchange(const ShaderCode& code);
// M0-relative moves lower to a named register only when M0 is a proven literal
// in the same basic block. Returns the literal through m0 on success.
bool MovrelProvenLiteralM0(const ShaderCode& code, uint32_t index, uint32_t* m0);
// VGPRs the lowering of the M0-relative read at `index` (V_MOVRELS, V_MOVRELSD)
// loads: the resolved register for a proven-literal M0, else every register
// its select chain may pick.
Vector<int> ShaderMovrelReadVgprs(const ShaderCode& code, uint32_t index);
// Scalar dword units: s0..s105, then 106 = vcc_lo, 107 = vcc_hi, 108 = m0.
// True when writing `op` changes `unit`.
bool ScalarOperandWritesUnit(const ShaderOperand& op, int unit);
// The instruction that runs immediately before `index` on every path: the
// fallthrough predecessor, or the only forward branch into a label that cannot
// be reached by falling through.
bool ScalarUniquePredecessor(const ShaderCode& code, uint32_t index, uint32_t* prev);
// An S_BUFFER_LOAD whose descriptor is built on every path by
// s_getpc_b64 s[b:b+1]; s_add_u32 s[b], K, s[b]; s_addc_u32 s[b+1], 0, s[b+1]
// and a literal s_mov_b32 s[b+2], N. The base lies `offset` bytes past the
// program base, low two bits cleared as SMEM addresses it; N is `records`.
struct ProgramRelativeScalarDescriptor
{
	uint32_t offset  = 0;
	uint32_t records = 0;
};
bool ShaderProgramRelativeScalarDescriptor(const ShaderCode& code, uint32_t index, ProgramRelativeScalarDescriptor* out);
// Gen5 BUFFER_LOAD_FORMAT and BUFFER_STORE_FORMAT lower through shared
// functions that decode or encode the V#'s format; `bound_buffers` adds the
// storage-buffer element reader and, for stores, the element writer.
bool    SpirvUsesGen5BufferFormats(const ShaderCode& code);
bool    SpirvUsesGen5BufferFormatStores(const ShaderCode& code);
// A Gen5 TBUFFER load the raw 32-bit float emitters serve: a 32-bit float
// format with at least as many channels as the load reads.
bool    SpirvGen5TBufferLoadIsRawFloat(const ShaderInstruction& inst);
// A Gen5 TBUFFER load of any other buffer format, decoded by the shared format
// functions with the instruction's format and identity DST_SEL.
bool    SpirvGen5TBufferLoadDecodes(const ShaderInstruction& inst);
// DST_SEL X, Y, Z, W in desc3[11:0]: TBUFFER loads ignore the V#'s selects
// (RDNA2 ISA 8.1.4, table 31).
constexpr uint32_t kSpirvIdentityDstSel = 4u | (5u << 3u) | (6u << 6u) | (7u << 9u);
void    SpirvAddGen5BufferFormatConstants(Spirv* spirv);
// Declares the format table the format functions read; it follows the constants.
String8 SpirvGen5BufferFormatTable(const Spirv& spirv);
String8 SpirvGen5BufferFormatFunctions(const Spirv& spirv, const ShaderCode& code, bool bound_buffers);
// gen5_guest_store_words, for stores through guest device addressing.
String8 SpirvGen5GuestStoreWords(const Spirv& spirv);
extern const uint32_t SPIRV_DEVICE_MEMORY_ACQ_REL;
extern const uint32_t SPIRV_WORKGROUP_MEMORY_ACQ_REL;
extern const uint32_t SPIRV_WORKGROUP_STORE_BARRIER_MEMORY;
// True when a compute barrier must also order storage: the shader writes a storage buffer or image.
bool                  ShaderCodeWritesStorage(const ShaderCode& code);
const RecompilerFunc* RecompFunc(ShaderInstructionType type, ShaderInstructionFormat::Format format);
// Every constant the ds_swizzle_b32 lane formula for this offset names.
std::array<uint32_t, 8> ShaderDsSwizzleConstants(uint16_t offset);

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED

#endif /* EMULATOR_SRC_GRAPHICS_SHADERSPIRVINTERNAL_H_ */
