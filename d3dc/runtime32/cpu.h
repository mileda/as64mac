// Guest CPU state and memory model shared by recompiled code and the runtime.
#pragma once
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <pthread.h>
#include "x87.h"  // fsin/fcos/fsincos/fpatan as the hardware rounds them (lockstep multiplayer)

typedef union {
    uint8_t b[16];
    int8_t i8[16];
    uint16_t u16[8];
    int16_t i16[8];
    uint32_t u32[4];
    int32_t i32[4];
    uint64_t u64[2];
    float f32[4];
    double f64[2];
} Xmm;

typedef struct CPU {
    uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;
    uint32_t fs_base;  // guest address of the TEB
    Xmm xmm[8];
    double st[8];      // x87 stack, modelled in double precision
    int st_top;
    uint16_t fpu_cw;   // x87 control word (rounding mode used by fist/fistp)
    uint16_t fpu_sw;   // x87 condition bits C0/C2/C3 from fcom*
    uint8_t df;        // direction flag (std/cld), read by string instructions
} CPU;

// Guest memory: a 4 GB region; guest address a lives at MEM + a. rt_init maps it at a fixed host address, so MEM is
// a constant: as a global pointer, every guest store (char/may_alias, so it may alias the pointer) forced a reload.
// The base is one 16 KB page off a round number on purpose: with the low 32 bits zero, clang builds each address with
// an ORR immediate plus a separate access, instead of keeping the base in a register for [base, w, uxtw] (9% less code).
#define MEM_HOST_BASE 0x200000004000ull
#define MEM ((uint8_t *)MEM_HOST_BASE)

typedef uint32_t __attribute__((aligned(1), may_alias)) u32u;
typedef uint16_t __attribute__((aligned(1), may_alias)) u16u;
typedef uint64_t __attribute__((aligned(1), may_alias)) u64u;
typedef float __attribute__((aligned(1), may_alias)) f32u;
typedef double __attribute__((aligned(1), may_alias)) f64u;

// Segment selector values as seen by a 32-bit process on 64-bit Windows (WoW64).
#define SEL_CS 0x23
#define SEL_DS 0x2b
#define SEL_FS 0x53

