// Core definitions shared by generated code and the runtime.
//
// Guest model: one 4 GB guest address space mapped at g_mem; guest pointers are 32-bit
// offsets into it. Each recompiled x86 function is `void f_XXXXXXXX(Ctx*)`. Integer
// registers live in C++ locals inside a function and are synced to Ctx around calls.
#pragma once

#include <math.h>
#include <stdint.h>
#include <string.h>

#if defined(__GNUC__)
#define DPR_INLINE static inline __attribute__((always_inline))
#define DPR_NOINLINE __attribute__((noinline))
#define DPR_NORETURN __attribute__((noreturn))
#else
#define DPR_INLINE static inline
#define DPR_NOINLINE
#define DPR_NORETURN
#endif

struct alignas(16) Vec128 {
    union {
        float f[4];
        double d[2];
        uint64_t u64[2];
        int64_t i64[2];
        uint32_t u32[4];
        int32_t i32[4];
        uint16_t u16[8];
        int16_t i16[8];
        uint8_t u8[16];
        int8_t i8[16];
    };
};

struct Thread;

struct alignas(16) Ctx {
    uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;
    uint32_t fs_base;  // guest address of this thread's TEB
    uint32_t df;       // direction flag
    uint32_t eflags_misc;  // IF/AC/etc. bits that only pushfd/popfd see
    // x87: st[] indexed physically, ftop is the stack top.
    double st[8];
    uint32_t ftop;
    uint16_t fcw, fsw, ftag;
    // SSE / MMX
    Vec128 xmm[8];
    uint32_t mxcsr;
    uint64_t mm[8];
    // Runtime bookkeeping
    Thread* thread;
    uint32_t last_call_target;
};

typedef void (*GuestFn)(Ctx*);

extern uint8_t* g_mem;  // base of the 4 GB guest address space

// ---- runtime services used by generated code ------------------------------------------
extern "C" {
void rt_call_indirect(Ctx* c, uint32_t target);  // call/jmp through a guest pointer
DPR_NORETURN void rt_trap(Ctx* c, uint32_t addr, const char* why);
void rt_bad_switch(Ctx* c, uint32_t addr, uint32_t target);
void rt_cpuid(Ctx* c);
uint64_t rt_rdtsc(void);
void rt_int(Ctx* c, uint32_t addr, uint32_t vector);
void rt_probe(Ctx* c, uint32_t addr);  // debug: log registers at a guest address
double rt_ld80(uint8_t* M, uint32_t a);
void rt_st80(uint8_t* M, uint32_t a, double v);
void rt_fnstenv(Ctx* c, uint32_t a);
void rt_fldenv(Ctx* c, uint32_t a);
void rt_fnsave(Ctx* c, uint32_t a);
void rt_frstor(Ctx* c, uint32_t a);
}

// ---- guest memory ----------------------------------------------------------------------
#define GADDR(a) (M + (uint32_t)(a))

DPR_INLINE uint8_t ld8_(uint8_t* M, uint32_t a) { return M[a]; }
DPR_INLINE uint16_t ld16_(uint8_t* M, uint32_t a) { uint16_t v; memcpy(&v, M + a, 2); return v; }
DPR_INLINE uint32_t ld32_(uint8_t* M, uint32_t a) { uint32_t v; memcpy(&v, M + a, 4); return v; }
DPR_INLINE uint64_t ld64_(uint8_t* M, uint32_t a) { uint64_t v; memcpy(&v, M + a, 8); return v; }
DPR_INLINE float ldf32_(uint8_t* M, uint32_t a) { float v; memcpy(&v, M + a, 4); return v; }
DPR_INLINE double ldf64_(uint8_t* M, uint32_t a) { double v; memcpy(&v, M + a, 8); return v; }
DPR_INLINE Vec128 ld128_(uint8_t* M, uint32_t a) { Vec128 v; memcpy(&v, M + a, 16); return v; }
DPR_INLINE void st8_(uint8_t* M, uint32_t a, uint8_t v) { M[a] = v; }
DPR_INLINE void st16_(uint8_t* M, uint32_t a, uint16_t v) { memcpy(M + a, &v, 2); }
DPR_INLINE void st32_(uint8_t* M, uint32_t a, uint32_t v) { memcpy(M + a, &v, 4); }
DPR_INLINE void st64_(uint8_t* M, uint32_t a, uint64_t v) { memcpy(M + a, &v, 8); }
DPR_INLINE void stf32_(uint8_t* M, uint32_t a, float v) { memcpy(M + a, &v, 4); }
DPR_INLINE void stf64_(uint8_t* M, uint32_t a, double v) { memcpy(M + a, &v, 8); }
DPR_INLINE void st128_(uint8_t* M, uint32_t a, Vec128 v) { memcpy(M + a, &v, 16); }

