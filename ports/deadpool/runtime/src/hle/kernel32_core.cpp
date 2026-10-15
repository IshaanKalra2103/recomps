// kernel32: memory, heaps, modules, process environment, time, system info, resources,
// exceptions, console.
#include <mach/mach_time.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <map>
#include <mutex>
#include <string>

#include "hle.h"
#include "loader.h"
#include "seh.h"

extern std::string g_command_line;

namespace {

uint64_t now_ns() {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return mach_absolute_time() * tb.numer / tb.denom;
}

uint64_t filetime_now() {
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    return (uint64_t)tv.tv_sec * 10000000ull + (uint64_t)tv.tv_usec * 10 + 116444736000000000ull;
}

void write_systemtime(uint32_t out, const struct tm& t, int ms) {
    G16(out + 0) = (uint16_t)(t.tm_year + 1900);
    G16(out + 2) = (uint16_t)(t.tm_mon + 1);
    G16(out + 4) = (uint16_t)t.tm_wday;
    G16(out + 6) = (uint16_t)t.tm_mday;
    G16(out + 8) = (uint16_t)t.tm_hour;
    G16(out + 10) = (uint16_t)t.tm_min;
    G16(out + 12) = (uint16_t)t.tm_sec;
    G16(out + 14) = (uint16_t)ms;
}

std::string command_line_utf8() {
    std::string exe = vfs::game_root_win() + "\\Binaries\\DP.exe";
    std::string cl = "\"" + exe + "\"";
    if (!g_command_line.empty()) cl += " " + g_command_line;
    return cl;
}

uint32_t g_cmdline_a = 0, g_cmdline_w = 0, g_env_a = 0, g_env_w = 0;

}  // namespace

// ---- memory ----------------------------------------------------------------------------
HLE(kernel32, VirtualAlloc) { RET_STD(4, mem::virtual_alloc(ARG(0), ARG(1), ARG(2), ARG(3))); }
HLE(kernel32, VirtualFree) { RET_STD(3, mem::virtual_free(ARG(0), ARG(1), ARG(2)) ? 1 : 0); }
HLE(kernel32, VirtualQuery) {
    mem::RegionInfo ri;
    if (!mem::virtual_query(ARG(0), &ri) || ARG(2) < 28) RET_STD(3, 0);
    uint32_t o = ARG(1);
    G32(o + 0) = ri.base;
    G32(o + 4) = ri.alloc_base;
    G32(o + 8) = ri.alloc_protect;
    G32(o + 12) = ri.size;
    G32(o + 16) = ri.state;
    G32(o + 20) = ri.protect;
    G32(o + 24) = ri.type;
    RET_STD(3, 28);
}

