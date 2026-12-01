// Guest threads (HLE): msvcr120 _beginthreadex/_endthreadex and the KERNEL32 functions on thread handles.
// Each guest thread is a host pthread with its own guest stack and TEB (proc.h). A thread handle names
// the thread by id (kernel32.h HK_THREAD). A slot (and so its id) is reused once its thread has exited and
// its last handle is closed, as Windows reuses ids. Threads the launcher set up itself (the main thread)
// never exit as far as the guest can tell.
#include <pthread.h>
#include <sys/qos.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>

#include "host.h"
#include "joblog.h"
#include "kernel32.h"
#include "proc.h"
#include "sched.h"
#include "sdl2_user32.h"
#include "sync.h"

enum { CREATE_SUSPENDED = 0x4, STILL_ACTIVE = 259, WAIT_OBJECT_0 = 0, WAIT_TIMEOUT = 0x102, WAIT_FAILED = 0xffffffffu };
enum { HOST_STACK = 64 << 20 };  // recompiled code keeps its C frames on the host stack

typedef struct {
    pthread_mutex_t m;
    pthread_cond_t cv;
    int started, done;
    uint32_t suspend, exit_code, start, arg;
    pthread_t pt;  // set by the thread itself (SetThreadPriority)
    int prio;      // the Windows priority last set (GetThreadPriority)
} Thread;
static Thread THREADS[MAX_THREADS];
static __thread jmp_buf *EXIT_JMP;  // _endthreadex unwinds to the thread's entry

__attribute__((constructor)) static void threads_init(void) {
    for (int n = 0; n < MAX_THREADS; n++) pthread_mutex_init(&THREADS[n].m, NULL), pthread_cond_init(&THREADS[n].cv, NULL);
}

// A thread created by _beginthreadex, or one whose TEB is set up (the main thread).
static Thread *thread_of(uint32_t tid) {
    int n = THREAD_SLOT(tid);
    if (n < 0 || n >= MAX_THREADS) return NULL;
    int ok = __atomic_load_n(&THREADS[n].started, __ATOMIC_ACQUIRE) || rd32(TEBS_LO + TEB_SLOT * n + TEB_TID) == tid;
    return ok ? &THREADS[n] : NULL;
}

// The Thread for handle h (or the pseudo-handle for the current thread); NULL if it isn't one.
static Thread *thread_handle(CPU *c, uint32_t h) {
    uint64_t tid;
    if (h == H_CURRENT_THREAD) return thread_of(rd32(c->fs_base + TEB_TID));
    return handle_get(h, HK_THREAD, &tid) ? thread_of((uint32_t)tid) : NULL;
}

int handle_count(enum HandleKind kind, uint64_t data);  // kernel32.c

// Give slot n back if its thread has exited and no handle names it any more.
static void slot_maybe_free(int n) {
    Thread *t = &THREADS[n];
    pthread_mutex_lock(&t->m);
    int f = t->started && t->done && !handle_count(HK_THREAD, THREAD_TID(n));
    if (f) t->done = 0, t->prio = 0, t->pt = 0, __atomic_store_n(&t->started, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&t->m);
    if (f) user32_thread_reset(n), rt_thread_release(n);
}
void thread_handle_closed(uint32_t tid) {  // kernel32.c CloseHandle, after closing a thread handle
    int n = THREAD_SLOT(tid);
    if (n >= 0 && n < MAX_THREADS) slot_maybe_free(n);
}

static void prio_apply(pthread_t pt, int prio);
static void *thread_main(void *p) {
    int n = (int)(intptr_t)p;
    Thread *t = &THREADS[n];
    t->pt = pthread_self();
    if (t->prio) prio_apply(t->pt, t->prio);  // set before the thread ran
    CPU c = {.fpu_cw = 0x27f};
    rt_thread_setup(&c, n);
    sched_thread_start();
    char name[32];  // shows in sample/Instruments, so profiles can tell guest threads apart (tools/perfprof.sh)
    snprintf(name, sizeof name, "guest %d %08x", n, t->start);
    pthread_setname_np(name);
    pthread_mutex_lock(&t->m);
    while (t->suspend) pthread_cond_wait(&t->cv, &t->m);
    pthread_mutex_unlock(&t->m);
    jmp_buf jb;
    EXIT_JMP = &jb;
    uint32_t code;
    if (!setjmp(jb)) code = call_guest(&c, t->start, 1, &t->arg);  // unsigned __stdcall start(void *)
    else code = t->exit_code;
    pthread_mutex_lock(&t->m);
    t->exit_code = code;
    t->done = 1;
    pthread_cond_broadcast(&t->cv);
    pthread_mutex_unlock(&t->m);
    slot_maybe_free(n);
    return NULL;
}

// _beginthreadex(security, stack size, start, arg, flags, &thread id): returns a thread handle. The guest
// stack is always STACK_SIZE (proc.h), whatever size is asked for.
static void begin_thread(CPU *c, uint32_t argp) {
    int n = rt_thread_reserve();
    Thread *t = &THREADS[n];
    t->start = ARG(2), t->arg = ARG(3), t->suspend = ARG(4) & CREATE_SUSPENDED ? 1 : 0;
    __atomic_store_n(&t->started, 1, __ATOMIC_RELEASE);
    uint32_t h = handle_new(HK_THREAD, THREAD_TID(n));
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, HOST_STACK);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_t pt;
    int fail = !h || pthread_create(&pt, &a, thread_main, (void *)(intptr_t)n);
    pthread_attr_destroy(&a);
    if (ARG(1) > STACK_SIZE) fprintf(stderr, "[thread] guest thread %d asked for a %#x-byte stack: gets %#x\n", n, ARG(1), STACK_SIZE);
    if (fail) {  // the handle table is full, or the host is out of threads: fail the call
        if (h) handle_close(h);
        __atomic_store_n(&t->started, 0, __ATOMIC_RELEASE);
        rt_thread_release(n);
        wr32(c->fs_base + TEB_LAST_ERROR, 8);  // ERROR_NOT_ENOUGH_MEMORY
        return ret_i32(c, 0);
    }
    if (joblog_on) joblog_thread(n, t->start);
    if (ARG(5)) wr32(ARG(5), THREAD_TID(n));
    ret_i32(c, h);
}

