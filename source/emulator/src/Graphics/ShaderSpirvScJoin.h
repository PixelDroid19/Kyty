#ifndef EMULATOR_SRC_GRAPHICS_SHADERSPIRVSCJOIN_H_
#define EMULATOR_SRC_GRAPHICS_SHADERSPIRVSCJOIN_H_

// Guest multi-predecessor join analysis for structured SPIR-V selections.
//
// Used by ShaderSpirvControlFlow.cpp (SBranch / SCbranch) and
// ShaderSpirvWriteLabel.cpp (sc_join_* materialization order).
//
// Keep this header free of SPIR-V text emission so join ownership can be unit
// tested and iterated without touching recompiler templates.

#include "Kyty/Core/Common.h"
#include "Kyty/Core/String8.h"
#include "Kyty/Core/Vector.h"

#include "Emulator/Graphics/Shader.h"

#include <vector>

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {

// Source PCs are word aligned and may be zero (the entry instruction).
inline constexpr uint32_t kScJoinNoSource = UINT32_MAX;

struct SpirvSBranchLoop
{
	uint32_t header = 0;
	uint32_t latch  = 0;
	uint32_t merge  = 0;
	uint32_t exit   = 0;

	[[nodiscard]] String8 HeaderName() const;
	[[nodiscard]] String8 MergeName() const;
};

// A single-entry interval loop ending in SBranch, with one exit destination.
// Several guest back edges share its final latch and structured continue block.
bool ScJoinFindSBranchLoop(const ShaderCode& code, uint32_t header, SpirvSBranchLoop* loop);
bool ScJoinFindSBranchLoopContaining(const ShaderCode& code, uint32_t pc, SpirvSBranchLoop* loop);
bool ScJoinFindSBranchLoopExit(const ShaderCode& code, const ShaderInstruction& inst, SpirvSBranchLoop* loop);

// Static branch edges (SBranch / SCbranch*) that land on pc.
int ScJoinCountLabelSources(const ShaderCode& code, uint32_t pc);

// First multi-join reached linearly from start_pc without a divergent branch.
// Handles "case: ...; s_branch join" and fallthrough into a multi-join.
uint32_t ScJoinFindTakenPathMultiJoin(const ShaderCode& code, uint32_t start_pc);

// Next multi-join at or after start_pc in program order (ignores nested CF).
uint32_t ScJoinFindNextMultiJoin(const ShaderCode& code, uint32_t start_pc);

// Reconvergence for a forward conditional.
// Returns taken_dst for soft empty-case (fallthrough reaches taken), a later
// shared join for skip-over, or 0 if the edge cannot be structured.
// fallthrough_pc is the instruction after the branch.
uint32_t ScJoinFindReconvergence(const ShaderCode& code, uint32_t taken_dst, uint32_t fallthrough_pc);

// True if forward SCbranch at src_pc reconverges at join_pc; optional taken_dst.
bool ScJoinEdgeTakenDst(const ShaderCode& code, uint32_t src_pc, uint32_t join_pc, uint32_t* taken_dst);

// Nested cascade / skip-over: child_src sits under parent_src at the same join.
bool ScJoinIsNestedIn(const ShaderCode& code, uint32_t parent_src, uint32_t child_src, uint32_t join_pc);

// Owner sc_join source for a terminator/fallthrough pc, or kScJoinNoSource.
uint32_t ScJoinFindOwner(const ShaderCode& code, uint32_t pc, uint32_t join_pc, const Vector<uint32_t>& sc_join_srcs);

// Tightest enclosing parent among sc_join_srcs, or kScJoinNoSource (guest join).
uint32_t ScJoinFindParent(const ShaderCode& code, uint32_t src, uint32_t join_pc, const Vector<uint32_t>& sc_join_srcs);

// Collect forward conditional edges that own a synthetic merge at join_pc.
// Terminating discard arms and loop exits use different merge ownership.
void ScJoinCollectSources(const ShaderCode& code, uint32_t join_pc, Vector<uint32_t>* out_srcs);

// Synthetic merge name: sc_join_<join>_<src>.
String8 ScJoinMergeName(uint32_t join_pc, uint32_t src_pc);

// Nesting depth of src among sc_join_srcs (number of enclosing parents).
int ScJoinNestingDepth(const ShaderCode& code, uint32_t src, uint32_t join_pc, const Vector<uint32_t>& sc_join_srcs);

// Order sources deepest-first for emission (children before parents).
void ScJoinOrderForEmission(const ShaderCode& code, uint32_t join_pc, const Vector<uint32_t>& sc_join_srcs,
                            Vector<uint32_t>* out_order);

// A forward conditional whose target lies past the end (the join) of the
// innermost forward region around it, such as a diamond's join or the end of
// a skipped arm. The head between the join and the target is reached from
// both sides of that region, so no selection construct can own the edge:
// emission reconverges the branch's arm at the join and runs the head only
// when the branch was not taken, through a flag the branch sets.
struct ScJoinSkip
{
	uint32_t branch = 0; // the conditional
	uint32_t join   = 0; // end of the region the branch leaves, first instruction of the head
	uint32_t target = 0; // branch target, first instruction after the head
};

// Every join skip of the program, in branch order. A later skip sharing a
// join or a target with an earlier one is nested inside it.
const std::vector<ScJoinSkip>& ScJoinSkips(const ShaderCode& code);

// True when a forward conditional is a structured loop exit (jumps past a
// backward SBranch that closes a loop containing the exit).
bool ScJoinIsLoopExitEdge(const ShaderCode& code, const ShaderInstruction& exit_inst);

// True when a forward conditional outside every loop targets S_ENDPGM. Such an
// edge ends the wave and is emitted as a local early return, never as a join.
bool ScJoinIsProgramExitEdge(const ShaderCode& code, const ShaderInstruction& inst);

// True when an S_BARRIER follows the instruction in program order.
bool ScJoinExitPrecedesBarrier(const ShaderCode& code, const ShaderInstruction& inst);

// Guest label at a join PC that is the structured OpLoopMerge target (not an
// sc_join). Used by WriteLabel to emit loop merges before selection sc_joins.
bool ScJoinIsLoopMergeLabel(const ShaderCode& code, const ShaderLabel& label);

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED

#endif /* EMULATOR_SRC_GRAPHICS_SHADERSPIRVSCJOIN_H_ */
