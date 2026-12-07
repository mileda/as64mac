// Guest process environment (x64, adapted from ~/mow4mac/runtime/proc.h): the PEB, per-thread guest stacks and TEBs,
// static TLS, TLS callbacks, the FP state a Windows thread starts with. Identity mapping: these live in host memory
// (mmap/calloc) and guest code reaches them by their host address, the TEB through gs:.
#pragma once
#include <unistd.h>
#include "cpu.h"

#define STACK_GUARD 0x10000u
#define STACK_SIZE 0x100000u    // as64.exe SizeOfStackReserve: the main thread's, and the least any thread gets
#define TEB_SIZE 0x2000u        // TEB64 is 0x1838 bytes
#define MAX_THREADS 256         // live at once (a slot is reused after its thread ends)
#define GUEST_PID ((uint32_t)getpid())  // the host pid, so a restarted copy waits on the old one; thread n is THREAD_TID(n)
#define THREAD_TID(n) (GUEST_PID + 4 * ((uint32_t)(n) + 1))

// Windows thread start FP state (docs/TODO.md 7): eScene::SyncCheck compares _control87(0,0) between MP peers.
#define START_MXCSR 0x1f80u     // all exceptions masked, round to nearest, no FTZ/DAZ
#define START_FPU_CW 0x027fu    // x87: all masked, 53-bit precision, round to nearest

// TEB64 fields, read by guest code as gs:[offset].
enum {
    TEB_STACK_BASE = 0x08, TEB_STACK_LIMIT = 0x10, TEB_SELF = 0x30, TEB_PID = 0x40, TEB_TID = 0x48,
    TEB_TLS_POINTER = 0x58,      // ThreadLocalStoragePointer: static TLS block array (index 0: as64.exe)
    TEB_PEB = 0x60, TEB_LAST_ERROR = 0x68,
    TEB_TLS_SLOTS = 0x1480,      // TlsAlloc slots 0..63
    TEB_TLS_EXPANSION = 0x1780,  // slots 64..1087: pointer to 1024 more
};
// PEB64 fields.
enum { PEB_BEING_DEBUGGED = 0x02, PEB_IMAGE_BASE = 0x10, PEB_PROCESS_PARAMETERS = 0x20, PEB_PROCESS_HEAP = 0x30,
       PEB_OS_MAJOR = 0x118, PEB_OS_MINOR = 0x11c, PEB_OS_BUILD = 0x120, PEB_OS_PLATFORM = 0x124 };
#define PROCESS_HEAP 0x7ffe0001000ull  // handle GetProcessHeap returns; nothing lives there (TODO 8)

extern uint64_t PEB_ADDR;

// Set up the PEB for the exe mapped at `exe_base` and read its static TLS template (IMAGE_TLS_DIRECTORY64), writing
// TLS index 0 to its AddressOfIndex. Call once, after rt_map_pe, before any rt_thread_init.
void rt_process_init(uint64_t exe_base);

// A module (a DLL) with static TLS: its IMAGE_TLS_DIRECTORY gets the next TLS index, written to its AddressOfIndex;
// each thread started after gets a copy of its template. Returns the index (-1: no TLS); *callbacks: its callback array.
int rt_tls_module(uint64_t base, uint64_t *callbacks);

// Give the calling host thread a guest thread: a stack (with a PROT_NONE guard below), a TEB (stack bounds, ids, PEB,
// a fresh copy of the static TLS block at index 0) and the Windows start FP state. Sets c->rsp 32 bytes below the stack top
// (16-aligned, the first callee's home area above it: push a return address before entering a function) and c->gs_base to the TEB; returns the TEB.
uint64_t rt_thread_init(CPU *c);
// The same with a stack of `stack` bytes (CreateThread's dwStackSize; 0 or less than STACK_SIZE: STACK_SIZE).
uint64_t rt_thread_init_stack(CPU *c, uint64_t stack);
// Undo rt_thread_init when the guest thread ends: frees its stack, TEB and TLS blocks; its slot (and thread id,
// THREAD_TID(slot), as Windows reuses ids) goes to the next thread. The calling host thread must not run guest code after.
void rt_thread_exit(CPU *c);
// The calling thread's signal stack (seh.c): a fault that ends the host stack is handled there (EXCEPTION_STACK_OVERFLOW).
// Each host thread that runs guest code calls it once; the free before the thread ends.
void seh_thread_signal_stack(void);
void seh_thread_signal_stack_free(void);
// Calls fn(teb, arg) for the TEB of every live guest thread, with thread creation/exit held off (TlsAlloc/TlsFree
// zero a slot in every thread, as Windows does).
void rt_each_teb(void (*fn)(uint64_t teb, void *arg), void *arg);

// Run the exe's TLS callbacks (IMAGE_TLS_DIRECTORY AddressOfCallBacks) in order, as the Windows loader does:
// callback(image base, reason, NULL); reason 1 DLL_PROCESS_ATTACH (main thread, before the entry point),
// 2 DLL_THREAD_ATTACH (each new thread, before its start routine), 3 THREAD_DETACH, 0 PROCESS_DETACH.
void rt_tls_callbacks(CPU *c, uint32_t reason);

extern __thread CPU *rt_thread_cpu;  // the calling host thread's guest CPU (rt_thread_init)

// StackWalk64 (dbghelp.c) over seh.c's unwinder: every stack read goes through read(), which returns 0 instead of
// faulting (the game's ReadMemoryRoutine reading its stack copy, or a checked read of live memory).
typedef struct SehReader {
    int (*read)(struct SehReader *r, uint64_t addr, void *buf, uint32_t n);
    int failed;
    CPU *c;
    uint64_t fn, process;  // the ReadMemoryRoutine and its process handle (dbghelp.c)
} SehReader;
int seh_walk_step(CPU *c, uint64_t ctx, SehReader *r, int self, uint64_t *fe);
uint64_t seh_function_entry(uint64_t pc);
// ReadProcessMemory's read (kernel32_proc.c): 1 if all n bytes at addr were readable and copied, else 0 (never faults)
int rt_read_memory(uint64_t addr, void *buf, uint64_t n);
