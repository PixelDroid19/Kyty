#include "Kyty/UnitTest.h"

#include "Emulator/Config.h"
#include "Emulator/ConfigSource.h"
#include "Emulator/Graphics/GraphicsGeState.h"
#include "Emulator/Graphics/Shader.h"
#include "Emulator/Graphics/ShaderComputeWaveVulkan.h"
#include "Emulator/Graphics/ShaderNggFront.h"
#include "Emulator/Graphics/ShaderSpirv.h"
#include "NggPassthroughFixture.h"
#include "../../../emulator/src/Graphics/ShaderSpirvToolchain.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>

UT_BEGIN(EmulatorNggFront);

using namespace Libs::Graphics;

namespace {

using namespace NggFixture;

// GE_STAGES words as decoded by GraphicsDecodeGeStages.
constexpr uint32_t kNggPassthroughStages = 0x02002000u;
constexpr uint32_t kMergedEsGsStages     = 0x00002030u;
constexpr uint32_t kLegacyVsStages       = 0x00000000u;
constexpr uint32_t kUnknownBitStages     = kNggPassthroughStages | 0x80000000u;

GraphicsGeRawRegister Stages(uint32_t value)
{
	GraphicsGeRawRegister stages {};
	stages.SetRaw(value);
	return stages;
}

// Admission of the fixture as it stands before any proof: this is the verdict the
// proof replaces, so every test that expects LaneLocal first pins this precondition.
ShaderNativeWaveInfo Generic(const ShaderCode& code, uint32_t guest_wave_size)
{
	const auto wave = ShaderAnalyzeNativeWave(code, guest_wave_size);
	Check(ShaderUsesNativeWaveState(code), "the front writes EXEC, so the generic test demands a native wave");
	Check(wave.refusal_reason == nullptr && wave.proof == ShaderNativeWaveProof::ExactSubgroup, "generic verdict is ExactSubgroup");
	return wave;
}

// Host range of the Intel Arc device this work targets: subgroups of 8..32 lanes.
ShaderComputeWaveVulkanState Max32Host()
{
	ShaderComputeWaveVulkanState state {};
	state.extension_advertised = state.extension_enabled = true;
	state.extension_revision                             = 2;
	state.size_control_feature_supported = state.size_control_feature_enabled = true;
	state.full_subgroups_feature_supported = state.full_subgroups_feature_enabled = true;
	state.vertex_required_size_supported = state.fragment_required_size_supported = state.compute_required_size_supported = true;
	state.min_subgroup_size                                                        = 8;
	state.max_subgroup_size                                                        = 32;
	return state;
}

bool HostCanRun(const ShaderNativeWaveInfo& wave)
{
	const bool lane_local = wave.proof == ShaderNativeWaveProof::LaneLocal;
	return ShaderSelectNativeSubgroup(Max32Host(), VK_SHADER_STAGE_VERTEX_BIT, 32u, wave.guest_wave_size, lane_local, false, true).supported;
}


// The wave-count prologue of the shared fixture, through the write that leaves EXEC
// equal to the vertex-count mask, followed by a caller-chosen body.
Words PrologueThenBody(const Words& body)
{
	const auto fixture = Fixture();
	const auto code    = Parse(fixture);
	uint32_t   seen    = 0;
	uint32_t   end     = 0;
	for (const auto& inst: code.GetInstructions())
	{
		if (inst.type == ShaderInstructionType::SLshrB64 && ++seen == 2u) { end = inst.pc / 4u + 1u; }
	}
	Check(seen == 2u, "fixture has the primitive and the vertex EXEC writes");
	Words words(fixture.begin(), fixture.begin() + end);
	Append(words, body);
	return words;
}

constexpr uint32_t kExecLoReg = 126u;

// Scalar constant, uniform compare, uniform branch over a fetch-like block, lane-bit
// select, exports. Registers and values are synthetic.
// `sdwa_src1_select` != 0 encodes the compare as SDWA with that select of the second source (6 =
// DWORD, the identity); the plain VOPC form is used when it is 0.
Words FetchBody(bool uniform_compare = true, bool lane_data_to_vector = false, uint32_t sdwa_src1_select = 0u,
                bool branch_bypasses_done_pos0 = false)
{
	Words body;
	body.push_back(0xb0000000u | (24u << 16u) | 72u);          // s_movk_i32 s24, 72
	body.insert(body.end(), {0xf4200508u, 0xfa000004u});       // s_buffer_load_dword s20, s[16:19], 4
	Sopp(body, 12, 0xc07f);                                    // s_waitcnt lgkmcnt(0)
	Vop1(body, 5, 12, 20);                                     // v_cvt_f32_i32 v12, s20
	if (sdwa_src1_select == 0u)
	{
		Append(body, Vopc(0xc5, 20, uniform_compare ? 12u : 5u));  // v_cmp_ne_u32 vcc, s20, v12 (or v5: per-lane)
	} else
	{
		// v_cmp_ne_u32_sdwa vcc, s20, v12: SGPR source 0, VCC destination, DWORD source 0 select.
		body.push_back(0x7c000000u | (0xc5u << 17u) | (12u << 9u) | 249u);
		body.push_back(20u | (6u << 16u) | (1u << 23u) | (sdwa_src1_select << 24u));
	}
	Vop1(body, 1, 13, Inline(0));                              // v_mov_b32 v13, 0
	Vop1(body, 1, 14, Inline(0));                              // v_mov_b32 v14, 0
	Sopp(body, 7, branch_bypasses_done_pos0 ? 6u : 4u);        // optionally branch over the two-dword POS0 export too
	Vop1(body, 1, 13, lane_data_to_vector ? 3u : 256u + 5u);   // v_mov_b32 v13, v5 (or s3: the wave info)
	Append(body, Sopc(6, 20, Inline(0)));                      // s_cmp_eq_u32 s20, 0
	Sop2(body, 11, 106, kExecLoReg, Inline(0));                // s_cselect_b64 vcc, exec, 0
	Vop2(body, 1, 14, 256u + 5u, 8u);                          // v_cndmask_b32 v14, v5, v8, vcc
	Exp(body, 12, 15, true, 13, 13, 14, 14);                   // exp pos0 v13, v13, v14, v14 done
	Sopp(body, 1);                                             // s_endpgm
	return body;
}

// A Wave32 front that takes its counts from gs_tg_info (s2), allocates only on wave 0 of
// the subgroup and masks lanes by their subgroup position (wave id * 32 + lane).
// Independently authored; `export_lane_position` exports that position as vertex data.
Words SubgroupCountFront(bool export_lane_position)
{
	Words words;
	Sop2(words, 39, 30, 3, 255, (4u << 16u) | 24u);  // s_bfe_u32 s30, s3, wave id [27:24]
	Sop1(words, 3, kExecLoReg, Inline(-1));           // s_mov_b32 exec_lo, -1
	Sop2(words, 39, 31, 2, 255, (9u << 16u) | 22u);  // s_bfe_u32 s31, s2, primitives [30:22]
	Sop2(words, 39, 32, 2, 255, (9u << 16u) | 12u);  // s_bfe_u32 s32, s2, vertices [20:12]
	Sopp(words, 10);                                  // s_barrier
	Append(words, Sopc(7, Inline(0), 30));            // s_cmp_lg_u32 0, s30
	Sopp(words, 5, 3);                                // s_cbranch_scc1 over the allocation
	Sop2(words, 30, 34, 31, Inline(12));              // s_lshl_b32 s34, s31, 12
	Sop2(words, 16, 124, 32, 34);                     // s_or_b32 m0, s32, s34
	Sopp(words, 16, 9);                               // s_sendmsg GS_ALLOC_REQ
	Sop2(words, 30, 33, 30, Inline(5));               // s_lshl_b32 s33, s30, 5
	words.push_back(0xd4000000u | (0x365u << 16u) | 2u);  // v_mbcnt_lo_u32_b32 v2, -1, s33
	words.push_back(Inline(-1) | (33u << 9u));
	Append(words, Vopc(0xd4, 31, 2));                 // v_cmpx_gt_u32 s31, v2
	Sopp(words, 8, 2);                                // s_cbranch_execz over the primitive export
	Exp(words, 20, 1, true, 0, 0, 0, 0);              // exp prim v0 done
	Sopp(words, 12, 0xff0f);                          // s_waitcnt expcnt(0)
	Sop1(words, 3, kExecLoReg, Inline(-1));           // s_mov_b32 exec_lo, -1
	Append(words, Vopc(0xd4, 32, 2));                 // v_cmpx_gt_u32 s32, v2
	Sopp(words, 8, 4);                                // s_cbranch_execz to the terminator
	Vop1(words, 1, 13, 256u + 5u);                    // v_mov_b32 v13, v5
	Vop1(words, 1, 14, 256u + 8u);                    // v_mov_b32 v14, v8
	const uint32_t x = export_lane_position ? 2u : 13u;
	Exp(words, 12, 15, true, x, 13, 14, 14);          // exp pos0 done
	Sopp(words, 1);                                   // s_endpgm
	return words;
}

Words FetchBodyWithPositionAfterDone()
{
	Words body = FetchBody();
	body.pop_back(); // replace the terminal S_ENDPGM with a deliberately invalid split-position suffix
	Exp(body, 13, 1, false, 13, 13, 13, 13); // accepted POS1-X control form, after POS0 DONE
	Exp(body, 32, 15, false, 13, 13, 13, 13); // accepted parameter export; every source is defined
	Sopp(body, 1);
	return body;
}

Words FetchBodyWithParameterAfterPositionDone()
{
	Words body = FetchBody();
	body.pop_back();
	Exp(body, 32, 15, false, 13, 13, 13, 13); // raw PARAM0 with four defined vector sources
	Sopp(body, 1);
	return body;
}

Words FetchBodyWithBranchMissingPos0()
{
	Words body = FetchBody(true, false, 0u, true);
	body.pop_back(); // replace the terminal S_ENDPGM with a parameter export at the branch join
	Exp(body, 32, 15, false, 13, 13, 13, 13); // accepted parameter export; every source is defined
	Sopp(body, 1);
	return body;
}

Words PartialExecUniformCompareBody()
{
	Words body;
	body.push_back(0xb0000000u | (24u << 16u) | 72u); // s_movk_i32 s24, 72
	Vop1(body, 5, 12, 24u);                            // v_cvt_f32_i32 v12, s24 (uniform in all lanes)
	Sop1(body, 4, 40, kExecLoReg);                    // save full EXEC
	Append(body, Vopc(0xd5, Inline(1), 5u));           // v_cmpx_ne_u32 1, v5: enter a proper subset
	Append(body, Vopc(0xc5, 24u, 12u));                // uniform operands, but compare only under partial EXEC
	Sop1(body, 4, kExecLoReg, 40);                     // restore full EXEC before the scalar branch
	Sopp(body, 6, 0);                                  // s_cbranch_vccz to the following export
	Exp(body, 12, 15, true, 5, 5, 5, 5);
	Sopp(body, 1);
	return body;
}

Words VopcSdwaF32(uint32_t opcode, bool vcc_destination, uint32_t destination, uint32_t src0, bool src0_is_vgpr,
                  uint32_t src1, bool src1_is_vgpr)
{
	const uint32_t instruction = 0x7c000000u | (opcode << 17u) | (src1 << 9u) | 249u;
	const uint32_t dst_fields  = vcc_destination ? 0u : (destination << 8u) | (1u << 15u);
	const uint32_t s0          = src0_is_vgpr ? 0u : 1u;
	const uint32_t s1          = src1_is_vgpr ? 0u : 1u;
	const uint32_t control     = src0 | dst_fields | (6u << 16u) | (s0 << 23u) | (6u << 24u) | (s1 << 31u);
	return {instruction, control};
}

Words SdwaFloatCompareBody(uint32_t src1_modifiers)
{
	constexpr uint32_t kVgpr = 21u;
	constexpr uint32_t kSgpr = 34u;
	Words body;
	body.push_back(0xb0000000u | (24u << 16u) | 3u); // s_movk_i32 s24, 3
	body.push_back(0xb0000000u | (kSgpr << 16u) | 5u); // s_movk_i32 s34, 5
	Vop1(body, 5, kVgpr, 24u); // v_cvt_f32_i32 v21, s24
	const auto compare = VopcSdwaF32(0x04, true, 0u, kVgpr, true, kSgpr, false); // v_cmp_gt_f32_sdwa vcc, v21, modifier(s34)
	body.insert(body.end(), compare.begin(), compare.end());
	body.back() |= src1_modifiers;
	Vop1(body, 1, 13, Inline(0));
	Sopp(body, 6, 0); // uniform VCC branch to the following export
	Exp(body, 12, 15, true, 13, 13, 13, 13);
	Sopp(body, 1);
	return body;
}

Words VccBranchWithOneUniformWordBody(bool varying_high_word)
{
	const Words base = SdwaFloatCompareBody(0u);
	Words body(base.begin(), base.begin() + 5); // retain both scalar sources, the uniform VGPR and its comparison
	Words preserve_low;
	Sop1(preserve_low, 3, 40u, 106u); // save the low word of the full uniform comparison
	body.insert(body.end(), preserve_low.begin(), preserve_low.end());
	if (varying_high_word)
	{
		const auto varying_high = VopcSdwaF32(0x04, false, 107u, 5u, true, Inline(0), false);
		body.insert(body.end(), varying_high.begin(), varying_high.end()); // VCC_HI now varies by vertex
	}
	Words restore_low;
	Sop1(restore_low, 3, 106u, 40u); // restore only VCC_LO from its uniform copy
	body.insert(body.end(), restore_low.begin(), restore_low.end());
	body.insert(body.end(), base.begin() + 5, base.end()); // keep the original branch and terminal export after the VCC writes
	return body;
}

Words CompareMaskAnd64Body(bool partial_vcc, bool varying_sgpr_mask, uint32_t combine = 0x0f)
{
	Words body;
	body.push_back(0xb0000000u | (24u << 16u) | 3u); // s_movk_i32 s24, 3
	body.push_back(0xb0000000u | (46u << 16u) | 5u); // s_movk_i32 s46, 5
	if (partial_vcc)
	{
		const auto scalar_mask = VopcSdwaF32(0x02, false, 40u, 46u, false, Inline(0), false);
		body.insert(body.end(), scalar_mask.begin(), scalar_mask.end()); // v_cmp_eq_f32 s[40:41], s46, 0
		Sop1(body, 4, 50u, kExecLoReg);                 // save full EXEC
		Append(body, Vopc(0xd5, Inline(1), 5u));        // v_cmpx_ne_u32 1, v5: narrow EXEC
		const auto partial_vcc = VopcSdwaF32(0x06, true, 0u, 24u, false, Inline(0), false);
		body.insert(body.end(), partial_vcc.begin(), partial_vcc.end()); // v_cmp_ge_f32 vcc, s24, 0 under partial EXEC
		Sop1(body, 4, kExecLoReg, 50u);                 // restore full EXEC
	} else
	{
		const auto vcc_mask = VopcSdwaF32(0x06, true, 0u, 24u, false, Inline(0), false);
		body.insert(body.end(), vcc_mask.begin(), vcc_mask.end()); // v_cmp_ge_f32 vcc, s24, 0
		const auto scalar_mask = VopcSdwaF32(0x02, false, 40u, varying_sgpr_mask ? 5u : 46u, varying_sgpr_mask,
		                                    Inline(0), false);
		body.insert(body.end(), scalar_mask.begin(), scalar_mask.end()); // v_cmp_eq_f32 s[40:41], s46-or-v5, 0
	}
	Sop2(body, combine, 106u, 106u, 40u); // s_and_b64 (0x0f) or s_or_b64 (0x11) vcc, vcc, s[40:41]
	Vop1(body, 1, 13, Inline(0));
	Sopp(body, 6, 0);
	Exp(body, 12, 15, true, 13, 13, 13, 13);
	Sopp(body, 1);
	return body;
}

Words ExecAndUniformMaskUnderPartialExecBody()
{
	Words body;
	body.push_back(0xb0000000u | (24u << 16u) | 3u); // s_movk_i32 s24, 3
	const auto vcc_mask = VopcSdwaF32(0x06, true, 0u, 24u, false, Inline(0), false);
	body.insert(body.end(), vcc_mask.begin(), vcc_mask.end()); // full-EXEC uniform compare
	Sop1(body, 4, 50u, kExecLoReg);                    // save full EXEC
	Append(body, Vopc(0xd5, Inline(1), 5u));           // v_cmpx_ne_u32 1, v5: narrow EXEC
	Sop2(body, 0x0f, 106u, 106u, kExecLoReg);          // s_and_b64 vcc, vcc, exec under partial EXEC
	Sop1(body, 4, kExecLoReg, 50u);                    // restore full EXEC
	Vop1(body, 1, 13, Inline(0));
	Sopp(body, 6, 0);
	Exp(body, 12, 15, true, 13, 13, 13, 13);
	Sopp(body, 1);
	return body;
}

Words VmacF32OldDestinationBody(uint32_t destination)
{
	Words body;
	body.push_back(0xb0000000u | (24u << 16u) | 3u); // s_movk_i32 s24, 3
	body.push_back(0xb0000000u | (26u << 16u) | 5u); // s_movk_i32 s26, 5
	Vop1(body, 1, 20, Inline(2));                    // v_mov_b32 v20, 2
	Vop2(body, 0x2b, destination, 24u, 20u);         // v_fmac_f32 vdst, s24, v20; reads old vdst
	Append(body, Vopc(0x04, 26u, destination));      // v_cmp_gt_f32 vcc, s26, vdst
	Vop1(body, 1, 13, Inline(0));
	Sopp(body, 6, 0);
	Exp(body, 12, 15, true, 13, 13, 13, 13);
	Sopp(body, 1);
	return body;
}

uint32_t InstructionIndex(const ShaderCode& code, ShaderInstructionType type, unsigned occurrence = 0u)
{
	for (uint32_t index = 0; index < code.GetInstructions().Size(); ++index)
	{
		if (code.GetInstructions().At(index).type != type) { continue; }
		if (occurrence == 0u) { return index; }
		--occurrence;
	}
	Check(false, "requested instruction exists");
	return 0;
}

void CheckAnd64VccTuple(const ShaderCode& code, ShaderOperandType rhs_type, int rhs_register,
                        ShaderInstructionType combine = ShaderInstructionType::SAndB64)
{
	const auto& and_inst = code.GetInstructions().At(InstructionIndex(code, combine));
	Check(and_inst.dst.type == ShaderOperandType::VccLo && and_inst.dst.size == 2 && and_inst.src_num == 2 &&
	          and_inst.src[0].type == ShaderOperandType::VccLo && and_inst.src[0].size == 2 && and_inst.src[1].type == rhs_type &&
	          and_inst.src[1].size == 2 && and_inst.src[1].register_id == rhs_register,
	      "the fixture decodes to canonical two-word AND into VCC");
}

uint32_t WordIndexOf(const ShaderCode& code, ShaderInstructionType type)
{
	for (const auto& inst: code.GetInstructions())
	{
		if (inst.type == type) { return inst.pc / 4u; }
	}
	Check(false, "requested instruction exists");
	return 0;
}

Words FetchBodyWithNonFinalPos0()
{
	Words body = FetchBody();
	const uint32_t export_word = WordIndexOf(Parse(body), ShaderInstructionType::Exp);
	body[export_word] &= ~0x800u; // clear DONE in the fixture header
	return body;
}

Words FetchBodyWithMissingPositionDone()
{
	Words body = FetchBodyWithNonFinalPos0();
	body.pop_back();
	Exp(body, 32, 15, false, 13, 13, 13, 13); // PARAM may follow position exports but cannot close them
	Sopp(body, 1);
	return body;
}

Words FetchBodyWithDuplicatePos0()
{
	Words body = FetchBodyWithNonFinalPos0();
	body.pop_back();
	Exp(body, 12, 15, true, 13, 13, 13, 13); // second POS0 target is invalid even though this one has DONE
	Exp(body, 32, 15, false, 13, 13, 13, 13);
	Sopp(body, 1);
	return body;
}

Words FetchBodyWithFinalPos1()
{
	Words body = FetchBodyWithNonFinalPos0();
	body.pop_back();
	Exp(body, 13, 1, true, 13, 13, 13, 13); // POS1-X is the final position export
	Exp(body, 32, 15, false, 13, 13, 13, 13);
	Sopp(body, 1);
	return body;
}

Words UniformBranchPositionAlternativesBody()
{
	Words body = FetchBody();
	const uint32_t branch_word = WordIndexOf(Parse(body), ShaderInstructionType::SCbranchVccnz);
	body.resize(branch_word + 1u);
	body.back() = (body.back() & 0xffff0000u) | 3u; // target after POS0-DONE and the fallthrough S_BRANCH
	Exp(body, 12, 15, true, 13, 13, 13, 13); // first arm: POS0 is final
	Sopp(body, 2, 4);                         // S_BRANCH skips the alternative arm to the common PARAM
	Exp(body, 12, 15, false, 13, 13, 13, 13); // second arm: POS0 is non-final
	Exp(body, 13, 1, true, 13, 13, 13, 13);   // second arm: POS1-X closes the position sequence
	Exp(body, 32, 15, false, 13, 13, 13, 13);
	Sopp(body, 1);
	return body;
}

Words FetchBodyWithPartialExecPosition()
{
	Words body = FetchBody();
	const uint32_t export_word = WordIndexOf(Parse(body), ShaderInstructionType::Exp);
	Words        narrow_exec;
	Sop1(narrow_exec, 4, 40u, kExecLoReg);
	Append(narrow_exec, Vopc(0xd5, Inline(1), 5u)); // narrow EXEC to a proper lane subset
	body.insert(body.begin() + export_word, narrow_exec.begin(), narrow_exec.end());
	Words restore_exec;
	Sop1(restore_exec, 4, kExecLoReg, 40u);
	const uint32_t restore_word = export_word + static_cast<uint32_t>(narrow_exec.size()) + 2u;
	body.insert(body.begin() + restore_word, restore_exec.begin(), restore_exec.end());
	return body;
}

Words FetchBodyWithCopiedExecMask(bool partial_mask, bool overwrite_high_word)
{
	Words body = FetchBody();
	const uint32_t export_word = WordIndexOf(Parse(body), ShaderInstructionType::Exp);
	Words restore;
	Sop1(restore, 4, 106u, kExecLoReg); // save the vertex mask in VCC
	if (partial_mask) { Append(restore, Vopc(0xd5, Inline(1), 5u)); }
	Sop1(restore, 4, 40u, partial_mask ? kExecLoReg : 106u); // copy the saved mask through an SGPR pair
	Sop1(restore, 4, 40u, 40u); // an aliased copy must snapshot its source before the write
	Sop1(restore, 4, 42u, 40u);
	if (overwrite_high_word) { Sop1(restore, 3, 43u, Inline(0)); }
	Append(restore, Vopc(0xd5, Inline(1), 5u)); // narrow EXEC while retaining the saved pair
	Words masked;
	Vop1(masked, 1, 13u, 256u + 5u);
	Sopp(restore, 8, static_cast<uint32_t>(masked.size())); // an empty subgroup may skip the vector write
	Append(restore, masked);
	Sop1(restore, 4, kExecLoReg, 42u); // restore the copied mask before position export
	body.insert(body.begin() + export_word, restore.begin(), restore.end());
	return body;
}

} // namespace

