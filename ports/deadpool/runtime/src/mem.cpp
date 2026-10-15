#include "mem.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <map>
#include <unordered_map>
#include <vector>

#include "log.h"

uint8_t* g_mem = nullptr;

extern int g_hitch_ms;  // rt_misc.cpp (--hitch-log)

namespace mem {

namespace {

constexpr uint64_t kSpace = 1ull << 32;
constexpr uint32_t kNullGuard = 0x10000;

struct Region {
    uint32_t base;
    uint32_t size;
    uint32_t alloc_protect;
    std::vector<uint8_t> committed;  // per 4K page
    std::vector<uint32_t> protect;
};

std::recursive_mutex g_vm_lock;
std::map<uint32_t, Region> g_regions;  // keyed by base
uint64_t g_committed = 0;

// Address ranges handed out by virtual_alloc(NULL, ...), in preference order.
const uint32_t kArenas[][2] = {
    {0x02000000u, 0x20000000u},
    {0x22000000u, 0x7FE00000u},
    {0x80000000u, 0xFFE00000u},
};

uint32_t round_up(uint32_t v, uint32_t a) { return (v + a - 1) & ~(a - 1); }

bool overlaps(uint32_t base, uint32_t size) {
    auto it = g_regions.upper_bound(base);
    if (it != g_regions.end() && it->first < base + size) return true;
    if (it != g_regions.begin()) {
        --it;
        if (it->first + it->second.size > base) return true;
    }
    return false;
}

uint32_t find_free(uint32_t size, bool top_down) {
    size = round_up(size, kGranularity);
    for (auto& ar : kArenas) {
        if (!top_down) {
            uint32_t cur = ar[0];
            auto it = g_regions.lower_bound(cur);
            if (it != g_regions.begin()) {
                auto p = std::prev(it);
                uint32_t end = round_up(p->first + p->second.size, kGranularity);
                if (end > cur) cur = end;
            }
            while ((uint64_t)cur + size <= ar[1]) {
                if (it == g_regions.end() || it->first >= cur + size) return cur;
                cur = round_up(it->first + it->second.size, kGranularity);
                ++it;
            }
        } else {
            uint32_t cur = ar[1] - size;
            while (cur >= ar[0]) {
                if (!overlaps(cur, size)) return cur;
                auto it = g_regions.upper_bound(cur + size - 1);
                if (it == g_regions.begin()) break;
                --it;
                if (it->first < ar[0] + size) break;
                cur = (it->first - size) & ~(kGranularity - 1);
            }
        }
    }
    return 0;
}

// Return pages to the OS and make them read as zero again.
void zero_range_impl(uint32_t addr, uint32_t size);
void zero_range(uint32_t addr, uint32_t size) {
    if (!g_hitch_ms) return zero_range_impl(addr, size);
    uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    zero_range_impl(addr, size);
    double ms = (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e6;
    if (ms >= 1) LOG("hitch: zeroing %u KB at %08x took %.1f ms", size >> 10, addr, ms);
}
void zero_range_impl(uint32_t addr, uint32_t size) {
    // Remapping is surprisingly slow inside the big guest mapping (~10 ms even for 64 KB, and it
    // holds the VM lock), which made the game hitch whenever it freed a block. Small and medium
    // ranges are simply cleared; only huge ones go back to the OS.
    if (size <= (4u << 20)) {
        memset(g_mem + addr, 0, size);
        return;
    }
    const uint32_t hp = (uint32_t)getpagesize();
    uint32_t lo = round_up(addr, hp);
    uint32_t hi = (addr + size) & ~(hp - 1);
    if (hi > lo) {
        memset(g_mem + addr, 0, lo - addr);
        memset(g_mem + hi, 0, addr + size - hi);
        void* r = mmap(g_mem + lo, hi - lo, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_ANON | MAP_PRIVATE, -1, 0);
        if (r == MAP_FAILED) memset(g_mem + lo, 0, hi - lo);
    } else {
        memset(g_mem + addr, 0, size);
    }
}

Region* region_of(uint32_t addr) {
    auto it = g_regions.upper_bound(addr);
    if (it == g_regions.begin()) return nullptr;
    --it;
    if (addr < it->first + it->second.size) return &it->second;
    return nullptr;
}

}  // namespace

void init() {
    void* p = mmap(nullptr, kSpace + 0x10000, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) {
        perror("mmap guest space");
        abort();
    }
    g_mem = (uint8_t*)p;
    mprotect(g_mem, kNullGuard, PROT_NONE);
    LOG("guest memory at %p", (void*)g_mem);
}

bool map_fixed(uint32_t addr, uint32_t size, const char* tag) {
    std::lock_guard<std::recursive_mutex> l(g_vm_lock);
    size = round_up(size, kPage);
    if (overlaps(addr, size)) {
        LOG("map_fixed(%s) %08x+%x overlaps an existing region", tag, addr, size);
        return false;
    }
    Region r{addr, size, 4, std::vector<uint8_t>(size / kPage, 1), std::vector<uint32_t>(size / kPage, 4)};
    g_regions.emplace(addr, std::move(r));
    g_committed += size;
    return true;
}

uint32_t virtual_alloc(uint32_t addr, uint32_t size, uint32_t type, uint32_t protect) {
    std::lock_guard<std::recursive_mutex> l(g_vm_lock);
    if (size == 0) return 0;
    if (type & MEM_RESERVE_ || !addr) {
        uint32_t base;
        if (addr) {
            base = addr & ~(kGranularity - 1);
            size = round_up(addr + size, kPage) - base;
            if (overlaps(base, size)) {
                // Committing inside an existing reservation with MEM_RESERVE|MEM_COMMIT fails on Windows too.
                return 0;
            }
        } else {
            size = round_up(size, kPage);
            base = find_free(size, type & MEM_TOP_DOWN_);
            if (!base) {
                LOG("virtual_alloc: out of guest address space (size %x)", size);
                return 0;
            }
        }
        uint32_t span = round_up(size, kPage);
        Region r{base, span, protect, std::vector<uint8_t>(span / kPage, 0), std::vector<uint32_t>(span / kPage, 0)};
        auto& reg = g_regions.emplace(base, std::move(r)).first->second;
        if (type & MEM_COMMIT_) {
            std::fill(reg.committed.begin(), reg.committed.end(), 1);
            std::fill(reg.protect.begin(), reg.protect.end(), protect);
            g_committed += span;
        }
        return addr ? addr : base;
    }
    // Commit within an existing reservation.
    Region* r = region_of(addr);
    if (!r) return 0;
    uint32_t lo = addr & ~(kPage - 1);
    uint32_t hi = round_up(addr + size, kPage);
    if (hi > r->base + r->size) return 0;
    for (uint32_t a = lo; a < hi; a += kPage) {
        uint32_t i = (a - r->base) / kPage;
        if (!r->committed[i]) {
            r->committed[i] = 1;
            g_committed += kPage;
        }
        r->protect[i] = protect;
    }
    return lo;
}

bool virtual_free(uint32_t addr, uint32_t size, uint32_t type) {
    std::lock_guard<std::recursive_mutex> l(g_vm_lock);
    if (type & MEM_RELEASE_) {
        auto it = g_regions.find(addr);
        if (it == g_regions.end()) return false;
        for (auto c : it->second.committed) g_committed -= c ? kPage : 0;
        zero_range(it->first, it->second.size);
        g_regions.erase(it);
        return true;
    }
    if (type & MEM_DECOMMIT_) {
        Region* r = region_of(addr);
        if (!r) return false;
        uint32_t lo = addr & ~(kPage - 1);
        uint32_t hi = size ? round_up(addr + size, kPage) : r->base + r->size;
        for (uint32_t a = lo; a < hi && a < r->base + r->size; a += kPage) {
            uint32_t i = (a - r->base) / kPage;
            if (r->committed[i]) g_committed -= kPage;
            r->committed[i] = 0;
        }
        zero_range(lo, hi - lo);
        return true;
    }
    return false;
}

bool virtual_query(uint32_t addr, RegionInfo* out) {
    std::lock_guard<std::recursive_mutex> l(g_vm_lock);
    Region* r = region_of(addr);
    if (!r) {
        // Free region: report up to the next allocation.
        auto it = g_regions.upper_bound(addr);
        uint32_t end = it == g_regions.end() ? 0xFFFF0000u : it->first;
        out->base = addr & ~(kPage - 1);
        out->alloc_base = 0;
        out->size = end - out->base;
        out->state = 0x10000;  // MEM_FREE
        out->protect = 1;      // PAGE_NOACCESS
        out->alloc_protect = 0;
        out->type = 0;
        return true;
    }
    uint32_t i = ((addr & ~(kPage - 1)) - r->base) / kPage;
    uint32_t j = i;
    while (j < r->committed.size() && r->committed[j] == r->committed[i] && r->protect[j] == r->protect[i]) j++;
    out->base = r->base + i * kPage;
    out->alloc_base = r->base;
    out->size = (j - i) * kPage;
    out->state = r->committed[i] ? 0x1000 : 0x2000;
    out->protect = r->committed[i] ? r->protect[i] : 0;
    out->alloc_protect = r->alloc_protect;
    out->type = 0x20000;  // MEM_PRIVATE
    return true;
}

uint64_t committed_bytes() { return g_committed; }

// ---------------------------------------------------------------------------------------
// TLSF heap over guest memory. Block header (16 bytes, in guest memory):
//   +0 prev_phys (valid when the previous block is free)  +4 size|flags
//   +8 requested size                                       +12 magic
// Free blocks keep next_free/prev_free in the first 8 payload bytes.
// ---------------------------------------------------------------------------------------
namespace {

constexpr uint32_t kHdr = 16;
constexpr uint32_t kAlign = 16;
constexpr uint32_t kFree = 1, kPrevFree = 2;
constexpr uint32_t kMagic = 0x48454150;  // "HEAP"
constexpr int kSlLog2 = 5, kSlCount = 1 << kSlLog2;
constexpr int kFlShift = kSlLog2 + 4;  // log2(kAlign) = 4
constexpr uint32_t kSmall = 1u << kFlShift;
constexpr int kFlCount = 32 - kFlShift + 1;
constexpr uint32_t kLarge = 4u << 20;  // allocations >= this go straight to virtual_alloc

inline uint32_t& U32(uint32_t a) { return *(uint32_t*)(g_mem + a); }
inline uint32_t bsize(uint32_t b) { return U32(b + 4) & ~3u; }
inline bool is_free(uint32_t b) { return U32(b + 4) & kFree; }
inline bool prev_free(uint32_t b) { return U32(b + 4) & kPrevFree; }
inline uint32_t next_phys(uint32_t b) { return b + kHdr + bsize(b); }
inline uint32_t& next_free(uint32_t b) { return U32(b + kHdr); }
inline uint32_t& prev_free_link(uint32_t b) { return U32(b + kHdr + 4); }

int fls32(uint32_t v) { return v ? 31 - __builtin_clz(v) : -1; }
int ffs32(uint32_t v) { return v ? __builtin_ctz(v) : -1; }

struct Heap {
    std::mutex lock;
    uint32_t fl_bitmap = 0;
    uint32_t sl_bitmap[kFlCount] = {};
    uint32_t blocks[kFlCount][kSlCount] = {};
    std::vector<uint32_t> pools;
    std::unordered_map<uint32_t, uint32_t> large;  // payload -> requested size
    uint32_t grow = 4u << 20;

