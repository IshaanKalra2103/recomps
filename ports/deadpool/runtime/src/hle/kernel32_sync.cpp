// kernel32: threads, synchronisation, TLS, interlocked operations.
#include <sched.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <deque>
#include <mutex>
#include <thread>

#include "hle.h"
#include "kobj.h"

namespace {

// CRITICAL_SECTION (24 bytes): DebugInfo, LockCount, RecursionCount, OwningThread,
// LockSemaphore, SpinCount. We keep a host mutex index in DebugInfo (biased so 0 = none).
std::mutex g_cs_lock;
std::atomic<std::recursive_mutex*> g_cs_table[1u << 20];
uint32_t g_cs_count = 0;
constexpr uint32_t kCsTag = 0xC5000000u;

// Lock-free on the hot path: the tag in DebugInfo indexes a table of published mutexes.
std::recursive_mutex* cs_mutex(uint32_t cs) {
    uint32_t tag = __atomic_load_n((uint32_t*)(g_mem + cs), __ATOMIC_ACQUIRE);
    if ((tag & 0xFF000000u) == kCsTag) {
        std::recursive_mutex* m = g_cs_table[tag & 0xFFFFFF].load(std::memory_order_acquire);
        if (m) return m;
    }
    std::lock_guard<std::mutex> l(g_cs_lock);
    tag = G32(cs);
    if ((tag & 0xFF000000u) == kCsTag && g_cs_table[tag & 0xFFFFFF].load()) return g_cs_table[tag & 0xFFFFFF].load();
    uint32_t idx = g_cs_count++;
    auto* m = new std::recursive_mutex();
    g_cs_table[idx].store(m, std::memory_order_release);
    __atomic_store_n((uint32_t*)(g_mem + cs), kCsTag | idx, __ATOMIC_RELEASE);
    return m;
}

void cs_init(uint32_t cs, uint32_t spin) {
    G32(cs + 0) = 0;
    G32(cs + 4) = 0xFFFFFFFFu;
    G32(cs + 8) = 0;
    G32(cs + 12) = 0;
    G32(cs + 16) = 0;
    G32(cs + 20) = spin;
    cs_mutex(cs);
}

uint32_t cur_tid() { return threads::current()->tid; }

std::mutex g_slist_lock;

}  // namespace

HLE(kernel32, InitializeCriticalSection) {
    cs_init(ARG(0), 0);
    RET_STD(1, 0);
}
HLE(kernel32, InitializeCriticalSectionAndSpinCount) {
    cs_init(ARG(0), ARG(1));
    RET_STD(2, 1);
}
HLE(kernel32, SetCriticalSectionSpinCount) {
    uint32_t old = G32(ARG(0) + 20);
    G32(ARG(0) + 20) = ARG(1);
    RET_STD(2, old);
}
HLE(kernel32, DeleteCriticalSection) { RET_STD(1, 0); }
HLE(kernel32, EnterCriticalSection) {
    uint32_t cs = ARG(0);
    cs_mutex(cs)->lock();
    G32(cs + 12) = cur_tid();
    G32(cs + 8) += 1;
    RET_STD(1, 0);
}
HLE(kernel32, TryEnterCriticalSection) {
    uint32_t cs = ARG(0);
    if (!cs_mutex(cs)->try_lock()) RET_STD(1, 0);
    G32(cs + 12) = cur_tid();
    G32(cs + 8) += 1;
    RET_STD(1, 1);
}
HLE(kernel32, LeaveCriticalSection) {
    uint32_t cs = ARG(0);
    if (G32(cs + 8) > 0 && --G32(cs + 8) == 0) G32(cs + 12) = 0;
    cs_mutex(cs)->unlock();
    RET_STD(1, 0);
}

// ---- interlocked -------------------------------------------------------------------
HLE(kernel32, InterlockedIncrement) {
    RET_STD(1, __atomic_add_fetch((uint32_t*)(g_mem + ARG(0)), 1, __ATOMIC_SEQ_CST));
}
HLE(kernel32, InterlockedDecrement) {
    RET_STD(1, __atomic_sub_fetch((uint32_t*)(g_mem + ARG(0)), 1, __ATOMIC_SEQ_CST));
}
HLE(kernel32, InterlockedExchange) {
    RET_STD(2, __atomic_exchange_n((uint32_t*)(g_mem + ARG(0)), ARG(1), __ATOMIC_SEQ_CST));
}
HLE(kernel32, InterlockedExchangeAdd) {
    RET_STD(2, __atomic_fetch_add((uint32_t*)(g_mem + ARG(0)), ARG(1), __ATOMIC_SEQ_CST));
}
HLE(kernel32, InterlockedCompareExchange) {
    uint32_t expected = ARG(2);
    __atomic_compare_exchange_n((uint32_t*)(g_mem + ARG(0)), &expected, ARG(1), false, __ATOMIC_SEQ_CST,
                                __ATOMIC_SEQ_CST);
    RET_STD(3, expected);
}

