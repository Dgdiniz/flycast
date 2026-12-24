/*
	SH4 recompiler for a web page: which blocks are compiled together, in which
	order, and which registers each of them needs.

	This file is part of Flycast.

    Flycast is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    Flycast is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with Flycast.  If not, see <https://www.gnu.org/licenses/>.
 */
#include "build.h"

#if FEAT_SHREC == DYNAREC_JIT && HOST_CPU == CPU_WASM32
#include "rec_wasm.h"

#include <algorithm>

namespace recwasm
{

// More than this makes more code of the same blocks, and it runs no faster
constexpr size_t MaxBlocks = 6;
constexpr size_t MaxOps = 300;
// A block joins the region of one that runs up to this many times as often
constexpr u32 RunShare = 16;

static void add(RegSet& set, const shil_param& param)
{
	if (param.is_reg())
		for (u32 i = 0; i < param.count(); i++)
			set.set(param._reg + i);
}

static void add(RegSet& set, int first, int last)
{
	for (int reg = first; reg <= last; reg++)
		set.set(reg);
}

OpRegs registersOf(const shil_opcode& op)
{
	OpRegs regs;
	switch (op.op)
	{
	case shop_ifb:
	case shop_illegal:
		regs.contextIn.set();
		regs.contextOut.set();
		break;

	case shop_sync_sr:
		add(regs.contextIn, reg_r0, reg_r7);
		add(regs.contextIn, reg_r0_Bank, reg_r7_Bank);
		regs.contextIn.set(reg_sr_status);
		regs.contextIn.set(reg_sr_T);
		regs.contextOut = regs.contextIn;
		break;

	case shop_sync_fpscr:
		regs.contextIn.set(reg_fpscr);
		regs.contextIn.set(reg_old_fpscr);
		[[fallthrough]];
	case shop_frswap:
		add(regs.contextIn, reg_fr_0, reg_xf_15);
		regs.contextOut = regs.contextIn;
		break;

	case shop_ftrv:
		add(regs.in, op.rs1);
		add(regs.contextIn, op.rs2);
		add(regs.out, op.rd);
		break;

	case shop_div1:
		// reads the Q and M bits and sets Q
		regs.in.set(reg_sr_status);
		regs.out.set(reg_sr_status);
		[[fallthrough]];
	default:
		add(regs.in, op.rs1);
		add(regs.in, op.rs2);
		add(regs.in, op.rs3);
		add(regs.out, op.rd);
		add(regs.out, op.rd2);
		break;
	}

	return regs;
}

Graph::Graph(Block *head)
{
	nodes.emplace_back(head);
	grow();
	structure();
	analyseRegisters();
}

static Block *targetOf(const Block *block, bool branch)
{
	u32 addr = NullAddress;
	switch (block->BlockType)
	{
	case BET_StaticJump:
	case BET_StaticCall:
		if (branch)
			addr = block->BranchBlock;
		break;
	case BET_Cond_0:
	case BET_Cond_1:
		addr = branch ? block->BranchBlock : block->NextBlock;
		break;
	default:
		break;
	}
	if (addr == NullAddress)
		return nullptr;
	Block *target = (Block *)bm_GetBlock(addr).get();

	return target != nullptr && !target->temp_block ? target : nullptr;
}

// Follows the branches to the blocks that run about as often
void Graph::grow()
{
	const u32 minRuns = std::max(nodes[0].block->runs / RunShare, 8u);
	std::vector<std::pair<Block *, Block *>> targets;
	size_t ops = nodes[0].block->oplist.size();

	for (;;)
	{
		for (size_t i = targets.size(); i < nodes.size(); i++)
			targets.emplace_back(targetOf(nodes[i].block, true), targetOf(nodes[i].block, false));

		Block *best = nullptr;
		auto consider = [&](Block *block) {
			if (block != nullptr && block->runs >= minRuns
					&& (best == nullptr || block->runs > best->runs)
					&& ops + block->oplist.size() <= MaxOps
					&& std::none_of(nodes.begin(), nodes.end(), [block](const Node& node) { return node.block == block; }))
				best = block;
		};
		if (nodes.size() < MaxBlocks)
			for (const auto& [branch, next] : targets)
			{
				consider(branch);
				consider(next);
			}
		if (best == nullptr)
			break;
		nodes.emplace_back(best);
		ops += best->oplist.size();
	}

	auto find = [this](const Block *block) {
		if (block != nullptr)
			for (size_t i = 0; i < nodes.size(); i++)
				if (nodes[i].block == block)
					return (int)i;
		return -1;
	};
	for (size_t i = 0; i < nodes.size(); i++)
	{
		nodes[i].branch = find(targets[i].first);
		nodes[i].next = find(targets[i].second);
	}
}

// Orders the nodes, and leaves out the branches WebAssembly has no way to
// write: those that enter a loop past its start.
void Graph::structure()
{
	bool dropped;
	do {
		dropped = false;
		visit();
		computeDominators();
		for (Node& node : nodes)
			if (node.order >= 0)
				for (int *target : { &node.branch, &node.next })
					if (*target >= 0 && nodes[*target].order <= node.order
							&& !dominates(*target, (int)(&node - &nodes[0])))
					{
						*target = -1;
						dropped = true;
					}
	} while (dropped);

	std::vector<int> forward(nodes.size());
	for (const Node& node : nodes)
		if (node.order >= 0)
			for (int target : { node.branch, node.next })
				if (target >= 0)
				{
					if (nodes[target].order <= node.order)
						nodes[target].loop = true;
					else if (++forward[target] > 1)
						nodes[target].merge = true;
				}
}

// Numbers the nodes in reverse postorder
void Graph::visit()
{
	std::vector<int> postorder;
	std::vector<bool> seen(nodes.size());
	// node, targets already visited
	std::vector<std::pair<int, int>> path { { 0, 0 } };
	seen[0] = true;
	while (!path.empty())
	{
		auto& [index, visited] = path.back();
		if (visited == 2)
		{
			postorder.push_back(index);
			path.pop_back();
			continue;
		}
		const int target = visited++ == 0 ? nodes[index].branch : nodes[index].next;
		if (target >= 0 && !seen[target])
		{
			seen[target] = true;
			path.push_back({ target, 0 });
		}
	}
	for (Node& node : nodes)
		node.order = -1;
	for (size_t i = 0; i < postorder.size(); i++)
		nodes[postorder[i]].order = (int)(postorder.size() - 1 - i);
}

void Graph::computeDominators()
{
	std::vector<int> byOrder(nodes.size(), -1);
	for (size_t i = 0; i < nodes.size(); i++)
	{
		nodes[i].dominator = -1;
		if (nodes[i].order >= 0)
			byOrder[nodes[i].order] = (int)i;
	}
	nodes[0].dominator = 0;
	bool changed;
	do {
		changed = false;
		for (int index : byOrder)
		{
			if (index <= 0)
				continue;
			int common = -1;
			for (size_t i = 0; i < nodes.size(); i++)
			{
				const Node& from = nodes[i];
				if (from.dominator < 0 || (from.branch != index && from.next != index))
					continue;
				if (common < 0) {
					common = (int)i;
					continue;
				}
				int other = (int)i;
				while (common != other)
				{
					while (nodes[common].order > nodes[other].order)
						common = nodes[common].dominator;
					while (nodes[other].order > nodes[common].order)
						other = nodes[other].dominator;
				}
			}
			if (common != nodes[index].dominator)
			{
				nodes[index].dominator = common;
				changed = true;
			}
		}
	} while (changed);
}

bool Graph::dominates(int a, int b) const
{
	while (nodes[b].order > nodes[a].order)
		b = nodes[b].dominator;
	return a == b;
}

void Graph::analyseRegisters()
{
	std::vector<std::vector<OpRegs>> regs(nodes.size());
	std::vector<int> byOrder(nodes.size(), -1);
	for (size_t i = 0; i < nodes.size(); i++)
	{
		const Node& node = nodes[i];
		if (node.order < 0)
			continue;
		byOrder[node.order] = (int)i;
		for (const shil_opcode& op : node.block->oplist)
			regs[i].push_back(registersOf(op));
	}

	// What each block leaves in local variables goes to those that follow
	std::vector<RegSet> dirtyAtEnd(nodes.size());
	bool changed;
	do {
		changed = false;
		for (int i : byOrder)
		{
			if (i < 0)
				continue;
			RegSet dirty = nodes[i].dirty;
			for (const OpRegs& op : regs[i])
			{
				dirty &= ~(op.contextIn | op.contextOut);
				dirty |= op.out;
			}
			// only of use inside a block
			dirty.reset(reg_pc_dyn);
			dirty.reset(reg_temp);
			dirtyAtEnd[i] = dirty;
			for (int target : { nodes[i].branch, nodes[i].next })
				if (target >= 0 && (dirty & ~nodes[target].dirty).any())
				{
					nodes[target].dirty |= dirty;
					changed = true;
				}
		}
	} while (changed);

	// A block may be the last one to run, wherever it leads, so what it leaves
	// in local variables must be there to be written to the context.
	do {
		changed = false;
		for (auto it = byOrder.rbegin(); it != byOrder.rend(); ++it)
		{
			if (*it < 0)
				continue;
			Node& node = nodes[*it];
			const Block *block = node.block;
			RegSet live = dirtyAtEnd[*it];
			for (int target : { node.branch, node.next })
				if (target >= 0)
					live |= nodes[target].live;
			if (BET_GET_CLS(block->BlockType) == BET_CLS_Dynamic || block->has_jcond)
				live.set(reg_pc_dyn);
			else if (BET_GET_CLS(block->BlockType) == BET_CLS_COND)
				live.set(reg_sr_T);

			// The registers in local variables only before each operation
			std::vector<RegSet> dirtyBefore;
			RegSet dirty = node.dirty;
			for (const OpRegs& op : regs[*it])
			{
				dirtyBefore.push_back(dirty);
				dirty &= ~(op.contextIn | op.contextOut);
				dirty |= op.out;
			}
			node.liveAfter.resize(regs[*it].size());
			for (size_t i = regs[*it].size(); i-- > 0; )
			{
				const OpRegs& op = regs[*it][i];
				node.liveAfter[i] = live;
				live &= ~(op.out | op.contextOut);
				live |= op.in | (op.contextIn & dirtyBefore[i]);
			}
			if (!block->sh4Code.empty())
				live |= node.dirty;
			if (live != node.live)
			{
				node.live = live;
				changed = true;
			}
		}
	} while (changed);
}

}	// namespace recwasm
#endif
