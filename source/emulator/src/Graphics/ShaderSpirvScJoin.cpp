#include "ShaderSpirvScJoin.h"

#include "ShaderSpirvInternal.h"

#include "Kyty/Core/DbgAssert.h"

#include <algorithm>
#include <cinttypes>
#include <map>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {

namespace {

// Instructions are decoded in address order, so a PC is found by bisection;
// a miss falls back to a scan in case a pass appended out of order.
uint32_t instruction_index(const ShaderCode& code, uint32_t pc)
{
	const auto& instructions = code.GetInstructions();
	uint32_t    lo           = 0;
	uint32_t    hi           = instructions.Size();
	while (lo < hi)
	{
		const uint32_t mid = lo + (hi - lo) / 2u;
		if (instructions.At(mid).pc < pc)
		{
			lo = mid + 1u;
		} else
		{
			hi = mid;
		}
	}
	if (lo < instructions.Size() && instructions.At(lo).pc == pc)
	{
		return lo;
	}
	for (uint32_t i = 0; i < instructions.Size(); i++)
	{
		if (instructions.At(i).pc == pc)
		{
			return i;
		}
	}
	return instructions.Size();
}

// The join queries below are pure functions of the program and of which labels
// are still enabled (discard emission disables labels). Emission repeats them
// for every label and branch, which on programs with hundreds of branches never
// finished; results are kept per thread for one program and label state.
struct ScJoinMemo
{
	const ShaderCode*                                          code         = nullptr;
	uint32_t                                                   crc32        = 0;
	uint32_t                                                   hash0        = 0;
	uint32_t                                                   instructions = 0;
	uint32_t                                                   labels       = 0;
	uint32_t                                                   disabled     = 0;
	std::unordered_map<uint64_t, uint32_t>                     reconvergence;
	std::map<std::tuple<uint32_t, uint32_t, uint32_t>, bool>   nested;
	bool                                                       sources_ready = false;
	std::unordered_map<uint32_t, std::vector<uint32_t>>        sources;
	bool                                                       skips_ready = false;
	std::vector<ScJoinSkip>                                    skips;
};

ScJoinMemo& sc_join_memo(const ShaderCode& code)
{
	thread_local ScJoinMemo memo;
	uint32_t                disabled = 0;
	for (const auto& label: code.GetLabels())
	{
		disabled += label.IsDisabled() ? 1u : 0u;
	}
	if (memo.code != &code || memo.crc32 != code.GetCrc32() || memo.hash0 != code.GetHash0() ||
	    memo.instructions != code.GetInstructions().Size() || memo.labels != code.GetLabels().Size() || memo.disabled != disabled)
	{
		memo.code         = &code;
		memo.crc32        = code.GetCrc32();
		memo.hash0        = code.GetHash0();
		memo.instructions = code.GetInstructions().Size();
		memo.labels       = code.GetLabels().Size();
		memo.disabled     = disabled;
		memo.reconvergence.clear();
		memo.nested.clear();
		memo.sources_ready = false;
		memo.sources.clear();
		memo.skips_ready = false;
		memo.skips.clear();
	}
	return memo;
}

bool instruction_is_conditional_branch(const ShaderInstruction& inst)
{
	switch (inst.type)
	{
		case ShaderInstructionType::SCbranchExecz:
		case ShaderInstructionType::SCbranchExecnz:
		case ShaderInstructionType::SCbranchScc0:
		case ShaderInstructionType::SCbranchScc1:
		case ShaderInstructionType::SCbranchVccz:
		case ShaderInstructionType::SCbranchVccnz: return true;
		default: return false;
	}
}

bool instruction_is_block_terminator(const ShaderInstruction& inst)
{
	return instruction_is_conditional_branch(inst) || inst.type == ShaderInstructionType::SBranch ||
	       inst.type == ShaderInstructionType::SEndpgm || inst.type == ShaderInstructionType::SSetpcB64;
}

uint32_t loop_last_backedge(const ShaderCode& code, uint32_t header)
{
	uint32_t last = header;
	for (const auto& label: code.GetLabels())
	{
		if (!label.IsDisabled() && label.GetDst() == header && label.GetSrc() > last)
		{
			last = label.GetSrc();
		}
	}
	return last;
}

bool loop_has_unconditional_backedges(const ShaderCode& code, const SpirvSBranchLoop& loop)
{
	for (const auto& inst: code.GetInstructions())
	{
		if (inst.pc < loop.header || inst.pc > loop.latch)
		{
			continue;
		}
		if (inst.type == ShaderInstructionType::SSetpcB64 || inst.type == ShaderInstructionType::SSwappcB64)
		{
			return false;
		}
		if (instruction_is_conditional_branch(inst) && ShaderLabel(inst).GetDst() == loop.header)
		{
			return false;
		}
		if (inst.pc == loop.latch)
		{
			return inst.type == ShaderInstructionType::SBranch && ShaderLabel(inst).GetDst() == loop.header;
		}
	}
	return false;
}

} // namespace

String8 SpirvSBranchLoop::HeaderName() const
{
	return String8::FromPrintf("label_%04" PRIx32 "_%04" PRIx32, header, latch);
}

