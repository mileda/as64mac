// Instruction test harness (tools/insntest.py). Built twice from this one file:
//   x86_64 (runs under Rosetta 2): executes each test's real instruction bytes in place, in the mapped as64.exe image;
//   arm64: runs the lifted C of the same instruction (build/insntest/tests.c, T_TABLE).
// Both read build/insntest/tests.bin, map the image at its base and a scratch area, and write results.bin.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <sys/mman.h>

static uint64_t IMG_BASE = 0x140000000ull;  // argv[5] (insntest.py --module)
#define SCR_BASE 0x200000000ull
#define SCR_SIZE 0x100000ull

typedef struct {
    uint64_t gpr[16];          // rax rcx rdx rbx rsp rbp rsi rdi r8-r15
    uint64_t flags;            // bit0 CF, 1 ZF, 2 SF, 3 OF, 4 PF
    uint32_t mxcsr, pad;
    uint8_t ymm[16][32];
} State;

typedef struct {
    uint64_t addr;
    uint32_t len, nreg;
    uint64_t reg[3];
    uint32_t rlen[3], idx;     // idx: index into T_TABLE (arm64)
    State in;
} TestRec;

typedef struct {
    State out;
    uint8_t mem[3][128];
} Result;

static void *map_fixed(uint64_t at, uint64_t size, int prot) {
    void *p = mmap((void *)at, size, prot, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    if (p != (void *)at) { perror("mmap"); exit(2); }
    return p;
}

static uint8_t *load(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); exit(2); }
    fseek(f, 0, SEEK_END);
    *n = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(*n);
    if (fread(b, 1, *n, f) != *n) exit(2);
    fclose(f);
    return b;
}

#ifdef __x86_64__
State *g_st, *g_st_out;
uint64_t g_target, g_host_rsp, g_save_rax;
uint8_t g_of, g_ah;
uint16_t g_flags_out;
void run_insn(void);
void after_insn(void);
__asm__(
    ".intel_syntax noprefix\n"
    ".globl _run_insn\n_run_insn:\n"
    "push rbx\npush rbp\npush r12\npush r13\npush r14\npush r15\n"
    "mov [rip+_g_host_rsp], rsp\n"
    // flags first (sahf goes through ah); mov, vmovdqu and ldmxcsr below leave them alone
    "movzx ecx, byte ptr [rip+_g_of]\ntest ecx, ecx\njz 1f\nmov cl, 0x7f\nadd cl, 1\njmp 2f\n1: xor ecx, ecx\n2:\n"
    "mov ah, [rip+_g_ah]\nsahf\n"
    "mov rax, [rip+_g_st]\n"
    "vmovdqu ymm0, [rax+144]\nvmovdqu ymm1, [rax+176]\nvmovdqu ymm2, [rax+208]\nvmovdqu ymm3, [rax+240]\n"
    "vmovdqu ymm4, [rax+272]\nvmovdqu ymm5, [rax+304]\nvmovdqu ymm6, [rax+336]\nvmovdqu ymm7, [rax+368]\n"
    "vmovdqu ymm8, [rax+400]\nvmovdqu ymm9, [rax+432]\nvmovdqu ymm10, [rax+464]\nvmovdqu ymm11, [rax+496]\n"
    "vmovdqu ymm12, [rax+528]\nvmovdqu ymm13, [rax+560]\nvmovdqu ymm14, [rax+592]\nvmovdqu ymm15, [rax+624]\n"
    "ldmxcsr [rax+136]\n"
    "mov rcx, [rax+8]\nmov rdx, [rax+16]\nmov rbx, [rax+24]\nmov rsp, [rax+32]\nmov rbp, [rax+40]\n"
    "mov rsi, [rax+48]\nmov rdi, [rax+56]\nmov r8, [rax+64]\nmov r9, [rax+72]\nmov r10, [rax+80]\nmov r11, [rax+88]\n"
    "mov r12, [rax+96]\nmov r13, [rax+104]\nmov r14, [rax+112]\nmov r15, [rax+120]\nmov rax, [rax]\n"
    "jmp [rip+_g_target]\n"
    ".globl _after_insn\n_after_insn:\n"
    "mov [rip+_g_save_rax], rax\nlahf\nseto al\nmov [rip+_g_flags_out], ax\n"
    "mov rax, [rip+_g_st_out]\n"
    "mov [rax+8], rcx\nmov [rax+16], rdx\nmov [rax+24], rbx\nmov [rax+32], rsp\nmov [rax+40], rbp\n"
    "mov [rax+48], rsi\nmov [rax+56], rdi\nmov [rax+64], r8\nmov [rax+72], r9\nmov [rax+80], r10\nmov [rax+88], r11\n"
    "mov [rax+96], r12\nmov [rax+104], r13\nmov [rax+112], r14\nmov [rax+120], r15\n"
    "mov rcx, [rip+_g_save_rax]\nmov [rax], rcx\n"
    "vmovdqu [rax+144], ymm0\nvmovdqu [rax+176], ymm1\nvmovdqu [rax+208], ymm2\nvmovdqu [rax+240], ymm3\n"
    "vmovdqu [rax+272], ymm4\nvmovdqu [rax+304], ymm5\nvmovdqu [rax+336], ymm6\nvmovdqu [rax+368], ymm7\n"
    "vmovdqu [rax+400], ymm8\nvmovdqu [rax+432], ymm9\nvmovdqu [rax+464], ymm10\nvmovdqu [rax+496], ymm11\n"
    "vmovdqu [rax+528], ymm12\nvmovdqu [rax+560], ymm13\nvmovdqu [rax+592], ymm14\nvmovdqu [rax+624], ymm15\n"
    "stmxcsr [rax+136]\ncld\n"
    "mov rsp, [rip+_g_host_rsp]\npop r15\npop r14\npop r13\npop r12\npop rbp\npop rbx\nvzeroupper\nret\n"
    ".att_syntax\n");

