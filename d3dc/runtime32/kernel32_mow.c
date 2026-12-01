// KERNEL32 functions mowas_2.exe imports that noita.exe (which used the msvcr120 DLL) never needed: its
// statically linked MSVC 2015+ CRT talks to KERNEL32 directly (files, TLS, locale, console, environment).
// Objects created here (files, events, semaphores, file mappings) live in their own handle range,
// MOW_H_LO + 4*i, so they can't collide with kernel32.c's table; CloseHandle and WaitForSingleObject
// ask kmow_close / kmow_wait first.
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <wctype.h>

#include "heap.h"
#include "hle.h"
#include "host.h"
#include "kernel32.h"
#include "proc.h"
#include "sync.h"

int sched_yield(void);  // <sched.h> is shadowed by the runtime's own sched.h

enum { EXE_BASE = 0x400000, EXE_SIZE = 0xc00000 };
enum { KERNEL32_HANDLE = 0xE0000000u };  // kernel32.c HLE_MODULES_LO + 0: GetProcAddress gives its implemented functions
enum { INVALID_HANDLE = 0xffffffffu };
enum {
    ERROR_SUCCESS = 0, ERROR_FILE_NOT_FOUND = 2, ERROR_PATH_NOT_FOUND = 3, ERROR_ACCESS_DENIED = 5,
    ERROR_INVALID_HANDLE = 6, ERROR_NOT_ENOUGH_MEMORY = 8, ERROR_INVALID_PARAMETER = 87, ERROR_FILE_EXISTS = 80,
    ERROR_INSUFFICIENT_BUFFER = 122, ERROR_MOD_NOT_FOUND = 126, ERROR_ALREADY_EXISTS = 183,
    ERROR_DIR_NOT_EMPTY = 145, ERROR_NOT_SUPPORTED = 50, ERROR_CALL_NOT_IMPLEMENTED = 120,
};
enum { WAIT_OBJECT_0 = 0, WAIT_TIMEOUT = 0x102 };

static void set_error(CPU *c, uint32_t e) { wr32(c->fs_base + TEB_LAST_ERROR, e); }
// A deliberate stub logs its first call (kernel32.c stub_log), so a run log lists the stubs the game reached.
void stub_log(const char *what, uint32_t from);
int rt_once(const char *key);
#define STUB(what) do { static int once_; if (!__atomic_exchange_n(&once_, 1, __ATOMIC_RELAXED)) stub_log(what, rd32(argp - 4)); } while (0)
static uint32_t win_error(int e) {
    switch (e) {
    case ENOENT: return ERROR_FILE_NOT_FOUND;
    case ENOTDIR: return ERROR_PATH_NOT_FOUND;
    case EACCES: case EPERM: case EROFS: return ERROR_ACCESS_DENIED;
    case EEXIST: return ERROR_FILE_EXISTS;
    case ENOTEMPTY: return ERROR_DIR_NOT_EMPTY;
    case ENOMEM: return ERROR_NOT_ENOUGH_MEMORY;
    default: return ERROR_ACCESS_DENIED;
    }
}

// ---- guest UTF-16 helpers ------------------------------------------------------------------------
static uint32_t wlen(uint32_t s) { uint32_t n = 0; while (rd16(s + 2 * n)) n++; return n; }
static int path_w(uint32_t ws, char *host, size_t n) {
    char u[4096];
    return ws && utf16_to_utf8(ws, u, sizeof u) && host_path(u, host, n);
}
static int path_a(uint32_t s, char *host, size_t n) { return s && host_path((const char *)P(s), host, n); }
// Write a UTF-8 string into a guest UTF-16 buffer of `cap` units; returns the GetXxxW-style result: the
// length without NUL if it fit, else the needed size with NUL (or 0 when cap is 0 and `need0` is set).
static uint32_t put_w(const char *s, uint32_t buf, uint32_t cap) { return utf8_to_utf16(s, buf, cap); }

// ---- own object table -----------------------------------------------------------------------------
enum { MOW_H_LO = 0x40000, MOW_MAX = 4096 };
enum ObjKind { OK_FREE, OK_FILE, OK_EVENT, OK_SEM, OK_MAPPING };
typedef struct {
    enum ObjKind kind;
    int fd;                 // file, mapping (dup'ed)
    int std;                // file: one of the std streams (never closed)
    uint64_t size;          // mapping
    pthread_mutex_t m;      // event, semaphore
    pthread_cond_t cv;
    int manual, signaled;   // event
    int32_t count, max;     // semaphore
} Obj;
static Obj OBJS[MOW_MAX];
static pthread_mutex_t OBJS_LOCK = PTHREAD_MUTEX_INITIALIZER;

static uint32_t obj_new(enum ObjKind k) {
    pthread_mutex_lock(&OBJS_LOCK);
    uint32_t h = 0;
    for (int i = 0; i < MOW_MAX && !h; i++)
        if (OBJS[i].kind == OK_FREE) {
            memset(&OBJS[i], 0, sizeof OBJS[i]);
            OBJS[i].kind = k, OBJS[i].fd = -1;
            pthread_mutex_init(&OBJS[i].m, NULL);
            pthread_cond_init(&OBJS[i].cv, NULL);
            h = MOW_H_LO + 4 * i;
        }
    pthread_mutex_unlock(&OBJS_LOCK);
    return h;
}
static Obj *obj_get(uint32_t h, enum ObjKind k) {
    if (h < MOW_H_LO || (h - MOW_H_LO) % 4 || (h - MOW_H_LO) / 4 >= MOW_MAX) return NULL;
    Obj *o = &OBJS[(h - MOW_H_LO) / 4];
    return o->kind != OK_FREE && (k == OK_FREE || o->kind == k) ? o : NULL;
}

// Std handles: files on host fds 0-2, made on first use.
static uint32_t STD_H[3];
static uint32_t std_handle(int n) {
    if (!STD_H[n]) {
        uint32_t h = obj_new(OK_FILE);
        if (!h) return 0;
        Obj *o = obj_get(h, OK_FILE);
        o->fd = n, o->std = 1;
        STD_H[n] = h;
    }
    return STD_H[n];
}

int kmow_close(uint32_t h) {  // kernel32.c CloseHandle: 1 if h was one of ours (now closed)
    Obj *o = obj_get(h, OK_FREE);
    if (!o) return 0;
    if (o->std) return 1;
    if (o->fd >= 0) close(o->fd);
    pthread_mutex_lock(&OBJS_LOCK);
    o->kind = OK_FREE;
    pthread_mutex_unlock(&OBJS_LOCK);
    return 1;
}


int kmow_wait(uint32_t h, uint32_t ms, uint32_t *res) {  // thread.c WaitForSingleObject: 1 if h is ours
    Obj *o = obj_get(h, OK_FREE);
    if (!o || (o->kind != OK_EVENT && o->kind != OK_SEM)) return 0;
    int timed = ms != 0xffffffffu, ok = 1;
    uint64_t dl = sync_deadline(ms);  // monotonic
    pthread_mutex_lock(&o->m);
    for (;;) {
        int ready = o->kind == OK_EVENT ? o->signaled : o->count > 0;
        if (ready) break;
        if (!ms) { ok = 0; break; }
        if (timed ? !sync_cond_until(&o->cv, &o->m, dl) : pthread_cond_wait(&o->cv, &o->m)) {
            ok = o->kind == OK_EVENT ? o->signaled : o->count > 0;
            break;
        }
    }
    if (ok) {
        if (o->kind == OK_EVENT && !o->manual) o->signaled = 0;
        if (o->kind == OK_SEM) o->count--;
    }
    pthread_mutex_unlock(&o->m);
    *res = ok ? WAIT_OBJECT_0 : WAIT_TIMEOUT;
    return 1;
}

// ---- events and semaphores ---------------------------------------------------------------------------
HOST_STDCALL(kernel32, CreateEventW, 16) {  // (security, manual reset, initial state, name)
    uint32_t h = obj_new(OK_EVENT);
    if (!h) return set_error(c, 8), ret_i32(c, 0);  // ERROR_NOT_ENOUGH_MEMORY: the object table is full
    Obj *o = obj_get(h, OK_EVENT);
    o->manual = ARG(1) != 0, o->signaled = ARG(2) != 0;
    set_error(c, 0);
    ret_i32(c, h);
}
static uint32_t event_op(uint32_t h, int set) {
    Obj *o = obj_get(h, OK_EVENT);
    if (!o) return 0;
    pthread_mutex_lock(&o->m);
    o->signaled = set;
    if (set) pthread_cond_broadcast(&o->cv);
    pthread_mutex_unlock(&o->m);
    return 1;
}
HOST_STDCALL(kernel32, SetEvent, 4) { ret_i32(c, event_op(ARG(0), 1)); }
HOST_STDCALL(kernel32, ResetEvent, 4) { ret_i32(c, event_op(ARG(0), 0)); }

