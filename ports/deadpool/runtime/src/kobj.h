// Kernel objects behind guest HANDLEs: events, mutexes, semaphores, threads, files, etc.
#pragma once

#include <stdint.h>

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "recomp.h"

namespace kobj {

enum class Type { Event, Mutex, Semaphore, Thread, File, FileMapping, Find, Other };

struct Object {
    explicit Object(Type t) : type(t) {}
    virtual ~Object() = default;
    Type type;
    std::string name;
};

// Everything waitable shares one global lock + condition variable; simple and adequate
// for a game that waits on a handful of objects.
std::mutex& wait_lock();
void notify_all();

struct Waitable : Object {
    using Object::Object;
    // Called with wait_lock() held.
    virtual bool signaled(uint32_t tid) const = 0;
    virtual void acquire(uint32_t tid) = 0;  // consume the signal (auto-reset, mutex owner...)
};

struct Event : Waitable {
    Event(bool manual, bool initial) : Waitable(Type::Event), manual(manual), state(initial) {}
    bool manual, state;
    bool signaled(uint32_t) const override { return state; }
    void acquire(uint32_t) override { if (!manual) state = false; }
};

struct Mutex : Waitable {
    Mutex() : Waitable(Type::Mutex) {}
    uint32_t owner = 0, count = 0;
    bool signaled(uint32_t tid) const override { return count == 0 || owner == tid; }
    void acquire(uint32_t tid) override { owner = tid; count++; }
};

struct Semaphore : Waitable {
    Semaphore(int32_t initial, int32_t max) : Waitable(Type::Semaphore), count(initial), max(max) {}
    int32_t count, max;
    bool signaled(uint32_t) const override { return count > 0; }
    void acquire(uint32_t) override { count--; }
};

struct ThreadObj : Waitable {
    ThreadObj() : Waitable(Type::Thread) {}
    bool done = false;
    uint32_t exit_code = 0x103;  // STILL_ACTIVE
    uint32_t tid = 0;
    struct Thread* thread = nullptr;
    bool signaled(uint32_t) const override { return done; }
    void acquire(uint32_t) override {}
};

// Handle table (guest HANDLE values are small multiples of 4, like Windows).
uint32_t add(std::shared_ptr<Object> o);
std::shared_ptr<Object> get(uint32_t h);
template <typename T>
std::shared_ptr<T> get_as(uint32_t h) {
    return std::dynamic_pointer_cast<T>(get(h));
}
bool close(uint32_t h);
uint32_t duplicate(uint32_t h);
std::shared_ptr<Object> find_named(const std::string& name);

// Waits. Returns WAIT_OBJECT_0 + i, WAIT_TIMEOUT (0x102) or WAIT_FAILED.
uint32_t wait(const std::vector<uint32_t>& handles, bool all, uint32_t timeout_ms, uint32_t tid);

}  // namespace kobj
