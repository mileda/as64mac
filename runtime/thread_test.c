// Self-test for runtime/kernel32_thread.c (and the thread parts of proc.c / kernel32_obj.c): threads are made and
// waited on through the import thunks as guest code does (call_guest); the start routines are host functions reached
// through their thunks the same way the lifted start routine of a game thread is.
//   clang -O1 -w -ffp-contract=off -Iruntime runtime/rt.c runtime/proc.c runtime/hle.c runtime/kernel32*.c \
//       runtime/seh.c runtime/thread_test.c -liconv -licucore -framework CoreFoundation -o build/thread_test && build/thread_test
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>

#include "host.h"
#include "proc.h"

const FnEntry FN_TABLE[] = {{0, 0}};  // no lifted code here
const int FN_COUNT = 0;

static CPU C;
static int fails;
#define CHECK(name, got, want)                                                                                         \
    do {                                                                                                               \
        uint64_t g_ = (uint64_t)(got), w_ = (uint64_t)(want);                                                          \
        if (g_ != w_) printf("FAIL %-52s got %#llx want %#llx\n", name, (unsigned long long)g_, (unsigned long long)w_); \
        else printf("ok   %s\n", name);                                                                                \
        fails += g_ != w_;                                                                                             \
    } while (0)

static uint64_t callk(CPU *c, const char *fn, int n, const uint64_t *a) { return call_guest(c, rt_thunk("kernel32.dll", fn), n, a); }
#define K(fn, ...) callk(&C, #fn, sizeof((uint64_t[]){__VA_ARGS__}) / 8, (uint64_t[]){__VA_ARGS__})
#define KC(c, fn, ...) callk(c, #fn, sizeof((uint64_t[]){__VA_ARGS__}) / 8, (uint64_t[]){__VA_ARGS__})
#define P64(p) ((uint64_t)(uintptr_t)(p))

typedef struct {
    int mode;
    uint64_t tid, stack, self_dup, fls_slot, value, tls_slot, ready, go, tls_read, fls_read;
    volatile int ran;
    volatile uint64_t spins;
} Job;
enum { RETURN, EXIT, SLEEP, INFO, PUSH, HOLD, SPIN, BLOCK, FLSRACE };
static volatile uint64_t FLS_FREED[4];
static volatile int NFLS_FREED;
HOST(test, fls_freed) { if (NFLS_FREED < 4) FLS_FREED[NFLS_FREED++] = ARG(0); }
static _Alignas(16) uint64_t SLIST[2];
enum { PUSHES = 2000 };
static volatile uint64_t FLS_GOT;
HOST(test, fls_done) { FLS_GOT = ARG(0); }
static uint64_t FLS_SUM, FLS_N;  // FLSRACE: values handed to the callback
HOST(test, fls_sum) { __atomic_fetch_add(&FLS_SUM, ARG(0), __ATOMIC_RELAXED), __atomic_fetch_add(&FLS_N, 1, __ATOMIC_RELAXED); }
// DWORD start(Job *)
HOST(test, worker) {
    Job *j = ARG_PTR(0);
    j->ran = 1;
    switch (j->mode) {
    case EXIT: KC(c, ExitThread, 77); j->ran = 2; break;  // never reached
    case SLEEP: usleep(200000); break;
    case SPIN: while (!j->go) KC(c, GetTickCount, 0), j->spins++; break;  // an import call per turn
    case FLSRACE:  // store a new value whenever the slot is empty, while the main thread frees and reallocates it
        for (uint64_t v = 1; !j->go; v++)
            if (!KC(c, FlsGetValue, j->fls_slot) && KC(c, FlsSetValue, j->fls_slot, v)) j->spins++, j->tls_read += v;
        break;
    case BLOCK: KC(c, WaitForSingleObject, j->ready, 0xffffffffu); j->ran = 3; break;  // never set: only TerminateThread ends it
    case HOLD:  // store in a TLS and an FLS slot, wait for the main thread to free and reallocate them, read them back
        KC(c, TlsSetValue, j->tls_slot, 0xAAAA), KC(c, FlsSetValue, j->fls_slot, 0xBBBB);
        KC(c, SetEvent, j->ready);
        KC(c, WaitForSingleObject, j->go, 0xffffffffu);
        j->tls_read = KC(c, TlsGetValue, j->tls_slot), j->fls_read = KC(c, FlsGetValue, j->fls_slot);
        break;
    case PUSH: {
        uint64_t *e = aligned_alloc(16, 16 * PUSHES);
        for (int i = 0; i < PUSHES; i++) e[2 * i + 1] = j->value, KC(c, InterlockedPushEntrySList, P64(SLIST), P64(&e[2 * i]));
        break;
    }
    case INFO: {
        j->tid = KC(c, GetCurrentThreadId, 0);
        j->stack = rd64(c->gs_base + TEB_STACK_BASE) - rd64(c->gs_base + TEB_STACK_LIMIT);
        uint64_t h = 0;
        KC(c, DuplicateHandle, ~0ull, ~1ull, ~0ull, P64(&h), 0, 0, 2);
        j->self_dup = h;
        KC(c, FlsSetValue, j->fls_slot, 0x5151);
        break;
    }
    }
    ret_i32(c, (uint32_t)j->value);
}
static uint64_t start(Job *j, uint64_t stack, uint32_t flags, uint32_t *tid) {
    return K(CreateThread, 0, stack, rt_thunk("test.dll", "worker"), P64(j), flags, P64(tid));
}

