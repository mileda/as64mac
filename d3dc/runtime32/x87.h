// x87 fsin/fcos/fsincos/fpatan as the hardware computes them, for lockstep multiplayer (bit-exact simulation).
//
// The game (/fp:fast x87 intrinsics) does `fld dword; fsincos; fstp dword; fstp dword` (229 sites) and
// `fld dword; fld dword; fpatan; fstp dword` (130 sites). The hardware returns a 64-bit-mantissa result, then
// fstp rounds it to float. Its argument reduction uses a 66-bit pi (pi66), so fsin(x) = sin(x - k*P + k*pi/2)
// with P = pi66/2 (fsin(M_PI) = 1.2246063538223773e-16, not 1.2246467991473532e-16). The host's double
// sin/atan2 lands on the other side of a float rounding midpoint about once in 2^28 results, which in a long
// match is enough to desync.
//
// Model: v = the exact function (pi66 reduction for sin/cos), t = v rounded to 64 bits (x87 round to nearest),
// ST = t rounded to 53 bits *to odd*, so a later fstp to float gives exactly round24(t) (round-to-odd at 53 >=
// 24 + 2 bits makes the double rounding harmless). Fast path: the host result when it is provably on the
// same side of every float midpoint as v (all but ~2^-27 of calls); otherwise a double-double evaluation.
// shortcut: a fast-path ST value can differ from the round-to-odd one by 1 ulp53; only an fst m64 or further
// x87 arithmetic would see it, and no site in the game does that (all stores are fstp dword), recheck if one does.
// Intel's own error (< 1 ulp of 64 bits) is not modelled; it changes the float result only for inputs within
// 2^-64 of a float midpoint. AMD's x87 is the same within that margin.
// Functions are weak, so every translation unit that includes cpu.h shares one copy at link time.
#ifndef X87_H
#define X87_H
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef X87_FORCE_SLOW
#define X87_FORCE_SLOW 0  // tools/x87test.py sets 1 to test the double-double path on every input
#endif

typedef struct { double hi, lo; } X87dd;

static inline X87dd x87_two_sum(double a, double b) {
    double s = a + b, bb = s - a;
    return (X87dd){s, (a - (s - bb)) + (b - bb)};
}
static inline X87dd x87_dd_add(X87dd a, X87dd b) {
    X87dd s = x87_two_sum(a.hi, b.hi), t = x87_two_sum(a.lo, b.lo);
    s.lo += t.hi;
    s = x87_two_sum(s.hi, s.lo);
    s.lo += t.lo;
    return x87_two_sum(s.hi, s.lo);
}
static inline X87dd x87_dd_mul(X87dd a, X87dd b) {
    double p = a.hi * b.hi, e = __builtin_fma(a.hi, b.hi, -p);
    e += a.hi * b.lo + a.lo * b.hi;
    return x87_two_sum(p, e);
}
static inline X87dd x87_dd_mul_d(X87dd a, double b) { return x87_dd_mul(a, (X87dd){b, 0}); }

