/*
	SH4 recompiler for a web page: what its parts share.

	A page can't write machine code: it hands WebAssembly modules to the
	browser, which compiles them. That costs too much to do block by block, so
	a block starts by being executed by C++, one intermediate operation (shil)
	after the other (shil_exec.cpp). One that runs often is compiled together
	with the blocks it leads to, as one function that holds the SH4's registers
	in local variables from one block to the next (region.cpp says which
	blocks, compiler.cpp writes the function). rec_wasm.cpp chooses, and runs
	them.

	After flycast-wasm, Nick Somers's port of Flycast to the browser
	(https://github.com/nasomers/flycast-wasm, GPL-2.0).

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
#pragma once
#include "hw/sh4/dyna/blockmanager.h"
#include "hw/sh4/dyna/ngen.h"
#include "wasm_code.h"

#include <bitset>
#include <vector>

namespace recwasm
{

struct Block;

// The blocks compiled as one function, which starts with the first of them
struct Region
{
	std::vector<Block *> blocks;
};

struct Block : public RuntimeBlockInfo
{
	~Block() override;
	// Called when the block is discarded
	u32 Relink() override;

	bool codeChanged() const;

	// Times it was executed by C++
	u32 runs = 0;
	// Waiting to be compiled
	bool queued = false;
	// The SH4 code it was decoded from, if its page isn't write protected and
	// it must be compared with what is there before each run
	std::vector<u8> sh4Code;
	// The compiled code that starts here
	Region *region = nullptr;
	// All the compiled code this block is a part of
	std::vector<Region *> regions;
};

using RegSet = std::bitset<sh4_reg_count>;

// A block in a region
struct Node
{
	explicit Node(Block *block) : block(block) {}

	Block *block;
	// Where it goes when its branch is taken and when it isn't: nodes of the
	// region, or -1 for what is outside of it
	int branch = -1;
	int next = -1;

	// Place in reverse postorder: a node comes before those it leads to,
	// except when it leads back to the start of a loop. -1 if it isn't reachable.
	int order = -1;
	// The closest node that is on every path from the first one to this one
	int dominator = -1;
	// Some node leads back here
	bool loop = false;
	// More than one node leads here, not counting those that lead back
	bool merge = false;

	// Registers that may hold values not written to the context yet, and
	// those whose values are needed, when the block starts
	RegSet dirty;
	RegSet live;
	// Registers needed after each operation
	std::vector<RegSet> liveAfter;
};

// The registers an operation uses, as the compiler implements it
struct OpRegs
{
	// Read from local variables, and written to them
	RegSet in;
	RegSet out;
	// Read from the context, and written to it, by C++
	RegSet contextIn;
	RegSet contextOut;
};

class Graph
{
public:
	// Finds the blocks to compile with this one
	explicit Graph(Block *head);

	std::vector<Node> nodes;

private:
	void grow();
	void structure();
	void visit();
	void computeDominators();
	bool dominates(int a, int b) const;
	void analyseRegisters();
};

OpRegs registersOf(const shil_opcode& op);

static inline bool isFloatReg(int reg) {
	return reg >= reg_fr_0 && reg <= reg_xf_15;
}

// Writes the function for a region
wasm::Function compileRegion(const Graph& graph, Sh4Context& ctx, wasm::Module& module);

// Runs a block in C++, and sets the next pc
void executeBlock(Sh4Context& ctx, Block& block);
// Same for one of its operations, called by compiled code. Returns false if it
// raised an exception, in which case the block ends there.
s32 executeOp(const Block *block, const shil_opcode *op);

// A block of compiled code only goes on to the next one of its region with
// more cycles left than this: 0, or a lot once a block has been discarded, as
// it may be one of the region's.
extern s32 cycleLimit;
// What it does otherwise. All registers and the next pc must be in the context.
// Returns whether it can go on there, now with the cycles of the next time slice.
s32 endSlice(s32 cycles);

// The type of all functions called with an SH4 address: they take the cycles
// left in the time slice and return what they leave of them
using EntryPoint = s32 (*)(s32 cycles);

// Whether the browser has WebAssembly's tail calls
extern bool tailCalls;

}	// namespace recwasm
