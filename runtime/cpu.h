// Guest CPU state and memory model shared by recompiled x86-64 code and the runtime (adapted from ~/mow4mac/runtime/cpu.h).
// Guest address = host address (docs/PLAN.md K1): a guest pointer is dereferenced as is.
#pragma once
#include <fenv.h>
#include <setjmp.h>
#include <stdint.h>
#include <string.h>

// Every file of lifted code must be built with -ffp-contract=off (or start with #pragma STDC FP_CONTRACT OFF, which
// lift_all.py writes; the pragma does not reach past this header): x86 rounds each SSE operation on its own, clang on
// arm64 would fuse a*b+c into one FMA, the last bit differs and lockstep multiplayer desyncs (docs/PLAN.md K8).

typedef union {
    uint8_t b[16];
    int8_t i8[16];
    uint16_t u16[8];
    int16_t i16[8];
    uint32_t u32[4];
    int32_t i32[4];
    uint64_t u64[2];
    int64_t i64[2];
    float f32[4];
    double f64[2];
} Xmm;

// pclmulqdq: the 128-bit carry-less product of two 64-bit lanes (ARM's PMULL is the same operation)
#ifdef __ARM_FEATURE_AES
#include <arm_neon.h>
static inline Xmm clmul64(uint64_t a, uint64_t b) { Xmm r; poly128_t p = vmull_p64(a, b); memcpy(&r, &p, 16); return r; }
#else
static inline Xmm clmul64(uint64_t a, uint64_t b) {
    Xmm r = {0};
    for (int k = 0; k < 64; k++) if (b >> k & 1) r.u64[0] ^= a << k, r.u64[1] ^= k ? a >> (64 - k) : 0;
    return r;
}
#endif

typedef struct CPU {
    uint64_t rax, rcx, rdx, rbx, rsp, rbp, rsi, rdi, r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t gs_base;  // guest address of this thread's TEB
    Xmm xmm[16];
    Xmm ymmh[16];      // bits 255:128 of ymm0-15
    uint32_t mxcsr;    // 0x1f80 at thread start: exceptions masked, round to nearest, no FTZ/DAZ
    double st[8];      // x87 stack (fmod's fprem only)
    int st_top;
    uint16_t fpu_cw, fpu_sw;
    uint8_t df;        // direction flag
    // exception handling (runtime/seh.c): this thread's innermost landing (SehLanding) and host-to-guest call
    // (HostEntry, host.h)
    void *seh_landings, *host_top;
    uint64_t mm[8];    // MMX (Miles' MP3 decoder; tools/lift.py lift_mmx)
} CPU;

typedef void (*GuestFn)(CPU *restrict c);

typedef uint16_t __attribute__((aligned(1), may_alias)) u16u;
typedef uint32_t __attribute__((aligned(1), may_alias)) u32u;
typedef uint64_t __attribute__((aligned(1), may_alias)) u64u;
typedef float __attribute__((aligned(1), may_alias)) f32u;
typedef double __attribute__((aligned(1), may_alias)) f64u;

#define P(a) ((uint8_t *)(uintptr_t)(a))
static inline uint8_t rd8(uint64_t a) { return *P(a); }
static inline uint16_t rd16(uint64_t a) { return *(u16u *)P(a); }
static inline uint32_t rd32(uint64_t a) { return *(u32u *)P(a); }
static inline uint64_t rd64(uint64_t a) { return *(u64u *)P(a); }
static inline Xmm rd128(uint64_t a) { Xmm v; memcpy(&v, P(a), 16); return v; }
static inline void wr8(uint64_t a, uint8_t v) { *P(a) = v; }
static inline void wr16(uint64_t a, uint16_t v) { *(u16u *)P(a) = v; }
static inline void wr32(uint64_t a, uint32_t v) { *(u32u *)P(a) = v; }
static inline void wr64(uint64_t a, uint64_t v) { *(u64u *)P(a) = v; }
static inline void wr128(uint64_t a, Xmm v) { memcpy(P(a), &v, 16); }
static inline float rdf32(uint64_t a) { return *(f32u *)P(a); }
static inline double rdf64(uint64_t a) { return *(f64u *)P(a); }
static inline void wrf32(uint64_t a, float v) { *(f32u *)P(a) = v; }
static inline void wrf64(uint64_t a, double v) { *(f64u *)P(a) = v; }

