// Infrastructure for host implementations of Windows APIs ("HLE" functions).
//
//   HLE(kernel32, GetTickCount) { RET_STD(0, ms()); }
//
// defines extern "C" hle_kernel32__GetTickCount (the symbol generated code calls directly)
// and registers it as kernel32.dll!GetTickCount for IAT filling and GetProcAddress.
#pragma once

#include <vector>

#include "dispatch.h"
#include "log.h"
#include "mem.h"
#include "thread.h"
#include "vfs.h"

struct HleRegEntry {
    const char* dll;
    const char* name;
    GuestFn fn;
};
struct HleReg {
    HleReg(const char* dll, const char* name, GuestFn fn);
};
std::vector<HleRegEntry>& hle_registry();

void hle_trace(Ctx* c, const char* dll, const char* name);
// --hitch-log: calls slower than 15 ms are reported (see rt_misc.cpp).
extern int g_hitch_ms;
uint64_t hitch_now_ns();
void hitch_call_done(uint64_t t0, const char* dll, const char* name);
#define HLE_NAMED(dll, sym, name)                                                    \
    static void hle_impl_##dll##__##sym(Ctx* c);                                     \
    extern "C" void hle_##dll##__##sym(Ctx* c) {                                     \
        if (__builtin_expect(g_log_level >= 2, 0)) hle_trace(c, #dll, name);         \
        if (__builtin_expect(g_hitch_ms != 0, 0)) {                                  \
            uint64_t t0 = hitch_now_ns();                                            \
            hle_impl_##dll##__##sym(c);                                              \
            hitch_call_done(t0, #dll, name);                                         \
            return;                                                                  \
        }                                                                            \
        hle_impl_##dll##__##sym(c);                                                  \
    }                                                                                \
    static HleReg _hlereg_##dll##__##sym(#dll ".dll", name, hle_##dll##__##sym);     \
    static void hle_impl_##dll##__##sym(Ctx* __restrict c)
#define HLE(dll, name) HLE_NAMED(dll, name, #name)

#define GSTR(a) vfs::read_str(a)
#define GWSTR(a) vfs::read_wstr(a)
inline uint32_t& G32(uint32_t a) { return *(uint32_t*)(g_mem + a); }
inline uint16_t& G16(uint32_t a) { return *(uint16_t*)(g_mem + a); }
inline uint8_t& G8(uint32_t a) { return g_mem[a]; }
inline void set_last_error(uint32_t e) { threads::last_error() = e; }

// Process-wide HLE setup that must happen before DP.exe's imports are resolved.
void hle_process_init(Ctx* c);
