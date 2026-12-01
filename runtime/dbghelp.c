// DBGHELP: AS64's one import (ImageNtHeader), and what its call-stack text (gem/core/eExceptionHandler.cpp: the crash
// report, warnings, the hang watchdog's log/hang_*.txt) loads with LoadLibraryW("dbghelp.dll") + GetProcAddress
// (TODO 30): SymSetOptions, SymInitialize, SymFromAddr, SymGetLineFromAddr64, StackWalk64, SymFunctionTableAccess64,
// SymGetModuleBase64. dbghelp.dll is one of kernel32_proc.c's HLE modules.
#include <mach-o/dyld.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hle.h"
#include "host.h"
#include "kernel32_obj.h"
#include "proc.h"
#include "rt.h"

#define P64(p) ((uint64_t)(uintptr_t)(p))
#define EXE_BASE 0x140000000ull

// ImageNtHeader(base) -> IMAGE_NT_HEADERS * (base + e_lfanew) when base holds "MZ" ... "PE\0\0", else NULL
// (eEngine.cpp PrintLinkTime: the link time of the mapped as64.exe for the log and crash reports)
HOST(dbghelp, ImageNtHeader) {
    uint64_t b = ARG(0);
    if (!b || rd16(b) != 0x5a4d) return ret_i64(c, 0);
    uint64_t nt = b + rd32(b + 0x3c);
    ret_i64(c, rd32(nt) == 0x4550 ? nt : 0);
}

// ---- StackWalk64 ---------------------------------------------------------------------------------------------------
// CONTEXT (x64): Rsp 0x98, Rbp 0xa0, Rip 0xf8; 0x4d0 bytes. STACKFRAME64: AddrPC 0, AddrReturn 16, AddrFrame 32,
// AddrStack 48 (ADDRESS64: Offset, Segment @8, Mode @12), FuncTableEntry 80, Params 88, Far 120, Virtual 124,
// Reserved 128 (Reserved[0]: frames returned so far, as Wine keeps its walk state there).
enum { CTX_SIZE = 0x4d0, CTX_RSP = 0x98, CTX_RBP = 0xa0, CTX_RIP = 0xf8, MACHINE_AMD64 = 0x8664, ADDR_MODE_FLAT = 3 };

// The ReadMemoryRoutine (process, address, buffer, size, &read) -> BOOL; NULL: ReadProcessMemory's checked read.
static int read_mem(SehReader *r, uint64_t a, void *buf, uint32_t n) {
    if (!r->fn) return rt_read_memory(a, buf, n);
    uint32_t got = 0;
    uint64_t args[5] = {r->process, a, P64(buf), n, P64(&got)};
    return (uint32_t)call_guest(r->c, r->fn, 5, args) != 0 && got == n;
}
static void addr64(uint64_t a, uint64_t off) { wr64(a, off), wr16(a + 8, 0), wr32(a + 12, ADDR_MODE_FLAT); }

// StackWalk64(machine, process, thread, STACKFRAME64 *, CONTEXT *, ReadMemoryRoutine, FunctionTableAccessRoutine,
// GetModuleBaseRoutine, TranslateAddress) -> BOOL. AMD64 only (as64.exe's). The first call gives the CONTEXT's own
// frame, each later one its caller (the CONTEXT is unwound in place, seh.c's RtlVirtualUnwind algorithm with every
// stack read through ReadMemoryRoutine: AS64 passes its copy of a suspended thread's stack). FALSE at the end: no caller,
// a read failed, rsp not growing, or pc 0. GetModuleBaseRoutine and TranslateAddress are not needed on AMD64.
// shortcut: Params stay 0 (Windows fills them from the stack; AS64 reads only AddrPC); upgrade if a caller reads them.
HOST(dbghelp, StackWalk64) {
    // the arguments are read up front: the read-memory / function-table callbacks run guest code that reuses rcx-r9
    uint64_t proc = ARG(1), f = ARG(3), ctx = ARG(4), fta = ARG(6), fe = 0, up_fe;
    if ((uint32_t)ARG(0) != MACHINE_AMD64 || !f || !ctx) return set_last_error(c, 87), ret_i32(c, 0);
    SehReader r = {read_mem, 0, c, ARG(5), proc};
    int self = ARG(2) == H_CURRENT_THREAD;  // its host frames can be passed (seh_walk_step)
    _Alignas(16) uint8_t cur[CTX_SIZE], up[CTX_SIZE];
    memcpy(cur, (void *)(uintptr_t)ctx, CTX_SIZE);
    if (rd64(f + 128)) {
        uint64_t sp0 = rd64(P64(cur) + CTX_RSP);
        if (!seh_walk_step(c, P64(cur), &r, self, &fe) || rd64(P64(cur) + CTX_RSP) <= sp0) return ret_i32(c, 0);
    }
    uint64_t pc = rd64(P64(cur) + CTX_RIP);
    if (!pc) return ret_i32(c, 0);
    memcpy((void *)(uintptr_t)ctx, cur, CTX_SIZE);
    fe = fta ? call_guest(c, fta, 2, (uint64_t[]){proc, pc}) : seh_function_entry(pc);
    memcpy(up, cur, CTX_SIZE);  // the return address: one more step on a copy
    uint64_t ret = seh_walk_step(c, P64(up), &r, self, &up_fe) ? rd64(P64(up) + CTX_RIP) : 0;
    addr64(f, pc), addr64(f + 16, ret), addr64(f + 32, rd64(P64(cur) + CTX_RBP)), addr64(f + 48, rd64(P64(cur) + CTX_RSP));
    wr64(f + 80, fe), memset((void *)(uintptr_t)(f + 88), 0, 32), wr32(f + 120, 0), wr32(f + 124, 0);
    wr64(f + 128, rd64(f + 128) + 1);
    ret_i32(c, 1);
}
HOST(dbghelp, SymFunctionTableAccess64) { ret_i64(c, seh_function_entry(ARG(1))); }  // (process, address)
HOST(dbghelp, SymGetModuleBase64) { ret_i64(c, rt_image_base(ARG(1))); }             // (process, address)

