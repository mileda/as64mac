// KERNEL32 (x64): process startup, environment, code pages and locale, virtual memory, modules and dynamic loading.
// Ported from ~/mow4mac/runtime/kernel32_mow.c and kernel32.c; x64 structure layouts noted where they differ.
#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>
#include <wctype.h>
#include <xlocale.h>
#include <malloc/malloc.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>

#include "hle.h"
#include "host.h"
#include "kernel32_obj.h"
#include "proc.h"

#define EXE_BASE 0x140000000ull
enum { ERROR_FILE_NOT_FOUND = 2, ERROR_NOT_ENOUGH_MEMORY = 8, ERROR_INVALID_PARAMETER = 87,
       ERROR_INSUFFICIENT_BUFFER = 122, ERROR_MOD_NOT_FOUND = 126, ERROR_PROC_NOT_FOUND = 127,
       ERROR_ENVVAR_NOT_FOUND = 203, ERROR_INVALID_ADDRESS = 487 };
#define STUB(what)                                                                                                     \
    do {                                                                                                               \
        if (rt_once(what)) stub_log(what, rd64(sp));                                                                   \
    } while (0)

locale_t nls_locale(void);  // kernel32_str.c
static size_t wlen(uint64_t s) { size_t n = 0; while (rd16(s + 2 * n)) n++; return n; }

// ---- startup, environment ----
HOST(kernel32, GetStartupInfoW) {  // STARTUPINFOW is 104 bytes on x64
    memset(ARG_PTR(0), 0, 104);
    wr32(ARG(0), 104);
}

HOST(kernel32, GetStartupInfoA) {  // STARTUPINFOA: the same 104 bytes (the Miles providers' old CRT, _ioinit)
    memset(ARG_PTR(0), 0, 104);
    wr32(ARG(0), 104);
}
HOST(kernel32, SetHandleCount) { ret_i32(c, (uint32_t)ARG(0)); }  // a no-op since Win32: returns the count asked for
// The environment is the host's (as mow4mac): UTF-16 "NAME=value\0...\0\0", ASCII entries only.
extern char **environ;
HOST(kernel32, GetEnvironmentStringsW) {
    size_t total = 1;
    for (char **e = environ; *e; e++) total += strlen(*e) + 1;
    uint16_t *b = malloc(2 * total), *p = b;
    for (char **e = environ; *e; e++) {
        int ascii = 1;
        for (const char *s = *e; *s; s++) ascii &= (unsigned char)*s < 128;
        if (!ascii) continue;
        for (const char *s = *e; *s; s++) *p++ = (uint16_t)*s;
        *p++ = 0;
    }
    *p = 0;
    ret_i64(c, (uint64_t)(uintptr_t)b);
}
HOST(kernel32, FreeEnvironmentStringsW) { free(ARG_PTR(0)); ret_i32(c, 1); }
HOST(kernel32, GetEnvironmentStrings) {  // the ANSI block, the same ASCII entries as GetEnvironmentStringsW
    size_t total = 1;
    for (char **e = environ; *e; e++) total += strlen(*e) + 1;
    char *b = malloc(total), *p = b;
    for (char **e = environ; *e; e++) {
        int ascii = 1;
        for (const char *s = *e; *s; s++) ascii &= (unsigned char)*s < 128;
        if (!ascii) continue;
        p = stpcpy(p, *e) + 1;
    }
    *p = 0;
    ret_i64(c, (uint64_t)(uintptr_t)b);
}
HOST(kernel32, FreeEnvironmentStringsA) { free(ARG_PTR(0)); ret_i32(c, 1); }
HOST(kernel32, GetEnvironmentVariableA) {  // (name, buffer, size) -> length, or the size needed with the NUL
    const char *v = getenv(ARG_STR(0));
    if (!v) return set_last_error(c, ERROR_ENVVAR_NOT_FOUND), ret_i32(c, 0);
    uint32_t n = (uint32_t)strlen(v);
    if (n + 1 > (uint32_t)ARG(2)) return ret_i32(c, n + 1);
    memcpy(ARG_PTR(1), v, n + 1);
    ret_i32(c, n);
}
HOST(kernel32, GetEnvironmentVariableW) {  // as the A form, in UTF-16 units (vcomp140 reads OMP_* here)
    char n[1024];
    const char *v = utf16_to_utf8(ARG(0), n, sizeof n) ? getenv(n) : NULL;
    if (!v) return set_last_error(c, ERROR_ENVVAR_NOT_FOUND), ret_i32(c, 0);
    ret_i32(c, utf8_to_utf16(v, ARG(1), (uint32_t)ARG(2)));
}
HOST(kernel32, SetEnvironmentVariableW) {
    char n[1024], v[8192];
    if (!utf16_to_utf8(ARG(0), n, sizeof n)) return ret_i32(c, 0);
    if (ARG(1) && utf16_to_utf8(ARG(1), v, sizeof v)) setenv(n, v, 1); else unsetenv(n);
    ret_i32(c, 1);
}

// ExitProcess(code), as Windows' RtlExitUserProcess: the other guest threads stop (rt_begin_exit parks them at their
// next import call), the exe and DLLs get DLL_PROCESS_DETACH on this thread, and the process ends without the host's
// atexit handlers and static destructors (they would run while parked threads still hold host objects). A second
// thread calling it meanwhile parks too, as Windows' loader lock makes it wait for the first.
HOST(kernel32, ExitProcess) {
    // the code is read before the detach callbacks: they run guest code that reuses rcx (the process used to end with
    // 40 / 168 instead of the game's 0)
    uint32_t code = (uint32_t)ARG(0);
    fprintf(stderr, "[as64mac] ExitProcess(%u) called from %#llx\n", code, (unsigned long long)rd64(c->rsp));
    if (!rt_begin_exit()) for (;;) pause();
    if (rt_process_detach) rt_process_detach(c);
    rt_exit_flush();  // profiles (rt.c): _exit skips atexit
    fflush(NULL);
    _exit((int)code);
}
int process_terminate(uint64_t h, uint32_t code);  // kernel32_spawn.c: a child or opened host process
HOST(kernel32, TerminateProcess) {
    if (ARG(0) == (uint64_t)-1) { fprintf(stderr, "[as64mac] TerminateProcess(self, %u) called from %#llx\n", (uint32_t)ARG(1), (unsigned long long)rd64(c->rsp)); rt_exit_flush(); fflush(NULL); _exit((int)ARG(1)); }
    if (process_terminate(ARG(0), (uint32_t)ARG(1))) return ret_i32(c, 1);
    set_last_error(c, 5);  // ERROR_ACCESS_DENIED
    ret_i32(c, 0);
}
HOST(kernel32, IsWow64Process) { if (ARG(1)) wr32(ARG(1), 0); ret_i32(c, 1); }
HOST(kernel32, OutputDebugStringA) { if (rt_trace && ARG(0)) fprintf(stderr, "[debug] %s", ARG_STR(0)); }
HOST(kernel32, OutputDebugStringW) {
    char u[4096];
    if (rt_trace && ARG(0) && utf16_to_utf8(ARG(0), u, sizeof u)) fprintf(stderr, "[debug] %s", u);
}
HOST(kernel32, HeapQueryInformation) { if (ARG(2)) wr32(ARG(2), 2); if (ARG(4)) wr64(ARG(4), 4); ret_i32(c, 1); }
HOST(kernel32, Sleep) {  // the main thread sleeps in slices, running handed-over window calls (kernel32_obj.h)
    uint64_t ns = (uint64_t)(uint32_t)ARG(0) * 1000000, end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + ns;
    if (!ns) {  // Sleep(0) gives up the rest of the time slice (spin-wait loops rely on it); nanosleep(0) need not
        if (obj_pumps()) obj_main_jobs();
        return (void)sched_yield();
    }
    if (!obj_pumps()) return (void)nanosleep(&(struct timespec){(time_t)(ns / 1000000000), (long)(ns % 1000000000)}, NULL);
    for (uint64_t now; obj_main_jobs(), (now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW)) < end;) {
        uint64_t s = end - now < OBJ_PUMP_NS ? end - now : OBJ_PUMP_NS;
        nanosleep(&(struct timespec){0, (long)s}, NULL);
    }
}
HOST(kernel32, SwitchToThread) { sched_yield(); ret_i32(c, 1); }
HOST(kernel32, InitializeSListHead) { memset(ARG_PTR(0), 0, 16); }
HOST(kernel32, GetCurrentProcessorNumber) {  // the core this thread runs on now, within GetSystemInfo's 64
    size_t n = 0;
    pthread_cpu_number_np(&n);
    ret_i32(c, (uint32_t)(n < 64 ? n : n % 64));
}

