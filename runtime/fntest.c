// Function-level difference test (docs/TODO.md 6a): whole guest functions of as64.exe run from the same inputs as real
// x86-64 (this file built for x86_64 and run under Rosetta 2, the exe's own code in an executable mapping, called through
// ms_abi pointers) and as the lifted C (built for arm64 with rt.c and build/as64/obj), results compared by tools/fntest.py.
// A call that reaches an import (the CRT's errno / error paths: no kernel32 yet) stops and is reported as such, on both
// sides alike. __use_fma3_lib = 0, as the game sets it (_set_FMA3_enable(0)): the SSE2 paths Windows players run;
// __fma3_is_available = 1, as the CRT finds it in the game (cpuid_fixed has FMA3, AVX and OSXSAVE).
//   fntest as64.exe tests.bin results.bin
#include "proc.h"
#include "rt.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

typedef struct { uint64_t fn; uint32_t kind, pad; uint64_t a, b; } Test;
// kind: 0 f(f32) 1 f(f32,f32) 2 f(f64) 3 f(f64,f64) 4 u32 f(u32,u32) (result: eax | x87 control word << 32)
typedef struct { uint64_t r; uint32_t status, mxcsr; } Res;  // status: 0 returned, 1 reached an import, 2 bad rsp, 3 fault

#define USE_FMA3_LIB 0x1413dd2e4ull  // build/syms.tsv: __use_fma3_lib, __fma3_is_available
#define FMA3_IS_AVAILABLE 0x1413dd2e8ull
#define USER_MATHERR 0x1413dd828ull     // written by __acrt_initialize_user_matherr (1.2.15 0x140ff0d60)
#define SECURITY_COOKIE 0x14134b140ull

static sigjmp_buf JB;

// A fault inside the guest function (a gs: read of the TEB we don't have, ...): print where once, mark the input.
#include <signal.h>
static void on_fault(int sig, siginfo_t *si, void *uc) {
#ifdef __x86_64__
    uint64_t pc = ((ucontext_t *)uc)->uc_mcontext->__ss.__rip;
#else
    uint64_t pc = ((ucontext_t *)uc)->uc_mcontext->__ss.__pc;
#endif
    static uint64_t seen[64];
    static int nseen;
    int k = 0;
    while (k < nseen && seen[k] != pc) k++;
    if (k == nseen && nseen < 64) {
        seen[nseen++] = pc;
        fprintf(stderr, "fault: signal %d at pc %#llx, address %p\n", sig, (unsigned long long)pc, si->si_addr);
    }
    siglongjmp(JB, 3);
}
static void catch_faults(void) {
    static uint8_t alt[1 << 16];
    stack_t ss = {.ss_sp = alt, .ss_size = sizeof alt};
    sigaltstack(&ss, NULL);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_fault, sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, NULL), sigaction(SIGBUS, &sa, NULL), sigaction(SIGFPE, &sa, NULL);
}

#ifdef __x86_64__
#include <xmmintrin.h>
const FnEntry FN_TABLE[1];  // rt.c's lookup is not used on this side
const int FN_COUNT = 0;

static __attribute__((ms_abi)) void import_hit(void) { siglongjmp(JB, 1); }

static void patch_iat(uint64_t base) {  // every import slot -> import_hit
    uint64_t nt = base + rd32(base + 0x3c);
    uint32_t dir = rd32(nt + 24 + 112 + 8);
    for (uint64_t d = base + dir; dir && rd32(d + 12); d += 20)
        for (uint64_t iat = base + rd32(d + 16), names = base + (rd32(d) ? rd32(d) : rd32(d + 16)); rd64(names);
             iat += 8, names += 8)
            wr64(iat, (uint64_t)(uintptr_t)import_hit);
}

