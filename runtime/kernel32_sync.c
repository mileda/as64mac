// KERNEL32 synchronisation and thread-local storage (x64): SRW locks, condition variables, InitOnce, critical
// sections, TLS and FLS slots. SRW locks, condition variables and InitOnce live in their pointer-sized guest word (all
// may be statically zero-initialised, so no host object can be attached) and block with os_sync_wait_on_address.
#include <errno.h>
#include <os/os_sync_wait_on_address.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "hle.h"
#include "host.h"
#include "kernel32_obj.h"
#include "proc.h"

enum { ERROR_TIMEOUT = 1460, ERROR_GEN_FAILURE = 31, INFINITE = 0xffffffffu };

static uint64_t *word(uint64_t a) { return (uint64_t *)(uintptr_t)a; }
static uint64_t load(uint64_t *w) { return __atomic_load_n(w, __ATOMIC_ACQUIRE); }
// ACQ_REL on purpose: the guest's plain stores under a lock (e.g. _Init_thread_footer's magic-static guard, not
// ordered by tools/memorder.py) are published by the unlock's release.
static int cas(uint64_t *w, uint64_t *expect, uint64_t v) {
    return __atomic_compare_exchange_n(w, expect, v, 1, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
// The main thread (once user32 is up) waits in OBJ_PUMP_NS slices and runs the window calls other threads hand it
// between them (kernel32_obj.h): a worker doing one while the main thread waits on it would otherwise never finish.
static int wait_word_pumping(uint64_t *w, uint64_t v, uint32_t ms) {
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), end = ms == INFINITE ? UINT64_MAX : now + (uint64_t)ms * 1000000;
    for (;;) {
        if (load(w) != v) return 1;
        if (now >= end) return 0;
        uint64_t slice = end - now < OBJ_PUMP_NS ? end - now : OBJ_PUMP_NS;
        if (os_sync_wait_on_address_with_timeout(w, v, 8, OS_SYNC_WAIT_ON_ADDRESS_NONE, OS_CLOCK_MACH_ABSOLUTE_TIME, slice) >= 0) return 1;
        obj_main_jobs();
        now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    }
}
static void wait_word(uint64_t *w, uint64_t v) {
    if (obj_pumps()) wait_word_pumping(w, v, INFINITE);
    else os_sync_wait_on_address(w, v, 8, OS_SYNC_WAIT_ON_ADDRESS_NONE);
}
// 0 if the timeout ran out (ms; INFINITE: no timeout)
static int wait_word_ms(uint64_t *w, uint64_t v, uint32_t ms) {
    if (obj_pumps()) return wait_word_pumping(w, v, ms);
    if (ms == INFINITE) return wait_word(w, v), 1;
    if (!ms) return load(w) != v;
    return os_sync_wait_on_address_with_timeout(w, v, 8, OS_SYNC_WAIT_ON_ADDRESS_NONE, OS_CLOCK_MACH_ABSOLUTE_TIME,
                                                (uint64_t)ms * 1000000) >= 0 || errno != ETIMEDOUT;
}
static void wake_all(uint64_t *w) { os_sync_wake_by_address_all(w, 8, OS_SYNC_WAKE_BY_ADDRESS_NONE); }

// ---- SRW locks: bit 0 exclusive owner, bit 1 someone waits, bits 2+ reader count ----
// shortcut: readers can starve a waiting writer (new readers still get in); add a writer-pending bit if a lock
// shows that under load.
enum { SRW_EXCL = 1, SRW_WAIT = 2, SRW_READER = 4 };
static void srw_lock_excl(uint64_t a) {
    uint64_t *w = word(a), v = load(w);
    for (;;) {
        if (!(v & ~(uint64_t)SRW_WAIT)) {
            if (cas(w, &v, v | SRW_EXCL)) return;
        } else if ((v & SRW_WAIT) || cas(w, &v, v | SRW_WAIT)) {
            wait_word(w, v | SRW_WAIT);
            v = load(w);
        }
    }
}
static void srw_lock_shared(uint64_t a) {
    uint64_t *w = word(a), v = load(w);
    for (;;) {
        if (!(v & SRW_EXCL)) {
            if (cas(w, &v, v + SRW_READER)) return;
        } else if ((v & SRW_WAIT) || cas(w, &v, v | SRW_WAIT)) {
            wait_word(w, v | SRW_WAIT);
            v = load(w);
        }
    }
}
static void srw_unlock_excl(uint64_t a) {
    uint64_t *w = word(a);
    if (__atomic_fetch_and(w, ~(uint64_t)(SRW_EXCL | SRW_WAIT), __ATOMIC_ACQ_REL) & SRW_WAIT) wake_all(w);
}
static void srw_unlock_shared(uint64_t a) {
    uint64_t *w = word(a), v = __atomic_sub_fetch(w, SRW_READER, __ATOMIC_ACQ_REL);
    if (v == SRW_WAIT && cas(w, &v, 0)) wake_all(w);  // last reader out, someone waits
}
HOST(kernel32, InitializeSRWLock) { *word(ARG(0)) = 0; }
HOST(kernel32, AcquireSRWLockExclusive) { srw_lock_excl(ARG(0)); }
HOST(kernel32, AcquireSRWLockShared) { srw_lock_shared(ARG(0)); }
HOST(kernel32, ReleaseSRWLockExclusive) { srw_unlock_excl(ARG(0)); }
HOST(kernel32, ReleaseSRWLockShared) { srw_unlock_shared(ARG(0)); }
HOST(kernel32, TryAcquireSRWLockExclusive) {
    uint64_t *w = word(ARG(0)), v = load(w) & SRW_WAIT;
    ret_i32(c, (uint8_t)cas(w, &v, v | SRW_EXCL) || (v = load(w), !(v & ~(uint64_t)SRW_WAIT) && cas(w, &v, v | SRW_EXCL)));
}
HOST(kernel32, TryAcquireSRWLockShared) {
    uint64_t *w = word(ARG(0)), v = load(w);
    ret_i32(c, !(v & SRW_EXCL) && cas(w, &v, v + SRW_READER));
}

// ---- condition variables: the word counts wakes; a sleeper waits for it to change (spurious wakes allowed) ----
HOST(kernel32, InitializeConditionVariable) { *word(ARG(0)) = 0; }
// WakeConditionVariable wakes every waiter, not one: waking "any" thread at the address could pick one that began
// waiting after this call (on the new count) while the one it was meant for sleeps on; the others return as
// spurious wake-ups, which SleepConditionVariable* callers must handle on Windows too.
HOST(kernel32, WakeConditionVariable) { __atomic_add_fetch(word(ARG(0)), 1, __ATOMIC_ACQ_REL), wake_all(word(ARG(0))); }
HOST(kernel32, WakeAllConditionVariable) { __atomic_add_fetch(word(ARG(0)), 1, __ATOMIC_ACQ_REL), wake_all(word(ARG(0))); }
// (cv, srw lock, ms, flags: CONDITION_VARIABLE_LOCKMODE_SHARED 1)
HOST(kernel32, SleepConditionVariableSRW) {
    uint64_t *cv = word(ARG(0)), seq = load(cv), lock = ARG(1);
    int shared = ARG(3) & 1;
    shared ? srw_unlock_shared(lock) : srw_unlock_excl(lock);
    int ok = wait_word_ms(cv, seq, (uint32_t)ARG(2));
    shared ? srw_lock_shared(lock) : srw_lock_excl(lock);
    if (!ok) set_last_error(c, ERROR_TIMEOUT);
    ret_i32(c, ok);
}

// ---- InitOnce: 0 not started, 1 running, else (context & ~3) | 2 done ----
// InitOnceBeginInitialize(once, flags: INIT_ONCE_CHECK_ONLY 1 / ASYNC 2, &pending, &context)
HOST(kernel32, InitOnceBeginInitialize) {
    uint64_t *w = word(ARG(0)), v = load(w), pending = ARG(2), ctx = ARG(3);
    if (ARG(1) & 2) { stub_log("kernel32!InitOnceBeginInitialize INIT_ONCE_ASYNC", rd64(sp)); exit(4); }
    for (;;) {
        if ((v & 3) == 2) {
            if (pending) wr32(pending, 0);
            if (ctx) wr64(ctx, v & ~3ull);
            return ret_i32(c, 1);
        }
        if (ARG(1) & 1) return set_last_error(c, ERROR_GEN_FAILURE), ret_i32(c, 0);
        if (!v && cas(w, &v, 1)) {
            if (pending) wr32(pending, 1);
            return ret_i32(c, 1);
        }
        if (v == 1) wait_word(w, 1), v = load(w);
    }
}
// InitOnceComplete(once, flags: INIT_ONCE_INIT_FAILED 4, context)
HOST(kernel32, InitOnceComplete) {
    uint64_t *w = word(ARG(0));
    __atomic_store_n(w, ARG(1) & 4 ? 0 : (ARG(2) & ~3ull) | 2, __ATOMIC_RELEASE);
    wake_all(w);
    ret_i32(c, 1);
}

// ---- critical sections (40 bytes): a host recursive mutex in LockSemaphore; OwningThread and RecursionCount kept
// for code that inspects them ----
enum { CS_RECURSION = 0x0c, CS_OWNER = 0x10, CS_MUTEX = 0x18, CS_SPIN = 0x20 };
static void cs_init(uint64_t cs, uint64_t spin) {
    memset((void *)(uintptr_t)cs, 0, 40);
    wr32(cs + 8, 0xffffffff);  // LockCount: -1 = unlocked
    pthread_mutex_t *m = malloc(sizeof *m);
    pthread_mutexattr_t at;
    pthread_mutexattr_init(&at);
    pthread_mutexattr_settype(&at, PTHREAD_MUTEX_RECURSIVE);
    if (!m || pthread_mutex_init(m, &at)) { fprintf(stderr, "cs_init failed\n"); exit(2); }
    wr64(cs + CS_MUTEX, (uint64_t)(uintptr_t)m);
    wr64(cs + CS_SPIN, spin);
}
static pthread_mutex_t *cs_mutex(uint64_t cs) { return (pthread_mutex_t *)(uintptr_t)rd64(cs + CS_MUTEX); }
static void cs_acquired(CPU *c, uint64_t cs) {
    wr64(cs + CS_OWNER, rd64(c->gs_base + TEB_TID));
    wr32(cs + CS_RECURSION, rd32(cs + CS_RECURSION) + 1);
}
HOST(kernel32, InitializeCriticalSection) { cs_init(ARG(0), 0); }
HOST(kernel32, InitializeCriticalSectionAndSpinCount) { cs_init(ARG(0), ARG(1)); ret_i32(c, 1); }
HOST(kernel32, InitializeCriticalSectionEx) { cs_init(ARG(0), ARG(1)); ret_i32(c, 1); }
HOST(kernel32, EnterCriticalSection) {
    pthread_mutex_t *m = cs_mutex(ARG(0));
    if (!obj_pumps()) pthread_mutex_lock(m);
    else while (pthread_mutex_trylock(m)) obj_main_jobs(), usleep(OBJ_PUMP_NS / 10000);  // main thread: pump while it waits
    cs_acquired(c, ARG(0));
}
HOST(kernel32, TryEnterCriticalSection) {
    int ok = !pthread_mutex_trylock(cs_mutex(ARG(0)));
    if (ok) cs_acquired(c, ARG(0));
    ret_i32(c, ok);
}
HOST(kernel32, LeaveCriticalSection) {
    uint64_t cs = ARG(0);
    uint32_t n = rd32(cs + CS_RECURSION) - 1;
    wr32(cs + CS_RECURSION, n);
    if (!n) wr64(cs + CS_OWNER, 0);
    pthread_mutex_unlock(cs_mutex(cs));
}
HOST(kernel32, DeleteCriticalSection) {
    pthread_mutex_t *m = cs_mutex(ARG(0));
    if (m) pthread_mutex_destroy(m), free(m);
    wr64(ARG(0) + CS_MUTEX, 0);
}

// ---- TLS slots: 0-63 in the TEB (guest code reads gs:[0x1480 + 8 * i] directly), 64-1087 in TlsExpansionSlots ----
enum { TLS_SLOTS = 64, TLS_EXPANSION = 1024, TLS_OUT_OF_INDEXES = 0xffffffffu };
static uint8_t TLS_USED[TLS_SLOTS + TLS_EXPANSION];
static pthread_mutex_t TLS_LOCK = PTHREAD_MUTEX_INITIALIZER;
static uint64_t tls_slot(CPU *c, uint32_t i, int create) {  // address of slot i of this thread, 0 if none yet
    if (i < TLS_SLOTS) return c->gs_base + TEB_TLS_SLOTS + 8 * (uint64_t)i;
    uint64_t x = rd64(c->gs_base + TEB_TLS_EXPANSION);
    if (!x && create) {
        x = (uint64_t)(uintptr_t)calloc(TLS_EXPANSION, 8);
        wr64(c->gs_base + TEB_TLS_EXPANSION, x);
    }
    return x ? x + 8 * (uint64_t)(i - TLS_SLOTS) : 0;
}
// Slot i of one thread back to 0. Windows zeroes a slot in every thread on TlsAlloc and TlsFree (AS64's
// eThreadStorage reads TlsGetValue == NULL as "no value for this thread yet": a slot reused after TlsFree that still
// held another storage's pointer in other threads gave two threads one unzip handle, and corrupt pak reads).
static void zero_slot(uint64_t teb, void *arg) {
    uint32_t i = (uint32_t)(uintptr_t)arg;
    if (i < TLS_SLOTS) { wr64(teb + TEB_TLS_SLOTS + 8 * (uint64_t)i, 0); return; }
    uint64_t x = rd64(teb + TEB_TLS_EXPANSION);
    if (x) wr64(x + 8 * (uint64_t)(i - TLS_SLOTS), 0);
}
HOST(kernel32, TlsAlloc) {
    pthread_mutex_lock(&TLS_LOCK);
    uint32_t i = 0;
    while (i < TLS_SLOTS + TLS_EXPANSION && TLS_USED[i]) i++;
    if (i < TLS_SLOTS + TLS_EXPANSION) TLS_USED[i] = 1, rt_each_teb(zero_slot, (void *)(uintptr_t)i);
    pthread_mutex_unlock(&TLS_LOCK);
    ret_i32(c, i < TLS_SLOTS + TLS_EXPANSION ? i : TLS_OUT_OF_INDEXES);
}
HOST(kernel32, TlsFree) {
    uint32_t i = (uint32_t)ARG(0);
    pthread_mutex_lock(&TLS_LOCK);
    int ok = i < TLS_SLOTS + TLS_EXPANSION && TLS_USED[i];
    if (ok) TLS_USED[i] = 0, rt_each_teb(zero_slot, (void *)(uintptr_t)i);
    pthread_mutex_unlock(&TLS_LOCK);
    if (!ok) set_last_error(c, 87);
    ret_i32(c, ok);
}
HOST(kernel32, TlsGetValue) {
    uint32_t i = (uint32_t)ARG(0);
    uint64_t s = i < TLS_SLOTS + TLS_EXPANSION ? tls_slot(c, i, 0) : 0;
    set_last_error(c, 0);  // TlsGetValue always sets it: callers tell a stored 0 from an error this way
    ret_i64(c, s ? rd64(s) : 0);
}
HOST(kernel32, TlsSetValue) {
    uint32_t i = (uint32_t)ARG(0);
    if (i >= TLS_SLOTS + TLS_EXPANSION) return set_last_error(c, 87), ret_i32(c, 0);
    wr64(tls_slot(c, i, 1), ARG(1));
    ret_i32(c, 1);
}

// ---- FLS slots: per host thread (one guest thread each). Each thread's values are listed by its thread slot once it
// stores one, so that FlsAlloc can zero a new slot in every thread and FlsFree hand every thread's value to the
// callback, as Windows does (on the calling thread). The callbacks also run at thread exit (fls_thread_exit). A thread
// reads its own values without the lock; every store, and every read of another thread's values, holds TLS_LOCK, so a
// FlsSetValue racing FlsFree either stores before it (the callback gets the value) or fails (the slot is free). ----
enum { FLS_SLOTS = 4096 };
static uint64_t FLS_CALLBACK[FLS_SLOTS];
static uint8_t FLS_USED[FLS_SLOTS];
static __thread uint64_t FLS_VALUE[FLS_SLOTS];
static uint64_t *FLS_THREADS[MAX_THREADS];  // TLS_LOCK; a live thread's FLS_VALUE, NULL until it stores a value
static int fls_slot(CPU *c) { return (int)((rd64(c->gs_base + TEB_TID) - THREAD_TID(0)) / 4); }
HOST(kernel32, FlsAlloc) {
    pthread_mutex_lock(&TLS_LOCK);
    uint32_t i = 0;
    while (i < FLS_SLOTS && FLS_USED[i]) i++;
    if (i < FLS_SLOTS) {
        FLS_USED[i] = 1, FLS_CALLBACK[i] = ARG(0), __atomic_store_n(&FLS_VALUE[i], 0, __ATOMIC_RELAXED);
        for (int t = 0; t < MAX_THREADS; t++) if (FLS_THREADS[t]) __atomic_store_n(&FLS_THREADS[t][i], 0, __ATOMIC_RELAXED);
    }
    pthread_mutex_unlock(&TLS_LOCK);
    ret_i32(c, i < FLS_SLOTS ? i : TLS_OUT_OF_INDEXES);
}
HOST(kernel32, FlsGetValue) {
    uint32_t i = (uint32_t)ARG(0);
    set_last_error(c, 0);
    ret_i64(c, i < FLS_SLOTS ? __atomic_load_n(&FLS_VALUE[i], __ATOMIC_RELAXED) : 0);
}
HOST(kernel32, FlsSetValue) {
    uint32_t i = (uint32_t)ARG(0);
    int t = fls_slot(c);
    pthread_mutex_lock(&TLS_LOCK);  // against FlsFree on another thread: the check and the store as one
    int ok = i < FLS_SLOTS && FLS_USED[i];
    if (ok) {
        if (t >= 0 && t < MAX_THREADS) FLS_THREADS[t] = FLS_VALUE;
        __atomic_store_n(&FLS_VALUE[i], ARG(1), __ATOMIC_RELAXED);
    }
    pthread_mutex_unlock(&TLS_LOCK);
    if (!ok) set_last_error(c, 87);
    ret_i32(c, ok);
}
HOST(kernel32, FlsFree) {
    uint32_t i = (uint32_t)ARG(0);
    pthread_mutex_lock(&TLS_LOCK);
    if (i >= FLS_SLOTS || !FLS_USED[i]) { pthread_mutex_unlock(&TLS_LOCK); return set_last_error(c, 87), ret_i32(c, 0); }
    uint64_t cb = FLS_CALLBACK[i], vals[MAX_THREADS + 1];
    int n = 0;
    if (FLS_VALUE[i]) vals[n++] = FLS_VALUE[i], __atomic_store_n(&FLS_VALUE[i], 0, __ATOMIC_RELAXED);
    for (int t = 0; t < MAX_THREADS; t++)
        if (FLS_THREADS[t] && FLS_THREADS[t] != FLS_VALUE && FLS_THREADS[t][i])
            vals[n++] = FLS_THREADS[t][i], __atomic_store_n(&FLS_THREADS[t][i], 0, __ATOMIC_RELAXED);
    FLS_USED[i] = 0, FLS_CALLBACK[i] = 0;
    pthread_mutex_unlock(&TLS_LOCK);
    for (int k = 0; cb && k < n; k++) {  // outside the lock: a callback may use FLS itself
        uint64_t a[] = {vals[k]};
        call_guest(c, cb, 1, a);
    }
    ret_i32(c, 1);
}
// Run this thread's FLS callbacks (thread exit, process exit), as Windows does before the thread's TLS callbacks;
// then the thread leaves the list (its FLS_VALUE goes with the host thread).
void fls_thread_exit(CPU *c) {
    for (uint32_t i = 0; i < FLS_SLOTS; i++) {
        if (!__atomic_load_n(&FLS_VALUE[i], __ATOMIC_RELAXED)) continue;
        pthread_mutex_lock(&TLS_LOCK);  // a concurrent FlsFree takes the value or leaves it to us, not both
        uint64_t a[] = {FLS_VALUE[i]}, cb = FLS_USED[i] ? FLS_CALLBACK[i] : 0;
        __atomic_store_n(&FLS_VALUE[i], 0, __ATOMIC_RELAXED);
        pthread_mutex_unlock(&TLS_LOCK);
        if (cb && a[0]) call_guest(c, cb, 1, a);
    }
    int t = fls_slot(c);
    pthread_mutex_lock(&TLS_LOCK);
    if (t >= 0 && t < MAX_THREADS && FLS_THREADS[t] == FLS_VALUE) FLS_THREADS[t] = NULL;
    pthread_mutex_unlock(&TLS_LOCK);
}

// InterlockedPushEntrySList(header, entry) -> the previous first entry. SLIST_HEADER (x64, 16-aligned): low qword
// Depth:16 | Sequence:48, high qword the first entry's address (NextEntry:60 << 4, HeaderType 0 as InitializeSListHead
// leaves it); an entry starts with its Next pointer. One 128-bit compare-and-swap, as Windows does, so it is lock-free
// against other pushes and against guest code that pops with cmpxchg16b.
HOST(kernel32, InterlockedPushEntrySList) {
    unsigned __int128 *hp = ARG_PTR(0), old = __atomic_load_n(hp, __ATOMIC_ACQUIRE), nw;
    uint64_t e = ARG(1);
    do {
        uint64_t lo = (uint64_t)old, first = (uint64_t)(old >> 64) & ~0xfull;
        wr64(e, first);
        uint64_t depth = (lo + 1) & 0xffff, seq = ((lo >> 16) + 1) & 0xffffffffffffull;
        nw = (unsigned __int128)(e | ((uint64_t)(old >> 64) & 0xf)) << 64 | (seq << 16 | depth);
    } while (!__atomic_compare_exchange_n(hp, &old, nw, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    ret_i64(c, (uint64_t)(old >> 64) & ~0xfull);
}
// InterlockedFlushSList(header) -> the first entry of the whole list, leaving it empty (depth 0, same sequence).
HOST(kernel32, InterlockedFlushSList) {
    unsigned __int128 *hp = ARG_PTR(0), old = __atomic_load_n(hp, __ATOMIC_ACQUIRE), nw;
    do {
        if (!((uint64_t)(old >> 64) & ~0xfull)) return ret_i64(c, 0);
        nw = (unsigned __int128)((uint64_t)(old >> 64) & 0xf) << 64 | ((uint64_t)old & ~0xffffull);
    } while (!__atomic_compare_exchange_n(hp, &old, nw, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    ret_i64(c, (uint64_t)(old >> 64) & ~0xfull);
}

// ---- WaitOnAddress / WakeByAddressAll (api-ms-win-core-synch-l1-2-0; AS64 1.1.0 imports them directly: the MSVC
// STL's atomic wait/notify). A waiter blocks on the aligned 4-byte word holding the address (os_sync only takes 4 or 8
// aligned bytes); the wake is on that word. A change outside it (the upper half of an 8-byte value) made between the
// waiter's compare and its sleep is seen at the end of a 16 ms slice: WaitOnAddress then returns TRUE without a change,
// which Windows allows too (its callers compare again). The main thread waits in pump slices (obj_main_jobs).
enum { WOA_SLICE_NS = 16000000 };
HOST_IN(synch, "api-ms-win-core-synch-l1-2-0.dll", WaitOnAddress, "WaitOnAddress") {  // (address, &compare, size, ms)
    uint64_t a = ARG(0), cmp = ARG(1), n = ARG(2);
    uint32_t ms = (uint32_t)ARG(3);
    if (n != 1 && n != 2 && n != 4 && n != 8) return set_last_error(c, 87), ret_i32(c, 0);  // ERROR_INVALID_PARAMETER
    uint32_t *w = (uint32_t *)(uintptr_t)(a & ~3ull);
    uint32_t v = __atomic_load_n(w, __ATOMIC_ACQUIRE);
    if (memcmp(P(a), P(cmp), n)) return ret_i32(c, 1);
    if (!ms) return set_last_error(c, 1460), ret_i32(c, 0);  // ERROR_TIMEOUT
    int pumps = obj_pumps();
    uint64_t slice = pumps ? OBJ_PUMP_NS : WOA_SLICE_NS;
    if (ms != INFINITE && (uint64_t)ms * 1000000 < slice) slice = (uint64_t)ms * 1000000;
    int r = os_sync_wait_on_address_with_timeout(w, v, 4, OS_SYNC_WAIT_ON_ADDRESS_NONE, OS_CLOCK_MACH_ABSOLUTE_TIME, slice);
    int timed_out = r < 0 && errno == ETIMEDOUT;
    if (pumps) obj_main_jobs();
    if (timed_out && ms != INFINITE && (uint64_t)ms * 1000000 <= slice && !memcmp(P(a), P(cmp), n))
        return set_last_error(c, 1460), ret_i32(c, 0);  // the whole timeout ran out unchanged
    ret_i32(c, 1);
}
HOST_IN(synch, "api-ms-win-core-synch-l1-2-0.dll", WakeByAddressAll, "WakeByAddressAll") {  // (address)
    os_sync_wake_by_address_all((void *)(uintptr_t)(ARG(0) & ~3ull), 4, OS_SYNC_WAKE_BY_ADDRESS_NONE);
}
// AS64 1.2.13 (worker threads wake one another only when needed). Wakes one waiter of the word.
// shortcut: two addresses in one aligned word share waiters, so the one woken may be the other address's (it returns
// TRUE, compares and sleeps again) and this address's waiter then wakes at its slice end (16 ms); upgrade if a
// profile shows sub-word atomics waited on (the STL's atomic wait uses whole 4/8-byte counters).
HOST_IN(synch, "api-ms-win-core-synch-l1-2-0.dll", WakeByAddressSingle, "WakeByAddressSingle") {  // (address)
    os_sync_wake_by_address_any((void *)(uintptr_t)(ARG(0) & ~3ull), 4, OS_SYNC_WAKE_BY_ADDRESS_NONE);
}
