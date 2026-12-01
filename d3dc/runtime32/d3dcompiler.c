// What the recompiled d3dcompiler_47.dll (runtime/main.c DLLS, opt-in MOW4MAC_D3DC_NEW=1) imports beyond the
// msvcr120/kernel32 functions the game already has: msvcrt.dll extras (rt.c falls back from msvcrt.dll to the
// msvcr120.dll implementations), a few kernel32/advapi32 calls and rpcrt4 UuidCreate. The game calls only
// D3DCompile (its on-demand shader permutations, 0x5ea232); file I/O is for D3DCompileFromFile and fails here.
#pragma clang diagnostic ignored "-Wdeprecated-declarations"  // CC_MD5: the hash the guest asks for
#include <CommonCrypto/CommonDigest.h>
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <wctype.h>

#include "heap.h"
#include "hle.h"
#include "host.h"
#include "proc.h"

char *crt_vformat(const char *f, uint32_t va, size_t *len);  // msvcr120_stdio.c
static void set_error(CPU *c, uint32_t e) { wr32(c->fs_base + TEB_LAST_ERROR, e); }
static uint32_t wl(uint32_t s) { uint32_t n = 0; while (rd16(s + 2 * n)) n++; return n; }
static void stub(const char *what) {
    static char seen[64][40];
    static int n;
    for (int i = 0; i < n; i++) if (!strcmp(seen[i], what)) return;
    if (n < 64) snprintf(seen[n++], 40, "%s", what);
    fprintf(stderr, "[mow4mac] d3dcompiler import stub (logged once): %s\n", what);
}
enum { EINVAL_ = 22, ERANGE_ = 34, TRUNCATE = 0xffffffffu };

// ---- msvcrt: exceptions, floating point ---------------------------------------------------------------------
HOST_CDECL(msvcrt, _XcptFilter) { ret_i32(c, 0); }  // EXCEPTION_CONTINUE_SEARCH
HOST_CDECL(msvcrt, _isnan) { ret_i32(c, isnan(ARG_F64(0)) != 0); }
HOST_CDECL(msvcrt, _finite) { ret_i32(c, isfinite(ARG_F64(0)) != 0); }
HOST_CDECL(msvcrt, _fpclass) {
    double v = ARG_F64(0);
    int k = fpclassify(v), neg = signbit(v) != 0;
    uint32_t r = k == FP_NAN ? 2 : k == FP_INFINITE ? (neg ? 4 : 0x200) : k == FP_ZERO ? (neg ? 0x20 : 0x40)
               : k == FP_SUBNORMAL ? (neg ? 0x10 : 0x80) : (neg ? 8 : 0x100);
    ret_i32(c, r);
}
HOST_CDECL(msvcrt, _clearfp) { uint32_t s = c->fpu_sw & 0x3f; c->fpu_sw &= ~0x3fu; ret_i32(c, s); }
// (new, mask): MSVC's abstract control word; only the rounding mode reaches the modelled x87 control word.
HOST_CDECL(msvcrt, _controlfp) {
    static uint32_t cw = 0x9001f;  // all exceptions masked, 53-bit precision, round to nearest
    cw = (cw & ~ARG(1)) | (ARG(0) & ARG(1));
    c->fpu_cw = (uint16_t)((c->fpu_cw & ~0xc00u) | ((cw >> 8 & 3) << 10));
    ret_i32(c, cw);
}
// _CI*: operands on the x87 stack, result replaces them (msvcr120_math.c has _CIatan2 and _CIfmod).
static void ci1(CPU *c, double (*f)(double)) { ST(0) = f(ST(0)); }
#define CI1(n) HOST_CDECL(msvcrt, _CI##n) { ci1(c, n); }
CI1(acos) CI1(asin) CI1(atan) CI1(cos) CI1(cosh) CI1(exp) CI1(log) CI1(sin) CI1(sinh) CI1(sqrt) CI1(tan) CI1(tanh)
// std::terminate (no handler is ever installed by d3dcompiler): as the CRT's default, abort with a message.
HOST(msvcrt, terminate, "?terminate@@YAXXZ", 0) { fprintf(stderr, "[d3dc] terminate() called\n"); exit(3); }
HOST_CDECL(msvcrt, _CIpow) { double y = ST(0), x = ST(1); st_pop(c); ST(0) = pow(x, y); }
// _ftol2: pops st0, truncates to int64 in edx:eax (out of range: the integer indefinite value).
static void ftol(CPU *c) {
    double v = ST(0);
    st_pop(c);
    ret_i64(c, v > -9.2233720368547758e18 && v < 9.2233720368547758e18 ? (uint64_t)(int64_t)v : 0x8000000000000000ull);
}
HOST_CDECL(msvcrt, _ftol2) { ftol(c); }
HOST_CDECL(msvcrt, _ftol2_sse) { ftol(c); }
HOST_CDECL(msvcrt, atof) { ret_f64(c, strtod(ARG_STR(0), NULL)); }

