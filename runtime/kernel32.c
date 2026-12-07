// KERNEL32 implemented natively (HLE), x64. Adapted from ~/mow4mac/runtime/kernel32.c where the function exists
// there. Identity mapping: guest pointers are host pointers, so heaps are the host malloc.
#include <malloc/malloc.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <mach/mach.h>
#include <sys/sysctl.h>

#include "hle.h"
#include "host.h"
#include "kernel32_obj.h"
#include "proc.h"



#define EXE_BASE 0x140000000ull
enum { ERROR_INVALID_PARAMETER = 87, ERROR_INSUFFICIENT_BUFFER = 122, ERROR_MOD_NOT_FOUND = 126,
       ERROR_PROC_NOT_FOUND = 127 };

// ---- command line, module path (crt_init, from main) ----
static uint16_t *CMDLINE_W;
static char *CMDLINE_A, EXE_WIN[4096];

void crt_init(int argc, char **argv, const char *exe_path) {
    // only the folder is resolved: as64.exe may be a link into the AS64 package, while the game finds its data next to
    // the module path (the virtual root, tools/make_game_root.sh)
    char host[4096], dir[4096];
    const char *slash = strrchr(exe_path, '/');
    snprintf(dir, sizeof dir, "%.*s", slash ? (int)(slash - exe_path) : 1, slash ? exe_path : ".");
    if (!realpath(dir, host) || strlen(host) + strlen(slash ? slash : exe_path) + 2 > sizeof host) { fprintf(stderr, "bad path %s\n", exe_path); exit(2); }
    strcat(host, "/"), strcat(host, slash ? slash + 1 : exe_path);
    if (!win_path(host, EXE_WIN, sizeof EXE_WIN)) { fprintf(stderr, "bad path %s\n", exe_path); exit(2); }
    size_t n = strlen(EXE_WIN) + 3;
    for (int i = 1; i < argc; i++) n += strlen(argv[i]) + 3;
    CMDLINE_A = malloc(n);
    snprintf(CMDLINE_A, n, "\"%s\"", EXE_WIN);  // as Explorer/Steam start it: the quoted program path
    for (int i = 1; i < argc; i++) strcat(strcat(CMDLINE_A, " "), argv[i]);
    CMDLINE_W = wstrdup_utf8(CMDLINE_A);
}
HOST(kernel32, GetCommandLineW) { ret_i64(c, (uint64_t)(uintptr_t)CMDLINE_W); }
HOST(kernel32, GetCommandLineA) { ret_i64(c, (uint64_t)(uintptr_t)CMDLINE_A); }

// GetModuleFileNameW(module, buffer, size in wchars): the exe's Windows path (NULL or the exe's own handle).
HOST(kernel32, GetModuleFileNameW) {
    if (ARG(0) && ARG(0) != EXE_BASE) return set_last_error(c, ERROR_MOD_NOT_FOUND), ret_i32(c, 0);
    uint32_t cap = (uint32_t)ARG(2), n = utf8_to_utf16(EXE_WIN, ARG(1), cap);
    if (n >= cap) {  // truncated, as Windows does: cap - 1 units and a NUL, ERROR_INSUFFICIENT_BUFFER
        uint16_t *w = wstrdup_utf8(EXE_WIN);
        if (cap) memcpy(ARG_PTR(1), w, 2 * (size_t)(cap - 1)), wr16(ARG(1) + 2 * (uint64_t)(cap - 1), 0);
        free(w);
        set_last_error(c, ERROR_INSUFFICIENT_BUFFER);
        return ret_i32(c, cap);
    }
    ret_i32(c, n);
}
HOST(kernel32, GetModuleFileNameA) {
    if (ARG(0) && ARG(0) != EXE_BASE) return set_last_error(c, ERROR_MOD_NOT_FOUND), ret_i32(c, 0);
    uint32_t cap = (uint32_t)ARG(2), n = (uint32_t)strlen(EXE_WIN);
    if (!cap) return set_last_error(c, ERROR_INSUFFICIENT_BUFFER), ret_i32(c, 0);
    if (n >= cap) n = cap - 1, set_last_error(c, ERROR_INSUFFICIENT_BUFFER);
    memcpy(ARG_PTR(1), EXE_WIN, n), wr8(ARG(1) + n, 0);
    ret_i32(c, n == cap - 1 && strlen(EXE_WIN) >= cap ? cap : n);
}

