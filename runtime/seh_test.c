// Self-test for runtime/seh.c on the game's own lifted code (linked like the launcher, this main instead of main.c):
//   MAIN=runtime/seh_test.c OUT=build/seh_test sh tools/build_launcher.sh && build/seh_test
// __except (eTaskThread::SetThreadName's MS_VC_EXCEPTION), setjmp/longjmp (Lua's error recovery), a C++ catch (...)
// with the FH4 tables (xerces' loadAMsgSet), a rethrow from a catch block reaching the unhandled-exception filter
// (in a child process), RtlVirtualUnwind's prolog / epilog cases, and hardware exceptions (teftiş 3 Ö3): an access
// violation in lifted code caught by an __except, an integer divide fault reaching the top-level filter.
// TODO 37: a collided unwind (an exception raised in a termination handler during a callback boundary's unwind; a
// longjmp from a termination handler during a longjmp's unwind), a handler returning ExceptionNestedException, an
// exception raised inside an exception handler (the nested region), an invalid disposition (STATUS_INVALID_DISPOSITION
// reaches the top-level filter), 40 caught exceptions in a row (the handler-call list doesn't fill), host frame
// cleanups (call_guest_cleanup) and D3DCompile's include handler throwing 9 times (its helpers recycled: a compile after
// that doesn't wait forever).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "host.h"
#include "proc.h"
#include "rt.h"

#define EXE_BASE 0x140000000ull
// as64.exe AS64 1.2.15 (build/syms.tsv)
#define SET_THREAD_NAME 0x14021a9c0ull  // eTaskThread::SetThreadName(id, name): RaiseException in __try/__except
#define SET_THREAD_NAME_EXCEPT 0x14021aa19ull
#define RAWRUNPROTECTED 0x140f4e990ull  // luaD_rawrunprotected(L, f, ud): setjmp, f(L, ud); L->errorJmp at +0x70
#define LUAD_THROW 0x140f4e900ull       // luaD_throw(L, status): longjmp to L->errorJmp
#define LOAD_MSG_SET 0x140dc6f10ull     // xercesc XMLPlatformUtils::loadAMsgSet: fgMemoryManager->allocate(0x18) in a
                                        // try: catch (OutOfMemoryException &) { throw; } catch (...) { return 0; }
#define FG_MEMORY_MANAGER 0x14173bae0ull
#define FG_USER_PANIC_HANDLER 0x14173baf0ull  // the catch (...) calls its panic(this, reason)
#define CXX_THROW 0x140fb1e20ull        // _CxxThrowException(object, ThrowInfo)
#define TI_BAD_ALLOC 0x1413457f8ull     // _TI2?AVbad_alloc@std@@
#define TI_OUT_OF_MEMORY 0x1413460e8ull // _TI2?AVOutOfMemoryException@xercesc_3_3@@
#define VCRT_INITIALIZE 0x140fb30c0ull  // __vcrt_initialize: the per-thread data FH4 keeps the exception in
#define CAN_SEND 0x1403bd870ull        // eFilterRule_NotOftenThan::CanSend(this): [this+0x10] != 0 -> QueryPerformanceCounter,
                                        // then idiv by the performance frequency
#define PERF_FREQ 0x14134bf18ull
#define TRY_UNPACK 0x140b7d230ull       // Steam::eSteamCloudArchive::TryUnpackInto (__try/__except): sub rsp,28 / call / jmp / xor al,al /
                                        // add rsp,28 / ret

void crt_init(int argc, char **argv, const char *exe_path);
uint64_t crt_alias(const char *dll, const char *name);
extern uint64_t seh_resumes;

static CPU C;
static int fails;
#define CHECK(name, got, want)                                                                                         \
    do {                                                                                                               \
        uint64_t g_ = (uint64_t)(got), w_ = (uint64_t)(want);                                                          \
        if (g_ != w_) printf("FAIL %-60s got %#llx want %#llx\n", name, (unsigned long long)g_, (unsigned long long)w_); \
        else printf("ok   %s\n", name);                                                                                \
        fails += g_ != w_;                                                                                             \
    } while (0)
#define P64(p) ((uint64_t)(uintptr_t)(p))
#define N(...) sizeof((uint64_t[]){__VA_ARGS__}) / 8, (uint64_t[]){__VA_ARGS__}
#define G(fn, ...) call_guest(&C, fn, N(__VA_ARGS__))
static uint64_t K(const char *fn, int n, const uint64_t *a) { return call_guest(&C, rt_thunk("kernel32.dll", fn), n, a); }

