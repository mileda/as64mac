// KERNEL32 threads, implemented natively (x64, adapted from ~/mow4mac/runtime/thread.c). A guest thread is a host
// pthread with its own guest CPU, stack, TEB and static TLS (proc.h). Its handle is an OBJ_THREAD kernel object
// (kernel32_obj.h): the thread holds one reference itself until it has ended, so the object (exit code, signaled
// state for WaitFor*) outlives it while any handle names it. Thread start and end run what the Windows loader runs:
// the exe's TLS callbacks with DLL_THREAD_ATTACH before the start routine; DLL_THREAD_DETACH, then the FLS callbacks
// (the CRT frees its per-thread data there) after it. DllMain thread notifications aren't sent: both ICU DLLs turn
// them off (DisableThreadLibraryCalls), and they are the only DLLs.
#include <pthread.h>
#include <pthread/qos.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>

#include "hle.h"
#include "host.h"
#include "kernel32_obj.h"
#include "proc.h"

__attribute__((weak)) void user32_thread_reset(int slot) { (void)slot; }  // user32.c's replaces it; the kernel32 tests have none
__attribute__((weak)) void seh_thread_signal_stack(void) {}       // seh.c's replace them (tests without seh.c: none)
__attribute__((weak)) void seh_thread_signal_stack_free(void) {}

enum { CREATE_SUSPENDED = 0x4, STILL_ACTIVE = 259, DLL_THREAD_ATTACH = 2, DLL_THREAD_DETACH = 3 };
enum { ERROR_INVALID_HANDLE = 6, ERROR_NOT_ENOUGH_MEMORY = 8, ERROR_INVALID_PARAMETER = 87, ERROR_INSUFFICIENT_BUFFER = 122,
       ERROR_ACCESS_DENIED = 5 };
enum { HOST_STACK = 64 << 20 };  // recompiled code keeps its C frames on the host stack (virtual: cheap)

void fls_thread_exit(CPU *c);  // kernel32_sync.c

static __thread Obj *SELF;            // this guest thread's object
static __thread jmp_buf *EXIT_JMP;    // ExitThread unwinds to thread_main (threads made by CreateThread)
static __thread uint32_t EXIT_CODE;
static pthread_mutex_t SUSPEND_LOCK = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t RESUMED = PTHREAD_COND_INITIALIZER;

// Live threads by slot ((tid - THREAD_TID(0)) / 4), for OpenThread. REG_LOCK before the object table's lock.
static pthread_mutex_t REG_LOCK = PTHREAD_MUTEX_INITIALIZER;
static Obj *REG[MAX_THREADS];
static int slot_of(uint64_t tid) {
    return tid >= THREAD_TID(0) && (tid - THREAD_TID(0)) % 4 == 0 && (tid - THREAD_TID(0)) / 4 < MAX_THREADS
               ? (int)((tid - THREAD_TID(0)) / 4) : -1;
}
static void reg_set(uint64_t tid, Obj *o) {
    pthread_mutex_lock(&REG_LOCK);
    REG[slot_of(tid)] = o;
    pthread_mutex_unlock(&REG_LOCK);
}

// The thread the launcher set up (main thread) gets its object on first use, with a handle that stays open.
Obj *thread_self(CPU *c) {
    if (!SELF) {
        Obj *o;
        if (!obj_new(OBJ_THREAD, &o)) { fprintf(stderr, "out of handles\n"); exit(2); }
        o->tid = rd64(c->gs_base + TEB_TID), o->pt = (void *)pthread_self();
        SELF = o;
        reg_set(o->tid, o);
    }
    return SELF;
}
static Obj *thread_obj(CPU *c, uint64_t h) {  // held: OBJ_HELD / obj_put
    if (h != H_CURRENT_THREAD) return obj_get(h, OBJ_THREAD);
    Obj *o = thread_self(c);
    obj_ref(o);
    return o;
}