// ---- process and thread identity, errors, pointers ----
HOST(kernel32, GetCurrentProcess) { ret_i64(c, H_CURRENT_PROCESS); }
HOST(kernel32, GetCurrentThread) { ret_i64(c, H_CURRENT_THREAD); }
HOST(kernel32, GetCurrentProcessId) { ret_i32(c, GUEST_PID); }
HOST(kernel32, GetCurrentThreadId) { ret_i32(c, (uint32_t)rd64(c->gs_base + TEB_TID)); }
HOST(kernel32, IsDebuggerPresent) { ret_i32(c, 0); }
HOST(kernel32, GetLastError) { ret_i32(c, rd32(c->gs_base + TEB_LAST_ERROR)); }
HOST(kernel32, SetLastError) { set_last_error(c, (uint32_t)ARG(0)); }
// Windows XORs with a per-process secret; the identity is an equally valid encoding.
HOST(kernel32, EncodePointer) { ret_i64(c, ARG(0)); }
HOST(kernel32, DecodePointer) { ret_i64(c, ARG(0)); }

// PF_* features of the CPU cpuid_fixed describes (Haswell class, docs/PLAN.md K7).
HOST(kernel32, IsProcessorFeaturePresent) {
    enum { PF_COMPARE_EXCHANGE_DOUBLE = 2, PF_MMX = 3, PF_XMMI = 6, PF_RDTSC = 8, PF_XMMI64 = 10, PF_SSE3 = 13,
           PF_COMPARE_EXCHANGE128 = 14, PF_XSAVE = 17, PF_NX = 12, PF_SECOND_LEVEL_ADDRESS_TRANSLATION = 20,
           PF_FASTFAIL = 23, PF_RDRAND = 28, PF_SSSE3 = 36, PF_SSE4_1 = 37, PF_SSE4_2 = 38, PF_AVX = 39,
           PF_AVX2 = 40 };
    uint64_t f = ARG(0);
    ret_i32(c, f == PF_COMPARE_EXCHANGE_DOUBLE || f == PF_MMX || f == PF_XMMI || f == PF_RDTSC || f == PF_XMMI64 ||
                   f == PF_SSE3 || f == PF_COMPARE_EXCHANGE128 || f == PF_XSAVE || f == PF_NX || f == PF_FASTFAIL ||
                   f == PF_SSSE3 || f == PF_SSE4_1 || f == PF_SSE4_2 || f == PF_AVX || f == PF_AVX2);
}

// ---- time: FILETIME is 100 ns units since 1601-01-01 UTC; the performance counter ticks in nanoseconds ----
enum { FILETIME_UNIX_EPOCH_SECS = 11644473600u };
HOST(kernel32, GetSystemTimeAsFileTime) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    wr64(ARG(0), ((uint64_t)ts.tv_sec + FILETIME_UNIX_EPOCH_SECS) * 10000000 + (uint64_t)ts.tv_nsec / 100);
}
// GetLocalTime / GetSystemTime(SYSTEMTIME *): wYear, wMonth, wDayOfWeek (0 Sunday), wDay, wHour, wMinute, wSecond,
// wMilliseconds (8 WORDs).
static void system_time(uint64_t st, int local) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm t;
    if (local) localtime_r(&ts.tv_sec, &t); else gmtime_r(&ts.tv_sec, &t);
    uint16_t v[8] = {(uint16_t)(t.tm_year + 1900), (uint16_t)(t.tm_mon + 1), (uint16_t)t.tm_wday, (uint16_t)t.tm_mday,
                     (uint16_t)t.tm_hour, (uint16_t)t.tm_min, (uint16_t)(t.tm_sec > 59 ? 59 : t.tm_sec), (uint16_t)(ts.tv_nsec / 1000000)};
    for (int i = 0; i < 8; i++) wr16(st + 2 * (uint64_t)i, v[i]);
}
HOST(kernel32, GetLocalTime) { system_time(ARG(0), 1); }
HOST(kernel32, GetSystemTime) { system_time(ARG(0), 0); }
HOST(kernel32, QueryPerformanceCounter) {
    wr64(ARG(0), clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
    ret_i32(c, 1);
}
HOST(kernel32, QueryPerformanceFrequency) {
    wr64(ARG(0), 1000000000);
    ret_i32(c, 1);
}
HOST(kernel32, GetTickCount) { ret_i32(c, (uint32_t)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000)); }
HOST(kernel32, GetTickCount64) { ret_i64(c, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000); }