// Ordered accesses for guest code that relies on x86 TSO (chosen by tools/memorder.py): acquire loads and release
// stores, i.e. LDAPR/STLR, which allow only TSO's reordering (a store, then a load of another address). They also stop
// clang hoisting a polled load out of a spin loop. ARM64 atomics fault when misaligned, so misaligned accesses are
// plain, with a fence on the ordering side.
#define ORDERED_OPS(N, T)                                                                                    \
    static inline T rd##N##_acq(uint64_t a) {                                                                \
        if (a & (sizeof(T) - 1)) { T v = rd##N(a); __atomic_thread_fence(__ATOMIC_ACQUIRE); return v; }      \
        return __atomic_load_n((T *)P(a), __ATOMIC_ACQUIRE);                                                 \
    }                                                                                                        \
    static inline void wr##N##_rel(uint64_t a, T v) {                                                        \
        if (a & (sizeof(T) - 1)) { __atomic_thread_fence(__ATOMIC_RELEASE); wr##N(a, v); return; }           \
        __atomic_store_n((T *)P(a), v, __ATOMIC_RELEASE);                                                    \
    }
ORDERED_OPS(8, uint8_t)
ORDERED_OPS(16, uint16_t)
ORDERED_OPS(32, uint32_t)
ORDERED_OPS(64, uint64_t)

static inline int parity8(uint64_t v) { return !__builtin_parity((unsigned)(v & 0xff)); }
static inline int8_t sat8(int16_t v) { return v > 127 ? 127 : v < -128 ? -128 : (int8_t)v; }
static inline int16_t sat16(int32_t v) { return v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v; }
static inline uint8_t usat8(int16_t v) { return v > 255 ? 255 : v < 0 ? 0 : (uint8_t)v; }
static inline uint32_t f32_bits(float f) { uint32_t v; memcpy(&v, &f, 4); return v; }

// ---- conversions: x86 results for NaN/overflow ("integer indefinite") and MXCSR rounding (bits 14:13) ----
// Host rounding is round-to-nearest; the other three modes switch it around the one operation.
#define MXCSR_RC(m) (((m) >> 13) & 3)
static inline double round_mode(double v, int mode) {  // mode: 0 nearest even, 1 down, 2 up, 3 toward zero
    return mode == 0 ? __builtin_rint(v) : mode == 1 ? __builtin_floor(v) : mode == 2 ? __builtin_ceil(v) : __builtin_trunc(v);
}
static inline uint32_t cvtt_f64_i32(double f) { return f > -2147483649.0 && f < 2147483648.0 ? (uint32_t)(int32_t)f : 0x80000000u; }
static inline uint32_t cvtt_f32_i32(float f) { return cvtt_f64_i32(f); }
static inline uint64_t cvtt_f64_i64(double f) {
    return f >= -9223372036854775808.0 && f < 9223372036854775808.0 ? (uint64_t)(int64_t)f : 0x8000000000000000ull;
}
static inline uint64_t cvtt_f32_i64(float f) { return cvtt_f64_i64(f); }
static inline uint32_t cvt_f64_i32(double f, uint32_t m) { return f == f ? cvtt_f64_i32(round_mode(f, MXCSR_RC(m))) : 0x80000000u; }
static inline uint32_t cvt_f32_i32(float f, uint32_t m) { return cvt_f64_i32(f, m); }
static inline uint64_t cvt_f64_i64(double f, uint32_t m) { return f == f ? cvtt_f64_i64(round_mode(f, MXCSR_RC(m))) : 0x8000000000000000ull; }
static inline uint64_t cvt_f32_i64(float f, uint32_t m) { return cvt_f64_i64(f, m); }
// Directed rounding (MXCSR.RC 1 down, 2 up, 3 toward zero) without fesetround, which clang moves across conversions:
// the directed result is the round-to-nearest result or its neighbour one ulp away, picked by comparing with the exact
// value (cmp: sign of nearest - exact). Overflow (inf <-> FLT_MAX) and signed zeros fall out of the same rule.
#define DIRECTED(T, NEXT, r, cmp, rc, neg)                                                                     \
    ((rc) == 1 ? ((cmp) > 0 ? NEXT(r, -(T)__builtin_inf()) : (r))                                              \
     : (rc) == 2 ? ((cmp) < 0 ? NEXT(r, (T)__builtin_inf()) : (r))                                             \
     : ((neg) ? ((cmp) < 0 ? NEXT(r, (T)__builtin_inf()) : (r)) : ((cmp) > 0 ? NEXT(r, -(T)__builtin_inf()) : (r))))