// SetThreadPriority: guest threads run at QoS user-interactive, the top non-realtime band, so the game's raises keep
// that and its lowerings (loaders, background work: BELOW_NORMAL -1, LOWEST -2, IDLE -15) drop the thread to a lower
// scheduling priority, leaving the performance cores to the main/render/audio threads, as on Windows (mow4mac).
// A raise back to NORMAL or above after a lowering (was < 0), of this thread or another, gives the user-interactive
// band's priority 47 again. shortcut: the thread stays out of its QoS class (pthread_setschedparam took it out, and macOS
// lets no thread back in, not even itself: pthread_set_qos_class_self_np fails), so only its priority is restored; upgrade
// if a thread raised this way is measured to lose performance cores.
static void prio_apply(pthread_t pt, int prio, int was) {
    if (prio >= 0 && was >= 0) return;  // still at QoS user-interactive (thread_main)
    struct sched_param sp = {.sched_priority = prio >= 0 ? 47 : prio <= -15 ? 4 : prio <= -2 ? 20 : 31};
    pthread_setschedparam(pt, SCHED_OTHER, &sp);
}

typedef struct { CPU *c; Obj *o; uint64_t own; } Start;

static void *thread_main(void *p) {
    Start s = *(Start *)p;
    free(p);
    CPU *c = s.c;
    Obj *o = s.o;
    rt_thread_cpu = c, SELF = o;
    seh_thread_signal_stack();
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    char name[48];  // shows in sample/Instruments/lldb
    snprintf(name, sizeof name, "guest %llu %#llx", (unsigned long long)o->tid, (unsigned long long)o->start);
    pthread_setname_np(name);
    obj_lock();
    o->pt = (void *)pthread_self();
    int prio = o->prio;
    obj_unlock();
    if (prio) prio_apply(pthread_self(), prio, 0);  // set before the thread ran
    pthread_mutex_lock(&SUSPEND_LOCK);
    while (o->suspend) pthread_cond_wait(&RESUMED, &SUSPEND_LOCK);
    pthread_mutex_unlock(&SUSPEND_LOCK);

    uint64_t top = c->rsp;
    jmp_buf jb;
    EXIT_JMP = &jb;
    uint32_t code;
    if (!setjmp(jb)) {
        rt_tls_callbacks(c, DLL_THREAD_ATTACH);
        code = (uint32_t)call_guest(c, o->start, 1, &o->arg);  // DWORD WINAPI start(void *)
    } else code = EXIT_CODE, c->rsp = top, c->seh_landings = c->host_top = NULL;  // the frames the longjmp left
    EXIT_JMP = NULL;  // shortcut: ExitThread from a detach callback ends the process (exit_thread's fallback)
    fls_thread_exit(c);  // FLS callbacks first, then the TLS ones (Windows' LdrShutdownThread order)
    rt_tls_callbacks(c, DLL_THREAD_DETACH);

    reg_set(o->tid, NULL);  // before its id can be reused (rt_thread_exit)
    user32_thread_reset((int)((o->tid - THREAD_TID(0)) / 4));  // its message queue and timers
    obj_lock();
    o->exit_code = code, o->signaled = 1, o->pt = NULL;
    obj_signal();
    obj_unlock();
    rt_thread_exit(c);
    seh_thread_signal_stack_free();
    free(c);
    SELF = NULL;
    obj_close(s.own);
    return NULL;
}