HLE(kernel32, GetProcessHeap) { RET_STD(0, mem::process_heap()); }
HLE(kernel32, HeapCreate) { RET_STD(3, mem::heap_create(ARG(1))); }
HLE(kernel32, HeapDestroy) {
    mem::heap_destroy(ARG(0));
    RET_STD(1, 1);
}
HLE(kernel32, HeapAlloc) { RET_STD(3, mem::heap_alloc(ARG(0), ARG(2), (ARG(1) & 8) != 0)); }
HLE(kernel32, HeapReAlloc) {
    // HEAP_REALLOC_IN_PLACE_ONLY (0x10) can't be honoured: fail like Windows would when it can't grow.
    if (ARG(1) & 0x10) RET_STD(4, 0);
    RET_STD(4, mem::heap_realloc(ARG(0), ARG(2), ARG(3), (ARG(1) & 8) != 0));
}
HLE(kernel32, HeapFree) { RET_STD(3, mem::heap_free(ARG(0), ARG(2)) ? 1 : 0); }
HLE(kernel32, HeapSize) { RET_STD(3, mem::heap_size(ARG(0), ARG(2))); }
HLE(kernel32, HeapSetInformation) { RET_STD(4, 1); }
HLE(kernel32, HeapValidate) { RET_STD(3, 1); }
HLE(kernel32, HeapWalk) {
    set_last_error(259);  // ERROR_NO_MORE_ITEMS
    RET_STD(2, 0);
}
HLE(kernel32, GlobalAlloc) { RET_STD(2, mem::heap_alloc(mem::process_heap(), ARG(1), (ARG(0) & 0x40) != 0)); }
HLE(kernel32, GlobalLock) { RET_STD(1, ARG(0)); }
HLE(kernel32, GlobalUnlock) { RET_STD(1, 1); }
HLE(kernel32, LocalAlloc) { RET_STD(2, mem::heap_alloc(mem::process_heap(), ARG(1), (ARG(0) & 0x40) != 0)); }
HLE(kernel32, LocalFree) {
    mem::heap_free(mem::process_heap(), ARG(0));
    RET_STD(1, 0);
}
HLE(kernel32, GlobalMemoryStatus) {
    uint32_t o = ARG(0);
    G32(o + 0) = 32;
    G32(o + 4) = 30;                // load %
    G32(o + 8) = 0x7FFF0000u;       // total phys (capped like a 32-bit view)
    G32(o + 12) = 0x60000000u;      // avail phys
    G32(o + 16) = 0xFFFF0000u;      // total page file
    G32(o + 20) = 0xC0000000u;      // avail page file
    G32(o + 24) = 0xFFFE0000u;      // total virtual (LAA)
    G32(o + 28) = 0xFFFE0000u - (uint32_t)std::min<uint64_t>(mem::committed_bytes(), 0xF0000000u);
    RET_STD(1, 0);
}

// ---- modules --------------------------------------------------------------------------------
HLE(kernel32, GetModuleHandleA) { RET_STD(1, loader::get_module_handle(ARG(0) ? GSTR(ARG(0)).c_str() : nullptr)); }
HLE(kernel32, GetModuleHandleW) { RET_STD(1, loader::get_module_handle(ARG(0) ? GWSTR(ARG(0)).c_str() : nullptr)); }
HLE(kernel32, GetModuleHandleExA) {
    // (dwFlags, lpModuleName, phModule). FROM_ADDRESS = 4
    uint32_t h;
    if (ARG(0) & 4) {
        loader::Module* m = nullptr;
        for (uint32_t base : {0x00400000u}) m = loader::by_handle(base);
        h = m ? m->base : 0;
    } else {
        h = loader::get_module_handle(ARG(1) ? GSTR(ARG(1)).c_str() : nullptr);
    }
    if (ARG(2)) G32(ARG(2)) = h;
    RET_STD(3, h ? 1 : 0);
}
HLE(kernel32, GetModuleFileNameW) {
    std::string n = loader::module_file_name(ARG(0));
    uint32_t cap = ARG(2);
    uint32_t r = vfs::write_wstr(ARG(1), cap, n);
    if (r > n.size()) {  // truncated
        vfs::write_wstr(ARG(1), cap, n.substr(0, cap ? cap - 1 : 0));
        set_last_error(122);
        RET_STD(3, cap);
    }
    RET_STD(3, r);
}
HLE(kernel32, GetModuleFileNameA) {
    std::string n = loader::module_file_name(ARG(0));
    uint32_t cap = ARG(2);
    uint32_t r = vfs::write_str(ARG(1), cap, n);
    if (r > n.size()) {
        vfs::write_str(ARG(1), cap, n.substr(0, cap ? cap - 1 : 0));
        set_last_error(122);
        RET_STD(3, cap);
    }
    RET_STD(3, r);
}
HLE(kernel32, LoadLibraryA) {
    std::string n = GSTR(ARG(0));
    uint32_t h = loader::load_library(n.c_str(), c);
    if (!h) set_last_error(126);
    RET_STD(1, h);
}
HLE(kernel32, LoadLibraryW) {
    std::string n = GWSTR(ARG(0));
    uint32_t h = loader::load_library(n.c_str(), c);
    if (!h) set_last_error(126);
    RET_STD(1, h);
}
HLE(kernel32, FreeLibrary) { RET_STD(1, 1); }
HLE(kernel32, DisableThreadLibraryCalls) { RET_STD(1, 1); }
HLE(kernel32, GetProcAddress) {
    uint32_t name = ARG(1);
    uint32_t r;
    std::string n;
    if (name < 0x10000) {
        r = loader::get_proc_address(ARG(0), nullptr, true, name);
        n = "#" + std::to_string(name);
    } else {
        n = GSTR(name);
        r = loader::get_proc_address(ARG(0), n.c_str(), false, 0);
    }
    loader::Module* m = loader::by_handle(ARG(0));
    LOG("GetProcAddress(%s, %s) -> %08x", m ? m->name.c_str() : "?", n.c_str(), r);
    if (!r) set_last_error(127);
    RET_STD(2, r);
}