String8 SpirvSBranchLoop::MergeName() const
{
	return String8::FromPrintf("label_%04" PRIx32 "_%04" PRIx32, merge, exit);
}

bool ScJoinFindSBranchLoop(const ShaderCode& code, uint32_t header, SpirvSBranchLoop* loop)
{
	SpirvSBranchLoop candidate {header, loop_last_backedge(code, header), 0, 0};
	if (candidate.latch == header || !loop_has_unconditional_backedges(code, candidate))
	{
		return false;
	}
	for (const auto& label: code.GetLabels())
	{
		if (label.IsDisabled())
		{
			continue;
		}
		const bool inside = label.GetSrc() >= header && label.GetSrc() <= candidate.latch;
		const bool target_inside = label.GetDst() >= header && label.GetDst() <= candidate.latch;
		// Incoming branches into the interval need a separate canonical-entry
		// transformation. Admit only a fallthrough entry here.
		if (!inside && target_inside)
		{
			return false;
		}
		if (!inside || target_inside)
		{
			continue;
		}
		if (label.GetDst() <= candidate.latch ||
		    (candidate.merge != 0 && candidate.merge != label.GetDst()))
		{
			return false;
		}
		candidate.merge = label.GetDst();
		candidate.exit = candidate.exit > label.GetSrc() ? candidate.exit : label.GetSrc();
	}
	// The final unconditional branch has no fallthrough. The following guest
	// block is reached only through the loop's explicit break edges.
	if (candidate.merge == 0 || static_cast<uint64_t>(candidate.latch) + 4 != candidate.merge)
	{
		return false;
	}
	*loop = candidate;
	return true;
}

bool ScJoinFindSBranchLoopContaining(const ShaderCode& code, uint32_t pc, SpirvSBranchLoop* loop)
{
	bool found = false;
	for (const auto& backedge: code.GetLabels())
	{
		if (backedge.IsDisabled() || backedge.GetDst() > pc || backedge.GetSrc() < pc ||
		    (found && backedge.GetDst() <= loop->header))
		{
			continue;
		}
		SpirvSBranchLoop candidate;
		if (ScJoinFindSBranchLoop(code, backedge.GetDst(), &candidate))
		{
			*loop = candidate;
			found = true;
		}
	}
	return found;
}

bool ScJoinFindSBranchLoopExit(const ShaderCode& code, const ShaderInstruction& inst, SpirvSBranchLoop* loop)
{
	if ((!instruction_is_conditional_branch(inst) && inst.type != ShaderInstructionType::SBranch) ||
	    !operand_is_constant(inst.src[0]))
	{
		return false;
	}
	const auto edge = ShaderLabel(inst);
	if (edge.GetDst() <= inst.pc)
	{
		return false;
	}
	return ScJoinFindSBranchLoopContaining(code, inst.pc, loop) && loop->merge == edge.GetDst();
}

// True when this forward conditional is a structured loop exit (jumps past a
// backward SBranch that closes a loop containing the exit).
bool ScJoinIsLoopExitEdge(const ShaderCode& code, const ShaderInstruction& exit_inst)
{
	if (!instruction_is_conditional_branch(exit_inst) || !operand_is_constant(exit_inst.src[0]))
	{
		return false;
	}
	const auto exit = ShaderLabel(exit_inst);
	if (exit.GetDst() <= exit_inst.pc)
	{
		return false;
	}
	for (const auto& inst: code.GetInstructions())
	{
		if (inst.type != ShaderInstructionType::SBranch || !operand_is_constant(inst.src[0]))
		{
			continue;
		}
		const auto backedge = ShaderLabel(inst);
		if (backedge.GetDst() >= backedge.GetSrc())
		{
			continue;
		}
		// Exit sits in the loop body and targets past the back-edge (loop merge).
		if (exit_inst.pc > backedge.GetDst() && exit_inst.pc < backedge.GetSrc() &&
		    exit.GetDst() > loop_last_backedge(code, backedge.GetDst()))
		{
			return true;
		}
	}
	return false;
}

// Reconverging at the program end would open a selection whose merge lies past
// the constructs enclosing the branch, so the edge returns where it is taken.
bool ScJoinIsProgramExitEdge(const ShaderCode& code, const ShaderInstruction& inst)
{
	if (!instruction_is_conditional_branch(inst) || !operand_is_constant(inst.src[0]))
	{
		return false;
	}
	const auto&    instructions = code.GetInstructions();
	const auto     exit         = ShaderLabel(inst);
	const uint32_t target       = instruction_index(code, exit.GetDst());
	if (exit.GetDst() <= inst.pc || target >= instructions.Size() || instructions.At(target).type != ShaderInstructionType::SEndpgm)
	{
		return false;
	}
	for (const auto& label: code.GetLabels())
	{
		// A backward edge spanning the branch makes it a loop exit.
		if (!label.IsDisabled() && label.GetDst() <= inst.pc && label.GetSrc() >= inst.pc)
		{
			return false;
		}
	}
	return true;
}

bool ScJoinExitPrecedesBarrier(const ShaderCode& code, const ShaderInstruction& inst)
{
	for (const auto& later: code.GetInstructions())
	{
		if (later.pc > inst.pc && later.type == ShaderInstructionType::SBarrier)
		{
			return true;
		}
	}
	return false;
}