// CreateThread(security, stack size, start, arg, flags, &thread id) -> handle. flags: CREATE_SUSPENDED;
// STACK_SIZE_PARAM_IS_A_RESERVATION (0x10000) changes nothing here (the whole stack is reserved and committed lazily).
// CreateThread(security, stack size, start, arg, flags, &tid) and CreateRemoteThreadEx on this process.
static void create_thread(CPU *c, uint64_t stack, uint64_t start, uint64_t arg, uint64_t flags, uint64_t tidp) {
    Obj *o;
    uint64_t own = obj_new(OBJ_THREAD, &o), h = own ? obj_dup(o) : 0;
    CPU *nc = calloc(1, sizeof *nc);
    Start *st = malloc(sizeof *st);
    if (!h || !nc || !st) {
        if (h) obj_close(h);
        if (own) obj_close(own);
        free(nc), free(st);
        return set_last_error(c, ERROR_NOT_ENOUGH_MEMORY), ret_i64(c, 0);
    }
    CPU *self = rt_thread_cpu;
    rt_thread_init_stack(nc, stack);  // sets up the new guest thread here so its id is known now
    rt_thread_cpu = self;
    o->tid = rd64(nc->gs_base + TEB_TID), o->start = start, o->arg = arg;
    o->suspend = flags & CREATE_SUSPENDED ? 1 : 0;
    *st = (Start){nc, o, own};
    reg_set(o->tid, o);
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, HOST_STACK);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_t pt;
    int fail = pthread_create(&pt, &a, thread_main, st);
    pthread_attr_destroy(&a);
    if (fail) {  // the host is out of threads: fail the call
        uint64_t tid = o->tid;
        reg_set(tid, NULL);
        rt_thread_exit(nc);
        free(nc), free(st);
        obj_close(h), obj_close(own);
        fprintf(stderr, "[as64mac] CreateThread: pthread_create failed (thread %llu)\n", (unsigned long long)tid);
        return set_last_error(c, ERROR_NOT_ENOUGH_MEMORY), ret_i64(c, 0);
    }
    if (tidp) wr32(tidp, (uint32_t)o->tid);
    if (rt_trace) fprintf(stderr, "[as64mac] thread %llu start %#llx arg %#llx\n", (unsigned long long)o->tid,
                          (unsigned long long)o->start, (unsigned long long)o->arg);
    ret_i64(c, h);
}
HOST(kernel32, CreateThread) { create_thread(c, ARG(1), ARG(2), ARG(3), ARG(4), ARG(5)); }

// CreateRemoteThreadEx(process, security, stack, start, arg, flags, attribute list, &tid): vcomp140 starts its OpenMP
// workers this way on its own process with a GROUP_AFFINITY attribute (TODO 62). shortcut: the attributes are not
// applied (macOS has no thread affinity; SetThreadAffinityMask doesn't pin either), another process is refused.
HOST(kernel32, CreateRemoteThreadEx) {
    if (ARG(0) != H_CURRENT_PROCESS) {
        if (rt_once("CreateRemoteThreadEx")) fprintf(stderr, "[as64mac] CreateRemoteThreadEx on another process: refused\n");
        return set_last_error(c, ERROR_ACCESS_DENIED), ret_i64(c, 0);
    }
    create_thread(c, ARG(2), ARG(3), ARG(4), ARG(5), ARG(7));
}

// Thread attribute lists, opaque to the caller: Windows' x64 size (0x30 + 0x18 per attribute) so a buffer sized by hand
// fits; [0] capacity, [4] count, then {attribute, size, value pointer} entries as UpdateProcThreadAttribute gets them.
HOST(kernel32, InitializeProcThreadAttributeList) {  // (list, count, flags = 0, &size)
    uint64_t need = 0x30 + 0x18 * (uint64_t)(uint32_t)ARG(1);
    if (ARG(2)) return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
    if (!ARG(0) || rd64(ARG(3)) < need) return wr64(ARG(3), need), set_last_error(c, ERROR_INSUFFICIENT_BUFFER), ret_i32(c, 0);
    memset(ARG_PTR(0), 0, need);
    wr32(ARG(0), (uint32_t)ARG(1));
    ret_i32(c, 1);
}
HOST(kernel32, UpdateProcThreadAttribute) {  // (list, flags = 0, attribute, value, size, previous = NULL, return size = NULL)
    uint64_t l = ARG(0);
    uint32_t n = rd32(l + 4);
    if (ARG(1) || n >= rd32(l)) return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
    uint64_t e = l + 0x30 + 0x18ull * n;
    wr64(e, ARG(2)), wr64(e + 8, ARG(4)), wr64(e + 16, ARG(3)), wr32(l + 4, n + 1);
    ret_i32(c, 1);
}
HOST(kernel32, DeleteProcThreadAttributeList) { (void)c; }

// OpenThread(access, inherit, thread id) -> a new handle to that live thread. Access rights aren't checked (one process).
// shortcut: the main thread can be opened only once it has used its own handle (thread_self), or by itself.
HOST(kernel32, OpenThread) {
    enum { ERROR_INVALID_PARAMETER_ = 87 };
    uint64_t tid = (uint32_t)ARG(2), h = 0;
    if (tid == rd64(c->gs_base + TEB_TID)) h = obj_dup(thread_self(c));
    else if (slot_of(tid) >= 0) {
        pthread_mutex_lock(&REG_LOCK);
        Obj *o = REG[slot_of(tid)];
        if (o && o->tid == tid) h = obj_dup(o);
        pthread_mutex_unlock(&REG_LOCK);
    }
    if (!h) set_last_error(c, ERROR_INVALID_PARAMETER_);
    ret_i64(c, h);
}