// guest-callable host functions (seh_test.dll)
static int thrown;
static uint64_t throw_info;
static uint64_t exc_object[3];  // std::bad_alloc / OutOfMemoryException: vftable, what, do-free (zero: nothing freed)
HOST(seh_test, lua_f) { call_guest(c, LUAD_THROW, N(ARG(0), 7)); }  // (L, ud): luaD_throw(L, 7)
// TODO 30: StackWalk64 (dbghelp.c). WALK: allocate first walks its own thread's stack (the game's crash-report use: no
// read routine, GetCurrentThread()) and names the frames with SymFromAddr.
extern void (*seh_capture)(CPU *c, uint64_t ctx, uint64_t rip, uint64_t rsp);  // seh.c
static int WALK, W_N;
static uint64_t W_PC[16], W_RET[16];
static char W_NAME[16][128];
static uint64_t DH(const char *fn) { return rt_thunk("dbghelp.dll", fn); }
static int walk(CPU *c, uint64_t ctx, uint64_t thread, uint64_t reader) {  // -> frames until StackWalk64 is FALSE (at most 16)
    static uint8_t fr[0x108];
    memset(fr, 0, sizeof fr);
    int n = 0;
    while (n < 16 && (uint32_t)call_guest(c, DH("StackWalk64"), 9, (uint64_t[]){0x8664, ~0ull, thread, P64(fr), ctx, reader,
                                                                                    DH("SymFunctionTableAccess64"), DH("SymGetModuleBase64"), 0}))
        W_PC[n] = rd64(P64(fr)), W_RET[n] = rd64(P64(fr) + 16), n++;
    return n;
}
HOST(seh_test, allocate) {  // MemoryManager::allocate(this, size): throws
    if (WALK) {
        static _Alignas(16) uint8_t ctx[0x4d0];
        seh_capture(c, P64(ctx), rd64(sp), sp + 8);
        W_N = walk(c, P64(ctx), ~1ull, 0);
        for (int i = 0; i < W_N; i++) {
            static _Alignas(8) uint8_t si[88 + 128];
            memset(si, 0, sizeof si), wr32(P64(si), 88), wr32(P64(si) + 80, 128);
            uint64_t disp = 0;
            if ((uint32_t)call_guest(c, DH("SymFromAddr"), 4, (uint64_t[]){~0ull, W_PC[i] - (i ? 1 : 0), P64(&disp), P64(si)}))
                snprintf(W_NAME[i], sizeof W_NAME[i], "%s", (char *)si + 84);
            printf("     #%d %#llx %s\n", i, (unsigned long long)W_PC[i], W_NAME[i]);
        }
    }
    thrown++;
    call_guest(c, CXX_THROW, N(P64(exc_object), throw_info));
}
static int panics;
HOST(seh_test, panic) { panics++; }
HOST(seh_test, galloc) { ret_i64(c, P64(malloc(ARG(1)))); }  // Core::Memory::s_allocator slot 4: (this, size, 0)
HOST(seh_test, gfree) { free((void *)(uintptr_t)ARG(1)); }   // slot 6: (this, pointer)
#define CORE_ALLOCATOR 0x1420e7d48ull  // Core::Memory::s_allocator (the game's std::allocator goes through it)
static uint64_t HOST_STACK_LO;  // set by the host stack overflow child: its stack's lowest address
static int deep(int n) {  // a host frame per call, as lifted code keeps one per guest frame
    volatile char buf[4096];
    buf[0] = (char)n;
    return deep(n + 1) + buf[0];
}
HOST(seh_test, uef) {  // the top-level filter: (EXCEPTION_POINTERS *)
    uint64_t rec = rd64(ARG(0));
    if (HOST_STACK_LO && rd32(rec) == 0xc00000fdu) _exit(rd64(rec + 0x28) < HOST_STACK_LO ? 17 : 18);  // in the host guard
    printf("     top-level filter: code %#x, %u arguments, at %#llx (%#llx %#llx)\n", rd32(rec), rd32(rec + 0x18),
           (unsigned long long)rd64(rec + 0x10), (unsigned long long)rd64(rec + 0x20), (unsigned long long)rd64(rec + 0x28));
    fflush(stdout);
    if (rd32(rec) == 0xc0000029u) _exit(rd32(rec + 4) == 1 && !rd64(rec + 8) ? 13 : 14);  // RtlRaiseStatus: none chained
    if (rd32(rec) == 0xc0000026u) _exit(rd32(rec + 4) == 1 && rd64(rec + 8) && rd32(rd64(rec + 8)) == 0xe0000006u ? 11 : 12);
    if (rd32(rec) == 0xc00000fdu) _exit(rd64(rec + 0x28) < rd64(C.gs_base + 0x10) + 0x8000 ? 15 : 16);  // address in the old guard
    _exit(rd32(rec) == 0xe06d7363u ? 9 : rd32(rec) == 0xc0000094u ? 10 : 8);
}

