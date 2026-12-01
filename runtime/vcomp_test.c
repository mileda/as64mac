// Self-test for the recompiled vcomp140.dll (MSVC OpenMP, TODO 62), loaded the way LoadLibrary does (lazy_dll.c):
//   MAIN=runtime/vcomp_test.c OUT=build/vcomp_test sh tools/build_launcher.sh && build/vcomp_test
// DllMain, omp_* queries, locks, wtime, and a parallel region (_vcomp_fork) whose threads each atomically add 1.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "host.h"
#include "proc.h"
#include "rt.h"

#define EXE_BASE 0x140000000ull
#define P64(p) ((uint64_t)(uintptr_t)(p))
void crt_init(int argc, char **argv, const char *exe_path);
uint64_t crt_alias(const char *dll, const char *name);
void lazy_dll_init(const char *game_dir);
void lazy_dll_detach(CPU *c);

static CPU C;
static int fails;
static uint64_t base;
static uint64_t call(const char *name, int n, const uint64_t *a) {
    uint64_t f = rt_export(base, name);
    if (!f) { printf("FAIL no export %s\n", name); exit(1); }
    return call_guest(&C, f, n, a);
}
#define CALL(name, ...) call(name, sizeof((uint64_t[]){0, __VA_ARGS__}) / 8 - 1, (uint64_t[]){0, __VA_ARGS__} + 1)
#define CHECK(what, ok) do { int ok_ = (ok); printf("%s %s\n", ok_ ? "ok  " : "FAIL", what), fails += !ok_; } while (0)

int main(int argc, char **argv) {
    const char *dir = getenv("AS64_DIR");
    char d[4096], path[4096];
    snprintf(d, sizeof d, "%s", dir && *dir ? dir : "game");
    snprintf(path, sizeof path, "%s/as64.exe", d);
    rt_init();
    rt_map_pe(path, EXE_BASE);
    rt_process_init(EXE_BASE);
    rt_thread_init(&C);
    rt_import_alias = crt_alias;
    rt_bind_imports(EXE_BASE);
    crt_init(argc, argv, path);
    lazy_dll_init(d);

    base = rt_load_dll(&C, "VCOMP140.dll");
    CHECK("load (DllMain ran)", base == 0x150780000ull);
    CHECK("second load: same module", rt_load_dll(&C, "vcomp140.dll") == base);
    CHECK("not a lazy DLL -> 0", rt_load_dll(&C, "nosuch.dll") == 0);

    uint32_t procs = (uint32_t)call("omp_get_num_procs", 0, NULL), maxt = (uint32_t)call("omp_get_max_threads", 0, NULL);
    printf("     num_procs %u, max_threads %u\n", procs, maxt);
    CHECK("omp_get_num_procs >= 1", procs >= 1 && procs <= 256);
    CHECK("omp_get_max_threads >= 1", maxt >= 1 && maxt <= 256);
    CHECK("outside a region: thread 0, 1 thread, not in parallel",
          call("omp_get_thread_num", 0, NULL) == 0 && call("omp_get_num_threads", 0, NULL) == 1 &&
              call("omp_in_parallel", 0, NULL) == 0);

    _Alignas(16) static uint8_t lock[64];
    CALL("omp_init_lock", P64(lock));
    CALL("omp_set_lock", P64(lock));
    CHECK("omp_test_lock on a held lock -> 0", (uint32_t)CALL("omp_test_lock", P64(lock)) == 0);
    CALL("omp_unset_lock", P64(lock));
    CHECK("omp_test_lock on a free lock -> 1", (uint32_t)CALL("omp_test_lock", P64(lock)) == 1);
    CALL("omp_unset_lock", P64(lock));
    CALL("omp_destroy_lock", P64(lock));

    call("omp_get_wtime", 0, NULL);
    double t0 = C.xmm[0].f64[0];
    call("omp_get_wtick", 0, NULL);
    double tick = C.xmm[0].f64[0];
    call("omp_get_wtime", 0, NULL);
    printf("     wtime %.6f, wtick %g\n", t0, tick);
    CHECK("omp_get_wtime increases, wtick > 0", C.xmm[0].f64[0] >= t0 && t0 > 0 && tick > 0 && tick < 1);

    // #pragma omp parallel { _vcomp_atomic_add_i4(&n, 1); }: _vcomp_fork(if, nargs, body, args...)
    static int32_t n;
    for (int round = 0; round < 3; round++) {  // the second region reuses the worker threads
        n = 0;
        CALL("_vcomp_fork", 1, 2, rt_export(base, "_vcomp_atomic_add_i4"), P64(&n), 1);
        printf("     region %d: %d threads\n", round, n);
        CHECK("parallel region: each of max_threads threads added 1", (uint32_t)n == maxt);
    }
    CALL("omp_set_num_threads", 3);
    n = 0;
    CALL("_vcomp_fork", 1, 2, rt_export(base, "_vcomp_atomic_add_i4"), P64(&n), 1);
    CHECK("omp_set_num_threads(3): 3 threads", n == 3);
    n = 0;
    CALL("_vcomp_fork", 0, 2, rt_export(base, "_vcomp_atomic_add_i4"), P64(&n), 1);
    CHECK("if(0): runs once on this thread", n == 1);

    lazy_dll_detach(&C);
    printf("%s (%d failed)\n", fails ? "FAILED" : "all ok", fails);
    return fails != 0;
}