#define ld8(a) ld8_(M, (uint32_t)(a))
#define ld16(a) ld16_(M, (uint32_t)(a))
#define ld32(a) ld32_(M, (uint32_t)(a))
#define ld64(a) ld64_(M, (uint32_t)(a))
#define ldf32(a) ldf32_(M, (uint32_t)(a))
#define ldf64(a) ldf64_(M, (uint32_t)(a))
#define ld128(a) ld128_(M, (uint32_t)(a))
#define st8(a, v) st8_(M, (uint32_t)(a), (uint8_t)(v))
#define st16(a, v) st16_(M, (uint32_t)(a), (uint16_t)(v))
#define st32(a, v) st32_(M, (uint32_t)(a), (uint32_t)(v))
#define st64(a, v) st64_(M, (uint32_t)(a), (uint64_t)(v))
#define stf32(a, v) stf32_(M, (uint32_t)(a), (v))
#define stf64(a, v) stf64_(M, (uint32_t)(a), (v))
#define st128(a, v) st128_(M, (uint32_t)(a), (v))

// ---- x86 (TSO) memory ordering ------------------------------------------------------------
// x86 never reorders loads with loads or stores with stores; ARM does. Non-stack guest
// accesses use load-acquire (LDAPR) / store-release (STLR), which together give TSO. FEAT_LSE2
// allows these unaligned within a 16-byte granule; granule-crossing accesses fall back to a
// plain access plus a fence.
#ifndef DPR_TSO
#define DPR_TSO 1
#endif
#if DPR_TSO
#define DPR_ORDERED_LOAD(T, N)                                                         \
    DPR_INLINE T ldo##N##_(uint8_t* M, uint32_t a) {                                 \
        if (__builtin_expect((a & 15u) <= 16u - sizeof(T), 1))                      \
            return __atomic_load_n((T*)(M + a), __ATOMIC_ACQUIRE);                   \
        T v;                                                                         \
        memcpy(&v, M + a, sizeof v);                                                 \
        __atomic_thread_fence(__ATOMIC_ACQUIRE);                                     \
        return v;                                                                    \
    }
#define DPR_ORDERED_STORE(T, N)                                                        \
    DPR_INLINE void sto##N##_(uint8_t* M, uint32_t a, T v) {                         \
        if (__builtin_expect((a & 15u) <= 16u - sizeof(T), 1)) {                    \
            __atomic_store_n((T*)(M + a), v, __ATOMIC_RELEASE);                      \
            return;                                                                  \
        }                                                                            \
        __atomic_thread_fence(__ATOMIC_RELEASE);                                     \
        memcpy(M + a, &v, sizeof v);                                                 \
    }