// ---- heaps: every heap handle is the host malloc. A block starts HEAP_HDR bytes into its malloc block, after the size
// asked for: HeapSize (the CRT's _msize, _recalloc) reports that size, as Windows does, not malloc's rounded one ----
enum { HEAP_ZERO_MEMORY = 0x8, HEAP_REALLOC_IN_PLACE_ONLY = 0x10, HEAP_HDR = 16 };  // 16 keeps malloc's 16 alignment
static _Atomic int64_t HEAP_LIVE;  // bytes asked for in live blocks ([perf]: the guest's HeapAlloc, apart from host malloc)
uint64_t rt_heapalloc_live(void) { return HEAP_LIVE > 0 ? (uint64_t)HEAP_LIVE : 0; }
static uint64_t heap_block(void *b, size_t n) {
    if (!b) return 0;
    *(uint64_t *)b = n;
    HEAP_LIVE += (int64_t)n;
    return (uint64_t)(uintptr_t)b + HEAP_HDR;
}
static uint64_t *heap_hdr(uint64_t p) { return (uint64_t *)(uintptr_t)(p - HEAP_HDR); }
HOST(kernel32, GetProcessHeap) { ret_i64(c, PROCESS_HEAP); }
HOST(kernel32, HeapAlloc) {  // (heap, flags, bytes); Windows heaps align 16 on x64, as malloc does here
    size_t n = ARG(2);
    if (n > (1ull << 47)) return ret_i64(c, 0);
    ret_i64(c, heap_block(ARG(1) & HEAP_ZERO_MEMORY ? calloc(1, HEAP_HDR + n) : malloc(HEAP_HDR + n), n));
}
HOST(kernel32, HeapFree) { if (ARG(2)) HEAP_LIVE -= (int64_t)*heap_hdr(ARG(2)), free(heap_hdr(ARG(2))); ret_i32(c, 1); }
HOST(kernel32, HeapSize) { ret_i64(c, ARG(2) ? *heap_hdr(ARG(2)) : (uint64_t)-1); }
HOST(kernel32, HeapReAlloc) {  // (heap, flags, mem, bytes); HEAP_ZERO_MEMORY zeroes from the old asked-for size on
    uint64_t flags = ARG(1), p = ARG(2);
    size_t size = ARG(3);
    if (!p || size > (1ull << 47)) return ret_i64(c, 0);
    uint64_t *h = heap_hdr(p), old = *h;
    if (flags & HEAP_REALLOC_IN_PLACE_ONLY) {
        if (HEAP_HDR + size > malloc_size(h)) return ret_i64(c, 0);
        if ((flags & HEAP_ZERO_MEMORY) && size > old) memset((char *)(uintptr_t)p + old, 0, size - old);
        *h = size, HEAP_LIVE += (int64_t)size - (int64_t)old;
        return ret_i64(c, p);
    }
    void *q = realloc(h, HEAP_HDR + size);
    if (q) HEAP_LIVE -= (int64_t)old;  // (heap_block adds the new size)
    if (q && (flags & HEAP_ZERO_MEMORY) && size > old) memset((char *)q + HEAP_HDR + old, 0, size - old);
    ret_i64(c, heap_block(q, size));
}
HOST(kernel32, HeapSetInformation) { ret_i32(c, 1); }
// HeapCreate(options, initial, maximum) / HeapDestroy(heap): the Miles providers' old static CRT (_heap_init) makes a
// heap of its own. A handle of its own (HeapAlloc & co. on it are the host malloc, as on every heap here).
// shortcut: HeapDestroy doesn't free the blocks still in the heap (Windows does); its only callers are the providers'
// CRT at DLL_PROCESS_DETACH, at process exit. Upgrade if a heap is destroyed while the process goes on.
HOST(kernel32, HeapCreate) { ret_i64(c, (uint64_t)(uintptr_t)malloc(16)); }
HOST(kernel32, HeapDestroy) { if (ARG(0) != PROCESS_HEAP) free(ARG_PTR(0)); ret_i32(c, ARG(0) != PROCESS_HEAP); }
// GetProcessHeaps(n, handles) -> the number of heaps: one, every heap handle being the host malloc.
HOST(kernel32, GetProcessHeaps) { if ((uint32_t)ARG(0) >= 1 && ARG(1)) wr64(ARG(1), PROCESS_HEAP); ret_i32(c, 1); }
// HeapSummary(heap, flags, HEAP_SUMMARY { DWORD cb; SIZE_T cbAllocated @8, cbCommitted @16, cbReserved @24,
// cbMaxReserve @32 }) -> BOOL. Callers (AS64 1.2.15): FillMemoryGroup (the memory report / memRegions command).
// shortcut: allocated = the bytes the guest's HeapAlloc blocks ask for (HEAP_LIVE); committed and reserved = malloc's
// own figure for the whole process (Metal, SDL and the runtime included; Windows counts that heap only); max reserve
// 0. Upgrade if the report's heap lines are compared with Windows'.
HOST(kernel32, HeapSummary) {
    uint64_t s = ARG(2);
    if (!s || rd32(s) < 40) return set_last_error(c, 87), ret_i32(c, 0);
    malloc_statistics_t st;
    malloc_zone_statistics(NULL, &st);
    uint64_t live = rt_heapalloc_live(), com = st.size_allocated > live ? st.size_allocated : live;
    wr64(s + 8, live), wr64(s + 16, com), wr64(s + 24, com), wr64(s + 32, 0);
    ret_i32(c, 1);
}

