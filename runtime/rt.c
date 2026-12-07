// Shared runtime (x64, adapted from ~/mow4mac/runtime/rt.c): image mapping, guest function lookup, import thunks and
// the guest_* hooks recompiled code calls. Not carried over yet: the play log, import call counts and direct IAT
// binding (IMP_FN) (docs/TODO.md 6); the indirect-call profile is guest_call_site / AS64MAC_ICPROF.
#include "rt.h"
#include "proc.h"

#include <ctype.h>
#include <execinfo.h>
#include <pthread.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach-o/dyld.h>
#include <crt_externs.h>
#include <spawn.h>

void rt_fatal(CPU *c, const char *why) {
    if (c) {
        fprintf(stderr, "[as64mac] guest state at the stop (%s):\n"
                        "  rax %#llx rcx %#llx rdx %#llx rbx %#llx rsp %#llx rbp %#llx rsi %#llx rdi %#llx\n"
                        "  r8 %#llx r9 %#llx r10 %#llx r11 %#llx r12 %#llx r13 %#llx r14 %#llx r15 %#llx\n  stack:",
                why, (unsigned long long)c->rax, (unsigned long long)c->rcx, (unsigned long long)c->rdx,
                (unsigned long long)c->rbx, (unsigned long long)c->rsp, (unsigned long long)c->rbp,
                (unsigned long long)c->rsi, (unsigned long long)c->rdi, (unsigned long long)c->r8,
                (unsigned long long)c->r9, (unsigned long long)c->r10, (unsigned long long)c->r11,
                (unsigned long long)c->r12, (unsigned long long)c->r13, (unsigned long long)c->r14,
                (unsigned long long)c->r15);
        // return addresses on the stack (no frame pointer chain in x64 MSVC code): words that fall in guest code
        uint64_t top = c->gs_base ? rd64(c->gs_base + 0x08) : 0;  // TEB StackBase: nothing mapped above it
        for (int i = 0; i < 64 && c->rsp && (!top || c->rsp + 8 * (uint64_t)i < top); i++) {
            uint64_t w = rd64(c->rsp + 8 * i);
            if (w >= LOOKUP_LO && w < LOOKUP_HI) fprintf(stderr, " [rsp+%#x]=%#llx", 8 * i, (unsigned long long)w);
        }
        fprintf(stderr, "\n");
    }
    void *bt[48];
    int k = backtrace(bt, 48);
    fprintf(stderr, "[as64mac] host backtrace:\n");
    backtrace_symbols_fd(bt, k, 2);
}

// ---- image mapping -------------------------------------------------------------------------------------------------
enum { MAX_IMAGES = 16 };
static struct { uint64_t base, size; } IMAGES[MAX_IMAGES];
static int NIMAGES;

uint64_t rt_image_base(uint64_t a) {
    int n = __atomic_load_n(&NIMAGES, __ATOMIC_ACQUIRE);
    for (int i = 0; i < n; i++)
        if (a - IMAGES[i].base < IMAGES[i].size) return IMAGES[i].base;
    return 0;
}

uint64_t rt_map_pe(const char *path, uint64_t base) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); exit(2); }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    uint8_t *file = malloc((size_t)size);
    rewind(f);
    if (!file || fread(file, 1, (size_t)size, f) != (size_t)size) { perror(path); exit(2); }
    fclose(f);