// ---- resources --------------------------------------------------------------------------
namespace {
// Find a child entry of a resource directory by integer id or (case-insensitive) name.
uint32_t res_child(uint32_t rsrc, uint32_t dir, uint32_t id_or_name, bool wide) {
    uint16_t named = G16(dir + 12), ids = G16(dir + 14);
    uint32_t e = dir + 16;
    std::string want;
    bool by_id = id_or_name < 0x10000;
    if (!by_id) {
        want = wide ? GWSTR(id_or_name) : GSTR(id_or_name);
        if (!want.empty() && want[0] == '#') {
            by_id = true;
            id_or_name = (uint32_t)atoi(want.c_str() + 1);
        }
    }
    for (uint32_t i = 0; i < (uint32_t)named + ids; i++, e += 8) {
        uint32_t nm = G32(e), off = G32(e + 4);
        bool match;
        if (nm & 0x80000000u) {
            if (by_id) continue;
            uint32_t s = rsrc + (nm & 0x7FFFFFFF);
            uint16_t len = G16(s);
            std::string have;
            for (uint16_t k = 0; k < len; k++) have += (char)G16(s + 2 + 2 * k);
            match = strcasecmp(have.c_str(), want.c_str()) == 0;
        } else {
            match = by_id && nm == id_or_name;
        }
        if (match) return off;
    }
    return 0xFFFFFFFFu;
}
uint32_t find_resource(uint32_t hmod, uint32_t name, uint32_t type, bool wide) {
    if (!hmod) hmod = loader::exe()->base;
    uint32_t nt = hmod + G32(hmod + 0x3C);
    uint32_t rva = G32(nt + 24 + 0x60 + 2 * 8);
    if (!rva) return 0;
    uint32_t rsrc = hmod + rva;
    uint32_t t = res_child(rsrc, rsrc, type, wide);
    if (t == 0xFFFFFFFFu || !(t & 0x80000000u)) return 0;
    uint32_t n = res_child(rsrc, rsrc + (t & 0x7FFFFFFF), name, wide);
    if (n == 0xFFFFFFFFu) return 0;
    if (n & 0x80000000u) {  // language level: take the first
        uint32_t ld = rsrc + (n & 0x7FFFFFFF);
        n = G32(ld + 16 + 4);
    }
    return rsrc + n;  // IMAGE_RESOURCE_DATA_ENTRY
}
}  // namespace
HLE(kernel32, FindResourceW) {
    uint32_t r = find_resource(ARG(0), ARG(1), ARG(2), true);
    if (!r) set_last_error(1814);
    RET_STD(3, r);
}
HLE(kernel32, LoadResource) {
    uint32_t hmod = ARG(0) ? ARG(0) : loader::exe()->base;
    RET_STD(2, ARG(1) ? hmod + G32(ARG(1)) : 0);
}
HLE(kernel32, LockResource) { RET_STD(1, ARG(0)); }
HLE(kernel32, SizeofResource) { RET_STD(2, ARG(1) ? G32(ARG(1) + 4) : 0); }

