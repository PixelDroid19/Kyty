#include "ShaderSpirvInternal.h"

#include "ShaderSpirvEmitters.h"
#include "ShaderSpirvScJoin.h"
#include "ShaderSpirvTemplates.h"

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {


// Branch / loop emission only. Multi-join ownership lives in ShaderSpirvScJoin.*

// Only the structured path reaches these emitters, after GenerateSource built
// the guest CFG and refused every graph it cannot structure.
static const ShaderControlFlowGraph& control_flow(const Spirv* spirv)
{
	const auto& cfg = spirv->GetControlFlow();
	EXIT_IF(cfg.blocks.empty());
	return cfg;
}

// A forward conditional branch to the merge of its innermost do-while loop
// (closed by a conditional back edge) is a break: the merge block falls through
// to the instruction after that back edge. Returns the back edge PC, or 0.
static uint32_t find_conditional_loop_break(const ShaderControlFlowGraph& cfg, const ShaderInstruction& inst)
{
	const uint32_t index = cfg.InnermostLoopAt(inst.pc);
	if (index == kShaderCfgNone)
	{
		return 0;
	}
	const auto& loop = cfg.loops[index];
	if (!loop.conditional_latch || loop.merge == kShaderCfgNone || cfg.blocks[loop.merge].pc != ShaderLabel(inst).GetDst())
	{
		return 0;
	}
	return cfg.blocks[loop.latch].last_pc;
}

static bool instruction_changes_control_flow(const ShaderInstruction& inst)
{
	switch (inst.type)
	{
		case ShaderInstructionType::SBranch:
		case ShaderInstructionType::SCbranchExecz:
		case ShaderInstructionType::SCbranchExecnz:
		case ShaderInstructionType::SCbranchScc0:
		case ShaderInstructionType::SCbranchScc1:
		case ShaderInstructionType::SCbranchVccz:
		case ShaderInstructionType::SCbranchVccnz:
		case ShaderInstructionType::SSetpcB64:
		case ShaderInstructionType::SSwappcB64: return true;
		default: break;
	}
	return false;
}

static bool loop_exit_is_in_header_block(const ShaderCode& code, const ShaderLabel& backedge, const ShaderInstruction& exit)
{
	for (const auto& label: code.GetLabels())
	{
		if (!label.IsDisabled() && label.GetDst() > backedge.GetDst() && label.GetDst() <= exit.pc)
		{
			return false;
		}
	}

	return true;
}

// Structured merge of the loop closed by a backward SBranch, named after the
// first conditional branch that exits to it. Empty when the loop has no merge
// after its latch or no conditional branch leads there.
static String8 find_backward_loop_merge(const ShaderControlFlowGraph& cfg, const ShaderCode& code, const ShaderLabel& backedge)
{
	const uint32_t index = cfg.InnermostLoopAt(backedge.GetSrc());
	if (index == kShaderCfgNone)
	{
		return {};
	}
	const auto& loop = cfg.loops[index];
	if (cfg.blocks[loop.header].pc != backedge.GetDst() || loop.merge == kShaderCfgNone || loop.merge_branch_pc == kShaderCfgNone)
	{
		return {};
	}
	const auto& exit = code.GetInstructions().At(cfg.blocks[cfg.BlockAt(loop.merge_branch_pc)].last);
	if (!loop_exit_is_in_header_block(code, backedge, exit)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !loop_exit_is_in_header_block(code, backedge, inst) condition ignored (continuing)\n"); }
	return ShaderLabel(exit).ToString();
}

// The loop closed by a backward SBranch outside the interval form whose
// structured merge is this exit. Returns its latch PC, or 0.
static uint32_t find_backward_loop_for_exit(const ShaderControlFlowGraph& cfg, const ShaderCode& code, const ShaderLabel& exit)
{
	for (uint32_t index = cfg.InnermostLoopAt(exit.GetSrc()); index != kShaderCfgNone; index = cfg.loops[index].parent)
	{
		const auto& loop  = cfg.loops[index];
		const auto& latch = code.GetInstructions().At(cfg.blocks[loop.latch].last);
		if (latch.type != ShaderInstructionType::SBranch || loop.merge_branch_pc != exit.GetSrc() ||
		    cfg.blocks[loop.merge].pc != exit.GetDst())
		{
			continue;
		}
		SpirvSBranchLoop interval;
		return ScJoinFindSBranchLoop(code, cfg.blocks[loop.header].pc, &interval) ? 0 : latch.pc;
	}
	return 0;
}

static String8 selection_merge_name(const ShaderCode& code, uint32_t source_pc, const String8& guest_merge)
{
	for (const auto& label: code.GetLabels())
	{
		if (label.IsDisabled() || label.ToString() != guest_merge)
		{
			continue;
		}
		Vector<uint32_t> sources;
		ScJoinCollectSources(code, label.GetDst(), &sources);
		for (uint32_t source: sources)
		{
			if (source == source_pc)
			{
				return ScJoinMergeName(label.GetDst(), source_pc);
			}
		}
		break;
	}
	return guest_merge;
}


KYTY_RECOMPILER_FUNC(Recompile_SBranch_Label)
{
	const auto& inst = code.GetInstructions().At(index);

	if (!operand_is_constant(inst.src[0])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_constant(inst.src[0]) condition ignored (continuing)\n"); }

	if (code.ReadBlock(ShaderLabel(inst).GetDst()).is_discard) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: code.ReadBlock(ShaderLabel(inst).GetDst()).is_discard condition ignored (continuing)\n"); }

	const auto branch = ShaderLabel(inst);
	String8    label  = branch.ToString();

	if (branch.GetDst() < inst.pc)
	{
		SpirvSBranchLoop loop;
		if (ScJoinFindSBranchLoop(code, branch.GetDst(), &loop))
		{
			*dst_source += String8::FromPrintf("OpBranch %%loop_continue_%04" PRIx32 "\n", loop.latch);
			if (inst.pc == loop.latch)
			{
				*dst_source += String8::FromPrintf("%%loop_continue_%04" PRIx32 " = OpLabel\nOpBranch %%%s\n",
				                                  loop.latch, loop.HeaderName().c_str());
			}
			return true;
		}
		String8 continue_label = String8::FromPrintf("loop_continue_%04" PRIx32, inst.pc);
		String8 merge_label    = find_backward_loop_merge(control_flow(spirv), code, branch);
		const bool has_exit    = merge_label.Size() != 0;
		if (!has_exit)
		{
			merge_label = String8::FromPrintf("loop_merge_%04" PRIx32, inst.pc);
		}

		// A loop without an exit: a wave that ended leaves it only to end the program.
		static const char* loop_text = R"(
                OpBranch %<continue>
       %<continue> = OpLabel
                OpBranch %<label>
        <unreachable_merge>
)";

		*dst_source +=
		    String8(loop_text)
		        .ReplaceStr("<continue>", continue_label)
		        .ReplaceStr("<label>", label)
		        .ReplaceStr("<unreachable_merge>",
		                    has_exit ? ""
		                             : String8::FromPrintf("%%%s = OpLabel\n                %s", merge_label.c_str(),
		                                                   spirv->EndedWaveLeavesLoop(inst.pc) ? "OpReturn" : "OpUnreachable"));
		return true;
	}

	SpirvSBranchLoop exit_loop;
	if (ScJoinFindSBranchLoopExit(code, inst, &exit_loop))
	{
		*dst_source += String8::FromPrintf("OpBranch %%%s\n", exit_loop.MergeName().c_str());
		return true;
	}

	// Retarget SBranch to a multi-predecessor join onto the sc_join merge that
	// owns this case/default, so each selection reconverges before the guest join.
	{
		const uint32_t join_pc = branch.GetDst();
		{
			Vector<uint32_t> sc_join_srcs;
			ScJoinCollectSources(code, join_pc, &sc_join_srcs);
			const uint32_t owner_pc = ScJoinFindOwner(code, inst.pc, join_pc, sc_join_srcs);
			if (owner_pc != kScJoinNoSource)
			{
				label = ScJoinMergeName(join_pc, owner_pc);
			}
		}
	}

	static const char* text = R"(
                OpBranch %<label>
)";

	*dst_source += String8(text).ReplaceStr("<index>", String8::FromPrintf("%u", index)).ReplaceStr("<label>", label);

	return true;
}

/* XXX: Execz, Scc0, Scc1, Vccz, Vccnz */
KYTY_RECOMPILER_FUNC(Recompile_SCbranch_XXX_Label)
{
	if (index + 1 >= code.GetInstructions().Size()) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: index + 1 >= code.GetInstructions().Size() condition ignored (continuing)\n"); }

	const auto& inst      = code.GetInstructions().At(index);
	const auto& next_inst = code.GetInstructions().At(index + 1);

	if (!operand_is_constant(inst.src[0])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_constant(inst.src[0]) condition ignored (continuing)\n"); }
	// Native mode decides EXECZ and EXECNZ on the packed EXEC pair: the mask
	// adapter (ResolveMaskAccesses) replaces the per-lane vote with lo | hi,
	// which is already wave/quad-uniform including in helper lanes.
	const char* branch_param[2] = {param[0], param[1]};
	if ((inst.type == ShaderInstructionType::SCbranchVccz || inst.type == ShaderInstructionType::SCbranchVccnz) &&
	    ShaderVccBranchIsWaveUniform(code, index))
	{
		branch_param[0] = inst.type == ShaderInstructionType::SCbranchVccz
		                      ? "%cc_u_<index> = OpLoad %uint %vcc_lo\n%cc_b_<index> = OpIEqual %bool %cc_u_<index> %uint_0"
		                      : "%cc_u_<index> = OpLoad %uint %vcc_lo\n%cc_b_<index> = OpINotEqual %bool %cc_u_<index> %uint_0";
		branch_param[1] = "";
	}

	// TODO(): analyze control flow graph
	auto label            = ShaderLabel(inst);
	auto dst_block        = code.ReadBlock(label.GetDst());
	auto next_block       = code.ReadBlock(next_inst.pc);
	bool discard          = dst_block.is_discard;
	auto label_next_block = ShaderLabel(next_block.last);
	auto label_dst_block  = ShaderLabel(dst_block.last);

	// A conditional branch that targets an earlier PC is a loop continue edge.
	// Emitting OpSelectionMerge with the loop header as the merge block creates a
	// CFG cycle (header is both merge and dominator ancestor) and stack-overflows
	// spirv-opt's GetBlockDepth. Pair with OpLoopMerge at the header (WriteLabel).
	if (label.GetDst() < inst.pc)
	{
		if (discard) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: discard condition ignored (continuing)\n"); }

		const String8 continue_label = String8::FromPrintf("loop_continue_%04" PRIx32, inst.pc);
		const String8 merge_label    = String8::FromPrintf("loop_merge_%04" PRIx32, inst.pc);
		const String8 label_str      = label.ToString();

		static const char* text_loop_continue = R"(
        <param0>
        <param1>
               OpBranch %<continue>
       %<continue> = OpLabel
               OpBranchConditional %cc_b_<index> %<label> %<merge>
       %<merge> = OpLabel
)";

		*dst_source += String8(text_loop_continue)
		                   .ReplaceStr("<param0>", branch_param[0])
		                   .ReplaceStr("<param1>", branch_param[1])
		                   .ReplaceStr("<continue>", continue_label)
		                   .ReplaceStr("<merge>", merge_label)
		                   .ReplaceStr("<index>", String8::FromPrintf("%u", index))
		                   .ReplaceStr("<label>", label_str);

		return true;
	}

	if (spirv->ExitEdgeKeepsWaveAtBarriers(inst))
	{
		// if (condition) { the wave ends: EXEC = 0 for the rest of the program }
		static const char* text_wave_end = R"(
        <param0>
        <param1>
               OpSelectionMerge %t230_<index> None
               OpBranchConditional %cc_b_<index> %sc_end_<index> %t230_<index>
        %sc_end_<index> = OpLabel
               OpStore %wave_ended %uint_1
               OpStore %exec_lo %uint_0
               OpStore %exec_hi %uint_0
               OpBranch %t230_<index>
        %t230_<index> = OpLabel
)";

		*dst_source += String8(text_wave_end)
		                   .ReplaceStr("<param0>", branch_param[0])
		                   .ReplaceStr("<param1>", branch_param[1])
		                   .ReplaceStr("<index>", String8::FromPrintf("%u", index));

		return true;
	}

	if (ScJoinIsProgramExitEdge(code, inst))
	{
		// if (condition) { S_ENDPGM }
		static const char* text_program_exit = R"(
        <param0>
        <param1>
               OpSelectionMerge %t230_<index> None
               OpBranchConditional %cc_b_<index> %sc_return_<index> %t230_<index>
        %sc_return_<index> = OpLabel
               OpReturn
        %t230_<index> = OpLabel
)";

		*dst_source += String8(text_program_exit)
		                   .ReplaceStr("<param0>", branch_param[0])
		                   .ReplaceStr("<param1>", branch_param[1])
		                   .ReplaceStr("<index>", String8::FromPrintf("%u", index));

		return true;
	}

	// The merge is where the arm that ends in S_BRANCH lands inside the other arm. Both arms may end in one;
	// the fallthrough arm's jump into the taken arm is the diamond's join, the taken arm's may leave it.
	const bool next_joins_dst = next_block.last.type == ShaderInstructionType::SBranch && label_next_block.GetDst() >= dst_block.pc &&
	                            label_next_block.GetDst() <= dst_block.last.pc;
	const bool dst_joins_next = dst_block.last.type == ShaderInstructionType::SBranch && label_dst_block.GetDst() >= next_block.pc &&
	                            label_dst_block.GetDst() <= next_block.last.pc;
	bool if_else = next_block.is_valid && !next_block.is_discard && dst_block.is_valid && !dst_block.is_discard &&
	               (next_joins_dst || dst_joins_next);
	const auto& merge_label = next_joins_dst ? label_next_block : label_dst_block;

	String8 label_str   = label.ToString();
	String8 label_merge = if_else ? merge_label.ToString() : "";
	// Shared joins with more than two predecessors are switch reconvergence, not
	// a two-sided diamond. Keep the simple forward-conditional shape instead.
	if (if_else && label_merge.Size() != 0)
	{
		const auto& labels       = code.GetLabels();
		int         join_sources = 0;
		for (const auto& join_label: labels)
		{
			if (!join_label.IsDisabled() && join_label.GetDst() == merge_label.GetDst())
			{
				++join_sources;
			}
		}
		if (join_sources > 2)
		{
			if_else     = false;
			label_merge = "";
		}
	}
	SpirvSBranchLoop exit_loop;
	const bool structured_loop_exit = ScJoinFindSBranchLoopExit(code, inst, &exit_loop);
	const uint32_t loop_backedge = structured_loop_exit ? 0 : find_backward_loop_for_exit(control_flow(spirv), code, label);

	// Promote a forward conditional to if/else only for a true diamond: the
	// block before the taken target is an unconditional branch to a join that
	// has exactly two incoming edges. Switch-style cascades (many cases sharing
	// one join) must not use this path — they nest SelectionMerges onto the
	// same reconvergence chain and fail structured CFG validation/optimization.
	if (!if_else && label.GetDst() > inst.pc)
	{
		const auto& instructions = code.GetInstructions();
		const auto& labels       = code.GetLabels();
		for (uint32_t i = 1; i < instructions.Size(); i++)
		{
			if (instructions.At(i).pc != label.GetDst())
			{
				continue;
			}
			const auto& previous = instructions.At(i - 1);
			if (previous.type != ShaderInstructionType::SBranch)
			{
				break;
			}
			auto previous_branch = ShaderLabel(previous);
			if (previous_branch.GetDst() <= label.GetDst())
			{
				break;
			}
			int join_sources = 0;
			for (const auto& join_label: labels)
			{
				if (!join_label.IsDisabled() && join_label.GetDst() == previous_branch.GetDst())
				{
					++join_sources;
				}
			}
			if (join_sources == 2)
			{
				if_else     = true;
				label_merge = previous_branch.ToString();
			}
			break;
		}
	}

	//	if (condition)
	//	{
	//		L1:
	//		...
	//	}
	// L2: /* merge */
	//	...
	static const char* text_variant_a = R"(
        <param0>
        <param1>
               OpSelectionMerge %<label> None
               OpBranchConditional %cc_b_<index> %<label> %t230_<index>
        %t230_<index> = OpLabel
)";

	//	if (condition)
	//	{
	//		L2:
	//		...
	//		discard;
	//	}
	// L1: /* merge */
	//	...
	static const char* text_variant_b = R"(
        <param0>
        <param1>
               OpSelectionMerge %t230_<index> None
               OpBranchConditional %cc_b_<index> %<label> %t230_<index>
        %t230_<index> = OpLabel
)";

	//	if (condition)
	//	{
	//		L1:
	//		...
	//	} else
	//	{
	// 		L2:
	//		...
	//	}
	//	 /* merge */
	static const char* text_variant_c = R"(
        <param0>
        <param1>
               OpSelectionMerge %<merge> None
               OpBranchConditional %cc_b_<index> %<label> %t230_<index>
        %t230_<index> = OpLabel
)";

	static const char* text_loop_exit = R"(
        <param0>
        <param1>
               OpLoopMerge %<label> %loop_continue_<backedge> None
               OpBranchConditional %cc_b_<index> %<label> %t230_<index>
        %t230_<index> = OpLabel
)";
	// The same exit, also taken by a wave that ended and has no barrier left in this loop (EndedWaveLeavesLoop).
	static const char* text_loop_exit_ended = R"(
        <param0>
        <param1>
        %loop_ended_<index> = OpLoad %uint %wave_ended
        %loop_ended_b_<index> = OpINotEqual %bool %loop_ended_<index> %uint_0
        %loop_exit_b_<index> = OpLogicalOr %bool %cc_b_<index> %loop_ended_b_<index>
               OpLoopMerge %<label> %loop_continue_<backedge> None
               OpBranchConditional %loop_exit_b_<index> %<label> %t230_<index>
        %t230_<index> = OpLabel
)";
	static const char* text_loop_selection = R"(
        <param0>
        <param1>
               OpSelectionMerge %sc_exit_<index> None
               OpBranchConditional %cc_b_<index> %<label> %t230_<index>
        %sc_exit_<index> = OpLabel
               OpUnreachable
        %t230_<index> = OpLabel
)";

	// Forward SCbranch (not a loop exit): never use a shared guest label as
	// OpSelectionMerge. variant_a with merge=taken creates illegal nested
	// constructs when several SCbranches reconverge through multi-label chains.
	// Use a unique sc_join_<join>_<src>; WriteLabel materializes it.
	// Loop exits keep the guest merge label — OpLoopMerge must not target sc_join.
	bool    switch_case       = false;
	bool    switch_empty_case = false;
	String8 switch_merge;
	if (!if_else && !discard && loop_backedge == 0 && label.GetDst() > inst.pc)
	{
		// ScJoinFindReconvergence returns taken_dst for soft empty-case, a later
		// shared join for skip-over (loop then s_branch past mid-label), or 0 if
		// the edge cannot be structured. Never force merge=taken when fallthrough
		// cannot reach it — that yields illegal selection constructs.
		const uint32_t join_pc = ScJoinFindReconvergence(code, label.GetDst(), next_inst.pc);
		if (join_pc != 0)
		{
			// A mid-loop exit edge references its reconvergence under the guest
			// label name, not sc_join_*: ScJoinCollectSources excludes loop-exit
			// edges, so WriteLabel never materializes an sc_join alias for them.
			// Without this, the OpSelectionMerge target dangles (spirv-as:
			// "forward referenced IDs have not been defined").
			if (ScJoinIsLoopExitEdge(code, inst))
			{
				switch_case       = true;
				switch_merge      = label.ToString();
				switch_empty_case = (join_pc == label.GetDst());
			} else
			{
				switch_case       = true;
				switch_merge      = ScJoinMergeName(join_pc, inst.pc);
				switch_empty_case = (join_pc == label.GetDst());
			}
		}
	}

	// Branches and WriteLabel reconverge through the selection's synthetic
	// join, including standalone diamonds. Declare that same block as the
	// merge: maximal reconvergence forbids an undeclared multi-predecessor
	// intermediate block. Redirect only when WriteLabel will emit this link.
	if (if_else && loop_backedge == 0 && label_merge.Size() != 0)
	{
		label_merge = selection_merge_name(code, inst.pc, label_merge);
		if (label_merge == ScJoinMergeName(label.GetDst(), inst.pc))
		{
			// An empty taken arm reaches the same guest PC as the merge.
			// Enter its synthetic merge first, just like the nonempty arm;
			// the raw guest continuation may itself begin another selection.
			label_str = label_merge;
		}
	}

	const char* text = text_variant_a;
	if (discard)
	{
		text = text_variant_b;
	}
	if (if_else)
	{
		text = text_variant_c;
	}
	if (switch_case)
	{
		if (switch_empty_case)
		{
			// if (cc) goto join; else fallthrough — true edge is the synthetic merge.
			text      = text_variant_a;
			label_str = switch_merge;
		} else
		{
			// if (cc) case; else fallthrough; both meet at switch_merge.
			text        = text_variant_c;
			label_merge = switch_merge;
		}
	}
	if (loop_backedge != 0)
	{
		// Guest label is the structured loop merge (not sc_join).
		text      = spirv->EndedWaveLeavesLoop(loop_backedge) ? text_loop_exit_ended : text_loop_exit;
		label_str = label.ToString();
	}
	if (structured_loop_exit)
	{
		// A break leaves the innermost loop; the non-breaking arm is this
		// selection's merge. The loop header already owns OpLoopMerge.
		text      = text_variant_b;
		label_str = exit_loop.MergeName();
	}
	const uint32_t loop_break = (!structured_loop_exit && loop_backedge == 0 && !discard && label.GetDst() > inst.pc)
	                                ? find_conditional_loop_break(control_flow(spirv), inst)
	                                : 0;
	if (loop_break != 0)
	{
		// The non-breaking arm is this selection's merge; the header owns OpLoopMerge.
		text      = text_variant_b;
		label_str = String8::FromPrintf("loop_merge_%04" PRIx32, loop_break);
	}
	SpirvSBranchLoop enclosing_loop;
	if (loop_break == 0 && !structured_loop_exit && !discard && label.GetDst() > inst.pc &&
	    ScJoinFindSBranchLoopContaining(code, inst.pc, &enclosing_loop) &&
	    ScJoinFindReconvergence(code, label.GetDst(), next_inst.pc) >= enclosing_loop.merge)
	{
		// Both arms leave through the loop's break/continue edges. A selection
		// inside the loop cannot own a merge after that loop; its local merge
		// is unreachable, while the real guest edges stay intact.
		text      = text_loop_selection;
		label_str = label.ToString();
	}

	// Skips the diamond join's head: record the vote and reconverge at the join.
	static const char* text_join_skip = R"(
        <param0>
        <param1>
               OpStore %join_skip_<skip> %cc_b_<index>
               OpSelectionMerge %join_skip_arm_<skip> None
               OpBranchConditional %cc_b_<index> %join_skip_arm_<skip> %t230_<index>
        %t230_<index> = OpLabel
)";
	for (const auto& skip: ScJoinSkips(code))
	{
		if (skip.branch == inst.pc)
		{
			text = text_join_skip;
		}
	}

	*dst_source += String8(text)
	                   .ReplaceStr("<param0>", branch_param[0])
	                   .ReplaceStr("<param1>", branch_param[1])
	                   .ReplaceStr("<skip>", String8::FromPrintf("%04" PRIx32, inst.pc))
	                   .ReplaceStr("<merge>", label_merge)
	                   .ReplaceStr("<backedge>", String8::FromPrintf("%04" PRIx32, loop_backedge))
	                   .ReplaceStr("<index>", String8::FromPrintf("%u", index))
	                   .ReplaceStr("<label>", label_str);

	return true;
}