HOST_STDCALL(kernel32, CreateSemaphoreW, 16) {  // (security, initial, maximum, name)
    uint32_t h = obj_new(OK_SEM);
    if (!h) return set_error(c, 8), ret_i32(c, 0);
    Obj *o = obj_get(h, OK_SEM);
    o->count = (int32_t)ARG(1), o->max = (int32_t)ARG(2);
    set_error(c, 0);
    ret_i32(c, h);
}
HOST_STDCALL(kernel32, ReleaseSemaphore, 12) {  // (handle, release count, &previous)
    Obj *o = obj_get(ARG(0), OK_SEM);
    if (!o) return set_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    pthread_mutex_lock(&o->m);
    int32_t prev = o->count;
    int over = (int64_t)prev + (int32_t)ARG(1) > o->max;  // Windows fails and leaves the count as it was
    if (!over) o->count += (int32_t)ARG(1), pthread_cond_broadcast(&o->cv);
    pthread_mutex_unlock(&o->m);
    if (over) return set_error(c, 298), ret_i32(c, 0);  // ERROR_TOO_MANY_POSTS
    if (ARG(2)) wr32(ARG(2), prev);
    ret_i32(c, 1);
}

// ---- TLS (TlsAlloc slots are TEB +0xE10, proc.h) ---------------------------------------------------------
static uint64_t TLS_USED;
HOST_STDCALL(kernel32, TlsAlloc, 0) {
    for (;;) {
        uint64_t u = __atomic_load_n(&TLS_USED, __ATOMIC_ACQUIRE);
        if (u == ~0ull) return ret_i32(c, 0xffffffffu);
        int i = __builtin_ctzll(~u);
        if (__atomic_compare_exchange_n(&TLS_USED, &u, u | (1ull << i), 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            for (int n = 0; n < MAX_THREADS; n++) wr32(TEBS_LO + TEB_SLOT * n + TEB_TLS_SLOTS + 4 * i, 0);
            return ret_i32(c, i);
        }
    }
}
HOST_STDCALL(kernel32, TlsFree, 4) {
    if (ARG(0) >= 64) return set_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
    __atomic_and_fetch(&TLS_USED, ~(1ull << ARG(0)), __ATOMIC_ACQ_REL);
    ret_i32(c, 1);
}
HOST_STDCALL(kernel32, TlsGetValue, 4) {
    if (ARG(0) >= 64) return set_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
    set_error(c, 0);
    ret_i32(c, rd32(c->fs_base + TEB_TLS_SLOTS + 4 * ARG(0)));
}
HOST_STDCALL(kernel32, TlsSetValue, 8) {
    if (ARG(0) >= 64) return set_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
    wr32(c->fs_base + TEB_TLS_SLOTS + 4 * ARG(0), ARG(1));
    ret_i32(c, 1);
}

// ---- interlocked singly linked lists (SLIST_HEADER: Next, Depth u16, Sequence u16) ------------------------
static pthread_mutex_t SLIST_LOCK = PTHREAD_MUTEX_INITIALIZER;
HOST_STDCALL(kernel32, InitializeSListHead, 4) { wr64(ARG(0), 0); }
HOST_STDCALL(kernel32, InterlockedPushEntrySList, 8) {
    uint32_t head = ARG(0), e = ARG(1);
    pthread_mutex_lock(&SLIST_LOCK);
    uint32_t first = rd32(head);
    wr32(e, first);
    wr32(head, e);
    wr16(head + 4, rd16(head + 4) + 1);
    wr16(head + 6, rd16(head + 6) + 1);
    pthread_mutex_unlock(&SLIST_LOCK);
    ret_i32(c, first);
}
HOST_STDCALL(kernel32, InterlockedFlushSList, 4) {
    uint32_t head = ARG(0);
    pthread_mutex_lock(&SLIST_LOCK);
    uint32_t first = rd32(head);
    wr32(head, 0);
    wr16(head + 4, 0);
    pthread_mutex_unlock(&SLIST_LOCK);
    ret_i32(c, first);
}

// ---- modules ---------------------------------------------------------------------------------------
// No system DLLs exist here: the CRT asks for api-ms-win-* and kernel32 by LoadLibraryExW to find newer
// APIs (FlsAlloc, LCMapStringEx, ...); failing makes it use the classic ones it imports.
static uint32_t load_library(CPU *c, const char *name) {
    const char *slash = strrchr(name, '\\');
    char dll[256];
    snprintf(dll, sizeof dll, "%s%s", slash ? slash + 1 : name, strchr(slash ? slash : name, '.') ? "" : ".dll");
    uint32_t base = rt_module_base(dll);
    // HLE DLLs (kernel32.c HLE_DLLS order): GetProcAddress on these gives their implemented functions. kernel32
    // itself stays unloadable here, so the CRT keeps its classic-API paths.
    static const char *const HLE[] = {"kernel32.dll", "user32.dll", "gdi32.dll", "opengl32.dll", "shell32.dll", "shlwapi.dll", "ole32.dll"};
    for (int i = 1; i < 7 && !base; i++) if (!strcasecmp(dll, HLE[i])) base = 0xE0000000u + 0x10000u * i;
    if (!base) {
        set_error(c, ERROR_MOD_NOT_FOUND);
        char k[300];
        snprintf(k, sizeof k, "LoadLibrary(%s)", dll);
        if (rt_once(k)) fprintf(stderr, "[mow4mac] LoadLibrary(%s): no such module here, fails (logged once)\n", dll);
    }
    if (rt_trace) fprintf(stderr, "[mow4mac] LoadLibrary(%s) -> %#x\n", dll, base);
    return base;
}
static uint32_t load_library_w(CPU *c, uint32_t ws) {
    char u[1024];
    if (!ws || !utf16_to_utf8(ws, u, sizeof u)) return set_error(c, ERROR_INVALID_PARAMETER), 0;
    return load_library(c, u);
}
HOST_STDCALL(kernel32, LoadLibraryW, 4) { ret_i32(c, load_library_w(c, ARG(0))); }
HOST_STDCALL(kernel32, LoadLibraryExW, 12) { ret_i32(c, load_library_w(c, ARG(0))); }
HOST_STDCALL(kernel32, LoadLibraryExA, 12) { ret_i32(c, ARG(0) ? load_library(c, ARG_STR(0)) : 0); }

HOST_STDCALL(kernel32, GetModuleHandleW, 4) {
    if (!ARG(0)) return ret_i32(c, EXE_BASE);
    char u[1024];
    if (!utf16_to_utf8(ARG(0), u, sizeof u)) return ret_i32(c, 0);
    if (!strcasecmp(u, "mowas_2.exe")) return ret_i32(c, EXE_BASE);
    if (!strcasecmp(u, "kernel32.dll") || !strcasecmp(u, "kernel32")) return ret_i32(c, KERNEL32_HANDLE);
    uint32_t b = rt_module_base(u);
    if (!b) set_error(c, ERROR_MOD_NOT_FOUND);
    ret_i32(c, b);
}
HOST_STDCALL(kernel32, GetModuleHandleExW, 12) {  // (flags, name or address, &module)
    enum { FROM_ADDRESS = 4 };
    uint32_t b = 0;
    if ((ARG(0) & FROM_ADDRESS) || !ARG(1)) b = EXE_BASE;
    else {
        char u[1024];
        if (utf16_to_utf8(ARG(1), u, sizeof u)) b = !strcasecmp(u, "mowas_2.exe") ? EXE_BASE : rt_module_base(u);
    }
    if (ARG(2)) wr32(ARG(2), b);
    if (!b) set_error(c, ERROR_MOD_NOT_FOUND);
    ret_i32(c, b != 0);
}

static void exe_path(char *out, size_t n) {  // Windows path of the exe, as the game would see it
    char cwd[4096], win[4096];
    if (!getcwd(cwd, sizeof cwd) || !win_path(cwd, win, sizeof win)) strcpy(win, "Z:\\");
    snprintf(out, n, "%s\\mowas_2.exe", win);
}
HOST_STDCALL(kernel32, GetModuleFileNameW, 12) {  // (module, buffer, size in wchars)
    char p[4200];
    exe_path(p, sizeof p);
    uint32_t r = put_w(p, ARG(1), ARG(2));
    if (r >= ARG(2)) {  // truncated
        if (ARG(2)) wr16(ARG(1) + 2 * (ARG(2) - 1), 0);
        set_error(c, ERROR_INSUFFICIENT_BUFFER);
        return ret_i32(c, ARG(2));
    }
    ret_i32(c, r);
}
HOST_STDCALL(kernel32, GetModuleFileNameA, 12) {
    char p[4200];
    exe_path(p, sizeof p);
    uint32_t n = ARG(2), len = strlen(p);
    if (!n) return set_error(c, ERROR_INSUFFICIENT_BUFFER), ret_i32(c, 0);
    snprintf((char *)P(ARG(1)), n, "%s", p);
    if (len >= n) return set_error(c, ERROR_INSUFFICIENT_BUFFER), ret_i32(c, n);
    ret_i32(c, len);
}

// ---- process, startup, environment ------------------------------------------------------------------
HOST_STDCALL(kernel32, GetStartupInfoW, 4) {
    memset(P(ARG(0)), 0, 68);
    wr32(ARG(0), 68);
}
HOST_STDCALL(kernel32, GetStdHandle, 4) {
    int32_t n = (int32_t)ARG(0);
    ret_i32(c, n == -10 ? std_handle(0) : n == -11 ? std_handle(1) : n == -12 ? std_handle(2) : INVALID_HANDLE);
}
HOST_STDCALL(kernel32, SetStdHandle, 8) { STUB("kernel32!SetStdHandle: ignored"); ret_i32(c, 1); }
HOST_STDCALL(kernel32, GetConsoleMode, 8) { STUB("kernel32!GetConsoleMode: no console, fails"); set_error(c, ERROR_INVALID_HANDLE); ret_i32(c, 0); }
HOST_STDCALL(kernel32, GetConsoleCP, 0) { ret_i32(c, 65001); }
HOST_STDCALL(kernel32, SetConsoleCtrlHandler, 8) { STUB("kernel32!SetConsoleCtrlHandler: ignored"); ret_i32(c, 1); }
HOST_STDCALL(kernel32, WriteConsoleW, 20) {  // (handle, buffer, chars, &written, reserved)
    uint32_t n = ARG(2);
    for (uint32_t i = 0; i < n; i++) { uint16_t ch = rd16(ARG(1) + 2 * i); fputc(ch < 128 ? ch : '?', stderr); }
    if (ARG(3)) wr32(ARG(3), n);
    ret_i32(c, 1);
}
HOST_STDCALL(kernel32, ReadConsoleW, 20) { STUB("kernel32!ReadConsoleW: no console, fails"); if (ARG(3)) wr32(ARG(3), 0); ret_i32(c, 0); }

// The environment block: UTF-16 "NAME=value\0...\0\0" from the host environment (ASCII entries only).
extern char **environ;
HOST_STDCALL(kernel32, GetEnvironmentStringsW, 0) {
    uint32_t total = 1;
    for (char **e = environ; *e; e++) total += strlen(*e) + 1;
    uint32_t b = heap_alloc(2 * total), p = b;
    for (char **e = environ; *e; e++) {
        int ascii = 1;
        for (const char *s = *e; *s; s++) ascii &= (unsigned char)*s < 128;
        if (!ascii) continue;
        for (const char *s = *e; *s; s++) wr16(p, *s), p += 2;
        wr16(p, 0), p += 2;
    }
    wr16(p, 0);
    ret_i32(c, b);
}
HOST_STDCALL(kernel32, FreeEnvironmentStringsW, 4) { heap_free(ARG(0)); ret_i32(c, 1); }
HOST_STDCALL(kernel32, SetEnvironmentVariableA, 8) {
    if (ARG(1)) setenv(ARG_STR(0), ARG_STR(1), 1); else unsetenv(ARG_STR(0));
    ret_i32(c, 1);
}
HOST_STDCALL(kernel32, SetEnvironmentVariableW, 8) {
    char n[1024], v[8192];
    if (!utf16_to_utf8(ARG(0), n, sizeof n)) return ret_i32(c, 0);
    if (ARG(1) && utf16_to_utf8(ARG(1), v, sizeof v)) setenv(n, v, 1); else unsetenv(n);
    ret_i32(c, 1);
}

HOST_STDCALL(kernel32, ExitProcess, 4) { fflush(NULL); exit((int)ARG(0)); }
HOST_STDCALL(kernel32, TerminateProcess, 8) {
#ifdef MINA4MAC_PGO_GEN
    if (ARG(0) == H_CURRENT_PROCESS) { int __llvm_profile_write_file(void); __llvm_profile_write_file(); }  // _exit skips atexit
#endif
    if (ARG(0) == H_CURRENT_PROCESS) { fflush(NULL); _exit((int)ARG(1)); }
    set_error(c, ERROR_ACCESS_DENIED);
    ret_i32(c, 0);
}
HOST_STDCALL(kernel32, CreateProcessA, 40) {  // reached only from the CRT's spawn/system (0xd40a18, 0xd15dc3: Lua io.popen)
    STUB("kernel32!CreateProcessA: fails (no child processes)");
    if (rt_trace) fprintf(stderr, "[mow4mac] CreateProcessA(%s, %s): not supported\n", ARG(0) ? ARG_STR(0) : "", ARG(1) ? ARG_STR(1) : "");
    set_error(c, ERROR_FILE_NOT_FOUND);
    ret_i32(c, 0);
}
HOST_STDCALL(kernel32, GetExitCodeProcess, 8) { STUB("kernel32!GetExitCodeProcess: always 0"); if (ARG(1)) wr32(ARG(1), 0); ret_i32(c, 1); }
HOST_STDCALL(kernel32, CreatePipe, 16) { STUB("kernel32!CreatePipe: fails"); set_error(c, ERROR_NOT_SUPPORTED); ret_i32(c, 0); }
HOST_STDCALL(kernel32, IsWow64Process, 8) { if (ARG(1)) wr32(ARG(1), 0); ret_i32(c, 1); }
HOST_STDCALL(kernel32, DebugBreak, 0) { STUB("kernel32!DebugBreak: ignored"); }
HOST_STDCALL(kernel32, OutputDebugStringA, 4) { if (rt_trace && ARG(0)) fprintf(stderr, "[debug] %s", ARG_STR(0)); }
HOST_STDCALL(kernel32, OutputDebugStringW, 4) {
    char u[4096];
    if (rt_trace && ARG(0) && utf16_to_utf8(ARG(0), u, sizeof u)) fprintf(stderr, "[debug] %s", u);
}
HOST_STDCALL(kernel32, HeapSetInformation, 16) { ret_i32(c, 1); }
HOST_STDCALL(kernel32, HeapQueryInformation, 20) { if (ARG(2)) wr32(ARG(2), 2); if (ARG(4)) wr32(ARG(4), 4); ret_i32(c, 1); }

// ---- exceptions (dispatch and unwinding: seh.c) ----------------------------------------------------------
void seh_raise(CPU *c);
void seh_unwind(CPU *c);
void seh_selftest(CPU *c);
HOST_STDCALL(kernel32, RaiseException, 16) {
    uint32_t code = ARG(0), n = ARG(2), args = ARG(3);
    if (code == 0x406D1388) {  // MS_VC_EXCEPTION: SetThreadName for a debugger; the __except around it just continues
        if (n >= 3 && rd32(args) == 0x1000 && rd32(args + 4) && rd32(args + 8) == 0xffffffffu) {
            char name[64];
            snprintf(name, sizeof name, "mow %s", (const char *)P(rd32(args + 4)));
            pthread_setname_np(name);
        }
        seh_selftest(c);  // MOW4MAC_SEH_TEST=1, once: by now the CRT is initialised
        return;
    }
    c->esp = argp - 4;
    seh_raise(c);  // returns only if a handler continued execution
}
HOST_STDCALL(kernel32, RtlUnwind, 16) { c->esp = argp - 4; seh_unwind(c); }
static uint32_t UEF;
HOST_STDCALL(kernel32, SetUnhandledExceptionFilter, 4) { uint32_t p = UEF; UEF = ARG(0); ret_i32(c, p); }
HOST_STDCALL(kernel32, UnhandledExceptionFilter, 4) {  // the CRT's fatal paths (stack cookie, invalid parameter), then TerminateProcess
    STUB("kernel32!UnhandledExceptionFilter: the game's filter is not run, EXECUTE_HANDLER");
    ret_i32(c, 1);
}

// ---- threads (creation is thread.c) ------------------------------------------------------------------------
int thread_set_priority(CPU *c, uint32_t h, int prio);  // thread.c
HOST_STDCALL(kernel32, SetThreadPriority, 8) { thread_set_priority(c, ARG(0), (int)ARG(1)); ret_i32(c, 1); }
HOST_STDCALL(kernel32, SetThreadAffinityMask, 8) { STUB("kernel32!SetThreadAffinityMask: ignored"); ret_i32(c, 0xffffffffu); }
HOST_STDCALL(kernel32, SwitchToThread, 0) { sched_yield(); ret_i32(c, 1); }
// shortcut: the thread keeps running. The game's only call (0x561be8) is a fallback after its network thread didn't stop
// within 2 s of WSASetEvent; a host thread can't be killed safely mid-guest-code anyway.
HOST_STDCALL(kernel32, TerminateThread, 8) {
    fprintf(stderr, "[mow4mac] TerminateThread(%#x) ignored\n", ARG(0));
    ret_i32(c, 1);
}
void user32_main_jobs(void);  // sdl2_user32.c
HOST_STDCALL(kernel32, Sleep, 4) {
    uint32_t ms = ARG(0);
    user32_main_jobs();
    if (ms == 0xffffffffu) for (;;) pause();  // INFINITE (usleep(ms * 1000) wrapped after ~71.6 min)
    else if (ms) { struct timespec t = {ms / 1000, (long)(ms % 1000) * 1000000}; while (nanosleep(&t, &t)) {} }
    else sched_yield();
    user32_main_jobs();
}
HOST_STDCALL(kernel32, GetTickCount, 0) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    ret_i32(c, (uint32_t)(t.tv_sec * 1000 + t.tv_nsec / 1000000));
}