// ---- process environment ---------------------------------------------------------------
HLE(kernel32, GetCommandLineW) {
    if (!g_cmdline_w) {
        std::string cl = command_line_utf8();
        g_cmdline_w = mem::galloc((uint32_t)(cl.size() + 1) * 2);
        vfs::write_wstr(g_cmdline_w, (uint32_t)cl.size() + 1, cl);
    }
    RET_STD(0, g_cmdline_w);
}
HLE(kernel32, GetCommandLineA) {
    if (!g_cmdline_a) g_cmdline_a = mem::gstrdup(command_line_utf8().c_str());
    RET_STD(0, g_cmdline_a);
}
HLE(kernel32, GetEnvironmentStringsW) {
    if (!g_env_w) {
        const char* vars[] = {"PATH=C:\\Windows\\System32", "SystemRoot=C:\\Windows", "USERNAME=Player",
                              "USERPROFILE=C:\\Users\\Player", "TEMP=C:\\Users\\Player\\AppData\\Local\\Temp",
                              "TMP=C:\\Users\\Player\\AppData\\Local\\Temp", "NUMBER_OF_PROCESSORS=8"};
        size_t total = 1;
        for (auto v : vars) total += strlen(v) + 1;
        g_env_w = mem::galloc((uint32_t)total * 2);
        uint32_t p = g_env_w;
        for (auto v : vars) {
            uint32_t n = vfs::write_wstr(p, 4096, v);
            p += (n + 1) * 2;
        }
        G16(p) = 0;
    }
    RET_STD(0, g_env_w);
}
HLE(kernel32, GetEnvironmentStrings) {
    if (!g_env_a) {
        g_env_a = mem::galloc(64);
        strcpy((char*)g_mem + g_env_a, "SystemRoot=C:\\Windows");
        g_mem[g_env_a + strlen("SystemRoot=C:\\Windows") + 1] = 0;
    }
    RET_STD(0, g_env_a);
}
HLE(kernel32, FreeEnvironmentStringsW) { RET_STD(1, 1); }
HLE(kernel32, FreeEnvironmentStringsA) { RET_STD(1, 1); }
HLE(kernel32, GetEnvironmentVariableA) {
    std::string n = GSTR(ARG(0));
    static std::map<std::string, std::string> env = {{"SystemRoot", "C:\\Windows"},
                                                     {"USERPROFILE", "C:\\Users\\Player"}};
    auto it = env.find(n);
    if (it == env.end()) {
        set_last_error(203);
        RET_STD(3, 0);
    }
    RET_STD(3, vfs::write_str(ARG(1), ARG(2), it->second));
}
HLE(kernel32, SetEnvironmentVariableA) { RET_STD(2, 1); }
static void startup_info(uint32_t o, bool wide) {
    // Windows fills lpDesktop and lpTitle (the executable path when started from Explorer).
    static uint32_t title_w = 0, title_a = 0, desk_w = 0, desk_a = 0;
    std::string exe = vfs::game_root_win() + "\\Binaries\\DP.exe";
    if (!title_w) {
        title_w = mem::galloc(520);
        vfs::write_wstr(title_w, 260, exe);
        title_a = mem::gstrdup(exe.c_str());
        desk_w = mem::galloc(64);
        vfs::write_wstr(desk_w, 32, "WinSta0\\Default");
        desk_a = mem::gstrdup("WinSta0\\Default");
    }
    memset(g_mem + o, 0, 68);
    G32(o) = 68;
    G32(o + 8) = wide ? desk_w : desk_a;
    G32(o + 12) = wide ? title_w : title_a;
    G32(o + 44) = 1;  // STARTF_USESHOWWINDOW
    G16(o + 48) = 1;  // SW_SHOWNORMAL
}
HLE(kernel32, GetStartupInfoW) {
    startup_info(ARG(0), true);
    RET_STD(1, 0);
}
HLE(kernel32, GetStartupInfoA) {
    startup_info(ARG(0), false);
    RET_STD(1, 0);
}
HLE(kernel32, GetStdHandle) { RET_STD(1, ARG(0)); }
HLE(kernel32, SetStdHandle) { RET_STD(2, 1); }
HLE(kernel32, SetHandleCount) { RET_STD(1, ARG(0)); }
HLE(kernel32, GetComputerNameW) {
    G32(ARG(1)) = 8;
    RET_STD(2, vfs::write_wstr(ARG(0), 16, "DEADPOOL") ? 1 : 1);
}
HLE(kernel32, GetComputerNameA) {
    G32(ARG(1)) = 8;
    vfs::write_str(ARG(0), 16, "DEADPOOL");
    RET_STD(2, 1);
}
HLE(kernel32, GetSystemDirectoryW) { RET_STD(2, vfs::write_wstr(ARG(0), ARG(1), "C:\\Windows\\System32")); }
HLE(kernel32, GetSystemDirectoryA) { RET_STD(2, vfs::write_str(ARG(0), ARG(1), "C:\\Windows\\System32")); }
HLE(kernel32, GetWindowsDirectoryW) { RET_STD(2, vfs::write_wstr(ARG(0), ARG(1), "C:\\Windows")); }
HLE(kernel32, GetWindowsDirectoryA) { RET_STD(2, vfs::write_str(ARG(0), ARG(1), "C:\\Windows")); }

