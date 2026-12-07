// KERNEL32 (x64) kernel objects: the handle table, CloseHandle/DuplicateHandle, events, semaphores, file mappings, the
// wait functions. Design after ~/mow4mac/runtime/kernel32_mow.c's object table; mappings are real mmaps here.
// Waits: one process-wide lock and condition variable; every state change broadcasts.
// shortcut: a broadcast wakes every waiter in the process; give objects their own wait lists if waits show up hot.
#include "kernel32_obj.h"

#include <errno.h>
#include <mach/mach_time.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "hle.h"
#include "host.h"
#include "proc.h"

enum { ERROR_INVALID_HANDLE = 6, ERROR_NOT_ENOUGH_MEMORY = 8, ERROR_INVALID_PARAMETER = 87, ERROR_TOO_MANY_POSTS = 298,
       ERROR_ALREADY_EXISTS = 183, ERROR_ACCESS_DENIED = 5, ERROR_FILE_INVALID = 1006 };
enum { WAIT_OBJECT_0 = 0, WAIT_ABANDONED_0 = 0x80, WAIT_TIMEOUT = 0x102, WAIT_FAILED = 0xffffffffu,
       INFINITE = 0xffffffffu };

static Obj *OBJS[OBJ_MAX];
static int FREE_LO, USED_HI;  // LOCK held: no free slot below FREE_LO (new handles take the lowest free one, as
                              // Windows reuses them); no used slot at or above USED_HI
static int slot_take(Obj *o) {  // LOCK held: the lowest free slot's index, or -1 when the table is full (logged)
    for (int i = FREE_LO; i < OBJ_MAX; i++)
        if (!OBJS[i]) return OBJS[i] = o, FREE_LO = i + 1, USED_HI = i >= USED_HI ? i + 1 : USED_HI, i;
    fprintf(stderr, "[as64mac] kernel32: all %d handles in use (a leak?); CreateX returns NULL\n", OBJ_MAX);
    return -1;
}
static pthread_mutex_t LOCK = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t CHANGED = PTHREAD_COND_INITIALIZER;

uint64_t obj_new(enum ObjKind k, Obj **out) {
    Obj *o = calloc(1, sizeof *o);
    if (!o) return 0;
    o->kind = k, o->fd = -1, o->lock_fd = -1, o->refs = 1;
    pthread_mutex_lock(&LOCK);
    int i = slot_take(o);
    uint64_t h = i < 0 ? 0 : OBJ_H_LO + 4 * (uint64_t)i;
    pthread_mutex_unlock(&LOCK);
    if (!h) free(o), o = NULL;
    if (out) *out = o;
    return h;
}
Obj *obj_get(uint64_t h, enum ObjKind k) {
    if (h < OBJ_H_LO || (h - OBJ_H_LO) % 4 || (h - OBJ_H_LO) / 4 >= OBJ_MAX) return NULL;
    pthread_mutex_lock(&LOCK);
    Obj *o = OBJS[(h - OBJ_H_LO) / 4];
    if (o && (k == OBJ_ANY || o->kind == k)) o->refs++;
    else o = NULL;
    pthread_mutex_unlock(&LOCK);
    return o;
}
void obj_ref(Obj *o) { pthread_mutex_lock(&LOCK), o->refs++, pthread_mutex_unlock(&LOCK); }
static void obj_release(Obj *o);
void obj_put(Obj *o) {
    if (!o) return;
    pthread_mutex_lock(&LOCK);
    obj_release(o);
    pthread_mutex_unlock(&LOCK);
}
int obj_exists(uint64_t h, enum ObjKind k) {
    Obj *o = obj_get(h, k);
    obj_put(o);
    return o != NULL;
}
uint64_t obj_dup(Obj *o) {  // a second handle to the same object
    pthread_mutex_lock(&LOCK);
    int i = slot_take(o);
    if (i >= 0) o->refs++;
    uint64_t h = i < 0 ? 0 : OBJ_H_LO + 4 * (uint64_t)i;
    pthread_mutex_unlock(&LOCK);
    return h;
}
static void obj_release(Obj *o) {  // LOCK held: drops a handle's or a hold's reference
    if (--o->refs) return;
    if (o->delete_on_close && o->name) unlink(o->name);
    if (o->fd >= 0 && !o->std) close(o->fd);
    if (o->lock_fd >= 0) close(o->lock_fd);
    free(o->name);
    if (o->kind == OBJ_SNAPSHOT) free(o->data);  // CreateToolhelp32Snapshot's list
    free(o);
}
int obj_close(uint64_t h) {
    if (h < OBJ_H_LO || (h - OBJ_H_LO) % 4 || (h - OBJ_H_LO) / 4 >= OBJ_MAX) return 0;
    pthread_mutex_lock(&LOCK);
    Obj *o = OBJS[(h - OBJ_H_LO) / 4];
    int i = (int)((h - OBJ_H_LO) / 4);
    if (o && !o->std) {
        OBJS[i] = NULL, obj_release(o);
        if (i < FREE_LO) FREE_LO = i;
    }
    pthread_mutex_unlock(&LOCK);
    return o != NULL;
}
// Threads inside obj_wait's loop. A broadcast with none is skipped (teftiş 2026-12-01 A1: ~120 SetEvent / timer sets a
// frame woke nobody, yet paid the broadcast). A waiter counts itself before it first looks at its objects, and the
// signaller looks at the count after a full fence, after its change: a waiter that misses the change is counted (Dekker),
// so callers that change state outside LOCK (pipe, user32 jobs, ws2_32) wake whoever they woke before.
static int WAITERS;  // __atomic builtins only
void obj_signal(void) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&WAITERS, __ATOMIC_SEQ_CST)) pthread_cond_broadcast(&CHANGED);
}
void (*obj_main_jobs)(void);
int obj_pumps(void) { return obj_main_jobs && pthread_main_np(); }
int obj_main_pump(void) {
    if (!obj_pumps()) return 0;
    obj_main_jobs();
    return 1;
}
void obj_lock(void) { pthread_mutex_lock(&LOCK); }
void obj_unlock(void) { pthread_mutex_unlock(&LOCK); }