// ---- msvcrt: narrow strings -------------------------------------------------------------------------------------
HOST_CDECL(msvcrt, _strdup) { ret_i32(c, ARG(0) ? guest_strdup(ARG_STR(0)) : 0); }
HOST_CDECL(msvcrt, _mbstrlen) { ret_i32(c, strlen(ARG_STR(0))); }
HOST_CDECL(msvcrt, strnlen) { ret_i32(c, strnlen(ARG_STR(0), ARG(1))); }
HOST_CDECL(msvcrt, _stricmp) { ret_i32(c, strcasecmp(ARG_STR(0), ARG_STR(1))); }
HOST_CDECL(msvcrt, _strnicmp) { ret_i32(c, strncasecmp(ARG_STR(0), ARG_STR(1), ARG(2))); }
HOST_CDECL(msvcrt, _mbscmp) { ret_i32(c, strcmp(ARG_STR(0), ARG_STR(1))); }
HOST_CDECL(msvcrt, _memicmp) {
    const uint8_t *a = ARG_PTR(0), *b = ARG_PTR(1);
    for (uint32_t i = 0; i < ARG(2); i++)
        if (tolower(a[i]) != tolower(b[i])) return ret_i32(c, (uint32_t)(tolower(a[i]) - tolower(b[i])));
    ret_i32(c, 0);
}
HOST_CDECL(msvcrt, isalpha) { int ch = (int)ARG(0) & 0xff; ret_i32(c, isalpha(ch) ? 0x100 | (isupper(ch) ? 1 : 2) : 0); }
HOST_CDECL(msvcrt, strncpy_s) {  // (dest, size, src, count or _TRUNCATE)
    uint32_t d = ARG(0), sz = ARG(1), cnt = ARG(3);
    if (!d || !sz) return ret_i32(c, EINVAL_);
    size_t n = ARG(2) ? strlen(ARG_STR(2)) : 0;
    if (cnt != TRUNCATE && n > cnt) n = cnt;
    if (n >= sz) {
        if (cnt != TRUNCATE) return wr8(d, 0), ret_i32(c, ERANGE_);
        n = sz - 1;
        memcpy(P(d), ARG_PTR(2), n), wr8(d + n, 0);
        return ret_i32(c, 80);  // STRUNCATE
    }
    memcpy(P(d), ARG_PTR(2), n), wr8(d + n, 0);
    ret_i32(c, 0);
}
HOST_CDECL(msvcrt, strcat_s) {  // (dest, size, src)
    uint32_t d = ARG(0), sz = ARG(1);
    size_t a = strnlen(ARG_STR(0), sz), b = strlen(ARG_STR(2));
    if (a + b >= sz) return (sz ? wr8(d, 0) : (void)0), ret_i32(c, ERANGE_);
    memcpy(P(d + a), ARG_PTR(2), b + 1);
    ret_i32(c, 0);
}
HOST_CDECL(msvcrt, vsprintf_s) {  // (buf, size, fmt, va)
    size_t n;
    char *s = crt_vformat(ARG_STR(2), ARG(3), &n);
    uint32_t r = n < ARG(1) ? (uint32_t)n : 0xffffffffu;
    if (r != 0xffffffffu) memcpy(P(ARG(0)), s, n + 1);
    else if (ARG(1)) wr8(ARG(0), 0);
    free(s);
    ret_i32(c, r);
}
// sscanf(str, fmt, ...): one conversion at a time through the host's sscanf, %n tracking the position.
HOST_CDECL(msvcrt, sscanf) {
    const char *s = ARG_STR(0), *f = ARG_STR(1);
    uint32_t va = ARG_ADDR(2);
    int got = 0;
    size_t pos = 0;
    while (*f) {
        if (isspace((unsigned char)*f)) { while (isspace((unsigned char)s[pos])) pos++; f++; continue; }
        if (*f != '%' || f[1] == '%') {
            if (*f == '%') f++;
            if (s[pos] != *f) break;
            pos++, f++;
            continue;
        }
        const char *st = f++;
        int skip = *f == '*';
        if (skip) f++;
        while (isdigit((unsigned char)*f)) f++;
        int l = 0, h = 0;
        if (!strncmp(f, "I64", 3) || !strncmp(f, "ll", 2)) l = 2, f += *f == 'I' ? 3 : 2;
        else if (*f == 'l') l = 1, f++;
        else if (*f == 'h') h = 1, f++;
        char conv = *f, spec[64];
        if (conv == '[') { const char *e = strchr(f + 2, ']'); if (!e) break; f = e; }
        f++;
        int sl = snprintf(spec, sizeof spec, "%.*s%%n", (int)(f - st), st);
        if (sl >= (int)sizeof spec) break;
        (void)l;
        int used = -1, r;
        if (conv == 'n') { if (!skip) wr32(rd32(va), (uint32_t)pos), va += 4; continue; }
        if (skip) {
            char tmp[4096];
            if (conv == 'd' || conv == 'i' || conv == 'u' || conv == 'x' || conv == 'X' || conv == 'o') { long long v; r = sscanf(s + pos, "%lld%n", &v, &used); }
            else if (strchr("eEfgGaA", conv)) { double v; r = sscanf(s + pos, "%lf%n", &v, &used); }
            else { r = sscanf(s + pos, "%4095s%n", tmp, &used); }
            if (r < 1) break;
            pos += used;
            continue;
        }
        uint32_t p = rd32(va);
        va += 4;
        // rebuild a host spec with host-sized targets
        char hs[64];
        if (strchr("diuxXo", conv)) {
            long long v = 0;
            snprintf(hs, sizeof hs, "%%ll%c%%n", conv);
            if ((r = sscanf(s + pos, hs, &v, &used)) < 1) break;
            if (l == 2) wr64(p, (uint64_t)v); else if (h) wr16(p, (uint16_t)v); else wr32(p, (uint32_t)v);
        } else if (strchr("eEfgGaA", conv)) {
            double v = 0;
            if ((r = sscanf(s + pos, "%lf%n", &v, &used)) < 1) break;
            if (l) wrf64(p, v); else wrf32(p, (float)v);
        } else if (conv == 'c') {
            if (!s[pos]) break;
            wr8(p, (uint8_t)s[pos]), used = 1;
        } else {  // %s or %[...]: copied as is (no width check, as sscanf without a width)
            char *buf = malloc(strlen(s + pos) + 1);
            r = sscanf(s + pos, spec, buf, &used);
            if (r < 1) { free(buf); break; }
            memcpy(P(p), buf, strlen(buf) + 1), free(buf);
        }
        pos += used, got++;
    }
    ret_i32(c, got ? (uint32_t)got : (s[0] ? 0 : 0xffffffffu));
}
// bsearch(key, base, num, width, compare): compare is a cdecl guest function (key, element).
HOST_CDECL(msvcrt, bsearch) {
    uint32_t key = ARG(0), base = ARG(1), lo = 0, hi = ARG(2), w = ARG(3), cmp = ARG(4);
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2, args[2] = {key, base + mid * w};
        int32_t r = (int32_t)call_guest(c, cmp, 2, args);
        if (!r) return ret_i32(c, base + mid * w);
        if (r < 0) hi = mid; else lo = mid + 1;
    }
    ret_i32(c, 0);
}
HOST_CDECL(msvcrt, time) {
    uint32_t t = (uint32_t)time(NULL);
    if (ARG(0)) wr32(ARG(0), t);
    ret_i32(c, t);
}
HOST_CDECL(msvcrt, __unDName) { stub("msvcrt!__unDName"); ret_i32(c, 0); }