// ---- files ------------------------------------------------------------------------------------------------
static int file_fd(uint32_t h) { Obj *o = obj_get(h, OK_FILE); return o ? o->fd : -1; }

static uint32_t create_file(CPU *c, const char *host, uint32_t access, uint32_t disp) {
    enum { GENERIC_READ = 0x80000000u, GENERIC_WRITE = 0x40000000u, GENERIC_ALL = 0x10000000u, FILE_WRITE_DATA = 2, FILE_APPEND_DATA = 4 };
    int w = (access & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA)) != 0;
    int r = (access & (GENERIC_READ | GENERIC_ALL | 1)) != 0 || !w;
    int fl = r && w ? O_RDWR : w ? O_WRONLY : O_RDONLY;
    struct stat st;
    int existed = !stat(host, &st);
    switch (disp) {
    case 1: fl |= O_CREAT | O_EXCL; break;   // CREATE_NEW
    case 2: fl |= O_CREAT | O_TRUNC; break;  // CREATE_ALWAYS
    case 3: break;                           // OPEN_EXISTING
    case 4: fl |= O_CREAT; break;            // OPEN_ALWAYS
    case 5: fl |= O_TRUNC; break;            // TRUNCATE_EXISTING
    default: set_error(c, ERROR_INVALID_PARAMETER); return INVALID_HANDLE;
    }
    if (existed && S_ISDIR(st.st_mode)) fl = O_RDONLY;  // FILE_FLAG_BACKUP_SEMANTICS on a directory
    int fd = open(host, fl, 0644);
    if (rt_trace) fprintf(stderr, "[mow4mac] CreateFile(%s, access %#x, disp %u) -> fd %d\n", host, access, disp, fd);
    if (fd < 0) {
        set_error(c, errno == ENOENT && disp != 3 && disp != 5 ? ERROR_PATH_NOT_FOUND : win_error(errno));
        return INVALID_HANDLE;
    }
    uint32_t h = obj_new(OK_FILE);
    if (!h) { close(fd); set_error(c, ERROR_NOT_ENOUGH_MEMORY); return INVALID_HANDLE; }
    obj_get(h, OK_FILE)->fd = fd;
    set_error(c, existed && (disp == 2 || disp == 4) ? ERROR_ALREADY_EXISTS : 0);
    return h;
}
// CreateFileW/A(name, access, share, security, disposition, flags, template)
HOST_STDCALL(kernel32, CreateFileW, 28) {
    char host[4096];
    if (!path_w(ARG(0), host, sizeof host)) return set_error(c, ERROR_PATH_NOT_FOUND), ret_i32(c, INVALID_HANDLE);
    ret_i32(c, create_file(c, host, ARG(1), ARG(4)));
}
HOST_STDCALL(kernel32, CreateFileA, 28) {
    char host[4096];
    if (!path_a(ARG(0), host, sizeof host)) return set_error(c, ERROR_PATH_NOT_FOUND), ret_i32(c, INVALID_HANDLE);
    ret_i32(c, create_file(c, host, ARG(1), ARG(4)));
}
HOST_STDCALL(kernel32, ReadFile, 20) {  // (handle, buffer, bytes, &read, overlapped)
    int fd = file_fd(ARG(0));
    if (ARG(3)) wr32(ARG(3), 0);
    if (fd < 0) return set_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    uint32_t want = ARG(2), got = 0;
    while (got < want) {
        ssize_t n = read(fd, P(ARG(1) + got), want - got);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return set_error(c, win_error(errno)), ret_i32(c, 0);
        if (!n || fd == 0) { got += n; break; }
        got += n;
    }
    if (ARG(3)) wr32(ARG(3), got);
    ret_i32(c, 1);
}
HOST_STDCALL(kernel32, WriteFile, 20) {
    int fd = file_fd(ARG(0));
    if (ARG(3)) wr32(ARG(3), 0);
    if (fd < 0) return set_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    uint32_t want = ARG(2), done = 0;
    while (done < want) {
        ssize_t n = write(fd, P(ARG(1) + done), want - done);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return set_error(c, win_error(errno)), ret_i32(c, 0);
        done += n;
    }
    if (ARG(3)) wr32(ARG(3), done);
    ret_i32(c, 1);
}
HOST_STDCALL(kernel32, SetFilePointer, 16) {  // (handle, low, &high, method) -> new low or INVALID_SET_FILE_POINTER
    int fd = file_fd(ARG(0));
    if (fd < 0) return set_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0xffffffffu);
    int64_t off = ARG(2) ? (int64_t)(((uint64_t)rd32(ARG(2)) << 32) | ARG(1)) : (int64_t)(int32_t)ARG(1);
    off_t r = lseek(fd, off, ARG(3) == 0 ? SEEK_SET : ARG(3) == 1 ? SEEK_CUR : SEEK_END);
    if (r < 0) return set_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0xffffffffu);
    if (ARG(2)) wr32(ARG(2), (uint64_t)r >> 32);
    set_error(c, 0);
    ret_i32(c, (uint32_t)r);
}
HOST_STDCALL(kernel32, SetFilePointerEx, 20) {  // (handle, LARGE_INTEGER distance, &new, method)
    int fd = file_fd(ARG(0));
    if (fd < 0) return set_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    off_t r = lseek(fd, (int64_t)ARG_I64(1), ARG(4) == 0 ? SEEK_SET : ARG(4) == 1 ? SEEK_CUR : SEEK_END);
    if (r < 0) return set_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
    if (ARG(3)) wr64(ARG(3), (uint64_t)r);
    ret_i32(c, 1);
}
HOST_STDCALL(kernel32, GetFileSize, 8) {
    struct stat st;
    int fd = file_fd(ARG(0));
    if (fd < 0 || fstat(fd, &st)) return set_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0xffffffffu);
    if (ARG(1)) wr32(ARG(1), (uint64_t)st.st_size >> 32);
    set_error(c, 0);
    ret_i32(c, (uint32_t)st.st_size);
}
HOST_STDCALL(kernel32, GetFileSizeEx, 8) {
    struct stat st;
    int fd = file_fd(ARG(0));
    if (fd < 0 || fstat(fd, &st)) return set_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    wr64(ARG(1), (uint64_t)st.st_size);
    ret_i32(c, 1);
}
HOST_STDCALL(kernel32, GetFileType, 4) {  // FILE_TYPE_DISK 1, FILE_TYPE_CHAR 2, FILE_TYPE_PIPE 3
    Obj *o = obj_get(ARG(0), OK_FILE);
    if (!o) return set_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    struct stat st;
    if (fstat(o->fd, &st)) return ret_i32(c, 0);
    ret_i32(c, S_ISCHR(st.st_mode) ? 2 : S_ISFIFO(st.st_mode) || S_ISSOCK(st.st_mode) ? 3 : 1);
}
HOST_STDCALL(kernel32, SetEndOfFile, 4) {
    int fd = file_fd(ARG(0));
    off_t pos = fd < 0 ? -1 : lseek(fd, 0, SEEK_CUR);
    ret_i32(c, pos >= 0 && !ftruncate(fd, pos));
}
HOST_STDCALL(kernel32, FlushFileBuffers, 4) { int fd = file_fd(ARG(0)); ret_i32(c, fd >= 0 && (fd <= 2 || !fsync(fd))); }