static void exit_thread(CPU *c, uint32_t code, uint64_t from) {
    if (!EXIT_JMP) {  // the main thread (or a detach callback): on Windows the process goes on while others run
        fprintf(stderr, "[as64mac] ExitThread(%u) outside a CreateThread thread (from %#llx): ending the process\n", code,
                (unsigned long long)from);
        exit((int)code);  // shortcut: other threads don't keep the process alive (Windows ends the process only with its
                          // last thread); upgrade if a game path ends its main thread while workers should go on
    }
    EXIT_CODE = code;
    longjmp(*EXIT_JMP, 1);
}
HOST(kernel32, ExitThread) { exit_thread(c, (uint32_t)ARG(0), rd64(sp)); }
HOST(kernel32, FreeLibraryAndExitThread) { exit_thread(c, (uint32_t)ARG(1), rd64(sp)); }  // FreeLibrary is a no-op here

HOST(kernel32, GetExitCodeThread) {  // (handle, &code): STILL_ACTIVE while it runs
    Obj *o OBJ_HELD = thread_obj(c, ARG(0));
    if (!o) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    obj_lock();
    uint32_t code = o->signaled ? o->exit_code : STILL_ACTIVE;
    obj_unlock();
    wr32(ARG(1), code);
    ret_i32(c, 1);
}
HOST(kernel32, GetThreadPriority) {  // (handle) -> the Windows priority last set (THREAD_PRIORITY_NORMAL 0 at start)
    Obj *o OBJ_HELD = thread_obj(c, ARG(0));
    if (!o) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0x7fffffff);  // THREAD_PRIORITY_ERROR_RETURN
    obj_lock();
    int prio = o->prio;
    obj_unlock();
    ret_i32(c, (uint32_t)prio);
}
HOST(kernel32, SetThreadPriority) {  // (handle, priority)
    Obj *o OBJ_HELD = thread_obj(c, ARG(0));
    if (!o) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    int prio = (int)(int32_t)ARG(1);
    obj_lock();
    int was = o->prio;
    o->prio = prio;
    pthread_t pt = (pthread_t)o->pt;
    if (pt) prio_apply(pt, prio, was);  // else thread_main applies it when the thread starts
    obj_unlock();
    ret_i32(c, 1);
}
// SetThreadAffinityMask(handle, mask) -> the previous mask. shortcut: macOS has no thread pinning (affinity tags are
// hints, unsupported on Apple silicon); the mask is checked and dropped, the previous mask is always the process's.
HOST(kernel32, SetThreadAffinityMask) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    uint64_t all = n >= 64 ? ~0ull : (1ull << n) - 1;
    Obj *o OBJ_HELD = thread_obj(c, ARG(0));
    if (!o) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i64(c, 0);
    if (!(ARG(1) & all)) return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i64(c, 0);
    ret_i64(c, all);
}
// SetThreadDescription(handle, name) -> HRESULT: names the host thread (debuggers, profilers) when it is the caller.
HOST(kernel32, SetThreadDescription) {
    Obj *o OBJ_HELD = thread_obj(c, ARG(0));
    if (!o) return ret_i32(c, 0x80070006u);  // HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE)
    char name[64];
    if (o == thread_self(c) && ARG(1) && utf16_to_utf8(ARG(1), name, sizeof name)) pthread_setname_np(name);
    ret_i32(c, 0);
}