static inline __int128 i128_of_f64(double r) { return r >= 0x1p63 ? (__int128)1 << 63 : (__int128)(int64_t)r; }  // r integral
static inline float cvt_i64_f32(int64_t v, uint32_t m) {
    float r = (float)v;
    if (__builtin_expect(!MXCSR_RC(m), 1)) return r;
    __int128 d = i128_of_f64((double)r) - v;
    return DIRECTED(float, __builtin_nextafterf, r, (d > 0) - (d < 0), MXCSR_RC(m), v < 0);
}
static inline double cvt_i64_f64(int64_t v, uint32_t m) {
    double r = (double)v;
    if (__builtin_expect(!MXCSR_RC(m), 1)) return r;
    __int128 d = i128_of_f64(r) - v;
    return DIRECTED(double, __builtin_nextafter, r, (d > 0) - (d < 0), MXCSR_RC(m), v < 0);
}
static inline float cvt_f64_f32(double v, uint32_t m) {
    float r = (float)v;
    if (__builtin_expect(!MXCSR_RC(m), 1) || r != r) return r;
    double e = (double)r;  // exact
    return DIRECTED(float, __builtin_nextafterf, r, (e > v) - (e < v), MXCSR_RC(m), v < 0);
}
// roundss/sd/ps/pd imm8: bit 2 = use MXCSR.RC, else bits 1:0. NaN in: quiet NaN out.
static inline float round_f32(float v, int imm, uint32_t m) { return (float)round_mode(v, imm & 4 ? MXCSR_RC(m) : imm & 3); }
static inline double round_f64(double v, int imm, uint32_t m) { return round_mode(v, imm & 4 ? MXCSR_RC(m) : imm & 3); }

// ---- SIMD helpers ----
static inline Xmm xmm_unpack(Xmm a, Xmm b, int esz, int hi) {
    Xmm r;
    int off = hi ? 8 : 0;
    for (int k = 0; k < 8 / esz; k++) {
        memcpy(&r.b[2 * k * esz], &a.b[off + k * esz], esz);
        memcpy(&r.b[(2 * k + 1) * esz], &b.b[off + k * esz], esz);
    }
    return r;
}
static inline uint64_t psadbw_lane(Xmm a, Xmm b, int k) {
    uint64_t s = 0;
    for (int i = 8 * k; i < 8 * k + 8; i++) s += a.b[i] > b.b[i] ? a.b[i] - b.b[i] : b.b[i] - a.b[i];
    return s;
}

