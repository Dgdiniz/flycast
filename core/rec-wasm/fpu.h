/*
	SH4 recompiler for a web page: the results of the FPU, to the last bit.

	WebAssembly always rounds to the nearest value and keeps denormal ones.
	The SH4 does what FPSCR says, and the console starts with it set to round
	toward zero and to replace denormal results with zero. Many games leave it
	so, and some depend on it: on a host that didn't, the legs of Soulcalibur's
	Yoshimitsu flickered, and Sword of the Berserk's objects rotated (#556, #1259).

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
#include "types.h"

namespace recwasm
{

// What FPSCR asks for. The compiled code reads it too, two doubles at a time.
struct FpuMode
{
	// The bits of a result in double precision that are kept before it's converted
	// to single precision, which rounds it to the nearest value: only the ones a
	// single has, if it must be rounded toward zero.
	alignas(16) u64 keptBits[2];
	// Those that aren't in a single, when a result is just at the limit between
	// being rounded to one and to the next
	alignas(16) u64 limitBits[2];
	bool towardZero;
	// Denormal results are replaced with zero
	bool flushDenormals;
};
extern FpuMode fpuMode;

void setFpuMode(bool towardZero, bool flushDenormals);

// Double precision is enough for the product, the quotient and the square root of
// singles to be rounded again as if they were exact
f32 toSingle(f64 v);
f32 fpuAdd(f32 a, f32 b);
// a + b * c, rounded once
f32 fpuMultiplyAdd(f32 a, f32 b, f32 c);
f32 fpuReciprocalSqrt(f32 v);
f32 fpuInnerProduct(const f32 *a, const f32 *b, int stride = 1);

}	// namespace recwasm