// ---- msvcrt: wide strings ---------------------------------------------------------------------------------------
static uint16_t wlow(uint16_t ch) { return ch < 0x80 ? (uint16_t)tolower(ch) : (uint16_t)towlower(ch); }
HOST_CDECL(msvcrt, iswdigit) { ret_i32(c, (ARG(0) & 0xffff) >= '0' && (ARG(0) & 0xffff) <= '9' ? 4 : 0); }
HOST_CDECL(msvcrt, towlower) { ret_i32(c, wlow((uint16_t)ARG(0))); }
HOST_CDECL(msvcrt, wcschr) {
    for (uint32_t s = ARG(0);; s += 2) {
        uint16_t ch = rd16(s);
        if (ch == (uint16_t)ARG(1)) return ret_i32(c, s);
        if (!ch) return ret_i32(c, 0);
    }
}
HOST_CDECL(msvcrt, wcsrchr) {
    uint32_t r = 0;
    for (uint32_t s = ARG(0);; s += 2) {
        uint16_t ch = rd16(s);
        if (ch == (uint16_t)ARG(1)) r = s;
        if (!ch) return ret_i32(c, r);
    }
}
static int wcmp(uint32_t a, uint32_t b, uint32_t n, int ic) {
    for (uint32_t i = 0; i < n; i++) {
        uint16_t x = rd16(a + 2 * i), y = rd16(b + 2 * i);
        if (ic) x = wlow(x), y = wlow(y);
        if (x != y) return x < y ? -1 : 1;
        if (!x) return 0;
    }
    return 0;
}
HOST_CDECL(msvcrt, wcsncmp) { ret_i32(c, (uint32_t)wcmp(ARG(0), ARG(1), ARG(2), 0)); }
HOST_CDECL(msvcrt, _wcsnicmp) { ret_i32(c, (uint32_t)wcmp(ARG(0), ARG(1), ARG(2), 1)); }
HOST_CDECL(msvcrt, _wcsicmp) { ret_i32(c, (uint32_t)wcmp(ARG(0), ARG(1), 0xffffffffu, 1)); }
// Copies n units of src (and a NUL) to dest at offset `at`; the *_s error rules of wcsncpy_s/wcscat_s/wcsncat_s.
static uint32_t wput(uint32_t d, uint32_t sz, uint32_t at, uint32_t src, uint32_t n, int trunc) {
    if (!d || !sz) return EINVAL_;
    if (at >= sz) return wr16(d, 0), EINVAL_;
    if (at + n >= sz) {
        if (!trunc) return wr16(d, 0), ERANGE_;
        n = sz - 1 - at;
        for (uint32_t i = 0; i < n; i++) wr16(d + 2 * (at + i), rd16(src + 2 * i));
        wr16(d + 2 * (at + n), 0);
        return 80;
    }
    for (uint32_t i = 0; i < n; i++) wr16(d + 2 * (at + i), rd16(src + 2 * i));
    wr16(d + 2 * (at + n), 0);
    return 0;
}
static uint32_t wnlen(uint32_t s, uint32_t max) { uint32_t n = 0; while (n < max && rd16(s + 2 * n)) n++; return n; }
HOST_CDECL(msvcrt, wcsncpy_s) {  // (dest, size, src, count)
    uint32_t n = wnlen(ARG(2), ARG(3) == TRUNCATE ? 0xffffffffu : ARG(3));
    ret_i32(c, wput(ARG(0), ARG(1), 0, ARG(2), n, ARG(3) == TRUNCATE));
}
HOST_CDECL(msvcrt, wcscat_s) { ret_i32(c, wput(ARG(0), ARG(1), wnlen(ARG(0), ARG(1)), ARG(2), wl(ARG(2)), 0)); }
HOST_CDECL(msvcrt, wcsncat_s) {  // (dest, size, src, count)
    uint32_t n = wnlen(ARG(2), ARG(3) == TRUNCATE ? 0xffffffffu : ARG(3));
    ret_i32(c, wput(ARG(0), ARG(1), wnlen(ARG(0), ARG(1)), ARG(2), n, ARG(3) == TRUNCATE));
}
HOST_CDECL(msvcrt, wcstol) {  // (str, end, base): ASCII digits only
    char b[64];
    uint32_t s = ARG(0), i = 0;
    for (; i < 63 && rd16(s + 2 * i) && rd16(s + 2 * i) < 0x80; i++) b[i] = (char)rd16(s + 2 * i);
    b[i] = 0;
    char *e;
    long v = strtol(b, &e, (int)ARG(2));
    if (ARG(1)) wr32(ARG(1), s + 2 * (uint32_t)(e - b));
    ret_i32(c, (uint32_t)(int32_t)(v > 0x7fffffffL ? 0x7fffffffL : v < -0x80000000L ? -0x80000000L : v));
}
HOST_CDECL(msvcrt, _wgetenv) { ret_i32(c, 0); }
// Wide printf: the format goes through crt_vformat in UTF-8 with %s/%c meaning wide (and %S/%C narrow).
static char *wformat(uint32_t wf, uint32_t va, size_t *len) {
    char f8[4096], g[8192];
    if (!utf16_to_utf8(wf, f8, sizeof f8)) return NULL;
    size_t k = 0;
    for (const char *p = f8; *p && k < sizeof g - 4; p++) {
        g[k++] = *p;
        if (*p != '%') continue;
        if (p[1] == '%') { g[k++] = *++p; continue; }
        while (p[1] && strchr("-+ #0123456789.*", p[1]) && k < sizeof g - 4) g[k++] = *++p;
        int sized = p[1] == 'h' || p[1] == 'l' || p[1] == 'w';
        char conv = p[1 + sized];
        if (!sized && (conv == 's' || conv == 'c')) g[k++] = 'l';
        else if (!sized && (conv == 'S' || conv == 'C')) { g[k++] = 'h'; g[k++] = (char)tolower(conv); p++; }
    }
    g[k] = 0;
    return crt_vformat(g, va, len);
}
static uint32_t wout(uint32_t buf, uint32_t cap, uint32_t wf, uint32_t va) {  // units written, or -1 if cut
    size_t n;
    char *s = wformat(wf, va, &n);
    if (!s) return 0xffffffffu;
    uint32_t r = cap ? utf8_to_utf16(s, buf, cap) : 0;
    free(s);
    if (cap && r < cap && rd16(buf + 2 * r) == 0) return r;
    if (cap) wr16(buf + 2 * (cap - 1), 0);
    return 0xffffffffu;
}
HOST_CDECL(msvcrt, _vsnwprintf) { ret_i32(c, wout(ARG(0), ARG(1), ARG(2), ARG(3))); }
HOST_CDECL(msvcrt, swprintf_s) { ret_i32(c, wout(ARG(0), ARG(1), ARG(2), ARG_ADDR(3))); }
HOST_CDECL(msvcrt, _snwprintf_s) {  // (buf, size, count, fmt, ...)
    uint32_t cap = ARG(2) != TRUNCATE && ARG(2) + 1 < ARG(1) ? ARG(2) + 1 : ARG(1);
    ret_i32(c, wout(ARG(0), cap, ARG(3), ARG_ADDR(4)));
}
// Paths: only what D3DCompileFromFile would use; D3DCompile never does.
HOST_CDECL(msvcrt, _wsplitpath_s) { stub("msvcrt!_wsplitpath_s"); ret_i32(c, EINVAL_); }
HOST_CDECL(msvcrt, _wmakepath_s) { stub("msvcrt!_wmakepath_s"); ret_i32(c, EINVAL_); }
HOST_CDECL(msvcrt, _wfullpath) { stub("msvcrt!_wfullpath"); ret_i32(c, 0); }
// Low-level file I/O: fails (D3DCompileFromFile / D3DWriteBlobToFile only).
HOST_CDECL(msvcrt, _wsopen) { stub("msvcrt!_wsopen"); crt_set_errno(c, 2); ret_i32(c, 0xffffffffu); }
HOST_CDECL(msvcrt, _open_osfhandle) { stub("msvcrt!_open_osfhandle"); ret_i32(c, 0xffffffffu); }
HOST_CDECL(msvcrt, _get_osfhandle) { ret_i32(c, 0xffffffffu); }
HOST_CDECL(msvcrt, _close) { ret_i32(c, 0xffffffffu); }
HOST_CDECL(msvcrt, _read) { ret_i32(c, 0xffffffffu); }
HOST_CDECL(msvcrt, _write) { ret_i32(c, 0xffffffffu); }
HOST_CDECL(msvcrt, _chsize) { ret_i32(c, 0xffffffffu); }
HOST_CDECL(msvcrt, _lseeki64) { ret_i64(c, ~0ull); }
HOST_CDECL(msvcrt, fread) { stub("msvcrt!fread"); ret_i32(c, 0); }
HOST_CDECL(msvcrt, ftell) { ret_i32(c, 0xffffffffu); }