uint64_t k32_unhandled_filter;  // SetUnhandledExceptionFilter: called by the exception dispatcher (seh.c)
HOST(kernel32, SetUnhandledExceptionFilter) {
    ret_i64(c, __atomic_exchange_n(&k32_unhandled_filter, ARG(0), __ATOMIC_ACQ_REL));
}

// SetThreadStackGuarantee(&bytes): AS64 1.2.15 (ReserveCrashStack) asks 32 KB on its long-lived threads so a stack
// overflow can still be reported. *bytes gets the previous guarantee. On an overflow seh.c hw_fault raises
// EXCEPTION_STACK_OVERFLOW and frees the guard's upper half (STACK_GUARD / 2 = 32 KB) for the handler.
// shortcut: that room is 32 KB whatever was asked; upgrade if a thread asks more (none does: AS64 asks 32 KB).
static __thread uint32_t stack_guarantee;
HOST(kernel32, SetThreadStackGuarantee) {
    uint32_t want = rd32(ARG(0));
    wr32(ARG(0), stack_guarantee);
    if (want > stack_guarantee) stack_guarantee = want;  // Windows never lowers it
    ret_i32(c, 1);
}
// SetConsoleCtrlHandler(handler, add): the static CRT's signal() for SIGINT/SIGBREAK (AS64 only sets SIGABRT). The
// process has no console, as a Windows GUI exe without one: no Ctrl+C / close events ever come, so nothing to keep.
HOST(kernel32, SetConsoleCtrlHandler) { ret_i32(c, 1); }