uint64_t rt_heapalloc_live(void);  // kernel32.c
int main(void) {
    rt_init();
    rt_thread_init(&C);
    enum { WAIT_OBJECT_0 = 0, WAIT_TIMEOUT = 0x102, INFINITE = 0xffffffffu, STILL_ACTIVE = 259 };
    uint32_t code = 0, tid = 0;

    Job a = {.mode = RETURN, .value = 42};
    uint64_t h = start(&a, 0, 0, &tid);
    CHECK("CreateThread returns a handle", h != 0, 1);
    CHECK("WaitForSingleObject INFINITE", (uint32_t)K(WaitForSingleObject, h, INFINITE), WAIT_OBJECT_0);
    CHECK("GetExitCodeThread = start routine's return", K(GetExitCodeThread, h, P64(&code)) && code == 42, 1);
    CHECK("wait again: still signaled", (uint32_t)K(WaitForSingleObject, h, 0), WAIT_OBJECT_0);
    CHECK("CloseHandle", K(CloseHandle, h), 1);

    Job s = {.mode = RETURN, .value = 9};
    h = start(&s, 0, 4 /* CREATE_SUSPENDED */, &tid);
    usleep(50000);
    CHECK("CREATE_SUSPENDED: not run yet", s.ran, 0);
    CHECK("  GetExitCodeThread STILL_ACTIVE", K(GetExitCodeThread, h, P64(&code)) && code == STILL_ACTIVE, 1);
    CHECK("  wait times out", (uint32_t)K(WaitForSingleObject, h, 20), WAIT_TIMEOUT);
    CHECK("  ResumeThread returns 1", (uint32_t)K(ResumeThread, h), 1);
    CHECK("  runs and ends", K(WaitForSingleObject, h, INFINITE) == 0 && s.ran == 1, 1);
    K(CloseHandle, h);

    Job e = {.mode = EXIT, .value = 1};
    h = start(&e, 0, 0, &tid);
    K(WaitForSingleObject, h, INFINITE);
    CHECK("ExitThread(77): exit code, rest not run", K(GetExitCodeThread, h, P64(&code)) && code == 77 && e.ran == 1, 1);
    K(CloseHandle, h);

    Job sl = {.mode = SLEEP, .value = 3};
    h = start(&sl, 0, 0, &tid);
    CHECK("wait 10 ms on a 200 ms thread: WAIT_TIMEOUT", (uint32_t)K(WaitForSingleObject, h, 10), WAIT_TIMEOUT);
    uint64_t oh = K(OpenThread, 0x100000, 0, tid);
    CHECK("OpenThread(its id) -> a handle", oh != 0, 1);
    CHECK("OpenThread(unknown id) fails", K(OpenThread, 0x100000, 0, 0x7777), 0);
    CHECK("  opened handle signaled at its end", K(WaitForSingleObject, oh, INFINITE) == 0 && K(GetExitCodeThread, oh, P64(&code)) && code == 3, 1);
    K(CloseHandle, oh);
    CHECK("  then INFINITE", (uint32_t)K(WaitForSingleObject, h, INFINITE), WAIT_OBJECT_0);
    K(CloseHandle, h);

    uint32_t fls = (uint32_t)K(FlsAlloc, rt_thunk("test.dll", "fls_done"));
    Job in = {.mode = INFO, .fls_slot = fls, .value = 5};
    h = start(&in, 0x380000, 0, &tid);  // 3.5 MB: reserve rounds up to 4 MB
    K(WaitForSingleObject, h, INFINITE);
    CHECK("thread id: lpThreadId = GetCurrentThreadId inside", in.tid == tid && tid != (uint32_t)K(GetCurrentThreadId, 0), 1);
    CHECK("stack size 0x380000 -> 4 MB", in.stack, 0x400000);
    CHECK("FLS callback ran at thread end with its value", FLS_GOT, 0x5151);
    CHECK("DuplicateHandle(GetCurrentThread()) inside: signaled at end", in.self_dup && K(WaitForSingleObject, in.self_dup, 0) == 0, 1);
    CHECK("  same exit code", K(GetExitCodeThread, in.self_dup, P64(&code)) && code == 5, 1);
    K(CloseHandle, in.self_dup), K(CloseHandle, h);

    // WaitForMultipleObjects over several threads, all and any
    Job m[4];
    uint64_t hs[4];
    for (int i = 0; i < 4; i++) m[i] = (Job){.mode = i == 3 ? SLEEP : RETURN, .value = 100 + i}, hs[i] = start(&m[i], 0, 0, &tid);
    uint32_t r = (uint32_t)K(WaitForMultipleObjects, 3, P64(hs), 1, INFINITE);
    CHECK("WaitForMultipleObjects all of 3", r, WAIT_OBJECT_0);
    CHECK("  4th (sleeping) still running", (uint32_t)K(WaitForSingleObject, hs[3], 0), WAIT_TIMEOUT);
    uint64_t one[2] = {hs[3], hs[3]};
    CHECK("WaitForMultipleObjects any", (uint32_t)K(WaitForMultipleObjects, 2, P64(one), 0, INFINITE), WAIT_OBJECT_0);
    for (int i = 0; i < 4; i++) K(CloseHandle, hs[i]);

    // more threads than slots over time: slots and ids are reused after a thread ends
    int ok = 1;
    for (int i = 0; i < 3 * MAX_THREADS && ok; i++) {
        Job t = {.mode = RETURN, .value = (uint64_t)i};
        uint64_t th = start(&t, 0, 0, &tid);
        ok = th && K(WaitForSingleObject, th, INFINITE) == 0 && K(GetExitCodeThread, th, P64(&code)) && code == (uint32_t)i;
        K(CloseHandle, th);
        usleep(200);  // the thread frees its slot just after it is signaled
    }
    CHECK("3 x MAX_THREADS threads one after another", ok, 1);
    // a handle closed before the thread ends: the thread still runs to the end
    Job late = {.mode = SLEEP, .value = 0};
    K(CloseHandle, start(&late, 0, 0, &tid));
    usleep(300000);
    CHECK("handle closed early: thread ran", late.ran, 1);

    // SList pushes from 4 threads at once: every entry on the chain once, depth and sequence counted
    K(InitializeSListHead, P64(SLIST));
    for (int i = 0; i < 4; i++) m[i] = (Job){.mode = PUSH, .value = (uint64_t)i}, hs[i] = start(&m[i], 0, 0, &tid);
    K(WaitForMultipleObjects, 4, P64(hs), 1, INFINITE);
    int per[4] = {0}, len = 0;
    for (uint64_t e = SLIST[1] & ~0xfull; e && len <= 4 * PUSHES; e = rd64(e), len++) per[rd64(e + 8) & 3]++;
    CHECK("InterlockedPushEntrySList x4 threads: chain length", len, 4 * PUSHES);
    CHECK("  each thread's entries all there", per[0] == PUSHES && per[1] == PUSHES && per[2] == PUSHES && per[3] == PUSHES, 1);
    CHECK("  Depth", SLIST[0] & 0xffff, 4 * PUSHES);
    CHECK("  Sequence", SLIST[0] >> 16, 4 * PUSHES);
    uint64_t probe[2] __attribute__((aligned(16))), first = SLIST[1];
    CHECK("  returns the previous first entry", K(InterlockedPushEntrySList, P64(SLIST), P64(probe)) == first && probe[0] == first, 1);
    for (int i = 0; i < 4; i++) K(CloseHandle, hs[i]);

    // a slot freed and allocated again reads 0 in every thread, and FlsFree hands every thread's value to the callback
    // (Windows; AS64's eThreadStorage relies on it)
    {
        uint32_t ts = (uint32_t)K(TlsAlloc, 0), fs = (uint32_t)K(FlsAlloc, rt_thunk("test.dll", "fls_freed"));
        Job hj = {.mode = HOLD, .tls_slot = ts, .fls_slot = fs, .ready = K(CreateEventW, 0, 1, 0, 0), .go = K(CreateEventW, 0, 1, 0, 0)};
        uint64_t th = start(&hj, 0, 0, &tid);
        K(WaitForSingleObject, hj.ready, INFINITE);
        K(TlsFree, ts);
        NFLS_FREED = 0;
        K(FlsFree, fs);
        CHECK("FlsFree: callback got the other thread's value", NFLS_FREED == 1 && FLS_FREED[0] == 0xBBBB, 1);
        CHECK("TlsAlloc after TlsFree: same slot", (uint32_t)K(TlsAlloc, 0), ts);
        CHECK("FlsAlloc after FlsFree: same slot", (uint32_t)K(FlsAlloc, 0), fs);
        K(SetEvent, hj.go);
        K(WaitForSingleObject, th, INFINITE);
        CHECK("  the other thread's TLS value is 0 again", hj.tls_read, 0);
        CHECK("  the other thread's FLS value is 0 again", hj.fls_read, 0);
        K(CloseHandle, th), K(CloseHandle, hj.ready), K(CloseHandle, hj.go);
    }
    {  // FlsFree racing FlsSetValue on another thread: every value stored is handed to the callback once (FlsFree or the
       // thread's exit), none is lost in a slot freed under it
        uint64_t cb = rt_thunk("test.dll", "fls_sum");
        uint32_t fs = (uint32_t)K(FlsAlloc, cb);
        Job r = {.mode = FLSRACE, .fls_slot = fs};
        uint64_t th = start(&r, 0, 0, &tid);
        for (int k = 0; k < 200000; k++) K(FlsFree, fs), K(FlsAlloc, cb);
        r.go = 1;
        K(WaitForSingleObject, th, INFINITE);
        K(FlsFree, fs);
        printf("     FLS race: %llu values stored\n", (unsigned long long)r.spins);
        CHECK("FlsFree vs FlsSetValue: each stored value handed over once", FLS_N == r.spins && FLS_SUM == r.tls_read && r.spins > 0, 1);
        K(CloseHandle, th);
    }

    CHECK("SetThreadPriority(current, -2)", K(SetThreadPriority, ~1ull, (uint64_t)-2), 1);
    {
        struct sched_param sp;
        int pol;
        pthread_getschedparam(pthread_self(), &pol, &sp);
        CHECK("  lowered: scheduling priority 20", sp.sched_priority, 20);
        K(SetThreadPriority, ~1ull, 0);
        pthread_getschedparam(pthread_self(), &pol, &sp);
        CHECK("  SetThreadPriority(current, 0) raises it back: 47 (user-interactive band)", sp.sched_priority, 47);
    }
    {  // IsProcessorFeaturePresent agrees with cpuid_fixed; Sleep(0) yields and returns; GetCurrentProcessorNumber < 64
        uint32_t a, b, cx, d;
        cpuid_fixed(7, 0, &a, &b, &cx, &d);
        CHECK("IsProcessorFeaturePresent(PF_AVX2) = cpuid leaf 7 AVX2", K(IsProcessorFeaturePresent, 40), (b >> 5) & 1);
        CHECK("IsProcessorFeaturePresent(PF_RDRAND) = cpuid leaf 1 RDRAND (off)", K(IsProcessorFeaturePresent, 28), 0);
        K(Sleep, 0);
        CHECK("GetCurrentProcessorNumber < 64", (uint32_t)K(GetCurrentProcessorNumber) < 64, 1);
    }
    {  // HeapSize is the size asked for; HeapReAlloc(HEAP_ZERO_MEMORY) zeroes from the old asked-for size on
        uint64_t heap = K(GetProcessHeap), p = K(HeapAlloc, heap, 0, 13);
        CHECK("HeapAlloc(13): HeapSize 13", K(HeapSize, heap, 0, p), 13);
        CHECK("HeapAlloc(0): HeapSize 0", K(HeapSize, heap, 0, K(HeapAlloc, heap, 0, 0)), 0);  // leaked: test only
        CHECK("  16-byte aligned", p & 15, 0);
        memset((void *)(uintptr_t)p, 0xAA, 13);
        p = K(HeapReAlloc, heap, 0, p, 5);
        p = K(HeapReAlloc, heap, 8, p, 40);
        int zero = 1;
        for (int k = 5; k < 40; k++) zero &= ((uint8_t *)(uintptr_t)p)[k] == 0;
        CHECK("HeapReAlloc 13 -> 5 -> 40 ZERO: bytes 5..39 zero, first 5 kept", zero && ((uint8_t *)(uintptr_t)p)[4] == 0xAA && K(HeapSize, heap, 0, p) == 40, 1);
        uint64_t q = K(HeapReAlloc, heap, 0x10, p, 8);
        CHECK("HeapReAlloc IN_PLACE_ONLY shrink: same block, HeapSize 8", q == p && K(HeapSize, heap, 0, p) == 8, 1);
        CHECK("HeapReAlloc IN_PLACE_ONLY to 1 MB fails", K(HeapReAlloc, heap, 0x10, p, 1 << 20), 0);
        CHECK("HeapFree", K(HeapFree, heap, 0, p), 1);
    }
    CHECK("SetThreadAffinityMask(current, 1) -> previous", K(SetThreadAffinityMask, ~1ull, 1) != 0, 1);
    CHECK("SetThreadDescription -> S_OK", (uint32_t)K(SetThreadDescription, ~1ull, P64(u"main")), 0);

    // GetLogicalProcessorInformationEx as the MSVC STL's _Thrd_hardware_concurrency uses it: size query, then the
    // packages' GROUP_AFFINITY masks counted
    {
        long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
        uint32_t len = 0;
        CHECK("GetLogicalProcessorInformationEx(package) size query fails", K(GetLogicalProcessorInformationEx, 3, 0, (uint64_t)(uintptr_t)&len), 0);
        CHECK("  ERROR_INSUFFICIENT_BUFFER, 48 bytes", (uint32_t)K(GetLastError) == 122 && len == 48, 1);
        static uint8_t buf[64 * 80];
        CHECK("  then succeeds", K(GetLogicalProcessorInformationEx, 3, (uint64_t)(uintptr_t)buf, (uint64_t)(uintptr_t)&len), 1);
        uint64_t mask;
        memcpy(&mask, buf + 32, 8);
        CHECK("  one package: relationship 3, GroupCount 1, all processors", buf[0] == 3 && buf[30] == 1 && __builtin_popcountll(mask) == (ncpu > 64 ? 64 : ncpu), 1);
        len = sizeof buf;
        K(GetLogicalProcessorInformationEx, 0, (uint64_t)(uintptr_t)buf, (uint64_t)(uintptr_t)&len);
        int cores = (int)(len / 48), fastest = 0, ok = 1;
        for (int i = 0; i < cores; i++) {
            memcpy(&mask, buf + 48 * i + 32, 8);
            ok &= mask == 1ull << i && buf[48 * i] == 0;
            fastest += buf[48 * i + 9] == buf[9];
        }
        printf("     %d cores, %d of the fastest class %d\n", cores, fastest, buf[9]);
        CHECK("  one core entry per processor, one bit each", ok && cores == (ncpu > 64 ? 64 : ncpu), 1);
        len = sizeof buf;
        CHECK("  group: 80 bytes, 1 group of all", K(GetLogicalProcessorInformationEx, 4, (uint64_t)(uintptr_t)buf, (uint64_t)(uintptr_t)&len) && len == 80 && buf[8] == 1 && buf[33] == cores, 1);
        // caches (TODO 13): per core L1d + L1i, L2s whose masks cover every processor exactly once
        len = sizeof buf;
        CHECK("  cache: succeeds", K(GetLogicalProcessorInformationEx, 2, (uint64_t)(uintptr_t)buf, (uint64_t)(uintptr_t)&len), 1);
        int l1d = 0, l1i = 0, l2 = 0, sized = 1;
        uint64_t l2cover = 0, l2twice = 0;
        for (uint32_t o = 0; o < len; o += 56) {
            uint32_t size, bytes, type;
            memcpy(&size, buf + o + 4, 4), memcpy(&bytes, buf + o + 12, 4), memcpy(&type, buf + o + 16, 4), memcpy(&mask, buf + o + 40, 8);
            sized &= buf[o] == 2 && size == 56 && bytes > 0 && buf[o + 38] == 1 && (buf[o + 10] | buf[o + 11] << 8) >= 64;
            if (buf[o + 8] == 1) l1d += type == 2, l1i += type == 1;
            if (buf[o + 8] == 2 && type == 0) l2twice |= l2cover & mask, l2cover |= mask, l2++;
        }
        printf("     %d L1d, %d L1i, %d L2\n", l1d, l1i, l2);
        CHECK("  cache: an L1d and an L1i per core, L2s cover all processors once", sized && l1d == cores && l1i == cores && l2 >= 1 && !l2twice && __builtin_popcountll(l2cover) == cores, 1);
        uint32_t all = 0;
        CHECK("  all: size query fails", K(GetLogicalProcessorInformationEx, 0xffff, 0, (uint64_t)(uintptr_t)&all), 0);
        CHECK("  all = cores + caches + package + NUMA + group", all == cores * 48u + len + 48 + 48 + 80, 1);
        static uint8_t big[64 * 300];
        CHECK("  all: succeeds, walks by Size to the group last", K(GetLogicalProcessorInformationEx, 0xffff, (uint64_t)(uintptr_t)big, (uint64_t)(uintptr_t)&all) == 1 && ({ uint32_t o = 0, last = 0, sz; while (o < all) { last = o; memcpy(&sz, big + o + 4, 4); o += sz; } o == all && big[last] == 4; }), 1);
    }
    // GetLogicalProcessorInformation (the old form; Miles' mixer reads core and package masks from it)
    {
        uint32_t len = 0;
        static uint8_t b[32 * 400];
        CHECK("GetLogicalProcessorInformation size query fails", K(GetLogicalProcessorInformation, 0, (uint64_t)(uintptr_t)&len), 0);
        int ok = K(GetLogicalProcessorInformation, (uint64_t)(uintptr_t)b, (uint64_t)(uintptr_t)&len) == 1 && len % 32 == 0 && len <= sizeof b;
        int cores = 0, pkgs = 0, l1 = 0, l2 = 0, n = (int)sysconf(_SC_NPROCESSORS_ONLN);
        uint64_t coremask = 0, pkgmask = 0;
        for (uint32_t o = 0; ok && o < len; o += 32) {
            uint64_t m;
            uint32_t rel;
            memcpy(&m, b + o, 8), memcpy(&rel, b + o + 8, 4);
            if (rel == 0) cores++, coremask |= m, ok &= __builtin_popcountll(m) == 1;
            if (rel == 3) pkgs++, pkgmask = m;
            if (rel == 2) l1 += b[o + 16] == 1, l2 += b[o + 16] == 2;
            ok &= rel <= 3;
        }
        uint64_t all = n >= 64 ? ~0ull : (1ull << n) - 1;
        printf("     %d cores, %d packages, %d L1 and %d L2 caches\n", cores, pkgs, l1, l2);
        CHECK("  then one core entry per processor, one package of all, L1 and L2 caches",
              ok && cores == (n > 64 ? 64 : n) && coremask == all && pkgs == 1 && pkgmask == all && l1 == 2 * cores && l2 > 0, 1);
    }
    // SuspendThread / GetThreadContext / ResumeThread, the thread snapshot (the hang watchdog), TerminateThread
    {
        Job s = {.mode = SPIN};
        uint32_t stid;
        uint64_t sh = start(&s, 0, 0, &stid);
        while (s.spins < 100) usleep(100);
        CHECK("SuspendThread -> previous count 0", (uint32_t)K(SuspendThread, sh), 0);
        uint8_t ctx[1232] __attribute__((aligned(16))) = {0};
        int got = (int)K(GetThreadContext, sh, P64(ctx));
        uint64_t rsp = *(uint64_t *)(ctx + 0x98), rip = *(uint64_t *)(ctx + 0xf8);
        uint64_t a = s.spins;
        usleep(20000);
        CHECK("  GetThreadContext: stopped at an import call, rsp on its stack, rip its return address", got && rsp && rip && s.spins == a, 1);
        uint64_t snap = K(CreateToolhelp32Snapshot, 4, 0);
        uint32_t te[7] = {28}, seen = 0, n = 0;
        for (int more = (int)K(Thread32First, snap, P64(te)); more; more = (int)K(Thread32Next, snap, P64(te))) n++, seen |= te[2] == stid;
        K(CloseHandle, snap);
        CHECK("  Thread32First/Next list it (and the main thread)", seen && n >= 2, 1);
        CHECK("ResumeThread -> 1; it runs again", (uint32_t)K(ResumeThread, sh), 1);
        a = s.spins;
        usleep(20000);
        CHECK("  spins again", s.spins > a, 1);
        s.go = 1;
        K(WaitForSingleObject, sh, 2000), K(CloseHandle, sh);

        Job b = {.mode = BLOCK, .ready = K(CreateEventW, 0, 1, 0, 0)};
        uint64_t bh = start(&b, 0, 0, NULL);
        while (!b.ran) usleep(100);
        usleep(10000);
        CHECK("TerminateThread on a thread blocked in a wait", K(TerminateThread, bh, 42), 1);
        uint32_t code = 0;
        CHECK("  its handle is signaled, exit code 42, the wait never returned", (uint32_t)K(WaitForSingleObject, bh, 2000) == 0 && K(GetExitCodeThread, bh, P64(&code)) && code == 42 && b.ran == 1, 1);
        K(CloseHandle, bh);
        uint64_t word = 0x1122334455667788ull, out = 0, rd = 0;
        CHECK("ReadProcessMemory(current) reads", K(ReadProcessMemory, ~0ull, P64(&word), P64(&out), 8, P64(&rd)) && out == word && rd == 8, 1);
        CHECK("  an unmapped address: ERROR_PARTIAL_COPY, no fault", K(ReadProcessMemory, ~0ull, 0x10, P64(&out), 8, P64(&rd)) == 0 && rd == 0 && rd32(C.gs_base + TEB_LAST_ERROR) == 299, 1);
    }

    {  // d3d11.m's [perf] peaks and heap (TODO 64, 59): main + 4 threads were live at once above
        char t[200], h[160];
        rt_tables(t, sizeof t);
        CHECK("[perf] peaks: threads >= 5 of MAX_THREADS", rt_threads_peak >= 5 && rt_threads_peak <= MAX_THREADS && strstr(t, "threads ") != NULL, 1);
        unsigned long long before = 0, after = 0;
        rt_heap_stats(h, sizeof h);
        sscanf(strstr(h, "VirtualAlloc "), "VirtualAlloc %llu", &before);
        uint64_t v = K(VirtualAlloc, 0, 64 << 20, 0x3000, 4);
        rt_heap_stats(h, sizeof h);
        sscanf(strstr(h, "VirtualAlloc "), "VirtualAlloc %llu", &after);
        CHECK("[perf] heap: a 64 MB VirtualAlloc adds 64 MB", v && after - before == 64, 1);
        K(VirtualFree, v, 0, 0x8000);
        printf("  %s\n  %s\n", t, h);
    }

    {  // memory accounting for [perf] (opt 2026-11-29): MEM_RESET / decommit counted, HeapAlloc's live bytes
        char h[200];
        unsigned long long d0 = 0, r0 = 0, d1 = 0, r1 = 0;
        rt_heap_stats(h, sizeof h);
        sscanf(strstr(h, "decommitted "), "decommitted %llu MB, reset %llu", &d0, &r0);
        uint64_t v = K(VirtualAlloc, 0, 4 << 20, 0x3000, 4);
        memset((void *)(uintptr_t)v, 0x5a, 4 << 20);
        uint64_t rr = K(VirtualAlloc, v, 2 << 20, 0x80000, 4);  // MEM_RESET the first 2 MB
        uint64_t ru = K(VirtualAlloc, v, 2 << 20, 0x1000000, 4);  // MEM_RESET_UNDO
        int writable = (*(volatile uint8_t *)(uintptr_t)v = 7) == 7;
        K(VirtualFree, v + (2 << 20), 2 << 20, 0x4000);  // MEM_DECOMMIT the last 2 MB
        int zero = *(uint8_t *)(uintptr_t)(v + (3 << 20)) == 0 && *(uint8_t *)(uintptr_t)v == 7;  // (reset bytes may read 0 or old)
        rt_heap_stats(h, sizeof h);
        sscanf(strstr(h, "decommitted "), "decommitted %llu MB, reset %llu", &d1, &r1);
        CHECK("MEM_RESET / MEM_RESET_UNDO succeed, pages stay usable", rr == v && ru == v && writable, 1);
        CHECK("decommit zeroes only its range; [perf] counts 2 MB decommitted, 2 MB reset", zero && d1 - d0 == 2 && r1 - r0 == 2, 1);
        K(VirtualFree, v, 0, 0x8000);
        uint64_t heap = K(GetProcessHeap), l0 = rt_heapalloc_live(), p = K(HeapAlloc, heap, 0, 1000);
        uint64_t l1 = rt_heapalloc_live();
        p = K(HeapReAlloc, heap, 0, p, 5000);
        uint64_t l2 = rt_heapalloc_live();
        K(HeapFree, heap, 0, p);
        CHECK("HeapAlloc live bytes: +1000, realloc +4000, free back", l1 - l0 == 1000 && l2 - l0 == 5000 && rt_heapalloc_live() == l0, 1);
        uint64_t hs[5] = {40}, hp[2] = {0, 0};
        CHECK("GetProcessHeaps: one heap, the process heap", (uint32_t)K(GetProcessHeaps, 2, P64(hp)) == 1 && hp[0] == heap, 1);
        CHECK("HeapSummary: allocated = live HeapAlloc bytes, committed >= it", (uint32_t)K(HeapSummary, heap, 0, P64(hs)) == 1 && hs[1] == rt_heapalloc_live() && hs[2] >= hs[1], 1);
    }

    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails != 0;
}