// ---- kernel32 ---------------------------------------------------------------------------------------------------
HOST_STDCALL(kernel32, LocalAlloc, 8) { ret_i32(c, ARG(0) & 0x40 ? heap_calloc(1, ARG(1)) : heap_alloc(ARG(1))); }  // LMEM_ZEROINIT
HOST_STDCALL(kernel32, LocalFree, 4) { heap_free(ARG(0)); ret_i32(c, 0); }
HOST_STDCALL(kernel32, lstrcmpiA, 8) { ret_i32(c, (uint32_t)strcasecmp(ARG(0) ? ARG_STR(0) : "", ARG(1) ? ARG_STR(1) : "")); }
HOST_STDCALL(kernel32, ExpandEnvironmentStringsW, 12) {  // (src, dst, size): copied unexpanded
    uint32_t n = wl(ARG(0)) + 1;
    if (ARG(1) && ARG(2) >= n) for (uint32_t i = 0; i < n; i++) wr16(ARG(1) + 2 * i, rd16(ARG(0) + 2 * i));
    ret_i32(c, n);
}
HOST_STDCALL(kernel32, FlushViewOfFile, 8) { ret_i32(c, 1); }
HOST_STDCALL(kernel32, DeviceIoControl, 32) { set_error(c, 1); ret_i32(c, 0); }  // ERROR_INVALID_FUNCTION