// wevtapi.dll (AS64 1.2.15 Diagnostics::WindowsEventsSince): at start the previous-run notice adds Windows' record of
// how the exe ended, the Application log's "Application Error" events (1000) since the run began:
// EvtQuery(NULL, L"Application", L"*[System[Provider[@Name='Application Error' or @Name='Application Hang'] and
// TimeCreated[@SystemTime>='Y-M-DTh:m:s.000Z']]]", flags), EvtNext, EvtRender(EvtRenderEventXml), EvtClose. The
// game reads the Provider Name, TimeCreated SystemTime and the <Data> values: [0] app, [3] module, [6] code, [7] offset.
// The events here: rt.c rt_crash_event's (an exception no handler took, __fastfail: the code, module and offset in
// guest terms, as WER logs them) and macOS's crash reports of this program (~/Library/Logs/DiagnosticReports/
// as64mac*.ips: a crash the runtime never saw, e.g. on a Metal thread) rendered as an event without its exception
// data (the game says "a crash at <time>"); a report within 10 s after a runtime event is that same crash.
// shortcut: "Application Hang" (a window closed while not responding) has no macOS counterpart logged; none is given.
enum { EVT_QUERY = 0x51455645, EVT_EVENT = 0x56455645, EVT_MAX = 64 };
typedef struct { uint32_t tag; uint64_t ft; uint32_t code; char mod[64]; uint64_t off; int full; } EvtEvent;
typedef struct { uint32_t tag; int n, next; EvtEvent ev[EVT_MAX]; } EvtQueryObj;
static uint64_t ft_of(struct tm *t, long gmtoff) { return ((uint64_t)(timegm(t) - gmtoff) + 11644473600ull) * 10000000; }
static void evt_add(EvtQueryObj *q, EvtEvent e) {
    if (q->n < EVT_MAX) e.tag = EVT_EVENT, q->ev[q->n++] = e;
}
static void evt_runtime(EvtQueryObj *q, uint64_t since) {
    FILE *f = fopen(rt_crash_event_path(), "r");
    char line[256];
    while (f && fgets(line, sizeof line, f)) {
        EvtEvent e = {.full = 1};
        unsigned long long ft, off;
        if (sscanf(line, "%llu\t%x\t%63s\t%llx", &ft, &e.code, e.mod, &off) == 4 && ft >= since) e.ft = ft, e.off = off, evt_add(q, e);
    }
    if (f) fclose(f);
}
static void evt_reports(EvtQueryObj *q, uint64_t since) {
    char dir[1024], path[1300], head[1024];
    snprintf(dir, sizeof dir, "%s/Library/Logs/DiagnosticReports", getenv("HOME") ? getenv("HOME") : "/");
    DIR *d = opendir(dir);
    struct dirent *de;
    int runtime_n = q->n;
    while (d && (de = readdir(d))) {
        size_t l = strlen(de->d_name);
        if (strncmp(de->d_name, "as64mac", 7) || l < 4 || strcmp(de->d_name + l - 4, ".ips")) continue;
        snprintf(path, sizeof path, "%s/%s", dir, de->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        char *ok = fgets(head, sizeof head, f);  // line 1: {"app_name":..,"timestamp":"2026-12-03 23:55:44.00 +0100",..}
        fclose(f);
        const char *ts = ok ? strstr(head, "\"timestamp\":\"") : NULL;
        struct tm t = {0};
        int hh, mm;
        char sign;
        if (!ts || sscanf(ts + 13, "%d-%d-%d %d:%d:%d.%*d %c%2d%2d", &t.tm_year, &t.tm_mon, &t.tm_mday, &t.tm_hour, &t.tm_min,
                          &t.tm_sec, &sign, &hh, &mm) != 9) continue;
        t.tm_year -= 1900, t.tm_mon -= 1;
        uint64_t ft = ft_of(&t, (sign == '-' ? -1 : 1) * (hh * 3600L + mm * 60L));
        int same = 0;
        for (int i = 0; i < runtime_n; i++) same |= ft >= q->ev[i].ft && ft - q->ev[i].ft < 10 * 10000000ull;
        if (ft >= since && !same) evt_add(q, (EvtEvent){.ft = ft});
    }
    if (d) closedir(d);
}
HOST(wevtapi, EvtQuery) {  // (session, path, query, flags) -> EVT_HANDLE
    char ch[64] = "", qs[512] = "";
    for (int i = 0; ARG(1) && i < 63 && rd16(ARG(1) + 2 * (uint64_t)i); i++) ch[i] = (char)rd16(ARG(1) + 2 * (uint64_t)i);
    for (int i = 0; ARG(2) && i < 511 && rd16(ARG(2) + 2 * (uint64_t)i); i++) qs[i] = (char)rd16(ARG(2) + 2 * (uint64_t)i);
    const char *at = strstr(qs, "@SystemTime>='");
    struct tm t = {0};
    if (ARG(0) || strcasecmp(ch, "Application") || !strstr(qs, "Application Error") || !at ||
        sscanf(at + 14, "%d-%d-%dT%d:%d:%d", &t.tm_year, &t.tm_mon, &t.tm_mday, &t.tm_hour, &t.tm_min, &t.tm_sec) != 6) {
        fprintf(stderr, "unimplemented import wevtapi.dll!EvtQuery(session %#llx, \"%s\", \"%.200s\")\n", (unsigned long long)ARG(0), ch, qs);
        exit(9);  // only AS64's one query is understood
    }
    t.tm_year -= 1900, t.tm_mon -= 1;
    EvtQueryObj *q = calloc(1, sizeof *q);
    q->tag = EVT_QUERY;
    uint64_t since = ft_of(&t, 0);
    evt_runtime(q, since);
    evt_reports(q, since);
    ret_i64(c, (uint64_t)(uintptr_t)q);
}
HOST(wevtapi, EvtNext) {  // (results, count, EVT_HANDLE *events, timeout, flags, &returned) -> BOOL
    EvtQueryObj *q = ARG_PTR(0);
    if (!q || q->tag != EVT_QUERY) return set_last_error(c, 6 /* ERROR_INVALID_HANDLE */), ret_i32(c, 0);
    uint32_t n = 0;
    for (; n < (uint32_t)ARG(1) && q->next < q->n; n++, q->next++) {
        EvtEvent *e = malloc(sizeof *e);
        *e = q->ev[q->next];
        wr64(ARG(2) + 8 * (uint64_t)n, (uint64_t)(uintptr_t)e);
    }
    wr32(ARG(5), n);
    if (!n) return set_last_error(c, 259 /* ERROR_NO_MORE_ITEMS */), ret_i32(c, 0);
    ret_i32(c, 1);
}
HOST(wevtapi, EvtRender) {  // (context, event, EvtRenderEventXml = 1, buffer bytes, buffer, &used bytes, &property count)
    EvtEvent *e = ARG_PTR(1);
    if (!e || e->tag != EVT_EVENT || ARG(2) != 1) {
        fprintf(stderr, "unimplemented import wevtapi.dll!EvtRender(flags %llu)\n", (unsigned long long)ARG(2));
        exit(9);
    }
    time_t secs = (time_t)(e->ft / 10000000 - 11644473600ull);
    struct tm t;
    gmtime_r(&secs, &t);
    char data[512] = "", xml[1024];
    if (e->full)
        snprintf(data, sizeof data, "<Data>as64.exe</Data><Data>0.0.0.0</Data><Data>00000000</Data><Data>%s</Data>"
                 "<Data>0.0.0.0</Data><Data>00000000</Data><Data>%08x</Data><Data>0x%016llx</Data><Data>%x</Data>",
                 e->mod, e->code, (unsigned long long)e->off, (unsigned)getpid());
    else
        snprintf(data, sizeof data, "<Data>as64.exe</Data>");
    int len = snprintf(xml, sizeof xml, "<Event xmlns='http://schemas.microsoft.com/win/2004/08/events/event'><System>"
                       "<Provider Name='Application Error'/><EventID>1000</EventID><Level>2</Level>"
                       "<TimeCreated SystemTime='%04d-%02d-%02dT%02d:%02d:%02d.%07lluZ'/><Channel>Application</Channel>"
                       "</System><EventData>%s</EventData></Event>", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour,
                       t.tm_min, t.tm_sec, (unsigned long long)(e->ft % 10000000), data);
    uint32_t need = 2 * ((uint32_t)len + 1);
    wr32(ARG(5), need);
    if (ARG(6)) wr32(ARG(6), 0);
    if ((uint32_t)ARG(3) < need || !ARG(4)) return set_last_error(c, ERROR_INSUFFICIENT_BUFFER), ret_i32(c, 0);
    utf8_to_utf16(xml, ARG(4), (uint32_t)ARG(3) / 2);
    ret_i32(c, 1);
}
HOST(wevtapi, EvtClose) {  // a query or an event handle
    uint32_t *o = ARG_PTR(0);
    if (o && (*o == EVT_QUERY || *o == EVT_EVENT)) *o = 0, free(o);
    ret_i32(c, 1);
}

// SYSTEM_INFO (x64, 48 bytes): AMD64, 4 KB pages, 64 KB granularity, the host's processor count (at most 64).
HOST(kernel32, GetSystemInfo) {
    uint64_t si = ARG(0);
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    n = n < 1 ? 1 : n > 64 ? 64 : n;
    memset((void *)(uintptr_t)si, 0, 48);
    wr16(si, 9);                                   // PROCESSOR_ARCHITECTURE_AMD64
    wr32(si + 4, 0x1000);                          // dwPageSize
    wr64(si + 8, 0x10000);                         // lpMinimumApplicationAddress
    wr64(si + 16, 0x7ffffffeffffull);              // lpMaximumApplicationAddress
    wr64(si + 24, n == 64 ? ~0ull : (1ull << n) - 1);  // dwActiveProcessorMask
    wr32(si + 32, (uint32_t)n);                    // dwNumberOfProcessors
    wr32(si + 36, 8664);                           // dwProcessorType: PROCESSOR_AMD_X8664
    wr32(si + 40, 0x10000);                        // dwAllocationGranularity
    wr16(si + 44, 6), wr16(si + 46, 0x3c03);       // wProcessorLevel/Revision: family 6, Haswell (cpuid_fixed)
}

// GetLogicalProcessorInformationEx(relationship, buffer, &length): one package, one NUMA node, one group of the
// host's processors (at most 64, as GetSystemInfo), one core per logical processor (Apple silicon has no SMT).
// EfficiencyClass (higher = faster on Windows) from the macOS performance levels: hw.perflevel0 (the fastest) are
// processors 0..n0-1, and so on. Caches (TODO 13): per core an L1 data and an L1 instruction cache, per cluster of
// hw.perflevelN.cpusperl2 cores a shared L2, sizes from hw.perflevelN.*; line size hw.cachelinesize.
// shortcut: that numbering is nominal (no pinning on macOS, SetThreadAffinityMask); associativity is not exposed by
// macOS (reported 0); the system level cache (SLC) behind L2 is not reported. Upgrade if a caller sizes work by them.
// RelationAll lists each core with its caches, then the package, the NUMA node and the group.
// The MSVC STL's _Thrd_hardware_concurrency (std::thread::hardware_concurrency) asks RelationProcessorPackage.
enum { REL_CORE = 0, REL_NUMA = 1, REL_CACHE = 2, REL_PACKAGE = 3, REL_GROUP = 4, REL_ALL = 0xffff };
static int perf_int(int level, const char *what) {  // hw.perflevel<level>.<what>, 0 if missing
    char name[64];
    int v = 0;
    size_t l = sizeof v;
    snprintf(name, sizeof name, "hw.perflevel%d.%s", level, what);
    return sysctlbyname(name, &v, &l, NULL, 0) ? 0 : v;
}
static uint32_t lpi_head(uint8_t *e, int rel, uint32_t size) {
    if (e) memset(e, 0, size), memcpy(e, &(uint32_t){(uint32_t)rel}, 4), memcpy(e + 4, &size, 4);
    return size;
}
static uint32_t lpi_mask_entry(uint8_t *e, int rel, uint64_t mask, int cls) {  // core / package / NUMA node
    uint32_t size = lpi_head(e, rel, 48);
    if (e) {
        if (rel == REL_CORE) e[9] = (uint8_t)cls;  // PROCESSOR_RELATIONSHIP: Flags 0 (no SMT), EfficiencyClass
        e[30] = 1, memcpy(e + 32, &mask, 8);       // GroupCount 1, GROUP_AFFINITY {mask, group 0}
    }
    return size;
}
static uint32_t lpi_group(uint8_t *e, int n) {  // GROUP_RELATIONSHIP: Maximum/ActiveGroupCount, PROCESSOR_GROUP_INFO
    uint64_t all = n >= 64 ? ~0ull : (1ull << n) - 1;
    uint32_t size = lpi_head(e, REL_GROUP, 80);
    if (e) e[8] = 1, e[10] = 1, e[32] = (uint8_t)n, e[33] = (uint8_t)n, memcpy(e + 72, &all, 8);
    return size;
}
static uint32_t lpi_cache(uint8_t *e, int level, int type, uint32_t bytes, uint64_t mask) {
    // CACHE_RELATIONSHIP: Level @8, Associativity @9, LineSize @10, CacheSize @12, Type @16 (0 unified, 1 instruction,
    // 2 data), GroupCount @38, GROUP_AFFINITY @40
    uint32_t size = lpi_head(e, REL_CACHE, 56);
    if (e) {
        int line = 64;
        size_t l = sizeof line;
        sysctlbyname("hw.cachelinesize", &line, &l, NULL, 0);
        e[8] = (uint8_t)level, e[9] = 0;
        memcpy(e + 10, &(uint16_t){(uint16_t)line}, 2), memcpy(e + 12, &bytes, 4), memcpy(e + 16, &(uint32_t){(uint32_t)type}, 4);
        e[38] = 1, memcpy(e + 40, &mask, 8);
    }
    return size;
}
// Writes the entries of `rel` at e (NULL: only sizes them); returns the total size.
static uint32_t lpi_list(uint8_t *e, int rel, int n) {
    uint64_t all = n >= 64 ? ~0ull : (1ull << n) - 1;
    uint32_t total = 0;
#define PUT(x) (total += (x))
#define AT (e ? e + total : NULL)
    if (rel == REL_CORE || rel == REL_CACHE || rel == REL_ALL) {
        int levels = 1;
        size_t l = sizeof levels;
        sysctlbyname("hw.nperflevels", &levels, &l, NULL, 0);
        int cpu = 0;
        for (int k = 0; k < levels && cpu < n; k++) {
            int cnt = perf_int(k, "logicalcpu"), per_l2 = perf_int(k, "cpusperl2");
            if (cnt <= 0) break;
            if (per_l2 <= 0) per_l2 = cnt;
            for (int i = 0; i < cnt && cpu < n; i++, cpu++) {
                if (rel != REL_CACHE) PUT(lpi_mask_entry(AT, REL_CORE, 1ull << cpu, levels - 1 - k));
                if (rel == REL_CORE) continue;
                PUT(lpi_cache(AT, 1, 2, (uint32_t)perf_int(k, "l1dcachesize"), 1ull << cpu));
                PUT(lpi_cache(AT, 1, 1, (uint32_t)perf_int(k, "l1icachesize"), 1ull << cpu));
                if (i % per_l2 == per_l2 - 1 || i == cnt - 1 || cpu == n - 1) {  // the cluster's last core: its L2
                    int first = cpu - i % per_l2;
                    uint64_t m = (cpu - first + 1 >= 64 ? ~0ull : ((1ull << (cpu - first + 1)) - 1)) << first;
                    PUT(lpi_cache(AT, 2, 0, (uint32_t)perf_int(k, "l2cachesize"), m));
                }
            }
        }
        for (; cpu < n && rel != REL_CACHE; cpu++) PUT(lpi_mask_entry(AT, REL_CORE, 1ull << cpu, 0));  // no perflevels
    }
    if (rel == REL_PACKAGE || rel == REL_ALL) PUT(lpi_mask_entry(AT, REL_PACKAGE, all, 0));
    if (rel == REL_NUMA || rel == REL_ALL) PUT(lpi_mask_entry(AT, REL_NUMA, all, 0));
    if (rel == REL_GROUP || rel == REL_ALL) PUT(lpi_group(AT, n));
#undef PUT
#undef AT
    return total;
}
HOST(kernel32, GetLogicalProcessorInformationEx) {
    int rel = (int)(uint32_t)ARG(0);
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    n = n < 1 ? 1 : n > 64 ? 64 : n;
    if (rel != REL_CORE && rel != REL_NUMA && rel != REL_CACHE && rel != REL_PACKAGE && rel != REL_GROUP && rel != REL_ALL)
        return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
    uint32_t need = lpi_list(NULL, rel, (int)n);
    uint64_t len = ARG(2);
    if (!len) return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
    uint32_t have = rd32(len);
    wr32(len, need);
    if (!ARG(1) || have < need) return set_last_error(c, ERROR_INSUFFICIENT_BUFFER), ret_i32(c, 0);
    lpi_list(ARG_PTR(1), rel, (int)n);
    ret_i32(c, 1);
}

// GetLogicalProcessorInformation(buffer, &length): the same processors as the Ex form's RelationAll, in the old 32-byte
// SYSTEM_LOGICAL_PROCESSOR_INFORMATION {ProcessorMask @0, Relationship @8, union @16: core Flags, NUMA NodeNumber,
// CACHE_DESCRIPTOR {Level, Associativity, LineSize u16, Size u32, Type u32}}; groups have no entry here.
// Miles (mss64) reads the core and package masks from it for its mixer threads (else a cpuid topology guess).
HOST(kernel32, GetLogicalProcessorInformation) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    n = n < 1 ? 1 : n > 64 ? 64 : n;
    uint32_t exn = lpi_list(NULL, REL_ALL, (int)n), need = 0;
    uint8_t *ex = malloc(exn), *out = NULL;
    lpi_list(ex, REL_ALL, (int)n);
    for (int pass = 0; pass < 2; pass++) {
        uint32_t o = 0;
        for (uint32_t i = 0; i < exn; i += rd32((uint64_t)(uintptr_t)(ex + i + 4))) {
            uint8_t *e = ex + i, *d = out ? out + o : NULL;
            uint32_t rel = rd32((uint64_t)(uintptr_t)e);
            if (rel == REL_GROUP) continue;
            if (d) {
                memset(d, 0, 32);
                memcpy(d, e + (rel == REL_CACHE ? 40 : 32), 8), memcpy(d + 8, &rel, 4);
                if (rel == REL_CORE) d[16] = 0;                // Flags: no SMT
                if (rel == REL_CACHE) memcpy(d + 16, e + 8, 12);  // Level, Associativity, LineSize, CacheSize, Type
            }
            o += 32;
        }
        if (!out) need = o, out = calloc(1, need ? need : 1);
    }
    free(ex);
    uint64_t len = ARG(1);
    if (!len) return free(out), set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
    uint32_t have = rd32(len);
    wr32(len, need);
    if (!ARG(0) || have < need) return free(out), set_last_error(c, ERROR_INSUFFICIENT_BUFFER), ret_i32(c, 0);
    memcpy(ARG_PTR(0), out, need);
    free(out);
    ret_i32(c, 1);
}