bool ScJoinIsLoopMergeLabel(const ShaderCode& code, const ShaderLabel& label)
{
	for (const auto& inst: code.GetInstructions())
	{
		if (inst.pc != label.GetSrc())
		{
			continue;
		}
		SpirvSBranchLoop loop;
		if (ScJoinFindSBranchLoopExit(code, inst, &loop))
		{
			return label.GetSrc() == loop.exit;
		}
		return ScJoinIsLoopExitEdge(code, inst);
	}
	return false;
}

int ScJoinCountLabelSources(const ShaderCode& code, uint32_t pc)
{
	int sources = 0;
	for (const auto& join_label: code.GetLabels())
	{
		if (!join_label.IsDisabled() && join_label.GetDst() == pc)
		{
			++sources;
		}
	}
	return sources;
}

uint32_t ScJoinFindTakenPathMultiJoin(const ShaderCode& code, uint32_t start_pc)
{
	const auto& instructions = code.GetInstructions();
	for (uint32_t i = instruction_index(code, start_pc); i < instructions.Size(); i++)
	{
		const auto& inst = instructions.At(i);
		// Multi-join at or after the taken entry is the reconvergence target
		// when the path reaches it by fallthrough.
		// >=2 predecessors: if/else reconvergence and multi-way joins.
		if (inst.pc != start_pc && ScJoinCountLabelSources(code, inst.pc) >= 2)
		{
			return inst.pc;
		}
		if (inst.pc != start_pc && instruction_is_block_terminator(inst))
		{
			if (inst.type == ShaderInstructionType::SBranch && operand_is_constant(inst.src[0]))
			{
				const auto target = ShaderLabel(inst).GetDst();
				if (ScJoinCountLabelSources(code, target) >= 2)
				{
					return target;
				}
			}
			// Divergent or non-join terminator: no simple linear multi-join.
			return 0;
		}
	}
	if (ScJoinCountLabelSources(code, start_pc) >= 2)
	{
		return start_pc;
	}
	return 0;
}

uint32_t ScJoinFindNextMultiJoin(const ShaderCode& code, uint32_t start_pc)
{
	const auto& instructions = code.GetInstructions();
	for (uint32_t i = instruction_index(code, start_pc); i < instructions.Size(); i++)
	{
		const auto& inst = instructions.At(i);
		if (ScJoinCountLabelSources(code, inst.pc) >= 2)
		{
			return inst.pc;
		}
	}
	return 0;
}

// Collect forward SBranch targets in [start_pc, end_pc) (end exclusive;
// end_pc==0 means unbounded). Stops at an SEndpgm.
// When only_multi_join is true, keep targets with >=2 label predecessors.
static void CollectForwardSBranchTargets(const ShaderCode& code, uint32_t start_pc, uint32_t end_pc, bool only_multi_join,
                                         Vector<uint32_t>* out)
{
	EXIT_IF(out == nullptr);
	const auto& instructions = code.GetInstructions();
	for (uint32_t i = instruction_index(code, start_pc); i < instructions.Size(); i++)
	{
		const auto& inst = instructions.At(i);
		if (end_pc != 0 && inst.pc >= end_pc)
		{
			break;
		}
		if (inst.type == ShaderInstructionType::SEndpgm)
		{
			break;
		}
		if (inst.type == ShaderInstructionType::SBranch && operand_is_constant(inst.src[0]))
		{
			const uint32_t target = ShaderLabel(inst).GetDst();
			if (target <= inst.pc)
			{
				continue;
			}
			if (only_multi_join && ScJoinCountLabelSources(code, target) < 2)
			{
				continue;
			}
			bool seen = false;
			for (int j = 0; j < out->Size(); j++)
			{
				if ((*out)[j] == target)
				{
					seen = true;
					break;
				}
			}
			if (!seen)
			{
				out->Add(target);
			}
		}
	}
}