// ---- advapi32: no registry keys; MD5/SHA hashes on CommonCrypto ---------------------------------------------------
HOST_STDCALL(advapi32, RegOpenKeyExW, 20) { ret_i32(c, 2); }     // ERROR_FILE_NOT_FOUND
HOST_STDCALL(advapi32, RegQueryValueExW, 24) { ret_i32(c, 2); }
HOST_STDCALL(advapi32, CryptAcquireContextW, 20) { if (ARG(0)) wr32(ARG(0), 0x4350); ret_i32(c, 1); }
HOST_STDCALL(advapi32, CryptReleaseContext, 8) { ret_i32(c, 1); }
typedef struct { uint32_t alg; union { CC_MD5_CTX md5; CC_SHA1_CTX sha1; CC_SHA256_CTX sha256; } u; } Hash;
enum { CALG_MD5 = 0x8003, CALG_SHA1 = 0x8004, CALG_SHA256 = 0x800c };
HOST_STDCALL(advapi32, CryptCreateHash, 20) {  // (prov, alg, key, flags, &hash): the handle is a host pointer index
    uint32_t alg = ARG(1);
    if (alg != CALG_MD5 && alg != CALG_SHA1 && alg != CALG_SHA256) { stub("advapi32!CryptCreateHash: other algorithm"); set_error(c, 0x80090008u); return ret_i32(c, 0); }
    uint32_t g = heap_calloc(1, sizeof(Hash));
    Hash *h = (Hash *)P(g);
    h->alg = alg;
    if (alg == CALG_MD5) CC_MD5_Init(&h->u.md5); else if (alg == CALG_SHA1) CC_SHA1_Init(&h->u.sha1); else CC_SHA256_Init(&h->u.sha256);
    wr32(ARG(4), g);
    ret_i32(c, 1);
}
HOST_STDCALL(advapi32, CryptHashData, 16) {  // (hash, data, len, flags)
    Hash *h = (Hash *)P(ARG(0));
    if (h->alg == CALG_MD5) CC_MD5_Update(&h->u.md5, ARG_PTR(1), ARG(2));
    else if (h->alg == CALG_SHA1) CC_SHA1_Update(&h->u.sha1, ARG_PTR(1), ARG(2));
    else CC_SHA256_Update(&h->u.sha256, ARG_PTR(1), ARG(2));
    ret_i32(c, 1);
}
HOST_STDCALL(advapi32, CryptGetHashParam, 20) {  // (hash, param, data, &len, flags): HP_HASHVAL 2, HP_HASHSIZE 4
    Hash *h = (Hash *)P(ARG(0));
    uint32_t n = h->alg == CALG_MD5 ? 16 : h->alg == CALG_SHA1 ? 20 : 32;
    if (ARG(1) == 4) { if (ARG(2)) wr32(ARG(2), n); wr32(ARG(3), 4); return ret_i32(c, 1); }
    if (ARG(1) != 2) return set_error(c, 0x80090009u), ret_i32(c, 0);  // NTE_BAD_FLAGS
    if (!ARG(2)) return wr32(ARG(3), n), ret_i32(c, 1);
    if (rd32(ARG(3)) < n) return wr32(ARG(3), n), set_error(c, 234), ret_i32(c, 0);  // ERROR_MORE_DATA
    Hash copy = *h;  // finishing does not end the guest's hash object
    uint8_t out[32];
    if (h->alg == CALG_MD5) CC_MD5_Final(out, &copy.u.md5); else if (h->alg == CALG_SHA1) CC_SHA1_Final(out, &copy.u.sha1); else CC_SHA256_Final(out, &copy.u.sha256);
    memcpy(P(ARG(2)), out, n), wr32(ARG(3), n);
    ret_i32(c, 1);
}
HOST_STDCALL(advapi32, CryptDestroyHash, 4) { heap_free(ARG(0)); ret_i32(c, 1); }