static void run(const TestRec *t, State *out) {
    uint8_t save[14], *after = (uint8_t *)(t->addr + t->len);
    memcpy(save, after, 14);
    after[0] = 0xff, after[1] = 0x25, memset(after + 2, 0, 4);  // jmp [rip+0] ; .quad after_insn
    uint64_t dst = (uint64_t)after_insn;
    memcpy(after + 6, &dst, 8);
    static State in;
    in = t->in;
    g_st = &in, g_st_out = out, g_target = t->addr;
    uint64_t f = t->in.flags;  // AH for sahf: SF bit7, ZF bit6, PF bit2, bit1 = 1, CF bit0
    g_of = (f >> 3) & 1;
    g_ah = (uint8_t)(((f >> 2) & 1) << 7 | ((f >> 1) & 1) << 6 | ((f >> 4) & 1) << 2 | 2 | (f & 1));
    run_insn();
    uint8_t ah = g_flags_out >> 8, of = g_flags_out & 1;
    out->flags = (ah & 1) | ((ah >> 6) & 1) << 1 | ((ah >> 7) & 1) << 2 | (uint64_t)of << 3 | ((ah >> 2) & 1) << 4;
    memcpy(after, save, 14);
}
#else
#include "cpu.h"
typedef void (*TestFn)(CPU *c, uint8_t *fl);
extern const TestFn T_TABLE[];
void guest_call(CPU *c, uint64_t t) { (void)c; fprintf(stderr, "guest_call %llx in a test\n", (unsigned long long)t); exit(3); }
void guest_unimpl(CPU *c, uint64_t a, const char *w) { (void)c; fprintf(stderr, "guest_unimpl %llx %s\n", (unsigned long long)a, w); exit(3); }
void guest_fastfail(CPU *c, uint64_t a) { (void)c; fprintf(stderr, "fastfail %llx\n", (unsigned long long)a); exit(3); }
void guest_div_fault(CPU *c, uint64_t a) { (void)c; fprintf(stderr, "div fault %llx\n", (unsigned long long)a); exit(3); }

