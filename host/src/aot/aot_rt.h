/* Runtime for C translated ahead of time from 32-bit ARM guest code (see aotgen.cpp).
 *
 * Every generated C function implements one guest function (or a chunk of a large one): its
 * blocks are labels, guest registers r0-r15 and the NZCV flags are C locals, and direct calls to
 * other translated functions are C calls through aot_call. Each block implements one Dynarmic IR
 * block. Each helper below gives one IR
 * opcode the semantics of Dynarmic's A32 x64 backend with safe settings (accurate NaNs, standard
 * FPSCR handling for ASIMD), so the translated code behaves like PEMU_CPU=dynarmic.
 *
 * Guest memory: guest address A is at c->mem + A (the emulator reserves 4 GiB).
 * Flags are kept in ARM layout: NZCV values hold N in bit 31, Z 30, C 29, V 28. */
#ifndef POLLY_AOT_RT_H
#define POLLY_AOT_RT_H

#include <fenv.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

#if defined(__clang__) || defined(__GNUC__)
#pragma STDC FP_CONTRACT OFF
#define AOT_INLINE static inline __attribute__((always_inline))
#define AOT_NOINLINE static inline __attribute__((noinline))
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#define AOT_INLINE static __forceinline
#define AOT_NOINLINE static __inline __declspec(noinline)
#else
#define AOT_INLINE static inline
#define AOT_NOINLINE static inline
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct AotCtx AotCtx;
typedef struct AotBox AotBox;
/* Runs translated code from block `entry` of a function until it leaves the function. Returns the
 * next block when that is known statically (a jump to another function), else 0; the guest PC
 * and state are in the context either way. */
typedef const AotBox* (*AotFn)(AotCtx* c, uint32_t B, uint32_t entry);

/* One translated block: its group function and entry, guest instructions it runs, and
 * instructions it counts when its entry condition fails. */
struct AotBox {
    AotFn fn;
    uint32_t entry;
    uint32_t insns;
    uint32_t cond_fail_insns;
    uint32_t flags; /* AOT_BOX_* */
};
/* The block's C function contains LDREX/STREX. A backend with a JIT fallback keeps such functions
 * on the JIT so the exclusive monitor state never has to move between the two. */
#define AOT_BOX_EXCLUSIVE 1u

typedef struct {
    uint32_t offset; /* file offset of the block's first instruction */
    uint32_t upper;  /* Dynarmic upper location descriptor: T, E, IT, FPSCR mode */
    const AotBox* box;
} AotEntry;

typedef struct {
    const char* guest_path;
    uint32_t hash_offset; /* FNV-1a 64 of these file bytes must match the loaded code */
    uint32_t hash_length;
    uint64_t hash;
    uint32_t count;
    const AotEntry* entries;
} AotLib;

typedef struct {
    const char* name;
    uint32_t lib_count;
    const AotLib* libs;
} AotModule;

typedef struct {
    uint64_t lo, hi;
} V128;

/* Cache of resolved guest locations, owned by the backend and read by aot_call directly, so a
 * guest jump to an address known only at run time (a return, a call through a pointer or the PLT)
 * usually costs one compare instead of a call into the backend. key is (upper << 32) | pc; fn,
 * entry and flags are copied from the translated block's AotBox, base is its library base. 32
 * bytes a slot and 8192 slots (256 KiB), so the table mostly stays in the L2 cache. */
typedef struct {
    uint64_t key;
    AotFn fn;
    uint32_t entry;
    uint32_t flags;
    uint32_t base;
    uint32_t unused;
} AotDispatchSlot;
#define AOT_DCACHE_BITS 13
static inline uint32_t aot_dcache_index(uint64_t key) {
    return (uint32_t)(((key ^ (key >> 13) ^ (key >> 32)) >> 1) & ((1u << AOT_DCACHE_BITS) - 1));
}

struct AotCtx {
    uint32_t r[16];
    uint32_t ext[64]; /* S0-S63 view of D0-D31 */
    uint8_t* mem;
    uint32_t upper;    /* T bit 0, E bit 1, IT bits 8-15, FPSCR mode bits */
    uint32_t nzcv;     /* bits 31-28 */
    uint32_t q;        /* 0 or 1 */
    uint32_t ge;       /* 0xFF per byte whose GE flag is set */
    uint32_t jaifm;    /* CPSR & 0x010001DF */
    uint32_t fpsr_nzcv;
    uint32_t fpsr_qc;
    uint32_t fpsr_exc;
    uint32_t check_bit;
    /* Exclusive monitor (one emulated core), as Dynarmic's: state flag, address, value read. */
    uint32_t exclusive_state;
    uint32_t exclusive_addr;
    uint64_t exclusive_value;
    uint32_t tpidruro;
    uint32_t tpidrurw;
    volatile uint32_t halt; /* set by stop(); checked after calls and on backward branches */
    uint32_t depth;         /* nesting of aot_call */
    uint32_t box_mask;      /* boxes with any of these flags are not run (treated as untranslated) */
    uintptr_t stack_floor;  /* aot_call does not nest below this host stack address */
    uint64_t insns;         /* guest instructions run by translated code */
    void* host;
    void (*svc)(AotCtx* c, uint32_t imm);
    void (*exception)(AotCtx* c, uint32_t pc, uint32_t exception);
    /* Translated block for the current PC and state, with its library base in *B; 0 if there is
     * none (the backend has then stopped the guest, or run its fallback until there is one). */
    const AotBox* (*resolve)(AotCtx* c, uint32_t* B);
    AotDispatchSlot* dcache; /* 1 << AOT_DCACHE_BITS slots */
};

/* Host stack frames per guest call are bounded by this; deeper calls run through the dispatcher. */
#define AOT_MAX_DEPTH 256

/* Calls a translated function and keeps running guest code until it returns to ret_pc/ret_upper.
 * Stops early when the guest stack frame of the call is gone (longjmp, exception unwinding) or the
 * backend asked to stop; the caller then sees a PC other than the return address and leaves.
 * Not inlined: inlined into every translated function that makes calls, it made polly_run_nojit.exe
 * 49 MB larger and was not faster; out of line, the linker folds the identical copies into one. */
AOT_NOINLINE void aot_call(AotCtx* c, const AotBox* box, uint32_t B, uint32_t ret_pc, uint32_t ret_upper) {
    const uint32_t sp = c->r[13];
    volatile char probe = 0;
    if (c->depth >= AOT_MAX_DEPTH || (uintptr_t)&probe < c->stack_floor) return;
    c->depth++;
    for (;;) {
        AotFn fn;
        uint32_t entry;
        if (box && !(box->flags & c->box_mask)) {
            fn = box->fn;
            entry = box->entry;
        } else {
            const uint64_t key = ((uint64_t)c->upper << 32) | c->r[15];
            const AotDispatchSlot* s = &c->dcache[aot_dcache_index(key)];
            if (!box && s->key == key && !(s->flags & c->box_mask)) {
                fn = s->fn;
                entry = s->entry;
                B = s->base;
            } else {
                box = c->resolve(c, &B);
                if (!box) break;
                fn = box->fn;
                entry = box->entry;
            }
        }
        box = fn(c, B, entry);
        if (c->r[15] == ret_pc && c->upper == ret_upper) break;
        if (c->halt || c->r[13] > sp) break;
    }
    c->depth--;
}

/* ------------------------------------------------------------------------------------------- */
/* Memory */

AOT_INLINE uint8_t RD8(const uint8_t* M, uint32_t a) { return M[a]; }
AOT_INLINE uint16_t RD16(const uint8_t* M, uint32_t a) { uint16_t v; memcpy(&v, M + a, 2); return v; }
AOT_INLINE uint32_t RD32(const uint8_t* M, uint32_t a) { uint32_t v; memcpy(&v, M + a, 4); return v; }
AOT_INLINE uint64_t RD64(const uint8_t* M, uint32_t a) { uint64_t v; memcpy(&v, M + a, 8); return v; }
AOT_INLINE V128 RD128(const uint8_t* M, uint32_t a) { V128 v; memcpy(&v, M + a, 16); return v; }
AOT_INLINE void WR8(uint8_t* M, uint32_t a, uint8_t v) { M[a] = v; }
AOT_INLINE void WR16(uint8_t* M, uint32_t a, uint16_t v) { memcpy(M + a, &v, 2); }
AOT_INLINE void WR32(uint8_t* M, uint32_t a, uint32_t v) { memcpy(M + a, &v, 4); }
AOT_INLINE void WR64(uint8_t* M, uint32_t a, uint64_t v) { memcpy(M + a, &v, 8); }

/* LDREX/STREX: Dynarmic's global monitor with one processor, kept in the context. */
#define AOT_NO_EXCLUSIVE 0xFFFFFFFFu
AOT_INLINE uint64_t EXRD(AotCtx* c, uint8_t* M, uint32_t a, uint32_t bytes) {
    uint64_t v = 0;
    memcpy(&v, M + a, bytes);
    c->exclusive_state = 1;
    c->exclusive_addr = a;
    c->exclusive_value = v;
    return v;
}
AOT_INLINE uint32_t EXWR(AotCtx* c, uint8_t* M, uint32_t a, uint64_t v, uint32_t bytes) {
    uint64_t cur = 0;
    const uint64_t mask = bytes == 8 ? ~0ull : ((1ull << (bytes * 8)) - 1);
    if (!c->exclusive_state) return 1;
    c->exclusive_state = 0;
    if (c->exclusive_addr != a) return 1;
    c->exclusive_addr = AOT_NO_EXCLUSIVE;
    memcpy(&cur, M + a, bytes);
    if (cur != (c->exclusive_value & mask)) return 1;
    memcpy(M + a, &v, bytes);
    return 0;
}

/* ------------------------------------------------------------------------------------------- */
/* Registers */

AOT_INLINE uint64_t GETD(const AotCtx* c, unsigned d) { uint64_t v; memcpy(&v, &c->ext[d * 2], 8); return v; }
AOT_INLINE void SETD(AotCtx* c, unsigned d, uint64_t v) { memcpy(&c->ext[d * 2], &v, 8); }
AOT_INLINE V128 GETQ(const AotCtx* c, unsigned q) { V128 v; memcpy(&v, &c->ext[q * 4], 16); return v; }
AOT_INLINE void SETQ(AotCtx* c, unsigned q, V128 v) { memcpy(&c->ext[q * 4], &v, 16); }

/* CPSR as Dynarmic's GetCpsr IR op builds it (no IT bits). */
AOT_INLINE uint32_t GETCPSR(const AotCtx* c) {
    uint32_t r = c->nzcv | (c->q << 27) | c->jaifm;
    r |= (c->upper & 1) ? 0x20u : 0u;
    r |= (c->upper & 2) ? 0x200u : 0u;
    r |= (c->ge & 0x80000000u) ? (1u << 19) : 0u;
    r |= (c->ge & 0x00800000u) ? (1u << 18) : 0u;
    r |= (c->ge & 0x00008000u) ? (1u << 17) : 0u;
    r |= (c->ge & 0x00000080u) ? (1u << 16) : 0u;
    return r;
}
AOT_INLINE uint32_t GE_EXPAND(uint32_t v) {
    uint32_t ge = 0;
    ge |= (v & (1u << 19)) ? 0xFF000000u : 0u;
    ge |= (v & (1u << 18)) ? 0x00FF0000u : 0u;
    ge |= (v & (1u << 17)) ? 0x0000FF00u : 0u;
    ge |= (v & (1u << 16)) ? 0x000000FFu : 0u;
    return ge;
}
AOT_INLINE void SETCPSR(AotCtx* c, uint32_t v) {
    c->q = (v >> 27) & 1;
    c->nzcv = v & 0xF0000000u;
    c->jaifm = v & 0x010001DFu;
    c->upper = (c->upper & 0xFFFF0000u) | ((v >> 5) & 1) | (((v >> 9) & 1) << 1);
    c->ge = GE_EXPAND(v);
}
/* FPSCR cumulative exception bits come from the host's sticky floating-point flags, which the
 * translated code raises as it runs (Dynarmic does the same with the guest MXCSR). The backend
 * folds them into fpsr_exc and clears them whenever host code runs in between. */
