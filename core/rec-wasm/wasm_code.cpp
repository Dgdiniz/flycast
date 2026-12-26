/*
	Hands the modules written by the recompilers to the browser.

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
#include "wasm_code.h"

#include <emscripten.h>

EM_JS_DEPS(flycast_wasm_code, "$wasmTable");

EM_JS(unsigned, flycast_growTable, (unsigned count), {
	const first = wasmTable.length;
	wasmTable.grow(count);
	return first;
});

EM_JS(void, flycast_setEntry, (unsigned entry, unsigned other), {
	wasmTable.set(entry, wasmTable.get(other));
});

EM_JS(bool, flycast_instantiate, (const void *code, unsigned size), {
	try {
		const module = new WebAssembly.Module(HEAPU8.subarray(code, code + size));
		new WebAssembly.Instance(module, {
			e: { memory: wasmMemory, table: wasmTable },
			f: new Proxy({}, { get: (_, pointer) => wasmTable.get(Number(pointer)) })
		});
		return true;
	} catch (e) {
		console.error('Flycast: a module could not be compiled:', e);
		return false;
	}
});

// Is a function whose body is a tail call a valid one? An iPhone or an iPad says that it is, but
// PlayAgain (playagain.app), whose PPSSPP has a recompiler for a web page too, found that it closes
// the whole page as a game opens with such code, and plays it without. An iPad may give itself a
// Mac's name, and a Mac has no touch screen.
EM_JS(bool, flycast_hasTailCalls, (), {
	const name = navigator.userAgent;
	if (/iPhone|iPad|iPod/.test(name) || (/Macintosh/.test(name) && navigator.maxTouchPoints > 1))
		return false;
	return WebAssembly.validate(new Uint8Array([
		0, 97, 115, 109, 1, 0, 0, 0,
		1, 4, 1, 96, 0, 0,
		3, 2, 1, 0,
		10, 6, 1, 4, 0, 18, 0, 11
	]));
});

namespace wasm
{

u32 growTable(u32 count) {
	return flycast_growTable(count);
}

void setEntry(u32 entry, u32 other) {
	flycast_setEntry(entry, other);
}

bool hasTailCalls() {
	return flycast_hasTailCalls();
}

bool instantiate(const Module& module)
{
	const Bytes code = module.write();
	return flycast_instantiate(code.begin(), code.size());
}

}	// namespace wasm
