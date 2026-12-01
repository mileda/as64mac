// The Universal CRT / VCRUNTIME140 functions ICU 56 (icuuc56.dll, icuin56.dll) imports whose form differs
// from msvcr120's, registered as "ucrt.dll" (rt.c find_host_fn tries these, then msvcr120.dll).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "heap.h"
#include "hle.h"
#include "host.h"
#include "msvcr120_stdio.h"
#include "undname.h"

// ---- onexit tables (_onexit_table_t: first, last, end) ------------------------------------------------
HOST_CDECL(ucrt, _initialize_onexit_table) { uint32_t t = ARG(0); if (t) { wr32(t, 0); wr32(t + 4, 0); wr32(t + 8, 0); } ret_i32(c, 0); }
HOST_CDECL(ucrt, _register_onexit_function) {
    uint32_t t = ARG(0), first = rd32(t), last = rd32(t + 4), end = rd32(t + 8);
    if (last == end) {
        uint32_t n = first ? (end - first) / 4 : 0, cap = n ? 2 * n : 8;
        uint32_t nb = heap_realloc(first, 4 * cap);
        if (!nb) return ret_i32(c, 0xffffffffu);
        last = nb + (last - first), first = nb, end = nb + 4 * cap;
    }
    wr32(last, ARG(1));
    wr32(t, first), wr32(t + 4, last + 4), wr32(t + 8, end);
    ret_i32(c, 0);
}
HOST_CDECL(ucrt, _execute_onexit_table) {
    uint32_t t = ARG(0), first = rd32(t), last = rd32(t + 4);
    wr32(t, 0), wr32(t + 4, 0), wr32(t + 8, 0);
    for (uint32_t p = last; p > first;) {
        p -= 4;
        uint32_t fn = rd32(p);
        if (fn) call_guest(c, fn, 0, NULL);
    }
    heap_free(first);
    ret_i32(c, 0);
}
static uint32_t ATEXIT[256], NATEXIT;
HOST_CDECL(ucrt, _crt_atexit) { if (NATEXIT < 256) ATEXIT[NATEXIT++] = ARG(0); ret_i32(c, 0); }
HOST_CDECL(ucrt, _initialize_narrow_environment) { ret_i32(c, 0); }
HOST_CDECL(ucrt, _seh_filter_dll) { ret_i32(c, 0); }  // EXCEPTION_CONTINUE_SEARCH
HOST_CDECL(ucrt, __telemetry_main_invoke_trigger) {}
HOST_CDECL(ucrt, __telemetry_main_return_trigger) {}
HOST_CDECL(ucrt, _callnewh) { ret_i32(c, 0); }
HOST_CDECL(ucrt, _purecall) { fprintf(stderr, "[mow4mac] pure virtual function call from %#x\n", rd32(c->esp)); exit(8); }
HOST_CDECL(ucrt, terminate) { fprintf(stderr, "[mow4mac] terminate() from %#x\n", rd32(c->esp)); exit(8); }

// ---- C++ EH entry points of the ICU DLLs: forwarded to mowas_2.exe's statically linked MSVC 2015 EH (guest code,
// runtime/seh.c dispatches it). ICU's FuncInfos have no try blocks, only destructors to run when a throw passes
// through ICU frames; its only throws are bad_alloc/bad_array_new_length from its operator new. These are the
// exe's addresses (build/seh_design.md): this file is the stand-in for ICU's VCRUNTIME140 in this port only.
#define EXE_CXX_THROW 0xceed5au
#define EXE_CXX_FRAME_HANDLER3 0xcef81au
HOST_CDECL(ucrt, _CxxThrowException) { call_guest(c, EXE_CXX_THROW, 2, (uint32_t[]){ARG(0), ARG(1)}); }  // no return
HOST_CDECL(ucrt, __CxxFrameHandler3) {  // eax = the ICU frame's FuncInfo, as the guest handler expects
    ret_i32(c, call_guest(c, EXE_CXX_FRAME_HANDLER3, 4, (uint32_t[]){ARG(0), ARG(1), ARG(2), ARG(3)}));
}
// (cookie *, cookie check, EXCEPTION_RECORD *, establisher frame, CONTEXT *, dispatcher context)
// shortcut: ICU's 6 __except blocks never run (ExceptionContinueSearch), dispatch it through seh.c's SEH4 path if the log shows it is reached.
HOST_CDECL(ucrt, _except_handler4_common) {
    static int logged;
    if (!logged++)
        fprintf(stderr, "[mow4mac] ICU _except_handler4_common reached (once): exception %#x flags %#x at %#x, frame %#x, from %#x: ContinueSearch\n",
                rd32(ARG(2)), rd32(ARG(2) + 4), rd32(ARG(2) + 12), ARG(3), rd32(c->esp));
    ret_i32(c, 1);  // ExceptionContinueSearch
}