// LocalAlloc(flags, bytes) / LocalFree(mem): fixed memory only (LMEM_MOVEABLE handles aren't made); LMEM_ZEROINIT 0x40.
// Also frees what CommandLineToArgvW (shell32.c) returns.
HOST(kernel32, LocalAlloc) {
    if ((uint32_t)ARG(0) & 2) { fprintf(stderr, "unimplemented import kernel32.dll!LocalAlloc(LMEM_MOVEABLE)\n"); exit(9); }
    ret_i64(c, (uint64_t)(uintptr_t)((uint32_t)ARG(0) & 0x40 ? calloc(1, ARG(1) ? ARG(1) : 1) : malloc(ARG(1) ? ARG(1) : 1)));
}
HOST(kernel32, LocalFree) { free((void *)(uintptr_t)ARG(0)); ret_i64(c, 0); }
// GlobalAlloc(flags, bytes) / GlobalLock / GlobalUnlock: the clipboard's memory (eClipboard::SetText, GMEM_DDESHARE;
// user32.c SetClipboardData / GetClipboardData take and give such a block). A handle is the block's address, as
// Windows' GMEM_FIXED handles are. shortcut: GMEM_MOVEABLE (2) gets the same (Windows gives a separate handle
// that GlobalLock turns into the address; nothing here moves memory or reads lock counts); GlobalReAlloc /
// GlobalHandle / GlobalFlags aren't imported.
HOST(kernel32, GlobalAlloc) {
    size_t n = ARG(1) ? ARG(1) : 1;
    ret_i64(c, (uint64_t)(uintptr_t)((uint32_t)ARG(0) & 0x40 ? calloc(1, n) : malloc(n)));  // GMEM_ZEROINIT 0x40
}
HOST(kernel32, GlobalFree) { free(ARG_PTR(0)); ret_i64(c, 0); }  // NULL: freed
HOST(kernel32, GlobalLock) { ret_i64(c, ARG(0)); }
HOST(kernel32, GlobalUnlock) { set_last_error(c, 0); ret_i32(c, 0); }  // 0 + NO_ERROR: not locked any more