// Named objects, by kind and name, live while a handle names them. A named mapping also takes a lock file in the
// host's temp directory so another running copy of the game sees the name exist (g_singleInstance); the OS drops the
// lock when this process exits, however it exits.
static Obj *find_named(enum ObjKind k, const char *name) {  // LOCK held
    for (int i = 0; i < USED_HI; i++)
        if (OBJS[i] && OBJS[i]->kind == k && OBJS[i]->name && !strcmp(OBJS[i]->name, name)) return OBJS[i];
    return NULL;
}
static int other_process_has(const char *name, int *lock_fd, char *p, size_t pn) {
    char safe[512];
    size_t j = 0;
    for (const char *s = name; *s && j < sizeof safe - 1; s++) safe[j++] = (*s == '/' || *s == '\\') ? '_' : *s;
    safe[j] = 0;
    snprintf(p, pn, "%s/as64mac-%s.lock", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", safe);
    int fd = open(p, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) return *lock_fd = -1, 0;
    if (flock(fd, LOCK_EX | LOCK_NB)) return close(fd), *lock_fd = -1, 1;
    *lock_fd = fd;
    return 0;
}
// TODO 75: the process holding a named mapping another process has (its pid in "<lock file>.pid"), 0 if none or gone.
// user32 IsWindow / SetForegroundWindow use it for g_singleInstance's ActivateFirst: the first copy's HWND, read from
// the shared mapping, names a window of that process (HWNDs are the same small numbers in every copy).
static int FOREIGN_PID;
int foreign_instance_pid(void) { return FOREIGN_PID > 0 && !kill(FOREIGN_PID, 0) ? FOREIGN_PID : 0; }

// ---- CloseHandle, DuplicateHandle ----

HOST(kernel32, CloseHandle) {
    uint64_t h = ARG(0);
    if (h == H_CURRENT_PROCESS || h == H_CURRENT_THREAD || obj_close(h)) return ret_i32(c, 1);
    set_last_error(c, ERROR_INVALID_HANDLE);
    ret_i32(c, 0);
}
// DuplicateHandle(src process, src handle, dst process, &dst handle, access, inherit, options): within this process.
HOST(kernel32, DuplicateHandle) {
    uint64_t src = ARG(1), out = ARG(3), h = 0;
    Obj *o;
    if (src == H_CURRENT_THREAD) h = obj_dup(thread_self(c));  // a real handle to this thread (signaled when it ends)
    else if (src == H_CURRENT_PROCESS) h = H_CURRENT_PROCESS;
    else if ((o = obj_get(src, OBJ_ANY))) h = obj_dup(o), obj_put(o);
    if (ARG(6) & 1) obj_close(src);  // DUPLICATE_CLOSE_SOURCE
    if (out) wr64(out, h);
    if (!h) set_last_error(c, ERROR_INVALID_HANDLE);
    ret_i32(c, h != 0);
}

// ---- events and semaphores ----
static uint64_t named_or_new_u8(CPU *c, enum ObjKind k, const char *name, Obj **out) {
    if (*name) {
        pthread_mutex_lock(&LOCK);
        Obj *o = find_named(k, name);
        pthread_mutex_unlock(&LOCK);
        if (o) {
            *out = NULL;
            uint64_t h = obj_dup(o);
            set_last_error(c, h ? ERROR_ALREADY_EXISTS : ERROR_NOT_ENOUGH_MEMORY);
            return h;
        }
    }
    uint64_t h = obj_new(k, out);
    if (h && *name) (*out)->name = strdup(name);
    set_last_error(c, h ? 0 : ERROR_NOT_ENOUGH_MEMORY);
    return h;
}
static uint64_t named_or_new(CPU *c, enum ObjKind k, uint64_t wname, Obj **out) {
    char name[512] = "";
    if (wname) utf16_to_utf8(wname, name, sizeof name);
    return named_or_new_u8(c, k, name, out);
}
// The ANSI names (the Miles DLLs): ASCII in practice (bytes past 127 are taken as UTF-8, not code page 1252)
static uint64_t named_or_new_a(CPU *c, enum ObjKind k, uint64_t aname, Obj **out) {
    char name[512] = "";
    if (aname) snprintf(name, sizeof name, "%s", (const char *)P(aname));
    return named_or_new_u8(c, k, name, out);
}
// CreateEventW(security, manual reset, initial state, name)
HOST(kernel32, CreateEventW) {
    Obj *o;
    uint64_t h = named_or_new(c, OBJ_EVENT, ARG(3), &o);
    if (o) o->manual = ARG(1) != 0, o->signaled = ARG(2) != 0;
    ret_i64(c, h);
}
HOST(kernel32, CreateEventA) {
    Obj *o;
    uint64_t h = named_or_new_a(c, OBJ_EVENT, ARG(3), &o);
    if (o) o->manual = ARG(1) != 0, o->signaled = ARG(2) != 0;
    ret_i64(c, h);
}
// CreateEventExW(security, name, flags: CREATE_EVENT_MANUAL_RESET 1, INITIAL_SET 2, access)
HOST(kernel32, CreateEventExW) {
    Obj *o;
    uint64_t h = named_or_new(c, OBJ_EVENT, ARG(1), &o);
    if (o) o->manual = ARG(2) & 1, o->signaled = (ARG(2) & 2) != 0;
    ret_i64(c, h);
}
static int event_op(CPU *c, uint64_t h, int set) {
    Obj *o OBJ_HELD = obj_get(h, OBJ_EVENT);
    if (!o) return set_last_error(c, ERROR_INVALID_HANDLE), 0;
    pthread_mutex_lock(&LOCK);
    o->signaled = set;
    pthread_mutex_unlock(&LOCK);
    if (set) obj_signal();
    return 1;
}
HOST(kernel32, SetEvent) { ret_i32(c, event_op(c, ARG(0), 1)); }
HOST(kernel32, ResetEvent) { ret_i32(c, event_op(c, ARG(0), 0)); }
// CreateMutexW(security, initially owned, name). Mutexes (Miles: mss64.dll's API lock). shortcut: a mutex whose owner
// ends is not abandoned (Windows hands it to the next waiter with WAIT_ABANDONED); upgrade if a thread ever exits
// holding one (Miles takes and releases it inside each call).
HOST(kernel32, CreateMutexW) {
    Obj *o;
    uint64_t h = named_or_new(c, OBJ_MUTEX, ARG(2), &o);
    if (o && ARG(1)) o->tid = thread_self(c)->tid, o->count = 1;
    ret_i64(c, h);
}
HOST(kernel32, CreateMutexA) {
    Obj *o;
    uint64_t h = named_or_new_a(c, OBJ_MUTEX, ARG(2), &o);
    if (o && ARG(1)) o->tid = thread_self(c)->tid, o->count = 1;
    ret_i64(c, h);
}
// ReleaseMutex(handle): only the owner releases, once per acquisition
HOST(kernel32, ReleaseMutex) {
    Obj *o OBJ_HELD = obj_get(ARG(0), OBJ_MUTEX);
    if (!o) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    uint64_t self = thread_self(c)->tid;
    pthread_mutex_lock(&LOCK);
    int ok = o->count > 0 && o->tid == self;
    if (ok && !--o->count) o->tid = 0;
    pthread_mutex_unlock(&LOCK);
    if (!ok) return set_last_error(c, 288), ret_i32(c, 0);  // ERROR_NOT_OWNER
    obj_signal();
    ret_i32(c, 1);
}
// CreateSemaphoreW(security, initial, maximum, name)
HOST(kernel32, CreateSemaphoreW) {
    int32_t init = (int32_t)ARG(1), max = (int32_t)ARG(2);
    if (max <= 0 || init < 0 || init > max) return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i64(c, 0);
    Obj *o;
    uint64_t h = named_or_new(c, OBJ_SEMAPHORE, ARG(3), &o);
    if (o) o->count = init, o->max = max;
    ret_i64(c, h);
}
HOST(kernel32, CreateSemaphoreA) {
    int32_t init = (int32_t)ARG(1), max = (int32_t)ARG(2);
    if (max <= 0 || init < 0 || init > max) return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i64(c, 0);
    Obj *o;
    uint64_t h = named_or_new_a(c, OBJ_SEMAPHORE, ARG(3), &o);
    if (o) o->count = init, o->max = max;
    ret_i64(c, h);
}
// ReleaseSemaphore(handle, release count, &previous)
HOST(kernel32, ReleaseSemaphore) {
    Obj *o OBJ_HELD = obj_get(ARG(0), OBJ_SEMAPHORE);
    int32_t n = (int32_t)ARG(1);
    if (!o || n <= 0) return set_last_error(c, o ? ERROR_INVALID_PARAMETER : ERROR_INVALID_HANDLE), ret_i32(c, 0);
    pthread_mutex_lock(&LOCK);
    int32_t prev = o->count;
    int ok = (int64_t)prev + n <= o->max;
    if (ok) o->count += n;
    pthread_mutex_unlock(&LOCK);
    if (!ok) return set_last_error(c, ERROR_TOO_MANY_POSTS), ret_i32(c, 0);
    if (ARG(2)) wr32(ARG(2), (uint32_t)prev);
    obj_signal();
    ret_i32(c, 1);
}

// ---- waits ----
// Deadlines and timer due times are CLOCK_UPTIME_RAW ns (mach_absolute_time's clock, as QueryPerformanceCounter and
// Sleep): setting the wall clock (NTP) neither ends a wait early nor stretches it; time asleep is left out, as Windows does.
static uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
enum { TIMER_EXACT_NS = 5000000 };
static void exact_sleep(uint64_t ns) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    mach_wait_until(mach_absolute_time() + ns * tb.denom / tb.numer);
}
static int ready(Obj *o, uint64_t self) {  // LOCK held; self: the waiting thread's id (a mutex it owns is ready)
    switch (o->kind) {
    case OBJ_MUTEX: return !o->count || o->tid == self;
    case OBJ_TIMER:
        if (o->due && now_ns() >= o->due) o->signaled = 1, o->due = o->period ? o->due + o->period : 0;
        return o->signaled;
    case OBJ_EVENT: return o->signaled;
    case OBJ_SEMAPHORE: return o->count > 0;
    case OBJ_THREAD: case OBJ_PROCESS: return o->signaled;
    default: return 1;  // a file or mapping handle: always signaled, as Windows reports for files
    }
}
static void consume(Obj *o, uint64_t self) {  // LOCK held: the wait's side effect on a satisfied object
    if (o->kind == OBJ_MUTEX) o->tid = self, o->count++;
    else if ((o->kind == OBJ_EVENT || o->kind == OBJ_TIMER) && !o->manual) o->signaled = 0;
    else if (o->kind == OBJ_SEMAPHORE) o->count--;
}
// ---- waitable timers (eMainThread.cpp WaitForFrameDeadline: the frame limiter's high-resolution timer) ----
// CreateWaitableTimerExW(security, name, flags: CREATE_WAITABLE_TIMER_MANUAL_RESET 1, HIGH_RESOLUTION 2, access).
// Every timer here is high resolution: a wait wakes at the due time itself (obj_wait).
HOST(kernel32, CreateWaitableTimerExW) {
    Obj *o;
    uint64_t h = named_or_new(c, OBJ_TIMER, ARG(1), &o);
    if (o) o->manual = ARG(2) & 1;
    ret_i64(c, h);
}
// SetWaitableTimerEx(timer, &due (< 0: relative, 100 ns; else absolute FILETIME, UTC), period ms, completion routine,
// its argument, wake context, tolerable delay). Resets the timer, as Windows does.
HOST(kernel32, SetWaitableTimerEx) {
    Obj *o OBJ_HELD = obj_get(ARG(0), OBJ_TIMER);
    if (!o || !ARG(1)) return set_last_error(c, o ? ERROR_INVALID_PARAMETER : ERROR_INVALID_HANDLE), ret_i32(c, 0);
    if (ARG(3)) {  // an APC to queue to this thread: no APCs in this runtime (WaitForSingleObjectEx is never alerted)
        fprintf(stderr, "unimplemented import kernel32.dll!SetWaitableTimerEx with a completion routine\n");
        exit(9);
    }
    int64_t due = (int64_t)rd64(ARG(1));
    const int64_t EPOCH = 116444736000000000ll;  // 1970-01-01 as a FILETIME
    // An absolute (UTC) due time becomes the same distance from now on the monotonic clock. shortcut: a wall clock set
    // after this call does not move it (Windows' absolute timers follow the clock), upgrade if a caller sets one far ahead.
    uint64_t at;
    if (due < 0) at = now_ns() + (uint64_t)-due * 100;
    else {
        struct timespec w;
        clock_gettime(CLOCK_REALTIME, &w);
        int64_t left = (due > EPOCH ? (due - EPOCH) * 100 : 0) - ((int64_t)w.tv_sec * 1000000000 + w.tv_nsec);
        at = now_ns() + (left > 0 ? (uint64_t)left : 0);
    }
    pthread_mutex_lock(&LOCK);
    o->signaled = 0, o->due = at ? at : 1, o->period = (uint64_t)(uint32_t)ARG(2) * 1000000;
    pthread_mutex_unlock(&LOCK);
    obj_signal();  // waiters recompute when to wake
    ret_i32(c, 1);
}