DPR_ORDERED_LOAD(uint8_t, 8)
DPR_ORDERED_LOAD(uint16_t, 16)
DPR_ORDERED_LOAD(uint32_t, 32)
DPR_ORDERED_LOAD(uint64_t, 64)
DPR_ORDERED_STORE(uint8_t, 8)
DPR_ORDERED_STORE(uint16_t, 16)
DPR_ORDERED_STORE(uint32_t, 32)
DPR_ORDERED_STORE(uint64_t, 64)
DPR_INLINE float ldof32_(uint8_t* M, uint32_t a) { uint32_t u = ldo32_(M, a); float f; memcpy(&f, &u, 4); return f; }
DPR_INLINE double ldof64_(uint8_t* M, uint32_t a) { uint64_t u = ldo64_(M, a); double f; memcpy(&f, &u, 8); return f; }
DPR_INLINE void stof32_(uint8_t* M, uint32_t a, float f) { uint32_t u; memcpy(&u, &f, 4); sto32_(M, a, u); }
DPR_INLINE void stof64_(uint8_t* M, uint32_t a, double f) { uint64_t u; memcpy(&u, &f, 8); sto64_(M, a, u); }
DPR_INLINE Vec128 ldo128_(uint8_t* M, uint32_t a) { Vec128 v; v.u64[0] = ldo64_(M, a); v.u64[1] = ldo64_(M, a + 8); return v; }
DPR_INLINE void sto128_(uint8_t* M, uint32_t a, Vec128 v) { sto64_(M, a, v.u64[0]); sto64_(M, a + 8, v.u64[1]); }
#define ldo8(a) ldo8_(M, (uint32_t)(a))
#define ldo16(a) ldo16_(M, (uint32_t)(a))
#define ldo32(a) ldo32_(M, (uint32_t)(a))
#define ldo64(a) ldo64_(M, (uint32_t)(a))
#define ldof32(a) ldof32_(M, (uint32_t)(a))
#define ldof64(a) ldof64_(M, (uint32_t)(a))
#define ldo128(a) ldo128_(M, (uint32_t)(a))
#define sto8(a, v) sto8_(M, (uint32_t)(a), (uint8_t)(v))
#define sto16(a, v) sto16_(M, (uint32_t)(a), (uint16_t)(v))
#define sto32(a, v) sto32_(M, (uint32_t)(a), (uint32_t)(v))
#define sto64(a, v) sto64_(M, (uint32_t)(a), (uint64_t)(v))
#define stof32(a, v) stof32_(M, (uint32_t)(a), (v))
#define stof64(a, v) stof64_(M, (uint32_t)(a), (v))
#define sto128(a, v) sto128_(M, (uint32_t)(a), (v))
#define DPR_FENCE() __atomic_thread_fence(__ATOMIC_SEQ_CST)
#else
#define ldo8 ld8
#define ldo16 ld16
#define ldo32 ld32
#define ldo64 ld64
#define ldof32 ldf32
#define ldof64 ldf64
#define ldo128 ld128
#define sto8 st8
#define sto16 st16
#define sto32 st32
#define sto64 st64
#define stof32 stf32
#define stof64 stf64
#define sto128 st128
#define DPR_FENCE() ((void)0)
#endif

// Atomic read-modify-write on guest memory (lock prefix / xchg with memory).
#define GPTR32(a) ((uint32_t*)(M + (uint32_t)(a)))
#define GPTR16(a) ((uint16_t*)(M + (uint32_t)(a)))
#define GPTR8(a) ((uint8_t*)(M + (uint32_t)(a)))
#define GPTR64(a) ((uint64_t*)(M + (uint32_t)(a)))

// ---- register sync ---------------------------------------------------------------------
#define SYNC_OUT()                                                         \
    do {                                                                   \
        c->eax = eax; c->ecx = ecx; c->edx = edx; c->ebx = ebx;            \
        c->esp = esp; c->ebp = ebp; c->esi = esi; c->edi = edi;            \
    } while (0)
#define SYNC_IN()                                                          \
    do {                                                                   \
        eax = c->eax; ecx = c->ecx; edx = c->edx; ebx = c->ebx;            \
        esp = c->esp; ebp = c->ebp; esi = c->esi; edi = c->edi;            \
    } while (0)

// ---- flags -----------------------------------------------------------------------------
DPR_INLINE bool parity8(uint32_t v) { return !(__builtin_popcount(v & 0xFF) & 1); }

// ---- x87 -------------------------------------------------------------------------------
#define FST(i) c->st[(c->ftop + (i)) & 7]
DPR_INLINE void fpush(Ctx* c, double v) {
    c->ftop = (c->ftop - 1) & 7;
    c->st[c->ftop] = v;
}
DPR_INLINE void fpop(Ctx* c) { c->ftop = (c->ftop + 1) & 7; }

// fcom/ftst: set C0/C2/C3 in the status word.
DPR_INLINE void fcom_sw(Ctx* c, double a, double b) {
    uint16_t sw = c->fsw & ~0x4500;
    if (a != a || b != b) sw |= 0x4500;
    else if (a < b) sw |= 0x0100;
    else if (a == b) sw |= 0x4000;
    c->fsw = sw;
}
DPR_INLINE uint16_t fnstsw(Ctx* c) { return (uint16_t)((c->fsw & ~0x3800) | ((c->ftop & 7) << 11)); }

