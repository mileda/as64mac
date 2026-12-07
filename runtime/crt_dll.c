// The DLL CRT (vcruntime140, msvcp140, api-ms-win-crt-*) that the ICU DLLs import. as64.exe links the same CRT
// statically, so crt_alias binds an import to the exe's function or variable of the same name (build/crt_alias.c,
// tools/crt_alias.py): one CRT state for the whole process, as one ucrtbase.dll gives on Windows. The few names the exe
// lacks are implemented here, some on top of the exe's own CRT internals (_Cnd_wait, __stdio_common_vswprintf among
// them); the msvcp140 throwers bind by their demangled names (tools/crt_alias.py SAME).
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "host.h"

extern const struct { const char *name; uint64_t addr; } CRT_ALIAS[];
extern const int CRT_ALIAS_COUNT;

// std::_Raise_handler: a function pointer variable (a data import), null unless set_unexpected-style code sets it.
static uint64_t RAISE_HANDLER;

uint64_t crt_alias(const char *dll, const char *name) {
    static const char *const crt[] = {"vcruntime140", "msvcp140", "api-ms-win-crt-", "ucrtbase"};
    int is_crt = 0;
    for (size_t i = 0; i < sizeof crt / sizeof *crt; i++) is_crt |= !strncasecmp(dll, crt[i], strlen(crt[i]));
    if (!is_crt) return 0;
    if (!strcmp(name, "?_Raise_handler@std@@3P6AXAEBVexception@stdext@@@ZEA")) return (uint64_t)(uintptr_t)&RAISE_HANDLER;
    for (int i = 0; i < CRT_ALIAS_COUNT; i++)
        if (!strcmp(CRT_ALIAS[i].name, name)) return CRT_ALIAS[i].addr;
    return 0;
}

#define RUNTIME "api-ms-win-crt-runtime-l1-1-0.dll"
// DLL CRT startup (__scrt_dllmain_before_initialize_c): the exe's CRT owns argv and the environment; nothing to set up.
HOST_IN(crt_runtime, RUNTIME, _configure_narrow_argv, "_configure_narrow_argv") { ret_i32(c, 0); }
HOST_IN(crt_runtime, RUNTIME, _initialize_narrow_environment, "_initialize_narrow_environment") { ret_i32(c, 0); }
// shortcut: quick_exit handlers of the DLLs are dropped; the game never calls quick_exit (no import of it in as64.exe).
HOST_IN(crt_runtime, RUNTIME, _crt_at_quick_exit, "_crt_at_quick_exit") { ret_i32(c, 0); }
// Frees the type_info name cache at DLL detach; the process is exiting then.
HOST(vcruntime140, __std_type_info_destroy_list) {}

#define MATH "api-ms-win-crt-math-l1-1-0.dll"
// _dclass: FP_INFINITE 1, FP_NAN 2, FP_NORMAL -1, FP_SUBNORMAL -2, FP_ZERO 0 (UCRT's values, not the C99 macros).
HOST_IN(crt_math, MATH, _dclass, "_dclass") {
    double x = ARG_F64(0);
    ret_i32(c, isnan(x) ? 2 : isinf(x) ? 1 : x == 0 ? 0 : fpclassify(x) == FP_SUBNORMAL ? (uint32_t)-2 : (uint32_t)-1);
}
HOST_IN(crt_math, MATH, _dsign, "_dsign") { ret_i32(c, signbit(ARG_F64(0)) ? 0x8000 : 0); }
HOST_IN(crt_math, MATH, round, "round") { ret_f64(c, round(ARG_F64(0))); }  // exact: half away from zero everywhere

HOST_IN(crt_string, "api-ms-win-crt-string-l1-1-0.dll", strncpy, "strncpy") {
    ret_i64(c, (uint64_t)(uintptr_t)strncpy(ARG_PTR(0), ARG_STR(1), ARG(2)));
}
// UCRT atoi saturates at INT_MIN/INT_MAX (host atoi is undefined there).
HOST_IN(crt_convert, "api-ms-win-crt-convert-l1-1-0.dll", atoi, "atoi") {
    long v = strtol(ARG_STR(0), NULL, 10);
    ret_i32(c, (uint32_t)(int)(v > INT_MAX ? INT_MAX : v < INT_MIN ? INT_MIN : v));
}

// The exe's UCRT internals these wrap: as64.exe's addresses by build/syms.tsv name, in build/crt_alias.c (tools/crt_alias.py
// fails the build if one is missing). Functions: __acrt_lock / __acrt_unlock(id), tzset_nolock(), _invalid_parameter /
// _invoke_watson(expr, fn, file, line, reserved), _seh_filter_exe(code, pointers),
// common_vsprintf<format_validation_base, wchar_t>(options, buffer, count, format, __crt_cached_ptd_host &, arglist),
// __crt_cached_ptd_host::get_raw_ptd(host); data: __acrt_locale_changed_data (dword), __acrt_initial_locale_pointers (16 bytes)
extern const uint64_t ACRT_LOCK, ACRT_UNLOCK, TZSET_NOLOCK, INVALID_PARAMETER, INVOKE_WATSON, SEH_FILTER_EXE, COMMON_VSWPRINTF,
    GET_RAW_PTD, LOCALE_CHANGED, INITIAL_LOCALE;
#define ACRT_TIME_LOCK 6                        // __acrt_time_lock (as __tzset passes it)