static uint64_t filetime_ts(struct timespec t) { return ((uint64_t)t.tv_sec + 11644473600u) * 10000000 + t.tv_nsec / 100; }
static int64_t unix_of_filetime(uint64_t ft) { return (int64_t)(ft / 10000000) - 11644473600ll; }

HOST_STDCALL(kernel32, GetFileTime, 16) {  // (handle, &creation, &access, &write)
    struct stat st;
    int fd = file_fd(ARG(0));
    if (fd < 0 || fstat(fd, &st)) return set_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    if (ARG(1)) wr64(ARG(1), filetime_ts(st.st_birthtimespec));
    if (ARG(2)) wr64(ARG(2), filetime_ts(st.st_atimespec));
    if (ARG(3)) wr64(ARG(3), filetime_ts(st.st_mtimespec));
    ret_i32(c, 1);
}
HOST_STDCALL(kernel32, SetFileTime, 16) {  // (handle, &creation, &access, &write): creation can't be set here
    int fd = file_fd(ARG(0));
    if (fd < 0) return set_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    struct timespec t[2] = {{0, UTIME_OMIT}, {0, UTIME_OMIT}};
    for (int i = 0; i < 2; i++) {
        uint64_t ft = ARG(2 + i) ? rd64(ARG(2 + i)) : 0;
        if (ft && ft != ~0ull) t[i].tv_sec = (time_t)unix_of_filetime(ft), t[i].tv_nsec = (long)(ft % 10000000) * 100;
    }
    if (futimens(fd, t)) return set_error(c, win_error(errno)), ret_i32(c, 0);
    ret_i32(c, 1);
}