// (-1)^(n/2) / n! as double-double, n = 2..23.
static const double X87_FACT[22][2] = {
    {-0x1.0000000000000p-1, 0x0.0p+0}, {-0x1.5555555555555p-3, -0x1.5555555555555p-57},
    {0x1.5555555555555p-5, 0x1.5555555555555p-59}, {0x1.1111111111111p-7, 0x1.1111111111111p-63},
    {-0x1.6c16c16c16c17p-10, 0x1.f49f49f49f49fp-65}, {-0x1.a01a01a01a01ap-13, -0x1.a01a01a01a01ap-73},
    {0x1.a01a01a01a01ap-16, 0x1.a01a01a01a01ap-76}, {0x1.71de3a556c734p-19, -0x1.c154f8ddc6c00p-73},
    {-0x1.27e4fb7789f5cp-22, -0x1.cbbc05b4fa99ap-76}, {-0x1.ae64567f544e4p-26, 0x1.c062e06d1f209p-80},
    {0x1.1eed8eff8d898p-29, -0x1.2aec959e14c06p-83}, {0x1.6124613a86d09p-33, 0x1.f28e0cc748ebep-87},
    {-0x1.93974a8c07c9dp-37, -0x1.05d6f8a2efd1fp-92}, {-0x1.ae7f3e733b81fp-41, -0x1.1d8656b0ee8cbp-97},
    {0x1.ae7f3e733b81fp-45, 0x1.1d8656b0ee8cbp-101}, {0x1.952c77030ad4ap-49, 0x1.ac981465ddc6cp-103},
    {-0x1.6827863b97d97p-53, -0x1.eec01221a8b0bp-107}, {-0x1.2f49b46814157p-57, -0x1.2650f61dbdcb4p-112},
    {0x1.e542ba4020225p-62, 0x1.ea72b4afe3c2fp-120}, {0x1.71b8ef6dcf572p-66, -0x1.d043ae40c4647p-120},
    {-0x1.0ce396db7f853p-70, 0x1.aebcdbd20331cp-124}, {-0x1.761b41316381ap-75, 0x1.3423c7d91404fp-130},
};
#define X87_C(n) ((X87dd){X87_FACT[(n) - 2][0], X87_FACT[(n) - 2][1]})

// sin and cos of r (double-double, |r| <= ~0.8) by Taylor series; relative error ~2^-100.
static inline void x87_dd_sincos_kernel(X87dd r, X87dd *s, X87dd *c) {
    X87dd z = x87_dd_mul(r, r), ps = X87_C(23), pc = X87_C(22);
    for (int n = 21; n >= 3; n -= 2) ps = x87_dd_add(x87_dd_mul(ps, z), X87_C(n));
    for (int n = 20; n >= 2; n -= 2) pc = x87_dd_add(x87_dd_mul(pc, z), X87_C(n));
    *s = x87_dd_add(r, x87_dd_mul(x87_dd_mul(ps, z), r));
    *c = x87_dd_add((X87dd){1, 0}, x87_dd_mul(pc, z));
}

// sin and cos of (r + k*pi/2) from the kernel's values of r.
static inline void x87_dd_quadrant(int64_t k, X87dd s, X87dd c, X87dd *sn, X87dd *cs) {
    X87dd ns = {-s.hi, -s.lo}, nc = {-c.hi, -c.lo};
    switch (k & 3) {
    case 0: *sn = s, *cs = c; break;
    case 1: *sn = c, *cs = ns; break;
    case 2: *sn = ns, *cs = nc; break;
    default: *sn = nc, *cs = s; break;
    }
}

// x - k*(p1 + p2 + p3) as double-double; exact products for |k| < 2^27 (26-bit parts), x - k*p1 exact (Sterbenz).
static inline X87dd x87_reduce(double x, double k, double p1, double p2, double p3) {
    X87dd t = x87_two_sum(x - k * p1, -k * p2);
    return x87_dd_add(t, (X87dd){-k * p3, 0});
}

// Round v (normalized double-double) to 64 mantissa bits (nearest-even), then to 53 bits to odd.
__attribute__((weak, noinline)) double x87_round64_odd(X87dd v) {
    if (v.lo == 0 || v.hi == 0 || __builtin_fabs(v.hi) < 0x1p-1000 || __builtin_isinf(v.hi) || v.hi != v.hi) return v.hi;
    int same = (v.lo > 0) == (v.hi > 0);
    double b = same ? v.hi : __builtin_nextafter(v.hi, 0.0);  // v truncated toward zero to 53 bits
    double rem = same ? v.lo : (v.hi - b) + v.lo;          // v - b: same sign as v, below one ulp of b
    double g = __builtin_ldexp(1.0, __builtin_ilogb(b) - 52 - 11);  // the 64-bit grid in b's binade
    double q = __builtin_rint(rem / g);                    // b's bits are a multiple of 2^11 grid steps: parity ok
    if (q == 0) return b;
    if (__builtin_fabs(q) >= 2048) return __builtin_nextafter(b, v.hi > 0 ? __builtin_inf() : -__builtin_inf());  // up to b + ulp
    uint64_t u;
    memcpy(&u, &b, 8);
    u |= 1;  // inexact at 53 bits: round to odd
    memcpy(&b, &u, 8);
    return b;
}

