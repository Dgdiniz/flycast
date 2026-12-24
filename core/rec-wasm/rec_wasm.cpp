/*
	SH4 recompiler for a web page: runs the blocks, and chooses the ones to
	compile.

	A block's code is an entry of the page's function table, which is what a
	function pointer is in WebAssembly. A new block's entry leads to runCold(),
	which executes it in C++ and counts its runs. Those that run often wait in
	a queue, and are compiled a few dozen at a time, once in a while: a module
	costs the browser about the same time whether it holds one function or many.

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
#include "hw/sh4/modules/mmu.h"
#include "hw/sh4/sh4_core.h"
#include "hw/sh4/sh4_interrupts.h"
#include "hw/sh4/sh4_mem.h"

#include <algorithm>
#include <climits>
#include <deque>
#include <memory>

#ifdef REC_WASM_TEST
#include <emscripten.h>
#endif

namespace recwasm
{

s32 cycleLimit;
bool tailCalls;

namespace
{

// A block takes this much of the code buffer, where nothing is really written:
// that is how the core knows when there are too many blocks.
constexpr u32 BlockCodeSize = 256;
// How many times a block runs before it's compiled
#ifdef REC_WASM_TEST
u32 HotRuns = 100;
#else
constexpr u32 HotRuns = 100;
#endif
// The most blocks to start compiling from in one go, and how many time slices
// to wait before the next ones: about 8 ms
constexpr size_t BatchSize = 64;
constexpr u32 BatchPeriod = 3600;
// A small module costs the browser about as much time as a large one, and some
// versions of Chromium keep a megabyte for each. So blocks wait until there are
// this many of them, or until one of them has run this many times.
constexpr size_t BatchWanted = 32;
constexpr u32 UrgentRuns = 2000;

template<typename F>
u32 functionIndex(F *function) {
	return (u32)(uintptr_t)function;
}

s32 runCold(s32 cycles);
s32 runNewBlock(s32 cycles);

class WasmDynarec : public Sh4Dynarec
{
public:
	void init(Sh4Context& sh4ctx, Sh4CodeBuffer& codeBuffer) override
	{
		// Compiled code adds page numbers
		verify(((uintptr_t)&mem_b[0] & PAGE_MASK) == 0);
		ctx = &sh4ctx;
		this->codeBuffer = &codeBuffer;
		if (blocks.empty())
		{
			tailCalls = wasm::hasTailCalls();
			blocks.resize(codeBuffer.getSize() / BlockCodeSize);
			firstEntry = wasm::growTable((u32)blocks.size());
			for (u32 i = 0; i < blocks.size(); i++)
				wasm::setEntry(firstEntry + i, functionIndex(runCold));
		}
		rdv_SetFailedToFindBlockHandler((void (*)())runNewBlock);
		// bm_ResetCache() only sets the entries that blocks have used
		bm_vmem_pagefill(p_sh4rcb->fpcb, sizeof(p_sh4rcb->fpcb));
	}

	RuntimeBlockInfo *allocateBlock() override {
		return new Block();
	}

	void compile(RuntimeBlockInfo *info, bool smc_checks, bool optimise) override
	{
		Block *block = static_cast<Block *>(info);
		const u32 index = (u32)((u8 *)codeBuffer->get() - (u8 *)codeBuffer->getBase()) / BlockCodeSize;
		codeBuffer->advance(BlockCodeSize);
		blocks[index] = block;
		block->code = (DynarecCodeEntryPtr)(uintptr_t)(firstEntry + index);
		block->host_code_size = 1;
		if (smc_checks)
		{
			const u8 *code = GetMemPtr(block->addr, block->sh4_code_size);
			if (code != nullptr)
				block->sh4Code.assign(code, code + block->sh4_code_size);
		}
	}

	// All blocks are about to be discarded
	void reset() override
	{
		queue.clear();
		urgent = false;
		for (Block *block : blocks)
			if (block != nullptr)
				release(block);
		std::fill(blocks.begin(), blocks.end(), nullptr);
	}

	void mainloop(void *) override
	{
		stopped = false;
		try {
			do {
				s32 cycles = ctx->cycle_counter;
				do {
					cycleLimit = 0;
					cycles = ((EntryPoint)bm_GetCodeByVAddr(ctx->pc))(cycles);
				} while (cycles > 0);
				if (stopped)
					break;
				ctx->cycle_counter = cycles;
				nextSlice();
			} while (ctx->CpuRunning);
		} catch (const SH4ThrownException& ex) {
			ERROR_LOG(DYNAREC, "SH4ThrownException in mainloop code %x", ex.expEvn);
			throw FlycastException("Fatal: Unhandled SH4 exception");
		}
		// Only of use inside a block, so compiled code leaves them out of the context.
		// A saved state must not depend on which blocks were compiled.
		ctx->jdyn = 0;
		ctx->temp_reg = 0;
	}

	// Runs a block that isn't compiled
	s32 run(s32 cycles)
	{
		Block *block = blockAt(bm_GetCodeByVAddr(ctx->pc));
		ctx->cycle_counter = cycles;
		if (!block->sh4Code.empty() && block->codeChanged())
		{
			rdv_BlockCheckFail(block->addr);
			return ctx->cycle_counter;
		}
		if (mmu_enabled())
		{
			if (ctx->pc != block->vaddr)
			{
				// same code at another virtual address
				rdv_BlockCheckFail(block->addr);
				return ctx->cycle_counter;
			}
			if (block->has_fpu_op && ctx->sr.FD == 1)
			{
				Do_Exception(block->vaddr, Sh4Ex_FpuDisabled);
				return ctx->cycle_counter;
			}
		}
		// Memory accesses can only be translated in C++
		else if (++block->runs >= HotRuns)
		{
			if (!block->queued)
			{
				block->queued = true;
				queue.push_back(block);
			}
			else if (block->runs >= UrgentRuns)
				urgent = true;
		}
		ctx->cycle_counter -= block->guest_cycles;
		executeBlock(*ctx, *block);

		return ctx->cycle_counter;
	}

	s32 runNew(s32 cycles)
	{
		ctx->cycle_counter = cycles;
		const EntryPoint code = (EntryPoint)rdv_FailedToFindBlock(ctx->pc);

		return code(ctx->cycle_counter);
	}

	// See recwasm::endSlice()
	bool endSlice(s32 cycles)
	{
		ctx->cycle_counter = cycles;
		if (cycles > 0)
			return false;
		const bool interrupted = nextSlice();
		stopped = !ctx->CpuRunning;

		return !interrupted && !stopped && cycleLimit == 0;
	}

	void discard(Block *block)
	{
		release(block);
		// The one that is running may lead to this block
		cycleLimit = INT_MAX;
	}

	void forget(const Block *block)
	{
		if (block->code == nullptr)
			return;
		Block *& entry = blocks[functionIndex(block->code) - firstEntry];
		if (entry == block)
			entry = nullptr;
	}

	void handleException(host_context_t& context) override {}
	bool rewrite(host_context_t& context, void *faultAddress) override {
		return false;
	}
	void canonStart(const shil_opcode *op) override {}
	void canonParam(const shil_opcode *op, const shil_param *param, CanonicalParamType paramType) override {}
	void canonCall(const shil_opcode *op, void *function) override {}
	void canonFinish(const shil_opcode *op) override {}

#ifdef REC_WASM_TEST
	u32 countRegions() const {
		return (u32)std::count_if(blocks.begin(), blocks.end(), [](const Block *block) {
			return block != nullptr && block->region != nullptr;
		});
	}
#endif

private:
	Block *blockAt(DynarecCodeEntryPtr code) const {
		return blocks[functionIndex(code) - firstEntry];
	}

	// Returns whether an interrupt was taken
	bool nextSlice()
	{
		ctx->cycle_counter += SH4_TIMESLICE;
		const bool interrupted = UpdateSystem_INTC();
		if (++slices >= BatchPeriod && !queue.empty() && (urgent || queue.size() >= BatchWanted))
		{
			slices = 0;
			urgent = false;
			compileQueue();
		}
		return interrupted;
	}

	void compileQueue()
	{
		wasm::Module module;
		const u32 type = module.type({ wasm::I32 }, { wasm::I32 });
		std::vector<Region *> regions;
		while (!queue.empty() && regions.size() < BatchSize)
		{
			Block *head = queue.front();
			queue.pop_front();
			const Graph graph(head);
			module.add(compileRegion(graph, *ctx, module), type, functionIndex(head->code));

			head->region = new Region();
			regions.push_back(head->region);
			for (const Node& node : graph.nodes)
				if (node.order >= 0)
				{
					head->region->blocks.push_back(node.block);
					node.block->regions.push_back(head->region);
				}
		}
		if (!wasm::instantiate(module))
			// They will be executed in C++ for good
			for (Region *region : regions)
				release(region);
	}

	// Forgets what was compiled
	void release(Region *region)
	{
		Block *head = region->blocks[0];
		head->region = nullptr;
		wasm::setEntry(functionIndex(head->code), functionIndex(runCold));
		for (Block *block : region->blocks)
			block->regions.erase(std::find(block->regions.begin(), block->regions.end(), region));
		delete region;
	}

	void release(Block *block)
	{
		if (block->queued && block->region == nullptr)
		{
			auto it = std::find(queue.begin(), queue.end(), block);
			if (it != queue.end())
				queue.erase(it);
		}
		while (!block->regions.empty())
		{
			Region *region = block->regions.back();
			// it's compiled again once it has run enough
			region->blocks[0]->queued = false;
			region->blocks[0]->runs = 0;
			release(region);
		}
	}

	Sh4Context *ctx = nullptr;
	Sh4CodeBuffer *codeBuffer = nullptr;
	// The first entry of the function table that is ours, and the block for each of them
	u32 firstEntry = 0;
	std::vector<Block *> blocks;
	// Blocks to be compiled
	std::deque<Block *> queue;
	// Time slices since the last ones were
	u32 slices = 0;
	// One of them has run a lot since it was queued
	bool urgent = false;
	// The core has been asked to stop, and compiled code has already started the next time slice
	bool stopped = false;
};

WasmDynarec instance;

s32 runCold(s32 cycles) {
	return instance.run(cycles);
}

s32 runNewBlock(s32 cycles) {
	return instance.runNew(cycles);
}

}	// namespace

s32 endSlice(s32 cycles) {
	return instance.endSlice(cycles);
}

Block::~Block() {
	instance.forget(this);
}

u32 Block::Relink()
{
	instance.discard(this);
	return 0;
}

bool Block::codeChanged() const {
	return memcmp(GetMemPtr(addr, sh4_code_size), sh4Code.data(), sh4Code.size()) != 0;
}

}	// namespace recwasm

Sh4Dynarec *getWasmDynarec() {
	return &recwasm::instance;
}

#ifdef REC_WASM_TEST
// To run the same frames with and without compiled code, and compare what they leave
extern "C"
{
	EMSCRIPTEN_KEEPALIVE void rec_setHotRuns(unsigned runs) {
		recwasm::HotRuns = runs;
	}
	EMSCRIPTEN_KEEPALIVE unsigned rec_countRegions() {
		return recwasm::instance.countRegions();
	}
}
#endif
#endif
