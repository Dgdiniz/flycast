#pragma once
#include "types.h"
#include "stdclass.h"

#if defined(_WIN32) || defined(__APPLE__) || defined(__SWITCH2__) || defined(__EMSCRIPTEN__)
#define DECLARE_CODE_CACHE(Name, Size) static u8 *Name;
#elif defined(__ANDROID__)
#define DECLARE_CODE_CACHE(Name, Size) alignas(4096) static u8 Name[Size];
#elif defined(__OpenBSD__)
#define DECLARE_CODE_CACHE(Name, Size) alignas(4096) static u8 Name[Size] __attribute__((section(".openbsd.mutable")));
#elif defined(__unix__) || defined(__SWITCH__) || defined(__HAIKU__)
#define DECLARE_CODE_CACHE(Name, Size) alignas(4096) static u8 Name[Size] __attribute__((section(".text")));
#else
#error Unknown platform for dynarec code cache declaration
#endif

namespace virtmem
{

struct Mapping {
	u64 start_address, end_address;
	u64 memoffset, memsize;
	bool allow_writes;
};

// Platform specific vmemory API
// To initialize (maybe) the vmem subsystem
bool init(void **vmem_base_addr, void **sh4rcb_addr, size_t ramSize);
// To reset the on-demand allocated pages.
void reset_mem(void *ptr, unsigned size_bytes);
// To handle a fault&allocate an ondemand page.
void ondemand_page(void *address, unsigned size_bytes);
// To create the mappings in the address space.
void create_mappings(const Mapping *vmem_maps, unsigned nummaps);
// Just tries to wipe as much as possible in the relevant area.
void destroy();
// Given a block of data in the .text section, prepares it for JIT action.
// both code_area and size are page aligned. Returns success.
bool prepare_jit_block(void *code_area, size_t size, void **code_area_rwx);
// Same as above but uses two address spaces one with RX and RW protections.
// Note: this function doesnt have to be implemented, it's a fallback for the above one.
bool prepare_jit_block(void *code_area, size_t size, void **code_area_rw, ptrdiff_t *rx_offset);
// This might not need an implementation (ie x86/64 cpus).
void flush_cache(void *icache_start, void *icache_end, void *dcache_start, void *dcache_end);
// Change a code buffer permissions from r-x to/from rw-
void jit_set_exec(void* code, size_t size, bool enable);
// Release a jit block previously allocated by prepare_jit_block
void release_jit_block(void *code_area, size_t size);
// Release a jit block previously allocated by prepare_jit_block (with dual RW and RX areas)
void release_jit_block(void *code_area1, void *code_area2, size_t size);

// The address part of a host pointer. On arm64, Android may put a tag in the top
// byte of heap pointers, and a signal handler receives fault addresses without it.
static inline uintptr_t untag(const void *p)
{
#if HOST_CPU == CPU_ARM64 && defined(__ANDROID__)
	return (uintptr_t)p & 0x00ffffffffffffffull;
#else
	return (uintptr_t)p;
#endif
}

bool region_lock(void *start, std::size_t len);
bool region_unlock(void *start, std::size_t len);
bool region_set_exec(void *start, std::size_t len);

// To be called before writing to memory that region_lock() may have locked, that is the
// SH4's RAM and the video memory. A write to a locked page faults, and the fault handler
// does the rest, except in a web page, where no memory can be protected: there it is this
// call that finds the page locked and does the same.
#ifdef __EMSCRIPTEN__
extern u8 lockedPages[(1ull << 32) / PAGE_SIZE];
void lockedWrite(void *p);

static inline void beforeWrite(void *p, std::size_t len)
{
	for (uintptr_t page = (uintptr_t)p / PAGE_SIZE; page <= ((uintptr_t)p + len - 1) / PAGE_SIZE; page++)
		if (__builtin_expect(lockedPages[page], 0))
			lockedWrite((void *)(page * PAGE_SIZE));
}
// Same for a value that doesn't cross pages
template<typename T>
static inline void beforeWrite(T *p)
{
	if (__builtin_expect(lockedPages[(uintptr_t)p / PAGE_SIZE], 0))
		lockedWrite((void *)p);
}

// For a frontend that was given a pointer to this memory and writes with no such call.
// watchWrites() remembers what the locked pages hold, and findWrites(), to be called
// before the console runs again, does for each that has changed what lockedWrite() does.
void watchWrites(void *start, std::size_t len);
void findWrites();
#else
static inline void beforeWrite(void *p, std::size_t len) {}
template<typename T>
static inline void beforeWrite(T *p) {}
static inline void watchWrites(void *start, std::size_t len) {}
static inline void findWrites() {}
#endif

} // namespace vmem
