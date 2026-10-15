#include "thread.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <atomic>
#include <bitset>
#include <mutex>
#include <vector>

#include "dispatch.h"
#include "log.h"
#include "mem.h"

namespace threads {
namespace {

thread_local Thread* t_current = nullptr;
Thread* g_main = nullptr;
std::mutex g_threads_lock;
std::vector<Thread*> g_threads;  // every guest thread (for process-wide TLS slot clearing)

void register_thread(Thread* t) {
    std::lock_guard<std::mutex> l(g_threads_lock);
    g_threads.push_back(t);
}
std::atomic<uint32_t> g_next_tid{0x1000};
std::mutex g_tls_lock;
std::bitset<1088> g_tls_used;
uint32_t g_default_stack = 1u << 20;
constexpr size_t kHostStack = 64u << 20;

uint32_t& U32(uint32_t a) { return *(uint32_t*)(g_mem + a); }

void setup_teb(Thread* t) {
    t->teb = mem::virtual_alloc(0, 0x2000, mem::MEM_RESERVE_ | mem::MEM_COMMIT_, 4);
    uint32_t teb = t->teb;
    U32(teb + 0x00) = 0xFFFFFFFFu;  // ExceptionList: end of chain
    U32(teb + 0x04) = t->stack_base;
    U32(teb + 0x08) = t->stack_limit;
    U32(teb + 0x18) = teb;
    U32(teb + 0x20) = 0x1234;  // process id
    U32(teb + 0x24) = t->tid;
    U32(teb + 0x2C) = 0;  // no static TLS in any module
    U32(teb + 0x30) = kPeb;
    U32(teb + 0x34) = 0;
    U32(teb + 0xF94) = mem::galloc(1024 * 4);  // TlsExpansionSlots
    memset(&t->ctx, 0, sizeof(t->ctx));
    t->ctx.fs_base = teb;
    t->ctx.thread = t;
    t->ctx.fcw = 0x27F;  // MSVC default: 53-bit precision, round-to-nearest, all masked
    t->ctx.mxcsr = 0x1F80;
    t->ctx.esp = t->stack_base;
}

void alloc_stack(Thread* t, uint32_t size) {
    size = (size + 0xFFFF) & ~0xFFFFu;
    if (size < 0x40000) size = 0x40000;
    uint32_t lo = mem::virtual_alloc(0, size, mem::MEM_RESERVE_ | mem::MEM_COMMIT_, 4);
    if (!lo) {
        LOG("cannot allocate guest stack of %x bytes", size);
        abort();
    }
    t->stack_limit = lo;
    t->stack_base = lo + size - 64;  // a little headroom above the initial esp
}

void* host_thread_main(void* arg) {
    Thread* t = (Thread*)arg;
    t_current = t;
    {
        std::unique_lock<std::mutex> l(t->suspend_lock);
        t->suspend_cv.wait(l, [&] { return t->suspend_count <= 0; });
    }
    char name[32];
    snprintf(name, sizeof name, "guest-%x", t->tid);
    pthread_setname_np(name);
    uint32_t code = call_guest(&t->ctx, t->start, {t->param}, CallConv::Stdcall);
    exit_current(code);
}

}  // namespace

void init_process(uint32_t image_base, uint32_t main_stack_reserve) {
    if (!mem::map_fixed(kPeb, 0x1000, "PEB")) abort();
    U32(kPeb + 0x00) = 0;  // InheritedAddressSpace/ReadImageFileExecOptions/BeingDebugged = 0
    U32(kPeb + 0x08) = image_base;
    U32(kPeb + 0x18) = mem::process_heap();
    U32(kPeb + 0x64) = (uint32_t)sysconf(_SC_NPROCESSORS_ONLN);
    U32(kPeb + 0x68) = 0;  // NtGlobalFlag
    U32(kPeb + 0xA4) = 6;  // Windows 7 SP1
    U32(kPeb + 0xA8) = 1;
    *(uint16_t*)(g_mem + kPeb + 0xAC) = 7601;
    U32(kPeb + 0xB0) = 2;
    if (main_stack_reserve) g_default_stack = main_stack_reserve;

    g_main = new Thread();
    g_main->tid = g_next_tid++;
    alloc_stack(g_main, g_default_stack < (8u << 20) ? (8u << 20) : g_default_stack);
    setup_teb(g_main);
    g_main->obj = std::make_shared<kobj::ThreadObj>();
    g_main->obj->tid = g_main->tid;
    g_main->obj->thread = g_main;
    g_main->handle = kobj::add(g_main->obj);
    g_main->pt = pthread_self();
    t_current = g_main;
    register_thread(g_main);
}

Thread* current() { return t_current; }
Thread* main_thread() { return g_main; }

uint32_t create(uint32_t start, uint32_t param, uint32_t stack_size, bool suspended, uint32_t* tid_out) {
    Thread* t = new Thread();
    t->tid = g_next_tid++;
    t->start = start;
    t->param = param;
    alloc_stack(t, stack_size ? stack_size : g_default_stack);
    setup_teb(t);
    t->obj = std::make_shared<kobj::ThreadObj>();
    t->obj->tid = t->tid;
    t->obj->thread = t;
    t->handle = kobj::add(t->obj);
    t->suspend_count = suspended ? 1 : 0;
    register_thread(t);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, kHostStack);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t->pt, &attr, host_thread_main, t) != 0) {
        LOG("pthread_create failed");
        return 0;
    }
    pthread_attr_destroy(&attr);
    if (tid_out) *tid_out = t->tid;
    LOG("thread %x created (start %08x param %08x%s)", t->tid, start, param, suspended ? ", suspended" : "");
    return t->handle;
}