// KYTY_RECOMPILER_FUNC(Recompile_SCbranchScc0_Label)
//{
//	const auto& inst = code.GetInstructions().At(index);
//
//	EXIT_NOT_IMPLEMENTED(!operand_is_constant(inst.src[0]));
//
//	auto label = ShaderLabel(inst);
//
//	// TODO(): analyze control flow graph
//	bool discard = code.ReadBlock(label.GetDst()).is_discard;
//
//	String8 label_str = label.ToString();
//
//	static const char* text_variant_a = R"(
//         %scc_u_<index> = OpLoad %uint %scc
//         %scc_b_<index> = OpIEqual %bool %scc_u_<index> %uint_0
//                OpSelectionMerge %<label> None
//                OpBranchConditional %scc_b_<index> %<label> %t230_<index>
//         %t230_<index> = OpLabel
//)";
//	static const char* text_variant_b = R"(
//         %scc_u_<index> = OpLoad %uint %scc
//         %scc_b_<index> = OpIEqual %bool %scc_u_<index> %uint_0
//                OpSelectionMerge %t230_<index> None
//                OpBranchConditional %scc_b_<index> %<label> %t230_<index>
//         %t230_<index> = OpLabel
//)";
//
//	*dst_source += String8(discard ? text_variant_b : text_variant_a)
//	                   .ReplaceStr("<index>", String8::FromPrintf("%u", index))
//	                   .ReplaceStr("<label>", label_str);
//
//	return true;
// }