static void run(const TestRec *t, State *out) {
    CPU c;
    memset(&c, 0, sizeof c);
    memcpy(&c.rax, t->in.gpr, sizeof t->in.gpr);
    for (int k = 0; k < 16; k++) memcpy(&c.xmm[k], t->in.ymm[k], 16), memcpy(&c.ymmh[k], t->in.ymm[k] + 16, 16);
    c.mxcsr = t->in.mxcsr;
    uint8_t fl[5];
    for (int k = 0; k < 5; k++) fl[k] = (t->in.flags >> k) & 1;
    T_TABLE[t->idx](&c, fl);
    memcpy(out->gpr, &c.rax, sizeof out->gpr);
    for (int k = 0; k < 16; k++) memcpy(out->ymm[k], &c.xmm[k], 16), memcpy(out->ymm[k] + 16, &c.ymmh[k], 16);
    out->mxcsr = c.mxcsr;
    out->flags = 0;
    for (int k = 0; k < 5; k++) out->flags |= (uint64_t)(fl[k] & 1) << k;
}
#endif

static volatile size_t g_cur = (size_t)-1;
static const TestRec *volatile g_cur_t;
static void on_fault(int sig) {  // name the test that faulted (a SIGBUS at -O2 under Rosetta once, not reproduced: TODO 6a)
    char b[96];
    int n = snprintf(b, sizeof b, "insntest: signal %d in test %zu at %llx\n", sig, g_cur,
                     g_cur_t ? (unsigned long long)g_cur_t->addr : 0ull);
    write(2, b, (size_t)n);
    _exit(128 + sig);
}

int main(int argc, char **argv) {
    signal(SIGBUS, on_fault), signal(SIGSEGV, on_fault), signal(SIGILL, on_fault), signal(SIGFPE, on_fault);
    if (argc < 5) { fprintf(stderr, "usage: insntest image.bin scratch.bin tests.bin results.bin [image base]\n"); return 2; }
    if (argc > 5) IMG_BASE = strtoull(argv[5], NULL, 0);
    size_t ni, ns, nt;
    uint8_t *img = load(argv[1], &ni), *scr = load(argv[2], &ns), *tb = load(argv[3], &nt);
#ifdef __x86_64__
    map_fixed(IMG_BASE, (ni + 0xffff) & ~0xffffull, PROT_READ | PROT_WRITE | PROT_EXEC);
#else
    map_fixed(IMG_BASE, (ni + 0xffff) & ~0xffffull, PROT_READ | PROT_WRITE);  // arm64: no RWX, and no guest code runs from it
#endif
    memcpy((void *)IMG_BASE, img, ni);
    map_fixed(SCR_BASE, SCR_SIZE, PROT_READ | PROT_WRITE);
    memcpy((void *)SCR_BASE, scr, ns);
    size_t n = nt / sizeof(TestRec);
    TestRec *tests = (TestRec *)tb;
    Result *res = calloc(n, sizeof *res);
    for (size_t k = 0; k < n; k++) {
        TestRec *t = &tests[k];
        g_cur = k, g_cur_t = t;
        if (getenv("INSNTEST_TRACE")) fprintf(stderr, "test %zu at %llx len %u\n", k, (unsigned long long)t->addr, t->len);
        uint8_t keep[3][128];
        for (uint32_t r = 0; r < t->nreg; r++) memcpy(keep[r], (void *)t->reg[r], t->rlen[r]);
        run(t, &res[k].out);
        for (uint32_t r = 0; r < t->nreg; r++) memcpy(res[k].mem[r], (void *)t->reg[r], t->rlen[r]);
        for (uint32_t r = t->nreg; r-- > 0;) memcpy((void *)t->reg[r], keep[r], t->rlen[r]);  // restore for the next test
    }
    FILE *f = fopen(argv[4], "wb");
    fwrite(res, sizeof *res, n, f);
    fclose(f);
    printf("%zu tests\n", n);
    return 0;
}