TEST(EmulatorNggFront, ProvesEveryLaunchOfBothArchitecturalWidths)
{
	ASSERT_EXIT(([] {
		Initialize();
		const auto code = Parse(Fixture());
		for (uint32_t width: {32u, 64u})
		{
			const auto front = ShaderProveNggFrontLaneLocal(code, width);
			Check(front.lane_local && front.rejection == ShaderNggPassthroughRejection::None && front.reason.IsEmpty(),
			      "universal proof for the wave width");
		}
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, ProvesAWave32FrontThatReadsSubgroupCountsAndWaveId)
{
	ASSERT_EXIT(([] {
		Initialize();
		const auto code  = Parse(SubgroupCountFront(false));
		const auto front = ShaderProveNggFrontLaneLocal(code, 32u);
		if (!front.lane_local) { std::fprintf(stderr, "refused pc=0x%x: %s\n", front.refusal_pc, front.reason.c_str()); }
		Check(front.lane_local, "one wave per subgroup: counts from s2, allocation on wave 0, lanes masked by position");
		Check(!ShaderProveNggFrontLaneLocal(Parse(SubgroupCountFront(true)), 32u).lane_local,
		      "a lane position exported as vertex data is not lane local");
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, AdmitsThePassthroughFrontOnAHostWithoutTheGuestWidth)
{
	ASSERT_EXIT(([] {
		Initialize();
		const auto code = Parse(Fixture());
		for (uint32_t width: {32u, 64u})
		{
			auto wave = Generic(code, width);
			if (width == 64u) { Check(!HostCanRun(wave), "a 32-lane host refuses the generic Wave64 verdict"); }
			const auto stages = Stages(kNggPassthroughStages);
			const ShaderNggFrontVerdict verdict;
			Check(!ShaderApplyNggFrontProof(&wave, code, &stages, verdict), "no native wave is required");
			Check(wave.proof == ShaderNativeWaveProof::LaneLocal && wave.refusal_reason == nullptr, "verdict is LaneLocal");
			Check(wave.guest_wave_size == width, "the guest width is kept for diagnostics");
			Check(HostCanRun(wave), "the 32-lane host runs the proven front");
		}
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, OtherStageShapesKeepTheGenericVerdict)
{
	ASSERT_EXIT(([] {
		Initialize();
		const auto code = Parse(Fixture());
		const auto merged  = Stages(kMergedEsGsStages);
		const auto legacy  = Stages(kLegacyVsStages);
		const auto unknown = Stages(kUnknownBitStages);
		GraphicsGeRawRegister partial {};
		partial.SetDecoded();
		const GraphicsGeRawRegister* cases[] = {&merged, &legacy, &unknown, &partial, nullptr};
		for (const GraphicsGeRawRegister* stages: cases)
		{
			auto wave = Generic(code, 64u);
			const ShaderNggFrontVerdict verdict;
			Check(ShaderApplyNggFrontProof(&wave, code, stages, verdict), "a native wave is still required");
			Check(wave.proof == ShaderNativeWaveProof::ExactSubgroup, "verdict is unchanged");
		}
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, ARefusedWidthStaysExactAndPreviousRefusalsAreNotOverwritten)
{
	ASSERT_EXIT(([] {
		Initialize();
		const auto code   = Parse(Fixture());
		const auto stages = Stages(kNggPassthroughStages);
		ShaderNggFrontVerdict verdict;

		auto refused = Generic(code, 64u);
		refused.refusal_reason = "guest wave width is not established by stage control";
		Check(ShaderApplyNggFrontProof(&refused, code, &stages, verdict), "a refused classification is never upgraded");
		Check(refused.proof == ShaderNativeWaveProof::ExactSubgroup, "proof field untouched");

		auto absent = Generic(code, 64u);
		Check(ShaderApplyNggFrontProof(nullptr, code, &stages, verdict), "no wave information, no upgrade");
		Check(!ShaderProveNggFrontLaneLocal(code, 0u).lane_local && !ShaderProveNggFrontLaneLocal(code, 16u).lane_local &&
		          !ShaderProveNggFrontLaneLocal(code, 128u).lane_local,
		      "only explicit 32 and 64 lane waves are provable");
		Check(!verdict.LaneLocal(code, 16u), "no verdict slot for another width");
		Check(verdict.LaneLocal(code, 32u) && verdict.LaneLocal(code, 64u) && verdict.LaneLocal(code, 64u), "stable verdicts per width");
		Check(absent.proof == ShaderNativeWaveProof::ExactSubgroup, "independent wave info unchanged");
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, ACountSpecificMaskIsNotAProofForEveryLaunch)
{
	ASSERT_EXIT(([] {
		Initialize();
		// EXEC is a constant 32-bit mask for three vertices and one primitive: correct for
		// that launch of a Wave32, wrong for every other one, so the universal proof
		// must refuse it.
		const auto code = Parse(Fixture(3, 1, true));
		Check(ShaderAnalyzeNggPassthrough(code, {32, 3, 1}).proven, "the single planned launch is provable");
		const auto front = ShaderProveNggFrontLaneLocal(code, 32u);
		Check(!front.lane_local && front.rejection != ShaderNggPassthroughRejection::None && !front.reason.IsEmpty(), "refused with a reason");
		Check(front.refused_counts.guest_wave_size == 32u && front.refused_counts.es_vertex_count >= 1u &&
		          front.refused_counts.gs_primitive_count >= 1u, "the failing launch is reported");
		auto wave = Generic(code, 32u);
		const auto stages = Stages(kNggPassthroughStages);
		const ShaderNggFrontVerdict verdict;
		Check(ShaderApplyNggFrontProof(&wave, code, &stages, verdict) && wave.proof == ShaderNativeWaveProof::ExactSubgroup,
		      "the generic verdict stands");
		Check(verdict.Refusal(32u).ContainsStr("ngg_front_refusal{wave=32") && verdict.Refusal(64u).IsEmpty(),
		      "the refusal is explained for the width that was asked");
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, WaveDerivedScalarReachingAVectorInstructionIsRefused)
{
	ASSERT_EXIT(([] {
		Initialize();
		auto words = Fixture();
		const auto base = Parse(words);
		// v_mov_b32 v30, s3: the packed vertex/primitive counts become vertex data.
		Words leak;
		Vop1(leak, 1, 30, 3);
		const auto at = WordIndexOf(base, ShaderInstructionType::VMovB32);
		words.insert(words.begin() + at, leak.begin(), leak.end());
		const auto code = Parse(words);
		for (uint32_t width: {32u, 64u}) { Check(!ShaderProveNggFrontLaneLocal(code, width).lane_local, "numeric wave state is refused"); }
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}


TEST(EmulatorNggFront, ProvesAFusedFrontWithScalarLoadsUniformBranchesAndLaneSelects)
{
	ASSERT_EXIT(([] {
		Initialize();
		const auto code = Parse(PrologueThenBody(FetchBody()));
		Check(!ShaderAnalyzeNggPassthrough(code, {64, 1, 1}).proven, "the pure analyzer alone cannot take the body");
		Check(ShaderAnalyzeNggPassthroughPrologue(code, {64, 3, 2}).prologue_proven, "the prologue is proved on its own");
		for (uint32_t width: {32u, 64u})
		{
			const auto front = ShaderProveNggFrontLaneLocal(code, width);
			Check(front.lane_local, "prologue plus body is lane local");
		}
		auto wave = Generic(code, 64u);
		const auto stages = Stages(kNggPassthroughStages);
		const ShaderNggFrontVerdict verdict;
		Check(!ShaderApplyNggFrontProof(&wave, code, &stages, verdict) && wave.proof == ShaderNativeWaveProof::LaneLocal, "admitted");
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, TheInstructionBoundAppliesToThePrologueNotToTheBody)
{
	ASSERT_EXIT(([] {
		Initialize();
		Words body;
		for (uint32_t i = 0; i < ShaderNggPassthroughInstructionLimit; ++i) { Vop1(body, 1, 13, Inline(0)); } // v_mov_b32 v13, 0
		Append(body, FetchBody());
		const auto code = Parse(PrologueThenBody(body));
		Check(code.GetInstructions().Size() > ShaderNggPassthroughInstructionLimit, "the program exceeds the bound");
		for (uint32_t width: {32u, 64u}) { Check(ShaderProveNggFrontLaneLocal(code, width).lane_local, "a long body after a short prologue is proved"); }
		Words padded(ShaderNggPassthroughInstructionLimit, 0xbf800000u); // s_nop 0
		Append(padded, PrologueThenBody(FetchBody()));
		const auto late = ShaderAnalyzeNggPassthroughPrologue(Parse(padded), {64, 3, 2});
		Check(!late.prologue_proven && late.rejection == ShaderNggPassthroughRejection::InstructionLimit, "a prologue past the bound is refused");
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, AScalarPairCopyRetainsTheSavedVertexExecMask)
{
	ASSERT_EXIT(([] {
		Initialize();
		const auto code = Parse(PrologueThenBody(FetchBodyWithCopiedExecMask(false, false)));
		Check(!ShaderAnalyzeNggPassthrough(code, {64, 1, 1}).proven, "the pure analyzer cannot admit the scalar-load body");
		for (uint32_t width: {32u, 64u})
		{
			const auto front = ShaderProveNggFrontLaneLocal(code, width);
			if (!front.lane_local) { std::fprintf(stderr, "refused: %s\n", front.reason.c_str()); }
			Check(front.lane_local, "an intact two-word mask copy restores the complete vertex cohort");
		}
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, AScalarPairCopyDoesNotPromoteAPartialOrOverwrittenMask)
{
	ASSERT_EXIT(([] {
		Initialize();
		for (bool partial: {false, true})
		{
			const auto code = Parse(PrologueThenBody(FetchBodyWithCopiedExecMask(partial, !partial)));
			const auto position_pc = code.GetInstructions().At(InstructionIndex(code, ShaderInstructionType::Exp, 1u)).pc;
			for (uint32_t width: {32u, 64u})
			{
				const auto front = ShaderProveNggFrontLaneLocal(code, width);
				// A wave32 EXEC has no high half (ISA: the upper half of EXEC is ignored), so overwriting the high word
				// of the copied pair leaves the restored lanes whole there.
				if (!partial && width == 32u)
				{
					Check(front.lane_local, "an overwritten high word holds no wave32 lanes");
					continue;
				}
				Check(!front.lane_local && front.rejection == ShaderNggPassthroughRejection::UnsupportedInstruction &&
				          front.refusal_pc == position_pc,
				      "a copied partial mask or overwritten half cannot establish the full vertex cohort");
			}
		}
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, RefusesPositionFormatWithRawParameterTargetAfterPositionDone)
{
	ASSERT_EXIT(([] {
		Initialize();
		const auto valid = Parse(PrologueThenBody(FetchBody()));
		const uint32_t pos0 = InstructionIndex(valid, ShaderInstructionType::Exp, 1u);
		const auto& parsed_pos0 = valid.GetInstructions().At(pos0);
		Check(parsed_pos0.format == ShaderInstructionFormat::Pos0Vsrc0Vsrc1Vsrc2Vsrc3Done &&
		          parsed_pos0.raw_word == 0xf80008cfu && parsed_pos0.exp_enable_mask == 15u && parsed_pos0.exp_control == 2u &&
		          parsed_pos0.src_num == 4,
		      "the real parser establishes the valid POS0-DONE body export");
		for (uint32_t width: {32u, 64u})
		{
			const auto front = ShaderProveNggFrontLaneLocal(valid, width);
			Check(front.lane_local && front.rejection == ShaderNggPassthroughRejection::None && front.reason.IsEmpty(),
			      "valid FetchBody proves at both architectural widths");
		}

		const auto with_parameter = Parse(PrologueThenBody(FetchBodyWithParameterAfterPositionDone()));
		const uint32_t injected_index = InstructionIndex(with_parameter, ShaderInstructionType::Exp, 2u);
		const auto& parsed_parameter = with_parameter.GetInstructions().At(injected_index);
		Check(parsed_parameter.format == ShaderInstructionFormat::Param0Vsrc0Vsrc1Vsrc2Vsrc3 &&
		          parsed_parameter.raw_word == 0xf800020fu && parsed_parameter.exp_enable_mask == 15u &&
		          parsed_parameter.exp_control == 0u && parsed_parameter.src_num == 4,
		      "the parser establishes a full raw PARAM0 export after POS0-DONE");
		for (int source = 0; source < 4; ++source)
		{
			const auto& operand = parsed_parameter.src[source];
			Check(operand.type == ShaderOperandType::Vgpr && operand.size == 1 && operand.register_id == 13,
			      "every cloned-format source is a previously defined VGPR");
		}

		auto malformed = with_parameter;
		auto& cloned_position = malformed.GetInstructions()[injected_index];
		cloned_position.format = parsed_pos0.format;
		Check(cloned_position.format == ShaderInstructionFormat::Pos0Vsrc0Vsrc1Vsrc2Vsrc3Done &&
		          cloned_position.raw_word == 0xf800020fu && cloned_position.exp_enable_mask == 15u &&
		          cloned_position.exp_control == 0u && cloned_position.src_num == 4,
		      "the injected IR keeps PARAM0 raw target and controls under a cloned POS0 format");
		Check(ShaderInstructionLoweringPreconditions(cloned_position), "the raw-target mismatch remains valid generic IR");
		for (uint32_t width: {32u, 64u})
		{
			const auto front = ShaderProveNggFrontLaneLocal(malformed, width);
			Check(!front.lane_local && front.rejection != ShaderNggPassthroughRejection::None && !front.reason.IsEmpty(),
			      "body proof refuses the PARAM-target POS0-format clone after position DONE");
		}
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, RefusesPositionExportsAfterPos0Done)
{
	ASSERT_EXIT(([] {
		Initialize();
		const auto code = Parse(PrologueThenBody(FetchBodyWithPositionAfterDone()));
		Check(!ShaderAnalyzeNggPassthrough(code, {64, 1, 1}).proven,
		      "the whole-program analyzer cannot take this load-bearing body");
		Check(ShaderAnalyzeNggPassthroughPrologue(code, {64, 3, 2}).prologue_proven,
		      "the independently proved prologue leaves the body route available");
		for (uint32_t width: {32u, 64u})
		{
			const auto front = ShaderProveNggFrontLaneLocal(code, width);
			Check(!front.lane_local, "the body proof rejects POS1-X following POS0 DONE");
		}
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, RefusesBranchPathWithoutPos0AtBodyJoin)
{
	ASSERT_EXIT(([] {
		Initialize();
		const auto code = Parse(PrologueThenBody(FetchBodyWithBranchMissingPos0()));
		Check(!ShaderAnalyzeNggPassthrough(code, {64, 1, 1}).proven,
		      "the whole-program analyzer cannot take this load-bearing body");
		Check(ShaderAnalyzeNggPassthroughPrologue(code, {64, 3, 2}).prologue_proven,
		      "the independently proved prologue leaves the body route available");
		for (uint32_t width: {32u, 64u})
		{
			const auto front = ShaderProveNggFrontLaneLocal(code, width);
			Check(!front.lane_local, "the body proof rejects a path that reaches the join without POS0");
		}
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, ProvesNonFinalPos0ThenFinalPos1XAndParam)
{
	ASSERT_EXIT(([] {
		Initialize();
		const auto code = Parse(PrologueThenBody(FetchBodyWithFinalPos1()));
		Check(!ShaderAnalyzeNggPassthrough(code, {64, 1, 1}).proven,
		      "the whole-program analyzer cannot take this load-bearing body");
		Check(ShaderAnalyzeNggPassthroughPrologue(code, {64, 3, 2}).prologue_proven,
		      "the independently proved prologue leaves the body route available");
		for (uint32_t width: {32u, 64u})
		{
			const auto front = ShaderProveNggFrontLaneLocal(code, width);
			Check(front.lane_local, front.reason.IsEmpty() ? "the final POS1-X closes the non-final POS0 sequence before PARAM" : front.reason.c_str());
		}
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, ProvesUniformBranchAlternativePositionHistories)
{
	ASSERT_EXIT(([] {
		Initialize();
		const auto code = Parse(PrologueThenBody(UniformBranchPositionAlternativesBody()));
		Check(!ShaderAnalyzeNggPassthrough(code, {64, 1, 1}).proven,
		      "the whole-program analyzer cannot take this load-bearing body");
		Check(ShaderAnalyzeNggPassthroughPrologue(code, {64, 3, 2}).prologue_proven,
		      "the independently proved prologue leaves the body route available");
		for (uint32_t width: {32u, 64u})
		{
			const auto front = ShaderProveNggFrontLaneLocal(code, width);
			Check(front.lane_local,
			      front.reason.IsEmpty() ? "both uniform branch histories reach POS0 and a final position DONE before PARAM" : front.reason.c_str());
		}
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, RefusesPositionSequenceWithoutFinalDone)
{
	ASSERT_EXIT(([] {
		Initialize();
		const auto code = Parse(PrologueThenBody(FetchBodyWithMissingPositionDone()));
		Check(!ShaderAnalyzeNggPassthrough(code, {64, 1, 1}).proven,
		      "the whole-program analyzer cannot take this load-bearing body");
		Check(ShaderAnalyzeNggPassthroughPrologue(code, {64, 3, 2}).prologue_proven,
		      "the independently proved prologue leaves the body route available");
		for (uint32_t width: {32u, 64u})
		{
			const auto front = ShaderProveNggFrontLaneLocal(code, width);
			Check(!front.lane_local, "a PARAM export cannot replace final position DONE");
		}
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, RefusesDuplicatePos0TargetBeforeFinalDone)
{
	ASSERT_EXIT(([] {
		Initialize();
		const auto code = Parse(PrologueThenBody(FetchBodyWithDuplicatePos0()));
		Check(!ShaderAnalyzeNggPassthrough(code, {64, 1, 1}).proven,
		      "the whole-program analyzer cannot take this load-bearing body");
		Check(ShaderAnalyzeNggPassthroughPrologue(code, {64, 3, 2}).prologue_proven,
		      "the independently proved prologue leaves the body route available");
		for (uint32_t width: {32u, 64u})
		{
			const auto front = ShaderProveNggFrontLaneLocal(code, width);
			Check(!front.lane_local, "a second POS0 is refused even when it carries DONE");
		}
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, RefusesPositionExportUnderPartialExec)
{
	ASSERT_EXIT(([] {
		Initialize();
		const auto code = Parse(PrologueThenBody(FetchBodyWithPartialExecPosition()));
		Check(!ShaderAnalyzeNggPassthrough(code, {64, 1, 1}).proven,
		      "the whole-program analyzer cannot take this load-bearing body");
		Check(ShaderAnalyzeNggPassthroughPrologue(code, {64, 3, 2}).prologue_proven,
		      "the independently proved prologue leaves the body route available");
		for (uint32_t width: {32u, 64u})
		{
			const auto front = ShaderProveNggFrontLaneLocal(code, width);
			Check(!front.lane_local, "a position export under a strict EXEC subset is refused");
		}
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, AnSdwaCompareOfWholeDwordsPreservesUniformity)
{
	ASSERT_EXIT(([] {
		Initialize();
		// Default selects (DWORD, no modifiers) make the SDWA form the ordinary compare.
		const auto identity = Parse(PrologueThenBody(FetchBody(true, false, 6u)));
		for (uint32_t width: {32u, 64u})
		{
			const auto front = ShaderProveNggFrontLaneLocal(identity, width);
			Check(front.lane_local, "an identity SDWA compare of uniform sources steers a uniform branch");
		}
		// A sub-dword select changes what is compared: no claim is made about it.
		const auto word = Parse(PrologueThenBody(FetchBody(true, false, 4u)));
		const auto refused = ShaderProveNggFrontLaneLocal(word, 64u);
		Check(!refused.lane_local && refused.reason.ContainsStr("not wave-uniform"), "a WORD_0 select is not an identity");
		const auto unmodified_float = Parse(PrologueThenBody(SdwaFloatCompareBody(0u)));
		for (uint32_t width: {32u, 64u})
		{
			const auto plain = ShaderProveNggFrontLaneLocal(unmodified_float, width);
			Check(plain.lane_local, plain.reason.IsEmpty() ? "an unmodified whole-dword F32 compare is uniform" : plain.reason.c_str());
			// NEG and ABS change a float operand, but equal uniform inputs still yield the same comparison bit per lane.
			for (uint32_t modifier: {1u << 28u, 1u << 29u})
			{
				const auto modified = Parse(PrologueThenBody(SdwaFloatCompareBody(modifier)));
				const auto front = ShaderProveNggFrontLaneLocal(modified, width);
				Check(front.lane_local, front.reason.IsEmpty() ? "a whole-dword F32 source modifier preserves a uniform compare" : front.reason.c_str());
			}
		}
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, AUniformCompareUnderPartialExecCannotSteerAUniformBranch)
{
	ASSERT_EXIT(([] {
		Initialize();
		const auto partial = Parse(PrologueThenBody(PartialExecUniformCompareBody()));
		const auto front = ShaderProveNggFrontLaneLocal(partial, 64u);
		Check(!front.lane_local && front.reason.ContainsStr("not wave-uniform"),
		      "restoring EXEC does not make a VCC mask uniform when inactive lanes were not compared");
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, AUniformLowVccCopyCannotHideAVaryingHighWordFromAWave64Branch)
{
	ASSERT_EXIT(([] {
		Initialize();
		const auto uniform_pair = Parse(PrologueThenBody(VccBranchWithOneUniformWordBody(false)));
		for (uint32_t width: {32u, 64u})
		{
			const auto admitted = ShaderProveNggFrontLaneLocal(uniform_pair, width);
			Check(admitted.lane_local,
			      admitted.reason.IsEmpty() ? "a full-pair uniform VCC branch remains admitted" : admitted.reason.c_str());
		}

		const auto low_only = Parse(PrologueThenBody(VccBranchWithOneUniformWordBody(true)));
		const auto refused  = ShaderProveNggFrontLaneLocal(low_only, 64u);
		Check(!refused.lane_local && refused.reason.ContainsStr("not wave-uniform"),
		      "VCC_HI remains varying after a one-word VCC_LO copy");
		// Only the lower 32 bits of VCC contribute to VCCZ in a wave32, so a varying VCC_HI cannot split that branch.
		const auto admitted = ShaderProveNggFrontLaneLocal(low_only, 32u);
		Check(admitted.lane_local, admitted.reason.IsEmpty() ? "a wave32 VCC branch reads only VCC_LO" : admitted.reason.c_str());
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, And64OfTwoFullExecUniformCompareMasksPreservesUniformity)
{
	ASSERT_EXIT(([] {
		Initialize();
		for (const auto combine: {ShaderInstructionType::SAndB64, ShaderInstructionType::SOrB64})
		{
			const auto code = Parse(PrologueThenBody(CompareMaskAnd64Body(false, false, combine == ShaderInstructionType::SOrB64 ? 0x11u : 0x0fu)));
			const auto& vcc_compare = code.GetInstructions().At(InstructionIndex(code, ShaderInstructionType::VCmpGeF32));
			const auto& sgpr_compare = code.GetInstructions().At(InstructionIndex(code, ShaderInstructionType::VCmpEqF32));
			Check(vcc_compare.dst.type == ShaderOperandType::VccLo && vcc_compare.dst.size == 2 &&
			          sgpr_compare.dst.type == ShaderOperandType::Sgpr && sgpr_compare.dst.register_id == 40 && sgpr_compare.dst.size == 2,
			      "the fixture defines a two-word VCC comparison and an independent SGPR mask comparison");
			CheckAnd64VccTuple(code, ShaderOperandType::Sgpr, 40, combine);
			for (uint32_t width: {32u, 64u})
			{
				const auto front = ShaderProveNggFrontLaneLocal(code, width);
				Check(front.lane_local, front.reason.IsEmpty() ? "AND64 or OR64 of two uniform masks remains uniform" : front.reason.c_str());
			}
		}
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, And64DoesNotProveUniformityFromAVaryingOrPartialCompareMask)
{
	ASSERT_EXIT(([] {
		Initialize();
		const auto varying = Parse(PrologueThenBody(CompareMaskAnd64Body(false, true)));
		const auto& varying_compare = varying.GetInstructions().At(InstructionIndex(varying, ShaderInstructionType::VCmpEqF32));
		Check(varying_compare.dst.type == ShaderOperandType::Sgpr && varying_compare.dst.register_id == 40 &&
		          varying_compare.src[0].type == ShaderOperandType::Vgpr && varying_compare.src[0].register_id == 5,
		      "the negative tuple combines VCC with an SGPR mask from varying V5");
		CheckAnd64VccTuple(varying, ShaderOperandType::Sgpr, 40);
		const auto varying_front = ShaderProveNggFrontLaneLocal(varying, 64u);
		Check(!varying_front.lane_local && varying_front.reason.ContainsStr("not wave-uniform"),
		      "AND64 cannot make a varying compare mask uniform");
		const auto varying_or = Parse(PrologueThenBody(CompareMaskAnd64Body(false, true, 0x11u)));
		CheckAnd64VccTuple(varying_or, ShaderOperandType::Sgpr, 40, ShaderInstructionType::SOrB64);
		const auto varying_or_front = ShaderProveNggFrontLaneLocal(varying_or, 64u);
		Check(!varying_or_front.lane_local && varying_or_front.reason.ContainsStr("not wave-uniform"),
		      "OR64 cannot make a varying compare mask uniform");

		const auto partial = Parse(PrologueThenBody(CompareMaskAnd64Body(true, false)));
		const auto& partial_compare = partial.GetInstructions().At(InstructionIndex(partial, ShaderInstructionType::VCmpGeF32));
		Check(partial_compare.dst.type == ShaderOperandType::VccLo && partial_compare.src[0].type == ShaderOperandType::Sgpr &&
		          partial_compare.src[0].register_id == 24,
		      "the negative tuple defines VCC with uniform operands only under partial EXEC");
		CheckAnd64VccTuple(partial, ShaderOperandType::Sgpr, 40);
		const auto partial_front = ShaderProveNggFrontLaneLocal(partial, 64u);
		Check(!partial_front.lane_local && partial_front.reason.ContainsStr("not wave-uniform"),
		      "AND64 cannot make a partial-EXEC compare mask uniform after EXEC is restored");
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, ASelectByAUniformMaskIsUniform)
{
	ASSERT_EXIT(([] {
		Initialize();
		for (const bool varying: {false, true})
		{
			Words body;
			body.push_back(0xb0000000u | (24u << 16u) | 3u); // s_movk_i32 s24, 3
			const auto mask = VopcSdwaF32(0x06, true, 0u, varying ? 5u : 24u, varying, Inline(0), false);
			body.insert(body.end(), mask.begin(), mask.end()); // v_cmp_ge_f32 vcc, s24-or-v5, 0
			Vop1(body, 1, 14, Inline(0));                      // v_mov_b32 v14, 0
			Vop2(body, 1, 13, Inline(1), 14);                  // v_cndmask_b32 v13, 1, v14, vcc
			Append(body, Vopc(0xc5, Inline(0), 13u));          // v_cmp_ne_u32 vcc, 0, v13
			Sopp(body, 6, 0);                                  // s_cbranch_vccz
			Exp(body, 12, 15, true, 13, 13, 13, 13);
			Sopp(body, 1);
			const auto front = ShaderProveNggFrontLaneLocal(Parse(PrologueThenBody(body)), 64u);
			Check(front.lane_local == !varying, varying ? "a varying mask selects per lane" : front.reason.c_str());
		}
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, And64WithExecAndAUniformMaskRequiresFullExec)
{
	ASSERT_EXIT(([] {
		Initialize();
		const auto code = Parse(PrologueThenBody(ExecAndUniformMaskUnderPartialExecBody()));
		CheckAnd64VccTuple(code, ShaderOperandType::ExecLo, 0);
		const auto front = ShaderProveNggFrontLaneLocal(code, 64u);
		Check(!front.lane_local && front.reason.ContainsStr("not wave-uniform"),
		      "EXEC ANDed with a uniform compare mask under partial EXEC is not a uniform VCC proof");
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, VmacF32PreservesItsVaryingOldDestinationForUniformity)
{
	ASSERT_EXIT(([] {
		Initialize();
		const auto varying = Parse(PrologueThenBody(VmacF32OldDestinationBody(5u)));
		const auto& mac = varying.GetInstructions().At(InstructionIndex(varying, ShaderInstructionType::VMacF32));
		Check(mac.dst.type == ShaderOperandType::Vgpr && mac.dst.register_id == 5 && mac.src_num == 2 &&
		          mac.src[0].type == ShaderOperandType::Sgpr && mac.src[0].register_id == 24 &&
		          mac.src[1].type == ShaderOperandType::Vgpr && mac.src[1].register_id == 20,
		      "the fixture decodes to an FMA with two explicit inputs and a VGPR destination");
		const auto& compare = varying.GetInstructions().At(InstructionIndex(varying, ShaderInstructionType::VCmpGtF32));
		Check(compare.src_num == 2 && compare.src[0].type == ShaderOperandType::Sgpr && compare.src[0].register_id == 26 &&
		          compare.src[1].type == ShaderOperandType::Vgpr && compare.src[1].register_id == 5,
		      "the follow-up comparison reads the FMA VGPR destination");
		const auto varying_front = ShaderProveNggFrontLaneLocal(varying, 64u);
		Check(!varying_front.lane_local && varying_front.reason.ContainsStr("not wave-uniform"),
		      "uniform FMA inputs do not erase the varying old destination");
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, VmacF32RejectsItsUndefinedOldDestination)
{
	ASSERT_EXIT(([] {
		Initialize();
		const auto undefined = Parse(PrologueThenBody(VmacF32OldDestinationBody(21u)));
		const auto& mac = undefined.GetInstructions().At(InstructionIndex(undefined, ShaderInstructionType::VMacF32));
		Check(mac.dst.type == ShaderOperandType::Vgpr && mac.dst.register_id == 21 && mac.src_num == 2 &&
		          mac.src[0].type == ShaderOperandType::Sgpr && mac.src[0].register_id == 24 &&
		          mac.src[1].type == ShaderOperandType::Vgpr && mac.src[1].register_id == 20,
		      "the undefined fixture still decodes to an FMA with a VGPR destination");
		const auto& compare = undefined.GetInstructions().At(InstructionIndex(undefined, ShaderInstructionType::VCmpGtF32));
		Check(compare.src_num == 2 && compare.src[0].type == ShaderOperandType::Sgpr && compare.src[0].register_id == 26 &&
		          compare.src[1].type == ShaderOperandType::Vgpr && compare.src[1].register_id == 21,
		      "the follow-up comparison reads the FMA VGPR destination");
		const auto undefined_front = ShaderProveNggFrontLaneLocal(undefined, 64u);
		Check(!undefined_front.lane_local && undefined_front.reason.ContainsStr("before it is defined"),
		      "the implicit FMA destination is a read before its first definition");
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, RefusesLaunchDataInTheBodyAndNonUniformBranches)
{
	ASSERT_EXIT(([] {
		Initialize();
		const auto leak = Parse(PrologueThenBody(FetchBody(true, true)));
		const auto leaked = ShaderProveNggFrontLaneLocal(leak, 64u);
		Check(!leaked.lane_local && leaked.reason.ContainsStr("launch-dependent scalar"), "wave info read as vector data");
		const auto divergent = Parse(PrologueThenBody(FetchBody(false)));
		const auto diverged  = ShaderProveNggFrontLaneLocal(divergent, 64u);
		Check(!diverged.lane_local && diverged.reason.ContainsStr("not wave-uniform"), "a per-lane comparison cannot steer a branch");
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, ARedefinedWaveWordStopsBeingLaunchDependent)
{
	ASSERT_EXIT(([] {
		Initialize();
		// s3 held the counts; a scalar load replaces it, so reading it afterwards is a
		// read of ordinary data. Without the load it is a read of the counts.
		for (bool reload: {true, false})
		{
			Words body;
			if (reload) { body.insert(body.end(), {0xf4200008u | (3u << 6u), 0xfa000004u}); } // s_buffer_load_dword s3, s[16:19], 4
			Sopp(body, 12, 0xc07f);
			Vop1(body, 1, 13, 3u);                                                     // v_mov_b32 v13, s3
			Exp(body, 12, 15, true, 13, 13, 13, 13);
			Sopp(body, 1);
			const auto code  = Parse(PrologueThenBody(body));
			const auto front = ShaderProveNggFrontLaneLocal(code, 64u);
			Check(front.lane_local == reload, reload ? "a redefined word is clean" : "the counts cannot reach a vector");
		}
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, BodyRefusesSelectsBackEdgesMaskNumbersUndefinedInputsAndExecRewrites)
{
	ASSERT_EXIT(([] {
		Initialize();
		const auto refused = [](const Words& body, const char* reason, const char* why) {
			const auto front = ShaderProveNggFrontLaneLocal(Parse(PrologueThenBody(body)), 64u);
			Check(!front.lane_local && front.reason.ContainsStr(reason), why);
		};
		Words select_by_wave_scc;
		Sop2(select_by_wave_scc, 11, 106, kExecLoReg, Inline(0)); // SCC is still the prologue's: launch dependent
		Exp(select_by_wave_scc, 12, 15, true, 5, 5, 5, 5);
		Sopp(select_by_wave_scc, 1);
		refused(select_by_wave_scc, "launch-dependent SCC", "select by wave SCC");

		Words mask_number;
		Sop2(mask_number, 0, 24, kExecLoReg, Inline(1)); // s_add_u32 s24, exec_lo, 1
		Exp(mask_number, 12, 15, true, 5, 5, 5, 5);
		Sopp(mask_number, 1);
		refused(mask_number, "mask observed as a number", "mask as a number");

		Words back_edge;
		Vop1(back_edge, 1, 13, Inline(0));
		Sopp(back_edge, 2, 0xffff); // s_branch -1
		Exp(back_edge, 12, 15, true, 13, 13, 13, 13);
		Sopp(back_edge, 1);
		refused(back_edge, "does not reach its terminator", "back edge without an exit");

		Words undefined;
		Exp(undefined, 12, 15, true, 30, 30, 30, 30);
		Sopp(undefined, 1);
		refused(undefined, "before it is defined", "undefined vertex input");

		Words exec_rewrite;
		Sop1(exec_rewrite, 4, kExecLoReg, 20); // s_mov_b64 exec, s[20:21]
		Exp(exec_rewrite, 12, 15, true, 5, 5, 5, 5);
		Sopp(exec_rewrite, 1);
		refused(exec_rewrite, "EXEC", "EXEC rewrite");
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

// An if/else over a per-lane compare in the body: s_mov_b64 s[40:41], exec; v_cmpx_ne_u32 1, v5; skip the then
// block when no lane is left; then; s_andn2_b64 exec, s[40:41], exec; skip the else block; else; restore EXEC.
Words IfElseBody(const Words& then_block, const Words& else_block, const Words& after_restore)
{
	Words body;
	Sop1(body, 4, 40, kExecLoReg);                                      // s_mov_b64 s[40:41], exec
	Append(body, Vopc(0xd5, Inline(1), 5u));                            // v_cmpx_ne_u32 1, v5
	Sopp(body, 8, static_cast<uint32_t>(then_block.size()));            // s_cbranch_execz over the then block
	Append(body, then_block);
	Sop2(body, 0x15, kExecLoReg, 40, kExecLoReg);                       // s_andn2_b64 exec, s[40:41], exec
	Sopp(body, 8, static_cast<uint32_t>(else_block.size()));            // s_cbranch_execz over the else block
	Append(body, else_block);
	Sop1(body, 4, kExecLoReg, 40);                                      // s_mov_b64 exec, s[40:41]
	Append(body, after_restore);
	Exp(body, 12, 15, true, 13, 13, 13, 13);                            // exp pos0 v13
	Sopp(body, 1);
	return body;
}

// VOP3 v_writelane_b32 / v_readlane_b32: VDST holds the VGPR (write) or the SGPR (read).
void LaneMove(Words& words, uint32_t opcode, uint32_t dst, uint32_t src0, uint32_t lane)
{
	words.push_back(0xd4000000u | (opcode << 16u) | dst);
	words.push_back(src0 | (lane << 9u));
}

// A compiler spill moves one scalar through a constant lane of a VGPR and back.
Words ScalarSpillBody(uint32_t spilled, uint32_t read_lane)
{
	Words body;
	body.push_back(0xb0000000u | (24u << 16u) | 72u); // s_movk_i32 s24, 72
	LaneMove(body, 0x361, 20, spilled, Inline(2));    // v_writelane_b32 v20, s<spilled>, 2
	LaneMove(body, 0x360, 25, 256u + 20u, read_lane); // v_readlane_b32 s25, v20, <lane>
	Vop1(body, 5, 13, 25);                            // v_cvt_f32_i32 v13, s25
	Exp(body, 12, 15, true, 13, 13, 13, 13);          // exp pos0 v13 done
	Sopp(body, 1);                                    // s_endpgm
	return body;
}

TEST(EmulatorNggFront, AStaticScalarSpillThroughAVgprLaneExchangesNoLane)
{
	ASSERT_EXIT(([] {
		Initialize();
		const auto spill = ShaderProveNggFrontLaneLocal(Parse(PrologueThenBody(ScalarSpillBody(24u, Inline(2)))), 64u);
		if (!spill.lane_local) { std::fprintf(stderr, "refused: %s\n", spill.reason.c_str()); }
		Check(spill.lane_local, "the read yields the spilled scalar in every lane");

		const auto dynamic = ShaderProveNggFrontLaneLocal(Parse(PrologueThenBody(ScalarSpillBody(24u, 24u))), 64u);
		Check(!dynamic.lane_local && dynamic.reason.ContainsStr("lane exchange"), "a run-time lane index is a real exchange");

		const auto wave_info = ShaderProveNggFrontLaneLocal(Parse(PrologueThenBody(ScalarSpillBody(3u, Inline(2)))), 64u);
		Check(!wave_info.lane_local && wave_info.reason.ContainsStr("launch-dependent"), "the slot keeps the launch dependence");
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, AnIfElseThatDefinesBothArmsDefinesTheVgprForEveryLane)
{
	ASSERT_EXIT(([] {
		Initialize();
		Words then_block;
		Vop1(then_block, 1, 13, Inline(0)); // v_mov_b32 v13, 0
		Words else_block;
		Vop1(else_block, 1, 13, 256u + 5u); // v_mov_b32 v13, v5
		const auto both = ShaderProveNggFrontLaneLocal(Parse(PrologueThenBody(IfElseBody(then_block, else_block, {}))), 64u);
		Check(both.lane_local, "the then and else halves of one split cover the lanes they split");
		Words other;
		Vop1(other, 1, 14, 256u + 5u); // v_mov_b32 v14, v5: the else arm leaves v13 undefined
		const auto one = ShaderProveNggFrontLaneLocal(Parse(PrologueThenBody(IfElseBody(then_block, other, {}))), 64u);
		Check(!one.lane_local && one.reason.ContainsStr("before it is defined"), "one arm alone defines half the lanes");
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, AScalarAnExecBranchMaySkipIsLaunchDependentAfterTheJoin)
{
	ASSERT_EXIT(([] {
		Initialize();
		Words then_block;
		Vop1(then_block, 1, 13, Inline(0));                                      // v_mov_b32 v13, 0
		then_block.push_back(0xb0000000u | (24u << 16u) | 7u);                   // s_movk_i32 s24, 7
		Words else_block;
		Vop1(else_block, 1, 13, 256u + 5u);
		Words read_after;
		Vop1(read_after, 1, 13, 24u);                                            // v_mov_b32 v13, s24
		// The guest runs the then block once any lane of the wave takes it, the host once any lane of the subgroup
		// does: s24 differs between them after the join.
		const auto front = ShaderProveNggFrontLaneLocal(Parse(PrologueThenBody(IfElseBody(then_block, else_block, read_after))), 64u);
		Check(!front.lane_local && front.reason.ContainsStr("launch-dependent scalar"), "a scalar the region may skip");
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, ABufferAddressNeedsOneVgprPerEnabledPart)
{
	ASSERT_EXIT(([] {
		Initialize();
		Words body;
		Vop1(body, 1, 0, Inline(0)); // v_mov_b32 v0, 0: the only defined address word
		Exp(body, 12, 15, true, 0, 0, 0, 0);
		Sopp(body, 1);
		for (int part = 0; part < 3; ++part)
		{
			// part 0: OFFEN only; 1: IDXEN only; 2: IDXEN and OFFEN (the pair needs v1 too).
			auto code = Parse(PrologueThenBody(body));
			ShaderInstruction load {};
			load.type        = ShaderInstructionType::BufferLoadDwordx4;
			load.dst         = {.type = ShaderOperandType::Vgpr, .register_id = 0, .size = 4};
			load.src[0]      = {.type = ShaderOperandType::Vgpr, .register_id = 0, .size = part == 2 ? 2 : 1};
			load.src[1]      = {.type = ShaderOperandType::Sgpr, .register_id = 16, .size = 4};
			load.src[2]      = {.type = ShaderOperandType::IntegerInlineConstant, .size = 0};
			load.src_num     = 3;
			const auto export_index = InstructionIndex(code, ShaderInstructionType::VMovB32) + 1u; // after the only address word is defined
			load.pc           = code.GetInstructions().At(export_index).pc;
			load.buffer_offen = part != 1;
			load.buffer_idxen = part != 0;
			code.GetInstructions().InsertAt(export_index, load);
			const auto front = ShaderProveNggFrontLaneLocal(code, 64u);
			Check(front.lane_local == (part != 2), part == 2 ? "the offset half of a pair must be defined" : "a single address word is enough");
		}
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, ASampleAddressNeedsOnlyTheCoordinatesOfItsDim)
{
	ASSERT_EXIT(([] {
		Initialize();
		Words body;
		Vop1(body, 1, 0, Inline(0)); // v_mov_b32 v0, 0
		Vop1(body, 1, 1, Inline(0)); // v_mov_b32 v1, 0: v2 stays undefined
		Exp(body, 12, 15, true, 0, 0, 0, 0);
		Sopp(body, 1);
		for (const uint8_t dim: {uint8_t {1}, uint8_t {5}})
		{
			// The decoded vaddr range is v[0:2] for both; a 2D sample reads x, y and a 2D-array one also the slice.
			auto code = Parse(PrologueThenBody(body));
			ShaderInstruction sample {};
			sample.type           = ShaderInstructionType::ImageSampleLz;
			sample.dst            = {.type = ShaderOperandType::Vgpr, .register_id = 4, .size = 4};
			sample.src[0]         = {.type = ShaderOperandType::Vgpr, .register_id = 0, .size = 3};
			sample.src[1]         = {.type = ShaderOperandType::Sgpr, .register_id = 32, .size = 8};
			sample.src[2]         = {.type = ShaderOperandType::Sgpr, .register_id = 40, .size = 4};
			sample.src_num        = 3;
			sample.mimg_dimension = dim;
			sample.mimg_dmask     = 0xfu;
			const auto export_index = InstructionIndex(code, ShaderInstructionType::VMovB32, 1u) + 1u;
			sample.pc               = code.GetInstructions().At(export_index).pc;
			code.GetInstructions().InsertAt(export_index, sample);
			const auto front = ShaderProveNggFrontLaneLocal(code, 64u);
			Check(front.lane_local == (dim == 1u), dim == 1u ? "a 2D sample does not read the third word" : "a 2D-array sample reads its slice");
		}
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, APrologueThatIsNotCountExactIsRefusedBeforeTheBody)
{
	ASSERT_EXIT(([] {
		Initialize();
		// A constant 32-bit EXEC mask is right for three vertices only.
		auto words = Fixture(3, 1, true);
		const auto code = Parse(words);
		const auto front = ShaderProveNggFrontLaneLocal(code, 32u);
		Check(!front.lane_local && front.rejection != ShaderNggPassthroughRejection::None, "count-specific EXEC is refused");
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, GeneratedModuleLaunchesEveryLiveLaneOfTheSubgroup)
{
	ASSERT_EXIT(([] {
		Initialize();
		const auto code = Parse(Fixture());
		ShaderVertexInputInfo input {};
		input.gs_prolog = true;
		input.position1_usage = ShaderVertexPosition1Usage::RenderTargetLayer;
		const auto source = SpirvGenerateSource(code, &input, nullptr, nullptr);
		Check(!source.IsEmpty(), "complete module source");
		// The prologue's EXEC = low (s3 & 0xff) bits must keep every live invocation of the subgroup.
		const char* sequence = "%ngg_wave_msb = OpGroupNonUniformBallotFindMSB %uint %uint_3 %native_initial_ballot\n"
		                       "%ngg_wave_lanes = OpIAdd %uint %ngg_wave_msb %uint_1\n"
		                       "%ngg_wave_primitives = OpShiftLeftLogical %uint %ngg_wave_lanes %uint_8\n"
		                       "%ngg_wave_info = OpBitwiseOr %uint %ngg_wave_primitives %ngg_wave_lanes\n"
		                       "OpStore %s3 %ngg_wave_info\n";
		Check(source.FindIndex(sequence) != Core::STRING8_INVALID_INDEX, "s3 counts every lane up to the highest live one");
		Check(source.FindIndex("OpStore %s3 %uint_0x00000101") == Core::STRING8_INVALID_INDEX,
		      "no one-lane wave whose EXEC would drop every invocation but subgroup lane 0");
		const auto ballot = source.FindIndex("%native_initial_ballot");
		const auto info   = source.FindIndex("OpStore %s3 %ngg_wave_info");
		Check(ballot != Core::STRING8_INVALID_INDEX && ballot < info, "s3 is derived after the live-lane ballot");
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

namespace {

constexpr uint32_t kVccReg = 106u;

// s24 = 72 and v12 = s24 in every lane, v13 = 0; then `under` runs under the lanes where v5 != 1, EXEC is restored
// from s[40:41], `after_restore` runs, and v13 is exported.
Words PartialExecBody(const Words& under, const Words& after_restore)
{
	Words body;
	body.push_back(0xb0000000u | (24u << 16u) | 72u); // s_movk_i32 s24, 72
	Vop1(body, 5, 12, 24u);                            // v_cvt_f32_i32 v12, s24
	Vop1(body, 1, 13, Inline(0));                      // v_mov_b32 v13, 0
	Sop1(body, 4, 40, kExecLoReg);                     // s_mov_b64 s[40:41], exec
	Append(body, Vopc(0xd5, Inline(1), 5u));           // v_cmpx_ne_u32 1, v5
	Append(body, under);
	Sop1(body, 4, kExecLoReg, 40);                     // s_mov_b64 exec, s[40:41]
	Append(body, after_restore);
	Exp(body, 12, 15, true, 13, 13, 13, 13);           // exp pos0 v13 done
	Sopp(body, 1);                                     // s_endpgm
	return body;
}

ShaderNggFrontProof ProvePartialExec(const Words& under, const Words& after_restore = {})
{
	return ShaderProveNggFrontLaneLocal(Parse(PrologueThenBody(PartialExecBody(under, after_restore))), 64u);
}

class ScopedShaderValidation final: public Config::ConfigSource
{
public:
	ScopedShaderValidation(): m_previous(Config::ShaderValidationEnabled()) { Config::Load(*this); }
	~ScopedShaderValidation() override
	{
		m_enabled = m_previous;
		Config::Load(*this);
	}
	bool Has(const Core::String& key) const override { return key == U"ShaderValidationEnabled"; }
	int64_t GetInteger(const Core::String&) const override { return 0; }
	bool GetBool(const Core::String&) const override { return m_enabled; }
	Core::String GetString(const Core::String&) const override { return {}; }

private:
	bool m_previous;
	bool m_enabled = true;
};

// v15 = s24 under the partial EXEC (so uniform for its lanes only), s25 = readfirstlane v15, s26 = s25 * 2.
Words ReadUniformUnderPartialExec()
{
	Words under;
	Vop1(under, 5, 15, 24u);              // v_cvt_f32_i32 v15, s24
	Vop1(under, 2, 25, 256u + 15u);       // v_readfirstlane_b32 s25, v15
	Sop2(under, 0x26, 26, 25, Inline(2)); // s_mul_i32 s26, s25, 2
	return under;
}

} // namespace

// EXEC is saved to `save` with s_mov_b32, narrowed by v_cmpx and restored with s_mov_b32; v13 is first written under
// the restored EXEC and then exported. The one-word copies are the whole lane mask only in a wave32 program. With
// `write_next`, the scalar word after the copy is overwritten while the copy is live.
Words OneWordSavedExecBody(uint32_t save, bool write_next)
{
	Words body;
	body.push_back(0xb0000000u | (24u << 16u) | 72u); // s_movk_i32 s24, 72
	Vop1(body, 5, 12, 24u);                            // v_cvt_f32_i32 v12, s24
	Sop1(body, 3, save, kExecLoReg);                   // s_mov_b32 <save>, exec_lo
	if (write_next) { Sop1(body, 3, save + 1u, Inline(7)); } // s_mov_b32 <save + 1>, 7
	Append(body, Vopc(0xd5, Inline(1), 5u));           // v_cmpx_ne_u32 1, v5
	Sop1(body, 3, kExecLoReg, save);                   // s_mov_b32 exec_lo, <save>
	Vop1(body, 1, 13, Inline(3));                      // v_mov_b32 v13, 3 under the restored EXEC
	Exp(body, 12, 15, true, 13, 13, 13, 13);           // exp pos0 v13 done
	Sopp(body, 1);                                     // s_endpgm
	return body;
}

TEST(EmulatorNggFront, AOneWordExecCopyRestoresTheWholeWave32MaskOnly)
{
	ASSERT_EXIT(([] {
		Initialize();
		for (const auto& [save, write_next]: {std::pair {40u, false}, std::pair {kVccReg, false}, std::pair {40u, true}})
		{
			const auto code     = Parse(PrologueThenBody(OneWordSavedExecBody(save, write_next)));
			const auto admitted = ShaderProveNggFrontLaneLocal(code, 32u);
			Check(admitted.lane_local, admitted.reason.IsEmpty() ? "a wave32 one-word EXEC copy restores every lane" : admitted.reason.c_str());
			// In a wave64 the copy holds the low 32 lanes only, so the write after the restore leaves lanes undefined.
			Check(!ShaderProveNggFrontLaneLocal(code, 64u).lane_local, "a wave64 low-word copy does not restore EXEC");
		}
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

// VCC_HI holds a scalar number across a VCC compare; a select picks it and a vector instruction reads it as a number.
Words ScalarInVccHiAcrossACompareBody()
{
	Words body;
	body.push_back(0xb0000000u | (24u << 16u) | 72u); // s_movk_i32 s24, 72
	Vop1(body, 5, 12, 24u);                            // v_cvt_f32_i32 v12, s24
	Sop1(body, 3, kVccReg + 1u, Inline(5));            // s_mov_b32 vcc_hi, 5
	Append(body, Vopc(0xc5, Inline(1), 5u));           // v_cmp_ne_u32 vcc, 1, v5
	Append(body, Sopc(6, 24, Inline(0)));              // s_cmp_eq_u32 s24, 0
	Sop1(body, 3, 7, Inline(3));                       // s_mov_b32 s7, 3
	Sop2(body, 0x0a, 7, 7, kVccReg + 1u);              // s_cselect_b32 s7, s7, vcc_hi
	Vop2(body, 3, 12, 7u, 12u);                        // v_add_f32 v12, s7, v12 reads the selected number
	Exp(body, 12, 15, true, 12, 12, 12, 12);           // exp pos0 v12 done
	Sopp(body, 1);                                     // s_endpgm
	return body;
}

TEST(EmulatorNggFront, AWave32CompareLeavesVccHiAnOrdinaryScalar)
{
	ASSERT_EXIT(([] {
		Initialize();
		const auto code = Parse(PrologueThenBody(ScalarInVccHiAcrossACompareBody()));
		const auto& select = code.GetInstructions().At(InstructionIndex(code, ShaderInstructionType::SCselectB32));
		Check(select.src[1].type == ShaderOperandType::VccHi, "the fixture selects VCC_HI");
		const auto admitted = ShaderProveNggFrontLaneLocal(code, 32u);
		Check(admitted.lane_local, admitted.reason.IsEmpty() ? "a wave32 compare writes VCC_LO only" : admitted.reason.c_str());
		// A wave64 compare writes the whole pair, so VCC_HI then holds lane bits.
		Check(!ShaderProveNggFrontLaneLocal(code, 64u).lane_local, "a wave64 compare makes VCC_HI a mask");
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, AReadfirstlaneUnderPartialExecHoldsForTheLanesOfThatExecOnly)
{
	ASSERT_EXIT(([] {
		Initialize();
		auto inside = ReadUniformUnderPartialExec();
		Vop2(inside, 3, 13, 26u, 13u); // v_add_f32 v13, s26, v13 under the same EXEC
		const auto accepted = ProvePartialExec(inside);
		if (!accepted.lane_local) { std::fprintf(stderr, "refused: %s\n", accepted.reason.c_str()); }
		Check(accepted.lane_local, "every subgroup lane of EXEC reads the value its EXEC lanes share");

		Words outside;
		Vop2(outside, 3, 13, 26u, 13u); // the same add after EXEC is restored
		const auto restored = ProvePartialExec(ReadUniformUnderPartialExec(), outside);
		Check(!restored.lane_local && restored.reason.ContainsStr("outside the EXEC"), "lanes outside EXEC may read another value");

		auto branch = ReadUniformUnderPartialExec();
		Append(branch, Sopc(6, 26, Inline(0))); // s_cmp_eq_u32 s26, 0
		Sopp(branch, 4, 0);                     // s_cbranch_scc0 to the next instruction
		const auto steered = ProvePartialExec(branch);
		Check(!steered.lane_local && steered.reason.ContainsStr("SCC branch"), "a subgroup may branch where its wave does not");

		Words varying;
		Vop1(varying, 1, 15, 256u + 5u);        // v_mov_b32 v15, v5: differs between the lanes of EXEC
		Vop1(varying, 2, 25, 256u + 15u);       // v_readfirstlane_b32 s25, v15
		const auto exchange = ProvePartialExec(varying);
		Check(!exchange.lane_local && exchange.reason.ContainsStr("lane exchange"), "a varying VGPR is a lane exchange");

		Words other_half;
		Vop1(other_half, 5, 15, 24u);                     // v15 uniform for the lanes where v5 != 1
		Sop2(other_half, 0x15, kExecLoReg, 40, kExecLoReg); // s_andn2_b64 exec, s[40:41], exec: the lanes where v5 == 1
		Vop1(other_half, 2, 25, 256u + 15u);              // v_readfirstlane_b32 s25, v15
		const auto flipped = ProvePartialExec(other_half);
		Check(!flipped.lane_local && flipped.reason.ContainsStr("lane exchange"), "the other half of the split never held v15");
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, ACompareMaskSplitsExecIntoHalvesThatCoverIt)
{
	ASSERT_EXIT(([] {
		Initialize();
		for (const uint32_t saveexec: {0x24u, 0x37u}) // s_and_saveexec_b64 (then first), s_andn1_saveexec_b64 (else first)
		{
			Words body;
			Append(body, Vopc(0xc5, Inline(1), 5u));             // v_cmp_ne_u32 vcc, 1, v5
			Sop1(body, saveexec, 40, kVccReg);                   // s[40:41] = EXEC; EXEC = vcc & EXEC (or ~vcc & EXEC)
			Vop1(body, 1, 13, Inline(0));                        // v_mov_b32 v13, 0
			Sop2(body, 0x15, kExecLoReg, 40, kExecLoReg);        // s_andn2_b64 exec, s[40:41], exec: the other half
			Vop1(body, 1, 13, 256u + 5u);                        // v_mov_b32 v13, v5
			Sop1(body, 4, kExecLoReg, 40);                       // s_mov_b64 exec, s[40:41]
			Exp(body, 12, 15, true, 13, 13, 13, 13);
			Sopp(body, 1);
			const auto front = ShaderProveNggFrontLaneLocal(Parse(PrologueThenBody(body)), 64u);
			if (!front.lane_local) { std::fprintf(stderr, "refused: %s\n", front.reason.c_str()); }
			Check(front.lane_local, "the two halves of one compare define v13 for every lane");
		}
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, AUniformCompareUnderPartialExecSteersAVccBranchForTheLanesOfThatExec)
{
	ASSERT_EXIT(([] {
		Initialize();
		const auto branch_over = [](const Words& arm, const Words& after_join, uint32_t compare_vgpr) {
			Words under;
			Append(under, Vopc(0xc5, 24u, compare_vgpr));       // v_cmp_ne_u32 vcc, s24, v<compare_vgpr>
			Sopp(under, 6, static_cast<uint32_t>(arm.size()));  // s_cbranch_vccz over the arm
			Append(under, arm);
			Append(under, after_join);
			return ProvePartialExec(under);
		};
		Words arm;
		Vop1(arm, 1, 13, 256u + 5u); // v_mov_b32 v13, v5
		const auto uniform = branch_over(arm, {}, 12u);
		if (!uniform.lane_local) { std::fprintf(stderr, "refused: %s\n", uniform.reason.c_str()); }
		Check(uniform.lane_local, "every lane of EXEC holds the same compare bit");

		const auto varying = branch_over(arm, {}, 5u);
		Check(!varying.lane_local && varying.reason.ContainsStr("not wave-uniform"), "a per-lane compare is still refused");

		Words scalar_arm;
		scalar_arm.push_back(0xb0000000u | (26u << 16u) | 7u); // s_movk_i32 s26, 7
		Words read_scalar;
		Vop1(read_scalar, 1, 13, 26u);                          // v_mov_b32 v13, s26
		const auto skipped = branch_over(scalar_arm, read_scalar, 12u);
		Check(!skipped.lane_local && skipped.reason.ContainsStr("launch-dependent scalar"), "a subgroup without EXEC lanes may skip the arm");

		Words vector_arm;
		Vop1(vector_arm, 1, 14, Inline(0));                     // v_mov_b32 v14, 0
		Words read_vector;
		Vop1(read_vector, 1, 13, 256u + 14u);                   // v_mov_b32 v13, v14
		const auto one_edge = branch_over(vector_arm, read_vector, 12u);
		Check(!one_edge.lane_local && one_edge.reason.ContainsStr("before it is defined"), "the lanes of EXEC take either edge");

		const auto copied_over = [](uint32_t compare_vgpr) {
			Words under;
			under.push_back(0xd4000000u | (0xc5u << 16u) | 50u); // v_cmp_ne_u32 s[50:51], s24, v<compare_vgpr>
			under.push_back(24u | ((256u + compare_vgpr) << 9u));
			Sop1(under, 4, kVccReg, 50);                          // s_mov_b64 vcc, s[50:51]
			Sopp(under, 6, 1);                                    // s_cbranch_vccz over one word
			Vop1(under, 1, 13, 256u + 5u);                        // v_mov_b32 v13, v5
			return ProvePartialExec(under);
		};
		const auto copied = copied_over(12u);
		if (!copied.lane_local) { std::fprintf(stderr, "refused: %s\n", copied.reason.c_str()); }
		Check(copied.lane_local, "a copy of the compare pair steers the branch as the compare does");
		const auto copied_varying = copied_over(5u);
		Check(!copied_varying.lane_local && copied_varying.reason.ContainsStr("not wave-uniform"), "a copied per-lane compare is still refused");
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, AScopedReadfirstlaneAndAPartialExecVccBranchEmitPackedCode)
{
	ASSERT_EXIT(([] {
		Initialize();
		ScopedShaderValidation validation;
		Check(Config::ShaderValidationEnabled(), "validation is on");
		auto under = ReadUniformUnderPartialExec();
		Vop2(under, 3, 13, 26u, 13u);              // v_add_f32 v13, s26, v13
		Append(under, Vopc(0xc5, 24u, 12u));       // v_cmp_ne_u32 vcc, s24, v12
		Sopp(under, 6, 1);                         // s_cbranch_vccz over one word
		Vop1(under, 1, 13, 256u + 5u);             // v_mov_b32 v13, v5
		const auto code = Parse(PrologueThenBody(PartialExecBody(under, {})));
		ShaderVertexInputInfo input {};
		input.gs_prolog       = true;
		input.position1_usage = ShaderVertexPosition1Usage::RenderTargetLayer;
		input.native_wave     = Generic(code, 64u);
		const auto stages = Stages(kNggPassthroughStages);
		const ShaderNggFrontVerdict verdict;
		Check(!ShaderApplyNggFrontProof(&input.native_wave, code, &stages, verdict) &&
		          input.native_wave.proof == ShaderNativeWaveProof::LaneLocal,
		      "the body is lane-local");
		const auto source = SpirvGenerateSource(code, &input, nullptr, nullptr);
		// The read takes the first EXEC lane of the packed mask; the branch decides on both words of the packed VCC,
		// since the compare holds only EXEC lanes and they may all sit in the high word.
		Check(source.FindIndex("OpGroupNonUniformBroadcast %uint %uint_3 %t0_") != Core::STRING8_INVALID_INDEX, "first EXEC lane read");
		Check(source.FindIndex("OpLoad %uint %vcc_hi") != Core::STRING8_INVALID_INDEX, "the VCC branch reads the high word");
		Kyty::Vector<uint32_t> binary;
		String8                error;
		if (!ShaderToolchain::Run(source, &binary, &error) || binary.IsEmpty())
		{
			std::fprintf(stderr, "%s\n", error.c_str());
			std::_Exit(3);
		}
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

namespace {

// EXEC is saved in s[40:41] and spilled to lanes 0 and 1 of v20; v13 is written under a per-lane EXEC; EXEC is
// restored from the lanes <low> and <high> of v20 and v13 is exported.
Words SpilledExecBody(int low_lane, int high_lane)
{
	Words body;
	Vop1(body, 1, 13, Inline(0));                                // v_mov_b32 v13, 0
	Sop1(body, 4, 40, kExecLoReg);                               // s_mov_b64 s[40:41], exec
	LaneMove(body, 0x361, 20, 40, Inline(0));                    // v_writelane_b32 v20, s40, 0
	LaneMove(body, 0x361, 20, 41, Inline(1));                    // v_writelane_b32 v20, s41, 1
	Append(body, Vopc(0xd5, Inline(1), 5u));                     // v_cmpx_ne_u32 1, v5
	Vop1(body, 1, 13, 256u + 5u);                                // v_mov_b32 v13, v5
	LaneMove(body, 0x360, 42, 256u + 20u, Inline(low_lane));     // v_readlane_b32 s42, v20, <low>
	LaneMove(body, 0x360, 43, 256u + 20u, Inline(high_lane));    // v_readlane_b32 s43, v20, <high>
	Sop1(body, 4, kExecLoReg, 42);                               // s_mov_b64 exec, s[42:43]
	Exp(body, 12, 15, true, 13, 13, 13, 13);                     // exp pos0 v13 done
	Sopp(body, 1);                                               // s_endpgm
	return body;
}

} // namespace

TEST(EmulatorNggFront, AnExecSavedThroughASpillSlotRestoresTheWholeExec)
{
	ASSERT_EXIT(([] {
		Initialize();
		const auto front = ShaderProveNggFrontLaneLocal(Parse(PrologueThenBody(SpilledExecBody(0, 1))), 64u);
		if (!front.lane_local) { std::fprintf(stderr, "refused: %s\n", front.reason.c_str()); }
		Check(front.lane_local, "the restored pair is the saved EXEC");
		const auto swapped = ShaderProveNggFrontLaneLocal(Parse(PrologueThenBody(SpilledExecBody(1, 0))), 64u);
		if (swapped.lane_local) { std::fprintf(stderr, "swapped admitted\n"); }
		Check(!swapped.lane_local, "swapped words are not the saved EXEC");
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

namespace {

// v13 = 0, then a loop that adds 1.0 to v13 three times under a wave-uniform counter; v13 is exported.
Words UniformLoopBody()
{
	Words body;
	body.push_back(0xb0000000u | (24u << 16u) | 3u); // s_movk_i32 s24, 3
	Vop1(body, 1, 13, Inline(0));                     // v_mov_b32 v13, 0
	Vop2(body, 3, 13, 242, 13);                       // header: v_add_f32 v13, 1.0, v13
	Sop2(body, 2, 24, 24, Inline(-1));                // s_add_i32 s24, s24, -1
	Append(body, Sopc(7, 24, Inline(0)));             // s_cmp_lg_u32 s24, 0
	Sopp(body, 4, 1);                                 // s_cbranch_scc0 over the back edge
	Sopp(body, 2, 0xfffbu);                           // s_branch header
	Exp(body, 12, 15, true, 13, 13, 13, 13);          // exp pos0 v13 done
	Sopp(body, 1);                                    // s_endpgm
	return body;
}

// The same loop closed by its condition: s_cbranch_scc1 back to the header while the counter is nonzero.
Words UniformConditionalBackEdgeBody()
{
	Words body;
	body.push_back(0xb0000000u | (24u << 16u) | 3u); // s_movk_i32 s24, 3
	Vop1(body, 1, 13, Inline(0));                     // v_mov_b32 v13, 0
	Vop2(body, 3, 13, 242, 13);                       // header: v_add_f32 v13, 1.0, v13
	Sop2(body, 2, 24, 24, Inline(-1));                // s_add_i32 s24, s24, -1
	Append(body, Sopc(7, 24, Inline(0)));             // s_cmp_lg_u32 s24, 0
	Sopp(body, 5, 0xfffcu);                           // s_cbranch_scc1 header
	Exp(body, 12, 15, true, 13, 13, 13, 13);          // exp pos0 v13 done
	Sopp(body, 1);                                    // s_endpgm
	return body;
}

// v12 = float(v5), v13 = 0; each lane adds 1.0 to v13 until it reaches v12, leaving the loop once no lane is left;
// `narrowed` runs after each iteration's narrowing. EXEC is restored and v<exported> is exported.
Words LaneExitLoopBody(const Words& narrowed, uint32_t exported)
{
	Words body;
	Vop1(body, 5, 12, 256u + 5u);                     // v_cvt_f32_i32 v12, v5
	Vop1(body, 1, 13, Inline(0));                     // v_mov_b32 v13, 0
	Sop1(body, 4, 40, kExecLoReg);                    // s_mov_b64 s[40:41], exec
	Words loop;
	Vop2(loop, 3, 13, 242, 13);                       // header: v_add_f32 v13, 1.0, v13
	Append(loop, Vopc(0x11, 256u + 13u, 12u));        // v_cmpx_lt_f32 v13, v12
	Append(loop, narrowed);
	Sopp(loop, 8, 1);                                 // s_cbranch_execz over the back edge
	Sopp(loop, 2, static_cast<uint16_t>(-static_cast<int>(loop.size() + 1u))); // s_branch header
	Append(body, loop);
	Sop1(body, 4, kExecLoReg, 40);                    // s_mov_b64 exec, s[40:41]
	Exp(body, 12, 15, true, exported, exported, exported, exported); // exp pos0 v<exported> done
	Sopp(body, 1);                                    // s_endpgm
	return body;
}

// s24 = 3 iterations; each one adds 1.0 to v13 in the lanes where it is below float(v5), under a saved EXEC that it
// restores before the back edge when `restores`. v13 is exported after the loop.
Words NarrowingLoopBody(bool restores)
{
	Words body;
	body.push_back(0xb0000000u | (24u << 16u) | 3u); // s_movk_i32 s24, 3
	Vop1(body, 5, 12, 256u + 5u);                     // v_cvt_f32_i32 v12, v5
	Vop1(body, 1, 13, Inline(0));                     // v_mov_b32 v13, 0
	Words loop;
	Sop1(loop, 4, 40, kExecLoReg);                    // header: s_mov_b64 s[40:41], exec
	Append(loop, Vopc(0x11, 256u + 13u, 12u));        // v_cmpx_lt_f32 v13, v12
	Vop2(loop, 3, 13, 242, 13);                       // v_add_f32 v13, 1.0, v13
	if (restores) { Sop1(loop, 4, kExecLoReg, 40); }  // s_mov_b64 exec, s[40:41]
	Sop2(loop, 2, 24, 24, Inline(-1));                // s_add_i32 s24, s24, -1
	Append(loop, Sopc(7, 24, Inline(0)));             // s_cmp_lg_u32 s24, 0
	Sopp(loop, 4, 1);                                 // s_cbranch_scc0 over the back edge
	Sopp(loop, 2, static_cast<uint16_t>(-static_cast<int>(loop.size() + 1u))); // s_branch header
	Append(body, loop);
	Exp(body, 12, 15, true, 13, 13, 13, 13);          // exp pos0 v13 done
	Sopp(body, 1);                                    // s_endpgm
	return body;
}

} // namespace

TEST(EmulatorNggFront, ALoopThatRestoresItsExecEveryIterationLeavesUnderTheEntryExec)
{
	ASSERT_EXIT(([] {
		Initialize();
		const auto restoring = ShaderProveNggFrontLaneLocal(Parse(PrologueThenBody(NarrowingLoopBody(true))), 64u);
		if (!restoring.lane_local) { std::fprintf(stderr, "refused: %s\n", restoring.reason.c_str()); }
		Check(restoring.lane_local, "every iteration runs the lanes that entered, so the position export is under full EXEC");
		const auto narrowing = ShaderProveNggFrontLaneLocal(Parse(PrologueThenBody(NarrowingLoopBody(false))), 64u);
		Check(!narrowing.lane_local && narrowing.reason.ContainsStr("position export under partial"),
		      "lanes that stop looping leave the export under a partial EXEC");
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, LoopsWithAUniformCounterOrALaneExitAreLaneLocal)
{
	ASSERT_EXIT(([] {
		Initialize();
		const auto prove = [](const Words& body, const char* why) {
			const auto front = ShaderProveNggFrontLaneLocal(Parse(PrologueThenBody(body)), 64u);
			if (!front.lane_local) { std::fprintf(stderr, "%s: %s\n", why, front.reason.c_str()); }
			Check(front.lane_local, why);
		};
		prove(UniformLoopBody(), "every lane runs each iteration of a uniform loop");
		prove(UniformConditionalBackEdgeBody(), "a uniform SCC back edge leaves with every lane");
		// Every iteration runs a subset of the lanes that entered, so a VGPR defined before the loop stays defined.
		prove(LaneExitLoopBody({}, 13u), "lanes leave the loop one by one");
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, AVgprWrittenOnlyByLanesThatKeepLoopingIsUndefinedAfterTheLoop)
{
	ASSERT_EXIT(([] {
		Initialize();
		Words narrowed;
		Vop1(narrowed, 1, 14, 256u + 13u); // v_mov_b32 v14, v13: skipped by lanes that leave at the first iteration
		const auto front = ShaderProveNggFrontLaneLocal(Parse(PrologueThenBody(LaneExitLoopBody(narrowed, 14u))), 64u);
		if (front.lane_local || !front.reason.ContainsStr("before it is defined")) { std::fprintf(stderr, "%s\n", front.reason.c_str()); }
		Check(!front.lane_local && front.reason.ContainsStr("before it is defined"), "v14 is defined for the looping lanes only");
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

namespace {

// v20 = float(v5), v13 = 0, s52 = 3; the maximum of v20 over the lanes where it is positive is stored with an atomic
// at index <index_source>, skipped when no lane is positive or s52 is 0; `after` runs at the join and v13 is exported.
Words WaveMaximumBody(uint32_t compare_opcode, uint32_t index_source, const Words& after)
{
	Words body;
	body.push_back(0xb0000000u | (52u << 16u) | 3u);   // s_movk_i32 s52, 3
	Sop1(body, 4, 44, Inline(0));                       // s_mov_b64 s[44:45], 0: the store's buffer resource
	Sop1(body, 4, 46, Inline(0));                       // s_mov_b64 s[46:47], 0
	Vop1(body, 5, 20, 256u + 5u);                       // v_cvt_f32_i32 v20, v5
	Vop1(body, 1, 13, Inline(0));                       // v_mov_b32 v13, 0
	Append(body, Vopc(compare_opcode, Inline(0), 20u)); // v_cmp_lt_f32 vcc, 0, v20 (opcode 1)
	body.push_back(0xd4000000u | (0xe4u << 16u) | 50u); // v_cmp_gt_u64 s[50:51], vcc, 0: any lane positive
	body.push_back(kVccReg | (Inline(0) << 9u));
	Append(body, Sopc(8, 52, Inline(0)));               // s_cmp_gt_u32 s52, 0
	Sop2(body, 11, kVccReg, kExecLoReg, Inline(0));     // s_cselect_b64 vcc, exec, 0
	Sop2(body, 15, kVccReg, 50, kVccReg);               // s_and_b64 vcc, s[50:51], vcc

	Words region;
	Sop1(region, 0x28, kVccReg, kExecLoReg);            // s_orn2_saveexec_b64 vcc, exec
	Vop2(region, 1, 21, 255, 20);                       // v_cndmask_b32 v21, -inf, v20, vcc
	region.push_back(0xff800000u);
	for (const uint32_t shift: {1u, 2u, 4u, 8u})
	{
		Vop2(region, 0x10, 21, 0xfa, 21);                // v_max_f32_dpp v21, v21, v21 row_shr:<shift>
		region.push_back(21u | ((0x110u + shift) << 8u) | (15u << 24u) | (15u << 28u));
	}
	region.push_back(0xd4000000u | (0x378u << 16u) | (2u << 11u) | 22u); // v_permlanex16_b32 v22, v21, -1, -1
	region.push_back((256u + 21u) | (Inline(-1) << 9u) | (Inline(-1) << 18u));
	Vop2(region, 0x10, 21, 256u + 21u, 22);              // v_max_f32 v21, v21, v22
	Sop1(region, 4, kExecLoReg, kVccReg);               // s_mov_b64 exec, vcc
	LaneMove(region, 0x360, 48, 256u + 21u, Inline(31)); // v_readlane_b32 s48, v21, 31
	LaneMove(region, 0x360, 49, 256u + 21u, Inline(63)); // v_readlane_b32 s49, v21, 63
	Vop2(region, 0x10, 23, 0xf9, 49);                   // v_max_f32_sdwa v23, s48, s49
	region.push_back(48u | (6u << 8u) | (6u << 16u) | (1u << 23u) | (6u << 24u) | (1u << 31u));
	Append(region, Vopc(0x12, 256u + 23u, 20u));        // v_cmpx_eq_f32 v23, v20: the lanes holding the maximum
	Words store;
	Vop1(store, 1, 24, index_source);                   // v_mov_b32 v24, <index>
	store.push_back(0xe0000000u | (0x38u << 18u) | 0x2000u); // buffer_atomic_umax v23, v24, s[44:47], 0 idxen
	store.push_back(24u | (23u << 8u) | ((44u / 4u) << 16u) | (Inline(0) << 24u));
	Sopp(region, 8, static_cast<uint32_t>(store.size())); // s_cbranch_execz over the store
	Append(region, store);
	Sop1(region, 4, kExecLoReg, kVccReg);               // s_mov_b64 exec, vcc

	Sopp(body, 6, static_cast<uint32_t>(region.size())); // s_cbranch_vccz to the join
	Append(body, region);
	Append(body, after);
	Exp(body, 12, 15, true, 13, 13, 13, 13);            // exp pos0 v13 done
	Sopp(body, 1);                                      // s_endpgm
	return body;
}

} // namespace

TEST(EmulatorNggFront, AWaveMaximumOfPositiveValuesStoredByAtomicIsLaneLocal)
{
	ASSERT_EXIT(([] {
		Initialize();
		ScopedShaderValidation validation;
		const auto code  = Parse(PrologueThenBody(WaveMaximumBody(0x01, 52u, {})));
		const auto front = ShaderProveNggFrontLaneLocal(code, 64u);
		if (!front.lane_local) { std::fprintf(stderr, "refused: %s\n", front.reason.c_str()); }
		// Each host subgroup holding a positive lane stores its own maximum; the one holding the wave's maximum leaves
		// memory where the guest wave would.
		Check(front.lane_local, "the wave maximum is admitted");
		ShaderVertexInputInfo input {};
		input.gs_prolog       = true;
		input.position1_usage = ShaderVertexPosition1Usage::RenderTargetLayer;
		input.native_wave     = ShaderAnalyzeNativeWave(code, 64u);
		input.bind.push_constant_size                = 16;
		input.bind.storage_buffers.buffers_num       = 1;  // the atomic's target
		input.bind.storage_buffers.start_register[0] = -1; // no user-SGPR home: the body writes its resource
		// The binding of a V# the body writes: its registers take the resource's metadata at the atomic.
		input.bind.storage_buffers.dynamic_sload[0] = true;
		for (const auto& inst: code.GetInstructions())
		{
			if (inst.type == ShaderInstructionType::BufferAtomicUmax)
			{
				input.bind.assembled_descriptors.Add({inst.pc, inst.src[1].register_id, 0});
			}
		}
		Check(input.bind.assembled_descriptors.Size() == 1, "one atomic consumes the assembled V#");
		const auto stages = Stages(kNggPassthroughStages);
		const ShaderNggFrontVerdict verdict;
		Check(!ShaderApplyNggFrontProof(&input.native_wave, code, &stages, verdict) &&
		          input.native_wave.proof == ShaderNativeWaveProof::LaneLocal,
		      "the program runs lane-local");
		const auto source = SpirvGenerateSource(code, &input, nullptr, nullptr);
		Check(source.FindIndex("OpGroupNonUniformFMax %float %uint_3 Reduce") != Core::STRING8_INVALID_INDEX, "subgroup maximum");
		Kyty::Vector<uint32_t> binary;
		String8                error;
		if (!ShaderToolchain::Run(source, &binary, &error) || binary.IsEmpty())
		{
			std::fprintf(stderr, "%s\n", error.c_str());
			std::_Exit(3);
		}
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorNggFront, AWaveMaximumIsRefusedAtALaneIndexForANonPositiveCompareAndAfterItsJoin)
{
	ASSERT_EXIT(([] {
		Initialize();
		const auto refused = [](const Words& body, const char* reason, const char* why) {
			const auto front = ShaderProveNggFrontLaneLocal(Parse(PrologueThenBody(body)), 64u);
			if (front.lane_local || !front.reason.ContainsStr(reason)) { std::fprintf(stderr, "%s: %s\n", why, front.reason.c_str()); }
			Check(!front.lane_local && front.reason.ContainsStr(reason), why);
		};
		refused(WaveMaximumBody(0x01, 256u + 5u, {}), "lane-dependent address", "each lane would store at its own index");
		// 0 > x: negative maxima order differently as unsigned words; outside the idiom the any-lane test reads VCC as a number.
		refused(WaveMaximumBody(0x04, 52u, {}), "mask observed as a number", "a compare that is not x > 0");
		Words read_after;
		Vop1(read_after, 1, 13, 256u + 21u); // v_mov_b32 v13, v21: the guest and the host reduced over different lanes
		refused(WaveMaximumBody(0x01, 52u, read_after), "before it is defined", "a region VGPR read after the join");
		std::_Exit(0);
	})(), ::testing::ExitedWithCode(0), "");
}

UT_END();