// ---- TODO 37: collided unwind, nested exceptions, host frame cleanup ----------------------------------------------
// A fake image (registered with rt_map_pe, no code: only .pdata and UNWIND_INFO) gives frames with handlers that are
// host functions here: a host body puts return addresses into it on the guest stack before it raises, so the walks
// see those frames between it and its caller. Function i is at RVA 0x800 + 0x40 i, its UNWIND_INFO (no codes, so the
// frame is just its return address) at 0x600 + 0x10 i.
enum { NFAKE = 13 };
static uint64_t FB;  // the fake image's base
static uint64_t fake_pc(int i) { return FB + 0x800 + 0x40 * (uint64_t)i + 0x10; }
static void fake_image(void) {
    static const char *const H[NFAKE] = {"hA", "hB", "hL", "hN1", "hN2", "hN3", "hM1", "hM2", "hI", 0, 0, 0, "hK"};
    static const uint8_t FL[NFAKE] = {2, 3, 2, 1, 1, 1, 1, 1, 1, 0, 0, 0, 1};  // UNW_FLAG_EHANDLER 1, UHANDLER 2
    static uint8_t img[0x1000];
    uint64_t lo = rt_thunk("seh_test.dll", "hA");  // the thunks must be within 4 GB above the base (handler RVAs)
    for (uint64_t off = 0x10000; off < 0x80000000ull && lo - off >= 0x100000000ull && !FB; off += 0x10000) {
        void *want = (void *)(uintptr_t)((lo - off) & ~0xffffull);  // a free 16 KB hole (__PAGEZERO is below 4 GB)
        void *m = mmap(want, 0x4000, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (m != MAP_FAILED) munmap(m, 0x4000);
        if (m == want) FB = P64(want);
    }
    if (!FB) { printf("FAIL no room for the fake image below the thunks\n"); exit(1); }
    memcpy(img, "MZ", 2), wr32(P64(img) + 0x3c, 0x40), memcpy(img + 0x40, "PE\0\0", 4);
    wr16(P64(img) + 0x44, 0x8664), wr16(P64(img) + 0x46, 0), wr16(P64(img) + 0x54, 0xf0);
    uint64_t opt = P64(img) + 0x58;
    wr16(opt, 0x20b), wr64(opt + 24, FB), wr32(opt + 56, sizeof img), wr32(opt + 60, sizeof img), wr32(opt + 108, 16);
    wr32(opt + 112 + 24, 0x400), wr32(opt + 112 + 28, 12 * NFAKE);  // the exception directory
    for (int i = 0; i < NFAKE; i++) {
        uint32_t f = 0x800 + 0x40 * (uint32_t)i, u = 0x600 + 0x10 * (uint32_t)i;
        wr32(P64(img) + 0x400 + 12 * (uint64_t)i, f), wr32(P64(img) + 0x404 + 12 * (uint64_t)i, f + 0x40);
        wr32(P64(img) + 0x408 + 12 * (uint64_t)i, u);
        wr8(P64(img) + u, 1 | FL[i] << 3);
        if (H[i]) wr32(P64(img) + u + 4, (uint32_t)(rt_thunk("seh_test.dll", H[i]) - FB));
    }
    char path[4200];
    snprintf(path, sizeof path, "%s/seh_test_fake.dll", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
    FILE *f = fopen(path, "wb");
    if (!f || fwrite(img, sizeof img, 1, f) != 1 || fclose(f)) { perror(path); exit(1); }
    rt_map_pe(path, FB);
    unlink(path);
}
// a host body with fake frames between it and its caller (frames[0] innermost), calling fn(args) from there
static uint64_t with_frames(CPU *c, uint64_t sp, const int *frames, int n, uint64_t fn, int na, const uint64_t *a) {
    c->rsp = sp - 8 * (uint64_t)n;
    for (int j = 0; j < n; j++) wr64(c->rsp + 8 * (uint64_t)j, fake_pc(frames[j]));
    uint64_t r = call_guest(c, fn, na, a);
    c->rsp = sp;
    return r;
}
// what the handlers saw: (handler, code, flags, frame, scope index)
static struct { char h[4]; uint32_t code, flags; uint64_t frame; uint32_t scope; } LOG[32];
static int NLOG;
static void log_call(CPU *c, uint64_t sp, const char *h) {
    if (NLOG == 32) return;
    snprintf(LOG[NLOG].h, 4, "%s", h);
    LOG[NLOG].code = rd32(ARG(0)), LOG[NLOG].flags = rd32(ARG(0) + 4), LOG[NLOG].frame = ARG(1);
    LOG[NLOG].scope = rd32(ARG(3) + 0x48), NLOG++;
}
static uint64_t RAISE;  // kernel32!RaiseException
static void raise_code(CPU *c, uint32_t code) { call_guest(c, RAISE, N(code, 0, 0, 0)); }

// collided unwind through a callback boundary: frames [A, B]; E1 not handled -> the boundary's unwind runs A's
// termination handler, which raises E2 (after setting its scope index to 7)
HOST(seh_test, hA) {
    log_call(c, sp, "A");
    if (rd32(ARG(0)) == 0xe0000001u && rd32(ARG(0) + 4) & 2) wr32(ARG(3) + 0x48, 7), raise_code(c, 0xe0000002u);
    ret_i32(c, 1);
}
HOST(seh_test, hB) { log_call(c, sp, "B"); ret_i32(c, 1); }
HOST(seh_test, chain_ab) { static const int f[2] = {0, 1}; with_frames(c, sp, f, 2, RAISE, N(0xe0000001u, 0, 0, 0)); }
// collided unwind of RtlUnwind: a longjmp (luaD_throw) passing frame [L]; its termination handler longjmps again
static uint64_t LUA_L;
HOST(seh_test, hL) {
    log_call(c, sp, "L");
    if (!(rd32(ARG(0) + 4) & 0x40)) call_guest(c, LUAD_THROW, N(LUA_L, 8));
    ret_i32(c, 1);
}
HOST(seh_test, lua_l) { static const int f[1] = {2}; LUA_L = ARG(0); with_frames(c, sp, f, 1, LUAD_THROW, N(ARG(0), 7)); }
// a handler returning ExceptionNestedException itself: frames [N1, N2, N3], N1 names N2's frame as the region's end
static uint64_t N2_FRAME;
HOST(seh_test, hN1) { log_call(c, sp, "N1"); wr64(ARG(3) + 0x18, N2_FRAME); ret_i32(c, 2); }
HOST(seh_test, hN2) { log_call(c, sp, "N2"); ret_i32(c, 1); }
HOST(seh_test, hN3) { log_call(c, sp, "N3"); ret_i32(c, 0); }  // continue execution
HOST(seh_test, chain_n) {
    static const int f[3] = {3, 4, 5};
    N2_FRAME = sp - 24 + 16;  // frame j's establisher frame: rsp at its return address + 8
    with_frames(c, sp, f, 3, RAISE, N(0xe0000003u, 0, 0, 0));
}
// an exception raised inside an exception handler: frames [M1, M2]; M2's handler raises E5 while it handles E4
HOST(seh_test, hM1) { log_call(c, sp, "M1"); ret_i32(c, 1); }
HOST(seh_test, hM2) {
    log_call(c, sp, "M2");
    if (rd32(ARG(0)) == 0xe0000004u) raise_code(c, 0xe0000005u);
    ret_i32(c, 0);
}
HOST(seh_test, chain_m) { static const int f[2] = {6, 7}; with_frames(c, sp, f, 2, RAISE, N(0xe0000004u, 0, 0, 0)); }
// an invalid disposition -> STATUS_INVALID_DISPOSITION (noncontinuable, the first record chained)
HOST(seh_test, hI) { log_call(c, sp, "I"); ret_i32(c, rd32(ARG(0)) == 0xe0000006u ? 7 : 1); }
HOST(seh_test, chain_i) { static const int f[1] = {8}; with_frames(c, sp, f, 1, RAISE, N(0xe0000006u, 0, 0, 0)); }
// teftiş k2: a handler edits callee-saved registers in the CONTEXT and continues execution at the same place: RaiseException
// returns with them in CPU (tools/lift.py reloads all GPRs after a direct call to it). RaiseException's caller is fake
// frame [12], called straight (guest_call: call_guest would restore rbx/r12 itself).
static uint64_t K_RBX, K_R12, K_SP;
HOST(seh_test, hK) {
    log_call(c, sp, "K");
    wr64(ARG(2) + 0x78 + 8 * 3, 0x5ca1ab1e5ca1ab1eull), wr64(ARG(2) + 0x78 + 8 * 12, 0x1212);  // CONTEXT Rbx, R12
    ret_i32(c, 0);  // EXCEPTION_CONTINUE_EXECUTION
}
// StackWalk64 over a stack copy: the walked rsp is unmapped (0x10000, in __PAGEZERO), its bytes are served by this
// ReadMemoryRoutine (process, address, buffer, size, &read), as AS64's ReadStackCopy serves its copy
static uint64_t COPY[4];
static uint32_t COPY_LEN, COPY_READS;
#define COPY_AT 0x10000ull
HOST(seh_test, rdcopy) {
    COPY_READS++;
    uint64_t a = ARG(1), n = (uint32_t)ARG(3);
    int ok = a >= COPY_AT && a + n <= COPY_AT + COPY_LEN;
    if (ok) memcpy(ARG_PTR(2), (uint8_t *)COPY + (a - COPY_AT), n);
    if (ARG(4)) wr32(ARG(4), ok ? (uint32_t)n : 0);
    ret_i32(c, ok);
}
HOST(seh_test, chain_k) {
    uint64_t s0 = c->rsp;
    c->rbx = 0x1111, c->r12 = 0x2222;
    c->rsp = s0 - 16, wr64(c->rsp, fake_pc(12));
    c->rcx = 0xe0000007u, c->rdx = 0, c->r8 = 0, c->r9 = 0;
    guest_call(c, RAISE);
    K_RBX = c->rbx, K_R12 = c->r12, K_SP = c->rsp - (s0 - 8);
    c->rsp = s0;
}
// an unwind whose target frame is below the first frame (not on the stack) -> STATUS_INVALID_UNWIND_TARGET; the fake
// frame [9] has no handler, so the raised status reaches the top-level filter
HOST(seh_test, unwind_bad) {
    static const int f[1] = {9};
    static _Alignas(16) uint8_t ctx[0x4d0];  // RtlUnwindEx's CONTEXT buffer
    with_frames(c, sp, f, 1, rt_thunk("kernel32.dll", "RtlUnwindEx"), N(8, 0, 0, 0, P64(ctx), 0));
}
// host frame cleanup (host.h call_guest_cleanup)
static int CLEANUPS;
static void count_cleanup(void *p) { (*(int *)p)++; }
HOST(seh_test, nop) {}
HOST(seh_test, cl_throw) { call_guest_cleanup(c, CXX_THROW, N(P64(exc_object), TI_BAD_ALLOC), count_cleanup, &CLEANUPS); }
// D3DCompile's include handler throwing
HOST(seh_test, inc_open) { call_guest(c, CXX_THROW, N(P64(exc_object), TI_BAD_ALLOC)); }
static int log_is(int i, const char *h, uint32_t code, uint32_t flags) {
    return i < NLOG && !strcmp(LOG[i].h, h) && LOG[i].code == code && LOG[i].flags == flags;
}
static void dump_log(void) {
    for (int i = 0; i < NLOG; i++) printf("     %s %#x flags %#x frame %#llx scope %u\n", LOG[i].h, LOG[i].code, LOG[i].flags, (unsigned long long)LOG[i].frame, LOG[i].scope);
}
// _Cnd_wait's other thread: once the waiter has let the mutex go (inside the wait), it takes and drops the lock, then
// wakes the condition variable (TODO 9c)
static uint64_t CW_MTX, CW_COND;
static int cw_saw_free;
static void *cnd_waker(void *arg) {
    (void)arg;
    static CPU c2;
    rt_thread_init(&c2);
    for (int i = 0; i < 400 && !cw_saw_free; i++) {
        usleep(5000);
        if ((uint32_t)call_guest(&c2, rt_thunk("kernel32.dll", "TryAcquireSRWLockExclusive"), 1, (uint64_t[]){CW_MTX + 0x10}))
            cw_saw_free = 1, call_guest(&c2, rt_thunk("kernel32.dll", "ReleaseSRWLockExclusive"), 1, (uint64_t[]){CW_MTX + 0x10});
    }
    call_guest(&c2, rt_thunk("kernel32.dll", "WakeAllConditionVariable"), 1, (uint64_t[]){CW_COND + 8});
    return NULL;
}
static void on_alarm(int s) { (void)s; printf("FAIL timed out (D3DCompile waiting for a helper?)\n"); _exit(3); }

int main(int argc, char **argv) {
    const char *dir = getenv("AS64_DIR");
    char path[4096];
    snprintf(path, sizeof path, "%s/as64.exe", dir && *dir ? dir : "game");
    // the children below end in unhandled exceptions, which rt_crash_event records under $HOME/Library/Logs: a HOME
    // of its own, so the user's events.tsv (AS64's previous-run notice) never gets these test crashes
    static char home[] = "/tmp/seh_test_home.XXXXXX";
    if (!mkdtemp(home)) { perror("mkdtemp"); return 2; }
    setenv("HOME", home, 1);
    rt_init();
    rt_map_pe(path, EXE_BASE);
    rt_process_init(EXE_BASE);
    rt_thread_init(&C);
    rt_import_alias = crt_alias;
    rt_bind_imports(EXE_BASE);
    crt_init(argc, argv, path);
    // IAT binding (rt.c guest_imp): the exe's host imports are bound; the rest of this test runs lifted code through them
    printf("direct import slots %d\n", rt_imp_bound);
    CHECK("IAT binding: host imports bound for direct calls", rt_imp_bound > 300, 1);

    // the Rtl helpers
    uint64_t base = 0;
    uint64_t fe = K("RtlLookupFunctionEntry", N(SET_THREAD_NAME + 0x20, P64(&base), 0));
    CHECK("RtlLookupFunctionEntry: SetThreadName's entry, image base", fe && rd32(fe) == (uint32_t)(SET_THREAD_NAME - EXE_BASE) && base == EXE_BASE, 1);
    CHECK("RtlLookupFunctionEntry outside any image -> 0", K("RtlLookupFunctionEntry", N(0x1000, P64(&base), 0)), 0);
    CHECK("RtlPcToFileHeader", K("RtlPcToFileHeader", N(LOAD_MSG_SET, P64(&base))) == EXE_BASE && base == EXE_BASE, 1);
    {
        _Alignas(16) uint8_t ctx[0x4d0] = {0};
        static uint64_t stack[16];
        uint64_t s = P64(stack), data = 0, frame = 0, h;
        stack[5] = 0x140000123ull;  // [rsp + 0x28]: the return address
        fe = K("RtlLookupFunctionEntry", N(TRY_UNPACK, P64(&base), 0));
        wr64(P64(ctx) + 0x98, s);
        h = K("RtlVirtualUnwind", N(1, base, TRY_UNPACK + 9, fe, P64(ctx), P64(&data), P64(&frame), 0));
        CHECK("RtlVirtualUnwind after the call: its __C_specific_handler, rip, rsp, frame",
              h == 0x140fb1ad0ull && data && rd64(P64(ctx) + 0xf8) == stack[5] && rd64(P64(ctx) + 0x98) == s + 0x30 && frame == s, 1);
        wr64(P64(ctx) + 0x98, s), h = 1;
        h = K("RtlVirtualUnwind", N(1, base, TRY_UNPACK + 0xd, fe, P64(ctx), P64(&data), P64(&frame), 0));
        CHECK("  in the epilog (add rsp,28 / ret): no handler, same caller", h == 0 && rd64(P64(ctx) + 0xf8) == stack[5] && rd64(P64(ctx) + 0x98) == s + 0x30, 1);
        wr64(P64(ctx) + 0x98, s + 0x28);
        h = K("RtlVirtualUnwind", N(1, base, TRY_UNPACK, fe, P64(ctx), P64(&data), P64(&frame), 0));
        CHECK("  at the start (prolog offset 0): no handler, rip = [rsp]", h == 0 && rd64(P64(ctx) + 0xf8) == stack[5] && rd64(P64(ctx) + 0x98) == s + 0x30, 1);
    }
    {   // chained unwind info (teftiş 3 k10), built in memory: parent [0x100,0x200) prolog "push rbx" (code at offset 2),
        // a chained part [0x200,0x280) whose own prolog allocates 16 bytes (code at offset 4); code bytes are nops
        _Alignas(16) static uint8_t img[0x800];
        _Alignas(16) uint8_t ctx[0x4d0] = {0};
        static uint64_t stk[8];
        uint64_t b = P64(img), data = 0, frame = 0;
        memset(img, 0x90, sizeof img);
        static const uint8_t parent[8] = {1, 2, 1, 0, 2, 0x30, 0, 0};             // v1, prolog 2, 1 code: off 2 PUSH_NONVOL rbx
        static const uint8_t child[8] = {1 | 4 << 3, 4, 1, 0, 4, 0x12, 0, 0};    // v1 CHAININFO, prolog 4: off 4 ALLOC_SMALL 16
        memcpy(img + 0x400, parent, 8), memcpy(img + 0x500, child, 8);
        uint32_t chain[3] = {0x100, 0x200, 0x400}, fe2[3] = {0x200, 0x280, 0x500};
        memcpy(img + 0x508, chain, 12), memcpy(img + 0x600, fe2, 12);
        stk[0] = 0xb0b, stk[1] = 0x1401234ull;  // at the chained part's start: [rsp] saved rbx, then the return address
        wr64(P64(ctx) + 0x98, P64(stk));
        uint64_t h = K("RtlVirtualUnwind", N(1, b, b + 0x200, b + 0x600, P64(ctx), P64(&data), P64(&frame), 0));
        CHECK("chained part at its start: its alloc not done, the parent's push undone (rbx, rip, rsp)",
              h == 0 && rd64(P64(ctx) + 0x90) == 0xb0b && rd64(P64(ctx) + 0xf8) == stk[1] && rd64(P64(ctx) + 0x98) == P64(stk) + 16, 1);
        stk[2] = 0xb0b, stk[3] = 0x1401234ull;  // past its prolog: 16 allocated bytes first
        wr64(P64(ctx) + 0x98, P64(stk)), wr64(P64(ctx) + 0x90, 0);
        h = K("RtlVirtualUnwind", N(1, b, b + 0x210, b + 0x600, P64(ctx), P64(&data), P64(&frame), 0));
        CHECK("  past its prolog: alloc and push undone",
              h == 0 && rd64(P64(ctx) + 0x90) == 0xb0b && rd64(P64(ctx) + 0xf8) == stk[3] && rd64(P64(ctx) + 0x98) == P64(stk) + 32, 1);
    }

    // __except: the filter accepts, __C_specific_handler unwinds to the __except body (a landing)
    uint64_t n0 = seh_resumes, sp0 = C.rsp;
    G(SET_THREAD_NAME, 0xffffffffull, P64("seh test"));
    CHECK("SetThreadName: RaiseException caught by its __except (one resume)", seh_resumes - n0, 1);
    CHECK("  rsp back", C.rsp, sp0);

    // setjmp/longjmp: luaD_throw -> longjmp -> RtlUnwind(STATUS_LONGJUMP) through a host frame to the setjmp
    static uint8_t L[0x400];
    n0 = seh_resumes;
    uint64_t r = G(RAWRUNPROTECTED, P64(L), rt_thunk("seh_test.dll", "lua_f"), 0);
    CHECK("luaD_rawrunprotected: the status luaD_throw set", (uint32_t)r, 7);
    CHECK("  one resume, L->errorJmp restored", seh_resumes - n0 == 1 && rd64(P64(L) + 0x70) == 0, 1);
    r = G(RAWRUNPROTECTED, P64(L), rt_thunk("seh_test.dll", "lua_f"), 0);
    CHECK("  again (a second longjmp to a new frame)", (uint32_t)r, 7);

    // C++: throw std::bad_alloc from the allocator; catch (...) returns 0
    CHECK("__vcrt_initialize", (uint8_t)G(VCRT_INITIALIZE, 0), 1);
    static uint64_t vt[4], mm[1];
    vt[2] = rt_thunk("seh_test.dll", "allocate");
    mm[0] = P64(vt);
    wr64(FG_MEMORY_MANAGER, P64(mm));
    static uint64_t pvt[2], ph[1];
    pvt[1] = rt_thunk("seh_test.dll", "panic");
    ph[0] = P64(pvt);
    wr64(FG_USER_PANIC_HANDLER, P64(ph));
    throw_info = TI_BAD_ALLOC;
    n0 = seh_resumes;
    r = G(LOAD_MSG_SET, P64(u"en_US"));
    CHECK("loadAMsgSet: bad_alloc thrown, caught by catch (...) (it panics), returns 0", thrown == 1 && panics == 1 && r == 0, 1);
    CHECK("  one resume", seh_resumes - n0, 1);
    r = G(LOAD_MSG_SET, P64(u"en_US"));
    CHECK("  again", thrown == 2 && r == 0, 1);
    // TODO 30: StackWalk64 + SymFromAddr on this thread's own stack, from inside the allocator loadAMsgSet calls
    {
        CHECK("dbghelp: LoadLibraryW + GetProcAddress(StackWalk64)",
              K("GetProcAddress", N(K("LoadLibraryW", N(P64(u"dbghelp.dll"))), P64("StackWalk64"))), DH("StackWalk64"));
        CHECK("  SymInitialize, then a second one fails", (uint32_t)G(DH("SymInitialize"), ~0ull, 0, 1) == 1 &&
              (uint32_t)G(DH("SymInitialize"), ~0ull, 0, 1) == 0, 1);
        WALK = 1;
        r = G(LOAD_MSG_SET, P64(u"en_US"));
        WALK = 0;
        int named = 0;
        for (int i = 0; i < W_N && i < 3; i++) named |= !strcmp(W_NAME[i], "xercesc_3_3::XMLPlatformUtils::loadAMsgSet");
        CHECK("StackWalk64 (own thread, no read routine): loadAMsgSet's frame named by SymFromAddr, the walk ends, AddrReturn = next PC",
              thrown == 3 && r == 0 && W_N >= 1 && W_N < 16 && named && (W_N == 1 || W_RET[0] == W_PC[1]), 1);
        int fake = 0;
        for (int i = 0; i < W_N; i++) fake |= W_PC[i] == 0x0badc0de0badc0deull;
        CHECK("  no GUEST_RET pseudo-frame (host frames are passed, as dbghelp walks native frames)", fake, 0);
        thrown = 2;  // the checks below count from the two throws above
    }

    // a callback boundary (host.h call_guest_boundary, teftiş 3 k13): an exception nothing below it catches ends there
    uint64_t sp1 = C.rsp;
    C.rbx = 0x1234;
    r = call_guest_boundary(&C, CXX_THROW, N(P64(exc_object), TI_BAD_ALLOC));
    CHECK("callback boundary: an uncaught C++ throw is swallowed, returns 0, rsp and rbx as before", r == 0 && C.rsp == sp1 && C.rbx == 0x1234, 1);
    r = G(LOAD_MSG_SET, P64(u"en_US"));
    CHECK("  exceptions still caught after it", thrown == 3 && r == 0, 1);

    // ---- TODO 37
    n0 = seh_resumes;
    for (int i = 0; i < 40; i++) G(SET_THREAD_NAME, 0xffffffffull, P64("seh test"));
    CHECK("40 exceptions caught by __except in a row (handler calls abandoned by the unwind dropped)", seh_resumes - n0, 40);
    RAISE = rt_thunk("kernel32.dll", "RaiseException");
    fake_image();
    NLOG = 0;
    r = call_guest_boundary(&C, rt_thunk("seh_test.dll", "chain_ab"), 0, NULL);
    CHECK("collided unwind (boundary): E2 raised in A's termination handler is swallowed, returns 0", r == 0 && C.rsp == sp1, 1);
    int ok = NLOG == 6 && log_is(0, "B", 0xe0000001u, 0) && log_is(1, "A", 0xe0000001u, 2) && log_is(2, "A", 0xe0000002u, 0) &&
             LOG[2].scope == 7 && log_is(3, "B", 0xe0000002u, 0) && log_is(4, "A", 0xe0000002u, 0x42) && LOG[4].scope == 7 &&
             log_is(5, "B", 0xe0000002u, 2) && LOG[4].frame == LOG[1].frame;
    CHECK("  E2's search and unwind go on at A (its scope index 7, COLLIDED_UNWIND), skipping the dead frames", ok, 1);
    if (!ok) dump_log();
    NLOG = 0, n0 = seh_resumes;
    r = G(RAWRUNPROTECTED, P64(L), rt_thunk("seh_test.dll", "lua_l"), 0);
    ok = (uint32_t)r == 8 && seh_resumes - n0 == 1 && NLOG == 2 && log_is(0, "L", 0x80000026u, 2) && log_is(1, "L", 0x80000026u, 0x42);
    CHECK("collided unwind (RtlUnwind): a longjmp from a termination handler takes over, its handler again with COLLIDED_UNWIND", ok, 1);
    if (!ok) dump_log();
    NLOG = 0;
    G(rt_thunk("seh_test.dll", "chain_n"));
    ok = NLOG == 3 && log_is(0, "N1", 0xe0000003u, 0) && log_is(1, "N2", 0xe0000003u, 0x10) && log_is(2, "N3", 0xe0000003u, 0);
    CHECK("handler returns ExceptionNestedException: NESTED_CALL up to the frame it names (N2), then clear", ok, 1);
    if (!ok) dump_log();
    NLOG = 0;
    G(rt_thunk("seh_test.dll", "chain_m"));
    ok = NLOG == 4 && log_is(0, "M1", 0xe0000004u, 0) && log_is(1, "M2", 0xe0000004u, 0) && log_is(2, "M1", 0xe0000005u, 0x10) &&
         log_is(3, "M2", 0xe0000005u, 0x10);
    CHECK("exception inside an exception handler: the frames up to and with that handler's see NESTED_CALL", ok, 1);
    if (!ok) dump_log();
    {  // StackWalk64 over a copy of a stack that is not mapped: fake frames [9] -> [10] -> [11], then return address 0
        static _Alignas(16) uint8_t ctx[0x4d0];
        COPY[0] = fake_pc(10), COPY[1] = fake_pc(11), COPY[2] = 0, COPY_LEN = 24;
        memset(ctx, 0, sizeof ctx), wr64(P64(ctx) + 0xf8, fake_pc(9)), wr64(P64(ctx) + 0x98, COPY_AT);
        int n = walk(&C, P64(ctx), 0x1234, rt_thunk("seh_test.dll", "rdcopy"));
        CHECK("StackWalk64 over a stack copy (ReadMemoryRoutine): 3 frames, their PCs and return addresses, then FALSE",
              n == 3 && W_PC[0] == fake_pc(9) && W_PC[1] == fake_pc(10) && W_PC[2] == fake_pc(11) && W_RET[0] == fake_pc(10) &&
              W_RET[1] == fake_pc(11) && W_RET[2] == 0 && COPY_READS > 0, 1);
        COPY_LEN = 8;
        memset(ctx, 0, sizeof ctx), wr64(P64(ctx) + 0xf8, fake_pc(9)), wr64(P64(ctx) + 0x98, COPY_AT);
        n = walk(&C, P64(ctx), 0x1234, rt_thunk("seh_test.dll", "rdcopy"));
        CHECK("  a read the routine refuses ends the walk (no fault): 2 frames, the second without a return address",
              n == 2 && W_PC[1] == fake_pc(10) && W_RET[1] == 0, 1);
        memset(ctx, 0, sizeof ctx), wr64(P64(ctx) + 0xf8, fake_pc(9)), wr64(P64(ctx) + 0x98, COPY_AT);
        n = walk(&C, P64(ctx), 0x1234, 0);
        CHECK("  no read routine: ReadProcessMemory's checked read of the unmapped stack fails, no fault: 1 frame", n == 1 && W_RET[0] == 0, 1);
    }
    NLOG = 0;
    G(rt_thunk("seh_test.dll", "chain_k"));
    CHECK("CONTINUE_EXECUTION with Rbx/R12 edited in the CONTEXT: RaiseException returns with them, rsp past its return address",
          NLOG == 1 && log_is(0, "K", 0xe0000007u, 0) && K_RBX == 0x5ca1ab1e5ca1ab1eull && K_R12 == 0x1212 && K_SP == 0, 1);
    CLEANUPS = 0;
    r = call_guest_boundary(&C, rt_thunk("seh_test.dll", "cl_throw"), 0, NULL);
    call_guest_cleanup(&C, rt_thunk("seh_test.dll", "nop"), 0, NULL, count_cleanup, &CLEANUPS);
    CHECK("host frame cleanup: run once by the unwind passing it, not on a normal return", r == 0 && CLEANUPS == 1, 1);
    {
        static uint64_t vti[2], inc[1];
        static const char src[] = "#include \"x.h\"\nfloat4 main() : SV_Target { return 0; }\n";
        static const char plain[] = "float4 main() : SV_Target { return 1; }\n";
        vti[0] = vti[1] = rt_thunk("seh_test.dll", "inc_open"), inc[0] = P64(vti);
        uint64_t code = 0, err = 0, d3dc = rt_thunk("d3dcompiler_47.dll", "D3DCompile");
        signal(SIGALRM, on_alarm);
        alarm(300);
        int swallowed = 0;
        for (int i = 0; i < 9; i++)
            swallowed += call_guest_boundary(&C, d3dc, N(P64(src), sizeof src - 1, P64("t.hlsl"), 0, P64(inc), P64("main"), P64("ps_4_0"), 0, 0, P64(&code), P64(&err))) == 0;
        uint32_t hr = (uint32_t)G(d3dc, P64(plain), sizeof plain - 1, P64("p.hlsl"), 0, 0, P64("main"), P64("ps_4_0"), 0, 0, P64(&code), P64(&err));
        alarm(0);
        CHECK("D3DCompile: include handler threw 9 times (> MAX_HELPERS), then a compile still gets a helper: S_OK", swallowed == 9 && hr == 0 && code, 1);
    }

    // OutOfMemoryException: its catch rethrows, nothing above catches it -> the top-level filter (a child process)
    fflush(stdout);
    pid_t pid = fork();
    if (!pid) {
        K("SetUnhandledExceptionFilter", N(rt_thunk("seh_test.dll", "uef")));
        throw_info = TI_OUT_OF_MEMORY;
        G(LOAD_MSG_SET, P64(u"en_US"));
        _exit(1);  // returned: wrong
    }
    int st = 0;
    waitpid(pid, &st, 0);
    CHECK("rethrow from a catch block -> unhandled -> top-level filter with the C++ exception", WIFEXITED(st) ? WEXITSTATUS(st) : 100 + st, 9);

    // an access violation: TryUnpackInto(this, archive, folder) -> UnpackInto reads [archive + 0x20] after its
    // ifstream constructor; an unmapped archive faults there, the __except (EXCEPTION_EXECUTE_HANDLER) returns false
    static uint8_t obj[0x400];
    n0 = seh_resumes, sp0 = C.rsp;
    r = G(TRY_UNPACK, P64(obj), 0x10, 0x10);
    CHECK("access violation in lifted code -> TryUnpackInto's __except: returns false", (uint8_t)r == 0 && seh_resumes - n0 == 1, 1);
    CHECK("  rsp back", C.rsp, sp0);
    r = G(TRY_UNPACK, P64(obj), 0x10, 0x10);
    CHECK("  again (the signal handler still in place)", (uint8_t)r == 0 && seh_resumes - n0 == 2, 1);

    // an integer divide fault with no handler -> the top-level filter gets EXCEPTION_INT_DIVIDE_BY_ZERO (a child)
    fflush(stdout);
    pid = fork();
    if (!pid) {
        K("SetUnhandledExceptionFilter", N(rt_thunk("seh_test.dll", "uef")));
        static uint64_t rule[4] = {0, 0, 1, 0};  // [this + 0x10] != 0
        wr64(PERF_FREQ, 0);
        G(CAN_SEND, P64(rule));
        _exit(1);
    }
    waitpid(pid, &st, 0);
    CHECK("divide by zero -> unhandled -> top-level filter with 0xC0000094", WIFEXITED(st) ? WEXITSTATUS(st) : 100 + st, 10);

    // a stack overflow (a child): rsp a little above the stack limit, a lifted function's frame runs into the guard ->
    // EXCEPTION_STACK_OVERFLOW (not an access violation), and the top-level filter runs on the guard's freed upper half
    fflush(stdout);
    pid = fork();
    if (!pid) {
        K("SetUnhandledExceptionFilter", N(rt_thunk("seh_test.dll", "uef")));
        static uint64_t rule[4] = {0, 0, 1, 0};
        C.rsp = (rd64(C.gs_base + 0x10) + 0xc0) & ~15ull;  // CanSend's push rbx / its import call then cross the limit (less: call_guest's own push faults)
        G(CAN_SEND, P64(rule));
        _exit(1);
    }
    waitpid(pid, &st, 0);
    CHECK("stack overflow in CanSend -> 0xC00000FD (fault address in the guard) -> top-level filter on the guarantee",
          WIFEXITED(st) ? WEXITSTATUS(st) : 100 + st, 15);

    // the host stack ends first (A-Z 2026-12-07 K4; children): with the thread's signal stack the fault is handled
    // there -> EXCEPTION_STACK_OVERFLOW at an address in the host stack's guard -> the top-level filter; without it
    // (the counter-test, as before) the process dies by the signal, no filter
    for (int alt = 1; alt >= 0; alt--) {
        fflush(stdout);
        pid = fork();
        if (!pid) {
            K("SetUnhandledExceptionFilter", N(rt_thunk("seh_test.dll", "uef")));
            pthread_t t = pthread_self();
            HOST_STACK_LO = (uint64_t)(uintptr_t)pthread_get_stackaddr_np(t) - pthread_get_stacksize_np(t);
            if (alt) seh_thread_signal_stack();
            deep(0);
            _exit(1);
        }
        waitpid(pid, &st, 0);
        if (alt)
            CHECK("host stack overflow -> 0xC00000FD (address in the host guard) -> top-level filter, on the signal stack",
                  WIFEXITED(st) ? WEXITSTATUS(st) : 100 + st, 17);
        else {  // macOS ends it with SIGILL when the signal can't be delivered
            printf("     counter-test child: %s %d\n", WIFSIGNALED(st) ? "signal" : "exit", WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st));
            CHECK("  counter-test: without the signal stack the process dies by a signal, no filter", WIFSIGNALED(st), 1);
        }
    }

    // AS64's fatal error with no handler (a child): EXCEPTION_APP_ERROR 0x0BAD0001 raised as RaiseAppError does
    // (eExceptionHandler.cpp: parameters file, line, message, 0) -> the log names them
    {
        char path[] = "/tmp/seh_test_apperr.XXXXXX";
        int fd = mkstemp(path);
        fflush(stdout), fflush(stderr);
        pid = fork();
        if (!pid) {
            dup2(fd, 2);
            static uint64_t args[4];
            args[0] = P64("gem\\core\\x.cpp"), args[1] = 42, args[2] = P64("boom"), args[3] = 0;
            K("RaiseException", N(0x0bad0001, 1, 4, P64(args)));
            _exit(1);
        }
        waitpid(pid, &st, 0);
        char out[4096] = {0};
        pread(fd, out, sizeof out - 1, 0);
        close(fd), unlink(path);
        CHECK("AS64 app error 0x0BAD0001 unhandled -> logged as file:line: message", strstr(out, "AS64 error at gem\\core\\x.cpp:42: boom") != NULL, 1);
        char ev[4096] = {0};
        FILE *ef = fopen(rt_crash_event_path(), "r");
        if (ef) fread(ev, 1, sizeof ev - 1, ef), fclose(ef);
        CHECK("  and recorded as a crash event (0bad0001) in the test's own HOME", strstr(rt_crash_event_path(), home) && strstr(ev, "\t0bad0001\t"), 1);
    }

    // an invalid disposition (a child): STATUS_INVALID_DISPOSITION, noncontinuable, the first exception chained
    fflush(stdout);
    pid = fork();
    if (!pid) {
        K("SetUnhandledExceptionFilter", N(rt_thunk("seh_test.dll", "uef")));
        G(rt_thunk("seh_test.dll", "chain_i"));
        _exit(1);
    }
    waitpid(pid, &st, 0);
    CHECK("handler disposition 7 -> STATUS_INVALID_DISPOSITION (noncontinuable, ExceptionRecord the first) -> top-level filter",
          WIFEXITED(st) ? WEXITSTATUS(st) : 100 + st, 11);

    // the DLL CRT imports crt_dll.c implements on the exe's CRT (TODO 9c)
    {
        // shortcut: _tzset itself isn't run here: the exe's own __tzset faults in this harness too (tzset_from_system_nolock,
        // after GetTimeZoneInformation; the CRT here is only partly started), so it needs a fuller CRT start or a game run
        uint64_t filt = rt_thunk("api-ms-win-crt-runtime-l1-1-0.dll", "_seh_filter_dll");
        static uint64_t rec[19], ctx[160], ptrs[2];
        ptrs[0] = P64(rec), ptrs[1] = P64(ctx);
        CHECK("_seh_filter_dll(access violation): EXCEPTION_CONTINUE_SEARCH", (uint32_t)G(filt, 0xC0000005u, P64(ptrs)), 0);
        CHECK("_seh_filter_dll(C++ exception) -> _seh_filter_exe: EXCEPTION_CONTINUE_SEARCH", (uint32_t)G(filt, 0xE06D7363u, P64(ptrs)), 0);
        C.xmm[0] = (Xmm){.f32 = {0.5f}};
        G(rt_thunk("api-ms-win-crt-math-l1-1-0.dll", "tanhf"));
        CHECK("tanhf(0.5)", C.xmm[0].f32[0] == tanhf(0.5f) && C.xmm[0].f32[0] > 0.46f && C.xmm[0].f32[0] < 0.47f, 1);

        // the msvcp140 throwers bind to the exe's own (tools/crt_alias.py SAME), lifted
        uint64_t xlen = crt_alias("MSVCP140.dll", "?_Xlength_error@std@@YAXPEBD@Z"), tce = crt_alias("MSVCP140.dll", "?_Throw_Cpp_error@std@@YAXH@Z");
        CHECK("crt_alias ?_Xlength_error -> as64.exe std::_Xlength_error", xlen, 0x140fa94b0ull);
        CHECK("crt_alias ?_Throw_Cpp_error -> as64.exe std::_Throw_Cpp_error", tce, 0x140fae730ull);
        CHECK("  both in FN_TABLE", rt_lookup(xlen) && rt_lookup(tce), 1);
        for (int k = 0; k < 2; k++) {  // each throws a C++ exception: nothing catches it -> the top-level filter (a child)
            fflush(stdout);
            pid_t pid = fork();
            if (!pid) {
                K("SetUnhandledExceptionFilter", N(rt_thunk("seh_test.dll", "uef")));
                // std::string's long message: the game's allocator, which the game sets up (not this test): a malloc one
                static uint64_t vt[8], obj;
                vt[4] = rt_thunk("seh_test.dll", "galloc"), vt[6] = rt_thunk("seh_test.dll", "gfree"), obj = P64(vt);
                wr64(CORE_ALLOCATOR, P64(&obj));
                if (k) G(tce, 5 /* resource_deadlock_would_occur */); else G(xlen, P64("string too long"));
                _exit(1);
            }
            int st = 0;
            waitpid(pid, &st, 0);
            CHECK(k ? "  _Throw_Cpp_error(5) -> C++ exception -> top-level filter" : "  _Xlength_error -> C++ exception -> top-level filter",
                  WIFEXITED(st) ? WEXITSTATUS(st) : 100 + st, 9);
        }

        // __stdio_common_vswprintf as icuin77's _snwprintf(buf, 32, ...) calls it: LEGACY_VSPRINTF_NULL_TERMINATION
        uint64_t vsw = rt_thunk("api-ms-win-crt-stdio-l1-1-0.dll", "__stdio_common_vswprintf");
        static uint16_t wb[40];
        static uint64_t va[2];
        static const struct { const uint16_t *fmt; uint64_t arg; const uint16_t *want; } pf[] = {
            {(const uint16_t *)u"%I32d", 12345, (const uint16_t *)u"12345"}, {(const uint16_t *)u"%I64d", (uint64_t)-1234567890123ll, (const uint16_t *)u"-1234567890123"},
            {(const uint16_t *)u"%.16f", 0x3fe0000000000000ull /* 0.5 */, (const uint16_t *)u"0.5000000000000000"}};
        for (int k = 0; k < 3; k++) {
            for (int i = 0; i < 40; i++) wb[i] = 0xbeef;
            va[0] = pf[k].arg;
            int r = (int)(uint32_t)G(vsw, 1, P64(wb), 32, P64(pf[k].fmt), 0, P64(va));
            int n = 0;
            while (pf[k].want[n]) n++;
            char name[64];
            snprintf(name, sizeof name, "__stdio_common_vswprintf format %d: text, NUL, count", k);
            CHECK(name, r == n && !memcmp(wb, pf[k].want, 2 * (size_t)n + 2) && wb[n + 1] == 0xbeef, 1);
        }
        for (int i = 0; i < 40; i++) wb[i] = 0xbeef;
        va[0] = 0x7e37e43c8800759cull;  // 1e300: 317 characters into 32 (the 32nd digit is a 4)
        int r = (int)(uint32_t)G(vsw, 1, P64(wb), 32, P64(u"%.16f"), 0, P64(va));
        CHECK("  too long for 32: -1, 32 characters, no NUL, nothing past", r == -1 && wb[0] == '1' && wb[31] == '4' && wb[32] == 0xbeef, 1);
        va[0] = 12345;
        r = (int)(uint32_t)G(vsw, 1, 0, 0, P64(u"%I32d"), 0, P64(va));
        CHECK("  NULL buffer, count 0: the length needed", r, 5);

        // _Cnd_wait: releases the mutex while waiting, owns it again (owner, count) when woken
        static _Alignas(16) uint8_t mtx[0x50], cond[0x10];
        memset(mtx, 0, sizeof mtx), memset(cond, 0, sizeof cond);
        wr32(P64(mtx), 1);  // _Mtx_plain
        CW_MTX = P64(mtx), CW_COND = P64(cond);
        G(0x140faf3e0ull /* the exe's _Mtx_lock */, P64(mtx));
        uint32_t tid = (uint32_t)K("GetCurrentThreadId", 0, NULL);
        pthread_t th;
        pthread_create(&th, NULL, cnd_waker, NULL);
        uint32_t rc = (uint32_t)G(rt_thunk("MSVCP140.dll", "_Cnd_wait"), P64(cond), P64(mtx));
        pthread_join(th, NULL);
        CHECK("_Cnd_wait: the waker took the free mutex, then woke it: returns 0", rc == 0 && cw_saw_free, 1);
        CHECK("  owner and count back", rd32(P64(mtx) + 0x48) == tid && rd32(P64(mtx) + 0x4c) == 1, 1);
        CHECK("  the SRW lock held again", (uint32_t)K("TryAcquireSRWLockExclusive", N(P64(mtx) + 0x10)), 0);
        G(0x140faf470ull /* _Mtx_unlock */, P64(mtx));
        CHECK("  _Mtx_unlock after it frees the lock", (uint32_t)K("TryAcquireSRWLockExclusive", N(P64(mtx) + 0x10)), 1);
    }

    // RtlUnwindEx to a frame not on the stack (a child): STATUS_INVALID_UNWIND_TARGET, noncontinuable, nothing chained (teftiş k4)
    fflush(stdout);
    pid = fork();
    if (!pid) {
        K("SetUnhandledExceptionFilter", N(rt_thunk("seh_test.dll", "uef")));
        G(rt_thunk("seh_test.dll", "unwind_bad"));
        _exit(1);
    }
    waitpid(pid, &st, 0);
    CHECK("RtlUnwindEx target frame not on the stack -> STATUS_INVALID_UNWIND_TARGET (noncontinuable, no record chained: RtlRaiseStatus) -> top-level filter",
          WIFEXITED(st) ? WEXITSTATUS(st) : 100 + st, 13);

    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails != 0;
}
