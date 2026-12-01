// Guest process environment (x64): PEB, thread stacks, TEBs, static TLS, TLS callbacks. See proc.h.
#include "proc.h"
#include "rt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sys/mman.h>

uint64_t PEB_ADDR;
static uint64_t EXE_BASE, TLS_CALLBACKS;
enum { MAX_TLS_MODULES = 8 };
static struct { uint64_t start, len, zero; } TLS[MAX_TLS_MODULES];  // index k: the k-th module with a TLS directory
static int NTLS;
static struct { uint64_t mem, len, teb, tls_array; } SLOTS[MAX_THREADS];  // mem: guard + stack mapping (0: free)
static int SLOT_USED[MAX_THREADS];
__thread CPU *rt_thread_cpu;

static void *map(size_t len) {
    void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) { perror("mmap"); exit(2); }
    return p;
}

void rt_process_init(uint64_t exe_base) {
    EXE_BASE = exe_base;
    PEB_ADDR = (uint64_t)(uintptr_t)map(0x1000);
    wr8(PEB_ADDR + PEB_BEING_DEBUGGED, 0);
    wr64(PEB_ADDR + PEB_IMAGE_BASE, exe_base);
    wr64(PEB_ADDR + PEB_PROCESS_HEAP, PROCESS_HEAP);
    wr32(PEB_ADDR + PEB_OS_MAJOR, 10);     // Windows 10 22H2; GetVersionExA reads these (kernel32_proc.c)
    wr32(PEB_ADDR + PEB_OS_MINOR, 0);
    wr16(PEB_ADDR + PEB_OS_BUILD, 19045);
    wr32(PEB_ADDR + PEB_OS_PLATFORM, 2);  // VER_PLATFORM_WIN32_NT
    // RTL_USER_PROCESS_PARAMETERS: the CRT reads Flags (__acrt_get_begin_thread_init_policy: bit 31, a packaged/RO
    // process, clear for a desktop exe). shortcut: only the header and Flags are filled (command line, image path,
    // environment and directory fields are NULL: everything here asks kernel32 for those); fill one if guest code reads it.
    uint64_t pp = (uint64_t)(uintptr_t)map(0x1000);
    wr32(pp, 0x400), wr32(pp + 4, 0x400);  // MaximumLength, Length
    wr32(pp + 8, 1);                       // RTL_USER_PROC_PARAMS_NORMALIZED
    wr64(PEB_ADDR + PEB_PROCESS_PARAMETERS, pp);

    rt_tls_module(exe_base, &TLS_CALLBACKS);
}

int rt_tls_module(uint64_t base, uint64_t *callbacks) {
    uint64_t nt = base + rd32(base + 0x3c);
    uint32_t tls = rd32(nt + 24 + 112 + 8 * 9);  // PE32+ optional header data directory 9: TLS
    if (callbacks) *callbacks = 0;
    if (!tls) return -1;
    if (NTLS == MAX_TLS_MODULES) { fprintf(stderr, "too many modules with TLS\n"); exit(2); }
    uint64_t d = base + tls;  // IMAGE_TLS_DIRECTORY64 holds VAs
    int k = NTLS++;
    TLS[k].start = rd64(d), TLS[k].len = rd64(d + 8) - rd64(d), TLS[k].zero = rd32(d + 32);
    if (callbacks) *callbacks = rd64(d + 24);
    wr32(rd64(d + 16), (uint32_t)k);  // *AddressOfIndex
    return k;
}

uint64_t rt_thread_init(CPU *c) { return rt_thread_init_stack(c, 0); }

static pthread_mutex_t TEB_LOCK = PTHREAD_MUTEX_INITIALIZER;  // SLOTS[].teb while rt_each_teb walks them
void rt_each_teb(void (*fn)(uint64_t teb, void *arg), void *arg) {
    pthread_mutex_lock(&TEB_LOCK);
    for (int n = 0; n < MAX_THREADS; n++) if (SLOTS[n].teb) fn(SLOTS[n].teb, arg);
    pthread_mutex_unlock(&TEB_LOCK);
}