// KYTY_RECOMPILER_FUNC(Recompile_SCbranchScc1_Label)
//{
//	const auto& inst = code.GetInstructions().At(index);
//
//	EXIT_NOT_IMPLEMENTED(!operand_is_constant(inst.src[0]));
//
//	auto label = ShaderLabel(inst);
//
//	// TODO(): analyze control flow graph
//	bool discard = code.ReadBlock(label.GetDst()).is_discard;
//
//	String8 label_str = label.ToString();
//
//	static const char* text_variant_a = R"(
//         %scc_u_<index> = OpLoad %uint %scc
//         %scc_b_<index> = OpIEqual %bool %scc_u_<index> %uint_1
//                OpSelectionMerge %<label> None
//                OpBranchConditional %scc_b_<index> %<label> %t230_<index>
//         %t230_<index> = OpLabel
//)";
//	static const char* text_variant_b = R"(
//         %scc_u_<index> = OpLoad %uint %scc
//         %scc_b_<index> = OpIEqual %bool %scc_u_<index> %uint_1
//                OpSelectionMerge %t230_<index> None
//                OpBranchConditional %scc_b_<index> %<label> %t230_<index>
//         %t230_<index> = OpLabel
//)";
//
//	*dst_source += String8(discard ? text_variant_b : text_variant_a)
//	                   .ReplaceStr("<index>", String8::FromPrintf("%u", index))
//	                   .ReplaceStr("<label>", label_str);
//
//	return true;
// }
//
// KYTY_RECOMPILER_FUNC(Recompile_SCbranchVccz_Label)
//{
//	const auto& inst = code.GetInstructions().At(index);
//
//	EXIT_NOT_IMPLEMENTED(!operand_is_constant(inst.src[0]));
//
//	auto label = ShaderLabel(inst);
//
//	// TODO(): analyze control flow graph
//	bool discard = code.ReadBlock(label.GetDst()).is_discard;
//
//	String8 label_str = label.ToString();
//
//	static const char* text_variant_a = R"(
//         %vcc_lo_u_<index> = OpLoad %uint %vcc_lo
//         %vcc_lo_b_<index> = OpIEqual %bool %vcc_lo_u_<index> %uint_0
//                OpSelectionMerge %<label> None
//                OpBranchConditional %vcc_lo_b_<index> %<label> %t230_<index>
//         %t230_<index> = OpLabel
//)";
//	static const char* text_variant_b = R"(
//         %vcc_lo_u_<index> = OpLoad %uint %vcc_lo
//         %vcc_lo_b_<index> = OpIEqual %bool %vcc_lo_u_<index> %uint_0
//                OpSelectionMerge %t230_<index> None
//                OpBranchConditional %vcc_lo_b_<index> %<label> %t230_<index>
//         %t230_<index> = OpLabel
//)";
//
//	*dst_source += String8(discard ? text_variant_b : text_variant_a)
//	                   .ReplaceStr("<index>", String8::FromPrintf("%u", index))
//	                   .ReplaceStr("<label>", label_str);
//
//	return true;
// }

