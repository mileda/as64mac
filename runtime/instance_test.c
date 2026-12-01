// Self-test for named page-file mappings shared between processes (TODO 75; the game's g_singleInstance,
// AS64 source: gem/core/eMain.cpp: the first copy writes its HWND into "MOWAS2Instance", a second copy reads it).
//   clang -O1 -w -ffp-contract=off -Iruntime runtime/rt.c runtime/proc.c runtime/hle.c runtime/kernel32*.c \
//       runtime/instance_test.c -liconv -licucore -framework CoreFoundation -o build/instance_test && build/instance_test
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "hle.h"
#include "host.h"
#include "proc.h"

const FnEntry FN_TABLE[] = {{0, 0}};
const int FN_COUNT = 0;
int foreign_instance_pid(void);
extern char **environ;

static CPU C;
static int fails;
#define CHECK(name, cond)                                                                                              \
    do {                                                                                                               \
        int ok_ = !!(cond);                                                                                            \
        printf("%s %s\n", ok_ ? "ok  " : "FAIL", name);                                                                \
        fails += !ok_;                                                                                                 \
    } while (0)
#define N(...) sizeof((uint64_t[]){__VA_ARGS__}) / 8, (uint64_t[]){__VA_ARGS__}
#define K(fn, ...) call_guest(&C, rt_thunk("kernel32.dll", #fn), N(__VA_ARGS__))
#define K0(fn) call_guest(&C, rt_thunk("kernel32.dll", #fn), 0, 0)
#define P64(p) ((uint64_t)(uintptr_t)(p))

// CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 0x100, name) + MapViewOfFile(all access), as the game
static uint64_t *open_instance(const char *name, uint32_t *err, uint64_t *h) {
    uint16_t w[64];
    int i = 0;
    for (; name[i]; i++) w[i] = (uint8_t)name[i];
    w[i] = 0;
    *h = K(CreateFileMappingW, ~0ull, 0, 4, 0, 0x100, P64(w));
    *err = (uint32_t)K0(GetLastError);
    return *h ? (uint64_t *)(uintptr_t)K(MapViewOfFile, *h, 0xf001f, 0, 0, 0) : NULL;
}

int main(int argc, char **argv) {
    rt_init();
    rt_thread_init(&C);
    uint32_t err;
    uint64_t h;
    if (argc == 3) {  // the second copy
        uint64_t *v = open_instance(argv[2], &err, &h);
        CHECK("  second copy: ERROR_ALREADY_EXISTS", h && err == 183);
        CHECK("  second copy: sees the first copy's HWND", v && v[0] == 0x10010);
        CHECK("  second copy: knows the first copy's pid", foreign_instance_pid() == getppid());
        if (v) v[1] = 0xabcd;
        return fails != 0;
    }
    char name[64];
    snprintf(name, sizeof name, "AS64MacInstanceTest.%d", (int)getpid());
    uint64_t *v = open_instance(name, &err, &h);
    CHECK("first copy: a new mapping (no ERROR_ALREADY_EXISTS)", h && v && err != 183);
    CHECK("first copy: no other copy", foreign_instance_pid() == 0);
    if (v) memset(v, 0, 0x100), v[0] = 0x10010;  // SetWindow(HWND)
    pid_t pid;
    char *args[] = {argv[0], "child", name, NULL};
    int st = -1;
    if (!posix_spawn(&pid, argv[0], NULL, NULL, args, environ)) waitpid(pid, &st, 0);
    CHECK("second copy passed", WIFEXITED(st) && WEXITSTATUS(st) == 0);
    CHECK("first copy: sees the second copy's write", v && v[1] == 0xabcd);
    K(UnmapViewOfFile, P64(v));
    K(CloseHandle, h);
    v = open_instance(name, &err, &h);  // the name freed: a later first copy starts from zeroed memory
    CHECK("reopened after close: new, zeroed", h && v && err != 183 && v[0] == 0 && v[1] == 0);
    char lock[1024];
    snprintf(lock, sizeof lock, "%s/as64mac-%s.lock", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", name);
    K(UnmapViewOfFile, P64(v)), K(CloseHandle, h);
    unlink(lock), strcat(lock, ".pid"), unlink(lock);
    printf(fails ? "%d FAILED\n" : "all ok\n", fails);
    return fails != 0;
}