AOT_INLINE uint32_t HOSTFPFLAGS(void) {
    const int f = fetestexcept(FE_ALL_EXCEPT);
    uint32_t r = 0;
    if (f & FE_INVALID) r |= 0x01u;
    if (f & FE_DIVBYZERO) r |= 0x02u;
    if (f & FE_OVERFLOW) r |= 0x04u;
    if (f & FE_UNDERFLOW) r |= 0x08u;
    if (f & FE_INEXACT) r |= 0x10u;
    return r;
}
AOT_INLINE uint32_t GETFPSCR(const AotCtx* c) {
    return (c->upper & 0x07F70000u) | c->fpsr_nzcv | c->fpsr_exc | HOSTFPFLAGS() | (c->fpsr_qc ? (1u << 27) : 0u);
}
AOT_INLINE void SETFPSCR(AotCtx* c, uint32_t v) {
    c->upper = (c->upper & 0x0000FFFFu) | (v & 0x07F70000u);
    c->fpsr_nzcv = v & 0xF0000000u;
    c->fpsr_qc = (v >> 27) & 1;
    c->fpsr_exc = v & 0x9Fu;
    feclearexcept(FE_ALL_EXCEPT);
}

/* Condition codes (Dynarmic IR::Cond order). */
AOT_INLINE int COND(uint32_t nzcv, int cond) {
    const int n = (nzcv >> 31) & 1, z = (nzcv >> 30) & 1, cf = (nzcv >> 29) & 1, v = (nzcv >> 28) & 1;
    switch (cond) {
        case 0: return z;
        case 1: return !z;
        case 2: return cf;
        case 3: return !cf;
        case 4: return n;
        case 5: return !n;
        case 6: return v;
        case 7: return !v;
        case 8: return cf && !z;
        case 9: return !cf || z;
        case 10: return n == v;
        case 11: return n != v;
        case 12: return !z && n == v;
        case 13: return z || n != v;
        default: return 1;
    }
}

/* ------------------------------------------------------------------------------------------- */
/* Integer */

#define NZ32(r) ((((uint32_t)(r)) & 0x80000000u) | ((uint32_t)(r) == 0 ? 0x40000000u : 0u))
#define NZ64(r) ((uint32_t)(((uint64_t)(r)) >> 32 & 0x80000000u) | ((uint64_t)(r) == 0 ? 0x40000000u : 0u))

AOT_INLINE uint32_t ADD32F(uint32_t a, uint32_t b, uint32_t cin, uint32_t* carry, uint32_t* ovf) {
    const uint64_t s = (uint64_t)a + b + cin;
    const uint32_t r = (uint32_t)s;
    *carry = (uint32_t)(s >> 32);
    *ovf = ((~(a ^ b) & (a ^ r)) >> 31) & 1;
    return r;
}
AOT_INLINE uint64_t ADD64F(uint64_t a, uint64_t b, uint32_t cin, uint32_t* carry, uint32_t* ovf) {
    const uint64_t r1 = a + b;
    const uint64_t r = r1 + cin;
    *carry = (uint32_t)((r1 < a) | (r < r1));
    *ovf = (uint32_t)(((~(a ^ b) & (a ^ r)) >> 63) & 1);
    return r;
}
#define FLAGS4(nz, c, v) ((nz) | ((c) << 29) | ((v) << 28))

AOT_INLINE uint32_t LSL32(uint32_t v, uint8_t s, uint32_t cin, uint32_t* cout) {
    if (s == 0) { *cout = cin; return v; }
    if (s < 32) { *cout = (v >> (32 - s)) & 1; return v << s; }
    *cout = s == 32 ? (v & 1) : 0;
    return 0;
}
AOT_INLINE uint32_t LSR32(uint32_t v, uint8_t s, uint32_t cin, uint32_t* cout) {
    if (s == 0) { *cout = cin; return v; }
    if (s < 32) { *cout = (v >> (s - 1)) & 1; return v >> s; }
    *cout = s == 32 ? (v >> 31) : 0;
    return 0;
}
AOT_INLINE uint32_t ASR32(uint32_t v, uint8_t s, uint32_t cin, uint32_t* cout) {
    if (s == 0) { *cout = cin; return v; }
    if (s < 32) { *cout = (v >> (s - 1)) & 1; return (uint32_t)((int32_t)v >> s); }
    *cout = v >> 31;
    return (uint32_t)((int32_t)v >> 31);
}
AOT_INLINE uint32_t ROR32(uint32_t v, uint8_t s, uint32_t cin, uint32_t* cout) {
    if (s == 0) { *cout = cin; return v; }
    s &= 31;
    const uint32_t r = s ? ((v >> s) | (v << (32 - s))) : v;
    *cout = r >> 31;
    return r;
}
AOT_INLINE uint32_t RRX32(uint32_t v, uint32_t cin, uint32_t* cout) {
    *cout = v & 1;
    return (v >> 1) | (cin << 31);
}
AOT_INLINE uint64_t LSL64(uint64_t v, uint8_t s) { return s < 64 ? v << s : 0; }
AOT_INLINE uint64_t LSR64(uint64_t v, uint8_t s) { return s < 64 ? v >> s : 0; }
AOT_INLINE uint64_t ASR64(uint64_t v, uint8_t s) { return (uint64_t)((int64_t)v >> (s < 63 ? s : 63)); }
AOT_INLINE uint64_t ROR64(uint64_t v, uint8_t s) { s &= 63; return s ? ((v >> s) | (v << (64 - s))) : v; }
AOT_INLINE uint32_t LSLM32(uint32_t v, uint8_t s) { return v << (s & 31); }
AOT_INLINE uint32_t LSRM32(uint32_t v, uint8_t s) { return v >> (s & 31); }
AOT_INLINE uint32_t ASRM32(uint32_t v, uint8_t s) { return (uint32_t)((int32_t)v >> (s & 31)); }
AOT_INLINE uint32_t RORM32(uint32_t v, uint8_t s) { s &= 31; return s ? ((v >> s) | (v << (32 - s))) : v; }
AOT_INLINE uint64_t LSLM64(uint64_t v, uint8_t s) { return v << (s & 63); }
AOT_INLINE uint64_t LSRM64(uint64_t v, uint8_t s) { return v >> (s & 63); }
AOT_INLINE uint64_t ASRM64(uint64_t v, uint8_t s) { return (uint64_t)((int64_t)v >> (s & 63)); }

AOT_INLINE uint32_t CLZ32(uint32_t v) {
    uint32_t n = 0;
    if (!v) return 32;
    while (!(v & 0x80000000u)) { v <<= 1; ++n; }
    return n;
}
AOT_INLINE uint64_t CLZ64(uint64_t v) {
    uint64_t n = 0;
    if (!v) return 64;
    while (!(v & 0x8000000000000000ull)) { v <<= 1; ++n; }
    return n;
}
AOT_INLINE uint32_t SDIV32(uint32_t a, uint32_t b) {
    if (b == 0) return 0;
    if (a == 0x80000000u && b == 0xFFFFFFFFu) return 0x80000000u;
    return (uint32_t)((int32_t)a / (int32_t)b);
}
AOT_INLINE uint32_t UDIV32(uint32_t a, uint32_t b) { return b ? a / b : 0; }
AOT_INLINE uint32_t BSWAP32(uint32_t v) {
    return (v >> 24) | ((v >> 8) & 0xFF00u) | ((v << 8) & 0xFF0000u) | (v << 24);
}
AOT_INLINE uint16_t BSWAP16(uint16_t v) { return (uint16_t)((v >> 8) | (v << 8)); }
AOT_INLINE uint64_t BSWAP64(uint64_t v) {
    return ((uint64_t)BSWAP32((uint32_t)v) << 32) | BSWAP32((uint32_t)(v >> 32));
}
AOT_INLINE uint32_t SSAT_TO(int64_t v, unsigned bits, uint32_t* sat) {
    const int64_t hi = ((int64_t)1 << (bits - 1)) - 1, lo = -((int64_t)1 << (bits - 1));
    if (v > hi) { *sat = 1; return (uint32_t)hi; }
    if (v < lo) { *sat = 1; return (uint32_t)lo; }
    *sat = 0;
    return (uint32_t)v;
}
AOT_INLINE uint32_t USAT_TO(int64_t v, unsigned bits, uint32_t* sat) {
    const int64_t hi = bits >= 32 ? (int64_t)0xFFFFFFFF : (((int64_t)1 << bits) - 1);
    if (v > hi) { *sat = 1; return (uint32_t)hi; }
    if (v < 0) { *sat = 1; return 0; }
    *sat = 0;
    return (uint32_t)v;
}

/* Packed (SIMD within a register) */
AOT_INLINE uint32_t PADDU8(uint32_t a, uint32_t b, uint32_t* ge) {
    uint32_t r = 0, g = 0;
    for (int i = 0; i < 32; i += 8) {
        const uint32_t s = ((a >> i) & 0xFF) + ((b >> i) & 0xFF);
        r |= (s & 0xFF) << i;
        if (s > 0xFF) g |= 0xFFu << i;
    }
    *ge = g;
    return r;
}
AOT_INLINE uint32_t PSUBU8(uint32_t a, uint32_t b, uint32_t* ge) {
    uint32_t r = 0, g = 0;
    for (int i = 0; i < 32; i += 8) {
        const int32_t s = (int32_t)((a >> i) & 0xFF) - (int32_t)((b >> i) & 0xFF);
        r |= ((uint32_t)s & 0xFF) << i;
        if (s >= 0) g |= 0xFFu << i;
    }
    *ge = g;
    return r;
}
AOT_INLINE uint32_t PADDU16(uint32_t a, uint32_t b, uint32_t* ge) {
    uint32_t r = 0, g = 0;
    for (int i = 0; i < 32; i += 16) {
        const uint32_t s = ((a >> i) & 0xFFFF) + ((b >> i) & 0xFFFF);
        r |= (s & 0xFFFF) << i;
        if (s > 0xFFFF) g |= 0xFFFFu << i;
    }
    *ge = g;
    return r;
}
AOT_INLINE uint32_t PSUBU16(uint32_t a, uint32_t b, uint32_t* ge) {
    uint32_t r = 0, g = 0;
    for (int i = 0; i < 32; i += 16) {
        const int32_t s = (int32_t)((a >> i) & 0xFFFF) - (int32_t)((b >> i) & 0xFFFF);
        r |= ((uint32_t)s & 0xFFFF) << i;
        if (s >= 0) g |= 0xFFFFu << i;
    }
    *ge = g;
    return r;
}
AOT_INLINE uint32_t PADDS8(uint32_t a, uint32_t b, uint32_t* ge) {
    uint32_t r = 0, g = 0;
    for (int i = 0; i < 32; i += 8) {
        const int32_t s = (int8_t)(a >> i) + (int8_t)(b >> i);
        r |= ((uint32_t)s & 0xFF) << i;
        if (s >= 0) g |= 0xFFu << i;
    }
    *ge = g;
    return r;
}
AOT_INLINE uint32_t PSUBS8(uint32_t a, uint32_t b, uint32_t* ge) {
    uint32_t r = 0, g = 0;
    for (int i = 0; i < 32; i += 8) {
        const int32_t s = (int8_t)(a >> i) - (int8_t)(b >> i);
        r |= ((uint32_t)s & 0xFF) << i;
        if (s >= 0) g |= 0xFFu << i;
    }
    *ge = g;
    return r;
}
AOT_INLINE uint32_t PADDS16(uint32_t a, uint32_t b, uint32_t* ge) {
    uint32_t r = 0, g = 0;
    for (int i = 0; i < 32; i += 16) {
        const int32_t s = (int16_t)(a >> i) + (int16_t)(b >> i);
        r |= ((uint32_t)s & 0xFFFF) << i;
        if (s >= 0) g |= 0xFFFFu << i;
    }
    *ge = g;
    return r;
}
AOT_INLINE uint32_t PSUBS16(uint32_t a, uint32_t b, uint32_t* ge) {
    uint32_t r = 0, g = 0;
    for (int i = 0; i < 32; i += 16) {
        const int32_t s = (int16_t)(a >> i) - (int16_t)(b >> i);
        r |= ((uint32_t)s & 0xFFFF) << i;
        if (s >= 0) g |= 0xFFFFu << i;
    }
    *ge = g;
    return r;
}
AOT_INLINE uint32_t PSEL(uint32_t ge, uint32_t to, uint32_t from) { return (from & ge) | (to & ~ge); }
AOT_INLINE uint32_t PSATSUBU8(uint32_t a, uint32_t b) {
    uint32_t r = 0;
    for (int i = 0; i < 32; i += 8) {
        const int32_t s = (int32_t)((a >> i) & 0xFF) - (int32_t)((b >> i) & 0xFF);
        r |= (uint32_t)(s < 0 ? 0 : s) << i;
    }
    return r;
}
AOT_INLINE uint32_t PSATADDU8(uint32_t a, uint32_t b) {
    uint32_t r = 0;
    for (int i = 0; i < 32; i += 8) {
        const uint32_t s = ((a >> i) & 0xFF) + ((b >> i) & 0xFF);
        r |= (s > 0xFF ? 0xFFu : s) << i;
    }
    return r;
}
AOT_INLINE uint32_t PSATADDS16(uint32_t a, uint32_t b) {
    uint32_t r = 0;
    for (int i = 0; i < 32; i += 16) {
        int32_t s = (int16_t)(a >> i) + (int16_t)(b >> i);
        s = s > 32767 ? 32767 : s < -32768 ? -32768 : s;
        r |= ((uint32_t)s & 0xFFFF) << i;
    }
    return r;
}
AOT_INLINE uint32_t PSATSUBS16(uint32_t a, uint32_t b) {
    uint32_t r = 0;
    for (int i = 0; i < 32; i += 16) {
        int32_t s = (int16_t)(a >> i) - (int16_t)(b >> i);
        s = s > 32767 ? 32767 : s < -32768 ? -32768 : s;
        r |= ((uint32_t)s & 0xFFFF) << i;
    }
    return r;
}
AOT_INLINE uint32_t PABSDIFFSUMU8(uint32_t a, uint32_t b) {
    uint32_t r = 0;
    for (int i = 0; i < 32; i += 8) {
        const int32_t d = (int32_t)((a >> i) & 0xFF) - (int32_t)((b >> i) & 0xFF);
        r += (uint32_t)(d < 0 ? -d : d);
    }
    return r;
}

