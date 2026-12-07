// Self-test for the kernel waits (inspection 2, Ö2 / Ö3): kernel32_obj.c, kernel32_sync.c, kernel32_proc.c Sleep.
//   Ö2: a worker hands the main thread a job and waits for it (as user32.c on_main does for a window call) while it holds
//       what the main thread waits for: an event it sets afterwards, a critical section, an SRW lock, a condition
//       variable it wakes. The main thread must run the job inside each wait (obj_main_jobs); a deadlock trips alarm().
//   Ö3: a handle closed by another thread while one waits on it: the object stays alive for the wait (run under
//       AddressSanitizer, which reports a use after free).
//   Waitable timer (the frame limiter): a relative due time wakes an INFINITE wait on time; auto reset; a period.
//   Ö6: ExitProcess while another thread keeps calling imports (in a child process): the exit code, DLL_PROCESS_DETACH
//       once (rt_process_detach), the other thread parked, no host atexit handler run.
//   clang -O1 -g -fsanitize=address -w -ffp-contract=off -Iruntime runtime/rt.c runtime/proc.c runtime/hle.c \
//       runtime/kernel32*.c runtime/wait_test.c -liconv -licucore -framework CoreFoundation -o build/wait_test && build/wait_test
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "host.h"
#include "kernel32_obj.h"
#include "proc.h"

const FnEntry FN_TABLE[] = {{0, 0}};
const int FN_COUNT = 0;
static CPU C;
static int fails;
#define CHECK(name, cond) do { int ok_ = !!(cond); printf("%s %s\n", ok_ ? "ok  " : "FAIL", name); fails += !ok_; } while (0)
static uint64_t callk(CPU *c, const char *fn, int n, const uint64_t *a) { return call_guest(c, rt_thunk("kernel32.dll", fn), n, (uint64_t *)a); }
#define K(fn, ...) callk(&C, #fn, sizeof((uint64_t[]){__VA_ARGS__}) / 8, (uint64_t[]){__VA_ARGS__})
#define KC(c, fn, ...) callk(c, #fn, sizeof((uint64_t[]){__VA_ARGS__}) / 8, (uint64_t[]){__VA_ARGS__})
#define P64(p) ((uint64_t)(uintptr_t)(p))

// the hand-over: the worker asks, the main thread's hook answers (on_main's shape)
static volatile int ASKED, ANSWERED, JOBS_RUN;
static void hook(void) {
    if (ASKED && !ANSWERED) ANSWERED = 1;
    JOBS_RUN++;
}
static void ask_main(void) {
    ASKED = 1;
    while (!ANSWERED) usleep(100);
}

enum { EVENT, CS, SRW, CV };
static int MODE;
static uint64_t EV, CSEC[5], SRWL, CVAR;
static volatile int HOLDING;
static void *worker(void *arg) {
    (void)arg;
    CPU c = {0};
    rt_thread_init(&c);
    switch (MODE) {
    case EVENT: ask_main(), KC(&c, SetEvent, EV); break;
    case CS: KC(&c, EnterCriticalSection, P64(CSEC)), HOLDING = 1, ask_main(), KC(&c, LeaveCriticalSection, P64(CSEC)); break;
    case SRW: KC(&c, AcquireSRWLockExclusive, P64(&SRWL)), HOLDING = 1, ask_main(), KC(&c, ReleaseSRWLockExclusive, P64(&SRWL)); break;
    case CV:
        while (!HOLDING) usleep(100);  // the main thread sleeps on the condition variable
        ask_main();
        KC(&c, AcquireSRWLockExclusive, P64(&SRWL)), KC(&c, WakeConditionVariable, P64(&CVAR)), KC(&c, ReleaseSRWLockExclusive, P64(&SRWL));
        break;
    }
    return NULL;
}
static pthread_t start(int mode) {
    pthread_t t;
    MODE = mode, ASKED = ANSWERED = HOLDING = 0;
    pthread_create(&t, NULL, worker, NULL);
    return t;
}

static uint64_t W3, W3_RESULT;
static void *closer_waiter(void *arg) {
    (void)arg;
    CPU c = {0};
    rt_thread_init(&c);
    W3_RESULT = KC(&c, WaitForSingleObject, W3, 300);
    return NULL;
}