// ---- SuspendThread, TerminateThread, GetThreadContext, the thread snapshot. Callers: the hang watchdog
// (eExceptionHandler.cpp DescribeAllThreadStacks: suspend each thread, copy its registers and stack, resume) and
// eXNetThread::OnStop (terminates the network thread when it hasn't ended 2 s after being told to).
// A request takes effect at the target's next safe point (rt.h rt_stop_pending): an import call's entry or exit, or a
// wake-up in a kernel wait. Windows stops the thread wherever it is; here a thread running guest code without calling
// any import, or blocked in a host call that isn't a kernel wait (an SRW lock, a socket), stops only when it gets there.
// shortcut: GetThreadContext waits STOP_WAIT_MS for the target to stop and fails (ERROR_GEN_FAILURE) if it hasn't; a
// terminated thread's host thread stays parked (its slot and stack aren't reused). Upgrade with a signal-based stop if
// a hang report needs those threads' stacks (dbghelp's StackWalk64 isn't there yet either: TODO 30).
enum { STOP_WAIT_MS = 100, ERROR_GEN_FAILURE = 31, ERROR_BAD_LENGTH = 24, ERROR_NO_MORE_FILES = 18, ERROR_PARTIAL_COPY = 299 };
static pthread_cond_t PARKED = PTHREAD_COND_INITIALIZER;
static void stop_check(CPU *c) {
    Obj *o = SELF;
    if (!o) return;
    pthread_mutex_lock(&SUSPEND_LOCK);
    if (o->suspend && !o->terminate) {
        o->cpu = c, o->parked = 1;
        pthread_cond_broadcast(&PARKED);
        while (o->suspend && !o->terminate) pthread_cond_wait(&RESUMED, &SUSPEND_LOCK);
        o->parked = 0;
    }
    int end = o->terminate;
    pthread_mutex_unlock(&SUSPEND_LOCK);
    if (!end) return;
    // TerminateThread: no DLL_THREAD_DETACH, no FLS callbacks, as on Windows; the thread object is signaled
    obj_lock();
    o->signaled = 1, o->pt = NULL;
    obj_signal();
    obj_unlock();
    __atomic_fetch_sub(&rt_stop_pending, 1, __ATOMIC_ACQ_REL);
    for (;;) pause();
}
__attribute__((constructor)) static void stop_hook(void) { rt_stop_check = stop_check; }
HOST(kernel32, SuspendThread) {  // -> previous suspend count, (DWORD)-1 on failure
    Obj *o OBJ_HELD = thread_obj(c, ARG(0));
    if (!o) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0xffffffffu);
    pthread_mutex_lock(&SUSPEND_LOCK);
    uint32_t prev = o->suspend++;
    if (!prev && !o->stop_req) o->stop_req = 1, __atomic_fetch_add(&rt_stop_pending, 1, __ATOMIC_ACQ_REL);
    pthread_mutex_unlock(&SUSPEND_LOCK);
    obj_signal();  // a thread in a kernel wait looks now
    ret_i32(c, prev);
}
HOST(kernel32, ResumeThread) {  // -> previous suspend count, (DWORD)-1 on failure
    Obj *o OBJ_HELD = thread_obj(c, ARG(0));
    if (!o) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0xffffffffu);
    pthread_mutex_lock(&SUSPEND_LOCK);
    uint32_t prev = o->suspend;
    if (prev && !--o->suspend) {
        pthread_cond_broadcast(&RESUMED);
        if (o->stop_req) o->stop_req = 0, __atomic_fetch_sub(&rt_stop_pending, 1, __ATOMIC_ACQ_REL);
    }
    pthread_mutex_unlock(&SUSPEND_LOCK);
    ret_i32(c, prev);
}
// TerminateThread(handle, exit code)
HOST(kernel32, TerminateThread) {
    Obj *o OBJ_HELD = thread_obj(c, ARG(0));
    if (!o) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    obj_lock();
    int ended = o->signaled;
    if (!ended) o->exit_code = (uint32_t)ARG(1);
    obj_unlock();
    if (ended) return ret_i32(c, 1);
    pthread_mutex_lock(&SUSPEND_LOCK);
    int first = !o->terminate;
    o->terminate = 1;
    pthread_cond_broadcast(&RESUMED);  // a suspended thread ends too
    pthread_mutex_unlock(&SUSPEND_LOCK);
    if (first) __atomic_fetch_add(&rt_stop_pending, 1, __ATOMIC_ACQ_REL);
    obj_signal();
    if (o == SELF) stop_check(c);  // the caller itself: ends here
    ret_i32(c, 1);
}
// GetThreadContext(handle, CONTEXT *): a suspended thread's registers where it stopped (rip: the return address of
// the import call it stopped in); the calling thread's own, as RtlCaptureContext gives them.
void (*seh_capture)(CPU *c, uint64_t ctx, uint64_t rip, uint64_t rsp);  // set by seh.c (the kernel32 tests may leave it out)
HOST(kernel32, GetThreadContext) {
    Obj *o OBJ_HELD = thread_obj(c, ARG(0));
    if (!o || !seh_capture) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    if (o == SELF) return seh_capture(c, ARG(1), rd64(sp), sp + 8), ret_i32(c, 1);
    pthread_mutex_lock(&SUSPEND_LOCK);
    uint64_t end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + STOP_WAIT_MS * 1000000ull, now;  // monotonic, as obj_wait
    while (o->suspend && !o->parked && !o->terminate && (now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW)) < end)
        pthread_cond_timedwait_relative_np(&PARKED, &SUSPEND_LOCK, &(struct timespec){0, (long)(end - now)});
    int ok = o->parked;
    if (ok) {
        CPU *t = o->cpu;
        seh_capture(t, ARG(1), rd64(t->rsp), t->rsp + 8);
    }
    pthread_mutex_unlock(&SUSPEND_LOCK);
    if (!ok) set_last_error(c, ERROR_GEN_FAILURE);
    ret_i32(c, ok);
}
// The thread snapshot (kernel32.c CreateToolhelp32Snapshot TH32CS_SNAPTHREAD): the live guest threads' ids
typedef struct { uint32_t n, next, tid[MAX_THREADS]; } Snap;
uint64_t thread_snapshot(CPU *c) {
    Snap *s = calloc(1, sizeof *s);
    thread_self(c);  // the main thread lists itself once it has an object
    pthread_mutex_lock(&REG_LOCK);
    for (int i = 0; i < MAX_THREADS; i++)
        if (REG[i]) s->tid[s->n++] = (uint32_t)REG[i]->tid;
    pthread_mutex_unlock(&REG_LOCK);
    Obj *o;
    uint64_t h = obj_new(OBJ_SNAPSHOT, &o);
    if (!h) return free(s), set_last_error(c, ERROR_NOT_ENOUGH_MEMORY), ~0ull;
    o->data = s;
    return h;
}
// Thread32First / Thread32Next(snapshot, THREADENTRY32: dwSize @0, cntUsage @4, th32ThreadID @8,
// th32OwnerProcessID @12, tpBasePri @16, tpDeltaPri @20, dwFlags @24; 28 bytes)
static void thread_entry(CPU *c, uint64_t sp, int first) {
    Obj *o OBJ_HELD = obj_get(ARG(0), OBJ_SNAPSHOT);
    uint64_t e = ARG(1);
    if (!o) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    if (rd32(e) < 28) return set_last_error(c, ERROR_BAD_LENGTH), ret_i32(c, 0);
    Snap *s = o->data;
    if (first) s->next = 0;
    if (s->next >= s->n) return set_last_error(c, ERROR_NO_MORE_FILES), ret_i32(c, 0);
    uint32_t v[7] = {28, 0, s->tid[s->next++], GUEST_PID, 8, 0, 0};  // base priority 8: normal
    for (int i = 0; i < 7; i++) wr32(e + 4 * (uint64_t)i, v[i]);
    ret_i32(c, 1);
}
HOST(kernel32, Thread32First) { thread_entry(c, sp, 1); }
HOST(kernel32, Thread32Next) { thread_entry(c, sp, 0); }
// ReadProcessMemory(process, address, buffer, size, &read): this process only (no handles to others exist); an
// unreadable range fails with ERROR_PARTIAL_COPY instead of faulting, as on Windows.
HOST(kernel32, ReadProcessMemory) {
    if (ARG(0) != H_CURRENT_PROCESS) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    mach_vm_size_t got = 0;
    kern_return_t kr = mach_vm_read_overwrite(mach_task_self(), ARG(1), ARG(3), ARG(2), &got);
    if (ARG(4)) wr64(ARG(4), kr == KERN_SUCCESS ? got : 0);
    if (kr != KERN_SUCCESS) return set_last_error(c, ERROR_PARTIAL_COPY), ret_i32(c, 0);
    ret_i32(c, 1);
}