// ---- time ------------------------------------------------------------------------------
HLE(kernel32, GetTickCount) { RET_STD(0, (uint32_t)(now_ns() / 1000000)); }
HLE(kernel32, QueryPerformanceFrequency) {
    G32(ARG(0)) = 10000000;  // 10 MHz, like modern Windows
    G32(ARG(0) + 4) = 0;
    RET_STD(1, 1);
}
HLE(kernel32, QueryPerformanceCounter) {
    uint64_t v = now_ns() / 100;
    G32(ARG(0)) = (uint32_t)v;
    G32(ARG(0) + 4) = (uint32_t)(v >> 32);
    RET_STD(1, 1);
}
HLE(kernel32, GetSystemTimeAsFileTime) {
    uint64_t ft = filetime_now();
    G32(ARG(0)) = (uint32_t)ft;
    G32(ARG(0) + 4) = (uint32_t)(ft >> 32);
    RET_STD(1, 0);
}
HLE(kernel32, GetLocalTime) {
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    struct tm t;
    localtime_r(&tv.tv_sec, &t);
    write_systemtime(ARG(0), t, (int)(tv.tv_usec / 1000));
    RET_STD(1, 0);
}
HLE(kernel32, GetSystemTime) {
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    struct tm t;
    gmtime_r(&tv.tv_sec, &t);
    write_systemtime(ARG(0), t, (int)(tv.tv_usec / 1000));
    RET_STD(1, 0);
}
HLE(kernel32, FileTimeToSystemTime) {
    uint64_t ft = G32(ARG(0)) | ((uint64_t)G32(ARG(0) + 4) << 32);
    time_t s = (time_t)((ft - 116444736000000000ull) / 10000000ull);
    struct tm t;
    gmtime_r(&s, &t);
    write_systemtime(ARG(1), t, (int)((ft / 10000) % 1000));
    RET_STD(2, 1);
}
HLE(kernel32, GetTimeZoneInformation) {
    memset(g_mem + ARG(0), 0, 172);
    RET_STD(1, 0);  // TIME_ZONE_ID_UNKNOWN
}

