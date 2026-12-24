/*
	SH4 recompiler for a web page: the results of the FPU, to the last bit.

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

#if HOST_CPU == CPU_WASM32
#include "fpu.h"

#include <cfloat>
#include <cmath>
#include <cstring>

namespace recwasm
{

FpuMode fpuMode;

// The bits of a double that a single doesn't have
constexpr u64 ExtraBits = (1 << (DBL_MANT_DIG - FLT_MANT_DIG)) - 1;

void setFpuMode(bool towardZero, bool flushDenormals)
{
	fpuMode.keptBits[0] = fpuMode.keptBits[1] = towardZero ? ~ExtraBits : ~(u64)0;
	fpuMode.limitBits[0] = fpuMode.limitBits[1] = towardZero ? 0 : (ExtraBits + 1) / 2;
	fpuMode.towardZero = towardZero;
	fpuMode.flushDenormals = flushDenormals;
}

static u64 bitsOf(f64 v)
{
	u64 bits;
	memcpy(&bits, &v, sizeof(bits));
	return bits;
}
template<typename To, typename From>
static To fromBits(From bits)
{
	static_assert(sizeof(To) == sizeof(From));
	To v;
	memcpy(&v, &bits, sizeof(v));
	return v;
}

f32 toSingle(f64 v)
{
	// The SH4 has only one, whatever the operands
	if (std::isnan(v))
		return fromBits<f32>(0x7fbfffff);
	const f64 magnitude = std::fabs(v);
	// The smallest one that is rounded to a normal number
	const f64 firstNormal = fpuMode.towardZero ? FLT_MIN : FLT_MIN - 0x1p-151;
	if (fpuMode.flushDenormals && magnitude < firstNormal)
		return std::copysign(0.f, (f32)v);
	if (!fpuMode.towardZero || std::isinf(v))
		return (f32)v;
	if (magnitude > FLT_MAX)
		return std::copysign(FLT_MAX, (f32)v);
	if (magnitude < FLT_MIN)
		return (f32)std::ldexp(std::trunc(std::ldexp(v, 149)), -149);

	return (f32)fromBits<f64>(bitsOf(v) & ~ExtraBits);
}

// The sum of two doubles, to be made a single. When it isn't exact its last bit
// is set, so that it's never taken for one that is.
static f64 add(f64 a, f64 b)
{
	const f64 sum = a + b;
	const f64 b2 = sum - a;
	const f64 error = (a - (sum - b2)) + (b - b2);
	if (!(error < 0 || error > 0) || (bitsOf(sum) & 1) != 0)
		return sum;

	return fromBits<f64>(bitsOf(sum) + ((error > 0) == (sum > 0) ? 1 : -1));
}

f32 fpuAdd(f32 a, f32 b) {
	return toSingle(add(a, b));
}

f32 fpuMultiplyAdd(f32 a, f32 b, f32 c) {
	return toSingle(add((f64)b * c, a));
}

f32 fpuReciprocalSqrt(f32 v) {
	return toSingle(1 / (f64)toSingle(std::sqrt((f64)v)));
}

f32 fpuInnerProduct(const f32 *a, const f32 *b, int stride)
{
	return toSingle((f64)a[0] * b[0]
			+ (f64)a[1] * b[stride]
			+ (f64)a[2] * b[stride * 2]
			+ (f64)a[3] * b[stride * 3]);
}

}	// namespace recwasm
#endif