// SetProcessInformation(process, class, info, size): AS64 (eMain.cpp) opts out of power throttling
// (ProcessPowerThrottling = 4, PROCESS_POWER_THROTTLING_STATE { Version, ControlMask, StateMask }: EXECUTION_SPEED 1 and
// IGNORE_TIMER_RESOLUTION 4 controlled, state 0 = not throttled). The macOS counterpart: an NSProcessInfo activity
// that keeps App Nap and timer coalescing off (user initiated, latency critical; idle system sleep stays allowed).
// Reached through dlsym so the C self-tests needn't link libobjc. Other classes / turning throttling on stop.
#include <dlfcn.h>
HOST(kernel32, SetProcessInformation) {
    uint32_t cls = (uint32_t)ARG(1), size = (uint32_t)ARG(3);
    uint64_t info = ARG(2);
    if (cls != 4 || size != 12 || !info || (rd32(info + 8) & rd32(info + 4))) {
        fprintf(stderr, "unimplemented import kernel32.dll!SetProcessInformation(class %u, size %u)\n", cls, size);
        exit(9);
    }
    static void *activity;
    if (!activity) {
        void *(*get_class)(const char *) = dlsym(RTLD_DEFAULT, "objc_getClass");
        void *(*sel)(const char *) = dlsym(RTLD_DEFAULT, "sel_registerName");
        void *msg = dlsym(RTLD_DEFAULT, "objc_msgSend");
        if (get_class && sel && msg) {
            void *pi = ((void *(*)(void *, void *))msg)(get_class("NSProcessInfo"), sel("processInfo"));
            void *reason = ((void *(*)(void *, void *, const char *))msg)(get_class("NSString"), sel("stringWithUTF8String:"), "game: no power throttling");
            activity = ((void *(*)(void *, void *, uint64_t, void *))msg)(pi, sel("beginActivityWithOptions:reason:"), 0x00FFFFFFull | 0xFF00000000ull, reason);
            ((void *(*)(void *, void *))msg)(activity, sel("retain"));  // kept for the process's life
        }
        if (!activity) fprintf(stderr, "[as64mac] SetProcessInformation: no NSProcessInfo activity (App Nap may throttle)\n");
    }
    ret_i32(c, 1);
}

// CreateToolhelp32Snapshot(flags, pid). TH32CS_SNAPPROCESS (2): the host's processes (kernel32_spawn.c
// process_snapshot; Updater.cpp countOtherCopies: other as64.exe copies must close before an install).
// TH32CS_SNAPTHREAD (4): the guest threads (kernel32_thread.c), for the hang watchdog (eExceptionHandler.cpp
// DescribeAllThreadStacks). Other kinds stop until a caller turns up.
uint64_t thread_snapshot(CPU *c);
uint64_t process_snapshot(CPU *c);  // kernel32_spawn.c
HOST(kernel32, CreateToolhelp32Snapshot) {
    if ((uint32_t)ARG(0) == 2) return ret_i64(c, process_snapshot(c));
    if ((uint32_t)ARG(0) == 4) return ret_i64(c, thread_snapshot(c));
    fprintf(stderr, "unimplemented import kernel32.dll!CreateToolhelp32Snapshot(flags %#x)\n", (uint32_t)ARG(0));
    exit(9);
}