// ---- rpcrt4 -------------------------------------------------------------------------------------------------------
HOST_STDCALL(rpcrt4, UuidCreate, 4) {
    uint8_t *u = P(ARG(0));
    arc4random_buf(u, 16);
    u[7] = (uint8_t)((u[7] & 0x0f) | 0x40), u[8] = (uint8_t)((u[8] & 0x3f) | 0x80);  // version 4 (Data3 is little-endian)
    ret_i32(c, 0);
}

// ---- self test (MOW4MAC_D3DC_SELFTEST=<list>, runtime/main.c, after DllMain) ----------------------------------------
// Each line of <list>: a shipped .pso (gamelogic.pak shader/cache/dx11.0: 1 byte key length, key
// "file[Entry]$DEF$DEF#value...", then the DXBC) and the extracted shader/dx10 directory. The source file is
// recompiled with D3DCompile (the game's arguments: flags 0, an include handler reading that directory) and the DXBC
// compared byte for byte. Prints one "[d3dc] ..." line per shader and a summary, then exits.
static char INC_DIR[1024];
static uint8_t *slurp(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long k = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(k > 0 ? (size_t)k : 1);
    *n = fread(b, 1, (size_t)k, f);
    fclose(f);
    return b;
}
// ID3DInclude::Open(this, type, name, parent data, &data, &bytes) / Close(this, data)
HOST_STDCALL(d3dctest, Open, 24) {
    char p[2048], name[512];
    snprintf(name, sizeof name, "%s", ARG_STR(2));
    for (char *q = name; *q; q++) if (*q == '\\') *q = '/';
    snprintf(p, sizeof p, "%s/%s", INC_DIR, name);
    size_t n;
    uint8_t *b = slurp(p, &n);
    if (!b) { fprintf(stderr, "[d3dc] include %s not found\n", name); return ret_i32(c, 0x80004005u); }
    uint32_t g = heap_alloc((uint32_t)n + 1);
    memcpy(P(g), b, n), wr8(g + (uint32_t)n, 0), free(b);
    wr32(ARG(4), g), wr32(ARG(5), (uint32_t)n);
    ret_i32(c, 0);
}
HOST_STDCALL(d3dctest, Close, 8) { heap_free(ARG(1)); ret_i32(c, 0); }