// SetWaitableTimer(timer, &due, period ms, completion routine, its argument, resume): SetWaitableTimerEx's first five
// arguments (AS64 1.1.0's Steam pump thread, pumpLoop).
HOST(kernel32, SetWaitableTimer) { host_kernel32_SetWaitableTimerEx(c, sp); }

static Obj *waitable(CPU *c, uint64_t h, Obj *tmp) {  // held (but tmp)
    if (h == H_CURRENT_PROCESS) { memset(tmp, 0, sizeof *tmp), tmp->kind = OBJ_PROCESS; return tmp; }  // never ends
    if (h == H_CURRENT_THREAD) { Obj *o = thread_self(c); obj_ref(o); return o; }  // never ends, as on Windows
    return obj_get(h, OBJ_ANY);
}
// n handles, all (1) or any (0), timeout ms -> WAIT_OBJECT_0 + i, WAIT_TIMEOUT or WAIT_FAILED. The objects are held
// for the wait. The main thread waits in OBJ_PUMP_NS slices and runs handed-over window calls between them.
uint32_t obj_wait(CPU *c, int n, const uint64_t *hs, int all, uint32_t ms) {
    Obj *os[64], tmp[64];
    if (n < 1 || n > 64) return set_last_error(c, ERROR_INVALID_PARAMETER), WAIT_FAILED;
    int got = 0;
    uint32_t r = WAIT_TIMEOUT;
    for (; got < n; got++)
        if (!(os[got] = waitable(c, hs[got], &tmp[got]))) { set_last_error(c, ERROR_INVALID_HANDLE), r = WAIT_FAILED; goto out; }
    int pump = obj_pumps();
    uint64_t self = thread_self(c)->tid;
    uint64_t dl = ms != INFINITE ? now_ns() + (uint64_t)ms * 1000000 : 0;
    pthread_mutex_lock(&LOCK);
    __atomic_add_fetch(&WAITERS, 1, __ATOMIC_SEQ_CST);
    for (;;) {
        if (all) {
            int k = 0;
            while (k < n && ready(os[k], self)) k++;
            if (k == n) { for (k = 0; k < n; k++) consume(os[k], self); r = WAIT_OBJECT_0; break; }
        } else {
            int k = 0;
            while (k < n && !ready(os[k], self)) k++;
            if (k < n) { consume(os[k], self); r = WAIT_OBJECT_0 + (uint32_t)k; break; }
        }
        if (!ms) break;
        uint64_t until = dl;
        int timed = ms != INFINITE || pump;
        if (pump) {
            uint64_t slice = now_ns() + OBJ_PUMP_NS;
            if (ms == INFINITE || slice < dl) until = slice;
        }
        // A timer fires by itself: wake at its due time. A condition wait oversleeps by 1-4 ms, at times more (macOS timer
        // coalescing); the last TIMER_EXACT_NS go to mach_wait_until, which has no leeway (wait_test measures it).
        uint64_t due = 0;
        for (int k = 0; k < n; k++)
            if (os[k]->kind == OBJ_TIMER && os[k]->due && (!due || os[k]->due < due)) due = os[k]->due;
        if (due) {
            uint64_t now = now_ns(), early = due > TIMER_EXACT_NS ? due - TIMER_EXACT_NS : 0;
            if (now >= early && (!timed || due < until)) {
                pthread_mutex_unlock(&LOCK);
                uint64_t left = due > now ? due - now : 0;
                exact_sleep(pump && left > OBJ_PUMP_NS ? OBJ_PUMP_NS : left);
                if (pump) obj_main_jobs();
                pthread_mutex_lock(&LOCK);
                continue;
            }
            if (!timed || early < until) until = early, timed = 1;
        }
        uint64_t now = now_ns();
        if (!timed) pthread_cond_wait(&CHANGED, &LOCK);
        else if (until > now)  // macOS has no CLOCK_MONOTONIC condition variables: a relative wait does the same
            pthread_cond_timedwait_relative_np(&CHANGED, &LOCK, &(struct timespec){(time_t)((until - now) / 1000000000), (long)((until - now) % 1000000000)});
        if (__atomic_load_n(&rt_stop_pending, __ATOMIC_ACQUIRE) && rt_stop_check)  // TerminateThread / SuspendThread
            pthread_mutex_unlock(&LOCK), rt_stop_check(c), pthread_mutex_lock(&LOCK);
        if (pump) pthread_mutex_unlock(&LOCK), obj_main_jobs(), pthread_mutex_lock(&LOCK);
        if (ms != INFINITE && now_ns() >= dl) ms = 0;  // past the deadline: one last look
    }
    __atomic_sub_fetch(&WAITERS, 1, __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&LOCK);
out:
    for (int i = 0; i < got; i++)
        if (os[i] != &tmp[i]) obj_put(os[i]);
    return r;
}
HOST(kernel32, WaitForSingleObject) { uint64_t h = ARG(0); ret_i32(c, obj_wait(c, 1, &h, 0, (uint32_t)ARG(1))); }
// shortcut: the alertable flag (ARG(2)) is ignored: this runtime queues no APCs or I/O completion routines
// (SetWaitableTimerEx stops on a completion routine), so nothing could end the wait with WAIT_IO_COMPLETION; implement
// APC queues if an import that queues one (QueueUserAPC, ReadFileEx, ...) is ever reached.
HOST(kernel32, WaitForSingleObjectEx) { uint64_t h = ARG(0); ret_i32(c, obj_wait(c, 1, &h, 0, (uint32_t)ARG(1))); }
// WaitForMultipleObjects(count, handles, wait all, ms)
HOST(kernel32, WaitForMultipleObjects) {
    uint32_t n = (uint32_t)ARG(0);
    uint64_t hs[64];
    if (n > 64) return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, WAIT_FAILED);
    for (uint32_t i = 0; i < n; i++) hs[i] = rd64(ARG(1) + 8 * (uint64_t)i);
    ret_i32(c, obj_wait(c, (int)n, hs, ARG(2) != 0, (uint32_t)ARG(3)));
}

