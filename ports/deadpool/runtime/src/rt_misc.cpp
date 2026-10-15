// Runtime services called from generated code: traps, cpuid, rdtsc, x87 helpers, logging.
#include <execinfo.h>
#include <mach-o/dyld.h>
#include <mach/mach_time.h>
#include <stdarg.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <mutex>
#include <string>
#include <unordered_map>

#include "dispatch.h"
#include "log.h"
#include "mem.h"
#include "recomp.h"
#include "seh.h"
#include "thread.h"

int g_log_level = 1;
static std::mutex g_log_lock;
static FILE* g_log_file = nullptr;

void log_set_file(const char* path) { g_log_file = fopen(path, "w"); }

void log_printf(const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    Thread* t = threads::current();
    std::lock_guard<std::mutex> l(g_log_lock);
    fprintf(stderr, "[%x] %s\n", t ? t->tid : 0, buf);
    if (g_log_file) {
        fprintf(g_log_file, "[%x] %s\n", t ? t->tid : 0, buf);
        fflush(g_log_file);
    }
}

// Map host frames in generated code back to guest x86 addresses via the line tables the
// recompiler emits ("#line <guest eip>"), using atos on the running image.
static void symbolize_guest(void* const* frames, int n) {
    char exe[1024];
    uint32_t size = sizeof exe;
    if (_NSGetExecutablePath(exe, &size) != 0) return;
    char cmd[4096];
    int len = snprintf(cmd, sizeof cmd, "atos -o '%s' -l 0x%lx", exe, (unsigned long)_dyld_get_image_header(0));
    for (int i = 0; i < n && len < (int)sizeof cmd - 32; i++) len += snprintf(cmd + len, sizeof cmd - len, " %p", frames[i]);
    FILE* p = popen(cmd, "r");
    if (!p) return;
    char line[512];
    while (fgets(line, sizeof line, p)) {
        char* g = strstr(line, "(g:");
        if (!g) continue;
        unsigned long eip = strtoul(g + 3, nullptr, 10);
        line[strcspn(line, " ")] = 0;
        LOG("  guest frame %s at x86 %08lx", line, eip);
    }
    pclose(p);
}

static void dump_state(Ctx* c, uint32_t addr) {
    LOG("  at guest %08x  eax=%08x ecx=%08x edx=%08x ebx=%08x", addr, c->eax, c->ecx, c->edx, c->ebx);
    const char* tn = dispatch::thunk_name(c->last_call_target);
    LOG("  esp=%08x ebp=%08x esi=%08x edi=%08x last_call=%08x %s", c->esp, c->ebp, c->esi, c->edi,
        c->last_call_target, tn ? tn : "");
    // Walk the ebp chain for a rough guest backtrace.
    uint32_t bp = c->ebp;
    for (int i = 0; i < 24 && bp > 0x10000 && bp < 0xFFFF0000u; i++) {
        uint32_t ret = ld32_(g_mem, bp + 4);
        LOG("  #%d ret %08x (frame %08x)", i, ret, bp);
        uint32_t next = ld32_(g_mem, bp);
        if (next <= bp) break;
        bp = next;
    }
    void* frames[32];
    int n = backtrace(frames, 32);
    char** syms = backtrace_symbols(frames, n);
    for (int i = 0; i < n; i++) LOG("  host %s", syms[i]);
    free(syms);
    symbolize_guest(frames, n);
}

// When playing (not a headless test), tell the user the game died and where the log is. The alert
// runs in a separate osascript process so it works from any thread and outlives us.
extern bool g_headless;
extern char** environ;
void crash_alert(const char* why) {
    if (g_headless) return;
    std::string msg = std::string("The recompiled game hit a fatal error:\n\n") + why +
                      "\n\nDetails are in ~/Library/Application Support/DeadpoolRecomp/runtime.log";
    const char* args[] = {"/usr/bin/osascript", "-e", "on run argv",
                          "-e", "display alert \"Deadpool closed unexpectedly\" message (item 1 of argv) as critical",
                          "-e", "end run", msg.c_str(), nullptr};
    pid_t pid;
    posix_spawn(&pid, args[0], nullptr, nullptr, (char* const*)args, environ);
}