// True if a forward path from start_pc can land on target_pc along the
// "primary" progression used for reconvergence:
//   - fallthrough
//   - forward SBranch
//   - forward SCbranch taken when it is a structured loop exit
// Nested non-exit SCbranch taken arms are ignored (separate constructs).
// Backward SBranch ends the walk.
static bool PathCanReachPc(const ShaderCode& code, uint32_t start_pc, uint32_t target_pc)
{
	if (start_pc == target_pc)
	{
		return true;
	}
	if (start_pc > target_pc)
	{
		return false;
	}

	const auto&      instructions = code.GetInstructions();
	Vector<uint32_t> visited;
	uint32_t         pc = start_pc;

	auto seen = [&](uint32_t p) -> bool {
		for (int i = 0; i < visited.Size(); i++)
		{
			if (visited[i] == p)
			{
				return true;
			}
		}
		return false;
	};

	while (pc <= target_pc)
	{
		if (pc == target_pc)
		{
			return true;
		}
		if (seen(pc))
		{
			return false;
		}
		visited.Add(pc);

		const uint32_t idx = instruction_index(code, pc);
		if (idx >= instructions.Size())
		{
			return false;
		}

		bool advanced = false;
		for (uint32_t i = idx; i < instructions.Size(); i++)
		{
			const auto& inst = instructions.At(i);
			if (inst.pc == target_pc)
			{
				return true;
			}
			if (inst.pc > target_pc)
			{
				return false;
			}
			if (!instruction_is_block_terminator(inst))
			{
				continue;
			}
			if (inst.type == ShaderInstructionType::SBranch && operand_is_constant(inst.src[0]))
			{
				const uint32_t dst = ShaderLabel(inst).GetDst();
				if (dst == target_pc)
				{
					return true;
				}
				if (dst > inst.pc && dst <= target_pc)
				{
					pc       = dst;
					advanced = true;
					break;
				}
				return false;
			}
			if (instruction_is_conditional_branch(inst) && operand_is_constant(inst.src[0]))
			{
				const uint32_t taken = ShaderLabel(inst).GetDst();
				if (taken == target_pc)
				{
					return true;
				}
				// Loop exit is the primary way out of a loop toward a later join.
				if (taken > inst.pc && taken <= target_pc && ScJoinIsLoopExitEdge(code, inst))
				{
					pc       = taken;
					advanced = true;
					break;
				}
				// Non-exit conditional: continue on fallthrough only.
				if (i + 1 < instructions.Size())
				{
					const uint32_t fall = instructions.At(i + 1).pc;
					if (fall <= target_pc)
					{
						pc       = fall;
						advanced = true;
						break;
					}
				}
				return false;
			}
			return false;
		}
		if (!advanced)
		{
			return false;
		}
	}
	return false;
}

static uint32_t FindReconvergence(const ShaderCode& code, uint32_t taken_dst, uint32_t fallthrough_pc);

uint32_t ScJoinFindReconvergence(const ShaderCode& code, uint32_t taken_dst, uint32_t fallthrough_pc)
{
	auto&          memo = sc_join_memo(code);
	const uint64_t key  = (static_cast<uint64_t>(taken_dst) << 32u) | fallthrough_pc;
	if (const auto found = memo.reconvergence.find(key); found != memo.reconvergence.end())
	{
		return found->second;
	}
	const uint32_t result = FindReconvergence(code, taken_dst, fallthrough_pc);
	// FindReconvergence leaves labels unchanged, so the memo is still current.
	sc_join_memo(code).reconvergence.emplace(key, result);
	return result;
}

static uint32_t FindReconvergence(const ShaderCode& code, uint32_t taken_dst, uint32_t fallthrough_pc)
{
	// Return value contract:
	//   taken_dst — soft empty-case: fallthrough reaches taken (merge at taken)
	//   other PC  — both arms reconverge there (skip-over / shared SBranch join)
	//   0         — cannot form a structured selection merge for this edge

	// 1) Soft empty-case FIRST: fallthrough eventually reaches the taken label.
	//    Must precede multi-join-on-taken-path; otherwise a far multi-join such as
	//    1598 steals early mid-labels (1218) into one giant selection construct.
	if (PathCanReachPc(code, fallthrough_pc, taken_dst))
	{
		return taken_dst;
	}

	// 2) Fallthrough cannot reach taken (e.g. loop body then s_branch over the
	//    mid-label). Prefer an SBranch from a loop-merge block that jumps past
	//    taken_dst to T, when the taken arm can also reach T.
	//
	//    Example (PS 210017d0): SCbranchVccz → 0a84; false path loops then
	//    s_branch 0be8; taken falls through 0a84→0be8. Merge is 0be8, not 0a84.
	Vector<uint32_t> fall_targets;
	CollectForwardSBranchTargets(code, fallthrough_pc, taken_dst, /*only_multi_join=*/false, &fall_targets);

	uint32_t best = 0;
	for (int i = 0; i < fall_targets.Size(); i++)
	{
		const uint32_t j = fall_targets[i];
		if (j <= taken_dst)
		{
			continue;
		}
		if (!PathCanReachPc(code, taken_dst, j))
		{
			continue;
		}
		if (best == 0 || j < best)
		{
			best = j;
		}
	}
	if (best != 0)
	{
		return best;
	}

	// 3) Classic case cascade: taken path is a linear case that closes at a
	//    multi-join that fallthrough can also reach (without going through taken).
	const uint32_t linear_join = ScJoinFindTakenPathMultiJoin(code, taken_dst);
	if (linear_join != 0 && PathCanReachPc(code, fallthrough_pc, linear_join))
	{
		return linear_join;
	}

	// 4) Shared multi-join targets (stricter): both arms s_branch to the same join.
	Vector<uint32_t> fall_multi;
	Vector<uint32_t> taken_multi;
	CollectForwardSBranchTargets(code, fallthrough_pc, taken_dst, /*only_multi_join=*/true, &fall_multi);
	CollectForwardSBranchTargets(code, taken_dst, 0, /*only_multi_join=*/true, &taken_multi);
	for (int i = 0; i < fall_multi.Size(); i++)
	{
		const uint32_t j = fall_multi[i];
		if (j <= taken_dst)
		{
			continue;
		}
		for (int k = 0; k < taken_multi.Size(); k++)
		{
			if (taken_multi[k] == j && (best == 0 || j < best))
			{
				best = j;
			}
		}
	}
	return best;
}