/* ------------------------------------------------------------------------------------------- */
/* Scalar floating point, ARM rules for NaNs. fz/dn are FPSCR.FZ and FPSCR.DN. Round to nearest
 * (blocks are generated only for FPSCR.RMode = nearest). */

AOT_INLINE float F32(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }
AOT_INLINE uint32_t U32F(float f) { uint32_t v; memcpy(&v, &f, 4); return v; }
AOT_INLINE double F64(uint64_t v) { double f; memcpy(&f, &v, 8); return f; }
AOT_INLINE uint64_t U64F(double f) { uint64_t v; memcpy(&v, &f, 8); return v; }

#define AOT_NAN32 0x7FC00000u
#define AOT_NAN64 0x7FF8000000000000ull

AOT_INLINE int ISNAN32(uint32_t v) { return (v & 0x7F800000u) == 0x7F800000u && (v & 0x007FFFFFu); }
AOT_INLINE int ISSNAN32(uint32_t v) { return ISNAN32(v) && !(v & 0x00400000u); }
AOT_INLINE int ISNAN64(uint64_t v) {
    return (v & 0x7FF0000000000000ull) == 0x7FF0000000000000ull && (v & 0x000FFFFFFFFFFFFFull);
}
AOT_INLINE int ISSNAN64(uint64_t v) { return ISNAN64(v) && !(v & 0x0008000000000000ull); }

AOT_INLINE uint32_t FTZ32(uint32_t v) {
    return ((v & 0x7F800000u) == 0 && (v & 0x007FFFFFu)) ? (v & 0x80000000u) : v;
}
AOT_INLINE uint64_t FTZ64(uint64_t v) {
    return ((v & 0x7FF0000000000000ull) == 0 && (v & 0x000FFFFFFFFFFFFFull)) ? (v & 0x8000000000000000ull) : v;
}

/* NaN result for 2 inputs per FPProcessNaNs; returns 0 if no input is a NaN. */
AOT_INLINE int NANS2_32(uint32_t a, uint32_t b, int dn, uint32_t* out) {
    uint32_t r;
    if (ISSNAN32(a)) r = a | 0x00400000u;
    else if (ISSNAN32(b)) r = b | 0x00400000u;
    else if (ISNAN32(a)) r = a;
    else if (ISNAN32(b)) r = b;
    else return 0;
    *out = dn ? AOT_NAN32 : r;
    return 1;
}
AOT_INLINE int NANS2_64(uint64_t a, uint64_t b, int dn, uint64_t* out) {
    uint64_t r;
    if (ISSNAN64(a)) r = a | 0x0008000000000000ull;
    else if (ISSNAN64(b)) r = b | 0x0008000000000000ull;
    else if (ISNAN64(a)) r = a;
    else if (ISNAN64(b)) r = b;
    else return 0;
    *out = dn ? AOT_NAN64 : r;
    return 1;
}
AOT_INLINE int NANS3_32(uint32_t a, uint32_t b, uint32_t c, int dn, uint32_t* out) {
    uint32_t r;
    if (ISSNAN32(a)) r = a | 0x00400000u;
    else if (ISSNAN32(b)) r = b | 0x00400000u;
    else if (ISSNAN32(c)) r = c | 0x00400000u;
    else if (ISNAN32(a)) r = a;
    else if (ISNAN32(b)) r = b;
    else if (ISNAN32(c)) r = c;
    else return 0;
    *out = dn ? AOT_NAN32 : r;
    return 1;
}
AOT_INLINE int NANS3_64(uint64_t a, uint64_t b, uint64_t c, int dn, uint64_t* out) {
    uint64_t r;
    if (ISSNAN64(a)) r = a | 0x0008000000000000ull;
    else if (ISSNAN64(b)) r = b | 0x0008000000000000ull;
    else if (ISSNAN64(c)) r = c | 0x0008000000000000ull;
    else if (ISNAN64(a)) r = a;
    else if (ISNAN64(b)) r = b;
    else if (ISNAN64(c)) r = c;
    else return 0;
    *out = dn ? AOT_NAN64 : r;
    return 1;
}
AOT_INLINE uint32_t FIN32(uint32_t r) { return ISNAN32(r) ? AOT_NAN32 : r; }
AOT_INLINE uint64_t FIN64(uint64_t r) { return ISNAN64(r) ? AOT_NAN64 : r; }

/* The fast path computes natively; a NaN result means a NaN input or an invalid operation, and
 * only then are ARM's NaN rules applied (out of line, it is rare). */
static inline uint32_t aot_nan2_32(uint32_t a, uint32_t b, int dn) {
    uint32_t n;
    return NANS2_32(a, b, dn, &n) ? n : AOT_NAN32;
}
static inline uint64_t aot_nan2_64(uint64_t a, uint64_t b, int dn) {
    uint64_t n;
    return NANS2_64(a, b, dn, &n) ? n : AOT_NAN64;
}
#define AOT_FP_BINOP(NAME, OP)                                                                \
    AOT_INLINE uint32_t NAME##32(uint32_t a, uint32_t b, int fz, int dn) {                   \
        float r;                                                                              \
        if (fz) { a = FTZ32(a); b = FTZ32(b); }                                               \
        r = F32(a) OP F32(b);                                                                 \
        if (r != r) return aot_nan2_32(a, b, dn);                                             \
        return fz ? FTZ32(U32F(r)) : U32F(r);                                                 \
    }                                                                                         \
    AOT_INLINE uint64_t NAME##64(uint64_t a, uint64_t b, int fz, int dn) {                   \
        double r;                                                                             \
        if (fz) { a = FTZ64(a); b = FTZ64(b); }                                               \
        r = F64(a) OP F64(b);                                                                 \
        if (r != r) return aot_nan2_64(a, b, dn);                                             \
        return fz ? FTZ64(U64F(r)) : U64F(r);                                                 \
    }
AOT_FP_BINOP(FADD, +)
AOT_FP_BINOP(FSUB, -)
AOT_FP_BINOP(FMUL, *)
AOT_FP_BINOP(FDIV, /)

/* a + b * c, fused. ARM: a quiet NaN addend with inf * 0 gives the default NaN. */
static inline uint32_t aot_nan3_32(uint32_t a, uint32_t b, uint32_t c, int dn) {
    uint32_t n;
    const int inf_zero = (((b & 0x7FFFFFFFu) == 0x7F800000u) && ((c & 0x7FFFFFFFu) == 0)) ||
                         (((c & 0x7FFFFFFFu) == 0x7F800000u) && ((b & 0x7FFFFFFFu) == 0));
    if (ISNAN32(a) && !ISSNAN32(a) && inf_zero) return AOT_NAN32;
    return NANS3_32(a, b, c, dn, &n) ? n : AOT_NAN32;
}
static inline uint64_t aot_nan3_64(uint64_t a, uint64_t b, uint64_t c, int dn) {
    uint64_t n;
    const uint64_t m = 0x7FFFFFFFFFFFFFFFull, inf = 0x7FF0000000000000ull;
    const int inf_zero = (((b & m) == inf) && ((c & m) == 0)) || (((c & m) == inf) && ((b & m) == 0));
    if (ISNAN64(a) && !ISSNAN64(a) && inf_zero) return AOT_NAN64;
    return NANS3_64(a, b, c, dn, &n) ? n : AOT_NAN64;
}
AOT_INLINE uint32_t FMULADD32(uint32_t a, uint32_t b, uint32_t c, int fz, int dn) {
    float r;
    if (fz) { a = FTZ32(a); b = FTZ32(b); c = FTZ32(c); }
    r = fmaf(F32(b), F32(c), F32(a));
    if (r != r) return aot_nan3_32(a, b, c, dn);
    return fz ? FTZ32(U32F(r)) : U32F(r);
}
AOT_INLINE uint64_t FMULADD64(uint64_t a, uint64_t b, uint64_t c, int fz, int dn) {
    double r;
    if (fz) { a = FTZ64(a); b = FTZ64(b); c = FTZ64(c); }
    r = fma(F64(b), F64(c), F64(a));
    if (r != r) return aot_nan3_64(a, b, c, dn);
    return fz ? FTZ64(U64F(r)) : U64F(r);
}
AOT_INLINE uint32_t FMULSUB32(uint32_t a, uint32_t b, uint32_t c, int fz, int dn) {
    return FMULADD32(a, b ^ 0x80000000u, c, fz, dn);
}
AOT_INLINE uint64_t FMULSUB64(uint64_t a, uint64_t b, uint64_t c, int fz, int dn) {
    return FMULADD64(a, b ^ 0x8000000000000000ull, c, fz, dn);
}
AOT_INLINE uint32_t FSQRT32(uint32_t a, int fz, int dn) {
    float r;
    if (fz) a = FTZ32(a);
    r = sqrtf(F32(a));
    if (r != r) return ISNAN32(a) ? (dn ? AOT_NAN32 : (a | 0x00400000u)) : AOT_NAN32;
    return U32F(r);
}
AOT_INLINE uint64_t FSQRT64(uint64_t a, int fz, int dn) {
    double r;
    if (fz) a = FTZ64(a);
    r = sqrt(F64(a));
    if (r != r) return ISNAN64(a) ? (dn ? AOT_NAN64 : (a | 0x0008000000000000ull)) : AOT_NAN64;
    return U64F(r);
}
AOT_INLINE uint32_t FABS32(uint32_t a) { return a & 0x7FFFFFFFu; }
AOT_INLINE uint64_t FABS64(uint64_t a) { return a & 0x7FFFFFFFFFFFFFFFull; }
AOT_INLINE uint32_t FNEG32(uint32_t a) { return a ^ 0x80000000u; }
AOT_INLINE uint64_t FNEG64(uint64_t a) { return a ^ 0x8000000000000000ull; }

