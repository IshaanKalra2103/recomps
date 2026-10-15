// Hitch profiler (--hitch-log): samples the game thread and the render thread every millisecond
// (suspend, read registers, walk the frame-pointer chain, resume) into a ring buffer. When a frame
// runs long, report() prints where both threads spent that frame: the hottest leaf functions and
// the innermost recompiled guest functions (f_<x86 address>).
#include "hitch_profiler.h"

#include <dlfcn.h>
#include <mach/mach.h>
#include <pthread.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <map>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "log.h"

namespace hitchprof {
namespace {

struct Sample {
    uint64_t t;
    uint8_t who, depth;
    uintptr_t pc[10];
};
constexpr size_t kRing = 1 << 15;  // ~16 s of samples for two threads at 1 kHz
Sample g_ring[kRing];
std::atomic<uint64_t> g_head{0};
std::atomic<mach_port_t> g_ports[2] = {MACH_PORT_NULL, MACH_PORT_NULL};
const char* kNames[2] = {"game", "render"};
std::atomic<bool> g_started{false};

uintptr_t strip(uintptr_t p) { return p & 0x0000FFFFFFFFFFFFull; }

void sampler() {
    for (;;) {
        usleep(1000);
        for (int who = 0; who < 2; who++) {
            mach_port_t port = g_ports[who];
            if (port == MACH_PORT_NULL || thread_suspend(port) != KERN_SUCCESS) continue;
            arm_thread_state64_t st;
            mach_msg_type_number_t cnt = ARM_THREAD_STATE64_COUNT;
            if (thread_get_state(port, ARM_THREAD_STATE64, (thread_state_t)&st, &cnt) == KERN_SUCCESS) {
                Sample& s = g_ring[g_head.load(std::memory_order_relaxed) % kRing];
                s.t = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                s.who = (uint8_t)who;
                s.pc[0] = strip(arm_thread_state64_get_pc(st));
                s.pc[1] = strip(arm_thread_state64_get_lr(st));
                uintptr_t fp = strip(arm_thread_state64_get_fp(st));
                int d = 2;
                while (d < 10 && fp && (fp & 7) == 0) {
                    const uintptr_t* f = (const uintptr_t*)fp;
                    uintptr_t next = strip(f[0]), ret = strip(f[1]);
                    if (!ret) break;
                    s.pc[d++] = ret;
                    if (next <= fp) break;
                    fp = next;
                }
                s.depth = (uint8_t)d;
                g_head.fetch_add(1, std::memory_order_release);
            }
            thread_resume(port);
        }
    }
}

std::string symbol(uintptr_t pc) {
    static std::unordered_map<uintptr_t, std::string> cache;
    auto it = cache.find(pc);
    if (it != cache.end()) return it->second;
    Dl_info info;
    std::string name = "?";
    if (dladdr((void*)pc, &info) && info.dli_sname) name = info.dli_sname;
    cache[pc] = name;
    return name;
}

bool is_guest(const std::string& s) { return s.size() == 10 && s[0] == 'f' && s[1] == '_'; }

}  // namespace

void register_thread(int who) {
    g_ports[who] = pthread_mach_thread_np(pthread_self());
    if (!g_started.exchange(true)) std::thread(sampler).detach();
}

namespace {
// Symbolizing is slow (dladdr), so reports are built on a background thread from copied samples.
std::mutex g_report_lock;
std::condition_variable g_report_cv;
std::vector<std::vector<Sample>> g_reports;

void report_worker() {
    for (;;) {
        std::vector<Sample> samples;
        {
            std::unique_lock<std::mutex> l(g_report_lock);
            g_report_cv.wait(l, [] { return !g_reports.empty(); });
            samples = std::move(g_reports.front());
            g_reports.erase(g_reports.begin());
        }
        for (int who = 0; who < 2; who++) {
            std::map<std::string, int> leaf, guest;
            int n = 0;
            for (const Sample& s : samples) {
                if (s.who != who) continue;
                n++;
                leaf[symbol(s.pc[0])]++;
                for (int k = 0; k < s.depth; k++) {
                    std::string sym = symbol(s.pc[k]);
                    if (is_guest(sym)) {
                        guest[sym]++;
                        break;
                    }
                }
            }
            if (!n) continue;
            auto top = [](const std::map<std::string, int>& m, int k) {
                std::vector<std::pair<int, std::string>> v;
                for (auto& [name, c] : m) v.push_back({c, name});
                std::sort(v.rbegin(), v.rend());
                std::string out;
                for (int i = 0; i < k && i < (int)v.size(); i++) out += " " + v[i].second + "=" + std::to_string(v[i].first);
                return out;
            };
            LOG("hitch:   %s thread, %d samples: leaf%s", kNames[who], n, top(leaf, 6).c_str());
            LOG("hitch:   %s thread guest code:%s", kNames[who], top(guest, 6).c_str());
        }
    }
}
}  // namespace

void report(uint64_t t0, uint64_t t1) {
    static bool started = false;
    if (!started) {
        started = true;
        std::thread(report_worker).detach();
    }
    uint64_t head = g_head.load(std::memory_order_acquire);
    std::vector<Sample> copy;
    for (uint64_t i = head > kRing ? head - kRing : 0; i < head; i++) {
        const Sample& s = g_ring[i % kRing];
        if (s.t >= t0 && s.t <= t1) copy.push_back(s);
    }
    std::lock_guard<std::mutex> l(g_report_lock);
    if (g_reports.size() < 64) g_reports.push_back(std::move(copy));
    g_report_cv.notify_one();
}

}  // namespace hitchprof