bool ScJoinEdgeTakenDst(const ShaderCode& code, uint32_t src_pc, uint32_t join_pc, uint32_t* taken_dst)
{
	const auto& instructions = code.GetInstructions();
	for (uint32_t i = instruction_index(code, src_pc); i < instructions.Size(); i = instructions.Size())
	{
		const auto& cand = instructions.At(i);
		if (!instruction_is_conditional_branch(cand) || !operand_is_constant(cand.src[0]))
		{
			continue;
		}
		const auto taken = ShaderLabel(cand);
		if (taken.GetDst() <= cand.pc)
		{
			return false;
		}
		uint32_t fallthrough_pc = taken.GetDst();
		if (i + 1 < instructions.Size())
		{
			fallthrough_pc = instructions.At(i + 1).pc;
		}
		if (ScJoinIsLoopExitEdge(code, cand))
		{
			return false;
		}
		const uint32_t recon = ScJoinFindReconvergence(code, taken.GetDst(), fallthrough_pc);
		// Edge owns join_pc only when reconvergence analysis says so (soft empty
		// returns taken_dst; skip-over returns the shared later join).
		if (recon != join_pc)
		{
			return false;
		}
		if (taken_dst != nullptr)
		{
			*taken_dst = taken.GetDst();
		}
		return true;
	}
	return false;
}

static uint32_t InstructionIndex(const ShaderCode& code, uint32_t pc)
{
	return instruction_index(code, pc);
}

static bool ArmReachesBeforeJoin(const ShaderCode& code, uint32_t start, uint32_t target, uint32_t join)
{
	const auto& instructions = code.GetInstructions();
	std::vector<uint32_t> pending {InstructionIndex(code, start)};
	std::vector<bool> visited(instructions.Size(), false);
	while (!pending.empty())
	{
		const uint32_t index = pending.back();
		pending.pop_back();
		if (index >= instructions.Size() || visited[index])
		{
			continue;
		}
		visited[index] = true;
		const auto& inst = instructions.At(index);
		if (inst.pc < start || inst.pc >= join)
		{
			continue;
		}
		if (inst.pc == target)
		{
			return true;
		}
		if (inst.type == ShaderInstructionType::SBranch || instruction_is_conditional_branch(inst))
		{
			pending.push_back(InstructionIndex(code, ShaderLabel(inst).GetDst()));
		}
		if (inst.type != ShaderInstructionType::SBranch && inst.type != ShaderInstructionType::SEndpgm &&
		    inst.type != ShaderInstructionType::SSetpcB64)
		{
			pending.push_back(index + 1);
		}
	}
	return false;
}

static bool IsNestedIn(const ShaderCode& code, uint32_t parent_src, uint32_t child_src, uint32_t join_pc);

bool ScJoinIsNestedIn(const ShaderCode& code, uint32_t parent_src, uint32_t child_src, uint32_t join_pc)
{
	auto&      memo = sc_join_memo(code);
	const auto key  = std::make_tuple(parent_src, child_src, join_pc);
	if (const auto found = memo.nested.find(key); found != memo.nested.end())
	{
		return found->second;
	}
	const bool result = IsNestedIn(code, parent_src, child_src, join_pc);
	sc_join_memo(code).nested.emplace(key, result);
	return result;
}

static bool IsNestedIn(const ShaderCode& code, uint32_t parent_src, uint32_t child_src, uint32_t join_pc)
{
	if (parent_src >= child_src || child_src >= join_pc)
	{
		return false;
	}
	uint32_t parent_taken = 0;
	if (!ScJoinEdgeTakenDst(code, parent_src, join_pc, &parent_taken))
	{
		return false;
	}
	// False-path / cascade arm: child sits before the parent's taken target.
	if (child_src < parent_taken)
	{
		return ArmReachesBeforeJoin(code, parent_src + 4, child_src, join_pc);
	}
	// Taken arm: child is at/after the mid-label. Nest only for skip-over parents
	// (mid body continues to join and can host further same-join edges).
	// Linear case bodies that end with SBranch to join must not claim later
	// sibling edges on divergent outer paths.
	if (parent_taken < join_pc && child_src >= parent_taken)
	{
		// A sibling case can lie in the same address interval while every path
		// from this arm branches over it. Follow both conditional successors.
		return ArmReachesBeforeJoin(code, parent_taken, child_src, join_pc);
	}
	return false;
}

// Fallthrough PC of the conditional edge at src_pc, or 0 if not found.
static uint32_t EdgeFallthroughPc(const ShaderCode& code, uint32_t src_pc)
{
	const auto&    instructions = code.GetInstructions();
	const uint32_t i            = instruction_index(code, src_pc);
	return i + 1 < instructions.Size() ? instructions.At(i + 1).pc : 0;
}