static Res run(const Test *t) {
    Res r = {0, 0, 0};
    typedef float(__attribute__((ms_abi)) * F1)(float);
    typedef float(__attribute__((ms_abi)) * F2)(float, float);
    typedef double(__attribute__((ms_abi)) * D1)(double);
    typedef double(__attribute__((ms_abi)) * D2)(double, double);
    float fa, fb;
    double da, db;
    memcpy(&fa, &t->a, 4), memcpy(&fb, &t->b, 4), memcpy(&da, &t->a, 8), memcpy(&db, &t->b, 8);
    void *p = (void *)(uintptr_t)t->fn;
    int j = sigsetjmp(JB, 1);
    if (j) { _mm_setcsr(0x1f80); r.status = (uint32_t)j; return r; }
    _mm_setcsr(0x1f80);
    switch (t->kind) {
    case 0: { volatile float v = ((F1)p)(fa); memcpy(&r.r, (const void *)&v, 4); break; }
    case 1: { volatile float v = ((F2)p)(fa, fb); memcpy(&r.r, (const void *)&v, 4); break; }
    case 2: { volatile double v = ((D1)p)(da); memcpy(&r.r, (const void *)&v, 8); break; }
    case 4: {
        typedef uint32_t(__attribute__((ms_abi)) * U2)(uint32_t, uint32_t);
        uint16_t cw = START_FPU_CW;
        __asm__ volatile("fninit; fldcw %0" ::"m"(cw));
        uint32_t v = ((U2)p)((uint32_t)t->a, (uint32_t)t->b);
        __asm__ volatile("fnstcw %0" : "=m"(cw));
        r.r = v | (uint64_t)cw << 32;
        __asm__ volatile("fninit");
        break;
    }
    default: { volatile double v = ((D2)p)(da, db); memcpy(&r.r, (const void *)&v, 8); break; }
    }
    r.mxcsr = _mm_getcsr();
    _mm_setcsr(0x1f80);
    return r;
}
#else
static uint8_t STACK[1 << 20] __attribute__((aligned(16)));
static uint8_t FAKE_TEB[0x2000] __attribute__((aligned(16)));

static void import_hit(CPU *c, const char *dll, const char *name) { (void)c, (void)dll, (void)name; siglongjmp(JB, 1); }
static void bad_call(CPU *c, uint64_t target) {  // x86 faults jumping there: same status
    (void)c;
    static int said;
    if (!said++) fprintf(stderr, "fault: call to %#llx (no function)\n", (unsigned long long)target);
    siglongjmp(JB, 3);
}

static Res run(const Test *t) {
    Res r = {0, 0, 0};
    static CPU c;
    memset(&c, 0, sizeof c);
    memcpy(&c.xmm[0], &t->a, 8), memcpy(&c.xmm[1], &t->b, 8);
    c.mxcsr = 0x1f80;
    c.gs_base = (uint64_t)(uintptr_t)FAKE_TEB;
    uint64_t sp = (uint64_t)(uintptr_t)(STACK + sizeof STACK - 0x100) - 8;
    wr64(sp, 0x5e5e5e5e5e5e5e5eull);
    c.rsp = sp;
    int j = sigsetjmp(JB, 1);
    if (j) { r.status = (uint32_t)j; return r; }
    c.fpu_cw = START_FPU_CW;
    c.rcx = (uint32_t)t->a, c.rdx = (uint32_t)t->b;
    guest_call(&c, t->fn);
    r.r = t->kind < 2 ? c.xmm[0].u32[0] : t->kind == 4 ? (uint32_t)c.rax | (uint64_t)c.fpu_cw << 32 : c.xmm[0].u64[0];
    r.mxcsr = c.mxcsr;
    if (c.rsp != sp + 8) r.status = 2;
    return r;
}
#endif

int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: fntest as64.exe tests.bin results.bin\n"); return 2; }
    catch_faults();
    rt_init();
    rt_map_pe(argv[1], 0x140000000ull);
#ifdef __x86_64__
    uint64_t len = (rd32(0x140000000ull + rd32(0x14000003cull) + 24 + 56) + 0x3fffull) & ~0x3fffull;
    if (mprotect((void *)0x140000000ull, len, PROT_READ | PROT_WRITE | PROT_EXEC)) { perror("mprotect"); return 2; }
    patch_iat(0x140000000ull);
#else
    rt_bind_imports(0x140000000ull);
    rt_on_missing_import = import_hit;
    rt_on_bad_call = bad_call;
#endif
    wr32(USE_FMA3_LIB, 0), wr32(FMA3_IS_AVAILABLE, 1);  // the game's state: cpuid_fixed reports FMA3, it turns the lib off
    // CRT startup's __acrt_initialize_user_matherr(EncodePointer(NULL)): encoded NULL is the cookie itself. Left 0,
    // _handle_errorf decodes it to a garbage pointer and calls it.
    wr64(USER_MATHERR, rd64(SECURITY_COOKIE));
    FILE *f = fopen(argv[2], "rb");
    if (!f) { perror(argv[2]); return 2; }
    fseek(f, 0, SEEK_END);
    size_t n = (size_t)ftell(f) / sizeof(Test);
    rewind(f);
    Test *tests = malloc(n * sizeof *tests);
    Res *res = calloc(n, sizeof *res);
    if (fread(tests, sizeof *tests, n, f) != n) { perror(argv[2]); return 2; }
    fclose(f);
    for (size_t k = 0; k < n; k++) res[k] = run(&tests[k]);
    f = fopen(argv[3], "wb");
    fwrite(res, sizeof *res, n, f);
    fclose(f);
    printf("%zu tests\n", n);
    return 0;
}