// ---- type_info (vftable, __std_type_info_data { _UndecoratedName, _DecoratedName[] }) -------------------------
HOST_CDECL(ucrt, __std_type_info_compare) {  // (const data *, const data *) -> 0 if the same type
    uint32_t a = ARG(0), b = ARG(1);
    ret_i32(c, a == b ? 0 : strcmp((const char *)P(a + 5), (const char *)P(b + 5)) ? 1 : 0);
}
HOST_CDECL(ucrt, __std_type_info_name) {  // (data *, list *) -> undecorated name, cached in the data
    uint32_t d = ARG(0), cached = rd32(d);
    if (cached) return ret_i32(c, cached);
    const char *dec = (const char *)P(d + 4);
    char *u = undname_type(dec);
    uint32_t g = guest_strdup(u ? u : dec + 1);
    free(u);
    wr32(d, g);
    ret_i32(c, g);
}
// __std_exception_data { what, do_free }
HOST_CDECL(ucrt, __std_exception_copy) {
    uint32_t from = ARG(0), to = ARG(1), what = rd32(from);
    if (rd32(from + 4) && what) wr32(to, guest_strdup((const char *)P(what))), wr32(to + 4, 1);
    else wr32(to, what), wr32(to + 4, 0);
}
HOST_CDECL(ucrt, __std_exception_destroy) {
    uint32_t d = ARG(0);
    if (rd32(d + 4)) heap_free(rd32(d));
    wr32(d, 0), wr32(d + 4, 0);
}

// ---- stdio: __stdio_common_vsprintf(options u64, buffer, count, format, locale, va) -------------------------
HOST_CDECL(ucrt, __stdio_common_vsprintf) {
    enum { LEGACY_VSPRINTF_NULL_TERMINATION = 1 };
    uint32_t buf = ARG(2), n = ARG(3);
    size_t len;
    char *s = crt_vformat(ARG_STR(4), ARG(6), &len);
    if (buf && n) {
        size_t k = len < n ? len : n - 1;
        memcpy(P(buf), s, k);
        wr8(buf + k, 0);
    }
    free(s);
    ret_i32(c, !buf || len < n ? (uint32_t)len : 0xffffffffu);
}
HOST_CDECL(ucrt, __stdio_common_vswprintf) {  // wide format: converted to UTF-8, formatted, converted back
    char fmt[4096];
    if (!utf16_to_utf8(ARG(4), fmt, sizeof fmt)) fmt[0] = 0;
    for (char *p = fmt; (p = strstr(p, "%s")); p += 2) p[1] = 'S';  // %s in a wide printf is a wide string
    size_t len;
    char *s = crt_vformat(fmt, ARG(6), &len);
    uint32_t buf = ARG(2), n = ARG(3), r = buf && n ? utf8_to_utf16(s, buf, n) : (uint32_t)len;
    free(s);
    ret_i32(c, buf && r >= n ? 0xffffffffu : r);
}

// ---- small C functions msvcr120.c doesn't have ---------------------------------------------------------
HOST_CDECL(ucrt, atol) { ret_i32(c, (uint32_t)strtol(ARG_STR(0), NULL, 10)); }
HOST_CDECL(ucrt, getenv) {  // a guest copy per distinct value, kept (callers don't free it)
    const char *v = getenv(ARG_STR(0));
    ret_i32(c, v ? guest_strdup(v) : 0);
}
HOST_CDECL(ucrt, wcstombs) {  // (dst, wide src, max bytes): UTF-8 here
    char tmp[8192];
    if (!utf16_to_utf8(ARG(1), tmp, sizeof tmp)) return ret_i32(c, 0xffffffffu);
    size_t l = strlen(tmp);
    if (ARG(0)) { size_t k = l < ARG(2) ? l : ARG(2); memcpy(P(ARG(0)), tmp, k); if (k < ARG(2)) wr8(ARG(0) + k, 0); return ret_i32(c, k); }
    ret_i32(c, l);
}
// qsort(base, n, size, cmp): insertion-merge via a host copy; cmp is a guest cdecl int (*)(const void *, const void *).
static CPU *QCPU;
static uint32_t QCMP, QTMP;
static void qmerge(uint32_t base, uint32_t n, uint32_t sz) {
    if (n < 2) return;
    uint32_t h = n / 2;
    qmerge(base, h, sz), qmerge(base + h * sz, n - h, sz);
    uint32_t i = 0, j = h, k = 0;
    while (i < h && j < n) {
        uint32_t args[2] = {base + j * sz, base + i * sz};
        int32_t r = (int32_t)call_guest(QCPU, QCMP, 2, args);  // take the right one only if strictly less: stable
        if (r < 0) memcpy(P(QTMP + k * sz), P(base + j++ * sz), sz);
        else memcpy(P(QTMP + k * sz), P(base + i++ * sz), sz);
        k++;
    }
    while (i < h) memcpy(P(QTMP + k++ * sz), P(base + i++ * sz), sz);
    while (j < n) memcpy(P(QTMP + k++ * sz), P(base + j++ * sz), sz);
    memcpy(P(base), P(QTMP), n * sz);
}
HOST_CDECL(ucrt, qsort) {
    uint32_t base = ARG(0), n = ARG(1), sz = ARG(2);
    if (n < 2 || !sz) return;
    CPU *pc = QCPU; uint32_t pcmp = QCMP, ptmp = QTMP;  // nested qsort from a comparator
    QCPU = c, QCMP = ARG(3), QTMP = heap_alloc(n * sz);
    qmerge(base, n, sz);
    heap_free(QTMP);
    QCPU = pc, QCMP = pcmp, QTMP = ptmp;
}