// SLIST_HEADER: {Next, Depth:16, Sequence:16}. A global lock keeps this simple and correct.
HLE(kernel32, InitializeSListHead) {
    G32(ARG(0)) = 0;
    G32(ARG(0) + 4) = 0;
    RET_STD(1, 0);
}
HLE(kernel32, InterlockedPushEntrySList) {
    std::lock_guard<std::mutex> l(g_slist_lock);
    uint32_t head = ARG(0), entry = ARG(1);
    uint32_t old = G32(head);
    G32(entry) = old;
    G32(head) = entry;
    G16(head + 4) += 1;
    G16(head + 6) += 1;
    RET_STD(2, old);
}
HLE(kernel32, InterlockedPopEntrySList) {
    std::lock_guard<std::mutex> l(g_slist_lock);
    uint32_t head = ARG(0);
    uint32_t first = G32(head);
    if (first) {
        G32(head) = G32(first);
        G16(head + 4) -= 1;
        G16(head + 6) += 1;
    }
    RET_STD(1, first);
}
HLE(kernel32, InterlockedFlushSList) {
    std::lock_guard<std::mutex> l(g_slist_lock);
    uint32_t head = ARG(0);
    uint32_t first = G32(head);
    G32(head) = 0;
    G16(head + 4) = 0;
    RET_STD(1, first);
}

// ---- TLS ------------------------------------------------------------------------------
HLE(kernel32, TlsAlloc) { RET_STD(0, threads::tls_alloc()); }
HLE(kernel32, TlsFree) { RET_STD(1, threads::tls_free(ARG(0)) ? 1 : 0); }
HLE(kernel32, TlsGetValue) {
    uint32_t v = threads::tls_get(ARG(0));
    set_last_error(0);
    RET_STD(1, v);
}
HLE(kernel32, TlsSetValue) {
    threads::tls_set(ARG(0), ARG(1));
    RET_STD(2, 1);
}

// ---- threads --------------------------------------------------------------------------
HLE(kernel32, CreateThread) {
    // (lpThreadAttributes, dwStackSize, lpStartAddress, lpParameter, dwCreationFlags, lpThreadId)
    uint32_t tid = 0;
    uint32_t h = threads::create(ARG(2), ARG(3), ARG(1), (ARG(4) & 4) != 0, &tid);
    if (ARG(5)) G32(ARG(5)) = tid;
    RET_STD(6, h);
}
HLE(kernel32, ExitThread) { threads::exit_current(ARG(0)); }
HLE(kernel32, ResumeThread) {
    uint32_t prev = 0;
    threads::resume(ARG(0), &prev);
    RET_STD(1, prev);
}
HLE(kernel32, SuspendThread) {
    LOG("SuspendThread(%x) ignored", ARG(0));
    RET_STD(1, 0);
}
HLE(kernel32, TerminateThread) {
    LOG("TerminateThread(%x) ignored", ARG(0));
    RET_STD(2, 1);
}
HLE(kernel32, GetCurrentThread) { RET_STD(0, 0xFFFFFFFEu); }
HLE(kernel32, GetCurrentThreadId) { RET_STD(0, cur_tid()); }
HLE(kernel32, GetCurrentProcess) { RET_STD(0, 0xFFFFFFFFu); }
HLE(kernel32, GetCurrentProcessId) { RET_STD(0, 0x1234); }
HLE(kernel32, SetThreadPriority) { RET_STD(2, 1); }
HLE(kernel32, GetThreadPriority) { RET_STD(1, 0); }
HLE(kernel32, SetThreadAffinityMask) { RET_STD(2, 0xFF); }
HLE(kernel32, SetThreadIdealProcessor) { RET_STD(2, 0); }
HLE(kernel32, SetProcessAffinityMask) { RET_STD(2, 1); }
HLE(kernel32, GetProcessAffinityMask) {
    uint32_t n = (uint32_t)sysconf(_SC_NPROCESSORS_ONLN);
    uint32_t mask = n >= 32 ? 0xFFFFFFFFu : ((1u << n) - 1);
    if (ARG(1)) G32(ARG(1)) = mask;
    if (ARG(2)) G32(ARG(2)) = mask;
    RET_STD(3, 1);
}
HLE(kernel32, Sleep) {
    uint32_t ms = ARG(0);
    if (ms == 0) sched_yield();
    else std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    RET_STD(1, 0);
}
HLE(kernel32, SwitchToThread) {
    sched_yield();
    RET_STD(0, 1);
}

// ---- events / mutexes / semaphores -------------------------------------------------------
static uint32_t make_named(std::shared_ptr<kobj::Object> o, const std::string& name) {
    if (!name.empty()) {
        if (auto existing = kobj::find_named(name)) {
            set_last_error(183);  // ERROR_ALREADY_EXISTS
            return kobj::add(existing);
        }
        o->name = name;
    }
    set_last_error(0);
    return kobj::add(o);
}