// Round according to the x87 control word rounding mode.
DPR_INLINE double fround(Ctx* c, double v) {
    switch ((c->fcw >> 10) & 3) {
        case 0: return nearbyint(v);  // host default mode is nearest-even
        case 1: return floor(v);
        case 2: return ceil(v);
        default: return trunc(v);
    }
}
// x87 integer stores produce the "integer indefinite" value when out of range.
DPR_INLINE int32_t fist32(Ctx* c, double v) {
    double r = fround(c, v);
    if (!(r >= -2147483648.0 && r < 2147483648.0)) return INT32_MIN;
    return (int32_t)r;
}
DPR_INLINE int16_t fist16(Ctx* c, double v) {
    double r = fround(c, v);
    if (!(r >= -32768.0 && r < 32768.0)) return INT16_MIN;
    return (int16_t)r;
}
DPR_INLINE int64_t fist64(Ctx* c, double v) {
    double r = fround(c, v);
    if (!(r >= -9223372036854775808.0 && r < 9223372036854775808.0)) return INT64_MIN;
    return (int64_t)r;
}

// ---- SSE conversions with x86 out-of-range semantics -------------------------------------
DPR_INLINE int32_t cvtt_f2i(double v) {
    if (!(v > -2147483649.0 && v < 2147483648.0)) return INT32_MIN;
    return (int32_t)v;
}
DPR_INLINE int32_t cvt_f2i(Ctx* c, double v) {
    double r;
    switch ((c->mxcsr >> 13) & 3) {
        case 0: r = nearbyint(v); break;
        case 1: r = floor(v); break;
        case 2: r = ceil(v); break;
        default: r = trunc(v); break;
    }
    if (!(r >= -2147483648.0 && r < 2147483648.0)) return INT32_MIN;
    return (int32_t)r;
}
// x86 min/max: return the second operand when either is NaN or both are zero.
DPR_INLINE float x86_minf(float a, float b) { return a < b ? a : b; }
DPR_INLINE float x86_maxf(float a, float b) { return a > b ? a : b; }
DPR_INLINE double x86_mind(double a, double b) { return a < b ? a : b; }
DPR_INLINE double x86_maxd(double a, double b) { return a > b ? a : b; }

DPR_INLINE uint32_t fbits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
DPR_INLINE float bitsf(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
DPR_INLINE uint64_t dbits(double f) { uint64_t u; memcpy(&u, &f, 8); return u; }
DPR_INLINE double bitsd(uint64_t u) { double f; memcpy(&f, &u, 8); return f; }

// cmpps/cmpss predicate (imm8 low 3 bits)
DPR_INLINE bool sse_cmp(double a, double b, int pred) {
    switch (pred & 7) {
        case 0: return a == b;
        case 1: return a < b;
        case 2: return a <= b;
        case 3: return a != a || b != b;
        case 4: return !(a == b);
        case 5: return !(a < b);
        case 6: return !(a <= b);
        default: return !(a != a || b != b);
    }
}

DPR_INLINE Vec128 rt_mmvec(uint64_t v) { Vec128 r; r.u64[0] = v; r.u64[1] = 0; return r; }
DPR_INLINE Vec128 rt_vec64(uint64_t v) { Vec128 r; r.u64[0] = v; r.u64[1] = 0; return r; }
DPR_INLINE Vec128 rt_vec32(uint32_t v) { Vec128 r; r.u64[0] = v; r.u64[1] = 0; return r; }

DPR_INLINE uint8_t sat_u8(int v) { return v < 0 ? 0 : (v > 255 ? 255 : (uint8_t)v); }
DPR_INLINE int8_t sat_s8(int v) { return v < -128 ? -128 : (v > 127 ? 127 : (int8_t)v); }
DPR_INLINE uint16_t sat_u16(int v) { return v < 0 ? 0 : (v > 65535 ? 65535 : (uint16_t)v); }
DPR_INLINE int16_t sat_s16(int v) { return v < -32768 ? -32768 : (v > 32767 ? 32767 : (int16_t)v); }

// Declared by generated code per translation unit as needed.
#define DECL_FN(addr) extern "C" void f_##addr(Ctx*)