#define P(a) (MEM + (uint32_t)(a))
static inline uint8_t rd8(uint32_t a) { return *P(a); }
static inline uint16_t rd16(uint32_t a) { return *(u16u *)P(a); }
static inline uint32_t rd32(uint32_t a) { return *(u32u *)P(a); }
// entry_probe (lift.py MINA4MAC_PROBE_FNS): MOW4MAC_MATRIX_TRACE=<file> logs, for the entity with id
// MOW4MAC_PROBE_ID (hex, default c522 = the colt of the 22.11 desync), every probed call whose entity matrix
// (ecx+0x20, 12 floats; id at ecx+0x54) changed, plus the first 4 stack arguments and the 12 floats behind the
// first two when they are pointers into guest memory (the setter's input and parent matrices).
__attribute__((weak, noinline)) void entry_probe(CPU *c, uint32_t fn) {
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    static FILE *out;
    static int init;
    static uint32_t want, prev[12], prev_fn;
    static unsigned long long hits;
    if (!init) {
        pthread_mutex_lock(&mu);
        if (!init) {
            const char *p = getenv("MOW4MAC_MATRIX_TRACE"), *id = getenv("MOW4MAC_PROBE_ID");
            if (p && *p && (out = fopen(p, "a"))) setvbuf(out, NULL, _IOLBF, 0);
            want = id ? (uint32_t)strtoul(id, 0, 16) : 0xc522;
            __atomic_store_n(&init, 1, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&mu);
    }
    uint32_t e = c->ecx;
    if (!out || e < 0x10000 || e > 0xfff00000u || rd16(e + 0x54) != want) return;
    uint32_t m[12], a[4];
    memcpy(m, P(e + 0x20), sizeof m);
    for (int i = 0; i < 4; i++) a[i] = rd32(c->esp + 4 + 4 * i);
    pthread_mutex_lock(&mu);
    if (memcmp(m, prev, sizeof m) || fn != prev_fn || fn == 0x78f9f0u) {
        fprintf(out, "fn=%x hit=%llu entity=%x ret=%x cw=%x args=%x,%x,%x,%x m=", fn, ++hits, e, rd32(c->esp), c->fpu_cw, a[0], a[1], a[2], a[3]);
        for (int i = 0; i < 12; i++) fprintf(out, "%s%08x", i ? "," : "", m[i]);
        for (int k = 0; k < 2; k++)
            if (a[k] > 0x10000 && a[k] < 0xfff00000u) {
                fprintf(out, " in%d=", k);
                for (int i = 0; i < 12; i++) fprintf(out, "%s%08x", i ? "," : "", rd32(a[k] + 4 * i));
            }
        fputc('\n', out);
        memcpy(prev, m, sizeof m), prev_fn = fn;
    }
    pthread_mutex_unlock(&mu);
}
// MOW4MAC_X87_TRACE=<site hex>: count the guest call chains (ebp frames) that reach that fldcw site; the top ones are
// printed every 1M hits (diagnostic for the CRT's x87 precision switches, 2026-11-18).
__attribute__((weak, noinline)) void fpu_trace(CPU *c, uint32_t site) {
    static uint32_t want = 1, keys[4096][6], cnt[4096], hits;
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    if (want == 1) { const char *e = getenv("MOW4MAC_X87_TRACE"); want = e ? (uint32_t)strtoul(e, 0, 16) : 0; }
    if (!want || site != want) return;
    uint32_t k[6] = {0}, bp = c->ebp;
    static int depth = -1;
    if (depth < 0) { const char *d = getenv("MOW4MAC_X87_TRACE_DEPTH"); depth = d ? atoi(d) : 6; }
    for (int i = 0; i < depth && i < 6 && bp > 0x10000 && bp < 0xfff00000u; i++) k[i] = rd32(bp + 4), bp = rd32(bp);
    uint32_t h = (k[0] * 2654435761u ^ k[1] * 40503u ^ k[2]) & 4095;
    pthread_mutex_lock(&mu);
    for (int n = 0; n < 4096 && cnt[h] && memcmp(keys[h], k, sizeof k); n++) h = (h + 1) & 4095;
    if (!cnt[h]) memcpy(keys[h], k, sizeof k);
    cnt[h]++;
    if (++hits % 1000000 == 0) {
        fprintf(stderr, "[x87trace] %u hits at %#x, top chains:\n", hits, site);
        for (int r = 0; r < 12; r++) {
            int b = -1;
            for (int i = 0; i < 4096; i++) if (cnt[i] && (b < 0 || cnt[i] > cnt[b]) && !(cnt[i] & 0x80000000u)) b = i;
            if (b < 0) break;
            fprintf(stderr, "  %u: %#x < %#x < %#x < %#x < %#x < %#x\n", cnt[b], keys[b][0], keys[b][1], keys[b][2], keys[b][3], keys[b][4], keys[b][5]);
            cnt[b] |= 0x80000000u;
        }
        for (int i = 0; i < 4096; i++) cnt[i] &= 0x7fffffffu;
    }
    pthread_mutex_unlock(&mu);
}
static inline uint64_t rd64(uint32_t a) { return *(u64u *)P(a); }
static inline void wr8(uint32_t a, uint8_t v) { *P(a) = v; }
static inline void wr16(uint32_t a, uint16_t v) { *(u16u *)P(a) = v; }
static inline void wr32(uint32_t a, uint32_t v) { *(u32u *)P(a) = v; }
static inline void wr64(uint32_t a, uint64_t v) { *(u64u *)P(a) = v; }
static inline float rdf32(uint32_t a) { return *(f32u *)P(a); }
static inline double rdf64(uint32_t a) { return *(f64u *)P(a); }
static inline void wrf32(uint32_t a, float v) { *(f32u *)P(a) = v; }
static inline void wrf64(uint32_t a, double v) { *(f64u *)P(a) = v; }

// rep movs/stos (lift.py string_op), element size sz, exact x86 results. One host memmove/memset when that equals the
// element-by-element copy: x86 reads each element before writing it, in the DF direction, so a copy whose destination
// lies ahead of the source within the range (dst in (src, src+n) going up, (src-n, src) going down) repeats a pattern
// and takes the loop; so does a range that wraps around 4 GB (MEM is one 4 GB region; the loop wraps like the guest).
static inline void rep_movs(uint32_t *si, uint32_t *di, uint32_t *cx, unsigned sz, int df) {
    uint64_t n = (uint64_t)*cx * sz, back = df ? n - sz : 0;  // bytes below the first element
    uint32_t s = *si, d = *di;
    if (!n) return;
    if ((d == s || (uint32_t)(df ? s - d : d - s) >= n) && s >= back && d >= back
        && s - back + n <= 1ull << 32 && d - back + n <= 1ull << 32) {
        memmove(P(d - back), P(s - back), n);
    } else {
        int32_t st = df ? -(int32_t)sz : (int32_t)sz;
        for (uint32_t k = *cx; k; k--, s += st, d += st)
            if (sz == 1) wr8(d, rd8(s)); else if (sz == 2) wr16(d, rd16(s)); else wr32(d, rd32(s));
    }
    *si = df ? *si - (uint32_t)n : *si + (uint32_t)n;
    *di = df ? *di - (uint32_t)n : *di + (uint32_t)n;
    *cx = 0;
}
static inline void rep_stos(uint32_t *di, uint32_t *cx, uint32_t v, unsigned sz, int df) {
    uint64_t n = (uint64_t)*cx * sz, back = df ? n - sz : 0;
    uint32_t d = *di;
    if (!n) return;
    if (sz == 2) v = (v & 0xffff) * 0x10001u;
    if (d >= back && d - back + n <= 1ull << 32) {
        if (sz == 1 || !v) memset(P(d - back), (uint8_t)v, n);
        else memset_pattern4(P(d - back), &v, n);  // the range starts on an element, so the pattern lines up
    } else {
        int32_t st = df ? -(int32_t)sz : (int32_t)sz;
        for (uint32_t k = *cx; k; k--, d += st)
            if (sz == 1) wr8(d, v); else if (sz == 2) wr16(d, v); else wr32(d, v);
    }
    *di = df ? *di - (uint32_t)n : *di + (uint32_t)n;
    *cx = 0;
}

// Ordered accesses for guest code that relies on x86 TSO (chosen by tools/memorder.py): acquire loads
// and release stores, i.e. LDAPR/STLR, which allow only TSO's reordering (a store, then a load of
// another address). They also stop clang from hoisting a polled load out of a spin loop. ARM64
// atomics fault when misaligned, so misaligned accesses are plain, with a fence on the ordering side.
#define ORDERED_OPS(N, T)                                                                          \
    static inline T rd##N##_acq(uint32_t a) {                                                        \
        if (a & (sizeof(T) - 1)) { T v = rd##N(a); __atomic_thread_fence(__ATOMIC_ACQUIRE); return v; } \
        return __atomic_load_n((T *)P(a), __ATOMIC_ACQUIRE);                                        \
    }                                                                                                \
    static inline void wr##N##_rel(uint32_t a, T v) {                                                \
        if (a & (sizeof(T) - 1)) { __atomic_thread_fence(__ATOMIC_RELEASE); wr##N(a, v); return; }   \
        __atomic_store_n((T *)P(a), v, __ATOMIC_RELEASE);                                           \
    }
ORDERED_OPS(8, uint8_t)
ORDERED_OPS(16, uint16_t)
ORDERED_OPS(32, uint32_t)
ORDERED_OPS(64, uint64_t)

static inline int16_t sat16(int32_t v) { return v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v; }
static inline uint8_t usat8(int16_t v) { return v > 255 ? 255 : v < 0 ? 0 : (uint8_t)v; }

static inline int parity8(uint32_t v) { return !__builtin_parity(v & 0xff); }

// x86 cvtt*2si semantics: out-of-range / NaN produce 0x80000000.
static inline uint32_t cvtt_f32_i32(float f) {
    return (f != f || f >= 2147483648.0f || f < -2147483648.0f) ? 0x80000000u : (uint32_t)(int32_t)f;
}
static inline uint32_t cvtt_f64_i32(double f) {
    return (f != f || f >= 2147483648.0 || f < -2147483649.0) ? 0x80000000u : (uint32_t)(int32_t)f;
}
// x86 cvt*2si (MXCSR round-to-nearest-even, the default the game never changes): same out-of-range rule.
static inline uint32_t cvt_f32_i32(float f) { return cvtt_f32_i32(__builtin_rintf(f)); }
static inline uint32_t cvt_f64_i32(double f) { return cvtt_f64_i32(__builtin_rint(f)); }
static inline float f32_from_bits(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }
static inline uint32_t f32_bits(float f) { uint32_t v; memcpy(&v, &f, 4); return v; }

#define ST(i) c->st[(c->st_top + (i)) & 7]
static inline void st_push(CPU *c, double v) { c->st_top = (c->st_top - 1) & 7; c->st[c->st_top] = v; }
static inline void st_pop(CPU *c) { c->st_top = (c->st_top + 1) & 7; }
static inline double fpu_round(CPU *c, double v) {
    switch ((c->fpu_cw >> 10) & 3) {
    case 0: return __builtin_rint(v);
    case 1: return __builtin_floor(v);
    case 2: return __builtin_ceil(v);
    default: return __builtin_trunc(v);
    }
}
// x87 float->int stores: out-of-range / NaN give the "integer indefinite" value.
static inline int64_t fist64(double v, int bits) {
    double lim = bits == 64 ? 9223372036854775808.0 : bits == 32 ? 2147483648.0 : 32768.0;
    if (v != v || v >= lim || v < -lim) return bits == 64 ? INT64_MIN : bits == 32 ? INT32_MIN : INT16_MIN;
    return (int64_t)v;
}
static inline uint16_t fcom_bits(double a, double b) {
    if (a != a || b != b) return 0x4500;
    return a < b ? 0x0100 : a == b ? 0x4000 : 0;
}

// 80-bit extended loads/stores. The x87 stack holds doubles here, so the extra 11 mantissa bits are dropped.
static inline double rdf80(uint32_t a) {
    uint64_t m = rd64(a);
    uint16_t se = rd16(a + 8);
    int e = se & 0x7fff;
    double v = e == 0x7fff ? (m << 1 ? __builtin_nan("") : __builtin_inf()) : __builtin_ldexp((double)m, e - 16383 - 63);
    return se & 0x8000 ? -v : v;
}
static inline void wrf80(uint32_t a, double v) {
    uint16_t s = __builtin_signbit(v) ? 0x8000 : 0;
    int e = 0;
    uint64_t m = 0;
    if (v != v) e = 0x7fff, m = 0xc000000000000000ull;
    else if (__builtin_isinf(v)) e = 0x7fff, m = 0x8000000000000000ull;
    else if (v != 0) {
        double f = __builtin_frexp(__builtin_fabs(v), &e);  // f in [0.5, 1)
        m = (uint64_t)__builtin_ldexp(f, 64);
        e += 16382;
    }
    wr64(a, m), wr16(a + 8, s | e);
}
// fprem (truncating) / fprem1 (round to nearest): C2 clear = complete; C0 C3 C1 = bits 2 1 0 of |quotient|; other sw
// bits kept. Always complete in one step: where the hardware stops early (exponent difference >= 64, C2 set) the guest
// loops to the same remainder, but its last step's C0/C3/C1 can differ from these exact quotient bits.
// inf % x or x % 0: invalid (IE), the x87 default NaN; x % inf = x; NaN operands propagate.
static inline double fprem_sw(double a, double b, int nearest, uint16_t *sw) {
    int q = 0;
    uint16_t ie = 0;
    double r = nearest ? __builtin_remquo(a, b, &q) : __builtin_fmod(a, b);
    if (r != r) {
        q = 0;
        if (a == a && b == b) r = -__builtin_nan(""), ie = 1;
    } else if (!nearest) {
        // a - r is an exact multiple of b; a mod 8b gives that multiple mod 8 exactly. 8b overflowing means |a/b| < 8.
        double b8 = 8 * b;
        q = (int)__builtin_rint(((__builtin_isinf(b8) && !__builtin_isinf(b) ? a : __builtin_fmod(a, b8)) - r) / b);
    }
    if (q < 0) q = -q;
    *sw = (uint16_t)((*sw & ~0x4700) | ie | (q & 4 ? 0x100 : 0) | (q & 2 ? 0x4000 : 0) | (q & 1 ? 0x200 : 0));
    return r;
}

// fnstenv/fldenv/fnsave/frstor, 32-bit protected-mode layout: cw, sw, tag, ip, cs, dp, ds dwords, then (save/rstor)
// st0..st7 as 80-bit values. shortcut: no tag word in this model: stores say every register is empty (0xffff), loads
// ignore it, and the ip/dp fields are 0; enough for the CRT's save/modify/restore uses.
static inline void fpu_stenv(CPU *c, uint32_t a) {
    wr32(a, c->fpu_cw), wr32(a + 4, (c->fpu_sw & 0xc7ffu) | ((c->st_top & 7) << 11)), wr32(a + 8, 0xffff);
    for (uint32_t k = 12; k < 28; k += 4) wr32(a + k, 0);
    c->fpu_cw |= 0x3f;  // then masks all exceptions
}
static inline void fpu_ldenv(CPU *c, uint32_t a) {
    uint16_t sw = rd16(a + 4);
    c->fpu_cw = fpu_cw_load(rd16(a), 0xfffffffeu), c->fpu_sw = sw & 0xc7ffu, c->st_top = (sw >> 11) & 7;  // site ~1: fldenv/frstor
}
static inline void fpu_save(CPU *c, uint32_t a) {
    fpu_stenv(c, a);
    for (int k = 0; k < 8; k++) wrf80(a + 28 + 10 * k, ST(k));
    c->fpu_cw = fpu_cw_load(0x37f, 0xfffffffdu), c->fpu_sw = 0, c->st_top = 0;  // then fninit (site ~2)
}
static inline void fpu_rstor(CPU *c, uint32_t a) {
    fpu_ldenv(c, a);
    for (int k = 0; k < 8; k++) ST(k) = rdf80(a + 28 + 10 * k);
}

// SSE4.2 pcmpistri a (xmm1), b (xmm2/m128), imm8: implicit-length (NUL-terminated) string compare. Returns ecx (the
// index of the least/most significant result bit, or the element count if none); flags as Intel defines them.
static inline uint32_t pcmpistri(Xmm a, Xmm b, int imm, uint8_t *cf, uint8_t *zf, uint8_t *sf, uint8_t *of) {
    int w = imm & 1, sg = imm & 2, n = w ? 8 : 16, agg = (imm >> 2) & 3, pol = (imm >> 4) & 3, la = n, lb = n;
    int av[16], bv[16];
    for (int k = 0; k < n; k++) {
        av[k] = w ? (sg ? a.i16[k] : a.u16[k]) : (sg ? a.i8[k] : a.b[k]);
        bv[k] = w ? (sg ? b.i16[k] : b.u16[k]) : (sg ? b.i8[k] : b.b[k]);
    }
    for (int k = n - 1; k >= 0; k--) {
        if (!av[k]) la = k;
        if (!bv[k]) lb = k;
    }
    uint32_t r = 0;
    for (int j = 0; j < n; j++) {  // IntRes1[j], with Intel's overrides for elements past the terminator
        int bit = 0;
        if (agg == 0) {  // equal any
            for (int i = 0; j < lb && i < la; i++) bit |= av[i] == bv[j];
        } else if (agg == 1) {  // ranges: a holds (lo, hi) pairs
            for (int i = 0; j < lb && i + 1 < la; i += 2) bit |= av[i] <= bv[j] && bv[j] <= av[i + 1];
        } else if (agg == 2) {  // equal each
            bit = j >= la || j >= lb ? j >= la && j >= lb : av[j] == bv[j];
        } else {  // equal ordered: a occurs in b at j
            bit = 1;
            for (int i = 0; i < n - j && bit; i++) bit = i >= la ? 1 : i + j >= lb ? 0 : av[i] == bv[i + j];
        }
        r |= (uint32_t)bit << j;
    }
    if (pol == 1) r ^= (1u << n) - 1;
    else if (pol == 3) r ^= (1u << lb) - 1;
    *cf = r != 0, *zf = lb < n, *sf = la < n, *of = r & 1;
    return !r ? (uint32_t)n : imm & 0x40 ? 31 - __builtin_clz(r) : __builtin_ctz(r);
}

// punpck{l,h}{bw,wd,dq,qdq}: interleave the low (hi=0) or high (hi=1) halves of a and b,
// element size esz bytes.
static inline Xmm xmm_unpack(Xmm a, Xmm b, int esz, int hi) {
    Xmm r;
    int off = hi ? 8 : 0;
    for (int k = 0; k < 8 / esz; k++) {
        memcpy(&r.b[2 * k * esz], &a.b[off + k * esz], esz);
        memcpy(&r.b[(2 * k + 1) * esz], &b.b[off + k * esz], esz);
    }
    return r;
}

// cpuid with fixed answers: a generic SSE2-capable Intel CPU (family 6, "GenuineIntel", max leaf 1).
// tools/difftest.py hooks Unicorn's cpuid with the same values.
static inline void cpuid_fixed(uint32_t leaf, uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d) {
    switch (leaf) {
    case 0: *a = 1; *b = 0x756e6547; *d = 0x49656e69; *c = 0x6c65746e; break;
    // FPU TSC CX8 CMOV MMX FXSR SSE SSE2; 64-byte clflush line.
    case 1: *a = 0x000006f6; *b = 0x00000800; *c = 0; *d = 0x07808111; break;
    default: *a = *b = *c = *d = 0; break;
    }
}

// Locked read-modify-writes (lock-prefixed ops, xchg with memory): seq_cst host atomics on MEM + a.
// lk_<op>N return the old value; lk_casN returns the old value and stores v only if it equalled e.
// ARM64 atomics fault on misaligned addresses, so x86 split locks (very rare) fall back to plain,
// non-atomic accesses.
#define LOCKED_OPS(N, T)                                                                           \
    static inline int lk_plain##N(uint32_t a) { return (a & (sizeof(T) - 1)) != 0; }                \
    static inline T lk_xchg##N(uint32_t a, T v) {                                                    \
        if (lk_plain##N(a)) { T o = rd##N(a); wr##N(a, v); return o; }                               \
        return __atomic_exchange_n((T *)P(a), v, __ATOMIC_SEQ_CST);                                 \
    }                                                                                                \
    static inline T lk_cas##N(uint32_t a, T e, T v) {                                                \
        if (lk_plain##N(a)) { T o = rd##N(a); if (o == e) wr##N(a, v); return o; }                   \
        __atomic_compare_exchange_n((T *)P(a), &e, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);       \
        return e;                                                                                    \
    }                                                                                                \
    LOCKED_FETCH(N, T, add, +) LOCKED_FETCH(N, T, sub, -) LOCKED_FETCH(N, T, and, &)                 \
    LOCKED_FETCH(N, T, or, |) LOCKED_FETCH(N, T, xor, ^)
#define LOCKED_FETCH(N, T, op, o)                                                                  \
    static inline T lk_##op##N(uint32_t a, T v) {                                                    \
        if (lk_plain##N(a)) { T old = rd##N(a); wr##N(a, (T)(old o v)); return old; }                \
        return __atomic_fetch_##op((T *)P(a), v, __ATOMIC_SEQ_CST);                                 \
    }
LOCKED_OPS(8, uint8_t)
LOCKED_OPS(16, uint16_t)
LOCKED_OPS(32, uint32_t)
LOCKED_OPS(64, uint64_t)

typedef void (*GuestFn)(CPU *);
void guest_call(CPU *c, uint32_t target);   // indirect call dispatch, including imports (runtime)
void guest_call_site(CPU *c, uint32_t target, uint32_t site);  // guest_call, counted per site (--icprof builds)
void sync_count(uint32_t reload, uint32_t n);
void sync_fail(uint32_t site, const char *reg, uint32_t actual, uint32_t expected);  // --sync check: a callee summary was wrong  // --icprof builds: a register sync of n stores (reload 0) or reloads
void guest_unimpl(CPU *c, uint32_t addr, const char *what);
// MINA4MAC_SLOTS=check builds (tools/slots.py): a read of a stack slot kept in a local checks it against memory.
void slot_fail(uint32_t site, uint32_t addr, uint32_t actual, uint32_t expected);
void slot_where(uint32_t site, uint32_t addr, uint32_t planned);
static inline void slot_at(uint32_t a, uint32_t planned, uint32_t site) {  // the access is where the plan put it
    if (a != planned) slot_where(site, a, planned);
}
#define SLOT_CHK(n, T) \
    static inline T slot_chk##n(T v, uint32_t a, uint32_t site) { \
        T m = rd##n(a); \
        if (m != v) slot_fail(site, a, m, v); \
        return v; \
    }
SLOT_CHK(8, uint8_t)
SLOT_CHK(16, uint16_t)
SLOT_CHK(32, uint32_t)

// SEH landings (runtime/seh.c, tools/lift.py with MOW4MAC_SEH=1): a function owning a C++ try block registers one at
// entry; a guest jump to a catch continuation (guest_jump after a stack switch, during a dispatch) longjmps to it.
#include <setjmp.h>
typedef struct SehLanding { struct SehLanding *prev; uint32_t esp, target; jmp_buf jb; } SehLanding;
void seh_enter(CPU *c, SehLanding *l);
void seh_leave(SehLanding *l);
void guest_jump(CPU *c, uint32_t target);  // an indirect jmp after an esp write: guest_call, or a catch continuation
