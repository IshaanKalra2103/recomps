// Guest threads: each host thread owns a Ctx, a guest stack and a TEB in guest memory.
#pragma once

#include <pthread.h>
#include <stdint.h>

#include <memory>

#include "kobj.h"
#include "recomp.h"

struct Thread {
    Ctx ctx;
    uint32_t teb = 0;
    uint32_t stack_base = 0, stack_limit = 0;  // guest addresses (base = high end)
    uint32_t tid = 0;
    uint32_t handle = 0;
    std::shared_ptr<kobj::ThreadObj> obj;
    pthread_t pt{};
    uint32_t start = 0, param = 0;
    int32_t suspend_count = 0;
    std::mutex suspend_lock;
    std::condition_variable suspend_cv;
};

namespace threads {

constexpr uint32_t kPeb = 0x7FFDF000u;

void init_process(uint32_t image_base, uint32_t main_stack_reserve);
Thread* current();
Thread* main_thread();
// Creates a suspended or running guest thread; returns its handle.
uint32_t create(uint32_t start, uint32_t param, uint32_t stack_size, bool suspended, uint32_t* tid_out);
void resume(uint32_t handle, uint32_t* prev);
[[noreturn]] void exit_current(uint32_t code);
// Give a host-created thread (audio callbacks, timers) a guest context so it can run guest code.
Thread* adopt_host_thread(const char* name);

// TEB accessors
uint32_t& last_error();
uint32_t tls_alloc();
bool tls_free(uint32_t idx);
uint32_t tls_get(uint32_t idx);
void tls_set(uint32_t idx, uint32_t v);

}  // namespace threads
