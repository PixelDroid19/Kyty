// Guest label materialization for structured SPIR-V CFG.
//
// Emission order at a shared reconvergence PC:
//
//   1) loop-merge guest labels  (OpLoopMerge targets of nested loops)
//   2) synthetic sc_join_*      (OpSelectionMerge targets of outer SCbranch)
//   3) remaining guest labels   (outer join / loop headers)
//
// Nested loops live inside outer selections. Emitting sc_join before the loop
// merge places the loop merge outside the selection construct and produces
// "branches to the selection construct, but not to the selection header".

#include "ShaderSpirvInternal.h"

#include "ShaderSpirvScJoin.h"

#include <cinttypes>

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {

namespace {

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

bool previous_is_terminator(const ShaderInstruction& prev)
{
	return prev.type == ShaderInstructionType::SEndpgm || prev.type == ShaderInstructionType::SSetpcB64 ||
	       prev.type == ShaderInstructionType::SBranch;
}

String8 pick_guest_join_label(uint32_t join_pc, const Vector<ShaderLabel*>& guest_labels)
{
	if (guest_labels.Size() > 0)
	{
		return guest_labels[0]->ToString();
	}
	// Do not fall back to a loop-merge name — that would make sc_join close onto
	// the nested loop merge and recreate the illegal CFG edge.
	return String8::FromPrintf("label_%04" PRIx32, join_pc);
}

// Outermost selection merge (no parent). Nested loop merges branch here.
String8 pick_sc_join_root(const ShaderCode& code, uint32_t join_pc, const Vector<uint32_t>& order,
                          const Vector<uint32_t>& sc_join_srcs)
{
	if (order.Size() == 0)
	{
		return {};
	}
	for (int i = order.Size(); i > 0; i--)
	{
		const uint32_t src = order[i - 1];
		if (ScJoinFindParent(code, src, join_pc, sc_join_srcs) == kScJoinNoSource)
		{
			return ScJoinMergeName(join_pc, src);
		}
	}
	return ScJoinMergeName(join_pc, order[order.Size() - 1]);
}

bool sbranch_loop_has_labeled_exit(const ShaderCode& code, const ShaderLabel& backedge)
{
	for (const auto& inst: code.GetInstructions())
	{
		if (inst.pc < backedge.GetDst() || inst.pc >= backedge.GetSrc() || !instruction_is_conditional_branch(inst) ||
		    !operand_is_constant(inst.src[0]))
		{
			continue;
		}
		if (ShaderLabel(inst).GetDst() > backedge.GetSrc())
		{
			return true;
		}
	}
	return false;
}

void classify_backward_loop_header(const ShaderCode& code, const ShaderLabel& label, bool* is_header,
                                   bool* is_uncond_sbranch)
{
	*is_header         = false;
	*is_uncond_sbranch = false;
	if (label.GetSrc() <= label.GetDst())
	{
		return;
	}
	for (const auto& source_inst: code.GetInstructions())
	{
		if (source_inst.pc != label.GetSrc())
		{
			continue;
		}
		if (source_inst.type == ShaderInstructionType::SBranch)
		{
			*is_header         = true;
			*is_uncond_sbranch = true;
		} else if (instruction_is_conditional_branch(source_inst))
		{
			*is_header = true;
		}
		return;
	}
}

} // namespace

void Spirv::WriteLabel(int index)
{
	if (index < 0)
	{
		return;
	}

	const auto& instructions = m_code.GetInstructions();
	const auto& inst         = instructions.At(index);
	auto&       labels       = m_code.GetLabels();
	const ShaderInstruction entry;
	const auto& prev         = index == 0 ? entry : instructions.At(index - 1);

	// Partition guest labels at this PC.
	Vector<ShaderLabel*> loop_merges;
	Vector<ShaderLabel*> guest_labels;
	Vector<ShaderLabel*> back_edges;
	for (uint32_t i = labels.Size(); i > 0; i--)
	{
		auto& label = labels[i - 1];
		if (label.IsDisabled() || label.GetDst() != inst.pc)
		{
			continue;
		}
		if (ScJoinIsLoopMergeLabel(m_code, label))
		{
			loop_merges.Add(&label);
		} else if (label.GetSrc() > label.GetDst())
		{
			back_edges.Add(&label);
		} else
		{
			guest_labels.Add(&label);
		}
	}
	// The back edge targets the loop header, which must be the last block opened
	// at this PC: it hosts the guest body and OpLoopMerge, and forward entries
	// fall through into it. A header opened earlier is reachable only from its
	// own back edge, which leaves the loop without a dominating entry.
	for (uint32_t i = 0; i < back_edges.Size(); i++)
	{
		guest_labels.Add(back_edges[i]);
	}

	Vector<uint32_t> sc_join_srcs;
	ScJoinCollectSources(m_code, inst.pc, &sc_join_srcs);
	Vector<uint32_t> sc_join_order;
	if (sc_join_srcs.Size() > 0)
	{
		ScJoinOrderForEmission(m_code, inst.pc, sc_join_srcs, &sc_join_order);
	}
	SpirvSBranchLoop loop;
	const bool structured_loop_header = ScJoinFindSBranchLoop(m_code, inst.pc, &loop);
	if (structured_loop_header && guest_labels.Size() > 0)
	{
		for (uint32_t g = 0; g < guest_labels.Size(); ++g)
		{
			if (guest_labels[g]->GetSrc() == loop.latch)
			{
				auto* first = guest_labels[0];
				guest_labels[0] = guest_labels[g];
				guest_labels[g] = first;
				break;
			}
		}
	}

	const String8 guest_join   = pick_guest_join_label(inst.pc, guest_labels);
	const String8 sc_join_root = pick_sc_join_root(m_code, inst.pc, sc_join_order, sc_join_srcs);
	String8 after_loop = !sc_join_root.IsEmpty() ? sc_join_root : guest_join;
	if (loop_merges.Size() > 0 && sc_join_srcs.Size() > 0)
	{
		const uint32_t owner = ScJoinFindOwner(m_code, loop_merges[loop_merges.Size() - 1]->GetSrc(), inst.pc, sc_join_srcs);
		if (owner != kScJoinNoSource)
		{
			after_loop = ScJoinMergeName(inst.pc, owner);
		}
	}

	// pending_branch: previous block still needs a terminator OpBranch %next.
	// skip_branch_to_next: next OpLabel is already the target of a prior OpBranch
	// (do not emit a second OpBranch before it).
	bool pending_branch      = !previous_is_terminator(prev);
	bool skip_branch_to_next = false;
	int  labels_num          = 0;

	// Join skips: the skipping arms reconverge before the join, then the heads
	// they skip end at their guard merges, which clear the flags for the next
	// pass. Both close innermost (latest branch) first. When sc_join merges
	// share the target, head-local sc_joins (src >= skip.join) close inside
	// the head guard before it, and outer sc_joins (src < skip.join) after it.
	const auto& join_skips = ScJoinSkips(m_code);
	for (auto skip = join_skips.rbegin(); skip != join_skips.rend(); ++skip)
	{
		if (skip->join == inst.pc)
		{
			m_source += String8::FromPrintf("               OpBranch %%join_skip_arm_%04" PRIx32 "\n"
			                                "       %%join_skip_arm_%04" PRIx32 " = OpLabel\n",
			                                skip->branch, skip->branch);
		}
	}
	Vector<ScJoinSkip> target_skips;
	for (auto skip = join_skips.rbegin(); skip != join_skips.rend(); ++skip)
	{
		if (skip->target == inst.pc)
		{
			target_skips.Add(*skip);
		}
	}
	if (target_skips.Size() > 0 && sc_join_order.Size() == 0)
	{
		for (uint32_t k = 0; k < target_skips.Size(); k++)
		{
			const uint32_t branch = target_skips[k].branch;
			m_source += String8::FromPrintf("               OpBranch %%join_skip_guard_%04" PRIx32 "\n"
			                                "       %%join_skip_guard_%04" PRIx32 " = OpLabel\n"
			                                "               OpStore %%join_skip_%04" PRIx32 " %%false\n",
			                                branch, branch, branch);
		}
		target_skips.Clear();
	}

	// ----- Phase 1: loop-merge guest labels --------------------------------
	// Must precede sc_joins so OpLoopMerge targets stay inside the outer selection.
	for (uint32_t i = 0; i < loop_merges.Size(); i++)
	{
		const String8 name = loop_merges[i]->ToString();
		if (pending_branch && !skip_branch_to_next)
		{
			m_source += String8::FromPrintf("               OpBranch %%%s\n", name.c_str());
		}
		skip_branch_to_next = false;
		pending_branch      = false;
		m_source += String8::FromPrintf("       %%%s = OpLabel\n", name.c_str());
		labels_num++;

		if (i + 1 < loop_merges.Size())
		{
			// Chain sibling loop merges; next iteration emits OpBranch %next.
			pending_branch = true;
		} else if (!sc_join_root.IsEmpty() || guest_labels.Size() > 0)
		{
			// Leave the loop into the selection merge chain / guest join.
			// Only branch when a real successor block will be materialised —
			// never to a synthetic label_%04x that has no OpLabel.
			m_source += String8::FromPrintf("               OpBranch %%%s\n", after_loop.c_str());
			skip_branch_to_next = true; // after_loop OpLabel is next
			pending_branch      = false;
		} else
		{
			// Sole label at this PC is the loop merge: host the guest body here.
			pending_branch = false;
		}
	}

	// ----- Phase 2: synthetic sc_join merges (interleaved with target skip guards)
	bool sc_joins_branch_to_guest = false;
	if (sc_join_order.Size() > 0)
	{
		// When target_skips are present, close head-local sc_joins (src >= skip.join)
		// before their enclosing skip's guard, then the guard, then outer sc_joins.
		const auto find_enclosing_skip = [&](uint32_t src, uint32_t parent) -> uint32_t
		{
			for (uint32_t k = 0; k < target_skips.Size(); k++)
			{
				if (src >= target_skips[k].join && (parent == kScJoinNoSource || parent < target_skips[k].join))
				{
					return k;
				}
			}
			return target_skips.Size();
		};
		const auto emit_skip_guard = [&](uint32_t k)
		{
			const uint32_t branch = target_skips[k].branch;
			m_source += String8::FromPrintf("       %%join_skip_guard_%04" PRIx32 " = OpLabel\n"
			                                "               OpStore %%join_skip_%04" PRIx32 " %%false\n",
			                                branch, branch);
			labels_num++;
			// Branch to the next outer skip guard, the innermost outer sc_join, or the guest label.
			String8 guard_next;
			if (k + 1u < target_skips.Size())
			{
				guard_next = String8::FromPrintf("join_skip_guard_%04" PRIx32, target_skips[k + 1u].branch);
			} else
			{
				uint32_t outer_src = kScJoinNoSource;
				for (uint32_t s = 0; s < sc_join_order.Size(); s++)
				{
					if (sc_join_order[s] < target_skips[k].join)
					{
						outer_src = sc_join_order[s];
						break;
					}
				}
				if (outer_src != kScJoinNoSource)
				{
					guard_next = ScJoinMergeName(inst.pc, outer_src);
				} else if (guest_labels.Size() > 0)
				{
					guard_next               = guest_join;
					sc_joins_branch_to_guest = true;
					skip_branch_to_next      = true;
				}
			}
			if (!guard_next.IsEmpty())
			{
				m_source += String8::FromPrintf("               OpBranch %%%s\n", guard_next.c_str());
			}
		};

		// Linear fallthrough (no loop merges) enters the owning sc_join (or innermost
		// skip guard when no sc_join sits inside its head).
		if (loop_merges.Size() == 0 && pending_branch && !skip_branch_to_next)
		{
			// An empty fallthrough block directly after a conditional branch whose
			// merge is at inst.pc must close that branch's own sc_join first.
			uint32_t owner = kScJoinNoSource;
			if (instruction_is_conditional_branch(prev))
			{
				for (uint32_t s = 0; s < sc_join_srcs.Size(); s++)
				{
					if (sc_join_srcs[s] == prev.pc)
					{
						owner = prev.pc;
						break;
					}
				}
			}
			if (owner == kScJoinNoSource)
			{
				owner = ScJoinFindOwner(m_code, prev.pc, inst.pc, sc_join_srcs);
			}
			const uint32_t entry_src =
			    (owner != kScJoinNoSource) ? owner : sc_join_order[sc_join_order.Size() - 1];
			if (target_skips.Size() > 0 && entry_src < target_skips[0].join)
			{
				m_source += String8::FromPrintf("               OpBranch %%join_skip_guard_%04" PRIx32 "\n", target_skips[0].branch);
			} else
			{
				m_source += String8::FromPrintf("               OpBranch %%%s\n",
				                                ScJoinMergeName(inst.pc, entry_src).c_str());
			}
			skip_branch_to_next = true;
			pending_branch      = false;
		}

		// Materialize each sc_join as its own block, closing any target_skips whose
		// head has ended (src < skip.join) before outer sc_joins.
		uint32_t next_skip = 0;
		for (uint32_t s = 0; s < sc_join_order.Size(); s++)
		{
			const uint32_t src = sc_join_order[s];
			while (next_skip < target_skips.Size() && src < target_skips[next_skip].join)
			{
				emit_skip_guard(next_skip++);
			}
			const auto     name   = ScJoinMergeName(inst.pc, src);
			const uint32_t parent = ScJoinFindParent(m_code, src, inst.pc, sc_join_srcs);
			const uint32_t enc    = find_enclosing_skip(src, parent);
			// Root closes onto its enclosing skip guard if inside a head, else a real
			// guest label when one exists; otherwise the root hosts the guest body.
			const String8 next = (enc < target_skips.Size())
			                         ? String8::FromPrintf("join_skip_guard_%04" PRIx32, target_skips[enc].branch)
			                         : (parent != kScJoinNoSource) ? ScJoinMergeName(inst.pc, parent)
			                         : (guest_labels.Size() > 0)   ? guest_join
			                                                       : String8();

			// Consume skip flag from phase1/owner entry.
			skip_branch_to_next = false;

			// A join PC shared by several instructions emits the same sc_join
			// block once per WriteLabel. The first emission materialized the
			// block; a second OpLabel with the same name duplicates the SPIR-V
			// Id and makes the module invalid (drivers fail the pipeline).
			// Later bodies stay reachable through the already-emitted join and
			// their guest body labels; discard tails are dead code after the
			// first OpKill anyway.
			if (!m_emitted_sc_joins.insert(std::string(name.GetDataConst())).second)
			{
				continue;
			}

			m_source += String8::FromPrintf("       %%%s = OpLabel\n", name.c_str());
			if (!next.IsEmpty())
			{
				m_source += String8::FromPrintf("               OpBranch %%%s\n", next.c_str());
			}
			labels_num++;
			if (enc == target_skips.Size() && parent == kScJoinNoSource && !next.IsEmpty())
			{
				sc_joins_branch_to_guest = true;
				skip_branch_to_next      = true; // guest_join OpLabel is next
			}
		}
		while (next_skip < target_skips.Size())
		{
			emit_skip_guard(next_skip++);
		}
		pending_branch = false;
	}

	// ----- Phase 3: remaining guest labels (headers / outer join) ----------
	for (uint32_t g = 0; g < guest_labels.Size(); g++)
	{
		auto& label = *guest_labels[g];

		const bool discard = m_code.ReadBlock(label.GetDst()).is_discard;

		// Root sc_joins already OpBranch to the first guest label; do not emit a
		// second terminator. Same for phase1→guest when no sc_joins.
		bool skip_branch = discard || skip_branch_to_next || sc_joins_branch_to_guest ||
		                   ((previous_is_terminator(prev)) && labels_num == 0);
		skip_branch_to_next      = false;
		sc_joins_branch_to_guest = false;

		if (!skip_branch)
		{
			m_source += String8::FromPrintf("               OpBranch %%%s\n", label.ToString().c_str());
		}
		m_source += String8::FromPrintf("       %%%s = OpLabel\n", label.ToString().c_str());
		labels_num++;
		if (structured_loop_header)
		{
			if (g == 0)
			{
				m_source += LoopHeaderBranch(loop.MergeName(), String8::FromPrintf("loop_continue_%04" PRIx32, loop.latch),
				                             String8::FromPrintf("loop_body_%04" PRIx32, loop.latch), loop.latch);
			}
			continue;
		}

		// Backward SBranch / SCbranch targets are loop headers: emit OpLoopMerge.
		bool backward_loop_source    = false;
		bool backward_uncond_sbranch = false;
		classify_backward_loop_header(m_code, label, &backward_loop_source, &backward_uncond_sbranch);

		if (backward_loop_source)
		{
			if (backward_uncond_sbranch && sbranch_loop_has_labeled_exit(m_code, label))
			{
				// OpLoopMerge deferred to the labeled exit site.
				continue;
			}

			// SPIR-V requires OpLoopMerge immediately followed by OpBranch or
			// OpBranchConditional. Guest body becomes a dedicated successor.
			const String8 continue_label = String8::FromPrintf("loop_continue_%04" PRIx32, label.GetSrc());
			const String8 merge_label    = String8::FromPrintf("loop_merge_%04" PRIx32, label.GetSrc());
			const String8 body_label     = String8::FromPrintf("loop_body_%04" PRIx32, label.GetSrc());
			m_source += LoopHeaderBranch(merge_label, continue_label, body_label, label.GetSrc());
		}

		if (discard)
		{
			label.Disable();
			break;
		}
	}

	for (const auto& skip: ScJoinSkips(m_code))
	{
		if (skip.join == inst.pc)
		{
			m_source += String8::FromPrintf("%%join_skip_v_%04" PRIx32 " = OpLoad %%bool %%join_skip_%04" PRIx32 "\n"
			                                "               OpSelectionMerge %%join_skip_guard_%04" PRIx32 " None\n"
			                                "               OpBranchConditional %%join_skip_v_%04" PRIx32
			                                " %%join_skip_guard_%04" PRIx32 " %%join_skip_head_%04" PRIx32 "\n"
			                                "       %%join_skip_head_%04" PRIx32 " = OpLabel\n",
			                                skip.branch, skip.branch, skip.branch, skip.branch, skip.branch, skip.branch,
			                                skip.branch);
		}
	}

	// No labels/sc_joins at all but pending fallthrough: nothing to do (guest
	// instruction stream continues in the current block).
	(void)pending_branch;
}

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
