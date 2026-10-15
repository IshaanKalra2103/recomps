// DeadpoolRecomp entry point: set up the guest process and run DP.exe's entry point.
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <string>
#include <vector>

#include "dispatch.h"
#include "hle.h"
#include "loader.h"
#include "log.h"
#include "hitch_profiler.h"
#include "mac_app.h"
#include "mem.h"
#include "thread.h"
#include "vfs.h"
#include "window.h"

void log_set_file(const char* path);
std::string g_command_line;  // what GetCommandLine returns (without the exe path)
extern std::string g_trace_filter;
extern uint64_t g_trace_frame_lo, g_trace_frame_hi;
extern uint32_t g_trace_lo, g_trace_hi;
bool g_headless = false;     // never show windows (tests); rendering still happens offscreen
int g_capture_every = 0;     // write a PNG of the backbuffer every N frames (0 = off)
int g_dump_frame = 0;        // save every render pass of this frame (frame debugging)
int g_upscale_mode = 1;      // 0 = bilinear, 1 = MetalFX spatial (when the screen is larger than the game)
int g_present_scale = 0;     // headless: also capture the frame upscaled N times (tests the upscaler)
bool g_async_shaders = true; // compile shaders off the render thread (skip draws until ready)
bool g_mute = false;         // silence audio output (on-screen test runs)

void crash_alert(const char* why);
void d3d_shutdown_flush();

static void on_fault(int sig, siginfo_t* si, void*) {
    uintptr_t a = (uintptr_t)si->si_addr;
    uintptr_t base = (uintptr_t)g_mem;
    Thread* t = threads::current();
    if (a >= base && a < base + (1ull << 32) + 0x10000) {
        LOG("FATAL: signal %d: guest memory access at guest %08x", sig, (uint32_t)(a - base));
    } else {
        LOG("FATAL: signal %d: host access at %p", sig, (void*)a);
    }
    if (t) {
        Ctx* c = &t->ctx;
        LOG("  thread %x ctx (stale until next sync): eax=%08x ecx=%08x edx=%08x esp=%08x ebp=%08x last_call=%08x",
            t->tid, c->eax, c->ecx, c->edx, c->esp, c->ebp, c->last_call_target);
    }
    rt_trap(t ? &t->ctx : nullptr, 0, "signal");
}

static std::string dir_of(const std::string& p) {
    size_t s = p.find_last_of('/');
    return s == std::string::npos ? "." : p.substr(0, s);
}

// Options can also come from ~/Library/Application Support/DeadpoolRecomp/args.txt (one or more
// per line, '#' comments), since a double-clicked app gets no command line. Real arguments win.
static std::vector<std::string> collect_args(int argc, char** argv) {
    std::vector<std::string> out = {argv[0]};
    std::string path = std::string(getenv("HOME")) + "/Library/Application Support/DeadpoolRecomp/args.txt";
    if (FILE* f = fopen(path.c_str(), "r")) {
        char line[1024];
        while (fgets(line, sizeof line, f)) {
            if (char* hash = strchr(line, '#')) *hash = 0;
            for (char* tok = strtok(line, " \t\r\n"); tok; tok = strtok(nullptr, " \t\r\n")) out.push_back(tok);
        }
        fclose(f);
    }
    for (int i = 1; i < argc; i++) out.push_back(argv[i]);
    return out;
}

int main(int real_argc, char** real_argv) {
    std::vector<std::string> arg_strings = collect_args(real_argc, real_argv);
    std::vector<char*> arg_ptrs;
    for (auto& a : arg_strings) arg_ptrs.push_back(a.data());
    int argc = (int)arg_ptrs.size();
    char** argv = arg_ptrs.data();
    std::string game_root;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--game" && i + 1 < argc) game_root = argv[++i];
        else if (a == "--trace") g_log_level = 2;
        else if (a == "--trace-dlls" && i + 1 < argc) { g_log_level = 2; g_trace_filter = argv[++i]; }
        else if (a == "--trace-range" && i + 1 < argc) {
            g_log_level = 2;
            sscanf(argv[++i], "%x-%x", &g_trace_lo, &g_trace_hi);
        }
        else if (a == "--headless") g_headless = true;
        else if (a == "--capture" && i + 1 < argc) g_capture_every = atoi(argv[++i]);
        else if (a == "--script" && i + 1 < argc) win::set_script(argv[++i]);
        else if (a == "--dump-frame" && i + 1 < argc) g_dump_frame = atoi(argv[++i]);
        else if (a == "--upscale" && i + 1 < argc) g_upscale_mode = std::string(argv[++i]) == "linear" ? 0 : 1;
        else if (a == "--present-scale" && i + 1 < argc) g_present_scale = atoi(argv[++i]);
        else if (a == "--native-res") win::g_native_res = true;
        else if (a == "--sync-shaders") g_async_shaders = false;
        else if (a == "--mute") g_mute = true;
        else if (a == "--hitch-log") {
            g_hitch_ms = 50;
            hitchprof::register_thread(0);  // the game's main thread is this thread
        }
        else if (a == "--trace-frames" && i + 1 < argc) {
            unsigned long long lo = 0, hi = 0;
            sscanf(argv[++i], "%llu-%llu", &lo, &hi);
            g_trace_frame_lo = lo;
            g_trace_frame_hi = hi;
        }
        else if (a.rfind("-psn_", 0) == 0) continue;  // Finder's process serial number argument
        else {
            if (!g_command_line.empty()) g_command_line += " ";
            g_command_line += a;
        }
    }
    if (g_trace_frame_hi) g_log_level = 1;  // tracing starts at the first traced frame
    if (game_root.empty()) {
        const char* env = getenv("DEADPOOL_GAME");
        if (env) game_root = env;
    }
    std::string user_root = std::string(getenv("HOME")) + "/Library/Application Support/DeadpoolRecomp";
    mkdir(user_root.c_str(), 0755);
    if (game_root.empty()) game_root = app::find_game_root(user_root);
    if (game_root.empty()) {
        fprintf(stderr, "usage: %s --game <path to the Deadpool folder (contains Binaries/, TransGame/)> [game args]\n",
                argv[0]);
        return 2;
    }
    log_set_file((user_root + "/runtime.log").c_str());

    struct sigaction sa = {};
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
    sigaction(SIGILL, &sa, nullptr);
    sigaction(SIGFPE, &sa, nullptr);
    // Library assertions (e.g. Metal validation) abort(): log and exit quietly instead of
    // leaving a crash-reporter dialog on the user's screen.
    signal(SIGABRT, [](int) {
        LOG("FATAL: abort() (assertion in a host library)");
        crash_alert("abort() in a host library");
        _exit(6);
    });

    mem::init();
    mem::map_fixed(dispatch::kThunkBase, dispatch::kThunkSize, "thunks");
    vfs::init(game_root, user_root);
    dispatch::register_all_hle();
    loader::init(game_root + "/Binaries");

    threads::init_process(0x00400000, 8u << 20);
    Ctx* c = &threads::current()->ctx;
    hle_process_init(c);  // CRT data imports, environment, etc.

    uint32_t exe = loader::load_library("DP.exe", c);
    if (!exe) {
        LOG("failed to load DP.exe");
        return 1;
    }
    loader::Module* m = loader::exe();
    LOG("starting DP.exe at %08x, command line \"%s\"", m->entry, g_command_line.c_str());
    uint32_t code = call_guest(c, m->entry, {}, CallConv::Stdcall);
    LOG("entry point returned %u", code);
    d3d_shutdown_flush();
    return (int)code;
}
