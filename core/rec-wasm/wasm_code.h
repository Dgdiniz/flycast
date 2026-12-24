/*
	WebAssembly's binary format, as far as the recompilers need it: the body
	of a function, and a module that holds a few of them.

	The branch hints are written as flycast-wasm does
	(https://github.com/nasomers/flycast-wasm, Nick Somers, GPL-2.0).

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

#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace wasm
{

enum Type : u8
{
	Void = 0x40,
	V128 = 0x7b,
	F64 = 0x7c,
	F32 = 0x7d,
	I64 = 0x7e,
	I32 = 0x7f,
};

enum Op : u16
{
	op_unreachable = 0x00,
	op_block = 0x02,
	op_loop = 0x03,
	op_if = 0x04,
	op_else = 0x05,
	op_end = 0x0b,
	op_br = 0x0c,
	op_return = 0x0f,
	op_call = 0x10,
	op_call_indirect = 0x11,
	op_return_call_indirect = 0x13,
	op_drop = 0x1a,
	op_select = 0x1b,
	local_get = 0x20,
	local_set = 0x21,
	local_tee = 0x22,

	i32_load = 0x28,
	i64_load = 0x29,
	f32_load = 0x2a,
	i32_load8_s = 0x2c,
	i32_load8_u = 0x2d,
	i32_load16_s = 0x2e,
	i32_load16_u = 0x2f,
	i32_store = 0x36,
	f32_store = 0x38,
	i32_store8 = 0x3a,
	i32_store16 = 0x3b,

	i32_const = 0x41,
	i64_const = 0x42,
	f32_const = 0x43,

	i32_eqz = 0x45,
	i32_eq = 0x46,
	i32_ne = 0x47,
	i32_lt_s = 0x48,
	i32_lt_u = 0x49,
	i32_gt_s = 0x4a,
	i32_gt_u = 0x4b,
	i32_le_s = 0x4c,
	i32_ge_s = 0x4e,
	i32_ge_u = 0x4f,
	i64_ne = 0x52,
	f32_eq = 0x5b,
	f32_ne = 0x5c,
	f32_gt = 0x5e,

	i32_clz = 0x67,
	i32_add = 0x6a,
	i32_sub = 0x6b,
	i32_mul = 0x6c,
	i32_and = 0x71,
	i32_or = 0x72,
	i32_xor = 0x73,
	i32_shl = 0x74,
	i32_shr_s = 0x75,
	i32_shr_u = 0x76,
	i32_rotr = 0x78,
	i64_add = 0x7c,
	i64_sub = 0x7d,
	i64_mul = 0x7e,
	i64_or = 0x84,
	i64_xor = 0x85,
	i64_shr_s = 0x87,
	i64_shr_u = 0x88,
	f32_abs = 0x8b,
	f32_neg = 0x8c,
	f64_sqrt = 0x9f,
	f64_add = 0xa0,
	f64_mul = 0xa2,
	f64_div = 0xa3,

	i32_wrap_i64 = 0xa7,
	i64_extend_i32_s = 0xac,
	i64_extend_i32_u = 0xad,
	f64_convert_i32_s = 0xb7,
	f64_promote_f32 = 0xbb,
	i32_reinterpret_f32 = 0xbc,
	f32_reinterpret_i32 = 0xbe,
	i32_extend8_s = 0xc0,
	i32_extend16_s = 0xc1,

	// after a 0xfc prefix
	i32_trunc_sat_f32_s = 0xfc00,

	// after a 0xfd prefix
	v128_load = 0xfd00,
	v128_store = 0xfd0b,
	i8x16_shuffle = 0xfd0d,
	f32x4_splat = 0xfd13,
	f64x2_splat = 0xfd14,
	f32x4_extract_lane = 0xfd1f,
	f32x4_replace_lane = 0xfd20,
	f64x2_extract_lane = 0xfd21,
	f64x2_replace_lane = 0xfd22,
	i32x4_le_u = 0xfd3e,
	i32x4_ge_u = 0xfd40,
	f64x2_ne = 0xfd48,
	v128_and = 0xfd4e,
	v128_or = 0xfd50,
	v128_load64_zero = 0xfd5d,
	f32x4_demote_f64x2_zero = 0xfd5e,
	f64x2_promote_low_f32x4 = 0xfd5f,
	i32x4_bitmask = 0xfda4,
	i32x4_add = 0xfdae,
	i64x2_eq = 0xfdd6,
	f32x4_abs = 0xfde0,
	f64x2_add = 0xfdf0,
	f64x2_sub = 0xfdf1,
	f64x2_mul = 0xfdf2,
};

// Which way a branch usually goes
enum class Hint { None, Unlikely, Likely };

class Bytes
{
public:
	void byte(u8 v) {
		data.push_back(v);
	}
	void uleb(u64 v)
	{
		do {
			const u8 b = v & 0x7f;
			v >>= 7;
			byte(v != 0 ? b | 0x80 : b);
		} while (v != 0);
	}
	void sleb(s64 v)
	{
		for (;;)
		{
			const u8 b = v & 0x7f;
			v >>= 7;
			if ((v == 0 && !(b & 0x40)) || (v == -1 && (b & 0x40)))
			{
				byte(b);
				return;
			}
			byte(b | 0x80);
		}
	}
	void raw(const void *p, size_t len) {
		data.insert(data.end(), (const u8 *)p, (const u8 *)p + len);
	}
	void name(const std::string& s)
	{
		uleb(s.length());
		raw(s.data(), s.length());
	}
	void append(const Bytes& other) {
		raw(other.data.data(), other.data.size());
	}
	void section(u8 id, const Bytes& content)
	{
		byte(id);
		uleb(content.size());
		append(content);
	}
	size_t size() const {
		return data.size();
	}
	const u8 *begin() const {
		return data.data();
	}

private:
	std::vector<u8> data;
};

class Function
{
public:
	// The parameters are the first local variables
	Function(u32 params) : params(params) {}

	u32 addLocal(Type type)
	{
		locals.push_back(type);
		return params + (u32)locals.size() - 1;
	}

	void op(Op op)
	{
		if (op > 0xff)
		{
			code.byte(op >> 8);
			code.uleb(op & 0xff);
		}
		else {
			code.byte(op);
		}
	}
	void get(u32 local) {
		op(local_get);
		code.uleb(local);
	}
	void set(u32 local) {
		op(local_set);
		code.uleb(local);
	}
	void tee(u32 local) {
		op(local_tee);
		code.uleb(local);
	}
	void i32(u32 v) {
		op(i32_const);
		code.sleb((s32)v);
	}
	void i64(u64 v) {
		op(i64_const);
		code.sleb((s64)v);
	}
	void f32(u32 bits) {
		op(f32_const);
		code.raw(&bits, sizeof(bits));
	}
	// The address is the one on the stack plus the offset
	void memory(Op o, u32 offset)
	{
		op(o);
		code.uleb(alignment(o));
		code.uleb(offset);
	}
	void lane(Op o, u8 n) {
		op(o);
		code.byte(n);
	}
	// A vector of two halves out of the four that two vectors have
	void halves(u8 first, u8 second)
	{
		op(i8x16_shuffle);
		for (u8 half : { first, second })
			for (u8 i = 0; i < 8; i++)
				code.byte(half * 8 + i);
	}

	// Blocks, loops and conditions. They return a label, for branch().
	int block(Type type = Void) {
		return enter(op_block, type);
	}
	int loop(Type type = Void) {
		return enter(op_loop, type);
	}
	int if_(Type type = Void, Hint hint = Hint::None) {
		addHint(hint);
		return enter(op_if, type);
	}
	void else_() {
		op(op_else);
	}
	void end() {
		op(op_end);
		depth--;
	}
	void branch(int label) {
		op(op_br);
		code.uleb(depth - label);
	}

	void call(u32 function) {
		op(op_call);
		code.uleb(function);
	}
	// The index in the function table comes last on the stack
	void callIndirect(u32 type) {
		op(op_call_indirect);
		code.uleb(type);
		code.byte(0);
	}
	void returnCallIndirect(u32 type) {
		op(op_return_call_indirect);
		code.uleb(type);
		code.byte(0);
	}

	size_t size() const {
		return code.size();
	}

private:
	int enter(Op o, Type type)
	{
		op(o);
		code.byte(type);
		return ++depth;
	}

	void addHint(Hint hint)
	{
		if (hint != Hint::None)
			hints.push_back({ (u32)code.size(), hint == Hint::Likely });
	}

	static u32 alignment(Op op)
	{
		switch (op)
		{
		case i32_load8_s:
		case i32_load8_u:
		case i32_store8:
			return 0;
		case i32_load16_s:
		case i32_load16_u:
		case i32_store16:
			return 1;
		case i64_load:
		case v128_load64_zero:
			return 3;
		case v128_load:
		case v128_store:
			return 4;
		default:
			return 2;
		}
	}

	struct BranchHint
	{
		u32 offset;
		bool likely;
	};

	u32 params;
	int depth = 0;
	std::vector<Type> locals;
	std::vector<BranchHint> hints;
	Bytes code;

	friend class Module;
};

// Functions that are put in the page's function table when the module is
// instantiated. They use the page's memory, and call functions of the core,
// which are imported by their index in that table: a function pointer is one.
class Module
{
public:
	u32 type(const std::vector<Type>& params, const std::vector<Type>& results)
	{
		Bytes t;
		t.byte(0x60);
		t.uleb(params.size());
		t.raw(params.data(), params.size());
		t.uleb(results.size());
		t.raw(results.data(), results.size());
		std::string key((const char *)t.begin(), t.size());
		auto it = types.find(key);
		if (it != types.end())
			return it->second;
		const u32 index = (u32)types.size();
		types[key] = index;
		typeSection.append(t);

		return index;
	}

	// The index of a function of the core for Function::call()
	template<typename F>
	u32 import(F *function, const std::vector<Type>& params, const std::vector<Type>& results)
	{
		const u32 pointer = (u32)(uintptr_t)function;
		auto it = imports.find(pointer);
		if (it != imports.end())
			return it->second;
		const u32 index = (u32)imports.size();
		imports[pointer] = index;
		importSection.name("f");
		importSection.name(std::to_string(pointer));
		importSection.byte(0);	// a function
		importSection.uleb(type(params, results));

		return index;
	}

	void add(const Function& function, u32 type, u32 tableIndex) {
		functions.push_back({ function, type, tableIndex });
	}

	bool empty() const {
		return functions.empty();
	}
	size_t count() const {
		return functions.size();
	}

	Bytes write() const
	{
		Bytes out;
		out.raw("\0asm\1\0\0\0", 8);

		Bytes section;
		section.uleb(types.size());
		section.append(typeSection);
		out.section(1, section);

		section = {};
		section.uleb(imports.size() + 2);
		// The functions come first, as they are numbered in that order
		section.append(importSection);
		section.name("e");
		section.name("memory");
		section.byte(2);
		section.byte(0);	// no maximum
		section.uleb(1);
		section.name("e");
		section.name("table");
		section.byte(1);
		section.byte(0x70);	// function references
		section.byte(0);
		section.uleb(1);
		out.section(2, section);

		section = {};
		section.uleb(functions.size());
		for (const Definition& def : functions)
			section.uleb(def.type);
		out.section(3, section);

		section = {};
		section.uleb(functions.size());
		for (size_t i = 0; i < functions.size(); i++)
		{
			section.byte(0);	// at this index of table 0
			section.byte(i32_const);
			section.sleb((s32)functions[i].tableIndex);
			section.byte(op_end);
			section.uleb(1);
			section.uleb(imports.size() + i);
		}
		out.section(9, section);

		Bytes hintSection;
		Bytes hints;
		u32 hinted = 0;
		section = {};
		section.uleb(functions.size());
		for (size_t i = 0; i < functions.size(); i++)
		{
			const Function& f = functions[i].function;
			Bytes body = localsOf(f);
			if (!f.hints.empty())
			{
				hinted++;
				hints.uleb(imports.size() + i);
				hints.uleb(f.hints.size());
				for (const Function::BranchHint& hint : f.hints)
				{
					hints.uleb(body.size() + hint.offset);
					hints.byte(1);
					hints.byte(hint.likely);
				}
			}
			body.append(f.code);
			body.byte(op_end);
			section.uleb(body.size());
			section.append(body);
		}
		if (hinted != 0)
		{
			hintSection.name("metadata.code.branch_hint");
			hintSection.uleb(hinted);
			hintSection.append(hints);
			out.section(0, hintSection);
		}
		out.section(10, section);

		return out;
	}

private:
	static Bytes localsOf(const Function& f)
	{
		Bytes groups;
		u32 count = 0;
		for (size_t i = 0; i < f.locals.size(); )
		{
			size_t end = i;
			while (end < f.locals.size() && f.locals[end] == f.locals[i])
				end++;
			groups.uleb(end - i);
			groups.byte(f.locals[i]);
			count++;
			i = end;
		}
		Bytes out;
		out.uleb(count);
		out.append(groups);

		return out;
	}

	struct Definition
	{
		Function function;
		u32 type;
		u32 tableIndex;
	};

	std::map<std::string, u32> types;
	std::map<u32, u32> imports;
	Bytes typeSection;
	Bytes importSection;
	std::vector<Definition> functions;
};

// Adds entries to the page's function table and returns the first of them
u32 growTable(u32 count);
// Makes an entry lead to the same function as another
void setEntry(u32 entry, u32 other);
// Compiles a module, which puts its functions in the table
bool instantiate(const Module& module);
// Whether return_call_indirect can be used
bool hasTailCalls();

}	// namespace wasm