// Ö6, in a child: a worker keeps calling an import; the main thread calls ExitProcess(7). The detach hook writes 'D',
// then 'P' if the worker then finished at most the one call it was already in (threads park at their next import call,
// so a call that passed that check before EXITING was set still returns and counts) and nothing at all in a second
// 30 ms ('R' if it kept running); a host atexit handler would write 'A'.
static volatile int BUSY_CALLS;
static int PIPE_W;
static void detach(CPU *c) {
    (void)c;
    int n = BUSY_CALLS;
    usleep(30000);
    int n2 = BUSY_CALLS;
    usleep(30000);
    write(PIPE_W, n2 - n <= 1 && BUSY_CALLS == n2 ? "DP" : "DR", 2);
}
static void at_exit(void) { write(PIPE_W, "A", 1); }
static void *busy(void *arg) {
    (void)arg;
    CPU c = {0};
    rt_thread_init(&c);
    for (;;) KC(&c, GetTickCount, 0), BUSY_CALLS++;
    return NULL;
}
static int exit_child(char *seen) {  // -> the child's exit code
    int p[2];
    pipe(p);
    fflush(stdout);  // the child flushes its copy of the buffer at ExitProcess
    pid_t pid = fork();
    if (!pid) {
        close(p[0]), PIPE_W = p[1];
        atexit(at_exit);
        rt_process_detach = detach;
        pthread_t t;
        pthread_create(&t, NULL, busy, NULL);
        while (BUSY_CALLS < 1000) usleep(100);
        uint64_t a[1] = {7};
        callk(&C, "ExitProcess", 1, a);
        _exit(99);  // not reached
    }
    close(p[1]);
    int st, n = 0, k;
    waitpid(pid, &st, 0);
    while (n < 7 && (k = (int)read(p[0], seen + n, (size_t)(7 - n))) > 0) n += k;
    seen[n] = 0;
    close(p[0]);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

// A1 (teftiş 2026-12-01): obj_signal skips the broadcast with no thread in a wait. Ping-pong over two auto-reset events,
// each wait bounded: a lost wakeup shows as a timeout (258).
static double now_ms(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }
static uint64_t PING, PONG;
static int PONG_TIMEOUTS;
enum { PINGS = 20000 };
static void *ponger(void *arg) {
    (void)arg;
    CPU *c = calloc(1, sizeof *c);
    rt_thread_init(c);
    for (int i = 0; i < PINGS; i++) {
        if ((uint32_t)KC(c, WaitForSingleObject, PING, 2000) != 0) PONG_TIMEOUTS++;
        KC(c, SetEvent, PONG);
    }
    return NULL;
}
// WaitOnAddress / WakeByAddressSingle (AS64 1.2.13): a waiter on another thread loops while WORD is 0 (INFINITE
// waits); the main thread sets WORD and wakes one. A working wake ends the wait at once, not at the 16 ms slice end.
static volatile uint32_t WORD;
static double WOKE_AT;
static uint64_t callsy(CPU *c, const char *fn, int n, const uint64_t *a) { return call_guest(c, rt_thunk("api-ms-win-core-synch-l1-2-0.dll", fn), n, (uint64_t *)a); }
static void *addr_waiter(void *arg) {
    (void)arg;
    CPU *c = calloc(1, sizeof *c);
    rt_thread_init(c);
    uint32_t zero = 0;
    while (!WORD) callsy(c, "WaitOnAddress", 4, (uint64_t[]){(uint64_t)(uintptr_t)&WORD, (uint64_t)(uintptr_t)&zero, 4, 0xffffffffu});
    WOKE_AT = now_ms();
    return NULL;
}
int main(void) {
    rt_init();
    rt_thread_init(&C);
    alarm(20);  // a deadlock fails the test instead of hanging it
    obj_main_jobs = hook;

    EV = K(CreateEventW, 0, 1, 0, 0);
    pthread_t t = start(EVENT);
    CHECK("Ö2 WaitForSingleObject(INFINITE) runs the worker's job; the worker then sets the event", (uint32_t)K(WaitForSingleObject, EV, 0xffffffffu) == 0 && ANSWERED);
    pthread_join(t, NULL);

    K(InitializeCriticalSection, P64(CSEC));
    t = start(CS);
    while (!HOLDING) usleep(100);
    K(EnterCriticalSection, P64(CSEC));
    CHECK("Ö2 EnterCriticalSection held by a worker that waits on the main thread", ANSWERED);
    K(LeaveCriticalSection, P64(CSEC));
    pthread_join(t, NULL);

    t = start(SRW);
    while (!HOLDING) usleep(100);
    K(AcquireSRWLockExclusive, P64(&SRWL));
    CHECK("Ö2 AcquireSRWLockExclusive the same", ANSWERED);
    K(ReleaseSRWLockExclusive, P64(&SRWL));
    pthread_join(t, NULL);

    t = start(CV);
    K(AcquireSRWLockExclusive, P64(&SRWL));
    HOLDING = 1;
    int woke = (int)K(SleepConditionVariableSRW, P64(&CVAR), P64(&SRWL), 0xffffffffu, 0);
    K(ReleaseSRWLockExclusive, P64(&SRWL));
    CHECK("Ö2 SleepConditionVariableSRW: woken by the worker after its job", woke && ANSWERED);
    pthread_join(t, NULL);

    int before = JOBS_RUN;
    K(Sleep, 30);
    CHECK("Ö2 Sleep(30) on the main thread runs handed-over jobs meanwhile", JOBS_RUN - before >= 5);
    before = JOBS_RUN;
    CHECK("Ö2 WaitForSingleObject(30 ms) times out on time, pumping", (uint32_t)K(WaitForSingleObject, K(CreateEventW, 0, 1, 0, 0), 30) == 0x102 && JOBS_RUN - before >= 5);
    obj_main_jobs = NULL;

    // Ö3: another thread waits 300 ms; the handle is closed after 50 ms and its slot reused by new events
    W3 = K(CreateEventW, 0, 1, 0, 0);
    pthread_create(&t, NULL, closer_waiter, NULL);
    usleep(50000);
    CHECK("Ö3 CloseHandle while another thread waits on it", K(CloseHandle, W3) == 1);
    uint64_t again[8];
    for (int i = 0; i < 8; i++) again[i] = K(CreateEventW, 0, 1, 1, 0);  // signaled: the waiter must not see these
    pthread_join(t, NULL);
    CHECK("  the waiter times out (no use after free: AddressSanitizer is quiet)", W3_RESULT == 0x102);
    for (int i = 0; i < 8; i++) K(CloseHandle, again[i]);

    // a timed wait on the monotonic clock (no CLOCK_REALTIME deadline): 30 ms on an unset event times out at 30-40 ms
    {
        struct timespec a, b;
        uint64_t ev = K(CreateEventW, 0, 1, 0, 0);
        clock_gettime(CLOCK_MONOTONIC, &a);
        uint32_t w = (uint32_t)K(WaitForSingleObject, ev, 30);
        clock_gettime(CLOCK_MONOTONIC, &b);
        double ms = (double)(b.tv_sec - a.tv_sec) * 1e3 + (double)(b.tv_nsec - a.tv_nsec) / 1e6;
        printf("     timed wait: %.2f ms\n", ms);
        CHECK("WaitForSingleObject(unset event, 30 ms): WAIT_TIMEOUT at 30-40 ms", w == 0x102 && ms >= 30 && ms < 40);
        K(CloseHandle, ev);
    }
    // waitable timer (the frame limiter): relative due time, auto reset, a period
    {
        struct timespec a, b;
        uint64_t tm = K(CreateWaitableTimerExW, 0, 0, 2, 0x1f0003);
        int64_t due = -20 * 10000;  // 20 ms
        clock_gettime(CLOCK_MONOTONIC, &a);
        int set = (int)K(SetWaitableTimerEx, tm, P64(&due), 0, 0, 0, 0, 0);
        uint32_t w = (uint32_t)K(WaitForSingleObject, tm, 0xffffffffu);
        clock_gettime(CLOCK_MONOTONIC, &b);
        double ms = (double)(b.tv_sec - a.tv_sec) * 1e3 + (double)(b.tv_nsec - a.tv_nsec) / 1e6;
        printf("     timer: woke after %.2f ms\n", ms);
        CHECK("waitable timer: a 20 ms relative timer wakes an INFINITE wait at 20-22 ms", set && w == 0 && ms >= 20 && ms < 22);
        CHECK("  auto reset: a second wait times out", (uint32_t)K(WaitForSingleObject, tm, 5) == 0x102);
        due = -5 * 10000;
        K(SetWaitableTimerEx, tm, P64(&due), 10, 0, 0, 0, 0);
        clock_gettime(CLOCK_MONOTONIC, &a);
        int fired = 0;
        for (int i = 0; i < 3; i++) fired += (uint32_t)K(WaitForSingleObject, tm, 100) == 0;
        clock_gettime(CLOCK_MONOTONIC, &b);
        ms = (double)(b.tv_sec - a.tv_sec) * 1e3 + (double)(b.tv_nsec - a.tv_nsec) / 1e6;
        CHECK("  period 10 ms: fires at 5, 15, 25 ms", fired == 3 && ms >= 25 && ms < 30);
        // an absolute (UTC FILETIME) due time 20 ms ahead: the same wake on the monotonic clock
        struct timespec now;
        clock_gettime(CLOCK_REALTIME, &now);
        due = ((int64_t)now.tv_sec + 11644473600ll) * 10000000 + now.tv_nsec / 100 + 20 * 10000;
        clock_gettime(CLOCK_MONOTONIC, &a);
        set = (int)K(SetWaitableTimerEx, tm, P64(&due), 0, 0, 0, 0, 0);
        w = (uint32_t)K(WaitForSingleObject, tm, 0xffffffffu);
        clock_gettime(CLOCK_MONOTONIC, &b);
        ms = (double)(b.tv_sec - a.tv_sec) * 1e3 + (double)(b.tv_nsec - a.tv_nsec) / 1e6;
        printf("     absolute timer: woke after %.2f ms\n", ms);
        CHECK("  absolute due time 20 ms ahead: wakes at 19-25 ms", set && w == 0 && ms >= 19 && ms < 25);
        due = 1;  // long past: fires at once
        K(SetWaitableTimerEx, tm, P64(&due), 0, 0, 0, 0, 0);
        CHECK("  absolute due time in the past: signaled at once", (uint32_t)K(WaitForSingleObject, tm, 0) == 0);
        K(CloseHandle, tm);
    }

    char seen[8];
    int code = exit_child(seen);
    printf("     child: exit %d, wrote \"%s\"\n", code, seen);
    CHECK("Ö6 ExitProcess(7) with a busy thread: code 7, DLL_PROCESS_DETACH once, the other thread parked, no atexit", code == 7 && !strcmp(seen, "DP"));

    // mow4mac advice 6: more than 65536 live handles (a big replay ran out at that old limit); a closed handle's slot
    // is the next one given out (lowest free, as Windows)
    {
        enum { N = 70000 };
        static uint64_t h[N];
        int ok = 1;
        for (int i = 0; i < N; i++) ok &= (h[i] = K(CreateEventW, 0, 1, 0, 0)) != 0 && (i == 0 || h[i] > h[i - 1]);
        CHECK("70000 live events: all created, distinct", ok);
        K(CloseHandle, h[100]);
        uint64_t again = K(CreateEventW, 0, 1, 0, 0);
        CHECK("  a closed handle's slot is reused first", again == h[100]);
        h[100] = again;
        for (int i = 0; i < N; i++) ok &= K(CloseHandle, h[i]) == 1;
        CHECK("  all closed", ok);
    }
    {
        PING = K(CreateEventW, 0, 0, 0, 0), PONG = K(CreateEventW, 0, 0, 0, 0);
        pthread_t t;
        pthread_create(&t, NULL, ponger, NULL);
        int timeouts = 0;
        double t0 = now_ms();
        for (int i = 0; i < PINGS; i++) {
            K(SetEvent, PING);
            if ((uint32_t)K(WaitForSingleObject, PONG, 2000) != 0) timeouts++;
        }
        pthread_join(t, NULL);
        printf("     %d event ping-pongs in %.0f ms\n", PINGS, now_ms() - t0);
        CHECK("A1: 20000 ping-pongs over two auto-reset events, no lost wakeup", !timeouts && !PONG_TIMEOUTS);
        K(CloseHandle, PING), K(CloseHandle, PONG);
    }
    {
        int fast = 0, rounds = 30;
        double worst = 0;
        for (int i = 0; i < rounds; i++) {
            WORD = 0;
            pthread_t t;
            pthread_create(&t, NULL, addr_waiter, NULL);
            usleep(3000);  // the waiter is asleep in WaitOnAddress
            WORD = 1;
            double t0 = now_ms();
            callsy(&C, "WakeByAddressSingle", 1, (uint64_t[]){(uint64_t)(uintptr_t)&WORD});
            pthread_join(t, NULL);
            double d = WOKE_AT - t0;
            fast += d < 5, worst = d > worst ? d : worst;
        }
        printf("     WakeByAddressSingle: %d of %d waits ended within 5 ms (worst %.1f ms)\n", fast, rounds, worst);
        CHECK("WakeByAddressSingle wakes a WaitOnAddress(INFINITE) waiter at once, not at its 16 ms slice end", fast >= rounds - 2);
    }
    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails != 0;
}
