// Shared runtime (x64, adapted from ~/mow4mac/runtime/rt.h): image mapping, guest function lookup, import thunks.
// Identity mapping (docs/PLAN.md K1): a guest address is the host address; images go to their preferred base.
// Programs linking rt.c provide FN_TABLE/FN_COUNT (build/<module>/gen/table.c, sorted by address).
#pragma once
#include "cpu.h"

typedef struct { uint64_t addr; GuestFn fn; } FnEntry;
extern const FnEntry FN_TABLE[];
extern const int FN_COUNT;

// Guest code range rt_lookup covers: as64.exe (0x140000000) and the ICU DLLs (0x150000000-0x150c00000), tools/pe.py.
#define LOOKUP_LO 0x140000000ull
#define LOOKUP_HI 0x151000000ull

// Reserve the import thunk region. Call first.
void rt_init(void);

// Map a PE32+ file at `base` as the Windows loader would: headers and each section at its RVA (zero fill past raw
// data), DIR64 relocations applied if base differs from ImageBase. The pages are taken with mmap at exactly base
// (exits if anything is there). Returns the entry point (0 if none). Imports are not bound (rt_bind_imports).
uint64_t rt_map_pe(const char *path, uint64_t base);

// Base of the mapped image (rt_map_pe) containing guest address a, or 0.
uint64_t rt_image_base(uint64_t a);
void rt_crash_event(uint32_t code, uint64_t addr);  // the "Application Error" record (rt.c)
const char *rt_crash_event_path(void);

// Recompiled function starting at `addr`, or NULL. O(1): a two-level table over [LOOKUP_LO, LOOKUP_HI) indexed by
// addr >> 12, second-level pages built from FN_TABLE on first use.
GuestFn rt_lookup(uint64_t addr);

// Host functions (imports). Thunk n is the guest address THUNK_BASE + THUNK_STRIDE * n inside a PROT_NONE region (so
// a guest read of it faults); guest_call on it runs the host implementation registered for its dll!name. A host
// implementation is entered like the function it replaces: arguments in rcx/rdx/r8/r9 (xmm0-3), the return address
// at [rsp]; it must pop the return address (rsp += 8) as `ret` would, and return in rax/xmm0. Calling a thunk without
// an implementation exits with code 4, printing dll!name and the caller.
extern uint64_t THUNK_BASE;
#define THUNK_STRIDE 16u

void rt_register_import(const char *dll, const char *name, GuestFn fn);  // dll matched case-insensitively
int rt_has_import(const char *dll, const char *name);
// dll's export ordinal `ord` is `name` (imports by ordinal, "#<n>", find the host implementation registered by name)
void rt_register_ordinal(const char *dll, int ord, const char *name);
uint64_t rt_thunk(const char *dll, const char *name);  // thunk for dll!name ("#<n>" for ordinals), made on first request

// dll (case-insensitive) is a recompiled guest module mapped at `base`: rt_bind_imports binds its imports to exports.
void rt_register_module(const char *dll, uint64_t base);
int rt_module_at(int i, const char **dll, uint64_t *base);  // 0 past the last registered guest DLL
uint64_t rt_module_base(const char *dll);              // 0 if not registered
uint64_t rt_export(uint64_t base, const char *name);   // export address ("#<n>" for ordinals), 0 if missing

// Fill every IAT slot of the image at `base`: registered module export, else rt_import_alias's guest address (if set and
// nonzero), else a host thunk. Returns the slot count.
extern uint64_t (*rt_import_alias)(const char *dll, const char *name);
int rt_bind_imports(uint64_t base);
extern int rt_imp_bound;  // import slots bound for direct calls (guest_imp)

// Nonzero: log host import calls to stderr. NULL filter = all, else comma-separated dll!name substrings.
extern int rt_trace;
extern const char *rt_trace_filter;

// Called (if set) when the guest calls an import with no host implementation, before the fatal exit; it may longjmp
// out instead (tests: runtime/fntest.c marks the input as reaching an error path).
extern void (*rt_on_missing_import)(CPU *c, const char *dll, const char *name);
// Process exit (kernel32 ExitProcess, as Windows' RtlExitUserProcess): rt_begin_exit parks every other guest thread at
// its next import call (Windows terminates them first; host threads can't be killed safely) and returns 0 if another
// thread already began; rt_process_detach (set by main.c) gives the exe and DLLs DLL_PROCESS_DETACH.
int rt_begin_exit(void);
void rt_exit_flush(void);            // write the run's profiles (AS64MAC_ICPROF, the PGO build's), once
void rt_icprof(const char *path);     // count indirect calls per site into path (AS64MAC_ICPROF_BUILD lifts)
// Fixed tables' high-water marks for d3d11.m's [perf] line (TODO 64): live guest threads (proc.c), handler calls nested
// on one thread (seh.c), import thunks and host functions (rt.c). rt_heap_stats: host malloc and the guest's
// VirtualAlloc regions (kernel32_proc.c; TODO 59).
extern int rt_threads_peak, rt_seh_nest_peak;
void rt_tables(char *out, size_t n);
void rt_heap_stats(char *out, size_t n);
extern void (*rt_process_detach)(CPU *c);
// LoadLibrary of a module not loaded yet (kernel32_proc.c): main.c maps, binds and attaches a recompiled DLL that nothing
// imports (vcomp140) on first use, as the Windows loader; 0 if there is no such module.
extern uint64_t (*rt_load_dll)(CPU *c, const char *dll);
// SuspendThread / TerminateThread (kernel32_thread.c): the target stops at its next import call, on the way in or out
// (a safe point: it holds no runtime lock, its registers are in its CPU). rt_stop_pending counts the requests;
// rt_stop_check (set by kernel32_thread.c) stops the calling thread if one names it.
extern int rt_stop_pending;
extern void (*rt_stop_check)(CPU *c);
// Likewise for a call/jump to an address with no function and no thunk (real x86 would fault there).
extern void (*rt_on_bad_call)(CPU *c, uint64_t target);

// Guest registers, the top of the guest stack and the host backtrace, to stderr.
void rt_fatal(CPU *c, const char *why);