Thread* adopt_host_thread(const char* name) {
    if (t_current) return t_current;
    Thread* t = new Thread();
    t->tid = g_next_tid++;
    alloc_stack(t, 1u << 20);
    setup_teb(t);
    t->obj = std::make_shared<kobj::ThreadObj>();
    t->obj->tid = t->tid;
    t->obj->thread = t;
    t->handle = kobj::add(t->obj);
    t->pt = pthread_self();
    t_current = t;
    register_thread(t);
    LOG("adopted host thread %s as guest thread %x", name, t->tid);
    return t;
}

void resume(uint32_t handle, uint32_t* prev) {
    auto obj = kobj::get_as<kobj::ThreadObj>(handle);
    if (!obj || !obj->thread) {
        if (prev) *prev = 0xFFFFFFFFu;
        return;
    }
    Thread* t = obj->thread;
    std::lock_guard<std::mutex> l(t->suspend_lock);
    if (prev) *prev = (uint32_t)t->suspend_count;
    if (t->suspend_count > 0) t->suspend_count--;
    t->suspend_cv.notify_all();
}

void exit_current(uint32_t code) {
    Thread* t = t_current;
    {
        std::lock_guard<std::mutex> l(kobj::wait_lock());
        t->obj->done = true;
        t->obj->exit_code = code;
    }
    kobj::notify_all();
    LOG("thread %x exited with %u", t->tid, code);
    if (t == g_main) exit((int)code);
    pthread_exit(nullptr);
}

uint32_t& last_error() { return U32(t_current->teb + 0x34); }

// Windows zeroes a TLS slot in every thread when it is freed, so a recycled index never
// exposes another module's stale value.
static void clear_slot_everywhere(uint32_t idx) {
    std::lock_guard<std::mutex> l(g_threads_lock);
    for (Thread* t : g_threads) {
        if (!t->teb) continue;
        if (idx < 64) U32(t->teb + 0xE10 + 4 * idx) = 0;
        else if (U32(t->teb + 0xF94)) U32(U32(t->teb + 0xF94) + 4 * (idx - 64)) = 0;
    }
}

uint32_t tls_alloc() {
    std::lock_guard<std::mutex> l(g_tls_lock);
    for (uint32_t i = 0; i < g_tls_used.size(); i++) {
        if (!g_tls_used[i]) {
            g_tls_used[i] = true;
            clear_slot_everywhere(i);
            return i;
        }
    }
    return 0xFFFFFFFFu;
}

bool tls_free(uint32_t idx) {
    std::lock_guard<std::mutex> l(g_tls_lock);
    if (idx >= g_tls_used.size() || !g_tls_used[idx]) return false;
    g_tls_used[idx] = false;
    clear_slot_everywhere(idx);
    return true;
}

uint32_t tls_get(uint32_t idx) {
    uint32_t teb = t_current->teb;
    if (idx < 64) return U32(teb + 0xE10 + 4 * idx);
    return U32(U32(teb + 0xF94) + 4 * (idx - 64));
}

void tls_set(uint32_t idx, uint32_t v) {
    uint32_t teb = t_current->teb;
    if (idx < 64) U32(teb + 0xE10 + 4 * idx) = v;
    else U32(U32(teb + 0xF94) + 4 * (idx - 64)) = v;
}

}  // namespace threads