static uint32_t blob_call(CPU *c, uint32_t blob, int slot) {  // ID3DBlob: 3 GetBufferPointer, 4 GetBufferSize, 2 Release
    uint32_t a[1] = {blob};
    return call_guest(c, rd32(rd32(blob) + 4 * (uint32_t)slot), 1, a);
}
void d3dc_selftest(CPU *c, uint32_t base, const char *list) {
    uint32_t compile = rt_export(base, "D3DCompile");
    uint32_t inc = heap_alloc(8), vt = heap_alloc(8);
    wr32(vt, rt_thunk("d3dctest.dll", "Open")), wr32(vt + 4, rt_thunk("d3dctest.dll", "Close")), wr32(inc, vt);
    FILE *lf = fopen(list, "r");
    if (!lf || !compile) { fprintf(stderr, "[d3dc] selftest: no list %s or no D3DCompile\n", list); exit(2); }
    char line[4096];
    int total = 0, same = 0, failed = 0;
    while (fgets(line, sizeof line, lf)) {
        char *tab = strchr(line, '\t'), *nl = strchr(line, '\n');
        if (nl) *nl = 0;
        if (!tab) continue;
        *tab = 0;
        snprintf(INC_DIR, sizeof INC_DIR, "%s", tab + 1);
        size_t pn, sn;
        uint8_t *pso = slurp(line, &pn);
        if (!pso || pn < 2 || pn < 1u + pso[0] + 32) { free(pso); continue; }
        char key[256];
        memcpy(key, pso + 1, pso[0]), key[pso[0]] = 0;
        const uint8_t *ref = pso + 1 + pso[0];
        size_t refn = pn - 1 - pso[0];
        // key: file[Entry]$A$B#v
        char file[128], entry[64];
        const char *lb = strchr(key, '['), *rb = lb ? strchr(lb, ']') : NULL;
        if (!lb || !rb) { free(pso); continue; }
        snprintf(file, sizeof file, "%.*s", (int)(lb - key), key);
        snprintf(entry, sizeof entry, "%.*s", (int)(rb - lb - 1), lb + 1);
        // target from the reference's SHDR/SHEX version token
        uint32_t cnt = *(uint32_t *)(ref + 28), ver = 0;
        for (uint32_t k = 0; k < cnt && 32 + 4 * k < refn; k++) {
            uint32_t o = *(uint32_t *)(ref + 32 + 4 * k);
            if (o + 12 <= refn && (!memcmp(ref + o, "SHDR", 4) || !memcmp(ref + o, "SHEX", 4))) ver = *(uint32_t *)(ref + o + 8);
        }
        static const char *const kind[] = {"ps", "vs", "gs", "hs", "ds", "cs"};
        char target[16];
        snprintf(target, sizeof target, "%s_%u_%u", (ver >> 16) < 6 ? kind[ver >> 16] : "xx", (ver >> 4) & 15, ver & 15);
        // defines: D3D_SHADER_MACRO { name, definition } pairs, then { NULL, NULL }
        uint32_t macros = heap_calloc(64, 8), nm = 0;
        for (char *d = strchr(rb, '$'); d && nm < 63; nm++) {
            char *e = strchr(d + 1, '$'), *h;
            char def[128];
            snprintf(def, sizeof def, "%.*s", (int)(e ? e - d - 1 : (long)strlen(d + 1)), d + 1);
            h = strchr(def, '#');
            if (h) *h = 0;
            wr32(macros + 8 * nm, guest_strdup(def)), wr32(macros + 8 * nm + 4, guest_strdup(h ? h + 1 : "1"));
            d = e;
        }
        char sp[2048];
        snprintf(sp, sizeof sp, "%s/%s.hlsl", INC_DIR, file);
        uint8_t *src = slurp(sp, &sn);
        if (!src) { fprintf(stderr, "[d3dc] %s: no source %s\n", key, sp); free(pso); failed++, total++; continue; }
        uint32_t gsrc = heap_alloc((uint32_t)sn + 1), out = heap_calloc(1, 8);
        memcpy(P(gsrc), src, sn), free(src);
        uint32_t gname = guest_strdup(file), gentry = guest_strdup(entry), gtarget = guest_strdup(target);
        uint32_t args[11] = {gsrc, (uint32_t)sn, gname, macros, inc, gentry, gtarget, 0, 0, out, out + 4};
        uint32_t hr = call_guest(c, compile, 11, args), code = rd32(out), err = rd32(out + 4);
        total++;
        if (hr || !code) {
            failed++;
            fprintf(stderr, "[d3dc] %s (%s %s): D3DCompile %#x: %s\n", key, entry, target, hr,
                    err ? (const char *)P(blob_call(c, err, 3)) : "(no message)");
        } else {
            uint32_t bp = blob_call(c, code, 3), bn = blob_call(c, code, 4);
            size_t at = 0;
            while (at < bn && at < refn && rd8(bp + (uint32_t)at) == ref[at]) at++;
            if (at == bn && bn == refn) same++, fprintf(stderr, "[d3dc] %s (%s): identical, %u bytes\n", key, target, bn);
            else fprintf(stderr, "[d3dc] %s (%s): differs at byte %zu (%u vs %zu bytes)\n", key, target, at, bn, refn);
            if (getenv("MOW4MAC_D3DC_SELFTEST_OUT")) {  // the blob, to compare by hand
                char op[2048];
                snprintf(op, sizeof op, "%s/%d.dxbc", getenv("MOW4MAC_D3DC_SELFTEST_OUT"), total);
                FILE *o = fopen(op, "wb");
                if (o) fwrite(P(bp), 1, bn, o), fclose(o);
            }
            blob_call(c, code, 2);
        }
        if (err) blob_call(c, err, 2);
        free(pso);
    }
    fclose(lf);
    fprintf(stderr, "[d3dc] selftest: %d shaders, %d identical, %d failed to compile\n", total, same, failed);
    exit(0);
}