#define F64(o) (*(u64u *)(file + (o)))
#define F32(o) (*(u32u *)(file + (o)))
#define F16(o) (*(u16u *)(file + (o)))
    uint32_t nt = size > 0x40 ? F32(0x3c) : 0;
    if ((long)nt + 0x108 > size || F32(nt) != 0x4550 || F16(nt + 24) != 0x20b) {
        fprintf(stderr, "%s: not a PE32+ image\n", path);
        exit(2);
    }
    uint32_t opt = nt + 24, entry = F32(opt + 16), image_size = F32(opt + 56), headers = F32(opt + 60);
    uint64_t pref = F64(opt + 24);
    size_t len = ((size_t)image_size + 0x3fff) & ~(size_t)0x3fff;
    // a hint, not MAP_FIXED (which would silently replace whatever is there): check we got the address
    void *m = mmap((void *)(uintptr_t)base, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (m == MAP_FAILED) { perror("mmap"); exit(2); }
    const char *tries = getenv("AS64MAC_REEXEC");
    if ((uint64_t)(uintptr_t)m != base && (!tries || atoi(tries) < 5)) {
        // Before main, libSystem sometimes puts a small region in the guest range (measured: 4 of 500 runs, a 16 KB RW
        // region at 0x140600000 or 0x140e00000, with ASLR on or off; ld caps __PAGEZERO at 4 GB, so it can't be
        // reserved at link time). Exec this program again, same pid and arguments: a fresh layout.
        munmap(m, len);
        char exe[4096], count[16];
        uint32_t n = sizeof exe;
        posix_spawnattr_t at;
        snprintf(count, sizeof count, "%d", tries ? atoi(tries) + 1 : 1);
        if (!_NSGetExecutablePath(exe, &n) && !posix_spawnattr_init(&at) &&
            !posix_spawnattr_setflags(&at, POSIX_SPAWN_SETEXEC) && !setenv("AS64MAC_REEXEC", count, 1)) {
            fflush(NULL);
            posix_spawn(NULL, exe, NULL, &at, *_NSGetArgv(), *_NSGetEnviron());
        }
        perror("re-exec");
        exit(2);
    }
    if ((uint64_t)(uintptr_t)m != base) {
        fprintf(stderr, "%s: image mapped at %p, not %#llx (the host program reaches into it?)\n", path, m,
                (unsigned long long)base);
        mach_vm_address_t a = base;
        mach_vm_size_t sz = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t obj;
        if (!mach_vm_region(mach_task_self(), &a, &sz, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &cnt, &obj))
            fprintf(stderr, "  first region at or above it: %#llx-%#llx prot %d; main image slide %#lx at %p\n",
                    (unsigned long long)a, (unsigned long long)(a + sz), info.protection,
                    (long)_dyld_get_image_vmaddr_slide(0), (void *)_dyld_get_image_header(0));
        exit(2);
    }
    if (headers > (uint64_t)size || headers > image_size) { fprintf(stderr, "%s: bad SizeOfHeaders\n", path); exit(2); }
    memcpy(P(base), file, headers);
    uint32_t sec = opt + F16(nt + 20);
    for (int i = 0; i < F16(nt + 6); i++, sec += 40) {  // IMAGE_SECTION_HEADER
        uint32_t va = F32(sec + 12), vsize = F32(sec + 8), raw = F32(sec + 16), off = F32(sec + 20);
        uint32_t n = raw < vsize || !vsize ? raw : vsize;
        if ((uint64_t)off + n > (uint64_t)size || (uint64_t)va + n > image_size) {
            fprintf(stderr, "%s: section %d out of bounds\n", path, i);
            exit(2);
        }
        memcpy(P(base + va), file + off, n);
    }
#undef F64
#undef F32
#undef F16
    free(file);
    if (NIMAGES == MAX_IMAGES) { fprintf(stderr, "too many images\n"); exit(2); }
    IMAGES[NIMAGES].base = base, IMAGES[NIMAGES].size = image_size;
    __atomic_store_n(&NIMAGES, NIMAGES + 1, __ATOMIC_RELEASE);
    uint64_t delta = base - pref;
    uint32_t rva = rd32(base + opt + 112 + 8 * 5), rsize = rd32(base + opt + 112 + 8 * 5 + 4);
    if (delta && !rva && entry) {
        fprintf(stderr, "%s: no relocations, can't load at %#llx\n", path, (unsigned long long)base);
        exit(2);
    }
    for (uint64_t b = base + rva, end = b + rsize; delta && b < end;) {  // IMAGE_BASE_RELOCATION blocks
        uint64_t page = base + rd32(b);
        uint32_t bsize = rd32(b + 4);
        if (bsize < 8) break;
        for (uint32_t k = 8; k < bsize; k += 2) {
            uint16_t e = rd16(b + k);
            if (e >> 12 == 10) wr64(page + (e & 0xfff), rd64(page + (e & 0xfff)) + delta);  // DIR64
            else if (e >> 12) { fprintf(stderr, "%s: relocation type %d\n", path, e >> 12); exit(2); }
        }
        b += bsize;
    }
    // /GS cookie, as the Windows loader before any of the image's code runs (teftiş 3 k4): the load config's
    // SecurityCookie still holding the MSVC x64 default gets a random 48-bit value; the CRT's __security_init_cookie
    // then keeps it and only writes its complement. as64's must be set before the ICU DLLs attach: their CRT imports
    // are bound to as64's static CRT, whose pointer encoding keys on it (2026-11-25 exit HeapFree abort).
    uint32_t lc = rd32(base + opt + 112 + 8 * 10), lcsize = rd32(base + opt + 112 + 8 * 10 + 4);
    if (lc && lcsize >= 0x60 && rd32(base + lc) >= 0x60) {
        uint64_t va = rd64(base + lc + 0x58);  // IMAGE_LOAD_CONFIG_DIRECTORY64.SecurityCookie, relocated above
        if (va - base < image_size && rd64(va) == 0x2b992ddfa232ull) {
            uint64_t k;
            arc4random_buf(&k, sizeof k);
            k &= 0x0000ffffffffffffull;  // as the MSVC x64 cookie: the top 16 bits clear
            wr64(va, k == 0 || k == 0x2b992ddfa232ull ? 0x2b992ddfa233ull : k);
        }
    }
    return entry ? base + entry : 0;
}

