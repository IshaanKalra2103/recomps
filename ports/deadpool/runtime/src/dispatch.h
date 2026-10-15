// Guest-address -> host-function dispatch, HLE thunks, and host->guest calls.
#pragma once

#include <stdint.h>

#include <initializer_list>

#include "module_table.h"
#include "recomp.h"

namespace dispatch {

// Guest address range holding one 16-byte "thunk" slot per HLE function. Guest code never
// executes these bytes; calls to them are routed to the host function.
constexpr uint32_t kThunkBase = 0x7FF00000u;
constexpr uint32_t kThunkSize = 0x00080000u;

void add_module_functions(const ModuleTable* m);
GuestFn lookup(uint32_t addr);

// Register a host function under (dll, name); returns its guest thunk address.
uint32_t thunk_for(const char* dll, const char* name, GuestFn fn);
// Find a registered HLE export (for GetProcAddress on emulated DLLs); 0 if unknown.
uint32_t find_hle(const char* dll, const char* name);
// Register a host function with a fresh anonymous thunk (vtables, callbacks).
uint32_t anon_thunk(GuestFn fn, const char* name);
const char* thunk_name(uint32_t addr);
bool has_hle_dll(const char* dll);
// Create thunks for every HLE function registered with the HLE() macro.
void register_all_hle();

}  // namespace dispatch

// Call a guest function from the host. Arguments are pushed right-to-left; for cdecl the
// caller (us) pops them afterwards, for stdcall the callee does. Returns eax.
enum class CallConv { Cdecl, Stdcall, Thiscall };
uint32_t call_guest(Ctx* c, uint32_t fn, std::initializer_list<uint32_t> args,
                    CallConv cc = CallConv::Stdcall, uint32_t this_ptr = 0);

// HLE helpers: arguments start at [esp+4] (return address at [esp]).
#define ARG(i) ld32_(g_mem, c->esp + 4 + 4 * (i))
#define ARGF(i) ldf32_(g_mem, c->esp + 4 + 4 * (i))
#define RET_STD(nargs, v) do { c->eax = (uint32_t)(v); c->esp += 4 + 4 * (nargs); return; } while (0)
#define RET_CDECL(v) do { c->eax = (uint32_t)(v); c->esp += 4; return; } while (0)
#define RET_STD64(nargs, v) do { uint64_t _v = (v); c->eax = (uint32_t)_v; c->edx = (uint32_t)(_v >> 32); \
                                 c->esp += 4 + 4 * (nargs); return; } while (0)
#define RET_CDECL64(v) do { uint64_t _v = (v); c->eax = (uint32_t)_v; c->edx = (uint32_t)(_v >> 32); \
                            c->esp += 4; return; } while (0)
#define RET_CDECL_F(v) do { fpush(c, (double)(v)); c->esp += 4; return; } while (0)

// --hitch-log support (rt_misc.cpp): timed COM calls and per-thread category totals
// (0 draw, 1 create, 2 lock/upload/copy, 3 query, 4 present, 5 other).
#define HITCH_COM_CATEGORIES 6
extern int g_hitch_ms;
void hitch_com_call(Ctx* c, GuestFn fn, const char* name);
void hitch_take_com(double out[HITCH_COM_CATEGORIES]);
uint64_t hitch_now_ns();