extern "C" void rt_trap(Ctx* c, uint32_t addr, const char* why) {
    LOG("FATAL: %s", why);
    dump_state(c, addr);
    fflush(stderr);
    crash_alert(why);
    _exit(3);
}

extern "C" void rt_unimplemented(Ctx* c, const char* dll, const char* name) {
    char buf[256];
    snprintf(buf, sizeof buf, "unimplemented import %s!%s", dll, name);
    rt_trap(c, ld32_(g_mem, c->esp), buf);
}

extern "C" void rt_bad_switch(Ctx* c, uint32_t addr, uint32_t target) {
    char buf[128];
    snprintf(buf, sizeof buf, "switch at %08x jumped to unknown case %08x", addr, target);
    rt_trap(c, addr, buf);
}

extern "C" void rt_int(Ctx* c, uint32_t addr, uint32_t vec) {
    if (vec == 3) {
        // EXCEPTION_BREAKPOINT through the guest's SEH chain (games use this to read their CONTEXT).
        seh::Result r = seh::dispatch(c, 0x80000003u, addr, addr + 1);
        if (r == seh::Result::Unhandled) LOG("int3 at %08x unhandled - continuing", addr);
        else if (r == seh::Result::ResumeElsewhere) rt_trap(c, addr, "SEH handler resumed at an unsupported address");
        return;
    }
    if (vec == 0x2C) {  // assertion failure interrupt
        rt_trap(c, addr, "int 2c (assertion)");
    }
    char buf[64];
    snprintf(buf, sizeof buf, "int %x", vec);
    rt_trap(c, addr, buf);
}

// A plausible Intel CPU: SSE..SSE3 present, no AVX (the game's code paths predate it).
extern "C" void rt_cpuid(Ctx* c) {
    uint32_t leaf = c->eax;
    switch (leaf) {
        case 0:
            c->eax = 0xB;
            c->ebx = 0x756E6547;  // "GenuineIntel"
            c->edx = 0x49656E69;
            c->ecx = 0x6C65746E;
            break;
        case 1:
            c->eax = 0x000206A7;  // Sandy Bridge family/model/stepping
            c->ebx = 0x00100800;  // 16 logical processors, clflush 64 bytes
            c->ecx = 0x00000201 | (1u << 19) | (1u << 20) | (1u << 23);  // SSE3, SSSE3, SSE4.1, SSE4.2, POPCNT
            c->edx = 0x178BFBFF & ~(1u << 28);  // FPU..SSE2, no HTT
            break;
        case 0x80000000:
            c->eax = 0x80000004;
            c->ebx = c->ecx = c->edx = 0;
            break;
        case 0x80000001:
            c->eax = 0;
            c->ebx = 0;
            c->ecx = 1;
            c->edx = 0x28100800;
            break;
        case 0x80000002:
        case 0x80000003:
        case 0x80000004: {
            static const char brand[48] = "Apple Silicon (DeadpoolRecomp)";
            const uint32_t* b = (const uint32_t*)brand + (leaf - 0x80000002) * 4;
            c->eax = b[0];
            c->ebx = b[1];
            c->ecx = b[2];
            c->edx = b[3];
            break;
        }
        default:
            c->eax = c->ebx = c->ecx = c->edx = 0;
    }
}

extern "C" uint64_t rt_rdtsc(void) {
    // A ~3 GHz-ish counter derived from the monotonic clock.
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    uint64_t ns = mach_absolute_time() * tb.numer / tb.denom;
    return ns * 3;
}