// ---- function lookup -----------------------------------------------------------------------------------------------
// Pages are built lazily and published with a CAS, so concurrent first lookups are safe.
enum { PAGE_BITS = 12, PAGE_FNS = 1 << PAGE_BITS };
#define NPAGES ((LOOKUP_HI - LOOKUP_LO) >> PAGE_BITS)
static GuestFn *PAGES[NPAGES];
static GuestFn EMPTY_PAGE[PAGE_FNS];  // shared by every page without functions; never written

static int lower_bound(uint64_t a) {  // first FN_TABLE index with addr >= a
    int lo = 0, hi = FN_COUNT;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (FN_TABLE[mid].addr < a) lo = mid + 1; else hi = mid;
    }
    return lo;
}

static __attribute__((noinline)) GuestFn *build_page(uint64_t page) {
    uint64_t lo = LOOKUP_LO + (page << PAGE_BITS), hi = lo + PAGE_FNS;
    int i = lower_bound(lo);
    GuestFn *p = EMPTY_PAGE;
    if (i < FN_COUNT && FN_TABLE[i].addr < hi) {
        p = calloc(PAGE_FNS, sizeof(GuestFn));
        if (!p) { perror("calloc"); exit(2); }
        for (; i < FN_COUNT && FN_TABLE[i].addr < hi; i++) p[FN_TABLE[i].addr - lo] = FN_TABLE[i].fn;
    }
    GuestFn *expected = NULL;
    if (!__atomic_compare_exchange_n(&PAGES[page], &expected, p, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        if (p != EMPTY_PAGE) free(p);  // another thread won
        p = expected;
    }
    return p;
}

GuestFn rt_lookup(uint64_t a) {
    if (a - LOOKUP_LO >= LOOKUP_HI - LOOKUP_LO) return NULL;
    uint64_t page = (a - LOOKUP_LO) >> PAGE_BITS;
    GuestFn *p = __atomic_load_n(&PAGES[page], __ATOMIC_ACQUIRE);
    if (__builtin_expect(!p, 0)) p = build_page(page);
    return p[a & (PAGE_FNS - 1)];
}

// ---- import thunks -------------------------------------------------------------------------------------------------
enum { MAX_THUNKS = 1 << 16, MAX_HOST_FNS = 1 << 14 };
typedef struct { const char *dll, *name; GuestFn fn; int traced; } HostFn;  // traced: thunks only
static HostFn THUNKS[MAX_THUNKS];
static int NTHUNKS;
static HostFn HOST_FNS[MAX_HOST_FNS];
static int NHOST_FNS;
int rt_threads_peak, rt_seh_nest_peak;
void rt_tables(char *out, size_t n) {
    snprintf(out, n, "peaks: threads %d/%d, nested handler calls %d/32, import thunks %d/%d, host functions %d/%d",
             __atomic_load_n(&rt_threads_peak, __ATOMIC_RELAXED), MAX_THREADS, __atomic_load_n(&rt_seh_nest_peak, __ATOMIC_RELAXED),
             __atomic_load_n(&NTHUNKS, __ATOMIC_ACQUIRE), MAX_THUNKS, NHOST_FNS, MAX_HOST_FNS);
}
uint64_t THUNK_BASE;
int rt_trace;
const char *rt_trace_filter;
void (*rt_on_missing_import)(CPU *c, const char *dll, const char *name);
void (*rt_process_detach)(CPU *c);
uint64_t (*rt_load_dll)(CPU *c, const char *dll);
static pthread_t EXITING_THREAD;
static int EXITING;
int rt_begin_exit(void) {
    static pthread_mutex_t once = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&once);
    int first = !EXITING;
    if (first) EXITING_THREAD = pthread_self(), __atomic_store_n(&EXITING, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&once);
    return first;
}
static __attribute__((noinline, cold)) void park_if_exiting(void) {
    if (!pthread_equal(pthread_self(), EXITING_THREAD))
        for (;;) pause();  // the process is ending on another thread: this one stops here, as if terminated
}
int rt_stop_pending;
void (*rt_stop_check)(CPU *c);
void (*rt_on_bad_call)(CPU *c, uint64_t target);
uint64_t (*rt_import_alias)(const char *dll, const char *name);