HOST_CDECL(msvcr120, _beginthreadex) { begin_thread(c, argp); }
// CreateThread(security, stack size, start, arg, flags, &id): the same arguments as _beginthreadex.
HOST_STDCALL(kernel32, CreateThread, 24) { begin_thread(c, argp); }

static void end_thread(CPU *c, uint32_t code) {
    Thread *t = thread_of(rd32(c->fs_base + TEB_TID));
    if (!t || !EXIT_JMP) { fprintf(stderr, "thread exit on the main thread\n"); exit(code); }
    t->exit_code = code;
    longjmp(*EXIT_JMP, 1);
}
HOST_CDECL(msvcr120, _endthreadex) { end_thread(c, ARG(0)); }
HOST_STDCALL(kernel32, ExitThread, 4) { end_thread(c, ARG(0)); }
HOST_STDCALL(kernel32, FreeLibraryAndExitThread, 8) { end_thread(c, ARG(1)); }

HOST_STDCALL(kernel32, ResumeThread, 4) {  // returns the previous suspend count
    Thread *t = thread_handle(c, ARG(0));
    if (!t) return ret_i32(c, 0xffffffff);
    pthread_mutex_lock(&t->m);
    uint32_t prev = t->suspend;
    if (prev && !--t->suspend) pthread_cond_broadcast(&t->cv);
    pthread_mutex_unlock(&t->m);
    ret_i32(c, prev);
}

HOST_STDCALL(kernel32, GetExitCodeThread, 8) {  // (handle, &code)
    Thread *t = thread_handle(c, ARG(0));
    if (!t) return ret_i32(c, 0);
    pthread_mutex_lock(&t->m);
    wr32(ARG(1), t->done ? t->exit_code : STILL_ACTIVE);
    pthread_mutex_unlock(&t->m);
    ret_i32(c, 1);
}

// WaitForSingleObject(handle, ms). Only thread handles so far (signaled once the thread has exited).
int kmow_wait(uint32_t h, uint32_t ms, uint32_t *res);  // kernel32_mow.c: events, semaphores
static void wait_single(CPU *c, uint32_t argp);
HOST_STDCALL(kernel32, WaitForSingleObject, 8) { wait_single(c, argp); }
HOST_STDCALL(kernel32, WaitForSingleObjectEx, 12) { wait_single(c, argp); }  // alertable waits: no APCs here
static void wait_single(CPU *c, uint32_t argp) {
    Thread *t = thread_handle(c, ARG(0));
    uint32_t r_;
    if (!t && kmow_wait(ARG(0), ARG(1), &r_)) return ret_i32(c, r_);
    if (!t) {  // as Windows: fail the wait (logged, so a real handle kind we lack still shows)
        static int logged;
        if (logged++ < 8) fprintf(stderr, "[mow4mac] WaitForSingleObject: unknown handle %#x: WAIT_FAILED (first 8 logged)\n", ARG(0));
        wr32(c->fs_base + TEB_LAST_ERROR, 6);  // ERROR_INVALID_HANDLE
        return ret_i32(c, WAIT_FAILED);
    }
    uint32_t ms = ARG(1);
    pthread_mutex_lock(&t->m);
    if (ms == 0xffffffffu)
        while (!t->done) pthread_cond_wait(&t->cv, &t->m);
    else if (!t->done && ms) {
        uint64_t dl = sync_deadline(ms);
        while (!t->done && sync_cond_until(&t->cv, &t->m, dl)) {}
    }
    int done = t->done;
    pthread_mutex_unlock(&t->m);
    ret_i32(c, done ? WAIT_OBJECT_0 : WAIT_TIMEOUT);
}

// SetThreadPriority(h, prio). Guest threads run at QoS user-interactive (sched.c), the top of the non-realtime band,
// so the game's raises keep that and its lowerings (loaders, background work: BELOW_NORMAL -1, LOWEST -2, IDLE -15)
// drop the thread to a lower scheduling priority, leaving the P-cores to the main/render/audio threads, as on Windows.
// pthread_setschedparam works on another thread too (it takes the thread out of its QoS class).
int thread_set_priority(CPU *c, uint32_t h, int prio) {
    Thread *t = thread_handle(c, h);
    pthread_t pt = h == H_CURRENT_THREAD ? pthread_self() : t ? t->pt : 0;
    if (t) t->prio = prio;
    static int logged[32];
    if (!logged[(prio + 16) & 31]++) fprintf(stderr, "[mow4mac] SetThreadPriority %d (first time this value)\n", prio);
    if (pt) prio_apply(pt, prio);  // else thread_main applies it when the thread starts
    return 1;
}
static void prio_apply(pthread_t pt, int prio) {
    if (prio >= 0) {  // normal or higher: the default (QoS user-interactive) is already the top non-realtime level
        if (pt == pthread_self()) pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
        return;
    }
    struct sched_param sp = {.sched_priority = prio <= -15 ? 4 : prio <= -2 ? 20 : 31};  // idle, lowest, below normal
    pthread_setschedparam(pt, SCHED_OTHER, &sp);
}
int thread_get_priority(CPU *c, uint32_t h) { Thread *t = thread_handle(c, h); return t ? t->prio : 0; }