HOST_STDCALL(kernel32, GetFileAttributesExW, 12) {  // (name, level, WIN32_FILE_ATTRIBUTE_DATA *)
    char host[4096];
    struct stat st;
    if (!path_w(ARG(0), host, sizeof host)) return set_error(c, ERROR_PATH_NOT_FOUND), ret_i32(c, 0);
    if (stat(host, &st)) return set_error(c, win_error(errno)), ret_i32(c, 0);
    uint32_t d = ARG(2);
    wr32(d, S_ISDIR(st.st_mode) ? 0x10 : (st.st_mode & S_IWUSR) ? 0x80 : 0x1);
    wr64(d + 4, filetime_ts(st.st_birthtimespec));
    wr64(d + 12, filetime_ts(st.st_atimespec));
    wr64(d + 20, filetime_ts(st.st_mtimespec));
    wr32(d + 28, (uint64_t)st.st_size >> 32);
    wr32(d + 32, (uint32_t)st.st_size);
    ret_i32(c, 1);
}
HOST_STDCALL(kernel32, SetFileAttributesW, 8) {
    char host[4096];
    struct stat st;
    STUB("kernel32!SetFileAttributesW: attributes ignored");
    if (!path_w(ARG(0), host, sizeof host) || stat(host, &st)) return set_error(c, ERROR_FILE_NOT_FOUND), ret_i32(c, 0);
    ret_i32(c, 1);
}
HOST_STDCALL(kernel32, RemoveDirectoryW, 4) {
    char host[4096];
    if (!path_w(ARG(0), host, sizeof host)) return set_error(c, ERROR_PATH_NOT_FOUND), ret_i32(c, 0);
    if (rmdir(host)) return set_error(c, win_error(errno)), ret_i32(c, 0);
    ret_i32(c, 1);
}
HOST_STDCALL(kernel32, CopyFileExW, 24) {  // (from, to, progress, data, &cancel, flags); COPY_FILE_FAIL_IF_EXISTS = 1
    char a[4096], b[4096];
    if (!path_w(ARG(0), a, sizeof a) || !path_w(ARG(1), b, sizeof b)) return set_error(c, ERROR_PATH_NOT_FOUND), ret_i32(c, 0);
    int in = open(a, O_RDONLY);
    if (in < 0) return set_error(c, win_error(errno)), ret_i32(c, 0);
    int out = open(b, O_WRONLY | O_CREAT | O_TRUNC | ((ARG(5) & 1) ? O_EXCL : 0), 0644);
    if (out < 0) { close(in); return set_error(c, win_error(errno)), ret_i32(c, 0); }
    char buf[65536];
    ssize_t n;
    while ((n = read(in, buf, sizeof buf)) > 0) if (write(out, buf, n) != n) { n = -1; break; }
    close(in), close(out);
    ret_i32(c, n == 0);
}
HOST_STDCALL(kernel32, GetTempPathW, 8) {  // (size, buffer)
    char win[4096];
    const char *t = getenv("TMPDIR");
    if (!win_path(t && *t ? t : "/tmp", win, sizeof win - 1)) strcpy(win, "Z:\\tmp");
    size_t l = strlen(win);
    if (win[l - 1] != '\\') strcat(win, "\\");
    ret_i32(c, put_w(win, ARG(1), ARG(0)));
}
HOST_STDCALL(kernel32, GetTempFileNameW, 16) {  // (path, prefix, unique, out[MAX_PATH])
    char dir[2048], pre[64] = "", name[2200];
    if (!utf16_to_utf8(ARG(0), dir, sizeof dir)) return ret_i32(c, 0);
    if (ARG(1)) utf16_to_utf8(ARG(1), pre, sizeof pre);
    pre[3] = 0;
    uint32_t u = ARG(2) ? ARG(2) : ((uint32_t)getpid() ^ (uint32_t)time(NULL)) & 0xffff;
    size_t l = strlen(dir);
    snprintf(name, sizeof name, "%s%s%s%04X.tmp", dir, l && dir[l - 1] != '\\' ? "\\" : "", pre, u & 0xffff);
    if (!ARG(2)) {  // create it, as Windows does
        char host[4096];
        if (host_path(name, host, sizeof host)) close(open(host, O_WRONLY | O_CREAT, 0644));
    }
    put_w(name, ARG(3), 260);
    ret_i32(c, u);
}
// GetFullPathName: relative paths join the working directory; slashes become backslashes.
static void full_path(const char *in, char *out, size_t n) {
    char cwd[4096], win[4096];
    int abs = (in[0] && in[1] == ':') || in[0] == '\\' || in[0] == '/';
    if (abs) snprintf(out, n, "%s", in);
    else {
        if (!getcwd(cwd, sizeof cwd) || !win_path(cwd, win, sizeof win)) strcpy(win, "Z:");
        snprintf(out, n, "%s\\%s", win, in);
    }
    for (char *p = out; *p; p++) if (*p == '/') *p = '\\';
    if (out[0] == '\\' && out[1] != '\\') { memmove(out + 2, out, strlen(out) + 1); out[0] = 'Z', out[1] = ':'; }
}
HOST_STDCALL(kernel32, GetFullPathNameW, 16) {  // (name, size, buffer, &file part)
    char in[4096], out[8192];
    if (!utf16_to_utf8(ARG(0), in, sizeof in)) return ret_i32(c, 0);
    full_path(in, out, sizeof out);
    uint32_t r = put_w(out, ARG(2), ARG(1));
    if (ARG(3) && r < ARG(1)) {
        uint32_t last = 0;
        for (uint32_t i = 0; i < r; i++) if (rd16(ARG(2) + 2 * i) == '\\') last = i + 1;
        wr32(ARG(3), ARG(2) + 2 * last);
    }
    ret_i32(c, r);
}
HOST_STDCALL(kernel32, GetFullPathNameA, 16) {
    char out[8192];
    full_path(ARG_STR(0), out, sizeof out);
    uint32_t l = strlen(out);
    if (l >= ARG(1)) return ret_i32(c, l + 1);
    strcpy((char *)P(ARG(2)), out);
    if (ARG(3)) { char *s = strrchr(out, '\\'); wr32(ARG(3), ARG(2) + (s ? (uint32_t)(s - out) + 1 : 0)); }
    ret_i32(c, l);
}