HLE(kernel32, CreateEventA) {
    // (attrs, bManualReset, bInitialState, lpName)
    RET_STD(4, make_named(std::make_shared<kobj::Event>(ARG(1) != 0, ARG(2) != 0), GSTR(ARG(3))));
}
HLE(kernel32, OpenEventA) {
    auto o = kobj::find_named(GSTR(ARG(2)));
    if (!o) {
        set_last_error(2);
        RET_STD(3, 0);
    }
    RET_STD(3, kobj::add(o));
}
HLE(kernel32, SetEvent) {
    auto e = kobj::get_as<kobj::Event>(ARG(0));
    if (!e) RET_STD(1, 0);
    {
        std::lock_guard<std::mutex> l(kobj::wait_lock());
        e->state = true;
    }
    kobj::notify_all();
    RET_STD(1, 1);
}
HLE(kernel32, ResetEvent) {
    auto e = kobj::get_as<kobj::Event>(ARG(0));
    if (!e) RET_STD(1, 0);
    std::lock_guard<std::mutex> l(kobj::wait_lock());
    e->state = false;
    RET_STD(1, 1);
}
HLE(kernel32, PulseEvent) {
    auto e = kobj::get_as<kobj::Event>(ARG(0));
    if (!e) RET_STD(1, 0);
    {
        std::lock_guard<std::mutex> l(kobj::wait_lock());
        e->state = true;
    }
    kobj::notify_all();
    std::this_thread::yield();
    {
        std::lock_guard<std::mutex> l(kobj::wait_lock());
        e->state = false;
    }
    RET_STD(1, 1);
}
static uint32_t create_mutex(Ctx* c, bool owned, const std::string& name) {
    auto m = std::make_shared<kobj::Mutex>();
    if (owned) {
        m->owner = cur_tid();
        m->count = 1;
    }
    return make_named(m, name);
}
HLE(kernel32, CreateMutexA) { RET_STD(3, create_mutex(c, ARG(1) != 0, GSTR(ARG(2)))); }
HLE(kernel32, CreateMutexW) { RET_STD(3, create_mutex(c, ARG(1) != 0, GWSTR(ARG(2)))); }
HLE(kernel32, ReleaseMutex) {
    auto m = kobj::get_as<kobj::Mutex>(ARG(0));
    if (!m) RET_STD(1, 0);
    {
        std::lock_guard<std::mutex> l(kobj::wait_lock());
        if (m->owner != cur_tid() || m->count == 0) RET_STD(1, 0);
        if (--m->count == 0) m->owner = 0;
    }
    kobj::notify_all();
    RET_STD(1, 1);
}
HLE(kernel32, CreateSemaphoreA) {
    RET_STD(4, make_named(std::make_shared<kobj::Semaphore>((int32_t)ARG(1), (int32_t)ARG(2)), GSTR(ARG(3))));
}
HLE(kernel32, ReleaseSemaphore) {
    auto s = kobj::get_as<kobj::Semaphore>(ARG(0));
    if (!s) RET_STD(3, 0);
    {
        std::lock_guard<std::mutex> l(kobj::wait_lock());
        if (ARG(2)) G32(ARG(2)) = (uint32_t)s->count;
        if (s->count + (int32_t)ARG(1) > s->max) RET_STD(3, 0);
        s->count += (int32_t)ARG(1);
    }
    kobj::notify_all();
    RET_STD(3, 1);
}
HLE(kernel32, CreateWaitableTimerA) {
    RET_STD(3, make_named(std::make_shared<kobj::Event>(ARG(1) != 0, false), GSTR(ARG(2))));
}
HLE(kernel32, SetWaitableTimer) {
    // (hTimer, pDueTime, lPeriod, pfnCompletionRoutine, lpArgToCompletionRoutine, fResume)
    auto e = kobj::get_as<kobj::Event>(ARG(0));
    if (!e) RET_STD(6, 0);
    int64_t due = (int64_t)(((uint64_t)G32(ARG(1) + 4) << 32) | G32(ARG(1)));
    int64_t ms = due < 0 ? -due / 10000 : 0;
    std::thread([e, ms] {
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        {
            std::lock_guard<std::mutex> l(kobj::wait_lock());
            e->state = true;
        }
        kobj::notify_all();
    }).detach();
    RET_STD(6, 1);
}

HLE(kernel32, WaitForSingleObject) {
    uint32_t h = ARG(0);
    if (h == 0xFFFFFFFFu || h == 0xFFFFFFFEu) RET_STD(2, 0x102);
    RET_STD(2, kobj::wait({h}, false, ARG(1), cur_tid()));
}
HLE(kernel32, WaitForMultipleObjects) {
    std::vector<uint32_t> hs;
    for (uint32_t i = 0; i < ARG(0); i++) hs.push_back(G32(ARG(1) + 4 * i));
    RET_STD(4, kobj::wait(hs, ARG(2) != 0, ARG(3), cur_tid()));
}
