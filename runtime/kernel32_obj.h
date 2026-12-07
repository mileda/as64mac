// Kernel objects behind handles (runtime/kernel32_obj.c), shared by the kernel32 files.
#pragma once
#include "cpu.h"

#define H_CURRENT_PROCESS 0xffffffffffffffffull  // (HANDLE)-1
#define H_CURRENT_THREAD 0xfffffffffffffffeull   // (HANDLE)-2
#define OBJ_H_LO 0x1000ull  // handle of object slot i: OBJ_H_LO + 4 * i (Windows handles are small multiples of 4)
enum { OBJ_MAX = 1 << 24 };  // Windows' per-process handle limit (2^24); the table is zero-fill-on-demand memory

enum ObjKind { OBJ_ANY, OBJ_FILE, OBJ_EVENT, OBJ_SEMAPHORE, OBJ_MAPPING, OBJ_THREAD, OBJ_PROCESS, OBJ_TIMER, OBJ_FIND, OBJ_TOKEN, OBJ_SNAPSHOT,
               OBJ_PIPE, OBJ_MUTEX };  // OBJ_PIPE: a named pipe end (kernel32_pipe.c; its state in data); OBJ_MUTEX: owner in tid, recursion in count
typedef struct Obj {
    enum ObjKind kind;
    int refs;               // handles naming it (DuplicateHandle)
    int fd, lock_fd, std;   // file, mapping; named mapping's lock file; std stream (never closed)
    char *name;             // named object
    uint64_t size;          // mapping
    uint32_t protect;       // mapping
    int pagefile;           // mapping not backed by a file
    int delete_on_close;    // file: FILE_FLAG_DELETE_ON_CLOSE, name is its host path (unlinked with the last handle)
    int manual, signaled;   // event, timer; thread/process: ended
    uint64_t due, period;   // timer: when it next fires (CLOCK_UPTIME_RAW ns, 0: not set); period ns (0: once)
    int32_t count, max;     // semaphore
    uint64_t tid;           // thread (kernel32_thread.c): id; start routine and argument; exit code once signaled;
    uint64_t start, arg;    //   CREATE_SUSPENDED count; Windows priority last set; the host thread once running
    uint32_t exit_code, suspend;
    int terminate, parked, stop_req;  // thread: TerminateThread asked; stopped at a safe point (rt_stop_check),
                                      //   its CPU in cpu; a SuspendThread counted in rt_stop_pending
    void *cpu;
    int prio;
    void *pt;
    void *data;             // kind-specific (find handle state, ...)
} Obj;

uint64_t obj_new(enum ObjKind k, Obj **out);  // 0 if the table is full
// NULL unless h names an object of kind k (OBJ_ANY: any kind). The object is held (as Windows' kernel holds it for the
// length of a call): a CloseHandle meanwhile doesn't free it. Release with obj_put, or declare the pointer OBJ_HELD.
Obj *obj_get(uint64_t h, enum ObjKind k);
void obj_ref(Obj *o);                          // hold o once more
void obj_put(Obj *o);                          // release a hold (NULL: nothing)
static inline void obj_put_at(Obj **p) { obj_put(*p); }
#define OBJ_HELD __attribute__((cleanup(obj_put_at)))  // released when the variable goes out of scope
int obj_exists(uint64_t h, enum ObjKind k);     // 1 if h names an object of kind k now
uint64_t obj_dup(Obj *o);                       // another handle to o (0 if the table is full)
Obj *thread_self(CPU *c);                       // kernel32_thread.c: the calling guest thread's object
int obj_close(uint64_t h);                     // 1 if h was a handle (now closed)
// State changes of waitable objects: change under obj_lock, then obj_signal (wakes every waiter to re-check).
void obj_lock(void);
void obj_unlock(void);
void obj_signal(void);
uint32_t obj_wait(CPU *c, int n, const uint64_t *hs, int all, uint32_t ms);
// The main thread runs the window calls other threads hand it (user32.c on_main) while it blocks in a kernel wait,
// as it does while it pumps messages: user32 sets the hook; obj_main_pump runs it on the main thread (1) or not (0).
extern void (*obj_main_jobs)(void);
int obj_main_pump(void);
int obj_pumps(void);  // 1 on the main thread once user32 set the hook: block in short slices and pump between them
enum { OBJ_PUMP_NS = 2000000 };  // a slice: a window call waits at most this long for a blocked main thread