// ---- system info ----------------------------------------------------------------------
HLE(kernel32, GetSystemInfo) {
    uint32_t o = ARG(0);
    memset(g_mem + o, 0, 36);
    G16(o + 0) = 0;  // PROCESSOR_ARCHITECTURE_INTEL
    G32(o + 4) = 0x1000;
    G32(o + 8) = 0x10000;
    G32(o + 12) = 0xFFFEFFFFu;
    uint32_t n = (uint32_t)sysconf(_SC_NPROCESSORS_ONLN);
    G32(o + 16) = n >= 32 ? 0xFFFFFFFFu : ((1u << n) - 1);
    G32(o + 20) = n;
    G32(o + 24) = 586;
    G32(o + 28) = 0x10000;
    G16(o + 32) = 6;
    G16(o + 34) = 0x2A07;
    RET_STD(1, 0);
}
static void version_info(uint32_t o, bool wide) {
    uint32_t size = G32(o);
    G32(o + 4) = 6;     // Windows 7
    G32(o + 8) = 1;
    G32(o + 12) = 7601;
    G32(o + 16) = 2;    // VER_PLATFORM_WIN32_NT
    if (wide) vfs::write_wstr(o + 20, 128, "Service Pack 1");
    else vfs::write_str(o + 20, 128, "Service Pack 1");
    uint32_t ext = o + 20 + (wide ? 256 : 128);
    if (size >= (wide ? 284u : 156u)) {
        G16(ext + 0) = 1;  // SP major
        G16(ext + 2) = 0;
        G16(ext + 4) = 0x100;  // suite mask: single user
        g_mem[ext + 6] = 1;    // VER_NT_WORKSTATION
        g_mem[ext + 7] = 0;
    }
}
HLE(kernel32, GetVersionExW) {
    version_info(ARG(0), true);
    RET_STD(1, 1);
}
HLE(kernel32, GetVersionExA) {
    version_info(ARG(0), false);
    RET_STD(1, 1);
}
HLE(kernel32, IsProcessorFeaturePresent) {
    uint32_t f = ARG(0);
    // 6 = XMMI (SSE), 10 = XMMI64 (SSE2), 13 = SSE3, 3 = MMX, 2 = cmpxchg8b
    RET_STD(1, (f == 2 || f == 3 || f == 6 || f == 10 || f == 13) ? 1 : 0);
}

// ---- errors, debugging, exceptions -------------------------------------------------------
HLE(kernel32, GetLastError) { RET_STD(0, threads::last_error()); }
HLE(kernel32, SetLastError) {
    threads::last_error() = ARG(0);
    RET_STD(1, 0);
}
HLE(kernel32, SetErrorMode) { RET_STD(1, 0); }
HLE(kernel32, IsDebuggerPresent) { RET_STD(0, 0); }
HLE(kernel32, OutputDebugStringA) {
    std::string s = GSTR(ARG(0));
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    LOG("OutputDebugString: %s", s.c_str());
    RET_STD(1, 0);
}
HLE(kernel32, EncodePointer) { RET_STD(1, ARG(0)); }
HLE(kernel32, DecodePointer) { RET_STD(1, ARG(0)); }
HLE(kernel32, SetUnhandledExceptionFilter) {
    static uint32_t prev = 0;
    uint32_t p = prev;
    prev = ARG(0);
    RET_STD(1, p);
}
HLE(kernel32, UnhandledExceptionFilter) { RET_STD(1, 0); }
HLE(kernel32, AddVectoredExceptionHandler) { RET_STD(2, 0x00ABCDEF); }
HLE(kernel32, RemoveVectoredExceptionHandler) { RET_STD(1, 1); }
HLE(kernel32, RaiseException) {
    uint32_t code = ARG(0);
    // 0x406D1388: the MSVC "set thread name" convention; harmless to ignore.
    if (code == 0x406D1388u) {
        uint32_t info = ARG(3);
        if (info && ARG(2) >= 3) LOG("thread name: %s", GSTR(G32(info + 4)).c_str());
        RET_STD(4, 0);
    }
    // Dispatch through the guest's SEH chain; execution continues after the call if handled.
    uint32_t ret = ld32_(g_mem, c->esp);
    uint32_t params[15] = {};
    uint32_t n = std::min<uint32_t>(ARG(2), 15);
    for (uint32_t i = 0; i < n; i++) params[i] = G32(ARG(3) + 4 * i);
    uint32_t nargs_esp = c->esp;
    c->esp += 4 + 16;  // the exception happens "inside" RaiseException after its frame
    seh::Result r = seh::dispatch(c, code, ret, ret, params, n);
    if (r == seh::Result::Continue) {
        c->esp = nargs_esp + 4 + 16;
        return;
    }
    char buf[96];
    snprintf(buf, sizeof buf, "RaiseException(%08x, flags %x, %u args) not handled", code, ARG(1), ARG(2));
    rt_trap(c, ret, buf);
}
HLE(kernel32, FatalAppExitA) {
    LOG("FatalAppExit: %s", GSTR(ARG(1)).c_str());
    _exit(4);
}
void d3d_shutdown_flush();
HLE(kernel32, ExitProcess) {
    LOG("ExitProcess(%u)", ARG(0));
    d3d_shutdown_flush();
    fflush(nullptr);
    _exit((int)ARG(0));
}
HLE(kernel32, TerminateProcess) {
    LOG("TerminateProcess(%x, %u)", ARG(0), ARG(1));
    fflush(nullptr);
    _exit((int)ARG(1));
}
HLE(kernel32, FormatMessageW) {
    // Minimal: produce "Error <code>" for FORMAT_MESSAGE_FROM_SYSTEM.
    uint32_t flags = ARG(0), code = ARG(2), buf = ARG(4), size = ARG(5);
    std::string msg = "Error " + std::to_string(code);
    if (flags & 0x100) {  // ALLOCATE_BUFFER
        uint32_t p = mem::galloc((uint32_t)(msg.size() + 1) * 2);
        vfs::write_wstr(p, (uint32_t)msg.size() + 1, msg);
        G32(buf) = p;
        RET_STD(7, (uint32_t)msg.size());
    }
    RET_STD(7, vfs::write_wstr(buf, size, msg));
}
HLE(kernel32, FormatMessageA) {
    uint32_t flags = ARG(0), code = ARG(2), buf = ARG(4), size = ARG(5);
    std::string msg = "Error " + std::to_string(code);
    if (flags & 0x100) {
        G32(buf) = mem::gstrdup(msg.c_str());
        RET_STD(7, (uint32_t)msg.size());
    }
    RET_STD(7, vfs::write_str(buf, size, msg));
}