// UCRT __stdio_common_vswprintf (options, buffer, count, format, locale, arglist): icuin77's Win32NumberFormat
// _snwprintf(buf, 32, L"%.16f" / L"%I32d" / L"%I64d"). It runs the exe's common_vsprintf for wchar_t (its termination
// and return value follow the options, LEGACY_VSPRINTF_NULL_TERMINATION here) with a __crt_cached_ptd_host built and
// settled as the exe's __stdio_common_vswprintf_s does (1.2.15 0x140fcf18c), without that one's _s checks.
// shortcut: as64.exe has only the format_validation_base instantiation for wchar_t (the _s one), so an invalid format
// goes to the invalid parameter handler where UCRT's plain vswprintf prints it as is; ICU passes only the three formats
// above. Upgrade if another caller with free-form formats appears.
HOST_IN(crt_stdio, "api-ms-win-crt-stdio-l1-1-0.dll", vswprintf, "__stdio_common_vswprintf") {
    struct { uint64_t ptd, pad, cache, loc[2]; uint8_t loc_status, pad2[3]; uint32_t err; uint8_t err_set, pad3[3];
             uint32_t doserr; uint8_t doserr_set, pad4[7]; } h;
    _Static_assert(sizeof h == 0x40, "the exe's __crt_cached_ptd_host");
    memset(&h, 0, sizeof h);
    uint64_t locale = ARG(4);
    if (locale) memcpy(h.loc, (void *)(uintptr_t)locale, 16), h.loc_status = 1;
    else if (!rd32(LOCALE_CHANGED)) memcpy(h.loc, (void *)(uintptr_t)INITIAL_LOCALE, 16), h.loc_status = 1;
    uint64_t hp = (uint64_t)(uintptr_t)&h, a[6] = {ARG(0), ARG(1), ARG(2), ARG(3), hp, ARG(5)};
    uint32_t r = (uint32_t)call_guest(c, COMMON_VSWPRINTF, 6, a);
    if (h.loc_status == 2) wr32(h.ptd + 0x3a8, rd32(h.ptd + 0x3a8) & ~2u);
    if (h.err_set) wr32(call_guest(c, GET_RAW_PTD, 1, &hp) + 0x20, h.err);
    if (h.doserr_set) wr32(call_guest(c, GET_RAW_PTD, 1, &hp) + 0x24, h.doserr);
    ret_i32(c, r);
}

// msvcp140 _Cnd_wait(cond, mtx), as the exe's _Mtx_lock / _Mtx_unlock / _Cnd_broadcast (bound to it) lay them out
// (VS 2022 STL): mtx { type, critical section @8 with its SRWLOCK @0x10, owner thread id @0x48, count @0x4c },
// cond { unused, CONDITION_VARIABLE @8 }. _Mtx_clear_owner, SleepConditionVariableSRW, _Mtx_reset_owner.
HOST_IN(msvcp140, "msvcp140.dll", Cnd_wait, "_Cnd_wait") {
    uint64_t cond = ARG(0), mtx = ARG(1);
    wr32(mtx + 0x48, 0xffffffffu), wr32(mtx + 0x4c, rd32(mtx + 0x4c) - 1);
    uint64_t a[4] = {cond + 8, mtx + 0x10, 0xffffffffu /* INFINITE */, 0};
    call_guest(c, rt_thunk("kernel32.dll", "SleepConditionVariableSRW"), 4, a);
    wr32(mtx + 0x48, (uint32_t)call_guest(c, rt_thunk("kernel32.dll", "GetCurrentThreadId"), 0, NULL));
    wr32(mtx + 0x4c, rd32(mtx + 0x4c) + 1);
    ret_i32(c, 0);  // _Thrd_result::_Success
}

HOST_IN(crt_math, MATH, tanhf, "tanhf") { ret_f32(c, tanhf(ARG_F32(0))); }

// UCRT _tzset: re-read TZ / the system time zone under the time lock (__tzset only does it once).
HOST_IN(crt_time, "api-ms-win-crt-time-l1-1-0.dll", _tzset, "_tzset") {
    uint64_t id = ACRT_TIME_LOCK;
    call_guest(c, ACRT_LOCK, 1, &id);
    call_guest(c, TZSET_NOLOCK, 0, NULL);
    call_guest(c, ACRT_UNLOCK, 1, &id);
}

// UCRT: the invalid parameter handler (the exe's, set with _set_invalid_parameter_handler), then Watson ends the
// process (__fastfail).
HOST_IN(crt_runtime, RUNTIME, _invalid_parameter_noinfo_noreturn, "_invalid_parameter_noinfo_noreturn") {
    uint64_t z[5] = {0};
    call_guest(c, INVALID_PARAMETER, 5, z);
    call_guest(c, INVOKE_WATSON, 5, z);
    fprintf(stderr, "[as64mac] _invalid_parameter_noinfo_noreturn: _invoke_watson returned\n");
    _exit(9);
}

// UCRT _seh_filter_dll (a DLL's DllMain __except filter): only a C++ exception goes to _seh_filter_exe (the signal
// table); anything else is EXCEPTION_CONTINUE_SEARCH.
HOST_IN(crt_runtime, RUNTIME, _seh_filter_dll, "_seh_filter_dll") {
    if ((uint32_t)ARG(0) != 0xE06D7363u) return ret_i32(c, 0);
    uint64_t a[2] = {(uint32_t)ARG(0), ARG(1)};
    ret_i32(c, (uint32_t)call_guest(c, SEH_FILTER_EXE, 2, a));
}
