#include "dispatch.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <algorithm>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <vector>

#include "log.h"
#include "hle.h"
#include "mem.h"

namespace dispatch {
namespace {

std::shared_mutex g_lock;
std::vector<FnEntry> g_fns;  // sorted by address
GuestFn g_thunks[kThunkSize / 16];
const char* g_thunk_names[kThunkSize / 16];
uint32_t g_next_thunk = 0;
std::map<std::string, uint32_t> g_hle;  // "dll!name" (dll lower-case) -> thunk address

std::string key(const char* dll, const char* name) {
    std::string d(dll);
    for (auto& ch : d) ch = (char)tolower((unsigned char)ch);
    if (d.size() < 4 || d.compare(d.size() - 4, 4, ".dll") != 0) d += ".dll";
    return d + "!" + name;
}

struct CacheEntry {
    uint32_t addr;
    GuestFn fn;
};
thread_local CacheEntry t_cache[4096];

}  // namespace

void add_module_functions(const ModuleTable* m) {
    std::unique_lock<std::shared_mutex> l(g_lock);
    g_fns.insert(g_fns.end(), m->fns, m->fns + m->nfns);
    std::sort(g_fns.begin(), g_fns.end(), [](const FnEntry& a, const FnEntry& b) { return a.addr < b.addr; });
}

GuestFn lookup(uint32_t addr) {
    CacheEntry& ce = t_cache[(addr >> 2) & 4095];
    if (ce.addr == addr && ce.fn) return ce.fn;
    GuestFn fn = nullptr;
    if (addr >= kThunkBase && addr < kThunkBase + kThunkSize) {
        fn = g_thunks[(addr - kThunkBase) / 16];
    } else {
        std::shared_lock<std::shared_mutex> l(g_lock);
        auto it = std::lower_bound(g_fns.begin(), g_fns.end(), addr,
                                   [](const FnEntry& e, uint32_t a) { return e.addr < a; });
        if (it != g_fns.end() && it->addr == addr) fn = it->fn;
    }
    if (fn) ce = {addr, fn};
    return fn;
}

uint32_t anon_thunk(GuestFn fn, const char* name) {
    std::unique_lock<std::shared_mutex> l(g_lock);
    if (g_next_thunk >= kThunkSize / 16) {
        LOG("out of HLE thunks");
        abort();
    }
    uint32_t i = g_next_thunk++;
    g_thunks[i] = fn;
    g_thunk_names[i] = name;
    uint32_t a = kThunkBase + i * 16;
    memset(mem::host(a), 0xCC, 16);
    return a;
}

uint32_t thunk_for(const char* dll, const char* name, GuestFn fn) {
    std::string k = key(dll, name);
    {
        std::shared_lock<std::shared_mutex> l(g_lock);
        auto it = g_hle.find(k);
        if (it != g_hle.end()) return it->second;
    }
    uint32_t a = anon_thunk(fn, strdup(k.c_str()));
    std::unique_lock<std::shared_mutex> l(g_lock);
    g_hle[k] = a;
    return a;
}

uint32_t find_hle(const char* dll, const char* name) {
    std::shared_lock<std::shared_mutex> l(g_lock);
    auto it = g_hle.find(key(dll, name));
    return it == g_hle.end() ? 0 : it->second;
}

bool has_hle_dll(const char* dll) {
    std::string k = key(dll, "");
    std::shared_lock<std::shared_mutex> l(g_lock);
    auto it = g_hle.lower_bound(k);
    return it != g_hle.end() && it->first.compare(0, k.size(), k) == 0;
}

const char* thunk_name(uint32_t addr) {
    if (addr >= kThunkBase && addr < kThunkBase + kThunkSize) {
        const char* n = g_thunk_names[(addr - kThunkBase) / 16];
        return n ? n : "?";
    }
    return nullptr;
}

}  // namespace dispatch

std::vector<HleRegEntry>& hle_registry() {
    static std::vector<HleRegEntry> r;
    return r;
}

HleReg::HleReg(const char* dll, const char* name, GuestFn fn) { hle_registry().push_back({dll, name, fn}); }

void dispatch::register_all_hle() {
    for (auto& e : hle_registry()) thunk_for(e.dll, e.name, e.fn);
}

void com_trace(Ctx* c, const char* name);

extern "C" void rt_call_indirect(Ctx* c, uint32_t target) {
    GuestFn fn = dispatch::lookup(target);
    if (__builtin_expect(g_log_level >= 2, 0) && target >= dispatch::kThunkBase && target < dispatch::kThunkBase + dispatch::kThunkSize) {
        const char* n = dispatch::g_thunk_names[(target - dispatch::kThunkBase) / 16];
        if (n && strstr(n, "::")) com_trace(c, n);  // COM methods (named Iface::Method)
    }
    if (__builtin_expect(g_hitch_ms != 0, 0) && target >= dispatch::kThunkBase &&
        target < dispatch::kThunkBase + dispatch::kThunkSize) {
        const char* n = dispatch::g_thunk_names[(target - dispatch::kThunkBase) / 16];
        if (n && strstr(n, "::")) {
            if (!fn) rt_trap(c, target, "call to unknown thunk");
            c->last_call_target = target;
            hitch_com_call(c, fn, n);
            return;
        }
    }
    if (!fn) {
        char buf[96];
        snprintf(buf, sizeof buf, "call to unknown guest address %08x", target);
        rt_trap(c, target, strdup(buf));
    }
    c->last_call_target = target;
    fn(c);
}

uint32_t call_guest(Ctx* c, uint32_t fn, std::initializer_list<uint32_t> args, CallConv cc, uint32_t this_ptr) {
    uint32_t saved_esp = c->esp;
    // Keep the guest stack 16-byte aligned at the call like MSVC would not guarantee, but harmless.
    std::vector<uint32_t> a(args);
    for (auto it = a.rbegin(); it != a.rend(); ++it) {
        c->esp -= 4;
        st32_(g_mem, c->esp, *it);
    }
    if (cc == CallConv::Thiscall) c->ecx = this_ptr;
    c->esp -= 4;
    st32_(g_mem, c->esp, 0xFEEDF00Du);  // return address marker (never used for control flow)
    rt_call_indirect(c, fn);
    uint32_t ret = c->eax;
    if (cc == CallConv::Cdecl) c->esp += 4 * (uint32_t)a.size();
    if (c->esp != saved_esp) {
        // Callee convention mismatch: restore so the host side stays consistent.
        TRACE("call_guest(%08x): esp mismatch %08x vs %08x", fn, c->esp, saved_esp);
        c->esp = saved_esp;
    }
    return ret;
}
