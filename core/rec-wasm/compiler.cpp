/*
	SH4 recompiler for a web page: writes the WebAssembly function for a region.

	The fast paths for the console's RAM and store queues, and the way several
	operations are written, come from flycast-wasm
	(https://github.com/nasomers/flycast-wasm, Nick Somers, GPL-2.0). The order
	of blocks, loops and branches is Norman Ramsey's "Beyond Relooper" (2022).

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
#include "fpu.h"
#include "hw/mem/addrspace.h"
#include "hw/sh4/sh4_core.h"
#include "hw/sh4/sh4_interrupts.h"
#include "hw/sh4/sh4_mem.h"
#include "hw/sh4/sh4_rom.h"
#include "oslib/virtmem.h"

#include <algorithm>
#include <array>

#define SHIL_MODE 2
#include "hw/sh4/dyna/shil_canonical.h"

namespace recwasm
{

using namespace wasm;

namespace
{

// A module's addresses are 32 bits
template<typename T>
u32 addressOf(T *p) {
	return (u32)(uintptr_t)p;
}

void blockCheckFail(u32 addr) {
	rdv_BlockCheckFail(addr);
}

// The bits of singles without their sign
constexpr u32 FirstNormal = 0x00800000;
constexpr u32 Infinity32 = 0x7f800000;

struct alignas(16) Vector {
	std::array<u32, 4> v;
};

// Finds the results that take C++. They are up to the first normal number, that
// a denormal one may have been rounded to, but not zero: up to `rareLast` once
// 1 is subtracted. Or from infinity on, for those not a number: same, once
// infinity is subtracted. The vector has twice the same result, for one test each.
const Vector rareStart {{ 0u - 1, 0u - Infinity32, 1u << 31, 1u << 31 }};
const Vector rareLast {{ FirstNormal - 1, ~Infinity32 & ~(1u << 31), 0, 0 }};
// With four different results it takes two comparisons
const Vector minusOne {{ ~0u, ~0u, ~0u, ~0u }};
const Vector rareSmall {{ FirstNormal - 1, FirstNormal - 1, FirstNormal - 1, FirstNormal - 1 }};
const Vector infinity {{ Infinity32, Infinity32, Infinity32, Infinity32 }};
// The bits of a double that a single doesn't have
const Vector extraBits {{ 0x1fffffff, 0, 0x1fffffff, 0 }};

class RegionCompiler
{
public:
	RegionCompiler(const Graph& graph, Sh4Context& ctx, Module& module)
		: nodes(graph.nodes), ctx(ctx), module(module), f(1)
	{
		regLocals.fill(-1);
		entryType = module.type({ I32 }, { I32 });
		// Only code that goes on to another of its blocks can go on to a discarded one
		if (std::any_of(nodes.begin(), nodes.end(), [](const Node& node) {
				return node.order >= 0 && (node.branch >= 0 || node.next >= 0);
			}))
			limit = f.addLocal(I32);
		address = f.addLocal(I32);
		temp = f.addLocal(I32);
	}

	Function compile()
	{
		labels.resize(nodes.size());
		loadRegisters(nodes[0].live);
		writeTree(0);
		f.op(op_unreachable);

		return f;
	}

private:
	struct Labels
	{
		int start = 0;	// of a loop, to go back to
		int place = 0;	// of a node several others lead to
	};

	// Writes a node, then those it dominates
	void writeTree(int index)
	{
		// More than one node leads to these, so they can't be written where the branch is.
		// The last ones in order come first, since the others may lead to them.
		std::vector<int> merges;
		for (size_t i = 0; i < nodes.size(); i++)
			if (nodes[i].merge && nodes[i].dominator == index && nodes[i].order >= 0 && (int)i != index)
				merges.push_back((int)i);
		std::sort(merges.begin(), merges.end(), [this](int a, int b) {
			return nodes[a].order > nodes[b].order;
		});

		if (nodes[index].loop)
			labels[index].start = f.loop();
		for (int merge : merges)
			labels[merge].place = f.block();
		writeBlock(index);
		for (auto it = merges.rbegin(); it != merges.rend(); ++it)
		{
			f.end();
			writeTree(*it);
		}
		if (nodes[index].loop)
			f.end();
	}

	void goTo(int from, int to)
	{
		if (nodes[to].order <= nodes[from].order)
			f.branch(labels[to].start);
		else if (nodes[to].merge)
			f.branch(labels[to].place);
		else
			writeTree(to);
	}

	void writeBlock(int index)
	{
		const Node& node = nodes[index];
		const Block *block = node.block;
		currentBlock = block;
		dirty = node.dirty;

		if (!block->sh4Code.empty())
			checkCode(block);

		f.get(Cycles);
		f.i32(block->guest_cycles);
		f.op(i32_sub);
		f.set(Cycles);

		for (size_t i = 0; i < block->oplist.size(); i++)
		{
			const shil_opcode& op = block->oplist[i];
			const OpRegs regs = registersOf(op);
			storeRegisters(dirty & (regs.contextIn | regs.contextOut));
			dirty &= ~(regs.contextIn | regs.contextOut);
			writeOp(op);
			loadRegisters(regs.contextOut & node.liveAfter[i]);
			dirty |= regs.out;
		}
		dirty.reset(reg_pc_dyn);
		dirty.reset(reg_temp);

		writeEnd(index);
	}

	// The code isn't write protected: look at it before running what was made of it
	void checkCode(const Block *block)
	{
		const u32 code = addressOf(GetMemPtr(block->addr, block->sh4_code_size));
		const u8 *expected = block->sh4Code.data();
		const u32 size = (u32)block->sh4Code.size();
		u32 done = 0;
		if (check == NoLocal)
			check = f.addLocal(I64);
		f.i64(0);
		f.set(check);
		auto compare = [&](Op load, Op extend, u64 value) {
			f.get(check);
			f.i32(0);
			f.memory(load, code + done);
			if (extend != op_unreachable)
				f.op(extend);
			f.i64(value);
			f.op(i64_xor);
			f.op(i64_or);
			f.set(check);
		};
		for (; size - done >= 8; done += 8)
		{
			u64 v;
			memcpy(&v, expected + done, sizeof(v));
			compare(i64_load, op_unreachable, v);
		}
		for (; size - done >= 2; done += 2)
		{
			u16 v;
			memcpy(&v, expected + done, sizeof(v));
			compare(i32_load16_u, i64_extend_i32_u, v);
		}
		f.get(check);
		f.i64(0);
		f.op(i64_ne);
		f.if_(Void, Hint::Unlikely);
		storeRegisters(dirty);
		storeCycles();
		f.i32(block->addr);
		f.call(module.import(blockCheckFail, { I32 }, {}));
		loadCycles();
		f.op(op_return);
		f.end();
	}

	// Leaving a block

	void writeEnd(int index)
	{
		const Node& node = nodes[index];
		const Block *block = node.block;

		switch (block->BlockType)
		{
		case BET_StaticJump:
		case BET_StaticCall:
			if (node.branch >= 0)
			{
				endBlock([&]() { f.i32(block->BranchBlock); });
				goTo(index, node.branch);
			}
			else {
				leave(block->BranchBlock);
			}
			break;

		case BET_Cond_0:
		case BET_Cond_1:
			writeCondition(index);
			break;

		case BET_DynamicJump:
		case BET_DynamicCall:
		case BET_DynamicRet:
			f.get(local(reg_pc_dyn));
			f.set(address);
			leave();
			break;

		case BET_StaticIntr:
		case BET_DynamicIntr:
			storeRegisters(dirty);
			setPc([&]() {
				if (block->BlockType == BET_StaticIntr)
					f.i32(block->NextBlock);
				else
					f.get(local(reg_pc_dyn));
			});
			storeCycles();
			f.call(module.import(UpdateINTC, {}, { I32 }));
			f.op(op_drop);
			loadCycles();
			f.op(op_return);
			break;

		default:
			die("Invalid block end");
			break;
		}
	}

	void writeCondition(int index)
	{
		const Node& node = nodes[index];
		const Block *block = node.block;
		const u32 condition = local(block->has_jcond ? reg_pc_dyn : reg_sr_T);
		// Where it goes when the condition is 1, and when it's 0
		int targets[] { node.branch, node.next };
		u32 pcs[] { block->BranchBlock, block->NextBlock };
		if (block->BlockType == BET_Cond_0)
		{
			std::swap(targets[0], targets[1]);
			std::swap(pcs[0], pcs[1]);
		}
		auto pushTarget = [&]() {
			f.i32(pcs[0]);
			f.i32(pcs[1]);
			f.get(condition);
			f.op(op_select);
		};
		if (targets[0] < 0 && targets[1] < 0)
		{
			pushTarget();
			f.set(address);
			leave();
			return;
		}
		endBlock(pushTarget);
		f.get(condition);
		f.if_();
		const RegSet before = dirty;
		for (int i = 0; i < 2; i++)
		{
			if (i == 1)
				f.else_();
			dirty = before;
			if (targets[i] >= 0)
				goTo(index, targets[i]);
			else
				leave(pcs[i]);
		}
		f.end();
	}

	// Before going on to another block of the region: is the time slice over?
	template<typename PushPc>
	void endBlock(PushPc pushPc)
	{
		f.get(Cycles);
		f.get(limit);
		f.op(i32_le_s);
		f.if_(Void, Hint::Unlikely);
		storeRegisters(dirty);
		setPc(pushPc);
		f.get(Cycles);
		f.call(module.import(endSlice, { I32 }, { I32 }));
		f.op(i32_eqz);
		f.if_();
		loadCycles();
		f.op(op_return);
		f.end();
		reload();
		f.end();
	}

	// Goes on to a block outside of the region
	void leave(u32 pc)
	{
		setPc([&]() { f.i32(pc); });
		goOut([&]() {
			f.i32(0);
			f.memory(i32_load, addressOf(&p_sh4rcb->fpcb[(pc >> 1) & FPCB_MASK]));
		});
	}
	// Same, to the one whose pc is in local variable `address`
	void leave()
	{
		setPc([&]() { f.get(address); });
		goOut([&]() {
			f.get(address);
			f.i32(1);
			f.op(i32_shl);
			f.i32(FPCB_MASK << 2);
			f.op(i32_and);
			f.memory(i32_load, addressOf(p_sh4rcb->fpcb));
		});
	}
	template<typename PushEntry>
	void goOut(PushEntry pushEntry)
	{
		storeRegisters(dirty);
		if (tailCalls)
		{
			f.get(Cycles);
			f.i32(0);
			f.op(i32_gt_s);
			f.if_(Void, Hint::Likely);
			f.get(Cycles);
			pushEntry();
			f.returnCallIndirect(entryType);
			f.end();
		}
		// The main loop goes on
		f.get(Cycles);
		f.op(op_return);
	}

	template<typename PushPc>
	void setPc(PushPc pushPc)
	{
		f.i32(0);
		pushPc();
		f.memory(i32_store, addressOf(&ctx.pc));
	}

	// Registers

	u32 local(int reg)
	{
		if (regLocals[reg] < 0)
			regLocals[reg] = f.addLocal(isFloatReg(reg) ? F32 : I32);
		return regLocals[reg];
	}

	u32 contextAddress(int reg) const {
		return addressOf(&ctx) + getRegOffset((Sh4RegType)reg);
	}

	void loadRegisters(const RegSet& regs)
	{
		for (size_t reg = 0; reg < regs.size(); reg++)
			if (regs[reg])
			{
				f.i32(0);
				f.memory(isFloatReg(reg) ? f32_load : i32_load, contextAddress(reg));
				f.set(local(reg));
			}
	}

	void storeRegisters(const RegSet& regs)
	{
		for (size_t reg = 0; reg < regs.size(); reg++)
			if (regs[reg])
			{
				f.i32(0);
				f.get(local(reg));
				f.memory(isFloatReg(reg) ? f32_store : i32_store, contextAddress(reg));
			}
	}

	void storeCycles()
	{
		f.i32(0);
		f.get(Cycles);
		f.memory(i32_store, addressOf(&ctx.cycle_counter));
	}

	void loadCycles()
	{
		f.i32(0);
		f.memory(i32_load, addressOf(&ctx.cycle_counter));
	}

	// After C++ that may have written to memory
	void reload()
	{
		loadCycles();
		f.set(Cycles);
		if (limit != NoLocal)
		{
			f.i32(0);
			f.memory(i32_load, addressOf(&cycleLimit));
			f.set(limit);
		}
	}

	// Operands

	void push(const shil_param& param)
	{
		if (param.is_imm())
			f.i32(param._imm);
		else
		{
			f.get(local(param._reg));
			if (isFloatReg(param._reg))
				f.op(i32_reinterpret_f32);
		}
	}

	void pushf(const shil_param& param, int index = 0)
	{
		if (param.is_imm())
			f.f32(param._imm);
		else
		{
			f.get(local(param._reg + index));
			if (!isFloatReg(param._reg))
				f.op(f32_reinterpret_i32);
		}
	}

	void pop(const shil_param& param)
	{
		if (param.is_null())
		{
			f.op(op_drop);
			return;
		}
		if (isFloatReg(param._reg))
			f.op(f32_reinterpret_i32);
		f.set(local(param._reg));
	}

	void popf(const shil_param& param, int index = 0)
	{
		if (!isFloatReg(param._reg))
			f.op(i32_reinterpret_f32);
		f.set(local(param._reg + index));
	}

	// Operations

	void unary(const shil_opcode& op, Op o)
	{
		push(op.rs1);
		f.op(o);
		pop(op.rd);
	}
	void binary(const shil_opcode& op, Op o)
	{
		push(op.rs1);
		push(op.rs2);
		f.op(o);
		pop(op.rd);
	}
	void unaryFloat(const shil_opcode& op, Op o)
	{
		pushf(op.rs1);
		f.op(o);
		popf(op.rd);
	}

	// The low half of the 64-bit value on the stack goes to rd, the high one to rd2
	void popPair(const shil_opcode& op, u32 highShift = 32)
	{
		if (wide == NoLocal)
			wide = f.addLocal(I64);
		f.set(wide);
		if (!op.rd.is_null())
		{
			f.get(wide);
			f.op(i32_wrap_i64);
			pop(op.rd);
		}
		if (!op.rd2.is_null())
		{
			f.get(wide);
			f.i64(highShift);
			f.op(i64_shr_u);
			f.op(i32_wrap_i64);
			pop(op.rd2);
		}
	}
	void push64(const shil_param& param, bool isSigned = false)
	{
		push(param);
		f.op(isSigned ? i64_extend_i32_s : i64_extend_i32_u);
	}

	void writeOp(const shil_opcode& op)
	{
		switch (op.op)
		{
		case shop_mov32:
			if (isFloatReg(op.rd._reg))
			{
				pushf(op.rs1);
				popf(op.rd);
			}
			else
			{
				push(op.rs1);
				pop(op.rd);
			}
			break;
		case shop_mov64:
			pushf(op.rs1, 0);
			pushf(op.rs1, 1);
			popf(op.rd, 1);
			popf(op.rd, 0);
			break;

		case shop_jdyn:
			push(op.rs1);
			if (!op.rs2.is_null())
			{
				push(op.rs2);
				f.op(i32_add);
			}
			pop(op.rd);
			break;
		case shop_jcond:
			push(op.rs1);
			pop(op.rd);
			break;

		case shop_readm:
			read(op);
			break;
		case shop_writem:
			write(op);
			break;
		case shop_pref:
			pref(op);
			break;

		case shop_and:
			binary(op, i32_and);
			break;
		case shop_or:
			binary(op, i32_or);
			break;
		case shop_xor:
			binary(op, i32_xor);
			break;
		case shop_not:
			push(op.rs1);
			f.i32(-1);
			f.op(i32_xor);
			pop(op.rd);
			break;
		case shop_add:
			binary(op, i32_add);
			break;
		case shop_sub:
			binary(op, i32_sub);
			break;
		case shop_neg:
			f.i32(0);
			push(op.rs1);
			f.op(i32_sub);
			pop(op.rd);
			break;
		case shop_shl:
			binary(op, i32_shl);
			break;
		case shop_shr:
			binary(op, i32_shr_u);
			break;
		case shop_sar:
			binary(op, i32_shr_s);
			break;
		case shop_ror:
			binary(op, i32_rotr);
			break;

		case shop_adc:
			push64(op.rs1);
			push64(op.rs2);
			f.op(i64_add);
			push64(op.rs3);
			f.op(i64_add);
			popPair(op);
			break;
		case shop_sbc:
			push64(op.rs1);
			push64(op.rs2);
			f.op(i64_sub);
			push64(op.rs3);
			f.op(i64_sub);
			popPair(op, 63);
			break;
		case shop_negc:
			f.i64(0);
			push64(op.rs1);
			f.op(i64_sub);
			push64(op.rs2);
			f.op(i64_sub);
			popPair(op, 63);
			break;
		case shop_rocl:
			push(op.rs1);
			f.i32(1);
			f.op(i32_shl);
			push(op.rs2);
			f.op(i32_or);
			push(op.rs1);
			f.i32(31);
			f.op(i32_shr_u);
			pop(op.rd2);
			pop(op.rd);
			break;
		case shop_rocr:
			push(op.rs1);
			f.i32(1);
			f.op(i32_shr_u);
			push(op.rs2);
			f.i32(31);
			f.op(i32_shl);
			f.op(i32_or);
			push(op.rs1);
			f.i32(1);
			f.op(i32_and);
			pop(op.rd2);
			pop(op.rd);
			break;

		case shop_shld:
		case shop_shad:
			// Left by rs2, or right by -rs2 when it's negative: from 1 to 32 bits,
			// which is one, then the others.
			push(op.rs1);
			push(op.rs2);
			f.op(i32_shl);
			push(op.rs1);
			f.i32(1);
			f.op(op.op == shop_shld ? i32_shr_u : i32_shr_s);
			push(op.rs2);
			f.i32(-1);
			f.op(i32_xor);
			f.op(op.op == shop_shld ? i32_shr_u : i32_shr_s);
			push(op.rs2);
			f.i32(0);
			f.op(i32_ge_s);
			f.op(op_select);
			pop(op.rd);
			break;

		case shop_swaplb:
			push(op.rs1);
			f.i32(0xffff0000);
			f.op(i32_and);
			push(op.rs1);
			f.i32(0xff);
			f.op(i32_and);
			f.i32(8);
			f.op(i32_shl);
			f.op(i32_or);
			push(op.rs1);
			f.i32(8);
			f.op(i32_shr_u);
			f.i32(0xff);
			f.op(i32_and);
			f.op(i32_or);
			pop(op.rd);
			break;
		case shop_xtrct:
			push(op.rs1);
			f.i32(16);
			f.op(i32_shr_u);
			push(op.rs2);
			f.i32(16);
			f.op(i32_shl);
			f.op(i32_or);
			pop(op.rd);
			break;
		case shop_ext_s8:
			unary(op, i32_extend8_s);
			break;
		case shop_ext_s16:
			unary(op, i32_extend16_s);
			break;

		case shop_mul_u16:
			push(op.rs1);
			f.i32(0xffff);
			f.op(i32_and);
			push(op.rs2);
			f.i32(0xffff);
			f.op(i32_and);
			f.op(i32_mul);
			pop(op.rd);
			break;
		case shop_mul_s16:
			push(op.rs1);
			f.op(i32_extend16_s);
			push(op.rs2);
			f.op(i32_extend16_s);
			f.op(i32_mul);
			pop(op.rd);
			break;
		case shop_mul_i32:
			binary(op, i32_mul);
			break;
		case shop_mul_u64:
		case shop_mul_s64:
			push64(op.rs1, op.op == shop_mul_s64);
			push64(op.rs2, op.op == shop_mul_s64);
			f.op(i64_mul);
			popPair(op);
			break;
		case shop_div1:
			div1(op);
			break;
		case shop_div32u:
			divide(op, module.import(shil_opcl_div32u::f1::impl, { I32, I32, I32 }, { I64 }));
			popPair(op);
			break;
		case shop_div32s:
			divide(op, module.import(shil_opcl_div32s::f1::impl, { I32, I32, I32 }, { I64 }));
			popPair(op);
			break;
		case shop_div32p2:
			divide(op, module.import(shil_opcl_div32p2::f1::impl, { I32, I32, I32 }, { I32 }));
			pop(op.rd);
			break;

		case shop_test:
			push(op.rs1);
			push(op.rs2);
			f.op(i32_and);
			f.op(i32_eqz);
			pop(op.rd);
			break;
		case shop_seteq:
			binary(op, i32_eq);
			break;
		case shop_setge:
			binary(op, i32_ge_s);
			break;
		case shop_setgt:
			binary(op, i32_gt_s);
			break;
		case shop_setae:
			binary(op, i32_ge_u);
			break;
		case shop_setab:
			binary(op, i32_gt_u);
			break;
		case shop_setpeq:
			// is a byte of rs1 ^ rs2 null?
			push(op.rs1);
			push(op.rs2);
			f.op(i32_xor);
			f.tee(temp);
			f.i32(0x01010101);
			f.op(i32_sub);
			f.get(temp);
			f.i32(-1);
			f.op(i32_xor);
			f.op(i32_and);
			f.i32(0x80808080);
			f.op(i32_and);
			f.i32(0);
			f.op(i32_ne);
			pop(op.rd);
			break;

		case shop_cvt_f2i_t:
			// what isn't a number becomes the lowest one
			f.i32(0x80000000);
			pushf(op.rs1);
			f.op(i32_trunc_sat_f32_s);
			pushf(op.rs1);
			pushf(op.rs1);
			f.op(f32_ne);
			f.op(op_select);
			pop(op.rd);
			break;
		case shop_cvt_i2f_n:
		case shop_cvt_i2f_z:
			push(op.rs1);
			f.op(f64_convert_i32_s);
			f.op(f64x2_splat);
			toSingles();
			f.lane(f32x4_extract_lane, 0);
			popf(op.rd);
			break;
		case shop_fadd:
		case shop_fsub:
			add(op);
			break;
		case shop_fmul:
		case shop_fdiv:
			pushDouble(op.rs1);
			pushDouble(op.rs2);
			f.op(op.op == shop_fmul ? f64_mul : f64_div);
			popDouble(op.rd);
			break;
		case shop_fabs:
			unaryFloat(op, f32_abs);
			break;
		case shop_fneg:
			unaryFloat(op, f32_neg);
			break;
		case shop_fsqrt:
			pushDouble(op.rs1);
			f.op(f64_sqrt);
			popDouble(op.rd);
			break;
		case shop_fsrra:
			f.i32(1);
			f.op(f64_convert_i32_s);
			pushDouble(op.rs1);
			f.op(f64_sqrt);
			f.op(f64x2_splat);
			toSingles();
			f.op(f64x2_promote_low_f32x4);
			f.lane(f64x2_extract_lane, 0);
			f.op(f64_div);
			popDouble(op.rd);
			break;
		case shop_fmac:
			multiplyAdd(op);
			break;
		case shop_fseteq:
		case shop_fsetgt:
			pushf(op.rs1);
			pushf(op.rs2);
			f.op(op.op == shop_fseteq ? f32_eq : f32_gt);
			pop(op.rd);
			break;
		case shop_fipr:
			for (int i = 0; i < 4; i++)
			{
				pushDouble(op.rs1, i);
				pushDouble(op.rs2, i);
				f.op(f64_mul);
				if (i != 0)
					f.op(f64_add);
			}
			popDouble(op.rd);
			break;
		case shop_ftrv:
			ftrv(op);
			break;
		case shop_fsca:
			push(op.rs1);
			f.i32(0xffff);
			f.op(i32_and);
			f.i32(3);
			f.op(i32_shl);
			f.tee(temp);
			f.memory(f32_load, addressOf(sin_table));
			popf(op.rd, 0);
			f.get(temp);
			f.memory(f32_load, addressOf(sin_table) + 4);
			popf(op.rd, 1);
			break;
		case shop_frswap:
			// both banks are in the context
			for (u32 i = 0; i < 64; i += 16)
			{
				const u32 fr = addressOf(ctx.fr) + i;
				const u32 xf = addressOf(ctx.xf) + i;
				f.i32(0);
				f.i32(0);
				f.memory(v128_load, xf);
				f.i32(0);
				f.i32(0);
				f.memory(v128_load, fr);
				f.memory(v128_store, xf);
				f.memory(v128_store, fr);
			}
			break;

		default:
			// The registers it uses are in the context, see registersOf()
			storeCycles();
			f.i32(addressOf(currentBlock));
			f.i32(addressOf(&op));
			f.call(module.import(executeOp, { I32, I32 }, { I32 }));
			if (op.op == shop_ifb || op.op == shop_illegal)
			{
				f.op(i32_eqz);
				f.if_(Void, Hint::Unlikely);
				loadCycles();
				f.op(op_return);
				f.end();
			}
			else {
				f.op(op_drop);
			}
			reload();
			break;
		}
	}

	// Results of the FPU, see fpu.h: they are computed in double precision, and made
	// singles. C++ is only called for the rare ones that take more than that.

	void pushDouble(const shil_param& param, int index = 0)
	{
		pushf(param, index);
		f.op(f64_promote_f32);
	}

	void pushVector(const void *p)
	{
		f.i32(0);
		f.memory(v128_load, addressOf(p));
	}

	u32 vector(int index)
	{
		if (vectors[index] == NoLocal)
			vectors[index] = f.addLocal(V128);
		return vectors[index];
	}

	// Rounds the two doubles on the stack. A result that is too large, or too small, isn't what it should be.
	void toSingles()
	{
		pushVector(fpuMode.keptBits);
		f.op(v128_and);
		f.op(f32x4_demote_f64x2_zero);
	}

	// On the stack: the result, twice. pushRare calls the C++ function that computes it
	// if it's a rare one, or if the vector that pushLost leaves isn't null.
	template<typename PushLost, typename PushRare>
	void popResult(const shil_param& rd, PushLost pushLost, PushRare pushRare)
	{
		const u32 singles = vector(0);
		if (single == NoLocal)
			single = f.addLocal(F32);
		toSingles();
		f.tee(singles);
		f.lane(f32x4_extract_lane, 0);
		f.set(single);
		f.get(singles);
		f.op(f32x4_abs);
		pushVector(&rareStart);
		f.op(i32x4_add);
		pushVector(&rareLast);
		f.op(i32x4_le_u);
		pushLost();
		f.op(i32x4_bitmask);
		f.if_(Void, Hint::Unlikely);
		pushRare();
		f.set(single);
		f.end();
		f.get(single);
		popf(rd);
	}

	// Same with a result that can be rounded again
	void popDouble(const shil_param& rd)
	{
		if (exact == NoLocal)
			exact = f.addLocal(F64);
		f.tee(exact);
		f.op(f64x2_splat);
		popResult(rd, []() {}, [&]() {
			f.get(exact);
			callToSingle();
		});
	}
	void callToSingle() {
		f.call(module.import(toSingle, { F64 }, { F32 }));
	}

	// Adds the two doubles on the stack to each other: leaves the sum, twice
	void addPair()
	{
		const u32 pair = vector(1);
		const u32 swapped = vector(2);
		const u32 sum = vector(3);
		f.tee(pair);
		f.get(pair);
		f.get(pair);
		f.halves(1, 0);
		f.tee(swapped);
		f.op(f64x2_add);
		f.tee(sum);
	}
	// Is the sum less either of them not the other one? Then it isn't exact.
	void pushInexact()
	{
		f.get(vector(3));
		f.get(vector(1));
		f.op(f64x2_sub);
		f.get(vector(2));
		f.op(f64x2_ne);
	}

	void add(const shil_opcode& op)
	{
		auto pushSecond = [&]() {
			pushf(op.rs2);
			if (op.op == shop_fsub)
				f.op(f32_neg);
		};
		pushf(op.rs1);
		f.op(f32x4_splat);
		pushSecond();
		f.lane(f32x4_replace_lane, 1);
		f.op(f64x2_promote_low_f32x4);
		addPair();
		popResult(op.rd, [&]() {
			pushInexact();
			f.op(v128_or);
		}, [&]() {
			pushf(op.rs1);
			pushSecond();
			f.call(module.import(fpuAdd, { F32, F32 }, { F32 }));
		});
	}

	// rs1 + rs2 * rs3
	void multiplyAdd(const shil_opcode& op)
	{
		pushDouble(op.rs2);
		pushDouble(op.rs3);
		f.op(f64_mul);
		f.op(f64x2_splat);
		pushDouble(op.rs1);
		f.lane(f64x2_replace_lane, 1);
		addPair();
		popResult(op.rd, [&]() {
			// Bits are often lost, and only matter next to a limit
			pushInexact();
			f.get(vector(3));
			pushVector(&extraBits);
			f.op(v128_and);
			pushVector(fpuMode.limitBits);
			f.op(i64x2_eq);
			f.op(v128_and);
			f.op(v128_or);
		}, [&]() {
			pushf(op.rs1);
			pushf(op.rs2);
			pushf(op.rs3);
			f.call(module.import(fpuMultiplyAdd, { F32, F32, F32 }, { F32 }));
		});
	}

	void ftrv(const shil_opcode& op)
	{
		// The matrix is in the context, see registersOf()
		const u32 matrix = contextAddress(op.rs2._reg);
		const u32 singles = vector(0);
		for (int i = 0; i < 4; i++)
		{
			pushDouble(op.rs1, i);
			f.op(f64x2_splat);
			f.set(vector(4 + i));
		}
		for (int half = 0; half < 2; half++)
		{
			for (int i = 0; i < 4; i++)
			{
				f.get(vector(4 + i));
				f.i32(0);
				f.memory(v128_load64_zero, matrix + (i * 2 + half) * 8);
				f.op(f64x2_promote_low_f32x4);
				f.op(f64x2_mul);
				if (i != 0)
					f.op(f64x2_add);
			}
			f.tee(vector(1 + half));
			toSingles();
		}
		f.halves(0, 2);
		f.tee(singles);
		f.op(f32x4_abs);
		f.tee(vector(3));
		pushVector(&minusOne);
		f.op(i32x4_add);
		pushVector(&rareSmall);
		f.op(i32x4_le_u);
		f.get(vector(3));
		pushVector(&infinity);
		f.op(i32x4_ge_u);
		f.op(v128_or);
		f.op(i32x4_bitmask);
		f.if_(Void, Hint::Unlikely);
		for (int i = 0; i < 4; i++)
		{
			f.get(vector(1 + i / 2));
			f.lane(f64x2_extract_lane, i % 2);
			callToSingle();
			popf(op.rd, i);
		}
		f.else_();
		for (int i = 0; i < 4; i++)
		{
			f.get(singles);
			f.lane(f32x4_extract_lane, i);
			popf(op.rd, i);
		}
		f.end();
	}

	void divide(const shil_opcode& op, u32 function)
	{
		push(op.rs1);
		push(op.rs2);
		push(op.rs3);
		f.call(function);
	}

	// One step of a division. rs1: dividend, rs2: divisor, rs3: T
	void div1(const shil_opcode& op)
	{
		const u32 status = local(reg_sr_status);
		if (stepLocals[0] == NoLocal)
			for (u32& l : stepLocals)
				l = f.addLocal(I32);
		const auto [before, after, carry, differ] = stepLocals;

		// Q != M
		f.get(status);
		f.i32(8);
		f.op(i32_shr_u);
		f.get(status);
		f.i32(9);
		f.op(i32_shr_u);
		f.op(i32_xor);
		f.i32(1);
		f.op(i32_and);
		f.set(differ);
		// before = rs1 << 1 | T
		push(op.rs1);
		f.i32(1);
		f.op(i32_shl);
		push(op.rs3);
		f.op(i32_or);
		f.set(before);
		// after = before + rs2 if Q != M, before - rs2 otherwise
		f.get(before);
		push(op.rs2);
		f.op(i32_add);
		f.get(before);
		push(op.rs2);
		f.op(i32_sub);
		f.get(differ);
		f.op(op_select);
		f.set(after);
		// carry = has it wrapped around?
		f.get(after);
		f.get(before);
		f.op(i32_lt_u);
		f.get(after);
		f.get(before);
		f.op(i32_gt_u);
		f.get(differ);
		f.op(op_select);
		f.set(carry);
		// Q ^ M = sign of rs1 ^ carry, since Q = sign of rs1 ^ M ^ carry. T is its opposite.
		push(op.rs1);
		f.i32(31);
		f.op(i32_shr_u);
		f.get(carry);
		f.op(i32_xor);
		f.set(carry);
		f.get(status);
		f.i32(~0x100);
		f.op(i32_and);
		f.get(carry);
		f.get(status);
		f.i32(9);
		f.op(i32_shr_u);
		f.op(i32_xor);
		f.i32(1);
		f.op(i32_and);
		f.i32(8);
		f.op(i32_shl);
		f.op(i32_or);
		f.set(status);
		f.get(after);
		pop(op.rd);
		f.get(carry);
		f.i32(1);
		f.op(i32_xor);
		pop(op.rd2);
	}

	// Memory

	void pushAddress(const shil_opcode& op)
	{
		push(op.rs1);
		if (!op.rs3.is_null())
		{
			push(op.rs3);
			f.op(i32_add);
		}
	}

	// Is the address in local variable `address` one of the console's RAM?
	void pushIsRam()
	{
		f.get(address);
		f.i32(0x1c000000);
		f.op(i32_and);
		f.i32(0x0c000000);
		f.op(i32_eq);
	}

	void pushRamOffset()
	{
		f.get(address);
		f.i32(RAM_MASK);
		f.op(i32_and);
	}

	static Op loadOp(u32 size, bool isFloat)
	{
		switch (size)
		{
		case 1: return i32_load8_s;
		case 2: return i32_load16_s;
		default: return isFloat ? f32_load : i32_load;
		}
	}
	static Op storeOp(u32 size, bool isFloat)
	{
		switch (size)
		{
		case 1: return i32_store8;
		case 2: return i32_store16;
		default: return isFloat ? f32_store : i32_store;
		}
	}

	// What reads an address in C++
	static void *reader(u32 size)
	{
		switch (size)
		{
		case 1: return (void *)addrspace::read8;
		case 2: return (void *)addrspace::read16;
		default: return (void *)addrspace::read32;
		}
	}
	static void *writer(u32 size)
	{
		switch (size)
		{
		case 1: return (void *)addrspace::write8;
		case 2: return (void *)addrspace::write16;
		default: return (void *)addrspace::write32;
		}
	}
	// The address is on the stack
	void callReader(void *function, u32 size)
	{
		f.call(module.import(function, { I32 }, { I32 }));
		if (size == 1)
			f.op(i32_extend8_s);
		else if (size == 2)
			f.op(i32_extend16_s);
	}
	// The address and the value are on the stack
	void callWriter(void *function) {
		f.call(module.import(function, { I32, I32 }, {}));
	}

	void read(const shil_opcode& op)
	{
		const bool isFloat = isFloatReg(op.rd._reg);
		const u32 size = std::min(op.size, 4u);
		const int count = op.size == 8 ? 2 : 1;

		if (op.rs1.is_imm() && op.rs3.is_null())
		{
			// Either where it is in memory or the function that reads it
			bool isRam;
			void *pointer = addrspace::readConst(op.rs1._imm, isRam, size);
			if (!isRam)
				storeCycles();
			for (int i = 0; i < count; i++)
			{
				if (isRam)
				{
					f.i32(0);
					f.memory(loadOp(size, isFloat), addressOf(pointer) + i * 4);
				}
				else
				{
					f.i32(op.rs1._imm + i * 4);
					callReader(pointer, size);
					if (isFloat)
						f.op(f32_reinterpret_i32);
				}
				f.set(local(op.rd._reg + i));
			}
			return;
		}

		pushAddress(op);
		f.set(address);
		pushIsRam();
		if (count == 1)
		{
			f.if_(isFloat ? F32 : I32, Hint::Likely);
			pushRamOffset();
			f.memory(loadOp(size, isFloat), addressOf(&mem_b[0]));
			f.else_();
			storeCycles();
			f.get(address);
			callReader(reader(size), size);
			if (isFloat)
				f.op(f32_reinterpret_i32);
			f.end();
			f.set(local(op.rd._reg));
		}
		else
		{
			f.if_(Void, Hint::Likely);
			pushRamOffset();
			f.tee(temp);
			f.memory(f32_load, addressOf(&mem_b[0]));
			popf(op.rd, 0);
			f.get(temp);
			f.memory(f32_load, addressOf(&mem_b[0]) + 4);
			popf(op.rd, 1);
			f.else_();
			storeCycles();
			for (int i = 0; i < 2; i++)
			{
				f.get(address);
				if (i == 1)
				{
					f.i32(4);
					f.op(i32_add);
				}
				callReader(reader(4), 4);
				f.op(f32_reinterpret_i32);
				popf(op.rd, i);
			}
			f.end();
		}
	}

	void pushValue(const shil_param& param, int index)
	{
		if (param.is_reg() && isFloatReg(param._reg))
			pushf(param, index);
		else
			push(param);
	}

	void write(const shil_opcode& op)
	{
		const bool isFloat = op.rs2.is_reg() && isFloatReg(op.rs2._reg);
		const u32 size = std::min(op.size, 4u);
		const int count = op.size == 8 ? 2 : 1;

		if (op.rs1.is_imm() && op.rs3.is_null())
		{
			bool isRam;
			void *pointer = addrspace::writeConst(op.rs1._imm, isRam, size);
			if (isRam)
			{
				f.i32(0);
				f.memory(i32_load8_u, addressOf(&virtmem::lockedPages[addressOf(pointer) / PAGE_SIZE]));
				f.if_(Void, Hint::Unlikely);
				f.i32(addressOf(pointer));
				lockedWrite();
				f.end();
			}
			else {
				storeCycles();
			}
			for (int i = 0; i < count; i++)
			{
				f.i32(isRam ? 0 : op.rs1._imm + i * 4);
				pushValue(op.rs2, i);
				if (isRam)
					f.memory(storeOp(size, isFloat), addressOf(pointer) + i * 4);
				else
				{
					if (isFloat)
						f.op(i32_reinterpret_f32);
					callWriter(pointer);
				}
			}
			if (!isRam)
				reload();
			return;
		}

		pushAddress(op);
		f.set(address);
		pushIsRam();
		f.if_(Void, Hint::Likely);
		pushRamOffset();
		f.tee(temp);
		f.i32(__builtin_ctz(PAGE_SIZE));
		f.op(i32_shr_u);
		f.memory(i32_load8_u, addressOf(&virtmem::lockedPages[addressOf(&mem_b[0]) / PAGE_SIZE]));
		f.if_(Void, Hint::Unlikely);
		f.get(temp);
		f.i32(addressOf(&mem_b[0]));
		f.op(i32_add);
		lockedWrite();
		f.end();
		for (int i = 0; i < count; i++)
		{
			f.get(temp);
			pushValue(op.rs2, i);
			f.memory(storeOp(size, isFloat), addressOf(&mem_b[0]) + i * 4);
		}
		f.else_();
		if (size == 4)
		{
			// The store queues
			f.get(address);
			f.i32(26);
			f.op(i32_shr_u);
			f.i32(0x38);
			f.op(i32_eq);
			f.if_();
			for (int i = 0; i < count; i++)
			{
				f.get(address);
				f.i32(0x3f);
				f.op(i32_and);
				pushValue(op.rs2, i);
				f.memory(storeOp(size, isFloat), addressOf(ctx.sq_buffer) + i * 4);
			}
			f.else_();
		}
		storeCycles();
		for (int i = 0; i < count; i++)
		{
			f.get(address);
			if (i == 1)
			{
				f.i32(4);
				f.op(i32_add);
			}
			pushValue(op.rs2, i);
			if (isFloat)
				f.op(i32_reinterpret_f32);
			callWriter(writer(size));
		}
		reload();
		if (size == 4)
			f.end();
		f.end();
	}

	// The pointer is on the stack
	void lockedWrite()
	{
		f.call(module.import(virtmem::lockedWrite, { I32 }, {}));
		if (limit != NoLocal)
		{
			f.i32(0);
			f.memory(i32_load, addressOf(&cycleLimit));
			f.set(limit);
		}
	}

	// Sends a store queue
	void pref(const shil_opcode& op)
	{
		if (op.rs1.is_imm())
		{
			if ((op.rs1._imm >> 26) != 0x38)
				return;
		}
		else
		{
			push(op.rs1);
			f.i32(26);
			f.op(i32_shr_u);
			f.i32(0x38);
			f.op(i32_eq);
			f.if_();
		}
		storeCycles();
		push(op.rs1);
		f.i32(addressOf(&ctx));
		f.i32(0);
		f.memory(i32_load, addressOf(&ctx.doSqWrite));
		f.callIndirect(module.type({ I32, I32 }, {}));
		reload();
		if (!op.rs1.is_imm())
			f.end();
	}

	static constexpr u32 NoLocal = ~0u;
	// The function's parameter: how many are left in the time slice
	static constexpr u32 Cycles = 0;

	const std::vector<Node>& nodes;
	Sh4Context& ctx;
	Module& module;
	Function f;
	u32 entryType;

	std::vector<Labels> labels;
	// The one being written, and the registers not written to the context yet
	const Block *currentBlock = nullptr;
	RegSet dirty;
	std::array<int, sh4_reg_count> regLocals;
	// A copy of cycleLimit
	u32 limit = NoLocal;
	u32 address;
	u32 temp;
	u32 wide = NoLocal;
	u32 check = NoLocal;
	u32 exact = NoLocal;
	u32 single = NoLocal;
	std::array<u32, 8> vectors { NoLocal, NoLocal, NoLocal, NoLocal, NoLocal, NoLocal, NoLocal, NoLocal };
	std::array<u32, 4> stepLocals { NoLocal, NoLocal, NoLocal, NoLocal };
};

}	// namespace

wasm::Function compileRegion(const Graph& graph, Sh4Context& ctx, wasm::Module& module) {
	return RegionCompiler(graph, ctx, module).compile();
}

}	// namespace recwasm
#endif