// ---- symbols -------------------------------------------------------------------------------------------------------
// AS64 ships as64.pdb next to as64.exe, so Windows' dbghelp names its functions. Here the names come from build/syms.tsv
// (tools/pdb.py's dump of that PDB: rva, size, kind, name), next to the launcher, read at SymInitialize.
// shortcut: as64.exe's functions only (Windows also names the ICU/vcomp DLLs' exports without a PDB), no line numbers
// (SymGetLineFromAddr64 fails: tools/pdb.py does not read the line tables); a launcher without syms.tsv beside it names
// nothing, as Windows without the PDB. Upgrade: line tables in tools/pdb.py, export names from the DLLs.
typedef struct { uint32_t rva, size; char *name; } Sym;
static Sym *SYMS;
static int NSYMS, SYM_INIT;
static uint32_t SYM_OPTIONS;
static pthread_mutex_t SYM_LOCK = PTHREAD_MUTEX_INITIALIZER;
static int by_rva(const void *a, const void *b) { uint32_t x = ((const Sym *)a)->rva, y = ((const Sym *)b)->rva; return (x > y) - (x < y); }
static void load_syms(void) {
    char path[4200], line[8192];
    side_file("syms.tsv", path, sizeof path);
    FILE *fp = fopen(path, "r");
    if (!fp) { fprintf(stderr, "[as64mac] dbghelp: no %s, SymFromAddr names nothing\n", path); return; }
    int cap = 0;
    while (fgets(line, sizeof line, fp)) {
        char *kind = strchr(line, '\t'), *name;
        if (!kind || !(kind = strchr(kind + 1, '\t')) || strncmp(kind + 1, "func\t", 5)) continue;
        name = kind + 6, name[strcspn(name, "\n")] = 0;
        if (NSYMS == cap) SYMS = realloc(SYMS, (size_t)(cap = cap ? 2 * cap : 4096) * sizeof *SYMS);
        SYMS[NSYMS++] = (Sym){(uint32_t)strtoul(line, NULL, 16), (uint32_t)strtoul(strchr(line, '\t') + 1, NULL, 10), strdup(name)};
    }
    fclose(fp);
    qsort(SYMS, (size_t)NSYMS, sizeof *SYMS, by_rva);
}
static const Sym *sym_at(uint64_t a) {  // the as64.exe function containing a
    if (a < EXE_BASE || a - EXE_BASE >= 0x100000000ull || rt_image_base(a) != EXE_BASE) return NULL;
    uint32_t r = (uint32_t)(a - EXE_BASE);
    int lo = 0, hi = NSYMS - 1, k = -1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (SYMS[mid].rva <= r) k = mid, lo = mid + 1;
        else hi = mid - 1;
    }
    return k >= 0 && r - SYMS[k].rva < SYMS[k].size ? &SYMS[k] : NULL;
}

HOST(dbghelp, SymSetOptions) { ret_i32(c, SYM_OPTIONS = (uint32_t)ARG(0)); }  // -> the options now in force
// SymInitialize(process, search path, invade): once per process, as dbghelp (a second call fails; AS64 calls it once).
HOST(dbghelp, SymInitialize) {
    pthread_mutex_lock(&SYM_LOCK);
    int first = !SYM_INIT;
    if (first) load_syms(), SYM_INIT = 1;
    pthread_mutex_unlock(&SYM_LOCK);
    ret_i32(c, first);
}
// SymFromAddr(process, address, &displacement, SYMBOL_INFO *): SizeOfStruct 0, Size 28, ModBase 32, Flags 40, Value 48,
// Address 56, Register 64, Scope 68, Tag 72, NameLen 76, MaxNameLen 80, Name 84 (MaxNameLen chars with the NUL)
HOST(dbghelp, SymFromAddr) {
    uint64_t a = ARG(1), si = ARG(3);
    const Sym *s = SYM_INIT && si ? sym_at(a) : NULL;
    if (!s) return set_last_error(c, 487 /* ERROR_INVALID_ADDRESS */), ret_i32(c, 0);
    uint32_t max = rd32(si + 80), len = (uint32_t)strlen(s->name);
    if (max && len > max - 1) len = max - 1;
    uint64_t at = EXE_BASE + s->rva;
    wr32(si + 4, 0), wr64(si + 8, 0), wr64(si + 16, 0), wr32(si + 24, 0), wr32(si + 28, s->size), wr64(si + 32, EXE_BASE);
    wr32(si + 40, 0), wr64(si + 48, 0), wr64(si + 56, at), wr32(si + 64, 0), wr32(si + 68, 0), wr32(si + 72, 5 /* SymTagFunction */);
    wr32(si + 76, len);
    if (max) memcpy((void *)(uintptr_t)(si + 84), s->name, len), wr8(si + 84 + len, 0);
    if (ARG(2)) wr64(ARG(2), a - at);
    ret_i32(c, 1);
}
HOST(dbghelp, SymGetLineFromAddr64) { set_last_error(c, 487); ret_i32(c, 0); }  // no line tables (shortcut above)