// ---- AS64 1.1.0 Diagnostics (eDiagnostics.cpp: ReportMachine, ReportInjected, ReportSceneLoad; log text only) ----
// GetSystemWindowsDirectoryW(buffer, size in wchars) -> length, or the size needed (with the NUL) if it doesn't fit.
// shortcut: C:\Windows, which isn't on any host drive here (only Z: maps), so the system drive's free space is unknown.
HOST(kernel32, GetSystemWindowsDirectoryW) {
    static const char W[] = "C:\\Windows";
    uint32_t cap = (uint32_t)ARG(1), n = (uint32_t)strlen(W);
    if (!ARG(0) || cap <= n) return ret_i32(c, n + 1);
    ret_i32(c, utf8_to_utf16(W, ARG(0), cap));
}
// GetWindowsDirectoryA / GetSystemDirectoryA(buffer, size) -> length, or the size needed with the NUL: the same
// C:\Windows as GetSystemWindowsDirectoryW (mss64.dll compares its own folder with them before loading a provider).
static void dir_a(CPU *c, uint64_t sp, const char *d) {
    uint32_t cap = (uint32_t)ARG(1), n = (uint32_t)strlen(d);
    if (!ARG(0) || cap <= n) return ret_i32(c, n + 1);
    memcpy(ARG_PTR(0), d, n + 1);
    ret_i32(c, n);
}
HOST(kernel32, GetWindowsDirectoryA) { dir_a(c, sp, "C:\\Windows"); }
HOST(kernel32, GetSystemDirectoryA) { dir_a(c, sp, "C:\\Windows\\system32"); }
// GetProfileStringA(section, key, default, out, size) -> characters copied: win.ini, which doesn't exist here (a clean
// Windows 10 has no [MSS] section either: Miles reads "MSS" "Reset"), so the default, trailing blanks dropped as Windows
// does. A NULL section or key asks for the names: none (an empty double-NUL list).
HOST(kernel32, GetProfileStringA) {
    uint32_t size = (uint32_t)ARG(4);
    char *out = ARG_PTR(3);
    if (!out || !size) return ret_i32(c, 0);
    if (!ARG(0) || !ARG(1)) { out[0] = 0; if (size > 1) out[1] = 0; return ret_i32(c, 0); }
    const char *d = ARG(2) ? ARG_STR(2) : "";
    size_t n = strlen(d);
    while (n && d[n - 1] == ' ') n--;
    if (n > size - 1) n = size - 1;
    memcpy(out, d, n), out[n] = 0;
    ret_i32(c, (uint32_t)n);
}
HOST(kernel32, lstrcatA) { strcat(ARG_PTR(0), ARG_STR(1)); ret_i64(c, ARG(0)); }
// SetErrorMode(mode) -> the previous mode. Only critical-error dialogs and Windows' "missing DLL" boxes depend on it,
// and this runtime shows neither: kept for the next caller.
HOST(kernel32, SetErrorMode) { static uint32_t mode; ret_i32(c, __atomic_exchange_n(&mode, (uint32_t)ARG(0), __ATOMIC_SEQ_CST)); }
// GlobalMemoryStatusEx(MEMORYSTATUSEX *: dwLength @0, dwMemoryLoad @4, ullTotalPhys @8, ullAvailPhys @16,
// ullTotalPageFile @24, ullAvailPageFile @32, ullTotalVirtual @40, ullAvailVirtual @48, ullAvailExtendedVirtual @56).
// Available physical memory: free + inactive + purgeable pages (what macOS can hand out without paging). shortcut: the
// commit figures (page file) are RAM + swap in use, the virtual ones the 128 TB user space of x64 Windows.
HOST(kernel32, GlobalMemoryStatusEx) {
    uint64_t m = ARG(0);
    if (!m || rd32(m) != 64) return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
    uint64_t total = 0;
    size_t len = sizeof total;
    sysctlbyname("hw.memsize", &total, &len, NULL, 0);
    vm_statistics64_data_t vs;
    mach_msg_type_number_t cnt = HOST_VM_INFO64_COUNT;
    uint64_t avail = total;
    if (host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&vs, &cnt) == KERN_SUCCESS)
        avail = ((uint64_t)vs.free_count + vs.inactive_count + vs.purgeable_count) * (uint64_t)vm_page_size;
    if (avail > total) avail = total;
    struct xsw_usage sw = {0};
    len = sizeof sw;
    sysctlbyname("vm.swapusage", &sw, &len, NULL, 0);
    wr32(m + 4, total ? (uint32_t)(100 - avail * 100 / total) : 0);
    wr64(m + 8, total), wr64(m + 16, avail);
    wr64(m + 24, total + sw.xsu_total), wr64(m + 32, avail + (sw.xsu_total - sw.xsu_used));
    wr64(m + 40, 0x7ffffffe0000ull), wr64(m + 48, 0x7ffffffe0000ull - 0x140000000ull), wr64(m + 56, 0);
    ret_i32(c, 1);
}
// K32EnumProcessModules(process, HMODULE[], size in bytes, &bytes needed): as64.exe and the guest DLLs.
// shortcut: the system DLLs (host code here) aren't listed; Windows lists them from System32, which ReportInjected
// skips anyway. Upgrade if a caller looks for one of them.
static int module_handle(int i, uint64_t *h) {  // 0: as64.exe, then rt_module_at's
    const char *d;
    if (i == 0) return *h = EXE_BASE, 1;
    return rt_module_at(i - 1, &d, h);
}
HOST(kernel32, K32EnumProcessModules) {
    if (ARG(0) != H_CURRENT_PROCESS) return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
    uint32_t cap = (uint32_t)ARG(2) / 8, n = 0;
    for (uint64_t h; module_handle((int)n, &h); n++)
        if (n < cap) wr64(ARG(1) + 8 * (uint64_t)n, h);
    if (ARG(3)) wr32(ARG(3), 8 * n);
    ret_i32(c, 1);
}
// K32GetModuleFileNameExW(process, module, buffer, size in wchars) -> length copied (truncated, NUL-terminated)
HOST(kernel32, K32GetModuleFileNameExW) {
    if (ARG(0) != H_CURRENT_PROCESS) return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
    char path[4200];
    uint64_t mod = ARG(1) ? ARG(1) : EXE_BASE;
    if (mod == EXE_BASE) snprintf(path, sizeof path, "%s", EXE_WIN);
    else {
        const char *d = NULL;
        uint64_t b = 0;
        for (int i = 0; rt_module_at(i, &d, &b) && b != mod; i++) {}
        if (b != mod) return set_last_error(c, ERROR_MOD_NOT_FOUND), ret_i32(c, 0);
        const char *slash = strrchr(EXE_WIN, '\\');  // the guest DLLs sit next to as64.exe
        snprintf(path, sizeof path, "%.*s\\%s", (int)(slash ? slash - EXE_WIN : 0), EXE_WIN, d);
    }
    uint32_t cap = (uint32_t)ARG(3);
    if (!cap) return ret_i32(c, 0);
    uint16_t *w = wstrdup_utf8(path);
    uint32_t n = 0;
    while (w[n]) n++;
    if (n >= cap) n = cap - 1;
    memcpy(ARG_PTR(2), w, 2 * (size_t)n), wr16(ARG(2) + 2 * (uint64_t)n, 0);
    free(w);
    ret_i32(c, n);
}
// K32GetProcessMemoryInfo(process, PROCESS_MEMORY_COUNTERS(_EX) *, size): cb @0, PageFaultCount @4, PeakWorkingSetSize
// @8, WorkingSetSize @16, quota pools @24..48 (0), PagefileUsage @56, PeakPagefileUsage @64, (EX) PrivateUsage @72.
// Working set = resident size, page file usage (Windows: private commit) = macOS's physical footprint.
HOST(kernel32, K32GetProcessMemoryInfo) {
    uint64_t p = ARG(1);
    uint32_t cb = (uint32_t)ARG(2);
    if (ARG(0) != H_CURRENT_PROCESS || !p || cb < 72) return set_last_error(c, ERROR_INSUFFICIENT_BUFFER), ret_i32(c, 0);
    task_vm_info_data_t vi;
    mach_msg_type_number_t cnt = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vi, &cnt) != KERN_SUCCESS) memset(&vi, 0, sizeof vi);
    struct task_events_info ev = {0};
    cnt = TASK_EVENTS_INFO_COUNT;
    task_info(mach_task_self(), TASK_EVENTS_INFO, (task_info_t)&ev, &cnt);
    memset(ARG_PTR(1), 0, cb < 80 ? 72 : 80);
    wr32(p, cb < 80 ? 72 : 80), wr32(p + 4, (uint32_t)ev.faults);
    wr64(p + 8, vi.resident_size_peak), wr64(p + 16, vi.resident_size);
    wr64(p + 56, vi.phys_footprint), wr64(p + 64, vi.ledger_phys_footprint_peak ? vi.ledger_phys_footprint_peak : vi.phys_footprint);
    if (cb >= 80) wr64(p + 72, vi.phys_footprint);
    ret_i32(c, 1);
}
// psapi.dll's name for it: mimalloc's mi_process_info loads psapi.dll and asks for GetProcessMemoryInfo (TODO 73).
HOST(psapi, GetProcessMemoryInfo) { host_kernel32_K32GetProcessMemoryInfo(c, sp); }