    void mapping(uint32_t size, int* fl, int* sl) {
        if (size < kSmall) {
            *fl = 0;
            *sl = (int)(size / (kSmall / kSlCount));
        } else {
            int f = fls32(size);
            *sl = (int)(size >> (f - kSlLog2)) ^ kSlCount;
            *fl = f - (kFlShift - 1);
        }
    }
    void mapping_search(uint32_t size, int* fl, int* sl) {
        if (size >= kSmall) size += (1u << (fls32(size) - kSlLog2)) - 1;
        mapping(size, fl, sl);
    }
    void remove(uint32_t b, int fl, int sl) {
        uint32_t prev = prev_free_link(b), next = next_free(b);
        if (next) prev_free_link(next) = prev;
        if (prev) next_free(prev) = next;
        if (blocks[fl][sl] == b) {
            blocks[fl][sl] = next;
            if (!next) {
                sl_bitmap[fl] &= ~(1u << sl);
                if (!sl_bitmap[fl]) fl_bitmap &= ~(1u << fl);
            }
        }
    }
    void remove(uint32_t b) {
        int fl, sl;
        mapping(bsize(b), &fl, &sl);
        remove(b, fl, sl);
    }
    void insert(uint32_t b) {
        int fl, sl;
        mapping(bsize(b), &fl, &sl);
        uint32_t cur = blocks[fl][sl];
        next_free(b) = cur;
        prev_free_link(b) = 0;
        if (cur) prev_free_link(cur) = b;
        blocks[fl][sl] = b;
        fl_bitmap |= 1u << fl;
        sl_bitmap[fl] |= 1u << sl;
    }
    void mark_free(uint32_t b) {
        U32(b + 4) |= kFree;
        uint32_t n = next_phys(b);
        U32(n + 4) |= kPrevFree;
        U32(n + 0) = b;
    }
    void mark_used(uint32_t b) {
        U32(b + 4) &= ~kFree;
        U32(next_phys(b) + 4) &= ~kPrevFree;
    }
    uint32_t find(uint32_t size) {
        int fl, sl;
        mapping_search(size, &fl, &sl);
        if (fl >= kFlCount) return 0;
        uint32_t slmap = sl_bitmap[fl] & (~0u << sl);
        if (!slmap) {
            uint32_t flmap = fl_bitmap & (fl + 1 < 32 ? (~0u << (fl + 1)) : 0);
            if (!flmap) return 0;
            fl = ffs32(flmap);
            slmap = sl_bitmap[fl];
        }
        sl = ffs32(slmap);
        uint32_t b = blocks[fl][sl];
        if (b) remove(b, fl, sl);
        return b;
    }
    void split(uint32_t b, uint32_t size) {
        uint32_t total = bsize(b);
        if (total >= size + kHdr + kAlign) {
            uint32_t rest = b + kHdr + size;
            U32(rest + 4) = (total - size - kHdr) | kFree;  // prev not free (b is being used)
            U32(b + 4) = size | (U32(b + 4) & 3);
            mark_free(rest);
            insert(rest);
            U32(rest + 4) &= ~kPrevFree;
        }
    }
    uint32_t merge(uint32_t b) {
        if (prev_free(b)) {
            uint32_t p = U32(b + 0);
            remove(p);
            U32(p + 4) = (bsize(p) + kHdr + bsize(b)) | (U32(p + 4) & 3);
            b = p;
        }
        uint32_t n = next_phys(b);
        if (is_free(n)) {
            remove(n);
            U32(b + 4) = (bsize(b) + kHdr + bsize(n)) | (U32(b + 4) & 3);
        }
        return b;
    }
    bool add_pool(uint32_t min_payload) {
        uint32_t size = std::max(grow, round_up(min_payload + 3 * kHdr, kGranularity));
        uint32_t p = virtual_alloc(0, size, MEM_RESERVE_ | MEM_COMMIT_, 4);
        if (!p) return false;
        pools.push_back(p);
        uint32_t b = p;
        uint32_t payload = size - 2 * kHdr;
        U32(b + 0) = 0;
        U32(b + 4) = payload | kFree;
        uint32_t sentinel = b + kHdr + payload;
        U32(sentinel + 0) = b;
        U32(sentinel + 4) = 0 | kPrevFree;  // used, size 0
        insert(b);
        if (grow < (64u << 20)) grow *= 2;
        return true;
    }
    uint32_t alloc(uint32_t req, bool zero) {
        uint32_t size = round_up(req ? req : 1, kAlign);
        if (size >= kLarge) {
            uint32_t p = virtual_alloc(0, size + kHdr, MEM_RESERVE_ | MEM_COMMIT_, 4);
            if (!p) return 0;
            U32(p + 8) = req;
            U32(p + 12) = kMagic ^ 0xFFFFFFFFu;
            large[p + kHdr] = req;
            return p + kHdr;  // virtual_alloc memory is already zero
        }
        uint32_t b = find(size);
        if (!b) {
            if (!add_pool(size)) return 0;
            b = find(size);
            if (!b) return 0;
        }
        mark_used(b);
        split(b, size);
        U32(b + 8) = req;
        U32(b + 12) = kMagic;
        uint32_t p = b + kHdr;
        if (zero) memset(g_mem + p, 0, req);
        return p;
    }
    bool free_(uint32_t p) {
        auto it = large.find(p);
        if (it != large.end()) {
            large.erase(it);
            return virtual_free(p - kHdr, 0, MEM_RELEASE_);
        }
        uint32_t b = p - kHdr;
        if (U32(b + 12) != kMagic || is_free(b)) {
            LOG("heap_free: bad pointer %08x", p);
            return false;
        }
        U32(b + 12) = 0;
        U32(b + 4) |= kFree;
        b = merge(b);
        mark_free(b);
        insert(b);
        return true;
    }
    uint32_t size_of(uint32_t p) {
        auto it = large.find(p);
        if (it != large.end()) return it->second;
        uint32_t b = p - kHdr;
        if (U32(b + 12) != kMagic) return 0xFFFFFFFFu;
        return U32(b + 8);
    }
};

std::mutex g_heaps_lock;
std::unordered_map<uint32_t, Heap*> g_heaps;  // handle -> heap
uint32_t g_next_handle = 0x00150000;
uint32_t g_process_heap = 0;

Heap* get_heap(uint32_t h) {
    std::lock_guard<std::mutex> l(g_heaps_lock);
    auto it = g_heaps.find(h);
    return it == g_heaps.end() ? nullptr : it->second;
}

}  // namespace

uint32_t heap_create(uint32_t) {
    std::lock_guard<std::mutex> l(g_heaps_lock);
    uint32_t h = g_next_handle;
    g_next_handle += 0x10000;
    g_heaps[h] = new Heap();
    return h;
}

void heap_destroy(uint32_t h) {
    Heap* hp = get_heap(h);
    if (!hp) return;
    {
        std::lock_guard<std::mutex> l(g_heaps_lock);
        g_heaps.erase(h);
    }
    for (uint32_t p : hp->pools) virtual_free(p, 0, MEM_RELEASE_);
    for (auto& kv : hp->large) virtual_free(kv.first - kHdr, 0, MEM_RELEASE_);
    delete hp;
}

uint32_t process_heap() {
    if (!g_process_heap) g_process_heap = heap_create(0);
    return g_process_heap;
}

uint32_t heap_alloc(uint32_t h, uint32_t size, bool zero) {
    Heap* hp = get_heap(h);
    if (!hp) hp = get_heap(process_heap());
    std::lock_guard<std::mutex> l(hp->lock);
    return hp->alloc(size, zero);
}

bool heap_free(uint32_t h, uint32_t p) {
    if (!p) return true;
    Heap* hp = get_heap(h);
    if (!hp) hp = get_heap(process_heap());
    std::lock_guard<std::mutex> l(hp->lock);
    return hp->free_(p);
}

uint32_t heap_size(uint32_t h, uint32_t p) {
    Heap* hp = get_heap(h);
    if (!hp) hp = get_heap(process_heap());
    std::lock_guard<std::mutex> l(hp->lock);
    return hp->size_of(p);
}

uint32_t heap_realloc(uint32_t h, uint32_t p, uint32_t size, bool zero) {
    if (!p) return heap_alloc(h, size, zero);
    Heap* hp = get_heap(h);
    if (!hp) hp = get_heap(process_heap());
    std::lock_guard<std::mutex> l(hp->lock);
    uint32_t old = hp->size_of(p);
    if (old == 0xFFFFFFFFu) return 0;
    uint32_t n = hp->alloc(size, false);
    if (!n) return 0;
    memcpy(g_mem + n, g_mem + p, old < size ? old : size);
    if (zero && size > old) memset(g_mem + n + old, 0, size - old);
    hp->free_(p);
    return n;
}

uint32_t galloc(uint32_t size) { return heap_alloc(process_heap(), size, true); }
void gfree(uint32_t p) { heap_free(process_heap(), p); }
uint32_t gstrdup(const char* s) {
    uint32_t n = (uint32_t)strlen(s) + 1;
    uint32_t p = galloc(n);
    memcpy(g_mem + p, s, n);
    return p;
}

}  // namespace mem
