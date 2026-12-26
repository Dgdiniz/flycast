/*
    WebAssembly in a browser: the platform memory layer.

    A page's memory cannot be mapped twice or protected, and no access to it
    ever faults. So init() fails: the core allocates the console's memory
    itself and goes through its memory handlers.

    Write protection, which tells the recompiler that the code it compiled
    has changed and the texture cache that a texture has, is done by
    hand: a byte per page says whether it is locked, and whoever writes to
    the console's memory looks at it first (virtmem::beforeWrite(), and the
    recompiler's own stores).

    There is no code cache either. The recompiler hands its code to the
    browser and only needs an address per block.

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
#include "oslib/virtmem.h"
#include "hw/sh4/dyna/blockmanager.h"
#include "rend/TexCache.h"

#include <algorithm>
#include <cstring>
#include <utility>
#include <vector>
#include <xxhash.h>

namespace virtmem
{

u8 lockedPages[(1ull << 32) / PAGE_SIZE];

static void setLocked(void *start, size_t len, u8 locked)
{
	if (len == 0)
		return;
	const uintptr_t first = (uintptr_t)start / PAGE_SIZE;
	const uintptr_t last = ((uintptr_t)start + len - 1) / PAGE_SIZE;
	memset(&lockedPages[first], locked, last - first + 1);
}

bool region_lock(void *start, size_t len)
{
	setLocked(start, len, 1);
	return true;
}

bool region_unlock(void *start, size_t len)
{
	setLocked(start, len, 0);
	return true;
}

// What the fault handler does elsewhere. The memory's owner unlocks the page.
void lockedWrite(void *p)
{
	// code in RAM
	if (bm_RamWriteAccess(p))
		return;
	// textures in video memory
	if (VramLockedWrite((u8 *)p))
		return;
	region_unlock(p, 1);
}

// The memories somebody may be writing to, their locked pages, and what each page held
static std::vector<void *> watchedMemories;
static std::vector<std::pair<uintptr_t, u64>> watchedPages;

static u64 hashPage(uintptr_t page) {
	return XXH3_64bits((const void *)(page * PAGE_SIZE), PAGE_SIZE);
}

void watchWrites(void *start, size_t len)
{
	// Nothing ran since the last call for this one
	if (std::find(watchedMemories.begin(), watchedMemories.end(), start) != watchedMemories.end())
		return;
	watchedMemories.push_back(start);
	const uintptr_t last = ((uintptr_t)start + len - 1) / PAGE_SIZE;
	for (uintptr_t page = (uintptr_t)start / PAGE_SIZE; page <= last; page++)
		if (lockedPages[page])
			watchedPages.emplace_back(page, hashPage(page));
}

void findWrites()
{
	for (const auto& [page, hash] : watchedPages)
		if (lockedPages[page] && hashPage(page) != hash)
			lockedWrite((void *)(page * PAGE_SIZE));
	watchedPages.clear();
	watchedMemories.clear();
}

bool region_set_exec(void *start, size_t len) {
	return false;
}

bool init(void **vmem_base_addr, void **sh4rcb_addr, size_t ramSize) {
	return false;
}

void destroy() {
}

void reset_mem(void *ptr, unsigned size) {
}

void ondemand_page(void *address, unsigned size) {
}

void create_mappings(const Mapping *vmem_maps, unsigned nummaps) {
}

// Nothing is ever read or written there: any address will do.
bool prepare_jit_block(void *code_area, size_t size, void **code_area_rwx)
{
	*code_area_rwx = (void *)PAGE_SIZE;
	return true;
}

void release_jit_block(void *code_area, size_t size) {
}

bool prepare_jit_block(void *code_area, size_t size, void **code_area_rw, ptrdiff_t *rx_offset) {
	return false;
}

void release_jit_block(void *code_area1, void *code_area2, size_t size) {
}

} // namespace virtmem
