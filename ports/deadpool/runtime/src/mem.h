// Guest address space: a 4 GB window (g_mem) plus VirtualAlloc-style region management and
// a TLSF heap for HeapAlloc/malloc that hands out guest addresses.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include <mutex>

extern uint8_t* g_mem;

namespace mem {

constexpr uint32_t kPage = 0x1000;
constexpr uint32_t kGranularity = 0x10000;  // VirtualAlloc allocation granularity

void init();
inline uint8_t* host(uint32_t guest) { return g_mem + guest; }
inline uint32_t guest(const void* host) { return (uint32_t)((const uint8_t*)host - g_mem); }

// VirtualAlloc-like API. Regions are tracked; memory is zero-filled on first commit.
enum : uint32_t { MEM_COMMIT_ = 0x1000, MEM_RESERVE_ = 0x2000, MEM_DECOMMIT_ = 0x4000,
                  MEM_RELEASE_ = 0x8000, MEM_TOP_DOWN_ = 0x100000 };
uint32_t virtual_alloc(uint32_t addr, uint32_t size, uint32_t type, uint32_t protect);
bool virtual_free(uint32_t addr, uint32_t size, uint32_t type);
struct RegionInfo {
    uint32_t base, alloc_base, size, state, protect, alloc_protect, type;
};
bool virtual_query(uint32_t addr, RegionInfo* out);
// Reserve+commit at a fixed address (module images, TEB/PEB); returns false if taken.
bool map_fixed(uint32_t addr, uint32_t size, const char* tag);

// Guest heaps (TLSF). Heap 0 is the process heap; CRT malloc uses it too.
uint32_t heap_create(uint32_t initial);
void heap_destroy(uint32_t heap);
uint32_t heap_alloc(uint32_t heap, uint32_t size, bool zero);
uint32_t heap_realloc(uint32_t heap, uint32_t ptr, uint32_t size, bool zero);
bool heap_free(uint32_t heap, uint32_t ptr);
uint32_t heap_size(uint32_t heap, uint32_t ptr);
uint32_t process_heap();

// Convenience for runtime-owned guest allocations (strings, structs handed to the guest).
uint32_t galloc(uint32_t size);
void gfree(uint32_t ptr);
uint32_t gstrdup(const char* s);

uint64_t committed_bytes();

}  // namespace mem