uint32_t ScJoinFindOwner(const ShaderCode& code, uint32_t pc, uint32_t join_pc, const Vector<uint32_t>& sc_join_srcs)
{
	// Ownership for a terminator/fallthrough at `pc` reconverging at `join_pc`.
	//
	// 1) Exact case closer (taken block ends at pc) always wins.
	// 2) Otherwise collect edges whose *execution path* contains `pc` (not merely
	//    PC-range overlap) and pick the deepest nested one.
	//
	// PC-range alone is insufficient: an outer selection's true arm can sit at a
	// PC between a nested soft-empty's src and the shared join without ever
	// entering that soft-empty. Claiming the nested sc_join then creates an
	// illegal entry into a selection mid-construct (PS 09b580e5 regression).
	// Reachability from the edge's fallthrough/taken arm filters those cases
	// while still letting true nested fallthrough close sc_join_06dc → parent
	// (PS 62eb07df).
	uint32_t best_exact  = 0;
	bool     found_exact = false;
	Vector<uint32_t> candidates;

	for (int i = 0; i < sc_join_srcs.Size(); i++)
	{
		const uint32_t src = sc_join_srcs[i];
		if (src >= pc)
		{
			continue;
		}
		uint32_t taken_dst = 0;
		if (!ScJoinEdgeTakenDst(code, src, join_pc, &taken_dst))
		{
			continue;
		}
		// Exact case closer: the taken case block terminates at this pc.
		const auto taken_block = code.ReadBlock(taken_dst);
		if (taken_block.is_valid && taken_block.last.pc == pc)
		{
			if (!found_exact || src > best_exact)
			{
				best_exact  = src;
				found_exact = true;
			}
			continue;
		}
		const uint32_t fall_pc = EdgeFallthroughPc(code, src);
		// Cascade fallthrough / default: between the edge and its taken case body.
		if (taken_dst != join_pc && pc > src && pc < taken_dst)
		{
			if (fall_pc != 0 && PathCanReachPc(code, fall_pc, pc))
			{
				candidates.Add(src);
			}
			continue;
		}
		// Case body span [taken, join): must actually be reachable from taken.
		if (taken_dst != join_pc && taken_dst <= pc && pc < join_pc)
		{
			if (PathCanReachPc(code, taken_dst, pc))
			{
				candidates.Add(src);
			}
			continue;
		}
		// Empty-case / soft empty-case: taken is the join; pc on the false path.
		if (taken_dst == join_pc && pc > src && pc < join_pc)
		{
			if (fall_pc != 0 && PathCanReachPc(code, fall_pc, pc))
			{
				candidates.Add(src);
			}
		}
	}
	if (found_exact)
	{
		return best_exact;
	}
	if (candidates.Size() == 0)
	{
		return kScJoinNoSource;
	}
	// Deepest nesting first; tie-break highest src (innermost cascade).
	uint32_t best      = candidates[0];
	int      best_depth = ScJoinNestingDepth(code, best, join_pc, sc_join_srcs);
	for (int i = 1; i < candidates.Size(); i++)
	{
		const uint32_t src   = candidates[i];
		const int      depth = ScJoinNestingDepth(code, src, join_pc, sc_join_srcs);
		if (depth > best_depth || (depth == best_depth && src > best))
		{
			best       = src;
			best_depth = depth;
		}
	}
	return best;
}

uint32_t ScJoinFindParent(const ShaderCode& code, uint32_t src, uint32_t join_pc, const Vector<uint32_t>& sc_join_srcs)
{
	uint32_t parent = kScJoinNoSource;
	for (int i = 0; i < sc_join_srcs.Size(); i++)
	{
		const uint32_t cand = sc_join_srcs[i];
		if (cand == src)
		{
			continue;
		}
		if (ScJoinIsNestedIn(code, cand, src, join_pc))
		{
			if (parent == kScJoinNoSource || cand > parent)
			{
				parent = cand;
			}
		}
	}
	return parent;
}

static bool IsJoinSkipBranch(const ShaderCode& code, uint32_t pc)
{
	for (const auto& skip: ScJoinSkips(code))
	{
		if (skip.branch == pc)
		{
			return true;
		}
	}
	return false;
}

// Every join's sources come from one pass over the program, indexed by the
// reconvergence point; emission asks for them at every label.
static void CollectAllSources(const ShaderCode& code, std::unordered_map<uint32_t, std::vector<uint32_t>>* sources)
{
	const auto& instructions = code.GetInstructions();
	for (uint32_t i = 0; i < instructions.Size(); i++)
	{
		const auto& cand = instructions.At(i);
		if (!instruction_is_conditional_branch(cand) || !operand_is_constant(cand.src[0]))
		{
			continue;
		}
		const auto taken = ShaderLabel(cand);
		if (taken.GetDst() <= cand.pc)
		{
			continue;
		}
		// A terminating discard arm uses a local fallthrough merge, not a
		// reconvergence at its destination. Publishing an orphan sc_join there
		// would add an extra predecessor to a real, separately emitted kill body.
		if (code.ReadBlock(taken.GetDst()).is_discard)
		{
			continue;
		}
		// Loop exits keep the guest merge label under OpLoopMerge — never sc_join.
		if (ScJoinIsLoopExitEdge(code, cand) || ScJoinIsProgramExitEdge(code, cand))
		{
			continue;
		}
		// A join skip's arm reconverges at the diamond join, not at its target.
		if (IsJoinSkipBranch(code, cand.pc))
		{
			continue;
		}
		const uint32_t fall_pc = (i + 1 < instructions.Size()) ? instructions.At(i + 1).pc : taken.GetDst();
		(*sources)[ScJoinFindReconvergence(code, taken.GetDst(), fall_pc)].push_back(cand.pc);
	}
}