// GetVersionExA(OSVERSIONINFOA 148 or OSVERSIONINFOEXA 156 bytes): the version in the PEB (proc.c).
HOST(kernel32, GetVersionExA) {
    uint64_t vi = ARG(0);
    uint32_t size = rd32(vi);
    if (size != 148 && size != 156) return set_last_error(c, ERROR_INSUFFICIENT_BUFFER), ret_i32(c, 0);
    memset((void *)(uintptr_t)(vi + 4), 0, size - 4);
    // shortcut: Windows 8.1+ reports 6.2 to programs without a compatibility manifest; check the exe's manifest
    // (supportedOS) once the game reads this value for anything
    wr32(vi + 4, rd32(PEB_ADDR + PEB_OS_MAJOR));
    wr32(vi + 8, rd32(PEB_ADDR + PEB_OS_MINOR));
    wr32(vi + 12, rd16(PEB_ADDR + PEB_OS_BUILD));
    wr32(vi + 16, rd32(PEB_ADDR + PEB_OS_PLATFORM));
    if (size == 156) wr8(vi + 154, 1);  // wProductType: VER_NT_WORKSTATION
    ret_i32(c, 1);
}

// GetProcessTimes(process, &creation, &exit, &kernel, &user) for this process (mimalloc's statistics): FILETIMEs, the
// start from the kernel's process record, CPU times from getrusage. Other processes: no handles to them exist here.
HOST(kernel32, GetProcessTimes) {
    if (ARG(0) != H_CURRENT_PROCESS) return set_last_error(c, 6 /* ERROR_INVALID_HANDLE */), ret_i32(c, 0);
    struct kinfo_proc kp;
    size_t len = sizeof kp;
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid()};
    uint64_t start = 0;
    if (!sysctl(mib, 4, &kp, &len, NULL, 0) && len)
        start = ((uint64_t)kp.kp_proc.p_starttime.tv_sec * 1000000 + (uint64_t)kp.kp_proc.p_starttime.tv_usec) * 10 + 116444736000000000ull;
    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
    uint64_t sys = ((uint64_t)ru.ru_stime.tv_sec * 1000000 + (uint64_t)ru.ru_stime.tv_usec) * 10;
    uint64_t usr = ((uint64_t)ru.ru_utime.tv_sec * 1000000 + (uint64_t)ru.ru_utime.tv_usec) * 10;
    uint64_t out[4] = {start, 0, sys, usr};  // exit time: undefined while running (0)
    for (int i = 0; i < 4; i++) if (ARG(1 + i)) wr64(ARG(1 + i), out[i]);
    ret_i32(c, 1);
}

