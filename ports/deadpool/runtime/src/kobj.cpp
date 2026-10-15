#include "kobj.h"

#include <chrono>
#include <map>
#include <unordered_map>

namespace kobj {
namespace {

std::mutex g_wait_lock;
std::condition_variable g_wait_cv;
std::mutex g_table_lock;
std::unordered_map<uint32_t, std::shared_ptr<Object>> g_table;
uint32_t g_next = 0x100;

}  // namespace

std::mutex& wait_lock() { return g_wait_lock; }
void notify_all() { g_wait_cv.notify_all(); }

uint32_t add(std::shared_ptr<Object> o) {
    std::lock_guard<std::mutex> l(g_table_lock);
    uint32_t h = g_next;
    g_next += 4;
    g_table[h] = std::move(o);
    return h;
}

std::shared_ptr<Object> get(uint32_t h) {
    std::lock_guard<std::mutex> l(g_table_lock);
    auto it = g_table.find(h);
    return it == g_table.end() ? nullptr : it->second;
}

bool close(uint32_t h) {
    std::lock_guard<std::mutex> l(g_table_lock);
    return g_table.erase(h) > 0;
}

uint32_t duplicate(uint32_t h) {
    auto o = get(h);
    return o ? add(o) : 0;
}

std::shared_ptr<Object> find_named(const std::string& name) {
    std::lock_guard<std::mutex> l(g_table_lock);
    for (auto& kv : g_table)
        if (!kv.second->name.empty() && kv.second->name == name) return kv.second;
    return nullptr;
}

uint32_t wait(const std::vector<uint32_t>& handles, bool all, uint32_t timeout_ms, uint32_t tid) {
    std::vector<std::shared_ptr<Waitable>> objs;
    for (uint32_t h : handles) {
        auto w = get_as<Waitable>(h);
        if (!w) return 0xFFFFFFFFu;  // WAIT_FAILED
        objs.push_back(w);
    }
    std::unique_lock<std::mutex> l(g_wait_lock);
    auto ready = [&](uint32_t* which) -> bool {
        if (all) {
            for (auto& o : objs)
                if (!o->signaled(tid)) return false;
            for (auto& o : objs) o->acquire(tid);
            *which = 0;
            return true;
        }
        for (size_t i = 0; i < objs.size(); i++) {
            if (objs[i]->signaled(tid)) {
                objs[i]->acquire(tid);
                *which = (uint32_t)i;
                return true;
            }
        }
        return false;
    };
    uint32_t which = 0;
    if (ready(&which)) return which;
    if (timeout_ms == 0) return 0x102;
    if (timeout_ms == 0xFFFFFFFFu) {
        g_wait_cv.wait(l, [&] { return ready(&which); });
        return which;
    }
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    if (g_wait_cv.wait_until(l, deadline, [&] { return ready(&which); })) return which;
    return 0x102;
}

}  // namespace kobj
