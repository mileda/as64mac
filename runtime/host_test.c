// host.h self-test (docs/TODO.md 8): host implementations declared with HOST are called through their thunks the way
// lifted guest code calls an import (arguments in rcx/rdx/r8/r9/xmm0-3 and on the stack past the shadow space, return
// address at [rsp], guest_call), and host code calls lifted as64.exe functions with call_guest, including the
// round trip host -> guest qsort -> host comparator.
//   MAIN=runtime/host_test.c OUT=build/host_test sh tools/build_launcher.sh && build/host_test game/as64.exe
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "host.h"
#include "proc.h"

#define G(rva) (0x140000000ull + (rva))  // build/syms.tsv
enum { QSORT = 0x1001480, SINF = 0x1009440, STRLEN = 0x100f370 };

static int fails;
#define CHECK(name, got, want)                                                                                         \
    do {                                                                                                               \
        uint64_t g_ = (uint64_t)(got), w_ = (uint64_t)(want);                                                          \
        printf("%-44s %s got %#llx want %#llx\n", name, g_ == w_ ? "ok  " : "FAIL", (unsigned long long)g_,            \
               (unsigned long long)w_);                                                                                \
        fails += g_ != w_;                                                                                             \
    } while (0)

static uint64_t f64_bits(double d) { uint64_t v; memcpy(&v, &d, 8); return v; }

// int64 mix(int a, double b, int64 c, float d, int64 e, double f): slots 0-5, two of them on the stack
HOST(test, mix) { ret_i64(c, (int64_t)(int32_t)ARG(0) + (int64_t)(ARG_F64(1) * 10) + (int64_t)ARG(2) +
                                 (int64_t)(ARG_F32(3) * 100) + (int64_t)ARG(4) + (int64_t)(ARG_F64(5) * 1000)); }
HOST(test, halve) { ret_f32(c, ARG_F32(0) / 2); }
// int64 vsum(int n, ...): integers, through the spilled va_list
HOST(test, vsum) {
    uint64_t va = VA_ADDR(1), s = 0;
    for (uint64_t k = 0; k < ARG(0); k++) s += rd64(va + 8 * k);
    ret_i64(c, s);
}
// double vlast(int n, ...): the n-th vararg is a double, read from its integer bits
HOST(test, vlast) { uint64_t b = ARG(ARG(0)); double d; memcpy(&d, &b, 8); ret_f64(c, d); }
HOST(test, cmp_i32) {  // qsort comparator: int (const void *, const void *)
    int32_t a = (int32_t)rd32(ARG(0)), b = (int32_t)rd32(ARG(1));
    ret_i32(c, (uint32_t)((a > b) - (a < b)));
}
HOST(test, clobber) { c->rbx = 1, c->r12 = 2; }  // a careless body: call_guest must still keep the caller's values
// Host -> guest qsort -> host comparator, from inside a host body (nested calls on the guest stack).
HOST(test, sort) {
    uint64_t a[] = {ARG(0), ARG(1), 4, rt_thunk("test.dll", "cmp_i32")};
    ret_i64(c, call_guest(c, G(QSORT), 4, a));
}

// Call test!name as lifted code would: n 8-byte slots (regs + stack), xmm for the slots in `fp` (bit mask).
static CPU C;
static uint64_t guest_calls(const char *name, int n, const uint64_t *args, unsigned fp, uint64_t *rsp_after) {
    uint64_t sp = (rd64(C.gs_base + TEB_STACK_BASE) - 0x200) & ~0xfull;  // 16-aligned at the call
    uint64_t *reg[4] = {&C.rcx, &C.rdx, &C.r8, &C.r9};
    for (int i = 0; i < n; i++) {
        if (i >= 4) wr64(sp + 8 * (uint64_t)i, args[i]);
        else if (fp >> i & 1) C.xmm[i] = (Xmm){.u64 = {args[i], 0}}, *reg[i] = 0xdeadull;
        else *reg[i] = args[i];
    }
    C.rsp = sp - 8;
    wr64(C.rsp, 0x5e5e5e5e5e5e5e5eull);
    guest_call(&C, rt_thunk("TEST.DLL", name));
    *rsp_after = C.rsp - sp;
    return C.rax;
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: host_test path/to/as64.exe\n"); return 2; }
    rt_init();
    rt_map_pe(argv[1], 0x140000000ull);
    rt_bind_imports(0x140000000ull);
    rt_process_init(0x140000000ull);
    rt_thread_init(&C);
    uint64_t rsp;

    uint64_t a6[] = {(uint64_t)-5, f64_bits(1.5), 1000000, 0, 7, f64_bits(0.25)};
    float q = 0.5f;
    uint32_t qb;
    memcpy(&qb, &q, 4);
    a6[3] = qb;
    CHECK("mix: int/double/int64/float in regs+stack", guest_calls("mix", 6, a6, 0b101010, &rsp), -5 + 15 + 1000000 + 50 + 7 + 250);
    CHECK("  rsp popped the return address only", rsp, 0);
    float h = 7.0f;
    uint32_t hb;
    memcpy(&hb, &h, 4);
    uint64_t a1[] = {hb};
    guest_calls("halve", 1, a1, 1, &rsp);
    CHECK("halve: float in xmm0 -> xmm0", C.xmm[0].f32[0] == 3.5f, 1);
    uint64_t a7[] = {6, 1, 2, 3, 40, 500, 6000};
    CHECK("vsum: varargs via VA_ADDR (regs spilled)", guest_calls("vsum", 7, a7, 0, &rsp), 1 + 2 + 3 + 40 + 500 + 6000);
    uint64_t av[] = {4, 1, 2, 3, f64_bits(-2.25)};  // the caller of a vararg puts the double in the int slot
    guest_calls("vlast", 5, av, 0, &rsp);
    CHECK("vlast: vararg double from its integer bits", C.xmm[0].f64[0] == -2.25, 1);

    static int32_t v[] = {5, -3, 99, 0, -3, 42, 7, 1 << 30, -(1 << 30), 8};
    uint64_t as[] = {(uint64_t)(uintptr_t)v, 10};
    guest_calls("sort", 2, as, 0, &rsp);
    int sorted = 1;
    for (int k = 1; k < 10; k++) sorted &= v[k - 1] <= v[k];
    CHECK("host -> guest qsort -> host comparator", sorted, 1);
    CHECK("  rsp after the nested calls", rsp, 0);

    C.rbx = 0x1111, C.r12 = 0x2222;
    uint64_t ac[] = {0};
    call_guest(&C, rt_thunk("test.dll", "clobber"), 1, ac);
    CHECK("call_guest keeps rbx/r12 over a careless callee", C.rbx == 0x1111 && C.r12 == 0x2222, 1);
    uint64_t sp0 = C.rsp;
    static char s[] = "as64mac on arm64";
    uint64_t al[] = {(uint64_t)(uintptr_t)s};
    CHECK("call_guest -> lifted strlen", call_guest(&C, G(STRLEN), 1, al), strlen(s));
    CHECK("  rsp unchanged", C.rsp, sp0);
    float x = 0.5f;
    uint32_t xb;
    memcpy(&xb, &x, 4);
    uint64_t af[] = {xb};
    call_guest(&C, G(SINF), 1, af);
    printf("     sinf(0.5) = %.9g via call_guest, host %.9g\n", C.xmm[0].f32[0], sinf(0.5f));
    CHECK("call_guest -> lifted sinf (float in xmm0)", C.xmm[0].f32[0] > 0.4794f && C.xmm[0].f32[0] < 0.4795f, 1);

    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails != 0;
}