// File mappings: a view is a guest heap copy of the file's bytes. A FILE_MAP_WRITE view is written back to the file
// at UnmapViewOfFile: the game creates files that way (its mapped-file writer at 0x71d600: CREATE_ALWAYS,
// PAGE_READWRITE, FILE_MAP_WRITE; used from 0x5d60b0, 0x5d61b1, 0x634060). shortcut: two views of one file don't
// see each other's writes, and nothing reaches the file before the unmap (the exe imports no FlushViewOfFile).
HOST_STDCALL(kernel32, CreateFileMappingW, 24) {  // (file, security, protect, size high, size low, name)
    Obj *f = obj_get(ARG(0), OK_FILE);
    if (!f) return set_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    struct stat st;
    fstat(f->fd, &st);
    uint32_t h = obj_new(OK_MAPPING);
    if (!h) return set_error(c, 8), ret_i32(c, 0);  // before the dup, so no fd leaks
    Obj *m = obj_get(h, OK_MAPPING);
    m->fd = dup(f->fd);
    m->size = (ARG(3) || ARG(4)) ? ((uint64_t)ARG(3) << 32 | ARG(4)) : (uint64_t)st.st_size;
    set_error(c, 0);
    ret_i32(c, h);
}
enum { MAX_WVIEWS = 64 };
typedef struct { uint32_t addr; int fd; uint32_t n; uint64_t off; } WView;
static WView WVIEWS[MAX_WVIEWS];
static uint32_t map_view(CPU *c, uint32_t h, uint32_t access, uint64_t off, uint32_t n) {
    Obj *m = obj_get(h, OK_MAPPING);
    if (!m) return set_error(c, ERROR_INVALID_HANDLE), 0;
    if (!n) n = (uint32_t)(m->size - off);
    uint32_t v = heap_calloc(1, n ? n : 1);
    if (!v) return set_error(c, ERROR_NOT_ENOUGH_MEMORY), 0;
    ssize_t r = pread(m->fd, P(v), n, (off_t)off);
    (void)r;
    if (access & 2) {  // FILE_MAP_WRITE (FILE_MAP_ALL_ACCESS includes it; FILE_MAP_COPY is 1)
        pthread_mutex_lock(&OBJS_LOCK);
        int i = 0;
        while (i < MAX_WVIEWS && WVIEWS[i].addr) i++;
        if (i == MAX_WVIEWS) { fprintf(stderr, "[mow4mac] too many writable file views\n"); exit(2); }
        WVIEWS[i] = (WView){v, dup(m->fd), n, off};  // own fd: the game closes the mapping and file handles after the unmap
        pthread_mutex_unlock(&OBJS_LOCK);
    }
    return v;
}
HOST_STDCALL(kernel32, MapViewOfFile, 20) { ret_i32(c, map_view(c, ARG(0), ARG(1), (uint64_t)ARG(2) << 32 | ARG(3), ARG(4))); }
HOST_STDCALL(kernel32, MapViewOfFileEx, 24) { ret_i32(c, map_view(c, ARG(0), ARG(1), (uint64_t)ARG(2) << 32 | ARG(3), ARG(4))); }
HOST_STDCALL(kernel32, UnmapViewOfFile, 4) {
    uint32_t v = ARG(0);
    pthread_mutex_lock(&OBJS_LOCK);
    for (int i = 0; i < MAX_WVIEWS; i++)
        if (WVIEWS[i].addr == v) {
            if (pwrite(WVIEWS[i].fd, P(v), WVIEWS[i].n, (off_t)WVIEWS[i].off) != (ssize_t)WVIEWS[i].n)
                fprintf(stderr, "[mow4mac] UnmapViewOfFile: write-back of %u bytes failed: %s\n", WVIEWS[i].n, strerror(errno));
            else fprintf(stderr, "[mow4mac] UnmapViewOfFile: %u bytes written back to the file\n", WVIEWS[i].n);
            close(WVIEWS[i].fd);
            WVIEWS[i].addr = 0;
        }
    pthread_mutex_unlock(&OBJS_LOCK);
    heap_free(v);
    ret_i32(c, 1);
}

// ---- memory -----------------------------------------------------------------------------------------------
HOST_STDCALL(kernel32, VirtualQuery, 12) {  // (address, MEMORY_BASIC_INFORMATION *, length) -> bytes written
    uint32_t a = ARG(0) & ~0xfffu, m = ARG(1);
    int image = a >= EXE_BASE && a < EXE_BASE + EXE_SIZE;
    wr32(m, a);
    wr32(m + 4, image ? EXE_BASE : a);
    wr32(m + 8, image ? 0x80 : 4);  // PAGE_EXECUTE_WRITECOPY / PAGE_READWRITE
    wr32(m + 12, 0x1000);
    wr32(m + 16, 0x1000);           // MEM_COMMIT
    wr32(m + 20, image ? 0x20 : 4); // PAGE_EXECUTE_READ / PAGE_READWRITE
    wr32(m + 24, image ? 0x1000000 : 0x20000);  // MEM_IMAGE / MEM_PRIVATE
    ret_i32(c, 28);
}
HOST_STDCALL(kernel32, GlobalAlloc, 8) {  // (flags, bytes); GMEM_ZEROINIT 0x40. Handles are the pointers.
    uint32_t p = (ARG(0) & 0x40) ? heap_calloc(1, ARG(1) ? ARG(1) : 1) : heap_alloc(ARG(1));
    ret_i32(c, p);
}
HOST_STDCALL(kernel32, GlobalLock, 4) { ret_i32(c, ARG(0)); }
HOST_STDCALL(kernel32, GlobalUnlock, 4) { set_error(c, 0); ret_i32(c, 0); }

// ---- time ------------------------------------------------------------------------------------------------
static void systime_from_tm(uint32_t st, const struct tm *t, int ms) {
    wr16(st, t->tm_year + 1900), wr16(st + 2, t->tm_mon + 1), wr16(st + 4, t->tm_wday), wr16(st + 6, t->tm_mday);
    wr16(st + 8, t->tm_hour), wr16(st + 10, t->tm_min), wr16(st + 12, t->tm_sec), wr16(st + 14, ms);
}
static void tm_from_systime(uint32_t st, struct tm *t) {
    memset(t, 0, sizeof *t);
    t->tm_year = rd16(st) - 1900, t->tm_mon = rd16(st + 2) - 1, t->tm_mday = rd16(st + 6);
    t->tm_hour = rd16(st + 8), t->tm_min = rd16(st + 10), t->tm_sec = rd16(st + 12);
}
HOST_STDCALL(kernel32, SystemTimeToFileTime, 8) {
    struct tm t;
    tm_from_systime(ARG(0), &t);
    time_t s = timegm(&t);
    wr64(ARG(1), ((uint64_t)s + 11644473600u) * 10000000 + (uint64_t)rd16(ARG(0) + 14) * 10000);
    ret_i32(c, 1);
}
HOST_STDCALL(kernel32, FileTimeToLocalFileTime, 8) {
    uint64_t ft = rd64(ARG(0));
    time_t s = (time_t)unix_of_filetime(ft);
    struct tm lt;
    localtime_r(&s, &lt);
    wr64(ARG(1), ft + (int64_t)lt.tm_gmtoff * 10000000);
    ret_i32(c, 1);
}
HOST_STDCALL(kernel32, CompareFileTime, 8) {
    uint64_t a = rd64(ARG(0)), b = rd64(ARG(1));
    ret_i32(c, a < b ? 0xffffffffu : a > b);
}
HOST_STDCALL(kernel32, DosDateTimeToFileTime, 12) {  // (date, time, &filetime)
    uint32_t d = ARG(0) & 0xffff, t = ARG(1) & 0xffff;
    struct tm tm = {.tm_year = (int)(d >> 9) + 80, .tm_mon = (int)((d >> 5) & 15) - 1, .tm_mday = (int)(d & 31),
                    .tm_hour = (int)(t >> 11), .tm_min = (int)((t >> 5) & 63), .tm_sec = (int)(t & 31) * 2};
    wr64(ARG(2), ((uint64_t)timegm(&tm) + 11644473600u) * 10000000);
    ret_i32(c, 1);
}
HOST_STDCALL(kernel32, GetTimeZoneInformation, 4) {  // TIME_ZONE_INFORMATION (172 bytes); TIME_ZONE_ID_UNKNOWN
    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);
    memset(P(ARG(0)), 0, 172);
    wr32(ARG(0), (uint32_t)(int32_t)(-lt.tm_gmtoff / 60));
    utf8_to_utf16(lt.tm_zone ? lt.tm_zone : "UTC", ARG(0) + 4, 32);
    ret_i32(c, 0);
}
// GetDateFormatW/GetTimeFormatW(lcid, flags, SYSTEMTIME or NULL, format or NULL, buffer, size): the
// format pictures yyyy/yy/MM/M/dd/d/HH/H/hh/h/mm/m/ss/s/tt; NULL formats give "MM/dd/yyyy" and "HH:mm:ss".
static uint32_t format_time(CPU *c, uint32_t argp, int is_date) {
    struct tm t;
    if (ARG(2)) tm_from_systime(ARG(2), &t);
    else { time_t now = time(NULL); localtime_r(&now, &t); }
    char fmt[256], out[512];
    if (!ARG(3) || !utf16_to_utf8(ARG(3), fmt, sizeof fmt)) strcpy(fmt, is_date ? "MM/dd/yyyy" : "HH:mm:ss");
    size_t o = 0;
    for (const char *p = fmt; *p && o < sizeof out - 8;) {
        int n = 1;
        while (p[n] == p[0]) n++;
        int v = -1, w = n >= 2 ? 2 : 1;
        switch (p[0]) {
        case 'y': o += snprintf(out + o, sizeof out - o, n >= 4 ? "%04d" : "%02d", n >= 4 ? t.tm_year + 1900 : t.tm_year % 100); break;
        case 'M': v = t.tm_mon + 1; break;
        case 'd': v = t.tm_mday; break;
        case 'H': v = t.tm_hour; break;
        case 'h': v = t.tm_hour % 12 ? t.tm_hour % 12 : 12; break;
        case 'm': v = t.tm_min; break;
        case 's': v = t.tm_sec; break;
        case 't': o += snprintf(out + o, sizeof out - o, "%.*s", n >= 2 ? 2 : 1, t.tm_hour < 12 ? "AM" : "PM"); break;
        case '\'': { const char *q = strchr(p + 1, '\''); size_t l = q ? (size_t)(q - p - 1) : strlen(p + 1);
                     o += snprintf(out + o, sizeof out - o, "%.*s", (int)l, p + 1); n = q ? (int)(q - p) + 1 : (int)l + 1; break; }
        default: for (int k = 0; k < n; k++) out[o++] = p[0];
        }
        if (v >= 0) o += snprintf(out + o, sizeof out - o, w == 2 ? "%02d" : "%d", v);
        p += n;
    }
    out[o] = 0;
    uint32_t need = (uint32_t)strlen(out) + 1;
    if (!ARG(5)) return need;
    uint32_t r = utf8_to_utf16(out, ARG(4), ARG(5));
    if (r >= ARG(5)) return set_error(c, ERROR_INSUFFICIENT_BUFFER), 0;
    return r + 1;
}
HOST_STDCALL(kernel32, GetDateFormatW, 24) { ret_i32(c, format_time(c, argp, 1)); }
HOST_STDCALL(kernel32, GetTimeFormatW, 24) { ret_i32(c, format_time(c, argp, 0)); }

