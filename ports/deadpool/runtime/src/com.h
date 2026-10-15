// Host-implemented COM objects visible to the guest: a guest object is
//   +0 vtable pointer (guest array of thunk addresses)   +4 refcount   +8 host object id
// Methods are stdcall with `this` as the first stack argument.
#pragma once

#include <stdint.h>

#include <atomic>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "dispatch.h"
#include "mem.h"

namespace com {

struct Method {
    const char* name;
    GuestFn fn;
};

inline uint32_t make_vtable(const char* iface, const std::vector<Method>& methods) {
    uint32_t vt = mem::galloc((uint32_t)methods.size() * 4);
    for (size_t i = 0; i < methods.size(); i++) {
        std::string n = std::string(iface) + "::" + methods[i].name;
        *(uint32_t*)(g_mem + vt + 4 * i) = dispatch::anon_thunk(methods[i].fn, strdup(n.c_str()));
    }
    return vt;
}

// Registry mapping guest object -> host object of type T.
template <typename T>
struct Registry {
    std::mutex lock;
    std::unordered_map<uint32_t, T*> objs;
    uint32_t create(uint32_t vtable, T* host, uint32_t extra = 0) {
        uint32_t o = mem::galloc(16 + extra);
        *(uint32_t*)(g_mem + o) = vtable;
        *(uint32_t*)(g_mem + o + 4) = 1;
        std::lock_guard<std::mutex> l(lock);
        objs[o] = host;
        return o;
    }
    T* get(uint32_t o) {
        std::lock_guard<std::mutex> l(lock);
        auto it = objs.find(o);
        return it == objs.end() ? nullptr : it->second;
    }
    uint32_t add_ref(uint32_t o) { return __atomic_add_fetch((uint32_t*)(g_mem + o + 4), 1, __ATOMIC_SEQ_CST); }
    // Returns the new count; deletes the host object at zero.
    uint32_t release(uint32_t o) {
        uint32_t n = __atomic_sub_fetch((uint32_t*)(g_mem + o + 4), 1, __ATOMIC_SEQ_CST);
        if (n == 0) {
            T* h;
            {
                std::lock_guard<std::mutex> l(lock);
                auto it = objs.find(o);
                if (it == objs.end()) return 0;
                h = it->second;
                objs.erase(it);
            }
            delete h;
            mem::gfree(o);
        }
        return n;
    }
};

inline bool guid_eq(uint32_t g, uint32_t d1) { return *(uint32_t*)(g_mem + g) == d1; }

}  // namespace com