// ---- console -------------------------------------------------------------------------
HLE(kernel32, AllocConsole) { RET_STD(0, 1); }
HLE(kernel32, FreeConsole) { RET_STD(0, 1); }
HLE(kernel32, GetConsoleWindow) { RET_STD(0, 0); }
HLE(kernel32, GetConsoleMode) {
    if (ARG(1)) G32(ARG(1)) = 3;
    RET_STD(2, 1);
}
HLE(kernel32, GetConsoleCP) { RET_STD(0, 437); }
HLE(kernel32, GetConsoleOutputCP) { RET_STD(0, 437); }
HLE(kernel32, GetConsoleScreenBufferInfo) {
    memset(g_mem + ARG(1), 0, 22);
    G16(ARG(1)) = 120;
    G16(ARG(1) + 2) = 300;
    RET_STD(2, 1);
}
HLE(kernel32, SetConsoleScreenBufferSize) { RET_STD(2, 1); }
HLE(kernel32, SetConsoleWindowInfo) { RET_STD(3, 1); }
HLE(kernel32, SetConsoleTextAttribute) { RET_STD(2, 1); }
HLE(kernel32, SetConsoleTitleW) { RET_STD(1, 1); }
HLE(kernel32, SetConsoleCtrlHandler) { RET_STD(2, 1); }
HLE(kernel32, WriteConsoleW) {
    std::string s = vfs::read_wstr(ARG(1), (int)ARG(2));
    fprintf(stderr, "%s", s.c_str());
    if (ARG(3)) G32(ARG(3)) = ARG(2);
    RET_STD(5, 1);
}
HLE(kernel32, WriteConsoleA) {
    fwrite(g_mem + ARG(1), 1, ARG(2), stderr);
    if (ARG(3)) G32(ARG(3)) = ARG(2);
    RET_STD(5, 1);
}
