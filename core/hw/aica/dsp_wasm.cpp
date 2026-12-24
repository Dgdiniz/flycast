/*
	Recompiler for the AICA's DSP, for a web page. Follows dsp_interp.cpp.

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

#if FEAT_DSPREC == DYNAREC_JIT && HOST_CPU == CPU_WASM32
#include "aica.h"
#include "aica_if.h"
#include "dsp.h"
#include "rec-wasm/wasm_code.h"

#include <array>

namespace aica::dsp
{

namespace
{

using namespace wasm;

template<typename T>
u32 addressOf(T *p) {
	return (u32)(uintptr_t)p;
}

constexpr int Steps = 128;

class Compiler
{
public:
	Compiler() : f(0)
	{
		for (u32 *l : { &ACC, &SHIFTED, &X, &Y, &B, &INPUTS, &FRC_REG, &Y_REG, &ADRS_REG, &MDEC_CT, &temp, &bits })
			*l = f.addLocal(I32);
		for (u32& l : MEMVAL)
			l = f.addLocal(I32);
	}

	Function compile()
	{
		decode();
		load(&state.MDEC_CT);
		f.set(MDEC_CT);
		for (int step = 0; step < Steps; step++)
			writeStep(step);

		return f;
	}

private:
	struct Step : Instruction
	{
		bool empty;
		bool usesInputs;
		bool usesShifted;
		// Is the result of the multiplier and adder of any use?
		bool usesAcc;
	};

	void decode()
	{
		bool accNeeded = false;
		for (int i = Steps - 1; i >= 0; i--)
		{
			Step& op = steps[i];
			const u32 *code = &DSPData->MPRO[i * 4];
			op.empty = (code[0] | code[1] | code[2] | code[3]) == 0;
			DecodeInst(code, &op);
			op.usesAcc = accNeeded;
			op.usesInputs = !op.empty && ((op.XSEL && op.usesAcc) || op.YRL || (op.ADRL && op.SHIFT != 3));
			op.usesShifted = !op.empty && (op.TWT || op.FRCL || (op.MWT && (i & 1)) || (op.ADRL && op.SHIFT == 3) || op.EWT);
			// of the previous one
			accNeeded = op.usesShifted || (op.usesAcc && !op.empty && !op.ZERO && op.BSEL);
		}
	}

	void writeStep(int step)
	{
		const Step& op = steps[step];
		if (op.empty)
		{
			if (op.usesAcc)
			{
				loadTemp(0);
				f.set(X);
				multiply(X, FRC_REG);
				f.get(X);
				f.op(i32_add);
				f.set(ACC);
			}
			return;
		}

		if (op.usesInputs)
		{
			if (op.IRA <= 0x1f)
				load(&state.MEMS[op.IRA]);
			else if (op.IRA <= 0x2f)
			{
				// MIXS is 20 bit
				load(&state.MIXS[op.IRA - 0x20]);
				f.i32(4);
				f.op(i32_shl);
			}
			else if (op.IRA <= 0x31)
			{
				// EXTS is 16 bits
				load(&DSPData->EXTS[op.IRA - 0x30]);
				f.i32(8);
				f.op(i32_shl);
			}
			else {
				f.i32(0);
			}
			f.set(INPUTS);
		}

		if (op.IWT)
		{
			// MEMVAL was selected in previous MRD
			f.i32(0);
			f.get(MEMVAL[step & 3]);
			f.memory(i32_store, addressOf(&state.MEMS[op.IWA]));
		}

		if (op.usesAcc)
		{
			if (!op.ZERO)
			{
				if (op.NEGB)
					f.i32(0);
				if (op.BSEL)
					f.get(ACC);
				else
					loadTemp(op.TRA);
				if (op.NEGB)
					f.op(i32_sub);
				f.set(B);
			}
			if (op.XSEL)
				f.get(INPUTS);
			else
				loadTemp(op.TRA);
			f.set(X);
			switch (op.YSEL)
			{
			case 0:
				f.get(FRC_REG);
				break;
			case 1:
				// COEF is 16 bits
				f.i32(0);
				f.memory(i32_load16_s, addressOf(&DSPData->COEF[step]));
				f.i32(3);
				f.op(i32_shr_s);
				break;
			case 2:
				f.get(Y_REG);
				f.i32(11);
				f.op(i32_shr_s);
				break;
			case 3:
				f.get(Y_REG);
				f.i32(4);
				f.op(i32_shr_s);
				f.i32(0xfff);
				f.op(i32_and);
				break;
			}
			f.set(Y);
		}

		if (op.YRL)
		{
			f.get(INPUTS);
			f.set(Y_REG);
		}

		// There's a 1-step delay at the output of the X*Y + B adder. So we use the ACC value from the previous step.
		if (op.usesShifted)
		{
			f.get(ACC);
			if (op.SHIFT == 1 || op.SHIFT == 2)
			{
				f.i32(1);
				f.op(i32_shl);
			}
			f.set(SHIFTED);
			if (op.SHIFT < 2)
			{
				limit(-0x00800000, i32_gt_s);
				limit(0x007FFFFF, i32_lt_s);
			}
		}

		if (op.usesAcc)
		{
			multiply(X, Y);
			if (!op.ZERO)
			{
				f.get(B);
				f.op(i32_add);
			}
			f.set(ACC);
		}

		if (op.TWT)
		{
			pushTempOffset(op.TWA);
			f.get(SHIFTED);
			f.memory(i32_store, addressOf(state.TEMP));
		}

		if (op.FRCL)
		{
			f.get(SHIFTED);
			f.i32(op.SHIFT == 3 ? 0x0fff : 11);
			f.op(op.SHIFT == 3 ? i32_and : i32_shr_s);
			f.set(FRC_REG);
		}

		if ((step & 1) && (op.MRD || op.MWT))
			accessMemory(op, step);

		if (op.ADRL)
		{
			f.get(op.SHIFT == 3 ? SHIFTED : INPUTS);
			f.i32(op.SHIFT == 3 ? 12 : 16);
			f.op(i32_shr_s);
			f.set(ADRS_REG);
		}

		if (op.EWT)
		{
			f.i32(0);
			f.get(SHIFTED);
			f.i32(8);
			f.op(i32_shr_s);
			f.memory(i32_store, addressOf(&DSPData->EFREG[op.EWA]));
		}
	}

	void accessMemory(const Step& op, int step)
	{
		load(&DSPData->MADRS[op.MASA]);
		if (op.ADREB)
		{
			f.get(ADRS_REG);
			f.i32(0xfff);
			f.op(i32_and);
			f.op(i32_add);
		}
		if (op.NXADR)
		{
			f.i32(1);
			f.op(i32_add);
		}
		if (!op.TABLE)
		{
			f.get(MDEC_CT);
			f.op(i32_add);
			// RBL is ring buffer length - 1
			load(&state.RBL);
		}
		else {
			f.i32(0xffff);
		}
		f.op(i32_and);
		// Word -> byte address
		f.i32(1);
		f.op(i32_shl);
		// RBP is already a byte address
		load(&state.RBP);
		f.op(i32_add);
		f.i32(ARAM_MASK);
		f.op(i32_and);
		f.set(temp);

		// memory only allowed on odd. DoA inserts NOPs on even
		if (op.MRD)
		{
			f.get(temp);
			f.memory(i32_load16_u, addressOf(&aica_ram[0]));
			f.set(bits);
			unpack();
			f.set(MEMVAL[(step + 2) & 3]);
		}
		if (op.MWT)
		{
			f.get(temp);
			pack();
			f.memory(i32_store16, addressOf(&aica_ram[0]));
		}
	}

	// UNPACK(bits)
	void unpack()
	{
		// The mantissa with, above it, the opposite of the sign if the exponent isn't a denormal's
		f.get(bits);
		f.i32(0x7ff);
		f.op(i32_and);
		f.i32(11);
		f.op(i32_shl);
		pushSign(22);
		f.op(i32_or);
		pushExponent();
		f.i32(11);
		f.op(i32_le_s);
		f.i32(22);
		f.op(i32_shl);
		f.op(i32_xor);
		pushSign(23);
		f.op(i32_or);
		// sign extension
		f.i32(8);
		f.op(i32_shl);
		f.i32(8);
		f.op(i32_shr_s);
		// up to 11
		pushExponent();
		f.i32(11);
		pushExponent();
		f.i32(11);
		f.op(i32_lt_s);
		f.op(op_select);
		f.op(i32_shr_s);
	}
	void pushSign(int bit)
	{
		f.get(bits);
		f.i32(15);
		f.op(i32_shr_u);
		f.i32(bit);
		f.op(i32_shl);
	}
	void pushExponent()
	{
		f.get(bits);
		f.i32(11);
		f.op(i32_shr_u);
		f.i32(0xf);
		f.op(i32_and);
	}

	// PACK(SHIFTED)
	void pack()
	{
		// How many bits after the sign are the same as it, up to 12
		f.get(SHIFTED);
		f.get(SHIFTED);
		f.i32(1);
		f.op(i32_shl);
		f.op(i32_xor);
		f.i32(8);
		f.op(i32_shl);
		f.op(i32_clz);
		f.tee(bits);
		f.i32(12);
		f.get(bits);
		f.i32(12);
		f.op(i32_lt_s);
		f.op(op_select);
		f.set(bits);
		// mantissa
		f.get(SHIFTED);
		f.get(bits);
		f.i32(11);
		f.get(bits);
		f.i32(11);
		f.op(i32_lt_s);
		f.op(op_select);
		f.op(i32_shl);
		f.i32(11);
		f.op(i32_shr_u);
		f.i32(0x7ff);
		f.op(i32_and);
		// sign
		f.get(SHIFTED);
		f.i32(23);
		f.op(i32_shr_u);
		f.i32(1);
		f.op(i32_and);
		f.i32(15);
		f.op(i32_shl);
		f.op(i32_or);
		// exponent
		f.get(bits);
		f.i32(11);
		f.op(i32_shl);
		f.op(i32_or);
	}

	template<typename T>
	void load(T *p)
	{
		f.i32(0);
		f.memory(i32_load, addressOf(p));
	}

	void pushTempOffset(u32 index)
	{
		f.get(MDEC_CT);
		if (index != 0)
		{
			f.i32(index);
			f.op(i32_add);
		}
		f.i32(0x7f);
		f.op(i32_and);
		f.i32(2);
		f.op(i32_shl);
	}
	void loadTemp(u32 index)
	{
		pushTempOffset(index);
		f.memory(i32_load, addressOf(state.TEMP));
	}

	// (a * b) >> 12
	void multiply(u32 a, u32 b)
	{
		f.get(a);
		f.op(i64_extend_i32_s);
		f.get(b);
		f.op(i64_extend_i32_s);
		f.op(i64_mul);
		f.i64(12);
		f.op(i64_shr_s);
		f.op(i32_wrap_i64);
	}

	// Keeps SHIFTED if it compares so with this value, which replaces it otherwise
	void limit(s32 value, Op compare)
	{
		f.get(SHIFTED);
		f.i32(value);
		f.get(SHIFTED);
		f.i32(value);
		f.op(compare);
		f.op(op_select);
		f.set(SHIFTED);
	}

	Function f;
	std::array<Step, Steps> steps;
	u32 ACC;		// 26 bits
	u32 SHIFTED;	// 24 bits
	u32 X;			// 24 bits
	u32 Y;			// 13 bits
	u32 B;			// 26 bits
	u32 INPUTS;		// 24 bits
	u32 FRC_REG;	// 13 bits
	u32 Y_REG;		// 24 bits
	u32 ADRS_REG;	// 13 bits
	u32 MDEC_CT;
	std::array<u32, 4> MEMVAL;
	u32 temp;
	u32 bits;
};

// Compiling takes milliseconds, and a program is written a register at a time: it's run by the interpreter
// until it has been the same for this many steps, about 6 ms
constexpr u32 StepsBeforeCompiling = 256;

struct
{
	// of the function table
	u32 entry;
	bool valid;
	u32 program[Steps * 4];
	u32 aramMask;
	u8 *aram;

	bool isCurrent() const {
		return valid && aramMask == ARAM_MASK && aram == &aica_ram[0]
				&& memcmp(program, DSPData->MPRO, sizeof(program)) == 0;
	}
} compiled;

// Steps left before the program is compiled. 0 when it has been.
u32 stepsToCompiling;

void compile()
{
	Module module;
	module.add(Compiler().compile(), module.type({}, {}), compiled.entry);
	compiled.valid = instantiate(module);
	memcpy(compiled.program, DSPData->MPRO, sizeof(compiled.program));
	compiled.aramMask = ARAM_MASK;
	compiled.aram = &aica_ram[0];
}

}	// namespace

void interpretStep();

void recInit()
{
	if (compiled.entry == 0)
		compiled.entry = growTable(1);
}

void recTerm() {
}

void recompile() {
	stepsToCompiling = compiled.isCurrent() ? 0 : StepsBeforeCompiling;
}

void runStep()
{
	if (stepsToCompiling != 0 && --stepsToCompiling == 0)
		compile();
	if (stepsToCompiling != 0 || !compiled.valid) {
		interpretStep();
		return;
	}
	((void (*)())(uintptr_t)compiled.entry)();
	--state.MDEC_CT;
	if (state.MDEC_CT == 0)
		state.MDEC_CT = state.RBL + 1;		// RBL is ring buffer length - 1
}

}	// namespace aica::dsp
#endif