/* NZCV from a VFP compare: unordered 0011, equal 0110, less 1000, greater 0010. */
AOT_INLINE uint32_t FCMP32(uint32_t a, uint32_t b, int fz) {
    float x, y;
    if (fz) { a = FTZ32(a); b = FTZ32(b); }
    x = F32(a);
    y = F32(b);
    if (x < y) return 0x80000000u;
    if (x > y) return 0x20000000u;
    if (x == y) return 0x60000000u;
    return 0x30000000u;
}
AOT_INLINE uint32_t FCMP64(uint64_t a, uint64_t b, int fz) {
    double x, y;
    if (fz) { a = FTZ64(a); b = FTZ64(b); }
    x = F64(a);
    y = F64(b);
    if (x < y) return 0x80000000u;
    if (x > y) return 0x20000000u;
    if (x == y) return 0x60000000u;
    return 0x30000000u;
}
AOT_INLINE uint64_t FS2D(uint32_t a, int fz, int dn) {
    if (fz) a = FTZ32(a);
    if (ISNAN32(a)) {
        if (dn) return AOT_NAN64;
        return ((uint64_t)(a & 0x80000000u) << 32) | 0x7FF8000000000000ull | ((uint64_t)(a & 0x003FFFFFu) << 29);
    }
    return U64F((double)F32(a));
}
AOT_INLINE uint32_t FD2S(uint64_t a, int fz, int dn) {
    if (fz) a = FTZ64(a);
    if (ISNAN64(a)) {
        if (dn) return AOT_NAN32;
        return (uint32_t)((a >> 32) & 0x80000000u) | 0x7FC00000u | (uint32_t)((a >> 29) & 0x003FFFFFu);
    }
    {
        uint32_t r = U32F((float)F64(a));
        return fz ? FTZ32(r) : r;
    }
}

/* Float to fixed point with saturation. rm: 0 nearest even, 1 +inf, 2 -inf, 3 zero, 4 nearest away.
 * In-range values go through a native conversion so the host raises the inexact flag as
 * Dynarmic's cvttsd2si does; NaN and out-of-range values raise invalid. */
AOT_INLINE double ROUNDRM(double x, int rm) {
    switch (rm) {
        case 1: return ceil(x);
        case 2: return floor(x);
        case 3: return x;
        case 4: return round(x);
        default: return rint(x);
    }
}
AOT_INLINE uint32_t FTOFIXS32(double x, int fbits, int rm, int is_nan) {
    if (is_nan) { feraiseexcept(FE_INVALID); return 0; }
    x = ROUNDRM(ldexp(x, fbits), rm);
    if (x >= 2147483648.0) { feraiseexcept(FE_INVALID); return 0x7FFFFFFFu; }
    if (x < -2147483648.0) { feraiseexcept(FE_INVALID); return 0x80000000u; }
    return (uint32_t)(int32_t)x;
}
AOT_INLINE uint32_t FTOFIXU32(double x, int fbits, int rm, int is_nan) {
    if (is_nan) { feraiseexcept(FE_INVALID); return 0; }
    x = ROUNDRM(ldexp(x, fbits), rm);
    if (x >= 4294967296.0) { feraiseexcept(FE_INVALID); return 0xFFFFFFFFu; }
    if (x <= -1.0) { feraiseexcept(FE_INVALID); return 0; }
    return (uint32_t)(int64_t)x;
}
AOT_INLINE uint32_t FS2FIXS32(uint32_t a, int fbits, int rm, int fz) {
    if (fz) a = FTZ32(a);
    return FTOFIXS32((double)F32(a), fbits, rm, ISNAN32(a));
}
AOT_INLINE uint32_t FS2FIXU32(uint32_t a, int fbits, int rm, int fz) {
    if (fz) a = FTZ32(a);
    return FTOFIXU32((double)F32(a), fbits, rm, ISNAN32(a));
}
AOT_INLINE uint32_t FD2FIXS32(uint64_t a, int fbits, int rm, int fz) {
    if (fz) a = FTZ64(a);
    return FTOFIXS32(F64(a), fbits, rm, ISNAN64(a));
}
AOT_INLINE uint32_t FD2FIXU32(uint64_t a, int fbits, int rm, int fz) {
    if (fz) a = FTZ64(a);
    return FTOFIXU32(F64(a), fbits, rm, ISNAN64(a));
}
/* Fixed to float, round to nearest (the only mode generated). */
AOT_INLINE uint32_t FFIXS2S(uint32_t v, int fbits, int fz) {
    uint32_t r = U32F((float)ldexp((double)(int32_t)v, -fbits));
    return fz ? FTZ32(r) : r;
}
AOT_INLINE uint32_t FFIXU2S(uint32_t v, int fbits, int fz) {
    uint32_t r = U32F((float)ldexp((double)v, -fbits));
    return fz ? FTZ32(r) : r;
}
AOT_INLINE uint64_t FFIXS2D(uint32_t v, int fbits) { return U64F(ldexp((double)(int32_t)v, -fbits)); }
AOT_INLINE uint64_t FFIXU2D(uint32_t v, int fbits) { return U64F(ldexp((double)v, -fbits)); }

/* ------------------------------------------------------------------------------------------- */
/* Vectors (128-bit, little-endian lanes) */

#define V_LANES(T, N) T l[N]
#define V_FROM(v, arr) memcpy((arr), &(v), 16)
#define V_TO(arr) aot_v_to(arr)
AOT_INLINE V128 aot_v_to(const void* p) { V128 v; memcpy(&v, p, 16); return v; }
AOT_INLINE V128 VMAKE(uint64_t lo, uint64_t hi) { V128 v; v.lo = lo; v.hi = hi; return v; }
AOT_INLINE V128 VAND(V128 a, V128 b) { return VMAKE(a.lo & b.lo, a.hi & b.hi); }
AOT_INLINE V128 VANDNOT(V128 a, V128 b) { return VMAKE(a.lo & ~b.lo, a.hi & ~b.hi); }
AOT_INLINE V128 VOR(V128 a, V128 b) { return VMAKE(a.lo | b.lo, a.hi | b.hi); }
AOT_INLINE V128 VEOR(V128 a, V128 b) { return VMAKE(a.lo ^ b.lo, a.hi ^ b.hi); }
AOT_INLINE V128 VNOT(V128 a) { return VMAKE(~a.lo, ~a.hi); }
AOT_INLINE V128 VZEROUPPER(V128 a) { return VMAKE(a.lo, 0); }
AOT_INLINE V128 VZERO(void) { return VMAKE(0, 0); }
AOT_INLINE V128 VBCAST8(uint8_t x) { const uint64_t v = 0x0101010101010101ull * x; return VMAKE(v, v); }
AOT_INLINE V128 VBCAST16(uint16_t x) { const uint64_t v = 0x0001000100010001ull * x; return VMAKE(v, v); }
AOT_INLINE V128 VBCAST32(uint32_t x) { const uint64_t v = ((uint64_t)x << 32) | x; return VMAKE(v, v); }
AOT_INLINE V128 VBCAST64(uint64_t x) { return VMAKE(x, x); }
AOT_INLINE V128 VBCASTLO8(uint8_t x) { return VMAKE(0x0101010101010101ull * x, 0); }
AOT_INLINE V128 VBCASTLO16(uint16_t x) { return VMAKE(0x0001000100010001ull * x, 0); }
AOT_INLINE V128 VBCASTLO32(uint32_t x) { return VMAKE(((uint64_t)x << 32) | x, 0); }

AOT_INLINE uint8_t VGET8(V128 v, uint8_t i) { uint8_t l[16]; V_FROM(v, l); return l[i & 15]; }
AOT_INLINE uint16_t VGET16(V128 v, uint8_t i) { uint16_t l[8]; V_FROM(v, l); return l[i & 7]; }
AOT_INLINE uint32_t VGET32(V128 v, uint8_t i) { uint32_t l[4]; V_FROM(v, l); return l[i & 3]; }
AOT_INLINE uint64_t VGET64(V128 v, uint8_t i) { return (i & 1) ? v.hi : v.lo; }
AOT_INLINE V128 VSET8(V128 v, uint8_t i, uint8_t x) { uint8_t l[16]; V_FROM(v, l); l[i & 15] = x; return V_TO(l); }
AOT_INLINE V128 VSET16(V128 v, uint8_t i, uint16_t x) { uint16_t l[8]; V_FROM(v, l); l[i & 7] = x; return V_TO(l); }
AOT_INLINE V128 VSET32(V128 v, uint8_t i, uint32_t x) { uint32_t l[4]; V_FROM(v, l); l[i & 3] = x; return V_TO(l); }
AOT_INLINE V128 VSET64(V128 v, uint8_t i, uint64_t x) { if (i & 1) v.hi = x; else v.lo = x; return v; }

#define AOT_V_LANEWISE(NAME, T, N, EXPR)                                  \
    AOT_INLINE V128 NAME(V128 a, V128 b) {                                \
        T x[N], y[N];                                                     \
        int i;                                                            \
        V_FROM(a, x);                                                     \
        V_FROM(b, y);                                                     \
        for (i = 0; i < N; ++i) x[i] = (T)(EXPR);                         \
        return V_TO(x);                                                   \
    }
AOT_V_LANEWISE(VADD8, uint8_t, 16, x[i] + y[i])
AOT_V_LANEWISE(VADD16, uint16_t, 8, x[i] + y[i])
AOT_V_LANEWISE(VADD32, uint32_t, 4, x[i] + y[i])
AOT_V_LANEWISE(VADD64, uint64_t, 2, x[i] + y[i])
AOT_V_LANEWISE(VSUB8, uint8_t, 16, x[i] - y[i])
AOT_V_LANEWISE(VSUB16, uint16_t, 8, x[i] - y[i])
AOT_V_LANEWISE(VSUB32, uint32_t, 4, x[i] - y[i])
AOT_V_LANEWISE(VSUB64, uint64_t, 2, x[i] - y[i])
AOT_V_LANEWISE(VEQ8, uint8_t, 16, x[i] == y[i] ? 0xFF : 0)

/* Zero-extend the lanes of the lower 64 bits to twice their width. */
AOT_INLINE V128 VZEXT8(V128 a) { uint8_t x[16]; uint16_t r[8]; int i; V_FROM(a, x); for (i = 0; i < 8; ++i) r[i] = x[i]; return V_TO(r); }
AOT_INLINE V128 VZEXT16(V128 a) { uint16_t x[8]; uint32_t r[4]; int i; V_FROM(a, x); for (i = 0; i < 4; ++i) r[i] = x[i]; return V_TO(r); }
AOT_INLINE V128 VZEXT32(V128 a) { return VMAKE(a.lo & 0xFFFFFFFFull, a.lo >> 32); }
AOT_INLINE V128 VSHL64(V128 a, uint8_t s) { return s >= 64 ? VZERO() : VMAKE(a.lo << s, a.hi << s); }
AOT_INLINE V128 VSHR64(V128 a, uint8_t s) { return s >= 64 ? VZERO() : VMAKE(a.lo >> s, a.hi >> s); }
AOT_INLINE V128 VSHL32(V128 a, uint8_t s) { uint32_t x[4]; int i; V_FROM(a, x); for (i = 0; i < 4; ++i) x[i] = s >= 32 ? 0 : x[i] << s; return V_TO(x); }
AOT_INLINE V128 VSHR32(V128 a, uint8_t s) { uint32_t x[4]; int i; V_FROM(a, x); for (i = 0; i < 4; ++i) x[i] = s >= 32 ? 0 : x[i] >> s; return V_TO(x); }
/* More lane-wise operations (Dynarmic semantics: shifts by the lane width or more give 0, or the
 * sign for arithmetic shifts; saturating operations set FPSCR.QC). */
#define AOT_V_SHIFT(NAME, T, N, EXPR)                                     \
    AOT_INLINE V128 NAME(V128 a, uint8_t s) {                             \
        T x[N];                                                           \
        int i;                                                            \
        V_FROM(a, x);                                                     \
        for (i = 0; i < N; ++i) x[i] = (T)(EXPR);                         \
        return V_TO(x);                                                   \
    }
