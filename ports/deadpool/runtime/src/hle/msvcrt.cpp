// msvcr100.dll / msvcr90.dll: the C runtime, implemented on the host over guest memory.
// Both DLL versions share implementations (CRT(name) registers the function under both).
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>
#include <wctype.h>

#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "guest_fmt.h"
#include "hle.h"
#include "loader.h"
#include "strconv.h"

#define CRT(name)                                         \
    static void crt_##name(Ctx* c);                       \
    HLE(msvcr100, name) { crt_##name(c); }                \
    HLE(msvcr90, name) { crt_##name(c); }                 \
    static void crt_##name(Ctx* __restrict c)

namespace {

uint32_t heap() { return mem::process_heap(); }
const char* S(uint32_t a) { return (const char*)g_mem + a; }
char* SW(uint32_t a) { return (char*)g_mem + a; }

std::vector<uint16_t> wstr(uint32_t a, int max = -1) {
    std::vector<uint16_t> out;
    for (int i = 0; max < 0 || i < max; i++) {
        uint16_t ch = G16(a + 2 * i);
        if (!ch) break;
        out.push_back(ch);
    }
    return out;
}
uint32_t wlen(uint32_t a) {
    uint32_t n = 0;
    while (G16(a + 2 * n)) n++;
    return n;
}
double arg_f64(Ctx* c, int slot) {
    double v;
    memcpy(&v, g_mem + c->esp + 4 + 4 * slot, 8);
    return v;
}

// Per-thread errno and CRT globals.
std::mutex g_lock;
std::unordered_map<uint32_t, uint32_t> g_errno;  // tid -> guest int*
uint32_t errno_ptr() {
    std::lock_guard<std::mutex> l(g_lock);
    uint32_t tid = threads::current()->tid;
    auto it = g_errno.find(tid);
    if (it != g_errno.end()) return it->second;
    uint32_t p = mem::galloc(4);
    g_errno[tid] = p;
    return p;
}
void set_errno(uint32_t e) { G32(errno_ptr()) = e; }

std::recursive_mutex g_crt_locks[64];
uint32_t g_rand_seed = 1;
uint32_t g_iob = 0;  // 3 FILE structs for stdin/stdout/stderr
uint32_t g_lconv = 0;
uint32_t g_invalid_param_handler = 0, g_purecall_handler = 0;

// FILE emulation: guest FILE (32 bytes) <-> host FILE*.
std::map<uint32_t, FILE*> g_files;
FILE* host_file(uint32_t gf) {
    if (g_iob && gf >= g_iob && gf < g_iob + 96) {
        uint32_t i = (gf - g_iob) / 32;
        return i == 0 ? stdin : stderr;
    }
    std::lock_guard<std::mutex> l(g_lock);
    auto it = g_files.find(gf);
    return it == g_files.end() ? nullptr : it->second;
}
uint32_t open_guest_file(const std::string& win, const std::string& mode) {
    bool create = mode.find('w') != std::string::npos || mode.find('a') != std::string::npos;
    std::string host = vfs::to_host(win, create);
    if (host.empty()) {
        set_errno(2);
        return 0;
    }
    std::string m;
    for (char ch : mode)
        if (ch != 't' && ch != 'c' && ch != 'n' && ch != 'S' && ch != 'R' && ch != 'T' && ch != 'D' && ch != ',')
            m += ch;
        else if (ch == ',')
            break;
    FILE* f = fopen(host.c_str(), m.c_str());
    if (!f) {
        set_errno(2);
        return 0;
    }
    uint32_t gf = mem::galloc(32);
    std::lock_guard<std::mutex> l(g_lock);
    g_files[gf] = f;
    G32(gf + 16) = (uint32_t)fileno(f);  // _file
    return gf;
}

}  // namespace

// ---- startup / exit ------------------------------------------------------------------------
void hle_process_init(Ctx* c) {
    // Imported data symbols.
    uint32_t vars = mem::galloc(64);
    std::string cl = "\"" + vfs::game_root_win() + "\\Binaries\\DP.exe\"";
    uint32_t acmd = mem::gstrdup(cl.c_str());
    G32(vars + 0) = acmd;  // _acmdln points at the narrow command line
    G32(vars + 4) = 0;     // _commode
    G32(vars + 8) = 0;     // _fmode
    G32(vars + 12) = 0;    // _adjust_fdiv
    float inf = INFINITY;
    memcpy(g_mem + vars + 16, &inf, 4);  // msvcp100 _FInf (a _Dconst; float view)
    loader::register_data_import("msvcr100.dll", "_acmdln", vars + 0);
    loader::register_data_import("msvcr100.dll", "_commode", vars + 4);
    loader::register_data_import("msvcr100.dll", "_fmode", vars + 8);
    loader::register_data_import("msvcr90.dll", "_adjust_fdiv", vars + 12);
    loader::register_data_import("msvcp100.dll", "_FInf", vars + 16);
    g_iob = mem::galloc(96);
    for (int i = 0; i < 3; i++) G32(g_iob + 32 * i + 16) = (uint32_t)i;
    (void)c;
}

CRT(__set_app_type) { RET_CDECL(0); }
CRT(__setusermatherr) { RET_CDECL(0); }
CRT(_configthreadlocale) { RET_CDECL(0); }
CRT(_crt_debugger_hook) { RET_CDECL(0); }
CRT(__getmainargs) {
    // (int* argc, char*** argv, char*** env, int doWildCard, _startupinfo*)
    static uint32_t argv = 0, envp = 0;
    if (!argv) {
        argv = mem::galloc(16);
        G32(argv) = mem::gstrdup("DP.exe");
        G32(argv + 4) = 0;
        envp = mem::galloc(8);
    }
    G32(ARG(0)) = 1;
    G32(ARG(1)) = argv;
    G32(ARG(2)) = envp;
    RET_CDECL(0);
}
CRT(_initterm) {
    for (uint32_t p = ARG(0); p < ARG(1); p += 4) {
        uint32_t fn = G32(p);
        if (fn) call_guest(c, fn, {}, CallConv::Cdecl);
    }
    RET_CDECL(0);
}
CRT(_initterm_e) {
    for (uint32_t p = ARG(0); p < ARG(1); p += 4) {
        uint32_t fn = G32(p);
        if (fn) {
            uint32_t r = call_guest(c, fn, {}, CallConv::Cdecl);
            if (r) RET_CDECL(r);
        }
    }
    RET_CDECL(0);
}
CRT(_onexit) { RET_CDECL(ARG(0)); }
CRT(__dllonexit) { RET_CDECL(ARG(0)); }
CRT(_cexit) { RET_CDECL(0); }
CRT(exit) {
    LOG("exit(%d)", (int32_t)ARG(0));
    fflush(nullptr);
    _exit((int)ARG(0));
}
CRT(_exit) {
    fflush(nullptr);
    _exit((int)ARG(0));
}
CRT(_amsg_exit) {
    LOG("_amsg_exit(%u)", ARG(0));
    _exit(255);
}
CRT(_lock) {
    g_crt_locks[ARG(0) & 63].lock();
    RET_CDECL(0);
}
CRT(_unlock) {
    g_crt_locks[ARG(0) & 63].unlock();
    RET_CDECL(0);
}
CRT(_set_invalid_parameter_handler) {
    uint32_t old = g_invalid_param_handler;
    g_invalid_param_handler = ARG(0);
    RET_CDECL(old);
}
CRT(_set_purecall_handler) {
    uint32_t old = g_purecall_handler;
    g_purecall_handler = ARG(0);
    RET_CDECL(old);
}
CRT(_purecall) { rt_trap(c, ld32_(g_mem, c->esp), "pure virtual function call"); }
CRT(_invoke_watson) { rt_trap(c, ld32_(g_mem, c->esp), "_invoke_watson (invalid parameter)"); }
CRT(_XcptFilter) { RET_CDECL(0); }
CRT(__CppXcptFilter) { RET_CDECL(0); }
CRT(_except_handler4_common) { rt_trap(c, ld32_(g_mem, c->esp), "_except_handler4_common (SEH dispatch)"); }
CRT(__CxxFrameHandler3) { rt_trap(c, ld32_(g_mem, c->esp), "__CxxFrameHandler3 (C++ EH dispatch)"); }
CRT(_CxxThrowException) {
    // (pExceptionObject, pThrowInfo): report the thrown type for diagnosis.
    uint32_t ti = ARG(1);
    std::string type = "?";
    if (ti) {
        uint32_t cta = G32(ti + 12);
        if (cta && G32(cta) > 0) {
            uint32_t ct = G32(cta + 4);
            uint32_t td = G32(ct + 4);
            if (td) type = GSTR(td + 8);
        }
    }
    char buf[256];
    snprintf(buf, sizeof buf, "C++ exception thrown: %s", type.c_str());
    rt_trap(c, ld32_(g_mem, c->esp), buf);
}
HLE_NAMED(msvcr100, _terminate__YAXXZ, "?terminate@@YAXXZ") { rt_trap(c, 0, "terminate()"); }
HLE_NAMED(msvcr90, _terminate__YAXXZ, "?terminate@@YAXXZ") { rt_trap(c, 0, "terminate()"); }
HLE_NAMED(msvcr100, __type_info_dtor_internal_method_type_info__QAEXXZ,
          "?_type_info_dtor_internal_method@type_info@@QAEXXZ") { c->esp += 4; }
HLE_NAMED(msvcr90, __type_info_dtor_internal_method_type_info__QAEXXZ,
          "?_type_info_dtor_internal_method@type_info@@QAEXXZ") { c->esp += 4; }
HLE_NAMED(msvcr90, __name_internal_method_type_info__QBEPBDPAU__type_info_node___Z,
          "?_name_internal_method@type_info@@QBEPBDPAU__type_info_node@@@Z") {
    c->eax = c->ecx + 8;  // decorated name inside the type_info
    c->esp += 8;          // thiscall: callee pops its one argument
}
CRT(__clean_type_info_names_internal) { RET_CDECL(0); }
CRT(_encode_pointer) { RET_CDECL(ARG(0)); }
CRT(_decode_pointer) { RET_CDECL(ARG(0)); }
CRT(_encoded_null) { RET_CDECL(0); }
CRT(_controlfp_s) {
    // (unsigned* currentControl, unsigned newControl, unsigned mask)
    static const uint32_t rc_map[4] = {0x000, 0x100, 0x200, 0x300};
    uint32_t mask = ARG(2), nw = ARG(1);
    uint32_t rc = (c->fcw >> 10) & 3;
    uint32_t cur = 0x9001F | rc_map[rc] | 0x10000;  // all masked, 53-bit
    if (mask & 0x300) {
        uint32_t want = (nw & 0x300) >> 8;
        c->fcw = (uint16_t)((c->fcw & ~0xC00) | (want << 10));
        c->mxcsr = (c->mxcsr & ~0x6000u) | (want << 13);
        cur = (cur & ~0x300u) | (nw & 0x300);
    }
    if (ARG(0)) G32(ARG(0)) = cur;
    RET_CDECL(0);
}
CRT(_errno) { RET_CDECL(errno_ptr()); }

// ---- memory ------------------------------------------------------------------------------
CRT(malloc) { RET_CDECL(mem::heap_alloc(heap(), ARG(0), false)); }
CRT(_malloc_crt) { RET_CDECL(mem::heap_alloc(heap(), ARG(0), false)); }
CRT(calloc) { RET_CDECL(mem::heap_alloc(heap(), ARG(0) * ARG(1), true)); }
CRT(realloc) {
    if (!ARG(1)) {
        mem::heap_free(heap(), ARG(0));
        RET_CDECL(0);
    }
    RET_CDECL(mem::heap_realloc(heap(), ARG(0), ARG(1), false));
}
CRT(_recalloc) { RET_CDECL(mem::heap_realloc(heap(), ARG(0), ARG(1) * ARG(2), true)); }
CRT(free) {
    mem::heap_free(heap(), ARG(0));
    RET_CDECL(0);
}
HLE_NAMED(msvcr90, __2_YAPAXI_Z, "??2@YAPAXI@Z") { RET_CDECL(mem::heap_alloc(heap(), ARG(0), false)); }
HLE_NAMED(msvcr90, ___U_YAPAXI_Z, "??_U@YAPAXI@Z") { RET_CDECL(mem::heap_alloc(heap(), ARG(0), false)); }
HLE_NAMED(msvcr90, __3_YAXPAX_Z, "??3@YAXPAX@Z") {
    mem::heap_free(heap(), ARG(0));
    RET_CDECL(0);
}
HLE_NAMED(msvcr90, ___V_YAXPAX_Z, "??_V@YAXPAX@Z") {
    mem::heap_free(heap(), ARG(0));
    RET_CDECL(0);
}
CRT(memcpy) {
    memmove(SW(ARG(0)), S(ARG(1)), ARG(2));
    RET_CDECL(ARG(0));
}
CRT(memmove) {
    memmove(SW(ARG(0)), S(ARG(1)), ARG(2));
    RET_CDECL(ARG(0));
}
CRT(memset) {
    memset(SW(ARG(0)), (int)ARG(1), ARG(2));
    RET_CDECL(ARG(0));
}
CRT(memcmp) { RET_CDECL((uint32_t)memcmp(S(ARG(0)), S(ARG(1)), ARG(2))); }
CRT(memchr) {
    const void* p = memchr(S(ARG(0)), (int)ARG(1), ARG(2));
    RET_CDECL(p ? mem::guest(p) : 0);
}

// ---- narrow strings --------------------------------------------------------------------
CRT(strlen) { RET_CDECL((uint32_t)strlen(S(ARG(0)))); }
CRT(strcmp) { RET_CDECL((uint32_t)strcmp(S(ARG(0)), S(ARG(1)))); }
CRT(strncmp) { RET_CDECL((uint32_t)strncmp(S(ARG(0)), S(ARG(1)), ARG(2))); }
CRT(_stricmp) { RET_CDECL((uint32_t)strcasecmp(S(ARG(0)), S(ARG(1)))); }
CRT(strcpy) {
    strcpy(SW(ARG(0)), S(ARG(1)));
    RET_CDECL(ARG(0));
}
CRT(strcat) {
    strcat(SW(ARG(0)), S(ARG(1)));
    RET_CDECL(ARG(0));
}
CRT(strncpy) {
    strncpy(SW(ARG(0)), S(ARG(1)), ARG(2));
    RET_CDECL(ARG(0));
}
CRT(strcpy_s) {
    if (!ARG(0) || !ARG(2)) {
        if (ARG(0) && ARG(1)) g_mem[ARG(0)] = 0, g_mem[ARG(0) + 1] = 0;
        RET_CDECL(22);  // EINVAL
    }
    // (dest, size, src)
    size_t n = strlen(S(ARG(2)));
    if (n + 1 > ARG(1)) {
        if (ARG(1)) g_mem[ARG(0)] = 0;
        RET_CDECL(34);  // ERANGE
    }
    memmove(SW(ARG(0)), S(ARG(2)), n + 1);
    RET_CDECL(0);
}
CRT(strncpy_s) {
    if (!ARG(0) || !ARG(2)) {
        if (ARG(0) && ARG(1)) g_mem[ARG(0)] = 0, g_mem[ARG(0) + 1] = 0;
        RET_CDECL(22);  // EINVAL
    }
    // (dest, size, src, count); count == _TRUNCATE (-1) truncates
    uint32_t cap = ARG(1), cnt = ARG(3);
    size_t n = strnlen(S(ARG(2)), cnt == 0xFFFFFFFFu ? cap - 1 : cnt);
    if (n >= cap) n = cap - 1;
    memmove(SW(ARG(0)), S(ARG(2)), n);
    g_mem[ARG(0) + n] = 0;
    RET_CDECL(0);
}
CRT(strncat_s) {
    if (!ARG(0) || !ARG(2)) {
        if (ARG(0) && ARG(1)) g_mem[ARG(0)] = 0, g_mem[ARG(0) + 1] = 0;
        RET_CDECL(22);  // EINVAL
    }
    uint32_t cap = ARG(1), cnt = ARG(3);
    size_t cur = strlen(S(ARG(0)));
    size_t n = strnlen(S(ARG(2)), cnt == 0xFFFFFFFFu ? cap : cnt);
    if (cur + n >= cap) n = cap - cur - 1;
    memmove(SW(ARG(0)) + cur, S(ARG(2)), n);
    g_mem[ARG(0) + cur + n] = 0;
    RET_CDECL(0);
}
CRT(strchr) {
    const char* p = strchr(S(ARG(0)), (int)ARG(1));
    RET_CDECL(p ? mem::guest(p) : 0);
}
CRT(strrchr) {
    const char* p = strrchr(S(ARG(0)), (int)ARG(1));
    RET_CDECL(p ? mem::guest(p) : 0);
}
CRT(strstr) {
    const char* p = strstr(S(ARG(0)), S(ARG(1)));
    RET_CDECL(p ? mem::guest(p) : 0);
}
CRT(strcspn) { RET_CDECL((uint32_t)strcspn(S(ARG(0)), S(ARG(1)))); }
CRT(strspn) { RET_CDECL((uint32_t)strspn(S(ARG(0)), S(ARG(1)))); }
CRT(atoi) { RET_CDECL((uint32_t)atoi(S(ARG(0)))); }
CRT(atof) { RET_CDECL_F(atof(S(ARG(0)))); }
CRT(strtol) {
    char* end;
    long v = strtol(S(ARG(0)), &end, (int)ARG(2));
    if (v > INT32_MAX) v = INT32_MAX;
    if (v < INT32_MIN) v = INT32_MIN;
    if (ARG(1)) G32(ARG(1)) = mem::guest(end);
    RET_CDECL((uint32_t)v);
}
CRT(strtoul) {
    char* end;
    unsigned long v = strtoul(S(ARG(0)), &end, (int)ARG(2));
    if (ARG(1)) G32(ARG(1)) = mem::guest(end);
    RET_CDECL((uint32_t)(v > UINT32_MAX ? UINT32_MAX : v));
}
CRT(_strtoui64) {
    char* end;
    unsigned long long v = strtoull(S(ARG(0)), &end, (int)ARG(2));
    if (ARG(1)) G32(ARG(1)) = mem::guest(end);
    RET_CDECL64(v);
}
CRT(strtod) {
    char* end;
    double v = strtod(S(ARG(0)), &end);
    if (ARG(1)) G32(ARG(1)) = mem::guest(end);
    RET_CDECL_F(v);
}
CRT(_itoa) {
    char buf[40];
    int radix = (int)ARG(2);
    int32_t v = (int32_t)ARG(0);
    if (radix == 10) snprintf(buf, sizeof buf, "%d", v);
    else if (radix == 16) snprintf(buf, sizeof buf, "%x", (uint32_t)v);
    else if (radix == 8) snprintf(buf, sizeof buf, "%o", (uint32_t)v);
    else {
        uint32_t u = (uint32_t)v;
        char tmp[40];
        int i = 0;
        do { tmp[i++] = "0123456789abcdefghijklmnopqrstuvwxyz"[u % radix]; u /= radix; } while (u);
        for (int k = 0; k < i; k++) buf[k] = tmp[i - 1 - k];
        buf[i] = 0;
    }
    strcpy(SW(ARG(1)), buf);
    RET_CDECL(ARG(1));
}
CRT(_itoa_s) {
    char buf[40];
    snprintf(buf, sizeof buf, ARG(3) == 16 ? "%x" : "%d", (int32_t)ARG(0));
    vfs::write_str(ARG(1), ARG(2), buf);
    RET_CDECL(0);
}
CRT(isdigit) { RET_CDECL(isdigit((int)(ARG(0) & 0xFF)) ? 4 : 0); }
CRT(isspace) { RET_CDECL(isspace((int)(ARG(0) & 0xFF)) ? 8 : 0); }
CRT(isxdigit) { RET_CDECL(isxdigit((int)(ARG(0) & 0xFF)) ? 0x80 : 0); }
CRT(iswpunct) { RET_CDECL(iswpunct((wint_t)(ARG(0) & 0xFFFF)) ? 0x10 : 0); }
CRT(_ismbblead) { RET_CDECL(0); }
CRT(abs) { RET_CDECL((uint32_t)abs((int32_t)ARG(0))); }

// ---- wide strings ----------------------------------------------------------------------
static int wcmp(const std::vector<uint16_t>& a, const std::vector<uint16_t>& b, bool icase, size_t n = SIZE_MAX) {
    for (size_t i = 0; i < n; i++) {
        uint16_t x = i < a.size() ? a[i] : 0, y = i < b.size() ? b[i] : 0;
        if (icase) {
            x = (uint16_t)towlower(x);
            y = (uint16_t)towlower(y);
        }
        if (x != y) return x < y ? -1 : 1;
        if (!x) return 0;
    }
    return 0;
}
CRT(_wcsicmp) { RET_CDECL((uint32_t)wcmp(wstr(ARG(0)), wstr(ARG(1)), true)); }
CRT(_wcsnicmp) { RET_CDECL((uint32_t)wcmp(wstr(ARG(0)), wstr(ARG(1)), true, ARG(2))); }
CRT(_wcsicoll) { RET_CDECL((uint32_t)wcmp(wstr(ARG(0)), wstr(ARG(1)), true)); }
CRT(wcscoll) { RET_CDECL((uint32_t)wcmp(wstr(ARG(0)), wstr(ARG(1)), false)); }
CRT(wcsncmp) { RET_CDECL((uint32_t)wcmp(wstr(ARG(0)), wstr(ARG(1)), false, ARG(2))); }
CRT(wcschr) {
    uint32_t s = ARG(0);
    uint16_t ch = (uint16_t)ARG(1);
    for (;; s += 2) {
        if (G16(s) == ch) RET_CDECL(s);
        if (!G16(s)) RET_CDECL(0);
    }
}
CRT(wcsrchr) {
    uint32_t s = ARG(0), last = 0;
    uint16_t ch = (uint16_t)ARG(1);
    for (;; s += 2) {
        if (G16(s) == ch) last = s;
        if (!G16(s)) break;
    }
    RET_CDECL(last);
}
CRT(wcsstr) {
    auto hay = wstr(ARG(0));
    auto needle = wstr(ARG(1));
    if (needle.empty()) RET_CDECL(ARG(0));
    for (size_t i = 0; i + needle.size() <= hay.size(); i++) {
        if (std::equal(needle.begin(), needle.end(), hay.begin() + (long)i)) RET_CDECL(ARG(0) + 2 * (uint32_t)i);
    }
    RET_CDECL(0);
}
CRT(wcscpy_s) {
    if (!ARG(0) || !ARG(2)) {
        if (ARG(0) && ARG(1)) g_mem[ARG(0)] = 0, g_mem[ARG(0) + 1] = 0;
        RET_CDECL(22);  // EINVAL
    }
    uint32_t n = wlen(ARG(2));
    if (n + 1 > ARG(1)) {
        if (ARG(1)) G16(ARG(0)) = 0;
        RET_CDECL(34);
    }
    memmove(SW(ARG(0)), S(ARG(2)), (n + 1) * 2);
    RET_CDECL(0);
}
CRT(wcsncpy_s) {
    if (!ARG(0) || !ARG(2)) {
        if (ARG(0) && ARG(1)) g_mem[ARG(0)] = 0, g_mem[ARG(0) + 1] = 0;
        RET_CDECL(22);  // EINVAL
    }
    uint32_t cap = ARG(1), cnt = ARG(3);
    uint32_t n = wlen(ARG(2));
    uint32_t lim = cnt == 0xFFFFFFFFu ? cap - 1 : cnt;
    if (n > lim) n = lim;
    if (n >= cap) n = cap - 1;
    memmove(SW(ARG(0)), S(ARG(2)), n * 2);
    G16(ARG(0) + 2 * n) = 0;
    RET_CDECL(0);
}
CRT(wcscat_s) {
    if (!ARG(0) || !ARG(2)) {
        if (ARG(0) && ARG(1)) g_mem[ARG(0)] = 0, g_mem[ARG(0) + 1] = 0;
        RET_CDECL(22);  // EINVAL
    }
    uint32_t cur = wlen(ARG(0)), n = wlen(ARG(2));
    if (cur + n + 1 > ARG(1)) RET_CDECL(34);
    memmove(SW(ARG(0) + 2 * cur), S(ARG(2)), (n + 1) * 2);
    RET_CDECL(0);
}
CRT(wcstombs) {
    std::string s = strconv::w_to_mb(wstr(ARG(1)), 1252);
    if (!ARG(0)) RET_CDECL((uint32_t)s.size());
    size_t n = std::min<size_t>(s.size(), ARG(2));
    memcpy(SW(ARG(0)), s.data(), n);
    if (n < ARG(2)) g_mem[ARG(0) + n] = 0;
    RET_CDECL((uint32_t)n);
}
static std::string wide_utf8(uint32_t a) { return strconv::w_to_utf8(wstr(a)); }
CRT(_wtoi) { RET_CDECL((uint32_t)atoi(wide_utf8(ARG(0)).c_str())); }
CRT(_wtof) { RET_CDECL_F(atof(wide_utf8(ARG(0)).c_str())); }
CRT(wcstod) {
    std::string s = wide_utf8(ARG(0));
    char* end;
    double v = strtod(s.c_str(), &end);
    if (ARG(1)) G32(ARG(1)) = ARG(0) + 2 * (uint32_t)(end - s.c_str());
    RET_CDECL_F(v);
}
CRT(wcstoul) {
    std::string s = wide_utf8(ARG(0));
    char* end;
    unsigned long v = strtoul(s.c_str(), &end, (int)ARG(2));
    if (ARG(1)) G32(ARG(1)) = ARG(0) + 2 * (uint32_t)(end - s.c_str());
    RET_CDECL((uint32_t)v);
}

// ---- formatted I/O ---------------------------------------------------------------------
static uint32_t put_narrow(uint32_t buf, uint32_t cap, const std::string& utf8, bool truncate_ok, bool* trunc) {
    std::string s = strconv::w_to_mb(strconv::mb_to_w(utf8, 65001), 1252);
    *trunc = false;
    if (s.size() + 1 > cap) {
        *trunc = true;
        if (!truncate_ok || !cap) return 0;
        memcpy(g_mem + buf, s.data(), cap - 1);
        g_mem[buf + cap - 1] = 0;
        return cap - 1;
    }
    memcpy(g_mem + buf, s.data(), s.size() + 1);
    return (uint32_t)s.size();
}
static uint32_t put_wide(uint32_t buf, uint32_t cap, const std::string& utf8, bool truncate_ok, bool* trunc) {
    auto w = strconv::mb_to_w(utf8, 65001);
    *trunc = false;
    if (w.size() + 1 > cap) {
        *trunc = true;
        if (!truncate_ok || !cap) return 0;
        w.resize(cap - 1);
    }
    for (size_t i = 0; i < w.size(); i++) G16(buf + 2 * (uint32_t)i) = w[i];
    G16(buf + 2 * (uint32_t)w.size()) = 0;
    return (uint32_t)w.size();
}
CRT(sprintf) {
    bool t;
    RET_CDECL(put_narrow(ARG(0), 0x7FFFFFFF, gfmt::format(ARG(1), c->esp + 12, false), false, &t));
}
CRT(vsprintf) {
    bool t;
    RET_CDECL(put_narrow(ARG(0), 0x7FFFFFFF, gfmt::format(ARG(1), ARG(2), false), false, &t));
}
CRT(vsprintf_s) {
    bool t;
    uint32_t n = put_narrow(ARG(0), ARG(1), gfmt::format(ARG(2), ARG(3), false), false, &t);
    RET_CDECL(t ? 0xFFFFFFFFu : n);
}
CRT(_vsnprintf) {
    bool t;
    uint32_t n = put_narrow(ARG(0), ARG(1) + 1, gfmt::format(ARG(2), ARG(3), false), true, &t);
    RET_CDECL(t ? 0xFFFFFFFFu : n);
}
CRT(_vsnprintf_s) {
    // (buffer, sizeOfBuffer, count, format, argptr)
    bool t;
    uint32_t cap = ARG(1);
    if (ARG(2) != 0xFFFFFFFFu && ARG(2) + 1 < cap) cap = ARG(2) + 1;
    uint32_t n = put_narrow(ARG(0), cap, gfmt::format(ARG(3), ARG(4), false), true, &t);
    RET_CDECL(t ? 0xFFFFFFFFu : n);
}
CRT(_snwprintf) {
    bool t;
    uint32_t n = put_wide(ARG(0), ARG(1) + 1, gfmt::format(ARG(2), c->esp + 16, true), true, &t);
    RET_CDECL(t ? 0xFFFFFFFFu : n);
}
CRT(vswprintf_s) {
    bool t;
    uint32_t n = put_wide(ARG(0), ARG(1), gfmt::format(ARG(2), ARG(3), true), false, &t);
    RET_CDECL(t ? 0xFFFFFFFFu : n);
}
CRT(_vsnwprintf_s) {
    bool t;
    uint32_t cap = ARG(1);
    if (ARG(2) != 0xFFFFFFFFu && ARG(2) + 1 < cap) cap = ARG(2) + 1;
    uint32_t n = put_wide(ARG(0), cap, gfmt::format(ARG(3), ARG(4), true), true, &t);
    RET_CDECL(t ? 0xFFFFFFFFu : n);
}
CRT(printf) {
    std::string s = gfmt::format(ARG(0), c->esp + 8, false);
    fputs(s.c_str(), stderr);
    RET_CDECL((uint32_t)s.size());
}
CRT(fprintf) {
    std::string s = gfmt::format(ARG(1), c->esp + 12, false);
    FILE* f = host_file(ARG(0));
    if (f) fputs(s.c_str(), f);
    RET_CDECL((uint32_t)s.size());
}
CRT(putchar) {
    fputc((int)ARG(0), stderr);
    RET_CDECL(ARG(0));
}
CRT(sscanf) { RET_CDECL((uint32_t)gfmt::scan(S(ARG(0)), ARG(1), c->esp + 12, false, false)); }
CRT(swscanf_s) {
    RET_CDECL((uint32_t)gfmt::scan(wide_utf8(ARG(0)), ARG(1), c->esp + 12, true, true));
}

// ---- files -----------------------------------------------------------------------------
CRT(__iob_func) { RET_CDECL(g_iob); }
CRT(fopen) { RET_CDECL(open_guest_file(GSTR(ARG(0)), GSTR(ARG(1)))); }
CRT(fopen_s) {
    uint32_t f = open_guest_file(GSTR(ARG(1)), GSTR(ARG(2)));
    G32(ARG(0)) = f;
    RET_CDECL(f ? 0 : 2);
}
CRT(_wfopen_s) {
    uint32_t f = open_guest_file(GWSTR(ARG(1)), GWSTR(ARG(2)));
    G32(ARG(0)) = f;
    RET_CDECL(f ? 0 : 2);
}
CRT(fclose) {
    FILE* f = host_file(ARG(0));
    if (!f) RET_CDECL(0xFFFFFFFFu);
    if (f != stdin && f != stderr && f != stdout) {
        fclose(f);
        std::lock_guard<std::mutex> l(g_lock);
        g_files.erase(ARG(0));
        mem::gfree(ARG(0));
    }
    RET_CDECL(0);
}
CRT(fread) {
    FILE* f = host_file(ARG(3));
    RET_CDECL(f ? (uint32_t)fread(SW(ARG(0)), ARG(1), ARG(2), f) : 0);
}
CRT(fwrite) {
    FILE* f = host_file(ARG(3));
    RET_CDECL(f ? (uint32_t)fwrite(S(ARG(0)), ARG(1), ARG(2), f) : 0);
}
CRT(fseek) {
    FILE* f = host_file(ARG(0));
    RET_CDECL(f ? (uint32_t)fseek(f, (int32_t)ARG(1), (int)ARG(2)) : 0xFFFFFFFFu);
}
CRT(ftell) {
    FILE* f = host_file(ARG(0));
    RET_CDECL(f ? (uint32_t)ftell(f) : 0xFFFFFFFFu);
}
CRT(fflush) {
    FILE* f = ARG(0) ? host_file(ARG(0)) : nullptr;
    fflush(f);
    RET_CDECL(0);
}
CRT(feof) {
    FILE* f = host_file(ARG(0));
    RET_CDECL(f && feof(f) ? 1 : 0);
}
CRT(ferror) {
    FILE* f = host_file(ARG(0));
    RET_CDECL(f && ferror(f) ? 1 : 0);
}
CRT(rewind) {
    if (FILE* f = host_file(ARG(0))) rewind(f);
    RET_CDECL(0);
}
CRT(_fileno) { RET_CDECL(G32(ARG(0) + 16)); }
CRT(_setmode) { RET_CDECL(0x8000); }

// ---- stat / time -----------------------------------------------------------------------
static bool stat_win(const std::string& win, struct stat* st) {
    std::string h = vfs::to_host(win);
    return !h.empty() && stat(h.c_str(), st) == 0;
}
static void put_stat(uint32_t o, const struct stat& st, bool size64) {
    memset(g_mem + o, 0, size64 ? 56 : 48);
    uint16_t mode = (S_ISDIR(st.st_mode) ? 0x4000 : 0x8000) | 0x100 | ((st.st_mode & S_IWUSR) ? 0x80 : 0);
    G16(o + 6) = mode;
    G16(o + 8) = 1;
    if (size64) {
        int64_t sz = st.st_size, at = st.st_atime, mt = st.st_mtime, ct = st.st_ctime;
        memcpy(g_mem + o + 24, &sz, 8);
        memcpy(g_mem + o + 32, &at, 8);
        memcpy(g_mem + o + 40, &mt, 8);
        memcpy(g_mem + o + 48, &ct, 8);
    } else {
        G32(o + 20) = (uint32_t)st.st_size;
        int64_t at = st.st_atime, mt = st.st_mtime, ct = st.st_ctime;
        memcpy(g_mem + o + 24, &at, 8);
        memcpy(g_mem + o + 32, &mt, 8);
        memcpy(g_mem + o + 40, &ct, 8);
    }
}
CRT(_stat64i32) {
    struct stat st;
    if (!stat_win(GSTR(ARG(0)), &st)) {
        set_errno(2);
        RET_CDECL(0xFFFFFFFFu);
    }
    put_stat(ARG(1), st, false);
    RET_CDECL(0);
}
CRT(_wstat64i32) {
    struct stat st;
    if (!stat_win(GWSTR(ARG(0)), &st)) {
        set_errno(2);
        RET_CDECL(0xFFFFFFFFu);
    }
    put_stat(ARG(1), st, false);
    RET_CDECL(0);
}
CRT(_wstat64) {
    struct stat st;
    if (!stat_win(GWSTR(ARG(0)), &st)) {
        set_errno(2);
        RET_CDECL(0xFFFFFFFFu);
    }
    put_stat(ARG(1), st, true);
    RET_CDECL(0);
}
CRT(_fstat64i32) {
    struct stat st;
    if (fstat((int)ARG(0), &st) != 0) RET_CDECL(0xFFFFFFFFu);
    put_stat(ARG(1), st, false);
    RET_CDECL(0);
}
CRT(_time64) {
    int64_t t = time(nullptr);
    if (ARG(0)) memcpy(g_mem + ARG(0), &t, 8);
    RET_CDECL64((uint64_t)t);
}
static void ftime64(uint32_t o) {
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    int64_t t = tv.tv_sec;
    memcpy(g_mem + o, &t, 8);
    G16(o + 8) = (uint16_t)(tv.tv_usec / 1000);
    G16(o + 10) = 0;
    G16(o + 12) = 0;
}
CRT(_ftime64) {
    ftime64(ARG(0));
    RET_CDECL(0);
}
CRT(_ftime64_s) {
    ftime64(ARG(0));
    RET_CDECL(0);
}
CRT(_difftime64) {
    int64_t a, b;
    memcpy(&a, g_mem + c->esp + 4, 8);
    memcpy(&b, g_mem + c->esp + 12, 8);
    RET_CDECL_F((double)(a - b));
}
CRT(_gmtime64_s) {
    int64_t t;
    memcpy(&t, g_mem + ARG(1), 8);
    time_t tt = (time_t)t;
    struct tm r;
    gmtime_r(&tt, &r);
    int32_t v[9] = {r.tm_sec, r.tm_min, r.tm_hour, r.tm_mday, r.tm_mon, r.tm_year, r.tm_wday, r.tm_yday, r.tm_isdst};
    memcpy(g_mem + ARG(0), v, 36);
    RET_CDECL(0);
}
CRT(_wstrdate_s) {
    time_t t = time(nullptr);
    struct tm r;
    localtime_r(&t, &r);
    char buf[16];
    strftime(buf, sizeof buf, "%m/%d/%y", &r);
    vfs::write_wstr(ARG(0), ARG(1), buf);
    RET_CDECL(0);
}
CRT(_wstrtime_s) {
    time_t t = time(nullptr);
    struct tm r;
    localtime_r(&t, &r);
    char buf[16];
    strftime(buf, sizeof buf, "%H:%M:%S", &r);
    vfs::write_wstr(ARG(0), ARG(1), buf);
    RET_CDECL(0);
}
CRT(_utime64) { RET_CDECL(0); }
CRT(_wutime64) { RET_CDECL(0); }

// ---- math ----------------------------------------------------------------------------
// _CI* helpers take their operands on the x87 stack (ST0, ST1) and return in ST0.
#define CI1(name, expr)                \
    CRT(name) {                        \
        double x = FST(0);             \
        FST(0) = (expr);               \
        c->esp += 4;                   \
    }
#define CI2(name, expr)                \
    CRT(name) {                        \
        double y = FST(0);             \
        fpop(c);                       \
        double x = FST(0);             \
        FST(0) = (expr);               \
        c->esp += 4;                   \
    }
CI1(_CIsin, sin(x))
CI1(_CIcos, cos(x))
CI1(_CItan, tan(x))
CI1(_CIasin, asin(x))
CI1(_CIacos, acos(x))
CI1(_CIatan, atan(x))
CI1(_CIexp, exp(x))
CI1(_CIlog, log(x))
CI1(_CIsqrt, sqrt(x))
CI2(_CIpow, pow(x, y))
CI2(_CIatan2, atan2(x, y))
CI2(_CIfmod, fmod(x, y))
#define M1(name, fn) CRT(name) { RET_CDECL_F(fn(arg_f64(c, 0))); }
M1(ceil, ceil)
M1(floor, floor)
M1(sin, sin)
M1(cos, cos)
M1(tan, tan)
M1(acos, acos)
M1(atan, atan)
M1(exp, exp)
M1(log, log)
M1(log10, log10)
M1(sqrt, sqrt)
M1(fabs, fabs)
CRT(pow) { RET_CDECL_F(pow(arg_f64(c, 0), arg_f64(c, 2))); }
CRT(atan2) { RET_CDECL_F(atan2(arg_f64(c, 0), arg_f64(c, 2))); }
CRT(ldexp) { RET_CDECL_F(ldexp(arg_f64(c, 0), (int32_t)ARG(2))); }
CRT(frexp) {
    int e;
    double m = frexp(arg_f64(c, 0), &e);
    G32(ARG(2)) = (uint32_t)e;
    RET_CDECL_F(m);
}
CRT(_finite) { RET_CDECL(isfinite(arg_f64(c, 0)) ? 1 : 0); }
CRT(_isnan) { RET_CDECL(isnan(arg_f64(c, 0)) ? 1 : 0); }
CRT(_fpclass) {
    double v = arg_f64(c, 0);
    uint32_t r;
    switch (fpclassify(v)) {
        case FP_NAN: r = 2; break;  // _FPCLASS_QNAN
        case FP_INFINITE: r = signbit(v) ? 4 : 0x200; break;
        case FP_ZERO: r = signbit(v) ? 0x20 : 0x40; break;
        case FP_SUBNORMAL: r = signbit(v) ? 0x10 : 0x80; break;
        default: r = signbit(v) ? 8 : 0x100;
    }
    RET_CDECL(r);
}
HLE_NAMED(msvcp100, _infinity___numeric_limits_M_std__SAMXZ, "?infinity@?$numeric_limits@M@std@@SAMXZ") {
    RET_CDECL_F(INFINITY);
}

// ---- misc --------------------------------------------------------------------------
CRT(rand) {
    g_rand_seed = g_rand_seed * 214013u + 2531011u;
    RET_CDECL((g_rand_seed >> 16) & 0x7FFF);
}
CRT(srand) {
    g_rand_seed = ARG(0);
    RET_CDECL(0);
}
CRT(getenv) { RET_CDECL(0); }
CRT(localeconv) {
    if (!g_lconv) {
        g_lconv = mem::galloc(128);
        uint32_t dot = mem::gstrdup("."), empty = mem::gstrdup("");
        uint32_t wdot = mem::galloc(4), wempty = mem::galloc(2);
        G16(wdot) = '.';
        for (int i = 0; i < 10; i++) G32(g_lconv + 4 * i) = i == 0 ? dot : empty;
        memset(g_mem + g_lconv + 40, 0x7F, 8);
        for (int i = 0; i < 10; i++) G32(g_lconv + 48 + 4 * i) = i == 0 ? wdot : wempty;
    }
    RET_CDECL(g_lconv);
}
CRT(_fullpath) {
    std::string full = vfs::full_path(GSTR(ARG(1)));
    uint32_t out = ARG(0);
    if (!out) out = mem::heap_alloc(heap(), (uint32_t)full.size() + 1, false);
    else if (full.size() + 1 > ARG(2)) RET_CDECL(0);
    strcpy(SW(out), full.c_str());
    RET_CDECL(out);
}
CRT(qsort) {
    // (base, num, width, compare) -- merge sort on a copy, robust to inconsistent comparators.
    uint32_t base = ARG(0), n = ARG(1), w = ARG(2), cmp = ARG(3);
    if (n < 2) RET_CDECL(0);
    uint32_t tmp = mem::heap_alloc(heap(), n * w, false);
    memcpy(g_mem + tmp, g_mem + base, (size_t)n * w);
    std::vector<uint32_t> idx(n), buf(n);
    for (uint32_t i = 0; i < n; i++) idx[i] = i;
    auto less_eq = [&](uint32_t a, uint32_t b) {
        return (int32_t)call_guest(c, cmp, {tmp + a * w, tmp + b * w}, CallConv::Cdecl) <= 0;
    };
    for (uint32_t width = 1; width < n; width *= 2) {
        for (uint32_t lo = 0; lo < n; lo += 2 * width) {
            uint32_t mid = std::min(lo + width, n), hi = std::min(lo + 2 * width, n);
            uint32_t i = lo, j = mid, k = lo;
            while (i < mid && j < hi) buf[k++] = less_eq(idx[i], idx[j]) ? idx[i++] : idx[j++];
            while (i < mid) buf[k++] = idx[i++];
            while (j < hi) buf[k++] = idx[j++];
        }
        idx.swap(buf);
    }
    for (uint32_t i = 0; i < n; i++) memcpy(g_mem + base + i * w, g_mem + tmp + idx[i] * w, w);
    mem::heap_free(heap(), tmp);
    RET_CDECL(0);
}
CRT(_beginthreadex) {
    // (security, stack_size, start_address, arglist, initflag, thrdaddr)
    uint32_t tid = 0;
    uint32_t h = threads::create(ARG(2), ARG(3), ARG(1), (ARG(4) & 4) != 0, &tid);
    if (ARG(5)) G32(ARG(5)) = tid;
    RET_CDECL(h);
}
CRT(_endthreadex) { threads::exit_current(ARG(0)); }
