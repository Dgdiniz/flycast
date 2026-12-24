/*
	SH4 recompiler for a web page: runs in C++ the blocks that aren't compiled,
	and the operations the compiler leaves to it.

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
#include "hw/sh4/sh4_core.h"
#include "hw/sh4/sh4_interrupts.h"
#include "hw/sh4/sh4_mem.h"
#include "hw/sh4/sh4_opcode_list.h"

#include <array>

#define SHIL_MODE 2
#include "hw/sh4/dyna/shil_canonical.h"

namespace recwasm
{

namespace
{

const std::array<u16, sh4_reg_count> regOffsets = []() {
	std::array<u16, sh4_reg_count> offsets;
	for (int i = 0; i < sh4_reg_count; i++)
		offsets[i] = getRegOffset((Sh4RegType)i);
	return offsets;
}();

class Executor
{
public:
	explicit Executor(Sh4Context& ctx) : ctx(ctx) {}

	void run(const shil_opcode& op)
	{
		switch (op.op)
		{
		case shop_mov32:
			set(op.rd, get(op.rs1));
			break;
		case shop_mov64:
			set64(op.rd, get64(op.rs1));
			break;
		case shop_jdyn:
			set(op.rd, get(op.rs1) + (op.rs2.is_null() ? 0 : get(op.rs2)));
			break;
		case shop_jcond:
			set(op.rd, get(op.rs1));
			break;
		case shop_ifb:
			if (op.rs1._imm)
				ctx.pc = op.rs2._imm;
			OpDesc[op.rs3._imm]->oph(&ctx, op.rs3._imm);
			break;
		case shop_readm:
			read(op);
			break;
		case shop_writem:
			write(op);
			break;
		case shop_sync_sr:
			UpdateSR();
			break;
		case shop_sync_fpscr:
			Sh4Context::UpdateFPSCR(&ctx);
			break;

		case shop_and:
			set(op.rd, get(op.rs1) & get(op.rs2));
			break;
		case shop_or:
			set(op.rd, get(op.rs1) | get(op.rs2));
			break;
		case shop_xor:
			set(op.rd, get(op.rs1) ^ get(op.rs2));
			break;
		case shop_not:
			set(op.rd, ~get(op.rs1));
			break;
		case shop_add:
			set(op.rd, get(op.rs1) + get(op.rs2));
			break;
		case shop_sub:
			set(op.rd, get(op.rs1) - get(op.rs2));
			break;
		case shop_neg:
			set(op.rd, -get(op.rs1));
			break;
		case shop_shl:
			set(op.rd, get(op.rs1) << (get(op.rs2) & 31));
			break;
		case shop_shr:
			set(op.rd, get(op.rs1) >> (get(op.rs2) & 31));
			break;
		case shop_sar:
			set(op.rd, (s32)get(op.rs1) >> (get(op.rs2) & 31));
			break;
		case shop_ror:
			set(op.rd, __builtin_rotateright32(get(op.rs1), get(op.rs2)));
			break;
		case shop_adc:
			setPair(op, shil_opcl_adc::f1::impl(get(op.rs1), get(op.rs2), get(op.rs3)));
			break;
		case shop_sbc:
			setPair(op, shil_opcl_sbc::f1::impl(get(op.rs1), get(op.rs2), get(op.rs3)));
			break;
		case shop_negc:
			setPair(op, shil_opcl_negc::f1::impl(get(op.rs1), get(op.rs2)));
			break;
		case shop_rocl:
			setPair(op, shil_opcl_rocl::f1::impl(get(op.rs1), get(op.rs2)));
			break;
		case shop_rocr:
			setPair(op, shil_opcl_rocr::f1::impl(get(op.rs1), get(op.rs2)));
			break;
		case shop_swaplb:
			set(op.rd, shil_opcl_swaplb::f1::impl(get(op.rs1)));
			break;
		case shop_shld:
			set(op.rd, shil_opcl_shld::f1::impl(get(op.rs1), get(op.rs2)));
			break;
		case shop_shad:
			set(op.rd, shil_opcl_shad::f1::impl(get(op.rs1), get(op.rs2)));
			break;
		case shop_ext_s8:
			set(op.rd, (s8)get(op.rs1));
			break;
		case shop_ext_s16:
			set(op.rd, (s16)get(op.rs1));
			break;
		case shop_mul_u16:
			set(op.rd, (u16)get(op.rs1) * (u16)get(op.rs2));
			break;
		case shop_mul_s16:
			set(op.rd, (s16)get(op.rs1) * (s16)get(op.rs2));
			break;
		case shop_mul_i32:
			set(op.rd, get(op.rs1) * get(op.rs2));
			break;
		case shop_mul_u64:
			setPair(op, (u64)get(op.rs1) * get(op.rs2));
			break;
		case shop_mul_s64:
			setPair(op, (s64)(s32)get(op.rs1) * (s32)get(op.rs2));
			break;
		case shop_div32u:
			setPair(op, shil_opcl_div32u::f1::impl(get(op.rs1), get(op.rs2), get(op.rs3)));
			break;
		case shop_div32s:
			setPair(op, shil_opcl_div32s::f1::impl(get(op.rs1), get(op.rs2), get(op.rs3)));
			break;
		case shop_div32p2:
			set(op.rd, shil_opcl_div32p2::f1::impl(get(op.rs1), get(op.rs2), get(op.rs3)));
			break;
		case shop_div1:
			setPair(op, shil_opcl_div1::f1::impl(get(op.rs1), get(op.rs2), get(op.rs3), &ctx));
			break;
		case shop_debug_1:
		case shop_debug_3:
			break;

		case shop_test:
			set(op.rd, (get(op.rs1) & get(op.rs2)) == 0);
			break;
		case shop_seteq:
			set(op.rd, get(op.rs1) == get(op.rs2));
			break;
		case shop_setge:
			set(op.rd, (s32)get(op.rs1) >= (s32)get(op.rs2));
			break;
		case shop_setgt:
			set(op.rd, (s32)get(op.rs1) > (s32)get(op.rs2));
			break;
		case shop_setae:
			set(op.rd, get(op.rs1) >= get(op.rs2));
			break;
		case shop_setab:
			set(op.rd, get(op.rs1) > get(op.rs2));
			break;
		case shop_setpeq:
			set(op.rd, shil_opcl_setpeq::f1::impl(get(op.rs1), get(op.rs2)));
			break;
		case shop_xtrct:
			set(op.rd, shil_opcl_xtrct::f1::impl(get(op.rs1), get(op.rs2)));
			break;

		case shop_cvt_f2i_t:
			set(op.rd, shil_opcl_cvt_f2i_t::f1::impl(getf(op.rs1)));
			break;
		case shop_cvt_i2f_n:
		case shop_cvt_i2f_z:
			setf(op.rd, (f32)(s32)get(op.rs1));
			break;
		case shop_fadd:
			setf(op.rd, getf(op.rs1) + getf(op.rs2));
			break;
		case shop_fsub:
			setf(op.rd, getf(op.rs1) - getf(op.rs2));
			break;
		case shop_fmul:
			setf(op.rd, getf(op.rs1) * getf(op.rs2));
			break;
		case shop_fdiv:
			setf(op.rd, getf(op.rs1) / getf(op.rs2));
			break;
		case shop_fabs:
			set(op.rd, get(op.rs1) & 0x7fffffff);
			break;
		case shop_fneg:
			set(op.rd, get(op.rs1) ^ 0x80000000);
			break;
		case shop_fsqrt:
			setf(op.rd, __builtin_sqrtf(getf(op.rs1)));
			break;
		case shop_fsrra:
			setf(op.rd, 1.f / __builtin_sqrtf(getf(op.rs1)));
			break;
		case shop_fmac:
			// WebAssembly has no fused multiply-add. The product is exact in double
			// precision, and the rounding of the sum only shows when it falls halfway
			// between two values, or so close that double precision can't tell.
			setf(op.rd, (f32)((f64)getf(op.rs2) * (f64)getf(op.rs3) + (f64)getf(op.rs1)));
			break;
		case shop_fipr:
			setf(op.rd, shil_opcl_fipr::f1::impl(vector(op.rs1), vector(op.rs2)));
			break;
		case shop_ftrv:
			shil_opcl_ftrv::f1::impl(vector(op.rd), vector(op.rs1), vector(op.rs2));
			break;
		case shop_frswap:
			shil_opcl_frswap::f1::impl((u64 *)vector(op.rd2), (u64 *)vector(op.rd), (u64 *)vector(op.rs1), (u64 *)vector(op.rs2));
			break;
		case shop_fsca:
			shil_opcl_fsca::fsca_table::impl(vector(op.rd), get(op.rs1));
			break;
		case shop_fseteq:
			set(op.rd, getf(op.rs1) == getf(op.rs2));
			break;
		case shop_fsetgt:
			set(op.rd, getf(op.rs1) > getf(op.rs2));
			break;

		case shop_pref:
			{
				const u32 addr = get(op.rs1);
				if ((addr >> 26) == 0x38)
					ctx.doSqWrite(addr, &ctx);
			}
			break;
		case shop_illegal:
			shil_opcl_illegal::f1::impl(get(op.rs1), get(op.rs2));
			break;

		default:
			ERROR_LOG(DYNAREC, "Operation %s not implemented", shil_opcode_name(op.op));
			die("Unknown shil operation");
			break;
		}
	}

private:
	u32& reg(const shil_param& param, int index = 0) const {
		return *(u32 *)((u8 *)&ctx + regOffsets[param._reg + index]);
	}
	f32 *vector(const shil_param& param) const {
		return (f32 *)&reg(param);
	}

	u32 get(const shil_param& param) const {
		return param.is_imm() ? param._imm : reg(param);
	}
	f32 getf(const shil_param& param) const
	{
		const u32 v = get(param);
		f32 f;
		memcpy(&f, &v, sizeof(f));
		return f;
	}
	u64 get64(const shil_param& param) const {
		return (u64)reg(param, 1) << 32 | reg(param);
	}

	void set(const shil_param& param, u32 v) const {
		reg(param) = v;
	}
	void setf(const shil_param& param, f32 v) const {
		memcpy(&reg(param), &v, sizeof(v));
	}
	void set64(const shil_param& param, u64 v) const
	{
		reg(param) = (u32)v;
		reg(param, 1) = v >> 32;
	}
	void setPair(const shil_opcode& op, u64 v) const
	{
		if (op.rd.is_reg())
			set(op.rd, (u32)v);
		if (op.rd2.is_reg())
			set(op.rd2, v >> 32);
	}

	u32 address(const shil_opcode& op) const {
		return get(op.rs1) + (op.rs3.is_null() ? 0 : get(op.rs3));
	}
	void read(const shil_opcode& op) const
	{
		const u32 addr = address(op);
		switch (op.size)
		{
		case 1:
			set(op.rd, (s8)ReadMem8(addr));
			break;
		case 2:
			set(op.rd, (s16)ReadMem16(addr));
			break;
		case 4:
			set(op.rd, ReadMem32(addr));
			break;
		default:
			set64(op.rd, ReadMem64(addr));
			break;
		}
	}
	void write(const shil_opcode& op) const
	{
		const u32 addr = address(op);
		switch (op.size)
		{
		case 1:
			WriteMem8(addr, get(op.rs2));
			break;
		case 2:
			WriteMem16(addr, get(op.rs2));
			break;
		case 4:
			WriteMem32(addr, get(op.rs2));
			break;
		default:
			WriteMem64(addr, get64(op.rs2));
			break;
		}
	}

	Sh4Context& ctx;
};

}	// namespace

static void raise(Sh4Context& ctx, const Block& block, const shil_opcode& op, SH4ThrownException& ex)
{
	u32 pc = block.vaddr + op.guest_offs;
	if (op.delay_slot)
	{
		AdjustDelaySlotException(ex);
		pc -= 2;
	}
	Do_Exception(pc, ex.expEvn);
	ctx.cycle_counter += 4;	// probably more is needed
}

s32 executeOp(const Block *block, const shil_opcode *op)
{
	Sh4Context& ctx = p_sh4rcb->cntx;
	try {
		Executor(ctx).run(*op);
	} catch (SH4ThrownException& ex) {
		raise(ctx, *block, *op, ex);
		return false;
	}
	return true;
}

void executeBlock(Sh4Context& ctx, Block& block)
{
	Executor executor(ctx);
	size_t i = 0;
	try {
		for (; i < block.oplist.size(); i++)
			executor.run(block.oplist[i]);
	} catch (SH4ThrownException& ex) {
		raise(ctx, block, block.oplist[i], ex);
		return;
	}

	switch (block.BlockType)
	{
	case BET_StaticJump:
	case BET_StaticCall:
		ctx.pc = block.BranchBlock;
		break;
	case BET_StaticIntr:
		ctx.pc = block.NextBlock;
		UpdateINTC();
		break;
	case BET_Cond_0:
	case BET_Cond_1:
		{
			const u32 condition = block.has_jcond ? ctx.jdyn : ctx.sr.T;
			ctx.pc = condition == (block.BlockType & 1u) ? block.BranchBlock : block.NextBlock;
		}
		break;
	case BET_DynamicJump:
	case BET_DynamicCall:
	case BET_DynamicRet:
		ctx.pc = ctx.jdyn;
		break;
	case BET_DynamicIntr:
		ctx.pc = ctx.jdyn;
		UpdateINTC();
		break;
	default:
		die("Invalid block end");
		break;
	}
}

}	// namespace recwasm
#endif