AOT_V_SHIFT(VSHL8, uint8_t, 16, s >= 8 ? 0 : x[i] << s)
AOT_V_SHIFT(VSHR8, uint8_t, 16, s >= 8 ? 0 : x[i] >> s)
AOT_V_SHIFT(VSHL16, uint16_t, 8, s >= 16 ? 0 : x[i] << s)
AOT_V_SHIFT(VSHR16, uint16_t, 8, s >= 16 ? 0 : x[i] >> s)
AOT_V_SHIFT(VSAR8, int8_t, 16, x[i] >> (s >= 8 ? 7 : s))
AOT_V_SHIFT(VSAR16, int16_t, 8, x[i] >> (s >= 16 ? 15 : s))
AOT_V_SHIFT(VSAR32, int32_t, 4, x[i] >> (s >= 32 ? 31 : s))
AOT_V_SHIFT(VSAR64, int64_t, 2, x[i] >> (s >= 64 ? 63 : s))
AOT_V_LANEWISE(VEQ16, uint16_t, 8, x[i] == y[i] ? 0xFFFF : 0)
AOT_V_LANEWISE(VEQ32, uint32_t, 4, x[i] == y[i] ? 0xFFFFFFFFu : 0)
AOT_V_LANEWISE(VEQ64, uint64_t, 2, x[i] == y[i] ? ~0ull : 0)
AOT_V_LANEWISE(VMUL8, uint8_t, 16, x[i] * y[i])
AOT_V_LANEWISE(VMUL16, uint16_t, 8, (uint32_t)x[i] * y[i])
AOT_V_LANEWISE(VMUL32, uint32_t, 4, x[i] * y[i])
AOT_V_LANEWISE(VMUL64, uint64_t, 2, x[i] * y[i])
AOT_V_LANEWISE(VHADDS8, int8_t, 16, ((int32_t)x[i] + y[i]) >> 1)
AOT_V_LANEWISE(VHADDS16, int16_t, 8, ((int32_t)x[i] + y[i]) >> 1)
AOT_V_LANEWISE(VHADDS32, int32_t, 4, ((int64_t)x[i] + y[i]) >> 1)
AOT_V_LANEWISE(VHADDU8, uint8_t, 16, ((uint32_t)x[i] + y[i]) >> 1)
AOT_V_LANEWISE(VHADDU16, uint16_t, 8, ((uint32_t)x[i] + y[i]) >> 1)
AOT_V_LANEWISE(VHADDU32, uint32_t, 4, ((uint64_t)x[i] + y[i]) >> 1)
AOT_V_LANEWISE(VRHADDU8, uint8_t, 16, ((uint32_t)x[i] + y[i] + 1) >> 1)
AOT_V_LANEWISE(VRHADDU16, uint16_t, 8, ((uint32_t)x[i] + y[i] + 1) >> 1)
AOT_V_LANEWISE(VRHADDU32, uint32_t, 4, ((uint64_t)x[i] + y[i] + 1) >> 1)
AOT_V_LANEWISE(VRHADDS8, int8_t, 16, ((int32_t)x[i] + y[i] + 1) >> 1)
AOT_V_LANEWISE(VRHADDS16, int16_t, 8, ((int32_t)x[i] + y[i] + 1) >> 1)
AOT_V_LANEWISE(VRHADDS32, int32_t, 4, ((int64_t)x[i] + y[i] + 1) >> 1)
AOT_V_LANEWISE(VMAXS8, int8_t, 16, x[i] > y[i] ? x[i] : y[i])
AOT_V_LANEWISE(VMAXS16, int16_t, 8, x[i] > y[i] ? x[i] : y[i])
AOT_V_LANEWISE(VMAXS32, int32_t, 4, x[i] > y[i] ? x[i] : y[i])
AOT_V_LANEWISE(VMAXU8, uint8_t, 16, x[i] > y[i] ? x[i] : y[i])
AOT_V_LANEWISE(VMAXU16, uint16_t, 8, x[i] > y[i] ? x[i] : y[i])
AOT_V_LANEWISE(VMAXU32, uint32_t, 4, x[i] > y[i] ? x[i] : y[i])
AOT_V_LANEWISE(VMINS8, int8_t, 16, x[i] < y[i] ? x[i] : y[i])
AOT_V_LANEWISE(VMINS16, int16_t, 8, x[i] < y[i] ? x[i] : y[i])
AOT_V_LANEWISE(VMINS32, int32_t, 4, x[i] < y[i] ? x[i] : y[i])
AOT_V_LANEWISE(VMINU8, uint8_t, 16, x[i] < y[i] ? x[i] : y[i])
AOT_V_LANEWISE(VMINU16, uint16_t, 8, x[i] < y[i] ? x[i] : y[i])
AOT_V_LANEWISE(VMINU32, uint32_t, 4, x[i] < y[i] ? x[i] : y[i])
AOT_V_LANEWISE(VABDU8, uint8_t, 16, x[i] > y[i] ? x[i] - y[i] : y[i] - x[i])
AOT_V_LANEWISE(VABDU16, uint16_t, 8, x[i] > y[i] ? x[i] - y[i] : y[i] - x[i])
AOT_V_LANEWISE(VABDU32, uint32_t, 4, x[i] > y[i] ? x[i] - y[i] : y[i] - x[i])
AOT_V_LANEWISE(VABDS8, int8_t, 16, x[i] > y[i] ? x[i] - y[i] : y[i] - x[i])
AOT_V_LANEWISE(VABDS16, int16_t, 8, x[i] > y[i] ? x[i] - y[i] : y[i] - x[i])
AOT_V_LANEWISE(VABDS32, int32_t, 4, x[i] > y[i] ? x[i] - y[i] : y[i] - x[i])

#define AOT_V_SAT(NAME, T, N, WIDE, LO, HI, EXPR)                         \
    AOT_INLINE V128 NAME(V128 a, V128 b, uint32_t* qc) {                  \
        T x[N], y[N];                                                     \
        int i;                                                            \
        V_FROM(a, x);                                                     \
        V_FROM(b, y);                                                     \
        for (i = 0; i < N; ++i) {                                         \
            WIDE r = (WIDE)(EXPR);                                        \
            if (r < (WIDE)(LO)) { r = (WIDE)(LO); *qc = 1; }              \
            if (r > (WIDE)(HI)) { r = (WIDE)(HI); *qc = 1; }              \
            x[i] = (T)r;                                                  \
        }                                                                 \
        return V_TO(x);                                                   \
    }
AOT_V_SAT(VUQADD8, uint8_t, 16, int32_t, 0, 0xFF, (int32_t)x[i] + y[i])
AOT_V_SAT(VUQADD16, uint16_t, 8, int32_t, 0, 0xFFFF, (int32_t)x[i] + y[i])
AOT_V_SAT(VUQADD32, uint32_t, 4, int64_t, 0, 0xFFFFFFFFll, (int64_t)x[i] + y[i])
AOT_V_SAT(VUQSUB8, uint8_t, 16, int32_t, 0, 0xFF, (int32_t)x[i] - y[i])
AOT_V_SAT(VUQSUB16, uint16_t, 8, int32_t, 0, 0xFFFF, (int32_t)x[i] - y[i])
AOT_V_SAT(VUQSUB32, uint32_t, 4, int64_t, 0, 0xFFFFFFFFll, (int64_t)x[i] - y[i])
AOT_V_SAT(VSQADD8, int8_t, 16, int32_t, -128, 127, (int32_t)x[i] + y[i])
AOT_V_SAT(VSQADD16, int16_t, 8, int32_t, -32768, 32767, (int32_t)x[i] + y[i])
AOT_V_SAT(VSQADD32, int32_t, 4, int64_t, -2147483648ll, 2147483647ll, (int64_t)x[i] + y[i])
AOT_V_SAT(VSQSUB8, int8_t, 16, int32_t, -128, 127, (int32_t)x[i] - y[i])
AOT_V_SAT(VSQSUB16, int16_t, 8, int32_t, -32768, 32767, (int32_t)x[i] - y[i])
AOT_V_SAT(VSQSUB32, int32_t, 4, int64_t, -2147483648ll, 2147483647ll, (int64_t)x[i] - y[i])

AOT_INLINE V128 VSEXT8(V128 a) { int8_t x[16]; int16_t r[8]; int i; V_FROM(a, x); for (i = 0; i < 8; ++i) r[i] = x[i]; return V_TO(r); }
AOT_INLINE V128 VSEXT16(V128 a) { int16_t x[8]; int32_t r[4]; int i; V_FROM(a, x); for (i = 0; i < 4; ++i) r[i] = x[i]; return V_TO(r); }
AOT_INLINE V128 VSEXT32(V128 a) { return VMAKE((uint64_t)(int64_t)(int32_t)a.lo, (uint64_t)(int64_t)(int32_t)(a.lo >> 32)); }
/* Narrow: the low half of each lane into the lower 64 bits; upper half zero. */
AOT_INLINE V128 VNARROW16(V128 a) { uint16_t x[8]; uint8_t r[16]; int i; V_FROM(a, x); memset(r, 0, 16); for (i = 0; i < 8; ++i) r[i] = (uint8_t)x[i]; return V_TO(r); }
AOT_INLINE V128 VNARROW32(V128 a) { uint32_t x[4]; uint16_t r[8]; int i; V_FROM(a, x); memset(r, 0, 16); for (i = 0; i < 4; ++i) r[i] = (uint16_t)x[i]; return V_TO(r); }
AOT_INLINE V128 VNARROW64(V128 a) { return VMAKE((a.lo & 0xFFFFFFFFull) | (a.hi << 32), 0); }
/* (b:a) >> pos bits, pos a multiple of 8. */
AOT_INLINE V128 VEXTRACT(V128 a, V128 b, uint8_t pos) {
    uint8_t x[32], r[16];
    memcpy(x, &a, 16);
    memcpy(x + 16, &b, 16);
    memcpy(r, x + (pos / 8), 16);
    return V_TO(r);
}
AOT_INLINE V128 VEXTRACTLO(V128 a, V128 b, uint8_t pos) {
    uint8_t x[16], r[16];
    memcpy(x, &a.lo, 8);
    memcpy(x + 8, &b.lo, 8);
    memset(r, 0, 16);
    memcpy(r, x + (pos / 8), 8);
    return V_TO(r);
}
AOT_INLINE V128 VBCASTEL8(V128 a, uint8_t i) { return VBCAST8(VGET8(a, i)); }
AOT_INLINE V128 VBCASTEL16(V128 a, uint8_t i) { return VBCAST16(VGET16(a, i)); }
AOT_INLINE V128 VBCASTEL32(V128 a, uint8_t i) { return VBCAST32(VGET32(a, i)); }
AOT_INLINE V128 VREVLONG32(V128 a) { return VMAKE((a.lo >> 32) | (a.lo << 32), (a.hi >> 32) | (a.hi << 32)); }

/* Pairwise add of the lower 64 bits of a then b (8-bit lanes); upper half zero. */
AOT_INLINE V128 VPADDLO8(V128 a, V128 b) {
    uint8_t x[16], y[16], r[16];
    int i;
    V_FROM(a, x);
    V_FROM(b, y);
    memset(r, 0, sizeof(r));
    for (i = 0; i < 4; ++i) {
        r[i] = (uint8_t)(x[2 * i] + x[2 * i + 1]);
        r[4 + i] = (uint8_t)(y[2 * i] + y[2 * i + 1]);
    }
    return V_TO(r);
}

/* SSAT/USAT: saturate a signed value to n bits; *ovf = 1 if it was saturated (sets Q). */
AOT_INLINE uint32_t SSATN(uint32_t v, uint8_t n, uint32_t* ovf) {
    const int64_t hi = ((int64_t)1 << (n - 1)) - 1, lo = -((int64_t)1 << (n - 1));
    const int64_t x = (int32_t)v;
    *ovf = 0;
    if (x > hi) { *ovf = 1; return (uint32_t)hi; }
    if (x < lo) { *ovf = 1; return (uint32_t)lo; }
    return v;
}
AOT_INLINE uint32_t USATN(uint32_t v, uint8_t n, uint32_t* ovf) {
    const int64_t hi = n >= 32 ? (int64_t)0xFFFFFFFF : (((int64_t)1 << n) - 1);
    const int64_t x = (int32_t)v;
    *ovf = 0;
    if (x > hi) { *ovf = 1; return (uint32_t)hi; }
    if (x < 0) { *ovf = 1; return 0; }
    return v;
}