// ---- code pages and locale: en-US, ANSI code page 1252 (as mow4mac) ----
HOST(kernel32, GetACP) { ret_i32(c, 1252); }
HOST(kernel32, GetOEMCP) { ret_i32(c, 437); }
HOST(kernel32, GetUserDefaultLCID) { ret_i32(c, 0x409); }
HOST(kernel32, IsValidLocale) { ret_i32(c, 1); }
HOST(kernel32, IsValidCodePage) { uint64_t p = ARG(0); ret_i32(c, p == 1252 || p == 437 || p == 65001 || p == 20127 || p == 28591); }
HOST(kernel32, IsDBCSLeadByteEx) { ret_i32(c, 0); }
static uint32_t cp_of(uint32_t cp) { return cp == 0 ? 1252 : cp == 1 ? 437 : cp == 3 ? 1252 : cp; }  // CP_ACP, CP_OEMCP, CP_THREAD_ACP
HOST(kernel32, GetCPInfo) {  // CPINFO: MaxCharSize, DefaultChar[2], LeadByte[12]
    uint32_t cp = cp_of((uint32_t)ARG(0));
    uint64_t i = ARG(1);
    memset((void *)(uintptr_t)i, 0, 20);
    wr32(i, cp == 65001 ? 4 : 1);
    wr8(i + 4, '?');
    ret_i32(c, 1);
}
HOST(kernel32, GetCPInfoExW) {  // CPINFOEXW: CPINFO, UnicodeDefaultChar, CodePage, CodePageName[260]
    uint32_t cp = cp_of((uint32_t)ARG(0));
    uint64_t i = ARG(2);
    memset((void *)(uintptr_t)i, 0, 544);
    wr32(i, cp == 65001 ? 4 : 1);
    wr8(i + 4, '?');
    wr16(i + 18, '?');
    wr32(i + 20, cp);
    char name[64];
    snprintf(name, sizeof name, "%u", cp);
    utf8_to_utf16(name, i + 24, 260);
    ret_i32(c, 1);
}
static const char *locale_str(uint32_t type) {
    switch (type & 0xffff) {
    case 0x1: return "0409";          // LOCALE_ILANGUAGE
    case 0x2: return "English (United States)";
    case 0x3: return "ENU";           // LOCALE_SABBREVLANGNAME
    case 0xB: return "437";           // LOCALE_IDEFAULTCODEPAGE
    case 0xC: return ",";             // LOCALE_SLIST
    case 0xE: return ".";             // LOCALE_SDECIMAL
    case 0xF: return ",";             // LOCALE_STHOUSAND
    case 0x10: return "3;0";          // LOCALE_SGROUPING
    case 0x14: return "$";            // LOCALE_SCURRENCY
    case 0x1F: return "M/d/yyyy";     // LOCALE_SSHORTDATE
    case 0x20: return "dddd, MMMM d, yyyy";
    case 0x1003: return "h:mm:ss tt"; // LOCALE_STIMEFORMAT
    case 0x1001: return "English";    // LOCALE_SENGLANGUAGE
    case 0x1002: return "United States";
    case 0x1004: return "1252";       // LOCALE_IDEFAULTANSICODEPAGE
    case 0x59: return "en";           // LOCALE_SISO639LANGNAME
    case 0x5A: return "US";           // LOCALE_SISO3166CTRYNAME
    case 0x5C: return "en-US";        // LOCALE_SNAME
    case 0x67: return "English";      // LOCALE_SENGLISHLANGUAGENAME
    case 0x1006: return "United States";
    default: return "";
    }
}
// GetLocaleInfoW(lcid, type, buffer, size in wchars), GetLocaleInfoEx(name, ...): every locale is en-US (LCID 0x409).
static void locale_info(CPU *c, uint64_t sp) {
    const char *s = locale_str((uint32_t)ARG(1));
    uint32_t n = (uint32_t)ARG(3);
    uint64_t buf = ARG(2);
    if (ARG(1) & 0x20000000) {  // LOCALE_RETURN_NUMBER: a DWORD in the buffer (2 wchars)
        if (!n) return ret_i32(c, 2);
        if (n < 2) return set_last_error(c, ERROR_INSUFFICIENT_BUFFER), ret_i32(c, 0);
        wr32(buf, (uint32_t)strtoul(s, NULL, 10));
        return ret_i32(c, 2);
    }
    uint32_t need = (uint32_t)strlen(s) + 1;
    if (!n) return ret_i32(c, need);
    if (n < need) return set_last_error(c, ERROR_INSUFFICIENT_BUFFER), ret_i32(c, 0);
    utf8_to_utf16(s, buf, n);
    ret_i32(c, need);
}
HOST(kernel32, GetLocaleInfoW) { locale_info(c, sp); }
HOST(kernel32, GetLocaleInfoEx) { locale_info(c, sp); }
// EnumSystemLocalesW(callback(locale string) -> BOOL, flags). shortcut: only "00000409" (en-US) is listed, Windows lists
// every installed locale; its one user is the UCRT setlocale with a "Language_Country" name (GetLocaleNameFromLanguage /
// GetLocaleNameFromLangCountry via __acrt_EnumSystemLocalesEx), reachable only from Lua os.setlocale. Upgrade if a
// non-English setlocale name is passed.
HOST(kernel32, EnumSystemLocalesW) {
    uint16_t *s = wstrdup_utf8("00000409");
    uint64_t a[] = {(uint64_t)(uintptr_t)s};
    call_guest(c, ARG(0), 1, a);
    free(s);
    ret_i32(c, 1);
}
HOST(kernel32, GetStringTypeW) {  // (info type, src, count or -1, char type out[])
    uint64_t src = ARG(1), out = ARG(3);
    int32_t n = (int32_t)ARG(2);
    if (n < 0) n = (int32_t)wlen(src) + 1;
    for (int32_t i = 0; i < n; i++) {
        wint_t ch = rd16(src + 2 * (uint64_t)i);
        locale_t l = nls_locale();
        uint16_t t = 0;
        if (ARG(0) == 1) {  // CT_CTYPE1
            if (iswupper_l(ch, l)) t |= 0x1;
            if (iswlower_l(ch, l)) t |= 0x2;
            if (iswdigit_l(ch, l)) t |= 0x4;
            if (iswspace_l(ch, l)) t |= 0x8;
            if (iswpunct_l(ch, l)) t |= 0x10;
            if (iswcntrl_l(ch, l)) t |= 0x20;
            if (ch == ' ' || ch == '\t') t |= 0x40;
            if (iswxdigit_l(ch, l)) t |= 0x80;
            if (iswalpha_l(ch, l)) t |= 0x100;
            if (ch || i < n - 1) t |= 0x200;  // C1_DEFINED
        } else if (ARG(0) == 2) t = iswdigit_l(ch, l) ? 3 : iswalpha_l(ch, l) ? 1 : 0;  // CT_CTYPE2: rough (as mow4mac)
        wr16(out + 2 * (uint64_t)i, t);
    }
    ret_i32(c, 1);
}

