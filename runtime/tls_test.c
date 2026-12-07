// Self-test for the exe's TLS callbacks (TODO 7, runtime/proc.c rt_tls_callbacks; kernel32_thread.c runs them for
// CreateThread threads) on the game's own lifted code, linked like the launcher with this main:
//   MAIN=runtime/tls_test.c OUT=build/tls_test sh tools/build_launcher.sh && build/tls_test
// mimalloc (mi_tls_attach / mi_tls_detach): a new thread gets its own heap (theap) on its first allocation, and
// DLL_THREAD_DETACH ends it (_mi_thread_done: the subprocess's live thread count goes back down). The CRT's thread_local
// destructors (__tlregdtor's list, run by __dyn_tls_dtor at DLL_THREAD_DETACH) run on the ending thread.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "host.h"
#include "proc.h"
#include "rt.h"

#define EXE_BASE 0x140000000ull
// as64.exe AS64 1.2.15 (build/syms.tsv)
#define THEAP_DEFAULT 0x140efb2b0ull  // _mi_theap_default(): the calling thread's default theap
#define THEAP_EMPTY 0x1411682c0ull    // _mi_theap_empty
#define THEAP_ZALLOC 0x140efbfb0ull   // mi_theap_zalloc(theap, size)
#define MI_FREE 0x140efb6e0ull        // mi_free(p)
#define SUBPROC_THREADS (0x1420ec100ull + 0x560)  // mi_process_subproc_main.thread_count (mi_tld_free: lock dec [rax+0x560])
#define TLREGDTOR 0x140fb04d0ull      // __tlregdtor(func): a thread_local destructor of the calling thread

void crt_init(int argc, char **argv, const char *exe_path);
uint64_t crt_alias(const char *dll, const char *name);

static CPU C;
static int fails;
#define CHECK(name, got, want)                                                                                         \
    do {                                                                                                               \
        uint64_t g_ = (uint64_t)(got), w_ = (uint64_t)(want);                                                          \
        if (g_ != w_) printf("FAIL %-60s got %#llx want %#llx\n", name, (unsigned long long)g_, (unsigned long long)w_); \
        else printf("ok   %s\n", name);                                                                                \
        fails += g_ != w_;                                                                                             \
    } while (0)
#define N(...) sizeof((uint64_t[]){__VA_ARGS__}) / 8, (uint64_t[]){__VA_ARGS__}
#define G(c, fn, ...) call_guest(c, fn, N(__VA_ARGS__))
static uint64_t K(CPU *c, const char *fn, int n, const uint64_t *a) { return call_guest(c, rt_thunk("kernel32.dll", fn), n, a); }

static uint64_t T_EMPTY, T_HEAP, T_COUNT, T_TID, T_REG, DTOR_TID;
static int DTORS;
HOST(tls_test, dtor) { DTORS++, DTOR_TID = K(c, "GetCurrentThreadId", 0, NULL); }
HOST(tls_test, start) {  // DWORD start(void *): on the new thread
    T_TID = K(c, "GetCurrentThreadId", 0, NULL);
    T_EMPTY = G(c, THEAP_DEFAULT, 0);
    uint64_t p = G(c, THEAP_ZALLOC, T_EMPTY, 64);
    T_HEAP = G(c, THEAP_DEFAULT, 0), T_COUNT = rd64(SUBPROC_THREADS);
    G(c, MI_FREE, p);
    T_REG = G(c, TLREGDTOR, rt_thunk("tls_test.dll", "dtor"));
    ret_i32(c, 7);
}

int main(int argc, char **argv) {
    const char *dir = getenv("AS64_DIR");
    char path[4096];
    snprintf(path, sizeof path, "%s/as64.exe", dir && *dir ? dir : "game");
    rt_init();
    rt_map_pe(path, EXE_BASE);
    rt_process_init(EXE_BASE);
    rt_thread_init(&C);
    rt_import_alias = crt_alias;
    rt_bind_imports(EXE_BASE);
    crt_init(argc, argv, path);
    rt_tls_callbacks(&C, 1);  // DLL_PROCESS_ATTACH, as main.c before the entry point

    uint64_t p = G(&C, THEAP_ZALLOC, G(&C, THEAP_DEFAULT, 0), 64);
    uint64_t main_heap = G(&C, THEAP_DEFAULT, 0), n0 = rd64(SUBPROC_THREADS);
    G(&C, MI_FREE, p);
    CHECK("main thread: mimalloc theap after an allocation", p && main_heap && main_heap != THEAP_EMPTY && n0 >= 1, 1);

    uint32_t tid = 0, code = 0;
    uint64_t h = K(&C, "CreateThread", N(0, 0, rt_thunk("tls_test.dll", "start"), 0, 0, (uint64_t)(uintptr_t)&tid));
    CHECK("CreateThread, wait, exit code", h && (uint32_t)K(&C, "WaitForSingleObject", N(h, 0xffffffffu)) == 0 &&
          K(&C, "GetExitCodeThread", N(h, (uint64_t)(uintptr_t)&code)) && code == 7, 1);
    // Win32 TLS model (MI_THEAP_INITASNULL): the thread's TlsAlloc slot is NULL until its first allocation
    CHECK("new thread: no theap before its first allocation (THREAD_ATTACH leaves it lazy, as mimalloc)", T_EMPTY, 0);
    CHECK("  its own theap after one (not the main thread's)", T_HEAP != THEAP_EMPTY && T_HEAP != main_heap && T_HEAP != 0, 1);
    CHECK("  mimalloc counts it: live threads + 1", T_COUNT, n0 + 1);
    CHECK("THREAD_DETACH: mi_tls_detach -> _mi_thread_done: live threads back", rd64(SUBPROC_THREADS), n0);
    CHECK("__tlregdtor -> 0; __dyn_tls_dtor ran the thread_local destructor once, on that thread",
          T_REG == 0 && DTORS == 1 && DTOR_TID == T_TID && T_TID == tid, 1);
    CHECK("  main thread's theap unchanged", G(&C, THEAP_DEFAULT, 0), main_heap);
    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails != 0;
}