#define AOT_V_UNARY(NAME, T, N, EXPR)                                     \
    AOT_INLINE V128 NAME(V128 a) {                                        \
        T x[N];                                                           \
        int i;                                                            \
        V_FROM(a, x);                                                     \
        for (i = 0; i < N; ++i) x[i] = (T)(EXPR);                         \
        return V_TO(x);                                                   \
    }
AOT_V_UNARY(VABS8, int8_t, 16, x[i] < 0 ? -x[i] : x[i])
AOT_V_UNARY(VABS16, int16_t, 8, x[i] < 0 ? -x[i] : x[i])
AOT_V_UNARY(VABS32, int32_t, 4, x[i] < 0 ? (int32_t)(0u - (uint32_t)x[i]) : x[i])
AOT_V_UNARY(VABS64, int64_t, 2, x[i] < 0 ? (int64_t)(0ull - (uint64_t)x[i]) : x[i])

#define AOT_V_PADDW(NAME, TS, NS, TD)                                     \
    AOT_INLINE V128 NAME(V128 a) {                                        \
        TS x[NS];                                                         \
        TD r[NS / 2];                                                     \
        int i;                                                            \
        V_FROM(a, x);                                                     \
        for (i = 0; i < NS / 2; ++i) r[i] = (TD)((TD)x[2 * i] + (TD)x[2 * i + 1]); \
        return V_TO(r);                                                   \
    }
AOT_V_PADDW(VPADDLS8, int8_t, 16, int16_t)
AOT_V_PADDW(VPADDLS16, int16_t, 8, int32_t)
AOT_V_PADDW(VPADDLS32, int32_t, 4, int64_t)
AOT_V_PADDW(VPADDLU8, uint8_t, 16, uint16_t)
AOT_V_PADDW(VPADDLU16, uint16_t, 8, uint32_t)
AOT_V_PADDW(VPADDLU32, uint32_t, 4, uint64_t)

/* VSHL by register: per-lane signed shift amount from the low byte of b. */
#define AOT_V_VSHIFT(NAME, T, U, N, BITS)                                 \
    AOT_INLINE V128 NAME(V128 a, V128 b) {                                \
        T x[N], y[N];                                                     \
        int i;                                                            \
        V_FROM(a, x);                                                     \
        V_FROM(b, y);                                                     \
        for (i = 0; i < N; ++i) {                                         \
            const int s = (int8_t)(y[i] & 0xFF);                          \
            if (s >= BITS) x[i] = 0;                                      \
            else if (s >= 0) x[i] = (T)((U)x[i] << s);                    \
            else if (s <= -BITS) x[i] = (T)(x[i] < 0 ? -1 : 0);           \
            else x[i] = (T)(x[i] >> -s);                                  \
        }                                                                 \
        return V_TO(x);                                                   \
    }
AOT_V_VSHIFT(VSSHL8, int8_t, uint8_t, 16, 8)
AOT_V_VSHIFT(VSSHL16, int16_t, uint16_t, 8, 16)
AOT_V_VSHIFT(VSSHL32, int32_t, uint32_t, 4, 32)
AOT_V_VSHIFT(VSSHL64, int64_t, uint64_t, 2, 64)

/* Saturating narrows into the lower 64 bits (upper half zero); saturation sets QC. */
#define AOT_V_QNARROW(NAME, TS, NS, TD, LO, HI)                           \
    AOT_INLINE V128 NAME(V128 a, uint32_t* qc) {                          \
        TS x[NS];                                                         \
        TD r[NS * 2];                                                     \
        int i;                                                            \
        V_FROM(a, x);                                                     \
        memset(r, 0, sizeof(r));                                          \
        for (i = 0; i < NS; ++i) {                                        \
            if (x[i] < (TS)(LO)) { r[i] = (TD)(LO); *qc = 1; }            \
            else if (x[i] > (TS)(HI)) { r[i] = (TD)(HI); *qc = 1; }       \
            else r[i] = (TD)x[i];                                         \
        }                                                                 \
        return V_TO(r);                                                   \
    }
AOT_V_QNARROW(VQMOVNS16, int16_t, 8, int8_t, -128, 127)
AOT_V_QNARROW(VQMOVNS32, int32_t, 4, int16_t, -32768, 32767)
AOT_V_QNARROW(VQMOVNS64, int64_t, 2, int32_t, -2147483647ll - 1, 2147483647ll)
AOT_V_QNARROW(VQMOVUNS16, int16_t, 8, uint8_t, 0, 255)
AOT_V_QNARROW(VQMOVUNS32, int32_t, 4, uint16_t, 0, 65535)
AOT_V_QNARROW(VQMOVUNS64, int64_t, 2, uint32_t, 0, 4294967295ll)
AOT_V_QNARROW(VQMOVNU16, uint16_t, 8, uint8_t, 0, 255)
AOT_V_QNARROW(VQMOVNU32, uint32_t, 4, uint16_t, 0, 65535)
AOT_V_QNARROW(VQMOVNU64, uint64_t, 2, uint32_t, 0, 4294967295ull)

/* Single-precision vector arithmetic, per lane with the scalar helpers. */
#define AOT_FPV_BINOP(NAME, OP)                                           \
    AOT_INLINE V128 NAME(V128 a, V128 b, int fz, int dn) {                \
        uint32_t x[4], y[4];                                              \
        int i;                                                            \
        V_FROM(a, x);                                                     \
        V_FROM(b, y);                                                     \
        for (i = 0; i < 4; ++i) x[i] = OP(x[i], y[i], fz, dn);            \
        return V_TO(x);                                                   \
    }
AOT_FPV_BINOP(FVADD32, FADD32)
AOT_FPV_BINOP(FVSUB32, FSUB32)
AOT_FPV_BINOP(FVMUL32, FMUL32)
/* VMAX/VMIN.F32: NaN in, NaN out; +0 is larger than -0. */
AOT_INLINE uint32_t FMAX32(uint32_t a, uint32_t b, int fz, int dn) {
    float x, y;
    if (fz) { a = FTZ32(a); b = FTZ32(b); }
    if (ISNAN32(a) || ISNAN32(b)) return aot_nan2_32(a, b, dn);
    x = F32(a);
    y = F32(b);
    if (x == y) return a & b;  /* equal: only zeros differ, and +0 & -0 = +0 */
    return x > y ? a : b;
}
AOT_INLINE uint32_t FMIN32(uint32_t a, uint32_t b, int fz, int dn) {
    float x, y;
    if (fz) { a = FTZ32(a); b = FTZ32(b); }
    if (ISNAN32(a) || ISNAN32(b)) return aot_nan2_32(a, b, dn);
    x = F32(a);
    y = F32(b);
    if (x == y) return a | b;  /* -0 | +0 = -0 */
    return x < y ? a : b;
}
AOT_FPV_BINOP(FVMAX32, FMAX32)
AOT_FPV_BINOP(FVMIN32, FMIN32)
AOT_INLINE V128 FVFIXS2S(V128 a, int fbits, int fz) {
    uint32_t x[4];
    int i;
    V_FROM(a, x);
    for (i = 0; i < 4; ++i) x[i] = FFIXS2S(x[i], fbits, fz);
    return V_TO(x);
}
AOT_INLINE V128 FVFIXU2S(V128 a, int fbits, int fz) {
    uint32_t x[4];
    int i;
    V_FROM(a, x);
    for (i = 0; i < 4; ++i) x[i] = FFIXU2S(x[i], fbits, fz);
    return V_TO(x);
}
/* VCVT.S32/U32.F32 (vector): as Dynarmic's SSE4.1 path. Scale by 2^fbits in single precision,
 * round with rm (see ROUNDRM), NaN gives 0, out-of-range values saturate. The standard FPSCR's
 * flags are not kept (Dynarmic drops them as well). */
AOT_INLINE uint32_t aot_vtofix32(uint32_t a, int fbits, int rm, int fz, int is_unsigned) {
    float f;
    double r;
    if (fz) a = FTZ32(a);
    if (ISNAN32(a)) return 0;
    f = F32(a);
    if (fbits) f *= (float)ldexp(1.0, fbits);
    r = ROUNDRM((double)f, rm);
    if (is_unsigned) {
        if (r >= 4294967296.0) return 0xFFFFFFFFu;
        if (r <= 0.0) return 0;
        return (uint32_t)(int64_t)r;
    }
    if (r >= 2147483648.0) return 0x7FFFFFFFu;
    if (r < -2147483648.0) return 0x80000000u;
    return (uint32_t)(int32_t)r;
}
AOT_INLINE V128 FVTOFIXS32(V128 a, int fbits, int rm, int fz) {
    uint32_t x[4];
    int i;
    V_FROM(a, x);
    for (i = 0; i < 4; ++i) x[i] = aot_vtofix32(x[i], fbits, rm, fz, 0);
    return V_TO(x);
}
AOT_INLINE V128 FVTOFIXU32(V128 a, int fbits, int rm, int fz) {
    uint32_t x[4];
    int i;
    V_FROM(a, x);
    for (i = 0; i < 4; ++i) x[i] = aot_vtofix32(x[i], fbits, rm, fz, 1);
    return V_TO(x);
}

/* VRECPE.F32 and VRSQRTE.F32 with the standard FPSCR (flush to zero, default NaN), as Dynarmic's
 * FPRecipEstimate and FPRSqrtEstimate. Tables: Dynarmic's RecipEstimate and RecipSqrtEstimate. */