// SSE4.2 string compare (Intel SDM "PCMPxSTRx"). a = xmm1 (the set / ranges / needle), b = xmm2/m128 (the string).
// la/lb: explicit lengths (eax/edx, or rax/rdx with REX.W; absolute value saturated); imm bit 8 set = implicit lengths
// (up to the first zero element).
static inline int pcmpstr_elem(Xmm v, int fmt, int i) {
    switch (fmt) { case 0: return v.b[i]; case 1: return v.u16[i]; case 2: return v.i8[i]; default: return v.i16[i]; }
}
static inline uint32_t pcmpstr_res(Xmm a, Xmm b, int64_t la, int64_t lb, int imm, uint8_t *cf, uint8_t *zf, uint8_t *sf, uint8_t *of) {
    int fmt = imm & 3, n = fmt & 1 ? 8 : 16, agg = (imm >> 2) & 3, pol = (imm >> 4) & 3;
    int na, nb;
    if (imm & 0x100) {
        for (na = 0; na < n && pcmpstr_elem(a, fmt, na); na++) {}
        for (nb = 0; nb < n && pcmpstr_elem(b, fmt, nb); nb++) {}
    } else {
        uint64_t x = la < 0 ? -(uint64_t)la : (uint64_t)la, y = lb < 0 ? -(uint64_t)lb : (uint64_t)lb;
        na = x > (uint64_t)n ? n : (int)x, nb = y > (uint64_t)n ? n : (int)y;
    }
    uint32_t r = 0;
    for (int j = 0; j < n; j++) {
        int bit = 0, bj = pcmpstr_elem(b, fmt, j);
        if (agg == 0) {        // equal any
            for (int i = 0; i < na && j < nb; i++) bit |= pcmpstr_elem(a, fmt, i) == bj;
        } else if (agg == 1) { // ranges: a holds (lo, hi) pairs
            for (int i = 0; i + 1 < na && j < nb; i += 2) bit |= pcmpstr_elem(a, fmt, i) <= bj && bj <= pcmpstr_elem(a, fmt, i + 1);
        } else if (agg == 2) { // equal each
            int va = j < na, vb = j < nb;
            bit = va && vb ? pcmpstr_elem(a, fmt, j) == bj : !va && !vb;
        } else {               // equal ordered: needle a at position j of b
            bit = 1;  // needle elements past the end of b's 16/8 slots are not compared (SDM: i runs to UpperBound - j)
            for (int k = 0; k < na && j + k < n && bit; k++) bit = j + k < nb && pcmpstr_elem(a, fmt, k) == pcmpstr_elem(b, fmt, j + k);
        }
        r |= (uint32_t)bit << j;
    }
    uint32_t all = (1u << n) - 1;
    if (pol == 1) r ^= all;
    else if (pol == 3) r ^= (1u << nb) - 1;
    *cf = r != 0, *zf = nb < n, *sf = na < n, *of = r & 1;
    return r;
}
static inline uint64_t pcmpstr_index(Xmm a, Xmm b, int64_t la, int64_t lb, int imm, uint8_t *cf, uint8_t *zf, uint8_t *sf, uint8_t *of) {
    int n = imm & 1 ? 8 : 16;
    uint32_t r = pcmpstr_res(a, b, la, lb, imm, cf, zf, sf, of);
    if (!r) return (uint64_t)n;
    return imm & 0x40 ? (uint64_t)(31 - __builtin_clz(r)) : (uint64_t)__builtin_ctz(r);
}
static inline Xmm pcmpstr_mask(Xmm a, Xmm b, int64_t la, int64_t lb, int imm, uint8_t *cf, uint8_t *zf, uint8_t *sf, uint8_t *of) {
    int n = imm & 1 ? 8 : 16;
    uint32_t r = pcmpstr_res(a, b, la, lb, imm, cf, zf, sf, of);
    Xmm m = {{0}};
    if (!(imm & 0x40)) m.u32[0] = r;
    else for (int j = 0; j < n; j++) {
        if (n == 16) m.b[j] = r >> j & 1 ? 0xff : 0;
        else m.u16[j] = r >> j & 1 ? 0xffff : 0;
    }
    return m;
}