void ScJoinCollectSources(const ShaderCode& code, uint32_t join_pc, Vector<uint32_t>* out_srcs)
{
	EXIT_IF(out_srcs == nullptr);
	out_srcs->Clear();
	// Zero denotes an unresolved forward reconvergence, never a forward join.
	if (join_pc == 0)
	{
		return;
	}
	if (!sc_join_memo(code).sources_ready)
	{
		std::unordered_map<uint32_t, std::vector<uint32_t>> sources;
		CollectAllSources(code, &sources);
		// The collection leaves labels unchanged, so the memo is still current.
		auto& memo         = sc_join_memo(code);
		memo.sources       = std::move(sources);
		memo.sources_ready = true;
	}
	const auto& memo  = sc_join_memo(code);
	const auto  found = memo.sources.find(join_pc);
	if (found == memo.sources.end())
	{
		return;
	}
	for (const uint32_t src: found->second)
	{
		out_srcs->Add(src);
	}
}

namespace {

// A forward transfer, conditional or S_BRANCH, as the region [pc, end) it jumps over.
struct ForwardRegion
{
	uint32_t pc  = 0;
	uint32_t end = 0;
};

} // namespace

// Regions that close in a selection construct. Loop and program exits, and
// terminating discard arms, are not selections and close nothing.
static std::vector<ForwardRegion> CollectForwardRegions(const ShaderCode& code)
{
	std::vector<ForwardRegion> regions;
	for (const auto& inst: code.GetInstructions())
	{
		if ((!instruction_is_conditional_branch(inst) && inst.type != ShaderInstructionType::SBranch) || !operand_is_constant(inst.src[0]))
		{
			continue;
		}
		const uint32_t end = ShaderLabel(inst).GetDst();
		if (end <= inst.pc || code.ReadBlock(end).is_discard || ScJoinIsLoopExitEdge(code, inst) || ScJoinIsProgramExitEdge(code, inst))
		{
			continue;
		}
		regions.push_back({inst.pc, end});
	}
	return regions;
}

// The end of the innermost region around `branch_pc` that closes before
// `target`, or 0 when no region does.
static uint32_t CrossedRegionEnd(const std::vector<ForwardRegion>& regions, uint32_t branch_pc, uint32_t target)
{
	uint32_t join = 0;
	for (const auto& region: regions)
	{
		if (region.pc < branch_pc && region.end > branch_pc && region.end < target && (join == 0 || region.end < join))
		{
			join = region.end;
		}
	}
	return join;
}

// The branch must leave a region at the join and reach the target past it.
// The arm (branch, join) and the head (join, target) must be entered only
// from within, the arm must not reconverge at the join itself, and the
// branch, the join and the target must sit in the same loops.
static bool FindJoinSkip(const ShaderCode& code, const ShaderInstruction& branch, const std::vector<ForwardRegion>& regions,
                         ScJoinSkip* skip)
{
	const uint32_t target = ShaderLabel(branch).GetDst();
	if (target <= branch.pc || code.ReadBlock(target).is_discard || ScJoinIsLoopExitEdge(code, branch) ||
	    ScJoinIsProgramExitEdge(code, branch))
	{
		return false;
	}
	const uint32_t join = CrossedRegionEnd(regions, branch.pc, target);
	if (join == 0 || code.ReadBlock(join).is_discard)
	{
		return false;
	}
	const auto in_arm  = [&](uint32_t pc) { return pc > branch.pc && pc < join; };
	const auto in_head = [&](uint32_t pc) { return pc >= join && pc < target; };
	for (const auto& label: code.GetLabels())
	{
		if (label.IsDisabled())
		{
			continue;
		}
		const uint32_t src = label.GetSrc();
		const uint32_t dst = label.GetDst();
		if (src > dst)
		{
			const auto in_loop = [&](uint32_t pc) { return pc >= dst && pc <= src; };
			if (in_loop(branch.pc) != in_loop(join) || in_loop(join) != in_loop(target))
			{
				return false;
			}
			continue;
		}
		if ((in_arm(dst) && !in_arm(src)) || (dst > join && dst < target && !in_head(src)) || (dst == join && in_arm(src)))
		{
			return false;
		}
	}
	*skip = {branch.pc, join, target};
	return true;
}

// A forward edge that leaves every selection for a loop's merge or the program end.
static bool IsStructuredExit(const ShaderCode& code, uint32_t src_pc)
{
	const auto&    instructions = code.GetInstructions();
	const uint32_t index        = instruction_index(code, src_pc);
	if (index >= instructions.Size())
	{
		return false;
	}
	const auto&      inst = instructions.At(index);
	SpirvSBranchLoop loop;
	return ScJoinIsLoopExitEdge(code, inst) || ScJoinIsProgramExitEdge(code, inst) ||
	       (inst.type == ShaderInstructionType::SBranch && ScJoinFindSBranchLoopExit(code, inst, &loop));
}