static const uint8_t aot_recip_lut[256] = {
    255, 253, 251, 249, 247, 245, 243, 241, 240, 238, 236, 234, 232, 230, 229, 227,
    225, 223, 221, 220, 218, 216, 215, 213, 211, 210, 208, 206, 205, 203, 201, 200,
    198, 197, 195, 194, 192, 191, 189, 188, 186, 185, 183, 182, 180, 179, 177, 176,
    174, 173, 172, 170, 169, 167, 166, 165, 163, 162, 161, 159, 158, 157, 156, 154,
    153, 152, 150, 149, 148, 147, 145, 144, 143, 142, 141, 139, 138, 137, 136, 135,
    134, 132, 131, 130, 129, 128, 127, 126, 124, 123, 122, 121, 120, 119, 118, 117,
    116, 115, 114, 113, 112, 111, 110, 109, 108, 107, 106, 105, 104, 103, 102, 101,
    100,  99,  98,  97,  96,  95,  94,  93,  92,  91,  90,  89,  88,  88,  87,  86,
     85,  84,  83,  82,  81,  81,  80,  79,  78,  77,  76,  75,  75,  74,  73,  72,
     71,  70,  70,  69,  68,  67,  66,  66,  65,  64,  63,  63,  62,  61,  60,  59,
     59,  58,  57,  56,  56,  55,  54,  53,  53,  52,  51,  51,  50,  49,  48,  48,
     47,  46,  46,  45,  44,  44,  43,  42,  42,  41,  40,  40,  39,  38,  38,  37,
     36,  36,  35,  34,  34,  33,  32,  32,  31,  30,  30,  29,  29,  28,  27,  27,
     26,  26,  25,  24,  24,  23,  23,  22,  21,  21,  20,  20,  19,  18,  18,  17,
     17,  16,  16,  15,  15,  14,  13,  13,  12,  12,  11,  11,  10,  10,   9,   9,
      8,   7,   7,   6,   6,   5,   5,   4,   4,   3,   3,   2,   2,   1,   1,   0
};
/* Indexed 128..511 (u0.9 input in [0.25, 1.0)); entries below 128 are not used. */
static const uint8_t aot_rsqrt_lut[512] = {
      0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
      0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
      0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
      0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
      0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
      0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
      0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
      0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
    255, 253, 251, 249, 247, 245, 243, 242, 240, 238, 236, 234, 233, 231, 229, 228,
    226, 224, 223, 221, 219, 218, 216, 215, 213, 212, 210, 209, 207, 206, 204, 203,
    201, 200, 198, 197, 196, 194, 193, 192, 190, 189, 188, 186, 185, 184, 183, 181,
    180, 179, 178, 176, 175, 174, 173, 172, 170, 169, 168, 167, 166, 165, 164, 163,
    162, 160, 159, 158, 157, 156, 155, 154, 153, 152, 151, 150, 149, 148, 147, 146,
    145, 144, 143, 142, 141, 140, 140, 139, 138, 137, 136, 135, 134, 133, 132, 131,
    131, 130, 129, 128, 127, 126, 126, 125, 124, 123, 122, 121, 121, 120, 119, 118,
    118, 117, 116, 115, 114, 114, 113, 112, 111, 111, 110, 109, 109, 108, 107, 106,
    105, 105, 104, 104, 103, 103, 101, 101, 100, 100,  99,  99,  97,  97,  96,  96,
     95,  95,  93,  93,  92,  92,  91,  91,  90,  90,  88,  88,  87,  87,  86,  86,
     85,  85,  84,  84,  82,  82,  81,  81,  80,  80,  79,  79,  78,  78,  77,  77,
     76,  76,  75,  75,  74,  74,  72,  72,  71,  71,  70,  70,  69,  69,  68,  68,
     67,  67,  66,  66,  65,  65,  64,  64,  63,  63,  62,  62,  61,  61,  60,  60,
     60,  60,  59,  59,  58,  58,  57,  57,  56,  56,  55,  55,  54,  54,  53,  53,
     52,  52,  51,  51,  51,  51,  50,  50,  49,  49,  48,  48,  47,  47,  46,  46,
     46,  46,  45,  45,  44,  44,  43,  43,  42,  42,  42,  42,  41,  41,  40,  40,
     39,  39,  38,  38,  38,  38,  37,  37,  36,  36,  35,  35,  35,  35,  34,  34,
     33,  33,  33,  33,  32,  32,  31,  31,  30,  30,  30,  30,  29,  29,  28,  28,
     28,  28,  27,  27,  26,  26,  26,  26,  25,  25,  24,  24,  24,  24,  23,  23,
     22,  22,  22,  22,  21,  21,  20,  20,  20,  20,  19,  19,  19,  19,  18,  18,
     17,  17,  17,  17,  16,  16,  16,  16,  15,  15,  14,  14,  14,  14,  13,  13,
     13,  13,  12,  12,  11,  11,  11,  11,  10,  10,  10,  10,   9,   9,   9,   9,
      8,   8,   8,   8,   7,   7,   6,   6,   6,   6,   5,   5,   5,   5,   4,   4,
      4,   4,   3,   3,   3,   3,   2,   2,   2,   2,   1,   1,   1,   1,   0,   0
};
AOT_INLINE uint32_t aot_recpe32(uint32_t a) {
    const uint32_t sign = a & 0x80000000u;
    const uint32_t e = (a >> 23) & 0xFFu;
    const uint32_t m = a & 0x7FFFFFu;
    int exp, rexp;
    if (e == 0xFFu) return m ? AOT_NAN32 : sign;   /* NaN: default NaN; infinity: zero */
    if (e == 0) return sign | 0x7F800000u;          /* zero or flushed denormal: infinity */
    exp = (int)e - 127;
    if (exp >= 126) return sign;                    /* result would be denormal: flushed */
    rexp = -(exp + 1);
    return sign | ((uint32_t)(rexp + 127) << 23) | ((uint32_t)aot_recip_lut[(m >> 15) & 0xFFu] << 15);
}
AOT_INLINE uint32_t aot_rsqrte32(uint32_t a) {
    const uint32_t e = (a >> 23) & 0xFFu;
    const uint32_t m = a & 0x7FFFFFu;
    int exp, rexp;
    uint32_t idx;
    if (e == 0xFFu) {
        if (m) return AOT_NAN32;
        return (a & 0x80000000u) ? AOT_NAN32 : 0;   /* -inf: invalid; +inf: +0 */
    }
    if (e == 0) return (a & 0x80000000u) | 0x7F800000u;
    if (a & 0x80000000u) return AOT_NAN32;
    exp = (int)e - 127;
    rexp = -(exp + 1);
    rexp = rexp >= 0 ? rexp / 2 : -((-rexp + 1) / 2); /* arithmetic shift right by one */
    /* Dynarmic: was_exponent_odd = exponent % 2 == 0; then 8 or 9 leading mantissa bits. */
    idx = (exp % 2 == 0) ? ((m | 0x800000u) >> 16) : ((m | 0x800000u) >> 15);
    return ((uint32_t)(rexp + 127) << 23) | ((uint32_t)aot_rsqrt_lut[idx] << 15);
}
AOT_INLINE V128 FVRECPE32(V128 a) {
    uint32_t x[4];
    int i;
    V_FROM(a, x);
    for (i = 0; i < 4; ++i) x[i] = aot_recpe32(x[i]);
    return V_TO(x);
}
AOT_INLINE V128 FVRSQRTE32(V128 a) {
    uint32_t x[4];
    int i;
    V_FROM(a, x);
    for (i = 0; i < 4; ++i) x[i] = aot_rsqrte32(x[i]);
    return V_TO(x);
}

AOT_V_LANEWISE(VGTS8, int8_t, 16, x[i] > y[i] ? -1 : 0)
AOT_V_LANEWISE(VGTS16, int16_t, 8, x[i] > y[i] ? -1 : 0)
AOT_V_LANEWISE(VGTS32, int32_t, 4, x[i] > y[i] ? -1 : 0)
AOT_V_LANEWISE(VGTS64, int64_t, 2, x[i] > y[i] ? -1 : 0)
/* VSHL.U by register: signed amount from the low byte of each lane of b; right shifts are logical. */
#define AOT_V_USHIFT(NAME, T, N, BITS)                                    \
    AOT_INLINE V128 NAME(V128 a, V128 b) {                                \
        T x[N], y[N];                                                     \
        int i;                                                            \
        V_FROM(a, x);                                                     \
        V_FROM(b, y);                                                     \
        for (i = 0; i < N; ++i) {                                         \
            const int s = (int8_t)(y[i] & 0xFF);                          \
            if (s >= BITS || s <= -BITS) x[i] = 0;                        \
            else if (s >= 0) x[i] = (T)(x[i] << s);                       \
            else x[i] = (T)(x[i] >> -s);                                  \
        }                                                                 \
        return V_TO(x);                                                   \
    }
AOT_V_USHIFT(VUSHL8, uint8_t, 16, 8)
AOT_V_USHIFT(VUSHL16, uint16_t, 8, 16)
AOT_V_USHIFT(VUSHL32, uint32_t, 4, 32)
AOT_V_USHIFT(VUSHL64, uint64_t, 2, 64)

/* VRSHL by register (Dynarmic's RoundingShiftLeft): signed amount from the low byte of each lane
 * of b; a right shift adds the last bit shifted out. Unsigned lanes shifted right by exactly the
 * lane width keep that bit; signed ones give 0. */
#define AOT_V_RSHIFT(NAME, T, U, N, BITS, IS_SIGNED)                     \
    AOT_INLINE V128 NAME(V128 a, V128 b) {                                \
        T x[N], y[N];                                                     \
        int i;                                                            \
        V_FROM(a, x);                                                     \
        V_FROM(b, y);                                                     \
        for (i = 0; i < N; ++i) {                                         \
            const int s = (int8_t)((U)y[i] & 0xFF);                       \
            if (s >= 0) {                                                 \
                x[i] = s >= BITS ? (T)0 : (T)((U)x[i] << s);              \
            } else {                                                      \
                const int k = -s;                                         \
                if (k > BITS || (IS_SIGNED && k == BITS)) {               \
                    x[i] = 0;                                             \
                } else {                                                  \
                    const T bit = (T)((x[i] >> (k - 1)) & 1);             \
                    x[i] = k == BITS ? bit : (T)((x[i] >> k) + bit);      \
                }                                                         \
            }                                                             \
        }                                                                 \
        return V_TO(x);                                                   \
    }
AOT_V_RSHIFT(VRSHLS8, int8_t, uint8_t, 16, 8, 1)
AOT_V_RSHIFT(VRSHLS16, int16_t, uint16_t, 8, 16, 1)
AOT_V_RSHIFT(VRSHLS32, int32_t, uint32_t, 4, 32, 1)
AOT_V_RSHIFT(VRSHLS64, int64_t, uint64_t, 2, 64, 1)
AOT_V_RSHIFT(VRSHLU8, uint8_t, uint8_t, 16, 8, 0)
AOT_V_RSHIFT(VRSHLU16, uint16_t, uint16_t, 8, 16, 0)
AOT_V_RSHIFT(VRSHLU32, uint32_t, uint32_t, 4, 32, 0)
AOT_V_RSHIFT(VRSHLU64, uint64_t, uint64_t, 2, 64, 0)

/* VQSHL.U by register (Dynarmic's VectorUnsignedSaturatedShiftLeft); saturation sets QC. */
#define AOT_V_UQSHL(NAME, T, N, BITS)                                     \
    AOT_INLINE V128 NAME(V128 a, V128 b, uint32_t* qc) {                  \
        T x[N], y[N];                                                     \
        int i;                                                            \
        V_FROM(a, x);                                                     \
        V_FROM(b, y);                                                     \
        for (i = 0; i < N; ++i) {                                         \
            const int s = (int8_t)(y[i] & 0xFF);                          \
            if (x[i] == 0 || s <= -BITS) {                                \
                x[i] = 0;                                                 \
            } else if (s < 0) {                                           \
                x[i] = (T)(x[i] >> -s);                                   \
            } else if (s >= BITS) {                                       \
                x[i] = (T)~(T)0;                                          \
                *qc = 1;                                                  \
            } else {                                                      \
                const T sh = (T)(x[i] << s);                              \
                if ((T)(sh >> s) != x[i]) { x[i] = (T)~(T)0; *qc = 1; }   \
                else x[i] = sh;                                           \
            }                                                             \
        }                                                                 \
        return V_TO(x);                                                   \
    }
AOT_V_UQSHL(VUQSHL8, uint8_t, 16, 8)
AOT_V_UQSHL(VUQSHL16, uint16_t, 8, 16)
AOT_V_UQSHL(VUQSHL32, uint32_t, 4, 32)
AOT_V_UQSHL(VUQSHL64, uint64_t, 2, 64)

/* VQSHL.S by register (Dynarmic's VectorSignedSaturatedShiftLeft); saturation sets QC. */
#define AOT_V_SQSHL(NAME, T, U, N, BITS, TMIN, TMAX)                      \
    AOT_INLINE V128 NAME(V128 a, V128 b, uint32_t* qc) {                  \
        T x[N], y[N];                                                     \
        int i;                                                            \
        V_FROM(a, x);                                                     \
        V_FROM(b, y);                                                     \
        for (i = 0; i < N; ++i) {                                         \
            int s = (int8_t)((U)y[i] & 0xFF);                             \
            if (s < -(BITS - 1)) s = -(BITS - 1);                         \
            if (x[i] == 0) {                                              \
                x[i] = 0;                                                 \
            } else if (s < 0) {                                           \
                x[i] = (T)(x[i] >> -s);                                   \
            } else if (s > BITS - 1) {                                    \
                x[i] = x[i] < 0 ? (T)(TMIN) : (T)(TMAX);                  \
                *qc = 1;                                                  \
            } else {                                                      \
                const T sh = (T)((U)x[i] << s);                           \
                if ((T)(sh >> s) != x[i]) {                               \
                    x[i] = x[i] < 0 ? (T)(TMIN) : (T)(TMAX);              \
                    *qc = 1;                                              \
                } else {                                                  \
                    x[i] = sh;                                            \
                }                                                         \
            }                                                             \
        }                                                                 \
        return V_TO(x);                                                   \
    }