// 80-bit extended <-> double
extern "C" double rt_ld80(uint8_t* M, uint32_t a) {
    uint64_t mant;
    uint16_t se;
    memcpy(&mant, M + a, 8);
    memcpy(&se, M + a + 8, 2);
    int sign = se >> 15;
    int exp = se & 0x7FFF;
    double v;
    if (exp == 0 && mant == 0) v = 0.0;
    else if (exp == 0x7FFF) v = (mant << 1) ? NAN : INFINITY;
    else v = ldexp((double)mant, exp - 16383 - 63);
    return sign ? -v : v;
}

extern "C" void rt_st80(uint8_t* M, uint32_t a, double v) {
    uint16_t se = signbit(v) ? 0x8000 : 0;
    uint64_t mant = 0;
    double av = fabs(v);
    if (av == 0) {
    } else if (isinf(av)) {
        se |= 0x7FFF;
        mant = 0x8000000000000000ull;
    } else if (isnan(av)) {
        se |= 0x7FFF;
        mant = 0xC000000000000000ull;
    } else {
        int e;
        double f = frexp(av, &e);  // av = f * 2^e, f in [0.5, 1)
        mant = (uint64_t)ldexp(f, 64);
        se |= (uint16_t)(e - 1 + 16383);
    }
    memcpy(M + a, &mant, 8);
    memcpy(M + a + 8, &se, 2);
}

// 28-byte protected-mode FPU environment (only the fields code actually inspects).
extern "C" void rt_fnstenv(Ctx* c, uint32_t a) {
    memset(g_mem + a, 0, 28);
    st32_(g_mem, a + 0, c->fcw);
    st32_(g_mem, a + 4, fnstsw(c));
    st32_(g_mem, a + 8, 0);  // tag word: all valid (approximation)
}
extern "C" void rt_fldenv(Ctx* c, uint32_t a) {
    c->fcw = (uint16_t)ld32_(g_mem, a);
    uint16_t sw = (uint16_t)ld32_(g_mem, a + 4);
    c->fsw = sw & ~0x3800;
    c->ftop = (sw >> 11) & 7;
}
extern "C" void rt_fnsave(Ctx* c, uint32_t a) {
    rt_fnstenv(c, a);
    for (int i = 0; i < 8; i++) rt_st80(g_mem, a + 28 + 10 * i, FST(i));
    c->fcw = 0x37F;
    c->fsw = 0;
    c->ftop = 0;
}
extern "C" void rt_frstor(Ctx* c, uint32_t a) {
    rt_fldenv(c, a);
    for (int i = 0; i < 8; i++) FST(i) = rt_ld80(g_mem, a + 28 + 10 * i);
}

std::string g_trace_filter;  // comma-separated DLL stems; empty = everything
uint32_t g_trace_lo = 0, g_trace_hi = 0xFFFFFFFFu;  // only calls returning into [lo, hi)
void hle_trace(Ctx* c, const char* dll, const char* name) {
    uint32_t ra = ld32_(g_mem, c->esp);
    if (ra < g_trace_lo || ra >= g_trace_hi) return;
    if (!g_trace_filter.empty()) {
        std::string key = std::string(",") + dll + ",";
        if (("," + g_trace_filter + ",").find(key) == std::string::npos) return;
    }
    uint32_t sp = c->esp;
    LOG("-> %s!%s(%08x, %08x, %08x, %08x) from %08x", dll, name, ld32_(g_mem, sp + 4), ld32_(g_mem, sp + 8),
        ld32_(g_mem, sp + 12), ld32_(g_mem, sp + 16), ld32_(g_mem, sp));
}

// COM method calls (host-implemented interfaces), traced when the filter is empty or has "com".
void com_trace(Ctx* c, const char* name) {
    if (!g_trace_filter.empty() && ("," + g_trace_filter + ",").find(",com,") == std::string::npos) return;
    uint32_t sp = c->esp;
    LOG("-> %s(%08x, %08x, %08x, %08x, %08x) from %08x", name, ld32_(g_mem, sp + 4), ld32_(g_mem, sp + 8),
        ld32_(g_mem, sp + 12), ld32_(g_mem, sp + 16), ld32_(g_mem, sp + 20), ld32_(g_mem, sp));
}