// ---- time zone globals -------------------------------------------------------------------------------------
HOST_CDECL(ucrt, _tzset) { tzset(); }
HOST_CDECL(ucrt, __tzname) {  // char *(*)[2]
    static uint32_t arr;
    if (!arr) { tzset(); arr = heap_alloc(8); wr32(arr, guest_strdup(tzname[0])); wr32(arr + 4, guest_strdup(tzname[1])); }
    ret_i32(c, arr);
}
HOST_CDECL(ucrt, __timezone) {  // long *
    static uint32_t p;
    if (!p) { tzset(); p = heap_alloc(4); wr32(p, (uint32_t)timezone); }
    ret_i32(c, p);
}
HOST_CDECL(ucrt, _except1) { ret_f64(c, ARG_F64(3)); }  // (flags, opcode, arg, result, cw): math error path, keep result

// ---- string and math functions ICU calls through the UCRT names -----------------------------------------------
HOST_CDECL(ucrt, __std_type_info_destroy_list) {}
static uint32_t gp(const char *host_p) { return host_p ? (uint32_t)((const uint8_t *)host_p - MEM) : 0; }
HOST_CDECL(ucrt, strchr) { ret_i32(c, gp(strchr(ARG_STR(0), (int)ARG(1)))); }
HOST_CDECL(ucrt, strrchr) { ret_i32(c, gp(strrchr(ARG_STR(0), (int)ARG(1)))); }
HOST_CDECL(ucrt, strstr) { ret_i32(c, gp(strstr(ARG_STR(0), ARG_STR(1)))); }
HOST_CDECL(ucrt, strcpy) { strcpy((char *)P(ARG(0)), ARG_STR(1)); ret_i32(c, ARG(0)); }
HOST_CDECL(ucrt, strcat) { strcat((char *)P(ARG(0)), ARG_STR(1)); ret_i32(c, ARG(0)); }
HOST_CDECL(ucrt, strncpy) { strncpy((char *)P(ARG(0)), ARG_STR(1), ARG(2)); ret_i32(c, ARG(0)); }
HOST_CDECL(ucrt, strncat) { strncat((char *)P(ARG(0)), ARG_STR(1), ARG(2)); ret_i32(c, ARG(0)); }
HOST_CDECL(ucrt, abs) { ret_i32(c, (uint32_t)abs((int32_t)ARG(0))); }
#include <math.h>
HOST_CDECL(ucrt, fabs) { ret_f64(c, fabs(ARG_F64(0))); }
HOST_CDECL(ucrt, sin) { ret_f64(c, sin(ARG_F64(0))); }
HOST_CDECL(ucrt, cos) { ret_f64(c, cos(ARG_F64(0))); }
HOST_CDECL(ucrt, tan) { ret_f64(c, tan(ARG_F64(0))); }
HOST_CDECL(ucrt, asin) { ret_f64(c, asin(ARG_F64(0))); }
HOST_CDECL(ucrt, acos) { ret_f64(c, acos(ARG_F64(0))); }
HOST_CDECL(ucrt, atan) { ret_f64(c, atan(ARG_F64(0))); }
HOST_CDECL(ucrt, atan2) { ret_f64(c, atan2(ARG_F64(0), ARG_F64(2))); }
HOST_CDECL(ucrt, pow) { ret_f64(c, pow(ARG_F64(0), ARG_F64(2))); }
HOST_CDECL(ucrt, fmod) { ret_f64(c, fmod(ARG_F64(0), ARG_F64(2))); }
HOST_CDECL(ucrt, modf) { double ip, f = modf(ARG_F64(0), &ip); wrf64(ARG(2), ip); ret_f64(c, f); }