void rt_init(void) {
    void *m = mmap(NULL, (size_t)MAX_THUNKS * THUNK_STRIDE, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (m == MAP_FAILED) { perror("mmap thunks"); exit(2); }
    THUNK_BASE = (uint64_t)(uintptr_t)m;
}

static int traced(const char *dll, const char *name) {
    if (!rt_trace) return 0;
    if (!rt_trace_filter) return 1;
    char full[256];
    snprintf(full, sizeof full, "%s!%s", dll, name);
    for (const char *f = rt_trace_filter; *f;) {  // comma-separated substrings of dll!name
        size_t n = strcspn(f, ",");
        for (const char *p = full; *p; p++)
            if (n && !strncasecmp(p, f, n)) return 1;
        f += n + (f[n] == ',');
    }
    return 0;
}

enum { MAX_ORDINALS = 64 };
static struct { const char *dll, *name; int ord; } ORDINALS[MAX_ORDINALS];
static int NORDINALS;

void rt_register_ordinal(const char *dll, int ord, const char *name) {
    if (NORDINALS == MAX_ORDINALS) { fprintf(stderr, "too many import ordinals\n"); exit(2); }
    ORDINALS[NORDINALS].dll = dll, ORDINALS[NORDINALS].name = name, ORDINALS[NORDINALS++].ord = ord;
}

static GuestFn find_host_fn(const char *dll, const char *name) {
    if (name[0] == '#')  // an import by ordinal: the name it stands for
        for (int i = 0; i < NORDINALS; i++)
            if (ORDINALS[i].ord == atoi(name + 1) && !strcasecmp(ORDINALS[i].dll, dll)) { name = ORDINALS[i].name; break; }
    for (int i = 0; i < NHOST_FNS; i++)
        if (!strcasecmp(HOST_FNS[i].dll, dll) && !strcmp(HOST_FNS[i].name, name)) return HOST_FNS[i].fn;
    return NULL;
}

int rt_has_import(const char *dll, const char *name) { return find_host_fn(dll, name) != NULL; }

void rt_register_import(const char *dll, const char *name, GuestFn fn) {
    if (NHOST_FNS == MAX_HOST_FNS) { fprintf(stderr, "too many host functions\n"); exit(2); }
    HOST_FNS[NHOST_FNS++] = (HostFn){dll, name, fn, 0};
}

// Thunks may also be made later, by GetProcAddress on any thread: creation is serialised, and a new entry is filled
// in before NTHUNKS (read unlocked by call_thunk) covers it.
static pthread_mutex_t THUNKS_LOCK = PTHREAD_MUTEX_INITIALIZER;

uint64_t rt_thunk(const char *dll, const char *name) {
    if (!THUNK_BASE) { fprintf(stderr, "rt_thunk before rt_init\n"); exit(2); }
    pthread_mutex_lock(&THUNKS_LOCK);
    int i = 0;
    while (i < NTHUNKS && !(strcasecmp(THUNKS[i].dll, dll) == 0 && strcmp(THUNKS[i].name, name) == 0)) i++;
    if (i == NTHUNKS) {
        if (NTHUNKS == MAX_THUNKS) { fprintf(stderr, "too many import thunks\n"); exit(2); }
        THUNKS[i] = (HostFn){strdup(dll), strdup(name), NULL, traced(dll, name)};
        __atomic_store_n(&NTHUNKS, i + 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&THUNKS_LOCK);
    return THUNK_BASE + (uint64_t)THUNK_STRIDE * (uint64_t)i;
}

enum { MAX_MODULES = 16 };
static struct { const char *dll; uint64_t base; } MODULES[MAX_MODULES];
static int NMODULES;

// One writer at a time (startup, lazy_dll.c under its lock); readers on any thread see an entry whole (release/acquire).
void rt_register_module(const char *dll, uint64_t base) {
    int n = NMODULES;
    if (n == MAX_MODULES) { fprintf(stderr, "too many modules\n"); exit(2); }
    MODULES[n].dll = strdup(dll), MODULES[n].base = base;
    __atomic_store_n(&NMODULES, n + 1, __ATOMIC_RELEASE);
}

int rt_module_at(int i, const char **dll, uint64_t *base) {  // the i-th registered guest DLL, 0 past the last
    if (i < 0 || i >= __atomic_load_n(&NMODULES, __ATOMIC_ACQUIRE)) return 0;
    *dll = MODULES[i].dll, *base = MODULES[i].base;
    return 1;
}

uint64_t rt_module_base(const char *dll) {
    for (int m = 0, n = __atomic_load_n(&NMODULES, __ATOMIC_ACQUIRE); m < n; m++)
        if (!strcasecmp(MODULES[m].dll, dll)) return MODULES[m].base;
    return 0;
}

uint64_t rt_export(uint64_t base, const char *name) {
    uint64_t nt = base + rd32(base + 0x3c);
    uint32_t rva = rd32(nt + 24 + 112), size = rd32(nt + 24 + 112 + 4);
    if (!rva) return 0;
    uint64_t d = base + rva, funcs = base + rd32(d + 28);  // IMAGE_EXPORT_DIRECTORY
    uint32_t n = rd32(d + 20), i = 0xffffffffu;
    if (name[0] == '#') i = (uint32_t)atoi(name + 1) - rd32(d + 16);  // ordinal - Base
    else
        for (uint32_t k = 0; k < rd32(d + 24); k++)
            if (!strcmp((const char *)P(base + rd32(base + rd32(d + 32) + 4 * k)), name)) {
                i = rd16(base + rd32(d + 36) + 2 * k);
                break;
            }
    if (i >= n || !rd32(funcs + 4 * i)) return 0;
    uint32_t f = rd32(funcs + 4 * i);
    if (f >= rva && f < rva + size) { fprintf(stderr, "%s: forwarded exports not supported\n", name); exit(2); }
    return base + f;
}

// Direct import calls (TODO 6 IAT binding): tools/lift.py turns `call/jmp [IAT slot]` into guest_imp(c, t_, k), k =
// module index * IMP_PER_MOD + (slot - the module's lowest IAT slot) / 8 (both sides compute it the same way). Only
// slots bound to a host function are filled; guest exports, traced and unimplemented imports keep guest_call.
enum { IMP_PER_MOD = 2048, IMP_SLOTS = 5 * IMP_PER_MOD };
static uint64_t IMP_ADDR[IMP_SLOTS];
static GuestFn IMP_FN[IMP_SLOTS];
int rt_imp_bound;  // slots filled (main.c trace line, seh_test)
static int imp_module(uint64_t base) {  // the order of tools/lift.py IMP_MODULES
    switch (base) {
    case 0x140000000ull: return 0;
    case 0x150000000ull: return 1;
    case 0x150400000ull: return 2;
    case 0x150780000ull: return 3;
    case 0x14a000000ull: return 4;  // mss64.dll (Miles)
    // shortcut: the 8 Miles providers (0x14a100000...) are not listed, their imports go through guest_call (speed
    // only, not correctness); add them here and to lift.py IMP_MODULES if a profile shows those calls hot.
    default: return -1;
    }
}

// tools/lift.py GUEST_DLLS: imports it never turns into guest_imp (ICU's DLL CRT thunks among them), so their slots are
// not filled or counted (teftiş k9: rt_imp_bound counted them; icu/vcomp are modules, never thunks)
static int guest_dll(const char *dll) {
    static const char *const P[] = {"api-ms-win-crt-", "vcruntime140", "msvcp140", "ucrtbase", "icu", "vcomp140", "mss64.dll"};
    for (size_t i = 0; i < sizeof P / sizeof *P; i++)
        if (!strncasecmp(dll, P[i], strlen(P[i]))) return 1;
    return 0;
}

int rt_bind_imports(uint64_t base) {
    uint64_t nt = base + rd32(base + 0x3c);
    if (rd32(nt) != 0x4550 || rd16(nt + 24) != 0x20b) {
        fprintf(stderr, "%#llx: not a PE32+ image\n", (unsigned long long)base);
        exit(2);
    }
    uint32_t dir = rd32(nt + 24 + 112 + 8);  // data directory 1: imports
    int n = 0, mi = imp_module(base);
    uint64_t lo = UINT64_MAX;  // lowest IAT slot holding an import (tools/lift.py: min of pe.Image.imports)
    for (uint64_t d = base + dir; dir && rd32(d + 12); d += 20)
        if (rd64(base + (rd32(d) ? rd32(d) : rd32(d + 16)))) lo = base + rd32(d + 16) < lo ? base + rd32(d + 16) : lo;
    for (uint64_t d = base + dir; dir && rd32(d + 12); d += 20) {  // IMAGE_IMPORT_DESCRIPTOR
        const char *dll = (const char *)P(base + rd32(d + 12));
        uint32_t names = rd32(d) ? rd32(d) : rd32(d + 16);  // OriginalFirstThunk, else FirstThunk
        uint64_t iat = base + rd32(d + 16), mod = rt_module_base(dll);
        for (uint32_t k = 0;; k++) {
            uint64_t e = rd64(base + names + 8 * k);
            if (!e) break;
            char ord[24];
            const char *name = ord;
            if (e >> 63) snprintf(ord, sizeof ord, "#%u", (unsigned)(e & 0xffff));
            else name = (const char *)P(base + (uint32_t)e + 2);  // IMAGE_IMPORT_BY_NAME: hint, name
            uint64_t a = mod ? rt_export(mod, name) : rt_import_alias ? rt_import_alias(dll, name) : 0;
            int thunk = !a && !mod;
            if (thunk) a = rt_thunk(dll, name);
            if (!a) { fprintf(stderr, "%s has no export %s\n", dll, name); exit(2); }
            wr64(iat + 8 * k, a);
            uint64_t s = (iat + 8 * k - lo) / 8;
            if (thunk && mi >= 0 && s < IMP_PER_MOD) {
                HostFn *h = &THUNKS[(a - THUNK_BASE) / THUNK_STRIDE];
                GuestFn f = h->traced ? NULL : find_host_fn(dll, name);
                if (f && !guest_dll(dll)) IMP_FN[mi * IMP_PER_MOD + s] = f, IMP_ADDR[mi * IMP_PER_MOD + s] = a, rt_imp_bound++;
            }
            n++;
        }
    }
    return n;
}

static void trace_call(CPU *c, HostFn *t, GuestFn f) {
    uint64_t sp = c->rsp;
    fprintf(stderr, "[import] %s!%s(%#llx, %#llx, %#llx, %#llx) from %#llx\n", t->dll, t->name,
            (unsigned long long)c->rcx, (unsigned long long)c->rdx, (unsigned long long)c->r8,
            (unsigned long long)c->r9, (unsigned long long)rd64(sp));
    if (!f) return;
    f(c);
    fprintf(stderr, "[import] %s!%s -> rax=%#llx%s\n", t->dll, t->name, (unsigned long long)c->rax,
            c->rsp == sp + 8 ? "" : " (rsp not popped by 8!)");
}

static __attribute__((noinline)) void call_thunk(CPU *c, uint64_t target) {
    uint64_t i = (target - THUNK_BASE) / THUNK_STRIDE;
    if (target < THUNK_BASE || (target - THUNK_BASE) % THUNK_STRIDE ||
        i >= (uint64_t)__atomic_load_n(&NTHUNKS, __ATOMIC_ACQUIRE)) {
        if (rt_on_bad_call) rt_on_bad_call(c, target);
        fprintf(stderr, "no function at %#llx (return address [rsp] %#llx)\n", (unsigned long long)target,
                (unsigned long long)(c->rsp ? rd64(c->rsp) : 0));
        rt_fatal(c, "no function");
        exit(5);
    }
    HostFn *t = &THUNKS[i];
    GuestFn f = __atomic_load_n(&t->fn, __ATOMIC_ACQUIRE);
    if (!f) {
        f = find_host_fn(t->dll, t->name);
        if (!f) {
            if (rt_on_missing_import) rt_on_missing_import(c, t->dll, t->name);
            if (t->traced) trace_call(c, t, NULL);
            fprintf(stderr, "unimplemented import %s!%s (called from %#llx)\n", t->dll, t->name,
                    (unsigned long long)rd64(c->rsp));
            rt_fatal(c, "unimplemented import");
            exit(4);
        }
        __atomic_store_n(&t->fn, f, __ATOMIC_RELEASE);
    }
    if (__builtin_expect(__atomic_load_n(&EXITING, __ATOMIC_ACQUIRE), 0)) park_if_exiting();
    if (__builtin_expect(__atomic_load_n(&rt_stop_pending, __ATOMIC_ACQUIRE), 0) && rt_stop_check) rt_stop_check(c);
    if (t->traced) trace_call(c, t, f);
    else f(c);
    if (__builtin_expect(__atomic_load_n(&rt_stop_pending, __ATOMIC_ACQUIRE), 0) && rt_stop_check) rt_stop_check(c);
}

void guest_call(CPU *c, uint64_t target) {
    GuestFn f = rt_lookup(target);
    if (__builtin_expect(!f, 0)) call_thunk(c, target);
    else f(c);
}

// call_thunk's fast path for a bound IAT slot (rt_bind_imports): same exit/stop checks, no lookup. A slot the game
// overwrote (t != IMP_ADDR) or an exiting/stopping process takes the full path.
void guest_imp(CPU *c, uint64_t target, unsigned k) {
    if (__builtin_expect(target != IMP_ADDR[k] || __atomic_load_n(&EXITING, __ATOMIC_ACQUIRE) ||
                         __atomic_load_n(&rt_stop_pending, __ATOMIC_ACQUIRE), 0)) {
        guest_call(c, target);
        return;
    }
    IMP_FN[k](c);
    if (__builtin_expect(__atomic_load_n(&rt_stop_pending, __ATOMIC_ACQUIRE), 0) && rt_stop_check) rt_stop_check(c);
}

// Indirect-call site profile (tools/lift.py AS64MAC_ICPROF_BUILD=1, run with AS64MAC_ICPROF=<file>): counts per
// (site, target) in an open-addressing table, written as "site<TAB>target<TAB>calls" lines at exit (rt_exit_flush).
// Key: both as offsets from the main image base, 32 bits each (all lifted code is within 4 GB of it); a target outside
// that range counts as 0xffffffff ("not cacheable").
enum { ICPROF_SLOTS = 1 << 20 };
static uint64_t ICPROF_KEY[ICPROF_SLOTS], ICPROF_N[ICPROF_SLOTS];
static const char *ICPROF_PATH;
#define ICPROF_BASE 0x140000000ull
void guest_call_site(CPU *c, uint64_t target, uint64_t site) {
    if (ICPROF_PATH) {
        uint64_t to = target - ICPROF_BASE, so = site - ICPROF_BASE;
        uint64_t key = (so & 0xffffffffull) << 32 | (to >> 32 ? 0xffffffffull : to);
        for (uint32_t h = (uint32_t)((key * 0x9E3779B97F4A7C15ull) >> 44);; h = (h + 1) & (ICPROF_SLOTS - 1)) {
            uint64_t k = __atomic_load_n(&ICPROF_KEY[h], __ATOMIC_ACQUIRE);
            if (!k && __atomic_compare_exchange_n(&ICPROF_KEY[h], &k, key, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) k = key;
            if (k == key) { __atomic_fetch_add(&ICPROF_N[h], 1, __ATOMIC_RELAXED); break; }
        }
    }
    guest_call(c, target);
}
static void icprof_write(void) {
    if (!ICPROF_PATH) return;
    FILE *f = fopen(ICPROF_PATH, "w");
    if (!f) { perror(ICPROF_PATH); return; }
    uint64_t n = 0;
    for (int i = 0; i < ICPROF_SLOTS; i++) {
        uint64_t k = __atomic_load_n(&ICPROF_KEY[i], __ATOMIC_ACQUIRE);
        if (!k) continue;
        uint64_t t = (uint32_t)k == 0xffffffffu ? 0 : ICPROF_BASE + (uint32_t)k;
        fprintf(f, "%#llx\t%#llx\t%llu\n", (unsigned long long)(ICPROF_BASE + (k >> 32)), (unsigned long long)t,
                (unsigned long long)__atomic_load_n(&ICPROF_N[i], __ATOMIC_RELAXED));
        n++;
    }
    fclose(f);
    fprintf(stderr, "[as64mac] indirect-call profile: %llu (site, target) pairs -> %s\n", (unsigned long long)n, ICPROF_PATH);
}
void rt_icprof(const char *path) { ICPROF_PATH = strdup(path); }
// Profiles a process writes at its end: ExitProcess / TerminateProcess(self) end with _exit (no atexit), so they call
// this; a normal return from main reaches it through atexit (main.c).
#ifdef AS64MAC_PGO_GEN
int __llvm_profile_write_file(void);  // the instrumented build (-fprofile-generate)
#endif
void rt_exit_flush(void) {
    static _Atomic int once;
    if (once++) return;
    icprof_write();
#ifdef AS64MAC_PGO_GEN
    __llvm_profile_write_file();
    fprintf(stderr, "[as64mac] PGO profile written\n");
#endif
}

void sync_fail(uint64_t site, const char *reg, uint64_t got, uint64_t want) {
    static _Atomic uint64_t n;
    uint64_t k = ++n;
    if (k <= 64 || !(k & (k - 1)))  // the first 64, then at powers of two: a hot site must not flood the log
        fprintf(stderr, "[as64mac] sync check #%llu at %#llx: %s is %#llx in CPU, %#llx in the lifted code\n",
                (unsigned long long)k, (unsigned long long)site, reg, (unsigned long long)got, (unsigned long long)want);
}

void guest_unimpl(CPU *c, uint64_t addr, const char *what) {
    fprintf(stderr, "unimpl %#llx %s\n", (unsigned long long)addr, what);
    rt_fatal(c, "unimpl");
    exit(3);
}

// Windows Error Reporting's record of a crash (the Application log's "Application Error", event 1000), which AS64
// 1.2.15 reads back at the next start (Diagnostics::WindowsEventsSince, through wevtapi: kernel32_proc.c). Written
// where the process ends on an exception no handler took (seh.c) and on __fastfail: the time (FILETIME, UTC), the
// code, and the faulting module and offset in guest terms. One line per crash in ~/Library/Logs/as64mac/events.tsv.
const char *rt_crash_event_path(void) {
    static char path[1024];
    if (!path[0]) snprintf(path, sizeof path, "%s/Library/Logs/as64mac/events.tsv", getenv("HOME") ? getenv("HOME") : "/tmp");
    return path;
}
void rt_crash_event(uint32_t code, uint64_t addr) {
    char mod[64] = "unknown";
    uint64_t base = rt_image_base(addr), off = addr;
    if (base) {
        off = addr - base;
        uint64_t nt = base + rd32(base + 0x3c);
        uint32_t ex = rd32(nt + 24 + 112);  // PE32+ data directory 0: exports, whose Name is the DLL's own
        if (base == 0x140000000ull) snprintf(mod, sizeof mod, "as64.exe");  // the exe (kernel32.c EXE_BASE)
        else if (ex) snprintf(mod, sizeof mod, "%.63s", (const char *)(uintptr_t)(base + rd32(base + ex + 12)));
    }
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t ft = ((uint64_t)ts.tv_sec + 11644473600ull) * 10000000 + (uint64_t)ts.tv_nsec / 100;
    char dir[1024];
    snprintf(dir, sizeof dir, "%s", rt_crash_event_path());
    *strrchr(dir, '/') = 0;
    for (char *q = dir + 1; *q; q++)  // each missing directory on the way (mkdir -p)
        if (*q == '/') *q = 0, mkdir(dir, 0755), *q = '/';
    mkdir(dir, 0755);
    FILE *f = fopen(rt_crash_event_path(), "a");
    if (!f) return;
    fprintf(f, "%llu\t%08x\t%s\t%#llx\n", (unsigned long long)ft, code, mod, (unsigned long long)off);
    fclose(f);
}

void guest_fastfail(CPU *c, uint64_t addr) {  // __fastfail(code): code in rcx (winnt.h FAST_FAIL_*)
    fprintf(stderr, "__fastfail(%llu) at %#llx\n", (unsigned long long)c->rcx, (unsigned long long)addr);
    rt_crash_event(0xc0000409u, addr);  // STATUS_STACK_BUFFER_OVERRUN, Windows' code for every fast fail
    rt_fatal(c, "fastfail");
    exit(6);
}

void (*rt_div_fault)(CPU *c, uint64_t addr);  // seh.c: raised through SEH as Windows does (set when seh.c is linked)
void guest_div_fault(CPU *c, uint64_t addr) {
    if (rt_div_fault) rt_div_fault(c, addr);
    fprintf(stderr, "integer divide fault at %#llx\n", (unsigned long long)addr);  // a program without seh.c
    rt_fatal(c, "divide fault");
    exit(6);
}