// Is every value within err of s on the same side of all float rounding midpoints as s?
static inline int x87_float_safe(double s, double err) {
    float f = (float)s;
    if (__builtin_isinf(f) || s != s) return 0;
    double up = ((double)f + (double)__builtin_nextafterf(f, __builtin_inff())) * 0.5;
    double dn = ((double)f + (double)__builtin_nextafterf(f, -__builtin_inff())) * 0.5;
    return s - dn > err && up - s > err;
}

// fsincos/fsin/fcos of x (|x| < 2^63, finite). P = pi66/2 = 0xC90FDAA22168C234C * 2^-67 in 26-bit parts.
__attribute__((weak, noinline)) void x87_sincos(double x, double *sn, double *cs) {
    const double P1 = 0x1.921fb5p+0, P2 = 0x1.110b46p-26, P3 = 0x1.1a6p-54;
    double k = __builtin_rint(x * 0x1.45f306dc9c883p-1);  // x / (pi/2)
    double s = __builtin_sin(x), c = __builtin_cos(x);
    // host error (Apple libm < 1 ulp; 4 ulp allowed) + pi66 vs pi: |k| * (pi - pi66) / 2 = |k| * 2.03e-21
    double ek = __builtin_fabs(k) * 0x1.4p-68 + 0x1p-1060;
    if (!X87_FORCE_SLOW && x87_float_safe(s, __builtin_fabs(s) * 0x1p-50 + ek) && x87_float_safe(c, __builtin_fabs(c) * 0x1p-50 + ek)) {
        *sn = s, *cs = c;
        return;
    }
    if (__builtin_fabs(k) >= 0x1p27) {  // shortcut: |x| > 2e8 keeps the host values (game angles are small)
        *sn = s, *cs = c;
        return;
    }
    X87dd ds, dc, rs, rc;
    x87_dd_sincos_kernel(x87_reduce(x, k, P1, P2, P3), &ds, &dc);
    x87_dd_quadrant((int64_t)k, ds, dc, &rs, &rc);
    *sn = x87_round64_odd(rs), *cs = x87_round64_odd(rc);
}

// fpatan: atan2(y, x) to 64 bits. Slow path: one Newton step from the host value in double-double
// (theta += (y cos theta - x sin theta) / (x cos theta + y sin theta)), sin/cos with the true pi/2.
__attribute__((weak, noinline)) double x87_atan2(double y, double x) {
    double s = __builtin_atan2(y, x);
    if ((!X87_FORCE_SLOW && x87_float_safe(s, __builtin_fabs(s) * 0x1p-50 + 0x1p-1060)) || s != s) return s;
    if (y == 0 || x == 0 || __builtin_isinf(x) || __builtin_isinf(y)) {  // exactly a multiple of pi/4 (or 0)
        if (s == 0) return s;
        X87dd pio4 = {0x1.921fb54442d18p-1, 0x1.1a62633145c07p-55};
        return x87_round64_odd(x87_dd_mul_d(pio4, __builtin_rint(s / 0x1.921fb54442d18p-1)));
    }
    if (__builtin_fabs(s) < 0x1p-900 || __builtin_fabs(x) > 0x1p900 || __builtin_fabs(y) > 0x1p900) return s;  // shortcut: extreme ranges
    double k = __builtin_rint(s * 0x1.45f306dc9c883p-1);
    X87dd ks, kc, sn, cs;
    x87_dd_sincos_kernel(x87_reduce(s, k, 0x1.921fb5p+0, 0x1.110b46p-26, 0x1.1a6263p-54 + 0x1.8a2e03707344ap-81), &ks, &kc);
    x87_dd_quadrant((int64_t)k, ks, kc, &sn, &cs);
    X87dd f = x87_dd_add(x87_dd_mul_d(cs, y), x87_dd_mul_d(sn, -x));
    X87dd g = x87_dd_add(x87_dd_mul_d(cs, x), x87_dd_mul_d(sn, y));
    double d = f.hi / g.hi;  // |d| ~ 2^-53 |s|: double precision is plenty for the correction
    return x87_round64_odd(x87_two_sum(s, d));
}