// Intel RCPSS (runtime/rcpss_tab.h; table dumped under Rosetta 2, assumed equal to Intel, not checked on Intel hardware).
// x86 NaN results (SDM 4.8.3.5): when an SSE/AVX/FMA result is NaN, x86 returns the first NaN source in operand order
// (src1, src2, src3), quieted, else the default NaN with the sign bit set; ARM picks SNaNs first and its default NaN is
// positive. xnanN_<f>(r, sources...) rebuilds r by the x86 rule; the r == r test keeps the ordinary path one compare.
#define XNAN_DEF(F, T, U, Q, DN)                                                                                   \
    static inline T xnan_pick_##F(T a, int *hit) {                                                              \
        if (a != a) { U u; memcpy(&u, &a, sizeof u); u |= Q; memcpy(&a, &u, sizeof a); *hit = 1; }             \
        return a;                                                                                               \
    }                                                                                                           \
    static inline T xnan_def_##F(void) { U u = DN; T r; memcpy(&r, &u, sizeof r); return r; }                 \
    static inline T xnan1_##F(T r, T a) {                                                                       \
        if (__builtin_expect(r == r, 1)) return r;                                                              \
        int h = 0; T x = xnan_pick_##F(a, &h); return h ? x : xnan_def_##F();                                    \
    }                                                                                                           \
    static inline T xnan2_##F(T r, T a, T b) {                                                                  \
        if (__builtin_expect(r == r, 1)) return r;                                                              \
        int h = 0; T x = xnan_pick_##F(a, &h); if (h) return x;                                                  \
        x = xnan_pick_##F(b, &h); return h ? x : xnan_def_##F();                                                 \
    }                                                                                                           \
    static inline T xnan3_##F(T r, T a, T b, T c) {                                                             \
        if (__builtin_expect(r == r, 1)) return r;                                                              \
        int h = 0; T x = xnan_pick_##F(a, &h); if (h) return x;                                                  \
        x = xnan_pick_##F(b, &h); if (h) return x;                                                              \
        x = xnan_pick_##F(c, &h); return h ? x : xnan_def_##F();                                                 \
    }
XNAN_DEF(f32, float, uint32_t, 0x00400000u, 0xffc00000u)
XNAN_DEF(f64, double, uint64_t, 0x0008000000000000ull, 0xfff8000000000000ull)

#include "rcpss_tab.h"
__attribute__((weak, noinline)) float rcpss_intel(float x) {
    uint32_t u, r;
    memcpy(&u, &x, 4);
    uint32_t s = u & 0x80000000u, e = (u >> 23) & 0xff, m = u & 0x7fffff;
    if (e == 0xff) r = m ? (u | 0x400000u) : s;
    else if (e == 0) r = s | 0x7f800000u;
    else {
        uint32_t t = RCPSS_TAB[m >> 11];
        int re = (t & 0x8000 ? 127 : 126) - ((int)e - 127);
        r = re <= 0 ? s : s | ((uint32_t)re << 23) | ((t & 0xfffu) << 11);
    }
    float f;
    memcpy(&f, &r, 4);
    return f;
}

// cpuid: a fixed Haswell-class Intel CPU (docs/PLAN.md K7): SSE3 PCLMULQDQ SSSE3 FMA3 CX16 SSE4.1 SSE4.2 POPCNT XSAVE OSXSAVE AVX,
// leaf 7 BMI1 AVX2 BMI2 ERMS, LAHF and LZCNT in 0x80000001. Unknown leaves read as zero.
static inline void cpuid_fixed(uint32_t leaf, uint32_t sub, uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d) {
    *a = *b = *c = *d = 0;
    switch (leaf) {
    case 0: *a = 7; *b = 0x756e6547; *d = 0x49656e69; *c = 0x6c65746e; break;  // "GenuineIntel"
    case 1:
        *a = 0x000306c3;  // family 6 model 0x3c stepping 3
        *b = (8u << 8);   // clflush line 64 bytes
        *c = (1u << 0) | (1u << 1) | (1u << 9) | (1u << 12) | (1u << 13) | (1u << 19) | (1u << 20) | (1u << 23) | (1u << 26) | (1u << 27) | (1u << 28);
        *d = (1u << 0) | (1u << 4) | (1u << 8) | (1u << 15) | (1u << 19) | (1u << 23) | (1u << 24) | (1u << 25) | (1u << 26);
        break;
    case 7: if (sub == 0) *b = (1u << 3) | (1u << 5) | (1u << 8) | (1u << 9); break;
    case 0x80000000: *a = 0x80000001; break;
    case 0x80000001: *c = (1u << 0) | (1u << 5); *d = (1u << 11) | (1u << 20) | (1u << 29); break;
    }
}