KYTY_RECOMPILER_FUNC(Recompile_SEndpgm_Empty)
{
	// const auto* info = spirv->GetPsInputInfo();

	// EXIT_NOT_IMPLEMENTED(info == nullptr || !info->ps_pixel_kill_enable);

	static const char* text = R"(
       OpReturn
)";

	// A short program cannot contain the two-instruction discard sequence.
	if (index < 2)
	{
		*dst_source += String8(text);
		return true;
	}

	const auto& prev_prev_inst = code.GetInstructions().At(index - 2);
	const auto& prev_inst      = code.GetInstructions().At(index - 1);

	const bool exec_zeroed =
	    (prev_prev_inst.type == ShaderInstructionType::SMovB64 &&
	     prev_prev_inst.format == ShaderInstructionFormat::Sdst2Ssrc02 &&
	     prev_prev_inst.dst.type == ShaderOperandType::ExecLo && prev_prev_inst.src[0].type == ShaderOperandType::IntegerInlineConstant &&
	     prev_prev_inst.src[0].constant.i == 0) ||
	    (prev_prev_inst.type == ShaderInstructionType::SMovB32 &&
	     prev_prev_inst.format == ShaderInstructionFormat::SVdstSVsrc0 &&
	     prev_prev_inst.dst.type == ShaderOperandType::ExecLo && prev_prev_inst.src[0].type == ShaderOperandType::IntegerInlineConstant &&
	     prev_prev_inst.src[0].constant.i == 0);
	bool after_kill = exec_zeroed && prev_inst.type == ShaderInstructionType::Exp &&
	                  ShaderIsNullMrtDoneFormat(prev_inst.format);

	if (!after_kill)
	{
		*dst_source += String8(text);
	}

	return true;
}