uint64_t rt_thread_init_stack(CPU *c, uint64_t stack) {
    int n = 0;
    while (n < MAX_THREADS && __atomic_exchange_n(&SLOT_USED[n], 1, __ATOMIC_ACQ_REL)) n++;  // lowest free slot
    if (n == MAX_THREADS) { fprintf(stderr, "too many guest threads (%d live)\n", MAX_THREADS); exit(2); }
    for (int p = __atomic_load_n(&rt_threads_peak, __ATOMIC_RELAXED); p < n + 1 &&  // lowest free slot: slot n means n + 1 live
         !__atomic_compare_exchange_n(&rt_threads_peak, &p, n + 1, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);) {}
    // Windows: a size above the exe's reserve (STACK_SIZE) becomes the reserve, rounded up to 1 MB
    uint64_t size = stack > STACK_SIZE ? (stack + 0xfffff) & ~0xfffffull : STACK_SIZE;
    uint8_t *guard = map(STACK_GUARD + size);
    if (mprotect(guard, STACK_GUARD, PROT_NONE)) { perror("mprotect"); exit(2); }
    uint64_t lo = (uint64_t)(uintptr_t)guard + STACK_GUARD, hi = lo + size;

    uint64_t teb = (uint64_t)(uintptr_t)map(TEB_SIZE), tls_array = (uint64_t)(uintptr_t)map(0x1000);
    wr64(teb + TEB_STACK_BASE, hi);
    wr64(teb + TEB_STACK_LIMIT, lo);
    wr64(teb + TEB_SELF, teb);
    wr64(teb + TEB_PID, GUEST_PID);
    wr64(teb + TEB_TID, THREAD_TID(n));
    wr64(teb + TEB_TLS_POINTER, tls_array);
    wr64(teb + TEB_PEB, PEB_ADDR);
    for (int k = 0; k < NTLS; k++) {  // shortcut: modules registered after a thread started get no block in it (all load before)
        uint8_t *block = calloc(1, TLS[k].len + TLS[k].zero + 1);  // 16-aligned (malloc)
        if (!block) { fprintf(stderr, "out of memory for TLS\n"); exit(2); }
        memcpy(block, (const void *)(uintptr_t)TLS[k].start, TLS[k].len);
        wr64(tls_array + 8 * (uint64_t)k, (uint64_t)(uintptr_t)block);
    }
    pthread_mutex_lock(&TEB_LOCK);  // a new TEB's TLS slots are zero: nothing to miss before it is listed
    SLOTS[n].mem = (uint64_t)(uintptr_t)guard, SLOTS[n].len = STACK_GUARD + size, SLOTS[n].teb = teb;
    SLOTS[n].tls_array = tls_array;
    pthread_mutex_unlock(&TEB_LOCK);
    memset(c, 0, sizeof *c);
    c->rsp = hi - 0x20;  // the 32-byte home area of the first callee (RtlUserThreadStart's frame on Windows): a tail-called
                         // __scrt_common_main_seh stores rbx at [rsp+8] above its return address
    c->gs_base = teb;
    c->mxcsr = START_MXCSR;
    c->fpu_cw = START_FPU_CW;
    rt_thread_cpu = c;
    return teb;
}

void rt_thread_exit(CPU *c) {
    int n = (int)((rd64(c->gs_base + TEB_TID) - THREAD_TID(0)) / 4);
    if (n < 0 || n >= MAX_THREADS || SLOTS[n].teb != c->gs_base) { fprintf(stderr, "rt_thread_exit: not a guest thread\n"); exit(2); }
    pthread_mutex_lock(&TEB_LOCK);
    uint64_t teb = SLOTS[n].teb;
    SLOTS[n].teb = 0;  // no rt_each_teb reaches it from here on
    pthread_mutex_unlock(&TEB_LOCK);
    for (int k = 0; k < NTLS; k++) free((void *)(uintptr_t)rd64(SLOTS[n].tls_array + 8 * (uint64_t)k));
    free((void *)(uintptr_t)rd64(teb + TEB_TLS_EXPANSION));  // TlsAlloc slots 64+ (kernel32_sync.c), if any
    munmap((void *)(uintptr_t)SLOTS[n].mem, SLOTS[n].len);
    munmap((void *)(uintptr_t)teb, TEB_SIZE);
    munmap((void *)(uintptr_t)SLOTS[n].tls_array, 0x1000);
    SLOTS[n].mem = 0;
    c->gs_base = 0;
    if (rt_thread_cpu == c) rt_thread_cpu = NULL;
    __atomic_store_n(&SLOT_USED[n], 0, __ATOMIC_RELEASE);
}

void rt_tls_callbacks(CPU *c, uint32_t reason) {
    for (uint64_t p = TLS_CALLBACKS; p && rd64(p); p += 8) {
        uint64_t sp = c->rsp;
        c->rcx = EXE_BASE, c->rdx = reason, c->r8 = 0;
        c->rsp = ((sp - 0x28) & ~0xfull) - 8;  // 32-byte shadow space, 16-aligned at the call
        wr64(c->rsp, 0);  // return address: nothing returns through it, the callee pops it
        guest_call(c, rd64(p));
        c->rsp = sp;
    }
}