// ---- virtual memory. Regions are host mmaps, read-write from the start: reserve and commit are the same (the host
// pages are 16 KB, Windows commits 4 KB), decommit zeroes, release unmaps. Allocation granularity 64 KB. ----
enum { MEM_COMMIT = 0x1000, MEM_RESERVE = 0x2000, MEM_DECOMMIT = 0x4000, MEM_RELEASE = 0x8000, MEM_FREE = 0x10000,
       MEM_PRIVATE = 0x20000, MEM_IMAGE = 0x1000000, PAGE_NOACCESS = 1, PAGE_READWRITE = 4, PAGE_EXECUTE_READ = 0x20 };
enum { MEM_RESET = 0x80000, MEM_RESET_UNDO = 0x1000000 };
enum { MAX_REGIONS = 1 << 16 };
static uint64_t VM_DECOMMIT, VM_RESET;  // bytes decommitted / reset so far ([perf]: does the game's allocator give memory back)
static struct { uint64_t base, size; uint32_t protect; } REGIONS[MAX_REGIONS];
static int NREGIONS;
static pthread_mutex_t REGIONS_LOCK = PTHREAD_MUTEX_INITIALIZER;
static int region_of(uint64_t a) {  // lock held; -1 if none
    for (int i = 0; i < NREGIONS; i++)
        if (REGIONS[i].size && a - REGIONS[i].base < REGIONS[i].size) return i;
    return -1;
}
static uint64_t map_aligned(uint64_t hint, uint64_t size) {  // 64 KB aligned; at `hint` exactly if given (0 if taken)
    if (hint) {
        void *p = mmap((void *)(uintptr_t)hint, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p == MAP_FAILED) return 0;
        if ((uint64_t)(uintptr_t)p != hint) { munmap(p, size); return 0; }
        return hint;
    }
    uint8_t *p = mmap(NULL, size + 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) return 0;
    uint64_t a = ((uint64_t)(uintptr_t)p + 0xffff) & ~0xffffull, end = a + size;
    if (a > (uint64_t)(uintptr_t)p) munmap(p, a - (uint64_t)(uintptr_t)p);
    if ((uint64_t)(uintptr_t)p + size + 0x10000 > end) munmap((void *)(uintptr_t)end, (uint64_t)(uintptr_t)p + size + 0x10000 - end);
    return a;
}
void rt_heap_stats(char *out, size_t n) {  // host malloc (all zones: the guest's HeapAlloc/malloc too); VirtualAlloc
    malloc_statistics_t m;
    malloc_zone_statistics(NULL, &m);
    uint64_t v = 0;
    pthread_mutex_lock(&REGIONS_LOCK);
    int nr = NREGIONS;
    for (int i = 0; i < nr; i++) v += REGIONS[i].size;  // reserve = commit here: what is reserved is mapped
    pthread_mutex_unlock(&REGIONS_LOCK);
    snprintf(out, n, "heap: malloc %zu MB in use of %zu MB, VirtualAlloc %llu MB in %d/%d regions (decommitted %llu MB, reset %llu MB so far)",
             m.size_in_use >> 20, m.size_allocated >> 20, (unsigned long long)(v >> 20), nr, MAX_REGIONS,
             (unsigned long long)(VM_DECOMMIT >> 20), (unsigned long long)(VM_RESET >> 20));
}
HOST(kernel32, VirtualAlloc) {  // (address, size, allocation type, protection)
    uint64_t addr = ARG(0), size = (ARG(1) + 0xfff) & ~0xfffull, r = 0;
    uint32_t type = (uint32_t)ARG(2);
    if (type & 0x20000000) { set_last_error(c, ERROR_NOT_ENOUGH_MEMORY); return ret_i64(c, 0); }  // MEM_LARGE_PAGES: none
    pthread_mutex_lock(&REGIONS_LOCK);
    int i = addr ? region_of(addr) : -1;
    if (i >= 0) {  // committing (part of) a region reserved earlier
        if (addr + size <= REGIONS[i].base + REGIONS[i].size) r = addr & ~0xfffull;
        // MEM_RESET: the contents are no longer wanted (the pages stay committed); MEM_RESET_UNDO: wanted again, kept if
        // not yet discarded. Before, both did nothing and reset pages stayed in the footprint (TODO 65).
        uint64_t plo = (addr + 0x3fff) & ~0x3fffull, phi = (addr + size) & ~0x3fffull;  // whole host pages inside
        if (r && (type & (MEM_RESET | MEM_RESET_UNDO)) && phi > plo) {
            madvise((void *)(uintptr_t)plo, phi - plo, type & MEM_RESET ? MADV_FREE_REUSABLE : MADV_FREE_REUSE);
            if (type & MEM_RESET) VM_RESET += phi - plo;
        }
    } else if (size && NREGIONS < MAX_REGIONS) {
        uint64_t len = (size + 0xffff) & ~0xffffull;  // whole granules, as Windows reserves
        r = map_aligned(addr & ~0xffffull, len);
        if (r) REGIONS[NREGIONS].base = r, REGIONS[NREGIONS].size = len, REGIONS[NREGIONS++].protect = (uint32_t)ARG(3);
    }
    pthread_mutex_unlock(&REGIONS_LOCK);
    if (!r) set_last_error(c, addr ? ERROR_INVALID_ADDRESS : ERROR_NOT_ENOUGH_MEMORY);
    ret_i64(c, r);
}
HOST(kernel32, VirtualFree) {  // (address, size, free type)
    uint64_t addr = ARG(0), type = ARG(2);
    pthread_mutex_lock(&REGIONS_LOCK);
    int i = region_of(addr), ok = i >= 0 && (type == MEM_DECOMMIT || (type == MEM_RELEASE && REGIONS[i].base == addr && !ARG(1)));
    if (ok && type == MEM_RELEASE) {
        munmap((void *)(uintptr_t)addr, REGIONS[i].size);
        REGIONS[i] = REGIONS[--NREGIONS];
    } else if (ok) {  // a later MEM_COMMIT must see zeroed pages, as on Windows
        uint64_t lo = addr & ~0xfffull, end = REGIONS[i].base + REGIONS[i].size;
        uint64_t hi = ARG(1) ? (addr + ARG(1) + 0xfff) & ~0xfffull : end;
        if (hi > end) hi = end;
        uint64_t plo = (lo + 0x3fff) & ~0x3fffull, phi = hi & ~0x3fffull;  // whole host pages: fresh zero pages
        VM_DECOMMIT += hi - lo;
        if (phi > plo) {
            memset((void *)(uintptr_t)lo, 0, plo - lo), memset((void *)(uintptr_t)phi, 0, hi - phi);
            mmap((void *)(uintptr_t)plo, phi - plo, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
        } else memset((void *)(uintptr_t)lo, 0, hi - lo);
    }
    pthread_mutex_unlock(&REGIONS_LOCK);
    if (!ok) set_last_error(c, ERROR_INVALID_ADDRESS);
    ret_i32(c, ok);
}
// as64.exe's extent from its own headers (SizeOfImage; .text, the first section, is its code), not a fixed AS64 build
static uint64_t exe_end(void) { return EXE_BASE + rd32(EXE_BASE + rd32(EXE_BASE + 0x3c) + 24 + 56); }
static uint64_t exe_code_end(void) {
    uint64_t nt = EXE_BASE + rd32(EXE_BASE + 0x3c), sec = nt + 24 + rd16(nt + 20);
    return EXE_BASE + rd32(sec + 12) + rd32(sec + 8);
}
HOST(kernel32, VirtualProtect) {  // (address, size, new, &old): recorded nowhere; the old one as callers expect
    uint64_t addr = ARG(0), old = ARG(3);
    int code = rt_lookup(addr) != NULL || (addr >= EXE_BASE && addr < exe_code_end());
    if (old) wr32(old, code ? PAGE_EXECUTE_READ : PAGE_READWRITE);
    if (rt_trace && code) fprintf(stderr, "[as64mac] VirtualProtect(%#llx, %#llx) on code: patches won't take effect\n",
                                  (unsigned long long)addr, (unsigned long long)ARG(1));
    ret_i32(c, 1);
}
// VirtualQuery(address, MEMORY_BASIC_INFORMATION *, length) -> bytes written. MBI x64: BaseAddress 0, AllocationBase 8,
// AllocationProtect 16, RegionSize 24, State 32, Protect 36, Type 40; 48 bytes. Guest stacks report the whole stack.
struct stack_find { uint64_t a, lo, hi; };
static void stack_of(uint64_t teb, void *arg) {
    struct stack_find *f = arg;
    if (f->a >= rd64(teb + TEB_STACK_LIMIT) && f->a < rd64(teb + TEB_STACK_BASE)) f->lo = rd64(teb + TEB_STACK_LIMIT), f->hi = rd64(teb + TEB_STACK_BASE);
}
static int thread_stack(uint64_t a, uint64_t *lo, uint64_t *hi) {  // the guest stack of any live thread holding a
    struct stack_find f = {a, 0, 0};
    rt_each_teb(stack_of, &f);
    return f.hi ? (*lo = f.lo, *hi = f.hi, 1) : 0;
}
HOST(kernel32, VirtualQuery) {
    uint64_t a = ARG(0) & ~0xfffull, m = ARG(1), base = a, size = 0x1000, alloc = a;
    uint32_t state = MEM_COMMIT, prot = PAGE_READWRITE, type = MEM_PRIVATE;
    uint64_t lo = rd64(c->gs_base + TEB_STACK_LIMIT), hi = rd64(c->gs_base + TEB_STACK_BASE);
    pthread_mutex_lock(&REGIONS_LOCK);
    int i = region_of(a);
    if (i >= 0) base = a, alloc = REGIONS[i].base, size = REGIONS[i].base + REGIONS[i].size - a;
    pthread_mutex_unlock(&REGIONS_LOCK);
    if (i < 0 && a >= EXE_BASE && a < exe_end()) alloc = EXE_BASE, type = MEM_IMAGE, prot = a < exe_code_end() ? PAGE_EXECUTE_READ : PAGE_READWRITE;
    else if (i < 0 && a >= lo && a < hi) alloc = lo, base = a, size = hi - a;
    else if (i < 0 && thread_stack(a, &lo, &hi)) alloc = lo, base = a, size = hi - a;  // another thread's (StackWalk64's copy)
    else if (i < 0) STUB("kernel32!VirtualQuery outside known regions: reports one committed read-write page");
    if (ARG(2) < 48) return set_last_error(c, 24), ret_i64(c, 0);  // ERROR_BAD_LENGTH
    wr64(m, base), wr64(m + 8, alloc), wr32(m + 16, prot), wr32(m + 20, 0);
    wr64(m + 24, size), wr32(m + 32, state), wr32(m + 36, prot), wr32(m + 40, type), wr32(m + 44, 0);
    ret_i64(c, 48);
}
HOST(kernel32, GetLargePageMinimum) { ret_i64(c, 0); }

int rt_read_memory(uint64_t addr, void *buf, uint64_t n) {  // the kernel copies: an unmapped page is an error, not a fault
    mach_vm_size_t got = 0;
    return !n || (mach_vm_read_overwrite(mach_task_self(), addr, n, (mach_vm_address_t)(uintptr_t)buf, &got) == KERN_SUCCESS && got == n);
}
// ReadProcessMemory(process, address, buffer, size, &read): this process only (AS64's crash/hang reports: StackWalk64's
// reads outside its stack copy). A range not wholly readable fails with ERROR_PARTIAL_COPY and 0 bytes read.
// shortcut: Windows copies the readable prefix and reports its length; upgrade if a caller uses a partial read.
HOST(kernel32, ReadProcessMemory) {
    if (ARG(0) != H_CURRENT_PROCESS) {
        fprintf(stderr, "unimplemented import kernel32.dll!ReadProcessMemory(another process %#llx)\n", (unsigned long long)ARG(0));
        exit(9);
    }
    int ok = rt_read_memory(ARG(1), ARG_PTR(2), ARG(3));
    if (ARG(4)) wr64(ARG(4), ok ? ARG(3) : 0);
    if (!ok) set_last_error(c, 299);  // ERROR_PARTIAL_COPY
    ret_i32(c, ok);
}

// ---- modules and dynamic loading. as64.exe is its own handle; DLLs the runtime stands in for get fake handles at
// HLE_MODULES_LO + 0x10000 * n (nothing mapped). GetProcAddress on them returns the thunk only for functions with a
// host implementation, so the CRT's optional-API probes (winapi_thunks, TODO 11) see the others missing and fall back.
#define HLE_MODULES_LO 0x7ff000000000ull
static const char *const HLE_DLLS[] = {
    "kernel32.dll", "user32.dll", "gdi32.dll", "shell32.dll", "ole32.dll", "advapi32.dll", "ws2_32.dll",
    "kernelbase.dll", "ntdll.dll", "bcrypt.dll", "dbghelp.dll", "psapi.dll", "dsound.dll",  // dsound: the speaker query (winmm.c); dbghelp: StackWalk64 & co. (dbghelp.c, TODO 30); psapi: GetProcessMemoryInfo (mimalloc)
};
enum { NHLE_DLLS = sizeof HLE_DLLS / sizeof *HLE_DLLS };
static int is_exe_name(const char *n) { return !strcasecmp(n, "as64.exe") || !strcasecmp(n, "as64"); }
static uint64_t module_handle(const char *name) {  // UTF-8 dll name (path allowed), 0 if not loaded
    const char *slash = strrchr(name, '\\');
    char dll[256];
    if (!slash) slash = strrchr(name, '/');
    snprintf(dll, sizeof dll, "%s%s", slash ? slash + 1 : name, strchr(slash ? slash : name, '.') ? "" : ".dll");
    if (is_exe_name(dll)) return EXE_BASE;
    uint64_t base = rt_module_base(dll);
    for (uint32_t i = 0; i < NHLE_DLLS && !base; i++)
        if (!strcasecmp(HLE_DLLS[i], dll)) base = HLE_MODULES_LO + 0x10000ull * i;
    return base;
}
static uint64_t load(CPU *c, uint64_t sp, const char *name) {
    uint64_t h = module_handle(name);
    if (!h && rt_load_dll) {
        const char *s = strrchr(name, '\\');
        if (!s) s = strrchr(name, '/');
        h = rt_load_dll(c, s ? s + 1 : name);
    }
    if (!h) {
        set_last_error(c, ERROR_MOD_NOT_FOUND);
        char k[300];
        snprintf(k, sizeof k, "LoadLibrary(%s)", name);
        if (rt_once(k)) fprintf(stderr, "[as64mac] %s: no such module here, fails (logged once, from %#llx)\n", k,
                                (unsigned long long)rd64(sp));
    }
    return h;
}
HOST(kernel32, LoadLibraryA) { ret_i64(c, load(c, sp, ARG_STR(0))); }
HOST(kernel32, LoadLibraryExA) { ret_i64(c, load(c, sp, ARG_STR(0))); }
HOST(kernel32, LoadLibraryW) { char n[1024]; ret_i64(c, utf16_to_utf8(ARG(0), n, sizeof n) ? load(c, sp, n) : 0); }
HOST(kernel32, LoadLibraryExW) { char n[1024]; ret_i64(c, utf16_to_utf8(ARG(0), n, sizeof n) ? load(c, sp, n) : 0); }
// shortcut: modules stay loaded (DLL_PROCESS_DETACH only at exit, no unmapping); Miles loads its providers once at AIL_startup
// and frees them only at exit. Upgrade if a module is ever loaded again after FreeLibrary and expects a fresh state.
HOST(kernel32, FreeLibrary) { ret_i32(c, 1); }
HOST(kernel32, GetModuleHandleW) {
    char n[1024];
    if (!ARG(0)) return ret_i64(c, EXE_BASE);
    uint64_t h = utf16_to_utf8(ARG(0), n, sizeof n) ? module_handle(n) : 0;
    if (!h) set_last_error(c, ERROR_MOD_NOT_FOUND);
    ret_i64(c, h);
}
HOST(kernel32, GetModuleHandleA) {
    uint64_t h = ARG(0) ? module_handle(ARG_STR(0)) : EXE_BASE;
    if (!h) set_last_error(c, ERROR_MOD_NOT_FOUND);
    ret_i64(c, h);
}
// GetModuleHandleExW(flags, name or address, &module): GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS 4
HOST(kernel32, GetModuleHandleExW) {
    uint64_t h;
    char n[1024];
    if (ARG(0) & 4) h = ARG(1) >= EXE_BASE && ARG(1) < exe_end() ? EXE_BASE : 0;
    else h = !ARG(1) ? EXE_BASE : utf16_to_utf8(ARG(1), n, sizeof n) ? module_handle(n) : 0;
    if (ARG(2)) wr64(ARG(2), h);
    if (!h) set_last_error(c, ERROR_MOD_NOT_FOUND);
    ret_i32(c, h != 0);
}
HOST(kernel32, GetModuleHandleExA) {
    uint64_t h;
    if (ARG(0) & 4) h = ARG(1) >= EXE_BASE && ARG(1) < exe_end() ? EXE_BASE : 0;
    else h = !ARG(1) ? EXE_BASE : module_handle(ARG_STR(1));
    if (ARG(2)) wr64(ARG(2), h);
    if (!h) set_last_error(c, ERROR_MOD_NOT_FOUND);
    ret_i32(c, h != 0);
}
HOST(kernel32, GetProcAddress) {  // (module, name or ordinal)
    uint64_t mod = ARG(0), sym = ARG(1), f = 0;
    char name[512];
    if (sym < 0x10000) snprintf(name, sizeof name, "#%llu", (unsigned long long)sym);
    else snprintf(name, sizeof name, "%s", (const char *)(uintptr_t)sym);
    uint64_t i = (mod - HLE_MODULES_LO) / 0x10000;
    if (mod >= HLE_MODULES_LO && i < NHLE_DLLS && mod % 0x10000 == 0)
        f = rt_has_import(HLE_DLLS[i], name) ? rt_thunk(HLE_DLLS[i], name) : 0;
    else if (mod) f = rt_export(mod, name);
    if (!f) {
        set_last_error(c, ERROR_PROC_NOT_FOUND);
        char k[600];
        snprintf(k, sizeof k, "GetProcAddress(%s, %s)", mod >= HLE_MODULES_LO && i < NHLE_DLLS ? HLE_DLLS[i] : "?", name);
        if (rt_trace || rt_once(k)) fprintf(stderr, "[as64mac] %s: not provided, NULL (from %#llx)\n", k, (unsigned long long)rd64(sp));
    }
    ret_i64(c, f);
}
// No thread notifications are delivered to DLLs yet (TODO 13); the call is only an optimisation hint on Windows.
HOST(kernel32, DisableThreadLibraryCalls) { ret_i32(c, 1); }
