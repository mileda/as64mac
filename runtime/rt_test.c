// rt.c self-test (docs/TODO.md 6): map as64.exe at its base, bind imports to thunks, check rt_lookup against FN_TABLE,
// then call a few lifted CRT leaf functions the Windows x64 way (rcx/rdx/r8/r9, xmm0) and check their results.
//   MAIN=runtime/rt_test.c OUT=build/rt_test sh tools/build_launcher.sh && build/rt_test game/as64.exe
#include "proc.h"
#include "rt.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t STACK[1 << 20] __attribute__((aligned(16)));
static uint64_t TEB;  // rt_thread_init's
static int FAILS;

// Call guest function `addr` with up to 4 integer arguments; the return address is a sentinel nothing jumps to.
static CPU call(uint64_t addr, uint64_t a, uint64_t b, uint64_t c3, uint64_t d, Xmm x0, Xmm x1) {
    CPU c;
    memset(&c, 0, sizeof c);
    c.rcx = a, c.rdx = b, c.r8 = c3, c.r9 = d;
    c.xmm[0] = x0, c.xmm[1] = x1;
    c.mxcsr = START_MXCSR, c.fpu_cw = START_FPU_CW;
    c.gs_base = TEB;
    uint64_t sp = (uint64_t)(uintptr_t)(STACK + sizeof STACK - 0x100);  // 16-aligned; minus the return address below
    sp -= 8;
    wr64(sp, 0x5e5e5e5e5e5e5e5eull);
    c.rsp = sp;
    GuestFn f = rt_lookup(addr);
    if (!f) { printf("FAIL no function at %#llx\n", (unsigned long long)addr); exit(1); }
    f(&c);
    if (c.rsp != sp + 8) printf("FAIL %#llx: rsp %#llx after return, want %#llx\n", (unsigned long long)addr,
                                (unsigned long long)c.rsp, (unsigned long long)(sp + 8)), FAILS++;
    return c;
}
static CPU call_i(uint64_t addr, uint64_t a, uint64_t b, uint64_t c3) { Xmm z = {{0}}; return call(addr, a, b, c3, 0, z, z); }

static void check(const char *what, int ok) {
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    FAILS += !ok;
}