// ---- locale and code pages: en-US, ANSI code page 1252 --------------------------------------------------
HOST_STDCALL(kernel32, GetACP, 0) { ret_i32(c, 1252); }
HOST_STDCALL(kernel32, GetOEMCP, 0) { ret_i32(c, 437); }
HOST_STDCALL(kernel32, GetUserDefaultLCID, 0) { ret_i32(c, 0x409); }
HOST_STDCALL(kernel32, IsValidLocale, 8) { ret_i32(c, 1); }
HOST_STDCALL(kernel32, IsValidCodePage, 4) { uint32_t p = ARG(0); ret_i32(c, p == 1252 || p == 437 || p == 65001 || p == 20127 || p == 28591); }
HOST_STDCALL(kernel32, IsDBCSLeadByteEx, 8) { ret_i32(c, 0); }
static uint32_t cp_of(uint32_t cp) { return cp == 0 ? 1252 : cp == 1 ? 437 : cp == 3 ? 1252 : cp; }  // CP_ACP, CP_OEMCP, CP_THREAD_ACP
HOST_STDCALL(kernel32, GetCPInfo, 8) {  // CPINFO: MaxCharSize, DefaultChar[2], LeadByte[12]
    uint32_t cp = cp_of(ARG(0)), i = ARG(1);
    memset(P(i), 0, 20);
    wr32(i, cp == 65001 ? 4 : 1);
    wr8(i + 4, '?');
    ret_i32(c, 1);
}
HOST_STDCALL(kernel32, GetCPInfoExW, 12) {  // CPINFOEXW: CPINFO, UnicodeDefaultChar, CodePage, CodePageName[260]
    uint32_t cp = cp_of(ARG(0)), i = ARG(2);
    memset(P(i), 0, 544);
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
static uint32_t locale_info(CPU *c, uint32_t type, uint32_t buf, uint32_t n, int wide) {
    const char *s = locale_str(type);
    if (type & 0x20000000) {  // LOCALE_RETURN_NUMBER: a DWORD in the buffer (2 wchars)
        if (n < (wide ? 2u : 4u)) return n ? (set_error(c, ERROR_INSUFFICIENT_BUFFER), 0) : (wide ? 2 : 4);
        wr32(buf, (uint32_t)strtoul(s, NULL, 10));
        return wide ? 2 : 4;
    }
    uint32_t need = (uint32_t)strlen(s) + 1;
    if (!n) return need;
    if (n < need) return set_error(c, ERROR_INSUFFICIENT_BUFFER), 0;
    if (wide) utf8_to_utf16(s, buf, n); else strcpy((char *)P(buf), s);
    return need;
}
HOST_STDCALL(kernel32, GetLocaleInfoW, 16) { ret_i32(c, locale_info(c, ARG(1), ARG(2), ARG(3), 1)); }
HOST_STDCALL(kernel32, GetLocaleInfoA, 16) { ret_i32(c, locale_info(c, ARG(1), ARG(2), ARG(3), 0)); }
HOST_STDCALL(kernel32, EnumSystemLocalesW, 8) {  // (callback(locale string) -> BOOL, flags): just "00000409"
    uint32_t s = heap_alloc(18);
    utf8_to_utf16("00000409", s, 9);
    call_guest(c, ARG(0), 1, &s);
    heap_free(s);
    ret_i32(c, 1);
}
HOST_STDCALL(kernel32, GetStringTypeW, 16) {  // (info type, src, count or -1, char type out[])
    uint32_t src = ARG(1), out = ARG(3);
    int32_t n = (int32_t)ARG(2);
    if (n < 0) n = (int32_t)wlen(src) + 1;
    for (int32_t i = 0; i < n; i++) {
        wint_t ch = rd16(src + 2 * i);
        uint16_t t = 0;
        if (ARG(0) == 1) {  // CT_CTYPE1
            if (iswupper(ch)) t |= 0x1;
            if (iswlower(ch)) t |= 0x2;
            if (iswdigit(ch)) t |= 0x4;
            if (iswspace(ch)) t |= 0x8;
            if (iswpunct(ch)) t |= 0x10;
            if (iswcntrl(ch)) t |= 0x20;
            if (ch == ' ' || ch == '\t') t |= 0x40;
            if (iswxdigit(ch)) t |= 0x80;
            if (iswalpha(ch)) t |= 0x100;
            if (ch || i < n - 1) t |= 0x200;  // C1_DEFINED
        } else if (ARG(0) == 2) t = iswdigit(ch) ? 3 : iswalpha(ch) ? 1 : 0;  // CT_CTYPE2: rough
        wr16(out + 2 * i, t);
    }
    ret_i32(c, 1);
}
HOST_STDCALL(kernel32, LCMapStringW, 24) {  // (lcid, flags, src, count or -1, dst, dst count)
    enum { LCMAP_LOWERCASE = 0x100, LCMAP_UPPERCASE = 0x200, LCMAP_SORTKEY = 0x400 };
    uint32_t fl = ARG(1), src = ARG(2), dst = ARG(4), dn = ARG(5);
    int32_t n = (int32_t)ARG(3);
    if (n < 0) n = (int32_t)wlen(src) + 1;
    if (fl & LCMAP_SORTKEY) {  // bytes: the upper-cased string, big-endian, then a 0
        uint32_t need = 2 * (uint32_t)n + 1;
        if (!dn) return ret_i32(c, need);
        if (dn < need) return set_error(c, ERROR_INSUFFICIENT_BUFFER), ret_i32(c, 0);
        for (int32_t i = 0; i < n; i++) { uint16_t ch = towupper(rd16(src + 2 * i)); wr8(dst + 2 * i, ch >> 8); wr8(dst + 2 * i + 1, ch); }
        wr8(dst + 2 * n, 0);
        return ret_i32(c, need);
    }
    if (!dn) return ret_i32(c, n);
    if ((int32_t)dn < n) return set_error(c, ERROR_INSUFFICIENT_BUFFER), ret_i32(c, 0);
    for (int32_t i = 0; i < n; i++) {
        uint16_t ch = rd16(src + 2 * i);
        wr16(dst + 2 * i, fl & LCMAP_LOWERCASE ? towlower(ch) : fl & LCMAP_UPPERCASE ? towupper(ch) : ch);
    }
    ret_i32(c, n);
}
HOST_STDCALL(kernel32, CompareStringW, 24) {  // (lcid, flags, s1, n1, s2, n2) -> CSTR_LESS_THAN 1 / EQUAL 2 / GREATER 3
    uint32_t a = ARG(2), b = ARG(4);
    int32_t na = (int32_t)ARG(3), nb = (int32_t)ARG(5);
    if (na < 0) na = (int32_t)wlen(a);
    if (nb < 0) nb = (int32_t)wlen(b);
    int ic = ARG(1) & 1;  // NORM_IGNORECASE
    for (int32_t i = 0; i < na && i < nb; i++) {
        uint16_t x = rd16(a + 2 * i), y = rd16(b + 2 * i);
        if (ic) x = towlower(x), y = towlower(y);
        if (x != y) return ret_i32(c, x < y ? 1 : 3);
    }
    ret_i32(c, na < nb ? 1 : na > nb ? 3 : 2);
}
// WideCharToMultiByte(cp, flags, src, count or -1, dst, dst size, default char, &used default)
HOST_STDCALL(kernel32, WideCharToMultiByte, 32) {
    uint32_t cp = cp_of(ARG(0)), src = ARG(2), dst = ARG(4), dn = ARG(5);
    int32_t n = (int32_t)ARG(3);
    if (n < 0) n = (int32_t)wlen(src) + 1;
    char def = ARG(6) ? *(const char *)P(ARG(6)) : '?';
    int used = 0;
    uint32_t o = 0;
    for (int32_t i = 0; i < n; i++) {
        uint32_t ch = rd16(src + 2 * i);
        char tmp[4];
        int k;
        if (cp == 65001) {
            if (ch >= 0xD800 && ch < 0xDC00 && i + 1 < n) {
                uint32_t lo = rd16(src + 2 * (i + 1));
                if (lo >= 0xDC00 && lo < 0xE000) ch = 0x10000 + ((ch - 0xD800) << 10) + (lo - 0xDC00), i++;
            }
            if (ch < 0x80) tmp[0] = ch, k = 1;
            else if (ch < 0x800) tmp[0] = 0xC0 | ch >> 6, tmp[1] = 0x80 | (ch & 63), k = 2;
            else if (ch < 0x10000) tmp[0] = 0xE0 | ch >> 12, tmp[1] = 0x80 | ((ch >> 6) & 63), tmp[2] = 0x80 | (ch & 63), k = 3;
            else tmp[0] = 0xF0 | ch >> 18, tmp[1] = 0x80 | ((ch >> 12) & 63), tmp[2] = 0x80 | ((ch >> 6) & 63), tmp[3] = 0x80 | (ch & 63), k = 4;
        } else {
            k = 1;
            if (ch < 256) tmp[0] = (char)ch; else tmp[0] = def, used = 1;
        }
        if (dn) {
            if (o + k > dn) return set_error(c, ERROR_INSUFFICIENT_BUFFER), ret_i32(c, 0);
            memcpy(P(dst + o), tmp, k);
        }
        o += k;
    }
    if (ARG(7)) wr32(ARG(7), used);
    ret_i32(c, o);
}

// ---- messages ---------------------------------------------------------------------------------------------
// FormatMessageA/W(flags, source, id, language, buffer, size, args): system messages only, as "Error <id>".
static uint32_t format_message(CPU *c, uint32_t argp, int wide) {
    enum { ALLOCATE_BUFFER = 0x100 };
    char s[64];
    snprintf(s, sizeof s, "Error %u\r\n", ARG(2));
    uint32_t len = (uint32_t)strlen(s), buf = ARG(4);
    if (ARG(0) & ALLOCATE_BUFFER) {
        uint32_t b = heap_alloc((len + 1) * (wide ? 2 : 1));
        wr32(buf, b);
        buf = b;
    } else if (ARG(5) <= len) return set_error(c, ERROR_INSUFFICIENT_BUFFER), 0;
    if (wide) utf8_to_utf16(s, buf, len + 1); else strcpy((char *)P(buf), s);
    return len;
}
HOST_STDCALL(kernel32, FormatMessageW, 28) { STUB("kernel32!FormatMessageW: no message text, \"Error <id>\""); ret_i32(c, format_message(c, argp, 1)); }
HOST_STDCALL(kernel32, FormatMessageA, 28) { STUB("kernel32!FormatMessageA: no message text, \"Error <id>\""); ret_i32(c, format_message(c, argp, 0)); }

// ---- for ICU 56 ----------------------------------------------------------------------------------------------
HOST_STDCALL(kernel32, GetThreadLocale, 0) { ret_i32(c, 0x409); }
HOST_STDCALL(kernel32, GetUserGeoID, 4) { ret_i32(c, 244); }  // GEOID of the United States
HOST_STDCALL(kernel32, GetGeoInfoW, 20) { STUB("kernel32!GetGeoInfoW: fails"); set_error(c, ERROR_INVALID_PARAMETER); ret_i32(c, 0); }
HOST_STDCALL(kernel32, CreateEventA, 16) {
    uint32_t h = obj_new(OK_EVENT);
    if (!h) return set_error(c, 8), ret_i32(c, 0);  // ERROR_NOT_ENOUGH_MEMORY: the object table is full
    Obj *o = obj_get(h, OK_EVENT);
    o->manual = ARG(1) != 0, o->signaled = ARG(2) != 0;
    set_error(c, 0);
    ret_i32(c, h);
}
HOST_STDCALL(kernel32, CreateFileMappingA, 24) {
    Obj *f = obj_get(ARG(0), OK_FILE);
    if (!f) return set_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    struct stat st;
    fstat(f->fd, &st);
    uint32_t h = obj_new(OK_MAPPING);
    if (!h) return set_error(c, 8), ret_i32(c, 0);  // before the dup, so no fd leaks
    Obj *m = obj_get(h, OK_MAPPING);
    m->fd = dup(f->fd);
    m->size = (ARG(3) || ARG(4)) ? ((uint64_t)ARG(3) << 32 | ARG(4)) : (uint64_t)st.st_size;
    set_error(c, 0);
    ret_i32(c, h);
}
// GetNumberFormatW/GetCurrencyFormatW(lcid, flags, value string, format, buffer, size): the value as given.
static uint32_t copy_number(CPU *c, uint32_t argp) {
    uint32_t n = wlen(ARG(2)) + 1;
    if (!ARG(5)) return n;
    if (ARG(5) < n) return set_error(c, ERROR_INSUFFICIENT_BUFFER), 0;
    memcpy(P(ARG(4)), P(ARG(2)), 2 * n);
    return n;
}
HOST_STDCALL(kernel32, GetNumberFormatW, 24) { STUB("kernel32!GetNumberFormatW: the value unformatted"); ret_i32(c, copy_number(c, argp)); }
HOST_STDCALL(kernel32, GetCurrencyFormatW, 24) { STUB("kernel32!GetCurrencyFormatW: the value unformatted"); ret_i32(c, copy_number(c, argp)); }

// ---- ADVAPI32: an empty registry -------------------------------------------------------------------------------
// The exe's only reader (0xc41c04/0xc42514, win_iconv's charset table) asks HKCR "MIME\Database\Charset\<name>" for
// charsets missing from its built-in list; ICU asks for time zone data and falls back to its own.
HOST_STDCALL(advapi32, RegOpenKeyExA, 20) {  // (key, subkey, options, access, &result)
    char k[300];
    snprintf(k, sizeof k, "RegOpenKeyExA(%#x, %.200s)", ARG(0), ARG(1) ? ARG_STR(1) : "");
    if (rt_once(k)) fprintf(stderr, "[mow4mac] stub called (logged once per key): advapi32!%s: empty registry, not found (from %#x)\n", k, rd32(argp - 4));
    if (ARG(4)) wr32(ARG(4), 0);
    ret_i32(c, ERROR_FILE_NOT_FOUND);
}
HOST_STDCALL(advapi32, RegQueryValueExA, 24) { STUB("advapi32!RegQueryValueExA: empty registry, not found"); ret_i32(c, ERROR_FILE_NOT_FOUND); }
HOST_STDCALL(advapi32, RegEnumKeyExA, 32) { STUB("advapi32!RegEnumKeyExA: empty registry, no keys"); ret_i32(c, 259); }  // ERROR_NO_MORE_ITEMS
HOST_STDCALL(advapi32, RegCloseKey, 4) { ret_i32(c, 0); }
HOST_STDCALL(advapi32, InitializeSecurityDescriptor, 8) { STUB("advapi32!InitializeSecurityDescriptor: ignored"); ret_i32(c, 1); }
HOST_STDCALL(advapi32, SetSecurityDescriptorDacl, 16) { STUB("advapi32!SetSecurityDescriptorDacl: ignored"); ret_i32(c, 1); }