// --trace-frames A-B: HLE/COM tracing is switched on only while the frame counter is in [A, B).
uint64_t g_trace_frame_lo = 0, g_trace_frame_hi = 0;
void trace_frame_tick(uint64_t frame) {
    if (!g_trace_frame_hi) return;
    if (frame == g_trace_frame_lo) g_log_level = 2;
    if (frame == g_trace_frame_hi) g_log_level = 1;
}

extern "C" void rt_probe(Ctx* c, uint32_t addr) {
    auto mem32 = [](uint32_t a) -> uint32_t { return a >= 0x10000 ? ld32_(g_mem, a) : 0xBAD0BAD0u; };
    LOG("probe %08x: eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x esi=%08x edi=%08x [esp]=%08x %08x %08x",
        addr, c->eax, c->ecx, c->edx, c->ebx, c->esp, c->ebp, c->esi, c->edi, mem32(c->esp), mem32(c->esp + 4),
        mem32(c->esp + 8));
    if (c->ecx >= 0x10000) {
        LOG("   [ecx+0..3c] %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x",
            mem32(c->ecx), mem32(c->ecx + 4), mem32(c->ecx + 8), mem32(c->ecx + 12), mem32(c->ecx + 16),
            mem32(c->ecx + 20), mem32(c->ecx + 24), mem32(c->ecx + 28), mem32(c->ecx + 32), mem32(c->ecx + 36),
            mem32(c->ecx + 40), mem32(c->ecx + 44), mem32(c->ecx + 48), mem32(c->ecx + 52), mem32(c->ecx + 56),
            mem32(c->ecx + 60));
    }
}

// ---- hitch diagnostics (--hitch-log) --------------------------------------------------------
int g_hitch_ms = 0;
uint64_t hitch_now_ns() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

void hitch_call_done(uint64_t t0, const char* dll, const char* name) {
    double ms = (double)(hitch_now_ns() - t0) / 1e6;
    if (ms >= 15) {
        Thread* t = threads::current();
        LOG("hitch: slow call %s!%s %.1f ms (thread %x)", dll, name, ms, t ? t->tid : 0);
    }
}

// Per-thread time inside COM methods (the D3D9 device), by category, for frame breakdowns.
thread_local double t_com_ms[HITCH_COM_CATEGORIES];
static int com_category(const char* n) {
    if (strstr(n, "Draw")) return 0;
    if (strstr(n, "Create")) return 1;
    if (strstr(n, "Lock") || strstr(n, "Update") || strstr(n, "StretchRect") || strstr(n, "GetRenderTargetData")) return 2;
    if (strstr(n, "Query")) return 3;
    if (strstr(n, "::Present")) return 4;
    return 5;
}
void hitch_com_call(Ctx* c, GuestFn fn, const char* name) {
    static thread_local std::unordered_map<const char*, int> categories;
    auto cat = categories.find(name);
    if (cat == categories.end()) cat = categories.emplace(name, com_category(name)).first;
    uint64_t t0 = hitch_now_ns();
    fn(c);
    double ms = (double)(hitch_now_ns() - t0) / 1e6;
    t_com_ms[cat->second] += ms;
    if (ms >= 15 && !strstr(name, "::Present")) {
        Thread* t = threads::current();
        LOG("hitch: slow call %s %.1f ms (thread %x)", name, ms, t ? t->tid : 0);
    }
}
void hitch_take_com(double out[HITCH_COM_CATEGORIES]) {
    for (int i = 0; i < HITCH_COM_CATEGORIES; i++) {
        out[i] = t_com_ms[i];
        t_com_ms[i] = 0;
    }
}