#define G(rva) (0x140000000ull + (rva))  // build/syms.tsv
enum { STRLEN = 0x100f370, MEMCMP = 0x100ee30, STRCMP = 0x100f4c0, MEMSET = 0x100ef30, SQRT = 0xff8480, SINF = 0x1009440,
       POWF = 0x1007ca0, CONTROL87 = 0xfd8b90, DYN_TLS_INIT = 0xfaff20,
       CRC32 = 0xfa72d0, CRC32_IMPL = 0x134b000, CRC32_PCLMUL_AVX = 0xfa6240, CPU_FEATURES = 0x13dca28 };

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: rt_test path/to/as64.exe\n"); return 2; }
    rt_init();
    uint64_t entry = rt_map_pe(argv[1], 0x140000000ull);
    printf("mapped, entry %#llx, %d imports bound to thunks\n", (unsigned long long)entry, rt_bind_imports(0x140000000ull));

    rt_process_init(0x140000000ull);
    static CPU th;
    TEB = rt_thread_init(&th);
    check("thread start state: MXCSR 0x1f80, x87 CW 0x27F, rsp 16-aligned, 32 bytes below the stack top",
          th.mxcsr == 0x1f80 && th.fpu_cw == 0x27f && th.rsp == rd64(TEB + TEB_STACK_BASE) - 0x20 && !(th.rsp & 15));
    check("TEB: Self, PEB, stack bounds, tid; PEB image base", rd64(TEB + TEB_SELF) == TEB && rd64(TEB + TEB_PEB) == PEB_ADDR &&
          rd64(TEB + TEB_STACK_BASE) - rd64(TEB + TEB_STACK_LIMIT) == STACK_SIZE && rd64(TEB + TEB_TID) == THREAD_TID(0) &&
          rd64(PEB_ADDR + PEB_IMAGE_BASE) == 0x140000000ull);
    uint64_t tlsdir = 0x140000000ull + rd32(0x140000000ull + rd32(0x14000003cull) + 24 + 112 + 72);
    uint64_t block = rd64(rd64(TEB + TEB_TLS_POINTER));
    check("static TLS: index 0 written, block 0 a copy of the template",
          rd32(rd64(tlsdir + 16)) == 0 && block && !memcmp((void *)(uintptr_t)block, (void *)(uintptr_t)rd64(tlsdir),
                                                            rd64(tlsdir + 8) - rd64(tlsdir)));
    // Windows x64: _control87(0, 0) at thread start is _CW_DEFAULT without _PC_53 (no precision control on x64)
    check("_control87(0, 0) == 0x8001f on a new thread (eScene::SyncCheck fpu_state)",
          (uint32_t)call_i(G(CONTROL87), 0, 0, 0).rax == 0x8001f);
    // __dyn_tls_init (TLS callback 2 of 4, DLL_THREAD_ATTACH): reads gs:[0x58][tls_index] + 0x10, sets the byte to 1.
    // All four through rt_tls_callbacks need kernel32 (mi_tls_attach: AcquireSRWLockExclusive), stage 3.
    call_i(G(DYN_TLS_INIT), 0x140000000ull, 2, 0);
    check("__dyn_tls_init marked this thread's static TLS block (gs:[0x58] path)", rd8(block + 0x10) == 1);

    int bad = 0;
    for (int i = 0; i < FN_COUNT; i++) bad += rt_lookup(FN_TABLE[i].addr) != FN_TABLE[i].fn;
    check("rt_lookup finds every FN_TABLE entry", !bad);
    check("rt_lookup: no function inside a function body, none outside the range",
          !rt_lookup(G(STRLEN) + 1) && !rt_lookup(0x100000000ull) && !rt_lookup(LOOKUP_HI));

    static char s[64] = "hello, as64mac";
    uint64_t sp = (uint64_t)(uintptr_t)s;
    check("strlen", call_i(G(STRLEN), sp, 0, 0).rax == strlen(s));
    static char t[64] = "hello, as64maC";
    CPU r = call_i(G(MEMCMP), sp, (uint64_t)(uintptr_t)t, 14);
    check("memcmp sign", (int32_t)r.rax > 0);
    check("memcmp equal", (int32_t)call_i(G(MEMCMP), sp, (uint64_t)(uintptr_t)t, 13).rax == 0);
    check("strcmp", (int32_t)call_i(G(STRCMP), (uint64_t)(uintptr_t)t, sp, 0).rax < 0);
    static uint8_t buf[300];
    memset(buf, 0, sizeof buf);
    call_i(G(MEMSET), (uint64_t)(uintptr_t)(buf + 3), 0xab, 257);
    int ok = buf[2] == 0 && buf[260] == 0;
    for (int k = 3; k < 260; k++) ok &= buf[k] == 0xab;
    check("memset 257 bytes at an odd address", ok);

    Xmm x = {{0}}, y = {{0}};
    x.f64[0] = 2.0;
    r = call(G(SQRT), 0, 0, 0, 0, x, y);
    check("sqrt(2.0) == host sqrt (correctly rounded)", r.xmm[0].f64[0] == sqrt(2.0));
    float in[] = {0.5f, 1.0f, -2.75f, 100.0f, 1e-3f};
    for (unsigned k = 0; k < sizeof in / sizeof *in; k++) {
        x.f32[0] = in[k];
        r = call(G(SINF), 0, 0, 0, 0, x, y);
        float got = r.xmm[0].f32[0], want = sinf(in[k]);
        printf("     sinf(%g) = %.9g (%#x), host %.9g\n", in[k], got, f32_bits(got), want);
        check("sinf within 1 ulp of the host", fabsf(got - want) <= fabsf(nextafterf(want, INFINITY) - want));
    }
    x.f32[0] = 2.0f, y.f32[0] = 10.0f;
    check("powf(2, 10) == 1024", call(G(POWF), 0, 0, 0, 0, x, y).xmm[0].f32[0] == 1024.0f);
    x.f32[0] = 1.5f, y.f32[0] = 2.5f;
    r = call(G(POWF), 0, 0, 0, 0, x, y);
    printf("     powf(1.5, 2.5) = %.9g (%#x), host %.9g\n", r.xmm[0].f32[0], f32_bits(r.xmm[0].f32[0]), powf(1.5f, 2.5f));

    // docs/TODO.md 70: libdeflate's dispatcher must pick the PCLMUL/AVX crc32, never the untranslated AVX-512 ones
    // (they need XCR0 & 0xe6 == 0xe6; our xgetbv gives 7) — the first call resolves crc32_impl.
    check("libdeflate_crc32(\"123456789\") == 0xcbf43926",
          (uint32_t)call_i(G(CRC32), 0, (uint64_t)(uintptr_t)"123456789", 9).rax == 0xcbf43926u);
    printf("     libdeflate cpu features %#x, crc32_impl %#llx\n", rd32(G(CPU_FEATURES)),
           (unsigned long long)rd64(G(CRC32_IMPL)));
    check("libdeflate crc32 dispatch chose crc32_x86_pclmulqdq_avx (not vpclmulqdq_avx512)",
          rd64(G(CRC32_IMPL)) == G(CRC32_PCLMUL_AVX) && !(rd32(G(CPU_FEATURES)) & 0x1e0));

    printf(FAILS ? "%d FAILED\n" : "all passed\n", FAILS);
    return FAILS != 0;
}