// ---- file mappings: CreateFileMappingW(file or INVALID_HANDLE_VALUE, security, protect, size high, size low, name).
// Page-file backed: an unlinked host shared memory object; file backed: the file's fd. Views are host mmaps. ----
enum { PAGE_READONLY = 2, PAGE_READWRITE = 4, PAGE_WRITECOPY = 8, PAGE_EXECUTE_READ = 0x20, PAGE_EXECUTE_READWRITE = 0x40 };
HOST(kernel32, CreateFileMappingW) {
    uint64_t file = ARG(0), size = ARG(3) << 32 | (uint32_t)ARG(4);
    uint32_t prot = (uint32_t)ARG(2) & 0xff;
    char name[512] = "";
    if (ARG(5)) utf16_to_utf8(ARG(5), name, sizeof name);
    if (*name) {
        pthread_mutex_lock(&LOCK);
        Obj *o = find_named(OBJ_MAPPING, name);
        pthread_mutex_unlock(&LOCK);
        if (o) {
            uint64_t h = obj_dup(o);
            set_last_error(c, ERROR_ALREADY_EXISTS);
            return ret_i64(c, h);
        }
    }
    char lock_path[1024];
    int fd, lock_fd = -1, exists_elsewhere = *name && other_process_has(name, &lock_fd, lock_path, sizeof lock_path);
    if (file == (uint64_t)-1 && *name) {
        // A named page-file mapping is the lock file's contents: every copy of the game maps the same memory, as on
        // Windows (g_singleInstance: the first copy's window). The first truncates it (a crashed copy's data goes).
        char pid_path[1100];
        snprintf(pid_path, sizeof pid_path, "%s.pid", lock_path);
        fd = open(lock_path, O_RDWR | O_CLOEXEC);
        struct stat st;
        off_t want = (off_t)((size + 0x3fff) & ~0x3fffull);
        if (fd >= 0 && !exists_elsewhere) ftruncate(fd, 0);
        if (!size || fd < 0 || fstat(fd, &st) || (st.st_size < want && ftruncate(fd, want))) {
            if (fd >= 0) close(fd);
            if (lock_fd >= 0) close(lock_fd);
            return set_last_error(c, size ? ERROR_NOT_ENOUGH_MEMORY : ERROR_INVALID_PARAMETER), ret_i64(c, 0);
        }
        FILE *pf = fopen(pid_path, exists_elsewhere ? "r" : "w");
        if (pf) {
            if (exists_elsewhere) { if (fscanf(pf, "%d", &FOREIGN_PID) != 1) FOREIGN_PID = 0; }
            else fprintf(pf, "%d\n", (int)getpid());
            fclose(pf);
        }
    } else if (file == (uint64_t)-1) {
        if (!size) return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i64(c, 0);
        char shm[64];
        snprintf(shm, sizeof shm, "/as64mac.%d.%llx", getpid(), (unsigned long long)clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
        fd = shm_open(shm, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd >= 0) shm_unlink(shm);
        if (fd < 0 || ftruncate(fd, (off_t)((size + 0x3fff) & ~0x3fffull))) {
            if (fd >= 0) close(fd);
            if (lock_fd >= 0) close(lock_fd);
            return set_last_error(c, ERROR_NOT_ENOUGH_MEMORY), ret_i64(c, 0);
        }
    } else {
        Obj *f OBJ_HELD = obj_get(file, OBJ_FILE);
        if (!f) { if (lock_fd >= 0) close(lock_fd); return set_last_error(c, ERROR_INVALID_HANDLE), ret_i64(c, 0); }
        struct stat st;
        fstat(f->fd, &st);
        if (!size) size = (uint64_t)st.st_size;
        if (!size) { if (lock_fd >= 0) close(lock_fd); return set_last_error(c, ERROR_FILE_INVALID), ret_i64(c, 0); }
        if (size > (uint64_t)st.st_size && (prot == PAGE_READWRITE || prot == PAGE_EXECUTE_READWRITE)) ftruncate(f->fd, (off_t)size);
        fd = dup(f->fd);
    }
    Obj *o;
    uint64_t h = obj_new(OBJ_MAPPING, &o);
    if (!h) { close(fd); if (lock_fd >= 0) close(lock_fd); return set_last_error(c, ERROR_NOT_ENOUGH_MEMORY), ret_i64(c, 0); }
    o->fd = fd, o->lock_fd = lock_fd, o->size = size, o->protect = prot, o->pagefile = file == (uint64_t)-1;
    if (*name) o->name = strdup(name);
    set_last_error(c, exists_elsewhere ? ERROR_ALREADY_EXISTS : 0);
    ret_i64(c, h);
}
enum { MAX_VIEWS = 4096 };
static struct { uint64_t addr, len; } VIEWS[MAX_VIEWS];
static uint64_t map_view(CPU *c, uint64_t h, uint32_t access, uint64_t off, uint64_t n) {
    enum { FILE_MAP_COPY = 1, FILE_MAP_WRITE = 2, FILE_MAP_READ = 4 };
    Obj *o OBJ_HELD = obj_get(h, OBJ_MAPPING);
    if (!o || off % 0x10000 || off > o->size) return set_last_error(c, o ? ERROR_INVALID_PARAMETER : ERROR_INVALID_HANDLE), 0;
    if (!n) n = o->size - off;
    int writable = o->protect == PAGE_READWRITE || o->protect == PAGE_EXECUTE_READWRITE || o->protect == PAGE_WRITECOPY;
    if ((access & FILE_MAP_WRITE) && !writable) return set_last_error(c, ERROR_ACCESS_DENIED), 0;
    // FILE_MAP_COPY (1) is copy-on-write only alone (+ FILE_MAP_EXECUTE 0x20): FILE_MAP_ALL_ACCESS (0xf001f) has bit 0 too
    // and maps shared, like FILE_MAP_WRITE (MapViewOfFile docs; TODO 75: g_singleInstance's view was private)
    int copy = (access & ~0x20u) == FILE_MAP_COPY || o->protect == PAGE_WRITECOPY;
    int prot = PROT_READ | ((access & (FILE_MAP_WRITE | FILE_MAP_COPY)) ? PROT_WRITE : 0);
    void *p = mmap(NULL, n, prot, copy ? MAP_PRIVATE : MAP_SHARED, o->fd, (off_t)off);
    if (p == MAP_FAILED) return set_last_error(c, ERROR_NOT_ENOUGH_MEMORY), 0;
    pthread_mutex_lock(&LOCK);
    int i = 0;
    while (i < MAX_VIEWS && VIEWS[i].addr) i++;
    if (i < MAX_VIEWS) VIEWS[i].addr = (uint64_t)(uintptr_t)p, VIEWS[i].len = n;
    pthread_mutex_unlock(&LOCK);
    if (i == MAX_VIEWS) { munmap(p, n); return set_last_error(c, ERROR_NOT_ENOUGH_MEMORY), 0; }
    return (uint64_t)(uintptr_t)p;
}
// MapViewOfFile(mapping, access, offset high, offset low, bytes)
HOST(kernel32, MapViewOfFile) { ret_i64(c, map_view(c, ARG(0), (uint32_t)ARG(1), ARG(2) << 32 | (uint32_t)ARG(3), ARG(4))); }
HOST(kernel32, MapViewOfFileEx) {  // ... + base address: only "anywhere"
    if (ARG(5)) { stub_log("kernel32!MapViewOfFileEx at a given address: fails", rd64(sp)); return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i64(c, 0); }
    ret_i64(c, map_view(c, ARG(0), (uint32_t)ARG(1), ARG(2) << 32 | (uint32_t)ARG(3), ARG(4)));
}
HOST(kernel32, UnmapViewOfFile) {
    uint64_t a = ARG(0);
    pthread_mutex_lock(&LOCK);
    int i = 0;
    while (i < MAX_VIEWS && VIEWS[i].addr != a) i++;
    uint64_t len = i < MAX_VIEWS ? VIEWS[i].len : 0;
    if (i < MAX_VIEWS) VIEWS[i].addr = 0;
    pthread_mutex_unlock(&LOCK);
    if (!len) return set_last_error(c, 487), ret_i32(c, 0);  // ERROR_INVALID_ADDRESS
    munmap((void *)(uintptr_t)a, len);
    ret_i32(c, 1);
}