AOT_V_SQSHL(VSQSHL8, int8_t, uint8_t, 16, 8, -128, 127)
AOT_V_SQSHL(VSQSHL16, int16_t, uint16_t, 8, 16, -32768, 32767)
AOT_V_SQSHL(VSQSHL32, int32_t, uint32_t, 4, 32, -2147483647 - 1, 2147483647)
AOT_V_SQSHL(VSQSHL64, int64_t, uint64_t, 2, 64, -9223372036854775807ll - 1, 9223372036854775807ll)

/* VQSHLU by immediate (Dynarmic's VectorSignedSaturatedShiftLeftUnsigned): signed lanes in,
 * unsigned out; negative lanes give 0 and set QC, overflow gives the unsigned maximum. */
#define AOT_V_SQSHLU(NAME, T, U, N)                                       \
    AOT_INLINE V128 NAME(V128 a, uint8_t s, uint32_t* qc) {               \
        T x[N];                                                           \
        U r[N];                                                           \
        int i;                                                            \
        V_FROM(a, x);                                                     \
        for (i = 0; i < N; ++i) {                                         \
            if (x[i] == 0) {                                              \
                r[i] = 0;                                                 \
            } else if (x[i] < 0) {                                        \
                r[i] = 0;                                                 \
                *qc = 1;                                                  \
            } else {                                                      \
                const U sh = (U)((U)x[i] << s);                           \
                if ((U)(sh >> s) != (U)x[i]) { r[i] = (U)~(U)0; *qc = 1; } \
                else r[i] = sh;                                           \
            }                                                             \
        }                                                                 \
        return V_TO(r);                                                   \
    }
AOT_V_SQSHLU(VSQSHLU8, int8_t, uint8_t, 16)
AOT_V_SQSHLU(VSQSHLU16, int16_t, uint16_t, 8)
AOT_V_SQSHLU(VSQSHLU32, int32_t, uint32_t, 4)
AOT_V_SQSHLU(VSQSHLU64, int64_t, uint64_t, 2)

/* VQDMULH / VQRDMULH: high half of 2*a*b (rounded for VQRDMULH); only MIN*MIN saturates. */
#define AOT_V_SQDMULH(NAME, T, N, BITS, TMIN, TMAX, ROUND)                \
    AOT_INLINE V128 NAME(V128 a, V128 b, uint32_t* qc) {                  \
        T x[N], y[N];                                                     \
        int i;                                                            \
        V_FROM(a, x);                                                     \
        V_FROM(b, y);                                                     \
        for (i = 0; i < N; ++i) {                                         \
            if (x[i] == (T)(TMIN) && y[i] == (T)(TMIN)) {                 \
                x[i] = (T)(TMAX);                                         \
                *qc = 1;                                                  \
            } else {                                                      \
                const int64_t p = (int64_t)x[i] * (int64_t)y[i] * 2 +     \
                                  (ROUND ? ((int64_t)1 << (BITS - 1)) : 0); \
                x[i] = (T)(p >> BITS);                                    \
            }                                                             \
        }                                                                 \
        return V_TO(x);                                                   \
    }
AOT_V_SQDMULH(VSQDMULH16, int16_t, 8, 16, -32768, 32767, 0)
AOT_V_SQDMULH(VSQRDMULH16, int16_t, 8, 16, -32768, 32767, 1)
AOT_V_SQDMULH(VSQDMULH32, int32_t, 4, 32, -2147483647 - 1, 2147483647, 0)
AOT_V_SQDMULH(VSQRDMULH32, int32_t, 4, 32, -2147483647 - 1, 2147483647, 1)

/* Pairwise add of the lower 64 bits of a then b; upper half zero. */
AOT_INLINE V128 VPADDLO16(V128 a, V128 b) {
    uint16_t x[8], y[8], r[8];
    V_FROM(a, x);
    V_FROM(b, y);
    memset(r, 0, sizeof(r));
    r[0] = (uint16_t)(x[0] + x[1]);
    r[1] = (uint16_t)(x[2] + x[3]);
    r[2] = (uint16_t)(y[0] + y[1]);
    r[3] = (uint16_t)(y[2] + y[3]);
    return V_TO(r);
}
AOT_INLINE V128 VPADDLO32(V128 a, V128 b) {
    const uint32_t s0 = (uint32_t)a.lo + (uint32_t)(a.lo >> 32);
    const uint32_t s1 = (uint32_t)b.lo + (uint32_t)(b.lo >> 32);
    return VMAKE(((uint64_t)s1 << 32) | s0, 0);
}

/* VREV16/32/64: reverse the order of elements within each group. */
#define AOT_V_REV(NAME, T, N, GROUP)                                      \
    AOT_INLINE V128 NAME(V128 a) {                                        \
        T x[N], r[N];                                                     \
        int i;                                                            \
        V_FROM(a, x);                                                     \
        for (i = 0; i < N; ++i) r[i] = x[(i / GROUP) * GROUP + (GROUP - 1 - i % GROUP)]; \
        return V_TO(r);                                                   \
    }
AOT_V_REV(VREVHALF8, uint8_t, 16, 2)
AOT_V_REV(VREVWORD8, uint8_t, 16, 4)
AOT_V_REV(VREVWORD16, uint16_t, 8, 2)
AOT_V_REV(VREVLONG8, uint8_t, 16, 8)
AOT_V_REV(VREVLONG16, uint16_t, 8, 4)

/* VTBL/VTBX: bytes of idx index the n doublewords t0..t3 as one table; out-of-range indices keep
 * the byte of def (zero for VTBL, the destination for VTBX). */
AOT_INLINE uint64_t VTBL64(uint64_t def, uint64_t idx, int n, uint64_t t0, uint64_t t1, uint64_t t2, uint64_t t3) {
    uint8_t tbl[32], d[8], ix[8];
    int i;
    memcpy(tbl, &t0, 8);
    memcpy(tbl + 8, &t1, 8);
    memcpy(tbl + 16, &t2, 8);
    memcpy(tbl + 24, &t3, 8);
    memcpy(d, &def, 8);
    memcpy(ix, &idx, 8);
    for (i = 0; i < 8; ++i) {
        if (ix[i] < 8 * n) d[i] = tbl[ix[i]];
    }
    memcpy(&def, d, 8);
    return def;
}

/* VCGT.F32 (standard FPSCR: inputs flushed to zero): all ones where a > b; NaN compares false. */
AOT_INLINE V128 FVGT32(V128 a, V128 b, int fz) {
    uint32_t x[4], y[4];
    int i;
    V_FROM(a, x);
    V_FROM(b, y);
    for (i = 0; i < 4; ++i) {
        const uint32_t p = fz ? FTZ32(x[i]) : x[i], q = fz ? FTZ32(y[i]) : y[i];
        x[i] = F32(p) > F32(q) ? 0xFFFFFFFFu : 0;
    }
    return V_TO(x);
}

/* VMAXNM.F32 as Dynarmic's x64 emitter computes it: a is kept when it is a signalling NaN or b
 * is a quiet NaN; otherwise the larger (a quiet NaN in a loses to b), +0 over -0. A NaN result is
 * the default NaN when dn is set. */
AOT_INLINE uint32_t aot_maxnum32(uint32_t a, uint32_t b, int fz, int dn) {
    const int a_snan = ISNAN32(a) && !(a & 0x00400000u);
    const int b_qnan = ISNAN32(b) && (b & 0x00400000u);
    uint32_t r;
    if (fz) { a = FTZ32(a); b = FTZ32(b); }
    if (a_snan || b_qnan) r = a;
    else if (ISNAN32(a) || ISNAN32(b)) r = b;  /* SSE maxps: the second operand when unordered */
    else if (F32(a) == F32(b)) r = a & b;
    else r = F32(a) > F32(b) ? a : b;
    if (ISNAN32(r)) r = dn ? AOT_NAN32 : (r | 0x00400000u);
    return r;
}
AOT_INLINE V128 FVMAXNUM32(V128 a, V128 b, int fz, int dn) {
    uint32_t x[4], y[4];
    int i;
    V_FROM(a, x);
    V_FROM(b, y);
    for (i = 0; i < 4; ++i) x[i] = aot_maxnum32(x[i], y[i], fz, dn);
    return V_TO(x);
}

/* VRECPS.F32 with the standard FPSCR, as Dynarmic's FPRecipStepFused: 2 - a*b fused, inputs and
 * result flushed to zero, NaN in gives the default NaN, infinity times zero gives 2.0. */
AOT_INLINE uint32_t aot_recps32(uint32_t a, uint32_t b) {
    float r;
    uint32_t u;
    a = FTZ32(a);
    b = FTZ32(b);
    if (ISNAN32(a) || ISNAN32(b)) return AOT_NAN32;
    if (((a & 0x7FFFFFFFu) == 0x7F800000u && (b & 0x7FFFFFFFu) == 0) ||
        ((a & 0x7FFFFFFFu) == 0 && (b & 0x7FFFFFFFu) == 0x7F800000u)) {
        return 0x40000000u;
    }
    r = fmaf(-F32(a), F32(b), 2.0f);
    u = U32F(r);
    if ((u & 0x7FFFFFFFu) == 0) return 0;  /* exact zero is +0 when rounding to nearest */
    return FTZ32(u);
}
AOT_INLINE V128 FVRECPS32(V128 a, V128 b) {
    uint32_t x[4], y[4];
    int i;
    V_FROM(a, x);
    V_FROM(b, y);
    for (i = 0; i < 4; ++i) x[i] = aot_recps32(x[i], y[i]);
    return V_TO(x);
}

/* The same operations on float/double values, so chains of floating-point operations stay in
 * floating-point registers (the generator uses these when an operand comes from another one). */
#define AOT_FPT_BINOP(NAME, OP)                                                               \
    AOT_INLINE float NAME##32F(float x, float y, int fz, int dn) {                           \
        float r;                                                                              \
        if (fz) { x = F32(FTZ32(U32F(x))); y = F32(FTZ32(U32F(y))); }                         \
        r = x OP y;                                                                           \
        if (r != r) return F32(aot_nan2_32(U32F(x), U32F(y), dn));                            \
        return fz ? F32(FTZ32(U32F(r))) : r;                                                  \
    }                                                                                         \
    AOT_INLINE double NAME##64D(double x, double y, int fz, int dn) {                        \
        double r;                                                                             \
        if (fz) { x = F64(FTZ64(U64F(x))); y = F64(FTZ64(U64F(y))); }                         \
        r = x OP y;                                                                           \
        if (r != r) return F64(aot_nan2_64(U64F(x), U64F(y), dn));                            \
        return fz ? F64(FTZ64(U64F(r))) : r;                                                  \
    }
AOT_FPT_BINOP(FADD, +)
AOT_FPT_BINOP(FSUB, -)
AOT_FPT_BINOP(FMUL, *)
AOT_FPT_BINOP(FDIV, /)
AOT_INLINE float FMULADD32F(float a, float b, float c, int fz, int dn) { return F32(FMULADD32(U32F(a), U32F(b), U32F(c), fz, dn)); }
AOT_INLINE double FMULADD64D(double a, double b, double c, int fz, int dn) {
    double r;
    if (fz) return F64(FMULADD64(U64F(a), U64F(b), U64F(c), fz, dn));
    r = fma(b, c, a);
    if (r != r) return F64(aot_nan3_64(U64F(a), U64F(b), U64F(c), dn));
    return r;
}
AOT_INLINE float FMULSUB32F(float a, float b, float c, int fz, int dn) { return F32(FMULSUB32(U32F(a), U32F(b), U32F(c), fz, dn)); }
AOT_INLINE double FMULSUB64D(double a, double b, double c, int fz, int dn) { return FMULADD64D(a, -b, c, fz, dn); }
AOT_INLINE float FSQRT32F(float a, int fz, int dn) { return F32(FSQRT32(U32F(a), fz, dn)); }
AOT_INLINE double FSQRT64D(double a, int fz, int dn) { return F64(FSQRT64(U64F(a), fz, dn)); }
AOT_INLINE float FNEG32F(float a) { return -a; }
AOT_INLINE double FNEG64D(double a) { return -a; }
AOT_INLINE float FABS32F(float a) { return fabsf(a); }
AOT_INLINE double FABS64D(double a) { return fabs(a); }

#ifdef __cplusplus
}
#endif

#endif /* POLLY_AOT_RT_H */