static const ScJoinSkip* SkipAt(const std::vector<ScJoinSkip>& skips, uint32_t branch_pc)
{
	const auto found = std::find_if(skips.begin(), skips.end(), [branch_pc](const ScJoinSkip& skip) { return skip.branch == branch_pc; });
	return found == skips.end() ? nullptr : &*found;
}

// The arm closes at the join and the head guard at the target, so an edge
// leaving either one must close with it:
// - onto the target, skips that share the join, or a conditional branch inside
//   the head (its sc_join merge closes before the head guard at the target);
// - past the target, only loop or program exits, and from the head also
//   skips whose arm closes at this target, before the guard.
static bool SkipEdgesNest(const ShaderCode& code, const std::vector<ScJoinSkip>& skips, const ScJoinSkip& skip)
{
	const auto& instructions = code.GetInstructions();
	for (const auto& label: code.GetLabels())
	{
		const uint32_t src = label.GetSrc();
		const uint32_t dst = label.GetDst();
		if (label.IsDisabled() || src <= skip.branch || src >= skip.target || dst < skip.target)
		{
			continue;
		}
		const auto* other   = SkipAt(skips, src);
		const bool  in_head = src >= skip.join;
		if (dst == skip.target)
		{
			if (other != nullptr)
			{
				if (!in_head && other->join != skip.join)
				{
					return false;
				}
				continue;
			}
			const uint32_t idx = instruction_index(code, src);
			const bool     head_conditional =
			    in_head && idx < instructions.Size() && instruction_is_conditional_branch(instructions.At(idx)) &&
			    operand_is_constant(instructions.At(idx).src[0]) && !code.ReadBlock(dst).is_discard &&
			    !IsStructuredExit(code, src);
			if (!head_conditional)
			{
				return false;
			}
			continue;
		}
		if (!IsStructuredExit(code, src) && !(in_head && other != nullptr && other->join == skip.target))
		{
			return false;
		}
	}
	return true;
}

// Dropping a skip turns its branch into a structured edge, hence the fixed point.
static void CollectJoinSkips(const ShaderCode& code, std::vector<ScJoinSkip>* skips)
{
	const auto regions = CollectForwardRegions(code);
	for (const auto& inst: code.GetInstructions())
	{
		ScJoinSkip skip;
		if (instruction_is_conditional_branch(inst) && operand_is_constant(inst.src[0]) && FindJoinSkip(code, inst, regions, &skip))
		{
			skips->push_back(skip);
		}
	}
	for (bool changed = true; changed;)
	{
		const auto misnested =
		    std::find_if(skips->begin(), skips->end(), [&](const ScJoinSkip& skip) { return !SkipEdgesNest(code, *skips, skip); });
		changed = misnested != skips->end();
		if (changed)
		{
			skips->erase(misnested);
		}
	}
}

const std::vector<ScJoinSkip>& ScJoinSkips(const ShaderCode& code)
{
	if (!sc_join_memo(code).skips_ready)
	{
		std::vector<ScJoinSkip> skips;
		CollectJoinSkips(code, &skips);
		// The collection leaves labels unchanged, so the memo is still current.
		auto& memo       = sc_join_memo(code);
		memo.skips       = std::move(skips);
		memo.skips_ready = true;
	}
	return sc_join_memo(code).skips;
}

String8 ScJoinMergeName(uint32_t join_pc, uint32_t src_pc)
{
	return String8::FromPrintf("sc_join_%04" PRIx32 "_%04" PRIx32, join_pc, src_pc);
}

int ScJoinNestingDepth(const ShaderCode& code, uint32_t src, uint32_t join_pc, const Vector<uint32_t>& sc_join_srcs)
{
	int d = 0;
	for (int k = 0; k < sc_join_srcs.Size(); k++)
	{
		if (ScJoinIsNestedIn(code, sc_join_srcs[k], src, join_pc))
		{
			d++;
		}
	}
	return d;
}

void ScJoinOrderForEmission(const ShaderCode& code, uint32_t join_pc, const Vector<uint32_t>& sc_join_srcs, Vector<uint32_t>* out_order)
{
	EXIT_IF(out_order == nullptr);
	out_order->Clear();
	for (int i = 0; i < sc_join_srcs.Size(); i++)
	{
		out_order->Add(sc_join_srcs[i]);
	}
	// Deepest first; tie-break higher src pc (innermost cascade). Depths are
	// computed once per source rather than once per comparison.
	std::vector<int> depth(static_cast<size_t>(out_order->Size()));
	for (int i = 0; i < out_order->Size(); i++)
	{
		depth[static_cast<size_t>(i)] = ScJoinNestingDepth(code, (*out_order)[i], join_pc, sc_join_srcs);
	}
	for (int a = 0; a < out_order->Size(); a++)
	{
		for (int b = a + 1; b < out_order->Size(); b++)
		{
			const int da = depth[static_cast<size_t>(a)];
			const int db = depth[static_cast<size_t>(b)];
			if (db > da || (db == da && (*out_order)[b] > (*out_order)[a]))
			{
				std::swap((*out_order)[a], (*out_order)[b]);
				std::swap(depth[static_cast<size_t>(a)], depth[static_cast<size_t>(b)]);
			}
		}
	}
}

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