// fptan, f2xm1, fyl2x, fyl2xp1 to 64 bits, like the trig ops above (double-double, then round64 to odd at 53). The
// game reaches them only through the CRT's x87 fallbacks of tan/exp/pow/log (taken when MXCSR or the FPU control
// word is not the default), but there they must match Windows too. No fast path: the results feed further x87
// arithmetic, not an fstp dword. Intel's own < 1 ulp64 error is not modelled (as above).
static const X87dd X87_LN2 = {0x1.62e42fefa39efp-1, 0x1.abc9e3b39803fp-56};
static const X87dd X87_LOG2E = {0x1.71547652b82fep+0, 0x1.777d0ffda0d24p-56};
static inline X87dd x87_dd_div(X87dd a, X87dd b) {
    double q1 = a.hi / b.hi;
    X87dd r = x87_dd_add(a, x87_dd_mul_d(b, -q1));
    double q2 = r.hi / b.hi;
    r = x87_dd_add(r, x87_dd_mul_d(b, -q2));
    return x87_dd_add(x87_two_sum(q1, q2), (X87dd){r.hi / b.hi, 0});
}
// expm1(t) for |t| <= ~0.75 by Taylor series (terms t^n/n!, ~2^-104 relative).
static inline X87dd x87_dd_expm1(X87dd t) {
    X87dd term = t, sum = t;
    for (int n = 2; n <= 30; n++) {
        term = x87_dd_mul(term, t);
        term = x87_dd_div(term, (X87dd){n, 0});
        sum = x87_dd_add(sum, term);
        if (__builtin_fabs(term.hi) < __builtin_fabs(sum.hi) * 0x1p-110) break;
    }
    return sum;
}
// ln(a) for a = a.hi + a.lo near 1 (0.7 .. 1.5): l0 = host log, then l0 + w - w^2/2 with w = a*exp(-l0) - 1 (|w| ~ 2^-52).
static inline X87dd x87_dd_ln_near1(X87dd a, double l0) {
    X87dd e = x87_dd_add((X87dd){1, 0}, x87_dd_expm1((X87dd){-l0, 0}));
    X87dd w = x87_dd_add(x87_dd_mul(a, e), (X87dd){-1, 0});
    return x87_dd_add((X87dd){l0, 0}, x87_dd_add(w, (X87dd){-0.5 * w.hi * w.hi, 0}));
}
__attribute__((weak, noinline)) double x87_tan(double x) {  // fptan, |x| < 2^63 (C2 handled by the caller)
    const double P1 = 0x1.921fb5p+0, P2 = 0x1.110b46p-26, P3 = 0x1.1a6p-54;
    double k = __builtin_rint(x * 0x1.45f306dc9c883p-1);
    if (__builtin_fabs(k) >= 0x1p27 || x == 0) return __builtin_tan(x);  // shortcut: |x| > 2e8 keeps the host value
    X87dd ds, dc, rs, rc;
    x87_dd_sincos_kernel(x87_reduce(x, k, P1, P2, P3), &ds, &dc);
    x87_dd_quadrant((int64_t)k, ds, dc, &rs, &rc);
    return x87_round64_odd(x87_dd_div(rs, rc));
}
__attribute__((weak, noinline)) double x87_f2xm1(double x) {  // 2^x - 1, defined for |x| <= 1
    if (x == 0 || x != x || __builtin_fabs(x) > 1) return __builtin_expm1(x * 0x1.62e42fefa39efp-1);
    return x87_round64_odd(x87_dd_expm1(x87_dd_mul_d(X87_LN2, x)));
}
__attribute__((weak, noinline)) double x87_fyl2x(double y, double x) {  // y * log2(x)
    if (!(x > 0) || __builtin_isinf(x) || __builtin_isinf(y) || y != y || x < 0x1p-1000 || y == 0) return y * __builtin_log2(x);
    int e = __builtin_ilogb(x);
    double m = __builtin_ldexp(x, -e);
    if (m > 0x1.6a09e667f3bcdp+0) m *= 0.5, e++;  // m in [sqrt(1/2), sqrt(2)): ln(m) has no cancellation
    X87dd l2 = x87_dd_add((X87dd){e, 0}, x87_dd_mul(x87_dd_ln_near1((X87dd){m, 0}, __builtin_log(m)), X87_LOG2E));
    if (l2.hi == 0) return 0 * y;
    return x87_round64_odd(x87_dd_mul_d(l2, y));
}
__attribute__((weak, noinline)) double x87_fyl2xp1(double y, double x) {  // y * log2(1 + x), |x| < 1 - sqrt(2)/2
    if (x == 0 || x != x || y != y || __builtin_isinf(y) || y == 0 || __builtin_fabs(x) >= 0.3) return y * (__builtin_log1p(x) * 0x1.71547652b82fep+0);
    X87dd l = x87_dd_ln_near1(x87_two_sum(1, x), __builtin_log1p(x));
    return x87_round64_odd(x87_dd_mul_d(x87_dd_mul(l, X87_LOG2E), y));
}

