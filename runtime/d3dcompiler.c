// D3DCOMPILER_47!D3DCompile (TODO 17, decision K4 (b)): AS64 compiles its HLSL at start-up and on demand
// (gem/render/dx11/dx11_shaders.cpp, flags 0, its own ID3DInclude over the engine's file system). The compiler is the
// vanilla game's 32-bit Microsoft d3dcompiler_47.dll, recompiled in mow4mac and run here as helper processes
// (build/d3dc_helper, d3dc/d3dc_main.c; byte-identical output, tools/d3dc_selftest.sh). Each call takes an idle helper
// (a new one when all are busy, at most MAX_HELPERS; the game compiles from several threads), sends the request and
// answers the helper's include requests with the game's handler until the result comes (d3dc/d3dc_proto.h).
// The DLL: $AS64MAC_D3DC_DLL or ~/Games/Men of War Assault Squad 2/d3dcompiler_47.dll (only read).
// Self-test: runtime/d3dcompiler_test.c.
#include <errno.h>
#include <signal.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

#include "../d3dc/d3dc_proto.h"
#include "com.h"
#include "hle.h"
#include "host.h"

extern char **environ;
enum { MAX_HELPERS = 8 };
static struct { pid_t pid; int to, from, busy; } H[MAX_HELPERS];  // pid 0: a free slot
static int NH;
static pthread_mutex_t LOCK = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t FREE = PTHREAD_COND_INITIALIZER;

__attribute__((noreturn)) static void fail(const char *what) {
    fprintf(stderr, "unimplemented import D3DCOMPILER_47.dll!D3DCompile (helper: %s)\n", what);
    exit(9);
}

static void spawn_helper(int k) {  // LOCK held; into slot k
    char helper[1100], dll[1100];
    side_file("d3dc_helper", helper, sizeof helper);
    const char *d = getenv("AS64MAC_D3DC_DLL");
    if (d) snprintf(dll, sizeof dll, "%s", d);
    else side_file("../game/d3dcompiler_47.dll", dll, sizeof dll);  // the vanilla AS2 one, linked by tools/make_game_root.sh
    int req[2], msg[2];  // parent -> helper fd 3, helper fd 4 -> parent
    if (pipe(req) || pipe(msg)) fail("pipe");
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t at;
    posix_spawn_file_actions_init(&fa);
    posix_spawnattr_init(&at);
    posix_spawnattr_setflags(&at, POSIX_SPAWN_CLOEXEC_DEFAULT);  // only the fds below reach the helper
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&fa, 2, 1);
    posix_spawn_file_actions_addinherit_np(&fa, 2);
    posix_spawn_file_actions_adddup2(&fa, req[0], 3);
    posix_spawn_file_actions_adddup2(&fa, msg[1], 4);
    char *argv[] = {helper, dll, NULL};
    pid_t pid;
    int e = posix_spawn(&pid, helper, &fa, &at, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&at);
    close(req[0]), close(msg[1]);
    if (e) fprintf(stderr, "[as64mac] d3dcompiler: %s: %s\n", helper, strerror(e)), fail("can't start build/d3dc_helper");
    fcntl(req[1], F_SETNOSIGPIPE, 1);  // a dead helper is an error here, not SIGPIPE
    fcntl(req[1], F_SETFD, FD_CLOEXEC), fcntl(msg[0], F_SETFD, FD_CLOEXEC);
    uint32_t ready = 0;
    if (!d3dc_get32(msg[0], &ready) || ready != D3DC_READY) {
        int st;
        waitpid(pid, &st, 0);
        fail("the helper didn't start (its log is above)");
    }
    H[k] = (typeof(H[0])){pid, req[1], msg[0], 0};
    if (k == NH) NH++;
}
static int take(void) {
    pthread_mutex_lock(&LOCK);
    int k;
    for (;;) {
        for (k = 0; k < NH && (H[k].busy || !H[k].pid); k++) {}
        if (k < NH) break;
        for (k = 0; k < NH && H[k].pid; k++) {}  // a slot include_thrown emptied, or a new one
        if (k < MAX_HELPERS) { spawn_helper(k); break; }
        pthread_cond_wait(&FREE, &LOCK);
    }
    H[k].busy = 1;
    pthread_mutex_unlock(&LOCK);
    return k;
}
static void give_back(int k) {
    pthread_mutex_lock(&LOCK);
    H[k].busy = 0;
    pthread_cond_signal(&FREE);
    pthread_mutex_unlock(&LOCK);
}

// The game's include handler threw (an unwind passes D3DCompile's host frame, host.h call_guest_cleanup; teftiş 3 k13):
// the helper is mid-compile, waiting for the answer. As the compile is abandoned, so is the helper: ended, its slot
// free for a new one.
typedef struct { int k; char *name; } IncCall;
static void include_thrown(void *p) {
    IncCall *x = p;
    free(x->name);
    pthread_mutex_lock(&LOCK);
    int st;
    kill(H[x->k].pid, SIGKILL);
    waitpid(H[x->k].pid, &st, 0);
    close(H[x->k].to), close(H[x->k].from);
    H[x->k].pid = 0, H[x->k].busy = 0;
    pthread_cond_signal(&FREE);
    pthread_mutex_unlock(&LOCK);
    fprintf(stderr, "[as64mac] D3DCompile: the include handler threw; its compiler helper ended\n");
}