// Gen5 NGG fetch prologs may end with s_setpc_b64 into a separately allocated
// main. Full chain linking is not yet modeled; treat the instruction as a block
// terminator so SPIR-V stays valid (CFG already classifies SSetpcB64 as a
// terminator). Without this, the emitter table miss aborts translation for any
// prolog-shaped ES binary.
KYTY_RECOMPILER_FUNC(Recompile_SSetpcB64_Saddr)
{
	static const char* text = R"(
       OpReturn
)";
	*dst_source += String8(text);
	return true;
}

// WriteLabel lives in ShaderSpirvWriteLabel.cpp (loop-merge → sc_join → guest).

void Spirv::ModifyCode()
{
	struct DiscardLabel
	{
		ShaderControlFlowBlock block;
		int                    num = 0;
	};
	const auto&          labels = m_code.GetLabels();
	Vector<DiscardLabel> dls;
	for (const auto& l: labels)
	{
		if (!l.IsDisabled())
		{
			int  num = 0;
			auto pc  = l.GetDst();
			for (const auto& l2: labels)
			{
				if (l2.GetDst() == pc)
				{
					num++;
				}
			}
			EXIT_IF(num == 0);
			if (num > 1)
			{
				if (auto block = m_code.ReadBlock(pc); block.is_discard)
				{
					if (!dls.Contains(pc, [](auto d, auto pc) { return d.block.pc == pc; }))
					{
						dls.Add(DiscardLabel({block, num - 1}));
					}
				}
			}
		}
	}
	for (const auto& dl: dls)
	{
		auto block = m_code.ReadIntructions(dl.block);
		for (int i = 0; i < dl.num; i++)
		{
			// Duplicate discard block if there are different branches with the same label
			m_code.GetInstructions().Add(block);
		}
	}
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)

bool Spirv::CanLoadPackedHalfForExport(int export_index, ShaderOperand op) const
{
	if (op.type != ShaderOperandType::Vgpr || op.size != 1 || export_index <= 0)
	{
		return false;
	}

	const int   reg          = op.register_id;
	const auto& insts        = m_code.GetInstructions();
	const int   insts_count  = static_cast<int>(insts.Size());
	const int   search_start = (export_index < insts_count ? export_index - 1 : insts_count - 1);

	for (int i = search_start; i >= 0; i--)
	{
		const auto& prev = insts.At(i);

		if (instruction_changes_control_flow(prev))
		{
			return false;
		}

		if (!instruction_writes_vgpr(prev, reg))
		{
			continue;
		}

		return prev.type == ShaderInstructionType::VCvtPkrtzF16F32 && operand_covers_vgpr(prev.dst, reg);
	}

	return false;
}

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