// ---- locked read-modify-write: lk_<op>N returns the old value; lk_casN returns the old value, stores v if it was e.
// A misaligned operand (x86 handles it with a bus lock) is done plainly: no host atomic exists for it.
#define LK_OPS(N, T)                                                                                    \
    static inline int lk_plain##N(uint64_t a) { return (a & (sizeof(T) - 1)) != 0; }                   \
    static inline T lk_xchg##N(uint64_t a, T v) {                                                       \
        if (lk_plain##N(a)) { T o; memcpy(&o, P(a), sizeof o); memcpy(P(a), &v, sizeof v); return o; }  \
        return __atomic_exchange_n((T *)P(a), v, __ATOMIC_SEQ_CST);                                    \
    }                                                                                                   \
    static inline T lk_cas##N(uint64_t a, T e, T v) {                                                   \
        if (lk_plain##N(a)) { T o; memcpy(&o, P(a), sizeof o); if (o == e) memcpy(P(a), &v, sizeof v); return o; } \
        __atomic_compare_exchange_n((T *)P(a), &e, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);           \
        return e;                                                                                       \
    }                                                                                                   \
    LK_RMW(N, T, add, +, __atomic_fetch_add) LK_RMW(N, T, sub, -, __atomic_fetch_sub)                   \
    LK_RMW(N, T, and, &, __atomic_fetch_and) LK_RMW(N, T, or, |, __atomic_fetch_or) LK_RMW(N, T, xor, ^, __atomic_fetch_xor)
#define LK_RMW(N, T, op, o, fn)                                                                         \
    static inline T lk_##op##N(uint64_t a, T v) {                                                       \
        if (lk_plain##N(a)) { T old; memcpy(&old, P(a), sizeof old); T n = (T)(old o v); memcpy(P(a), &n, sizeof n); return old; } \
        return fn((T *)P(a), v, __ATOMIC_SEQ_CST);                                                     \
    }