// ID3DBlob (x64): {vtable, refcount, @16 data, @24 size}; freed at its last Release
static const char *const BLOB_M[] = {"QueryInterface", "AddRef", "Release", "GetBufferPointer", "GetBufferSize"};
COM_METHOD(d3dcompiler_47, ID3DBlob, Release) {
    uint32_t n = com_release(ARG(0));
    if (!n) free((void *)(uintptr_t)rd64(ARG(0) + 16)), free(ARG_PTR(0));
    ret_i32(c, n);
}
COM_METHOD(d3dcompiler_47, ID3DBlob, GetBufferPointer) { ret_i64(c, rd64(ARG(0) + 16)); }
COM_METHOD(d3dcompiler_47, ID3DBlob, GetBufferSize) { ret_i64(c, rd64(ARG(0) + 24)); }
static uint64_t BLOB_VT;
static void blob_vt(void) {
    BLOB_VT = com_vtable("d3dcompiler_47.dll", "ID3DBlob", BLOB_M, 5);
    wr64(BLOB_VT + 16, rt_thunk("d3dcompiler_47.dll", "ID3DBlob::Release"));  // not the shared one: this one frees
}
static uint64_t blob_new(char *data, uint32_t n) {  // takes data (malloc'd)
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, blob_vt);
    uint64_t vt = BLOB_VT;
    uint64_t o = com_new(vt, 32);
    wr64(o + 16, (uint64_t)(uintptr_t)data), wr64(o + 24, n);
    return o;
}

static int put_str(int fd, uint64_t s) { return d3dc_put_blob(fd, (const void *)(uintptr_t)s, s ? (uint32_t)strlen((const char *)(uintptr_t)s) : 0, s != 0); }

// D3DCompile(src, size, source name, D3D_SHADER_MACRO *defines, ID3DInclude *, entry, target, flags1, flags2,
//            ID3DBlob **code, ID3DBlob **errors) -> HRESULT
HOST(d3dcompiler_47, D3DCompile) {
    uint64_t src = ARG(0), size = ARG(1), defs = ARG(3), inc = ARG(4), code_out = ARG(9), err_out = ARG(10);
    if (inc == 1) fail("D3D_COMPILE_STANDARD_FILE_INCLUDE (the compiler opening files itself)");
    if (size >= (1u << 30)) return ret_i32(c, E_INVALIDARG);
    uint32_t ndef = 0;
    while (defs && rd64(defs + 16 * (uint64_t)ndef)) ndef++;
    int k = take(), to = H[k].to, from = H[k].from;
    int ok = d3dc_put32(to, D3DC_COMPILE) && d3dc_put_blob(to, (const void *)(uintptr_t)src, (uint32_t)size, src != 0) &&
             put_str(to, ARG(2)) && put_str(to, ARG(5)) && put_str(to, ARG(6)) && d3dc_put32(to, ndef);
    for (uint32_t i = 0; ok && i < ndef; i++) ok = put_str(to, rd64(defs + 16 * (uint64_t)i)) && put_str(to, rd64(defs + 16 * (uint64_t)i + 8));
    ok = ok && d3dc_put32(to, (uint32_t)ARG(7)) && d3dc_put32(to, (uint32_t)ARG(8)) && d3dc_put32(to, inc != 0);
    uint32_t magic = 0, hr = E_FAIL;
    while (ok && (ok = d3dc_get32(from, &magic)) && magic == D3DC_INCLUDE) {
        // ID3DInclude::Open(this, type, name, parent, &data, &bytes) on the game's handler; Close(this, data) once copied
        uint32_t type;
        char *name;
        if (!(ok = d3dc_get32(from, &type) && d3dc_get_blob(from, &name, NULL))) break;
        uint64_t data = 0;
        uint32_t bytes = 0;
        uint64_t a[6] = {inc, type, (uint64_t)(uintptr_t)name, 0 /* parent: the helper's, meaningless here */,
                         (uint64_t)(uintptr_t)&data, (uint64_t)(uintptr_t)&bytes};
        IncCall x = {k, name};
        uint32_t r = (uint32_t)call_guest_cleanup(c, rd64(rd64(inc)), 6, a, include_thrown, &x);
        free(name);
        x.name = NULL;
        int have = (int32_t)r >= 0 && data;  // SUCCEEDED: AS64's handler answers S_FALSE with the data (eShIncludeHandler::Open returns false)
        ok = d3dc_put32(to, r) && d3dc_put_blob(to, (const void *)(uintptr_t)data, bytes, have);
        if (have) {
            uint64_t b[2] = {inc, data};
            call_guest_cleanup(c, rd64(rd64(inc) + 8), 2, b, include_thrown, &x);
        }
    }
    char *code = NULL, *err = NULL;
    uint32_t cn = 0, en = 0;
    ok = ok && magic == D3DC_DONE && d3dc_get32(from, &hr) && d3dc_get_blob(from, &code, &cn) && d3dc_get_blob(from, &err, &en);
    if (!ok) fail("the helper stopped mid-compile (its log is above)");
    give_back(k);
    if (code_out) wr64(code_out, code ? blob_new(code, cn) : 0); else free(code);
    if (err_out) wr64(err_out, err ? blob_new(err, en) : 0); else free(err);
    ret_i32(c, hr);
}