// fldcw: precision control is not modelled (x87 arithmetic is double = 53 bits, the Windows default 0x27f). Log the
// first load per distinct precision that is not 53 bits; MOW4MAC_X87_CWLOG=1 logs every precision change per thread
// with the site (who sets 64-bit and who restores it).
__attribute__((weak, noinline)) uint16_t fpu_cw_load(uint16_t v, uint32_t site) {
    static int seen[4], all = -1;
    static __thread int prev = 2;
    int pc = (v >> 8) & 3;
    if (all < 0) all = getenv("MOW4MAC_X87_CWLOG") != NULL;
    if (pc != 2 && !__atomic_exchange_n(&seen[pc], 1, __ATOMIC_RELAXED))
        fprintf(stderr, "[x87] fldcw 0x%x at %#x: precision %s ignored (x87 results may differ from Windows)\n", v, site, pc == 0 ? "24-bit" : pc == 3 ? "64-bit" : "reserved");
    if (all && pc != prev) fprintf(stderr, "[x87] cw 0x%x at %#x (pc %d -> %d)\n", v, site, prev, pc);
    prev = pc;
    return v;
}

// ldmxcsr: MXCSR is not modelled (round to nearest, no FTZ/DAZ, as Windows starts threads). Log the first load that
// would change rounding or flush-to-zero, since that would make SSE results differ from Windows.
__attribute__((weak, noinline)) void mxcsr_load(uint32_t v) {
    static int seen;
    if ((v & 0xffc0u) != 0x1f80u && !seen) {
        seen = 1;
        fprintf(stderr, "[x87] ldmxcsr 0x%x: rounding/FTZ/DAZ change ignored (SSE results may differ from Windows)\n", v);
    }
}
// rcpss as Intel computes it (a 12-bit table by the top 12 mantissa bits; not exact 1/x): the game's SSE2 atan2
// rounds y/x, built from this reciprocal, to a 5-bit grid, so an exact 1/x picks a different grid point near the
// edges and the angle differs in the last bit (online desync 2026-11-18, a flying sten_mkiii's matrixWorld).
// Zero/denormal -> inf, inf -> 0, NaN -> quiet NaN, results below the normal range -> 0 (all with the sign).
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

#endif