LK_OPS(8, uint8_t)
LK_OPS(16, uint16_t)
LK_OPS(32, uint32_t)
LK_OPS(64, uint64_t)
static inline unsigned __int128 lk_cas128(uint64_t a, unsigned __int128 e, unsigned __int128 v) {
    __atomic_compare_exchange_n((unsigned __int128 *)P(a), &e, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return e;
}

// ---- rep movs/stos: x86 element-by-element results; one memmove/memset where that is the same ----
static inline void rep_movs(uint64_t *si, uint64_t *di, uint64_t *cx, unsigned sz, int df) {
    uint64_t n = *cx * sz;
    if (!n) return;
    uint64_t s = *si, d = *di;
    if (!df && (d <= s || d - s >= n)) memmove(P(d), P(s), n);  // no forward overlap that would repeat a pattern
    else {
        int64_t st = df ? -(int64_t)sz : (int64_t)sz;
        for (uint64_t k = *cx; k; k--, s += st, d += st) memmove(P(d), P(s), sz);
    }
    *si = df ? *si - n : *si + n, *di = df ? *di - n : *di + n, *cx = 0;
}
static inline void rep_stos(uint64_t *di, uint64_t *cx, uint64_t v, unsigned sz, int df) {
    uint64_t n = *cx * sz, d = *di;
    if (!n) return;
    if (sz == 1 && !df) memset(P(d), (int)(v & 0xff), n);
    else {
        int64_t st = df ? -(int64_t)sz : (int64_t)sz;
        for (uint64_t k = *cx; k; k--, d += st) memcpy(P(d), &v, sz);
    }
    *di = df ? *di - n : *di + n, *cx = 0;
}

// ---- x87 (fmod's fprem and setjmp/longjmp's control word are all as64.exe has) ----
#define ST(i) c->st[(c->st_top + (i)) & 7]
static inline void st_push(CPU *c, double v) { c->st_top = (c->st_top - 1) & 7; c->st[c->st_top] = v; }
static inline void st_pop(CPU *c) { c->st_top = (c->st_top + 1) & 7; }
// fprem/fprem1: the exact remainder (C fmod/remainder) and the low three quotient bits in C0/C3/C1; C2 = 0 (done).
static inline double fprem_sw(double a, double b, int nearest, uint16_t *sw) {
    int q = 0;
    uint16_t ie = 0;
    double r = nearest ? __builtin_remquo(a, b, &q) : __builtin_fmod(a, b);
    if (r != r) {
        q = 0;
        if (a == a && b == b) r = -__builtin_nan(""), ie = 1;
    } else if (!nearest) {
        double b8 = 8 * b;
        q = (int)__builtin_rint(((__builtin_isinf(b8) && !__builtin_isinf(b) ? a : __builtin_fmod(a, b8)) - r) / b);
    }
    if (q < 0) q = -q;
    *sw = (uint16_t)((*sw & ~0x4700) | ie | (q & 4 ? 0x100 : 0) | (q & 2 ? 0x4000 : 0) | (q & 1 ? 0x200 : 0));
    return r;
}

static inline void vzeroupper(CPU *c) { memset(c->ymmh, 0, sizeof c->ymmh); }

// ---- exception landings (runtime/seh.c, docs/TODO.md 12) ----
// A function that an unwind can resume mid-body (a catch's continuation, an __except body, a setjmp return:
// tools/ehinfo.py) has a landing: RtlUnwindEx / RtlUnwind longjmp here with the guest registers of the target
// context in CPU and the address to go on at in `target`. entry_rsp (rsp at the function's entry, at its return
// address) names the guest frame.
typedef struct SehLanding {
    struct SehLanding *prev;
    CPU *c;
    uint64_t entry_rsp, target;
    void *host_top;
    jmp_buf jb;
} SehLanding;
static inline void seh_enter(CPU *c, SehLanding *l, uint64_t rsp) {
    l->prev = (SehLanding *)c->seh_landings, l->c = c, l->entry_rsp = rsp, l->host_top = c->host_top;
    c->seh_landings = l;
}
static inline void seh_leave(SehLanding *l) { l->c->seh_landings = l->prev; }  // cleanup: every return

// ---- provided by the runtime ----
// AS64MAC_SYNC=check (tools/lift.py): a register live mode would trust differs (after a call: site = the call; a skipped
// store: site = the function)
void sync_fail(uint64_t site, const char *reg, uint64_t got, uint64_t want);
void guest_call(CPU *c, uint64_t target);
void guest_imp(CPU *c, uint64_t target, unsigned k);  // a call through a bound IAT slot (rt.c rt_bind_imports)
void guest_call_site(CPU *c, uint64_t target, uint64_t site);  // an AS64MAC_ICPROF_BUILD lift: guest_call + counting                          // indirect call / jump, imports included
__attribute__((noreturn)) void guest_unimpl(CPU *c, uint64_t addr, const char *what);
__attribute__((noreturn)) void guest_fastfail(CPU *c, uint64_t addr);  // int 0x29: __fastfail(rcx)
__attribute__((noreturn)) void guest_div_fault(CPU *c, uint64_t addr); // #DE (division by zero / overflow)
