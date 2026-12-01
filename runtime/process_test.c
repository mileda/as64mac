// Self-test for runtime/kernel32_spawn.c (CreateProcessW, GetExitCodeProcess, OpenProcess, QueryFullProcessImageNameW,
// the process snapshot), runtime/kernel32_pipe.c (CreatePipe; named pipes as AS64's ControlPipe uses them, with
// overlapped ReadFile / WriteFile / GetOverlappedResult, CancelIoEx, DisconnectNamedPipe; a macOS client on the Unix
// socket and a CreateFileW client) and runtime/comctl32.c (TaskDialogIndirect by ordinal 345: shows an alert for about
// two seconds, driven by its callback, which clicks the button itself). Everything is called through the import
// thunks as guest code calls it. This binary is also its own child: run with -child it is the "restarted as64.exe".
//   clang -O1 -w -ffp-contract=off -Iruntime runtime/rt.c runtime/proc.c runtime/hle.c runtime/kernel32*.c \
//       runtime/shell32.c runtime/comctl32.c runtime/process_test.c -liconv -licucore -framework CoreFoundation \
//       -o build/process_test && build/process_test
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include "hle.h"
#include "host.h"
#include "proc.h"

const FnEntry FN_TABLE[] = {{0, 0}};  // no lifted code here
const int FN_COUNT = 0;
void crt_init(int argc, char **argv, const char *exe_path);  // kernel32.c
uint64_t process_snapshot(CPU *c);                           // kernel32_spawn.c (kernel32.c's TH32CS_SNAPPROCESS)
uint64_t thread_snapshot(CPU *c);                            // kernel32_thread.c
int process_terminate(uint64_t h, uint32_t code);            // kernel32_spawn.c (kernel32_proc.c's TerminateProcess)
extern char **environ;

static CPU C;
static int fails;
#define CHECK(name, got, want)                                                                                         \
    do {                                                                                                               \
        uint64_t g_ = (uint64_t)(got), w_ = (uint64_t)(want);                                                          \
        if (g_ != w_) printf("FAIL %-58s got %#llx want %#llx\n", name, (unsigned long long)g_, (unsigned long long)w_); \
        else printf("ok   %s\n", name);                                                                                \
        fails += g_ != w_;                                                                                             \
    } while (0)
static uint64_t callk(CPU *c, const char *dll, const char *fn, int n, const uint64_t *a) { return call_guest(c, rt_thunk(dll, fn), n, a); }
#define K(fn, ...) callk(&C, "kernel32.dll", #fn, sizeof((uint64_t[]){__VA_ARGS__}) / 8, (uint64_t[]){__VA_ARGS__})
#define P64(p) ((uint64_t)(uintptr_t)(p))
#define LASTERR() ((uint32_t)K(GetLastError, 0))
enum { WAIT_OBJECT_0 = 0, WAIT_TIMEOUT = 0x102, INFINITE = 0xffffffffu, STILL_ACTIVE = 259, INVALID = ~0u };

static uint16_t *W(const char *s) { return wstrdup_utf8(s); }
static char *U(const uint16_t *w) { static char b[4][4096]; static int i; char *o = b[i++ & 3]; utf16_to_utf8(P64(w), o, 4096); return o; }

// ---- processes ----
typedef struct { uint64_t hp, ht; uint32_t pid, tid; } PI;
static int spawn(const char *app, const char *line, uint64_t in, uint64_t out, PI *pi) {
    uint8_t si[104] = {0};
    *(uint32_t *)si = 104;
    if (in || out) *(uint32_t *)(si + 60) = 0x100, *(uint64_t *)(si + 80) = in, *(uint64_t *)(si + 88) = out,
                   *(uint64_t *)(si + 96) = K(GetStdHandle, (uint64_t)-12);
    return (int)K(CreateProcessW, app ? P64(W(app)) : 0, line ? P64(W(line)) : 0, 0, 0, 1, 0, 0, 0, P64(si), P64(pi));
}
static char *read_all(uint64_t h) {  // until ERROR_BROKEN_PIPE
    static char b[65536];
    uint32_t got = 0, n = 0;
    while (K(ReadFile, h, P64(b + got), sizeof b - 1 - got, P64(&n), 0) && n) got += n;
    b[got] = 0;
    return b;
}
static void test_processes(const char *exe_win) {
    uint64_t r = 0, w = 0;
    PI pi = {0};
    uint32_t code = 0;
    // _popen's way: a pipe for the child's stdout, cmd.exe /c
    CHECK("CreatePipe", K(CreatePipe, P64(&r), P64(&w), 0, 0), 1);
    CHECK("CreateProcessW cmd.exe /c, stdout to the pipe", spawn(NULL, "cmd.exe /c echo hi-$((1+2))", 0, w, &pi), 1);
    K(CloseHandle, w);
    CHECK("  the pipe reads its output", !strcmp(read_all(r), "hi-3\n"), 1);
    CHECK("  ReadFile at the end: ERROR_BROKEN_PIPE", LASTERR(), 109);
    CHECK("  WaitForSingleObject(process)", (uint32_t)K(WaitForSingleObject, pi.hp, 5000), WAIT_OBJECT_0);
    CHECK("  WaitForSingleObject(thread handle)", (uint32_t)K(WaitForSingleObject, pi.ht, 5000), WAIT_OBJECT_0);
    CHECK("  GetExitCodeProcess 0", K(GetExitCodeProcess, pi.hp, P64(&code)) && code == 0, 1);
    CHECK("  process id is the host pid", pi.pid > 1 && kill((pid_t)pi.pid, 0) != 0, 1);
    K(CloseHandle, pi.hp), K(CloseHandle, pi.ht), K(CloseHandle, r);
    // stdin too; the program found by its Windows path
    uint64_t r2, w2;
    K(CreatePipe, P64(&r), P64(&w), 0, 0), K(CreatePipe, P64(&r2), P64(&w2), 0, 0);
    CHECK("CreateProcessW Z:\\bin\\sh with stdin and stdout pipes", spawn("Z:\\bin\\sh", "sh -c \"read x; echo got:$x\"", r2, w, &pi), 1);
    K(CloseHandle, w), K(CloseHandle, r2);
    uint32_t n = 0;
    CHECK("  WriteFile to its stdin", K(WriteFile, w2, P64("abc\n"), 4, P64(&n), 0) && n == 4, 1);
    K(CloseHandle, w2);
    CHECK("  argv kept its quoted argument", !strcmp(read_all(r), "got:abc\n"), 1);
    K(WaitForSingleObject, pi.hp, INFINITE), K(CloseHandle, pi.hp), K(CloseHandle, pi.ht), K(CloseHandle, r);
    // a write after the reader went: ERROR_NO_DATA, no SIGPIPE
    K(CreatePipe, P64(&r), P64(&w), 0, 0), K(CloseHandle, r);
    CHECK("WriteFile to a pipe without reader: FALSE", K(WriteFile, w, P64("x"), 1, P64(&n), 0), 0);
    CHECK("  ERROR_NO_DATA", LASTERR(), 232);
    K(CloseHandle, w);
    // exit codes, STILL_ACTIVE, OpenProcess of a child
    CHECK("CreateProcessW cmd /c \"sleep 0.3; exit 7\"", spawn(NULL, "cmd /c \"sleep 0.3; exit 7\"", 0, 0, &pi), 1);
    CHECK("  STILL_ACTIVE while it runs", K(GetExitCodeProcess, pi.hp, P64(&code)) && code == STILL_ACTIVE, 1);
    CHECK("  wait 50 ms: WAIT_TIMEOUT", (uint32_t)K(WaitForSingleObject, pi.hp, 50), WAIT_TIMEOUT);
    uint64_t again = K(OpenProcess, 0x100000 /* SYNCHRONIZE */, 0, pi.pid);
    CHECK("  OpenProcess(its pid)", again != 0, 1);
    CHECK("  ends", (uint32_t)K(WaitForSingleObject, again, 5000), WAIT_OBJECT_0);
    CHECK("  exit code 7 (both handles)", K(GetExitCodeProcess, pi.hp, P64(&code)) && code == 7 &&
                                              K(GetExitCodeProcess, again, P64(&code)) && code == 7, 1);
    K(CloseHandle, again), K(CloseHandle, pi.hp), K(CloseHandle, pi.ht);
    // TerminateProcess (kernel32_proc.c, once it calls process_terminate)
    spawn(NULL, "cmd /c sleep 5", 0, 0, &pi);
    CHECK("process_terminate(child, 42)", process_terminate(pi.hp, 42), 1);
    CHECK("  ends with code 42", K(WaitForSingleObject, pi.hp, 5000) == 0 && K(GetExitCodeProcess, pi.hp, P64(&code)) && code == 42, 1);
    K(CloseHandle, pi.hp), K(CloseHandle, pi.ht);
    // errors
    CHECK("CreateProcessW of a missing program: FALSE", spawn("Z:\\nonexistent\\x.exe", NULL, 0, 0, &pi), 0);
    CHECK("  ERROR_FILE_NOT_FOUND", LASTERR(), 2);
    char pe[256], pew[512];
    snprintf(pe, sizeof pe, "%s/as64mac_pe_test.exe", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
    FILE *f = fopen(pe, "w");
    fputs("MZ not really", f), fclose(f), chmod(pe, 0755);
    win_path(pe, pew, sizeof pew);
    CHECK("CreateProcessW of another Windows program: FALSE", spawn(pew, NULL, 0, 0, &pi), 0);
    CHECK("  ERROR_BAD_EXE_FORMAT", LASTERR(), 193);
    unlink(pe);

    // the updater's restartSelf: as64.exe's path with the same arguments -> this binary, on the game folder
    char line[4096], out[1024], outw[1024];
    snprintf(out, sizeof out, "%s/as64mac_child_%d.txt", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", getpid());
    win_path(out, outw, sizeof outw);
    snprintf(line, sizeof line, "\"%s\" -child \"%s\" -updateWaitPid %u", exe_win, outw, (unsigned)K(GetCurrentProcessId, 0));
    setenv("AS64_DIR", "/nowhere", 1);  // the caller's environment says otherwise: the child still gets the game folder
    CHECK("CreateProcessW(as64.exe, same arguments) = restartSelf", spawn(exe_win, line, 0, 0, &pi), 1);
    unsetenv("AS64_DIR");
    CHECK("  it runs: WaitForSingleObject", (uint32_t)K(WaitForSingleObject, pi.hp, 10000), WAIT_OBJECT_0);
    CHECK("  its exit code (the child's 5)", K(GetExitCodeProcess, pi.hp, P64(&code)) && code == 5, 1);
    char got[2048] = "", want[2048], dir[1024];
    f = fopen(out, "r");
    if (f) fgets(got, sizeof got, f), fclose(f);
    unlink(out);
    host_path(exe_win, dir, sizeof dir);
    *strrchr(dir, '/') = 0;
    snprintf(want, sizeof want, "dir=%s args=-child|%s|-updateWaitPid|%u|\n", dir, outw, (unsigned)K(GetCurrentProcessId, 0));
    CHECK("  this binary ran with the arguments and AS64_DIR = the game folder", !strcmp(got, want), 1);
    if (strcmp(got, want)) printf("     got  %s     want %s", got, want);
    K(CloseHandle, pi.hp), K(CloseHandle, pi.ht);

    // the updater's countOtherCopies: a snapshot lists this process and another copy of this binary as as64.exe
    snprintf(line, sizeof line, "\"%s\" -sleep", exe_win);
    spawn(exe_win, line, 0, 0, &pi);
    pid_t other;  // and a process that isn't our child: OpenProcess waits for it with kqueue
    posix_spawn(&other, "/bin/sleep", NULL, NULL, (char *[]){"sleep", "0.4", NULL}, environ);
    usleep(100000);
    uint64_t snap = process_snapshot(&C);
    CHECK("process_snapshot (CreateToolhelp32Snapshot TH32CS_SNAPPROCESS)", snap != ~0ull, 1);
    uint8_t e[568] = {0};
    *(uint32_t *)e = 568;
    int self = 0, copy = 0, sleeper = 0, count = 0;
    for (uint64_t more = K(Process32FirstW, snap, P64(e)); more; more = K(Process32NextW, snap, P64(e))) {
        uint32_t id = *(uint32_t *)(e + 8);
        const char *name = U((uint16_t *)(e + 44));
        count++;
        if (id == (uint32_t)K(GetCurrentProcessId, 0)) self += !strcmp(name, "as64.exe") ? 1 : 100;
        if (id == pi.pid) copy = !strcmp(name, "as64.exe") && *(uint32_t *)(e + 32) == (uint32_t)K(GetCurrentProcessId, 0);
        if (id == (uint32_t)other) sleeper = !strcmp(name, "sleep");
    }
    CHECK("  the list ends with ERROR_NO_MORE_FILES", LASTERR(), 18);
    CHECK("  many processes", count > 20, 1);
    CHECK("  this process: GetCurrentProcessId, as64.exe, once", self, 1);
    CHECK("  the other copy: its pid, as64.exe, parent = us", copy, 1);
    CHECK("  /bin/sleep: sleep", sleeper, 1);
    CHECK("  Thread32First on it: no threads", K(Thread32First, snap, P64((uint32_t[7]){28})), 0);
    *(uint32_t *)e = 556;
    CHECK("  Process32FirstW with a short dwSize: ERROR_BAD_LENGTH", K(Process32FirstW, snap, P64(e)) == 0 && LASTERR() == 24, 1);
    *(uint32_t *)e = 568;
    K(CloseHandle, snap);
    uint64_t ts = thread_snapshot(&C);
    CHECK("  Process32FirstW on a thread snapshot: FALSE", K(Process32FirstW, ts, P64(e)), 0);
    K(CloseHandle, ts);
    uint16_t img[300];
    uint32_t size = 300;
    uint64_t h = K(OpenProcess, 0x1000 /* PROCESS_QUERY_LIMITED_INFORMATION */, 0, pi.pid);
    CHECK("OpenProcess(the other copy)", h != 0, 1);
    CHECK("  QueryFullProcessImageNameW = as64.exe's path", K(QueryFullProcessImageNameW, h, 0, P64(img), P64(&size)) &&
                                                               !strcmp(U(img), exe_win) && size == strlen(exe_win), 1);
    K(CloseHandle, h);
    process_terminate(pi.hp, 0), K(WaitForSingleObject, pi.hp, 5000), K(CloseHandle, pi.hp), K(CloseHandle, pi.ht);
    h = K(OpenProcess, 0x100000, 0, other);
    CHECK("OpenProcess(a process not ours)", h != 0, 1);
    size = 300;
    CHECK("  QueryFullProcessImageNameW = Z:\\bin\\sleep", K(QueryFullProcessImageNameW, h, 0, P64(img), P64(&size)) && !strcmp(U(img), "Z:\\bin\\sleep"), 1);
    size = 300;
    CHECK("  PROCESS_NAME_NATIVE", K(QueryFullProcessImageNameW, h, 1, P64(img), P64(&size)) && !strcmp(U(img), "\\Device\\HarddiskVolume1\\bin\\sleep"), 1);
    size = 5;
    CHECK("  a short buffer: ERROR_INSUFFICIENT_BUFFER", K(QueryFullProcessImageNameW, h, 0, P64(img), P64(&size)) == 0 && LASTERR() == 122, 1);
    CHECK("  running: WAIT_TIMEOUT", (uint32_t)K(WaitForSingleObject, h, 50), WAIT_TIMEOUT);
    CHECK("  ends (kqueue)", (uint32_t)K(WaitForSingleObject, h, 5000), WAIT_OBJECT_0);
    K(CloseHandle, h);
    waitpid(other, NULL, 0);
    h = K(OpenProcess, 0x100000, 0, K(GetCurrentProcessId, 0));
    CHECK("OpenProcess(GetCurrentProcessId)", h != 0, 1);
    CHECK("  never ends: WAIT_TIMEOUT", (uint32_t)K(WaitForSingleObject, h, 10), WAIT_TIMEOUT);
    CHECK("  STILL_ACTIVE", K(GetExitCodeProcess, h, P64(&code)) && code == STILL_ACTIVE, 1);
    size = 300;
    CHECK("  its image is as64.exe's path", K(QueryFullProcessImageNameW, h, 0, P64(img), P64(&size)) && !strcmp(U(img), exe_win), 1);
    K(CloseHandle, h);
    CHECK("OpenProcess(a pid that doesn't exist): NULL", K(OpenProcess, 0x100000, 0, 99999999), 0);
    CHECK("  ERROR_INVALID_PARAMETER", LASTERR(), 87);
}

// ---- named pipes ----
static char SOCK[512];
static int client_connect(void) {
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    snprintf(a.sun_path, sizeof a.sun_path, "%s", SOCK);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    return connect(fd, (struct sockaddr *)&a, sizeof a) ? (close(fd), -1) : fd;
}
static int read_line(int fd, char *b, size_t n) {
    size_t k = 0;
    while (k < n - 1 && read(fd, b + k, 1) == 1)
        if (b[k++] == '\n') break;
    b[k] = 0;
    return (int)k;
}
typedef struct { uint64_t internal, high; uint32_t off, offhi; uint64_t event; } OV;
static OV ov_new(void) { return (OV){0, 0, 0, 0, K(CreateEventW, 0, 1, 0, 0)}; }
static void *slow_reader(void *arg) {  // reads 1 MB in small bites
    int fd = (int)(intptr_t)arg;
    static char b[4096];
    size_t total = 0;
    ssize_t n;
    usleep(100000);
    while (total < (1 << 20) && (n = read(fd, b, sizeof b)) > 0) total += (size_t)n, usleep(100);
    return (void *)total;
}
static void test_pipes(void) {
    enum { DUPLEX = 3, OVERLAPPED = 0x40000000, FIRST = 0x80000, BYTE_WAIT_REJECT = 8 };
    char name[64];
    snprintf(name, sizeof name, "\\\\.\\pipe\\as64test.%d", getpid());
    snprintf(SOCK, sizeof SOCK, "%s%sas64mac.pipe.as64test.%d", getenv("TMPDIR"), getenv("TMPDIR")[strlen(getenv("TMPDIR")) - 1] == '/' ? "" : "/", getpid());
    uint16_t *wn = W(name);
    // ControlPipe::open / createInstance
    uint64_t p1 = K(CreateNamedPipeW, P64(wn), DUPLEX | OVERLAPPED | FIRST, BYTE_WAIT_REJECT, 255, 65536, 65536, 0, 0);
    CHECK("CreateNamedPipeW (first instance)", p1 != ~0ull, 1);
    struct stat st;
    CHECK("  its socket, the user's only", !stat(SOCK, &st) && S_ISSOCK(st.st_mode) && (st.st_mode & 077) == 0, 1);
    CHECK("  GetFileType: FILE_TYPE_PIPE", (uint32_t)K(GetFileType, p1), 3);
    CHECK("FILE_FLAG_FIRST_PIPE_INSTANCE again: INVALID_HANDLE_VALUE", K(CreateNamedPipeW, P64(wn), DUPLEX | OVERLAPPED | FIRST, 0, 255, 0, 0, 0, 0), ~0ull);
    CHECK("  ERROR_ACCESS_DENIED (\"the name is taken\")", LASTERR(), 5);
    // listen(): ConnectNamedPipe pends until a client comes
    OV cn = ov_new();
    CHECK("ConnectNamedPipe: FALSE", K(ConnectNamedPipe, p1, P64(&cn)), 0);
    CHECK("  ERROR_IO_PENDING", LASTERR(), 997);
    CHECK("  GetOverlappedResult(no wait): ERROR_IO_INCOMPLETE", K(GetOverlappedResult, p1, P64(&cn), P64(&(uint32_t){0}), 0) == 0 && LASTERR() == 996, 1);
    CHECK("  no client yet: the event isn't set", (uint32_t)K(WaitForSingleObject, cn.event, 50), WAIT_TIMEOUT);
    int cl = client_connect();
    CHECK("a macOS client connects to the socket", cl >= 0, 1);
    CHECK("  the event is set", (uint32_t)K(WaitForSingleObject, cn.event, 2000), WAIT_OBJECT_0);
    CHECK("  GetOverlappedResult: TRUE", K(GetOverlappedResult, p1, P64(&cn), P64(&(uint32_t){0}), 0), 1);
    // serveClient: hello, then a request line and its reply
    OV rd = ov_new(), wr = ov_new();
    const char *hello = "{\"type\":\"event\",\"event\":\"hello\",\"protocol\":2}\n";
    uint32_t n = 0;
    CHECK("WriteFile(hello, overlapped): done at once", K(WriteFile, p1, P64(hello), strlen(hello), 0, P64(&wr)), 1);
    CHECK("  event set, GetOverlappedResult = its length", K(WaitForSingleObject, wr.event, 0) == 0 &&
                                                              K(GetOverlappedResult, p1, P64(&wr), P64(&n), 0) && n == strlen(hello), 1);
    char line[4096];
    read_line(cl, line, sizeof line);
    CHECK("  the client reads the hello line", !strcmp(line, hello), 1);
    char buf[4096];
    CHECK("ReadFile(overlapped), nothing sent: FALSE", K(ReadFile, p1, P64(buf), sizeof buf, 0, P64(&rd)), 0);
    CHECK("  ERROR_IO_PENDING", LASTERR(), 997);
    const char *req = "{\"id\":1,\"command\":\"version\"}\n";
    write(cl, req, strlen(req));
    CHECK("the client's JSON line arrives: event set", (uint32_t)K(WaitForSingleObject, rd.event, 2000), WAIT_OBJECT_0);
    CHECK("  GetOverlappedResult = its bytes", K(GetOverlappedResult, p1, P64(&rd), P64(&n), 0) && n == strlen(req) && !memcmp(buf, req, n), 1);
    const char *reply = "{\"type\":\"reply\",\"id\":1,\"ok\":true,\"error\":\"\",\"output\":[\"1.0.2\"]}\n";
    K(WriteFile, p1, P64(reply), strlen(reply), 0, P64(&wr));
    read_line(cl, line, sizeof line);
    CHECK("  the client gets the reply", !strcmp(line, reply), 1);
    // a write bigger than the socket's buffer pends until the client has read it
    static char big[1 << 20];
    memset(big, 'x', sizeof big);
    pthread_t t;
    pthread_create(&t, NULL, slow_reader, (void *)(intptr_t)cl);
    int sync = (int)K(WriteFile, p1, P64(big), sizeof big, 0, P64(&wr));
    CHECK("WriteFile 1 MB: pending", !sync && LASTERR() == 997, 1);
    CHECK("  completes with all of it", K(GetOverlappedResult, p1, P64(&wr), P64(&n), 1) && n == sizeof big, 1);
    void *total;
    pthread_join(t, &total);
    CHECK("  the client read 1 MB", (size_t)total, sizeof big);
    // the client goes: the pending read ends with ERROR_BROKEN_PIPE
    K(ReadFile, p1, P64(buf), sizeof buf, 0, P64(&rd));
    close(cl);
    CHECK("client closes: pending ReadFile completes", (uint32_t)K(WaitForSingleObject, rd.event, 2000), WAIT_OBJECT_0);
    CHECK("  GetOverlappedResult FALSE, ERROR_BROKEN_PIPE", K(GetOverlappedResult, p1, P64(&rd), P64(&n), 0) == 0 && LASTERR() == 109, 1);
    CHECK("ConnectNamedPipe before DisconnectNamedPipe: ERROR_NO_DATA", K(ConnectNamedPipe, p1, P64(&cn)) == 0 && LASTERR() == 232, 1);
    CHECK("DisconnectNamedPipe", K(DisconnectNamedPipe, p1), 1);
    CHECK("  ReadFile then: ERROR_PIPE_NOT_CONNECTED", K(ReadFile, p1, P64(buf), 1, 0, P64(&rd)) == 0 && LASTERR() == 233, 1);
    // the instance takes a new client; one already waiting connects at once (ERROR_PIPE_CONNECTED)
    cl = client_connect();
    usleep(20000);
    CHECK("ConnectNamedPipe with a client waiting: FALSE, ERROR_PIPE_CONNECTED", K(ConnectNamedPipe, p1, P64(&cn)) == 0 && LASTERR() == 535, 1);
    K(ReadFile, p1, P64(buf), sizeof buf, 0, P64(&rd));
    CHECK("DisconnectNamedPipe ends the pending ReadFile", K(DisconnectNamedPipe, p1), 1);
    CHECK("  with ERROR_PIPE_NOT_CONNECTED", K(GetOverlappedResult, p1, P64(&rd), P64(&n), 1) == 0 && LASTERR() == 233, 1);
    CHECK("  the client sees the end", read(cl, buf, 1), 0);
    close(cl);
    // a second instance (createInstance(false)); CancelIoEx of a pending ConnectNamedPipe (the listener stopping)
    uint64_t p2 = K(CreateNamedPipeW, P64(wn), DUPLEX | OVERLAPPED, BYTE_WAIT_REJECT, 255, 65536, 65536, 0, 0);
    CHECK("CreateNamedPipeW (second instance)", p2 != ~0ull, 1);
    OV cn2 = ov_new();
    K(ConnectNamedPipe, p2, P64(&cn2));
    CHECK("CancelIoEx(the pending ConnectNamedPipe)", K(CancelIoEx, p2, P64(&cn2)), 1);
    CHECK("  GetOverlappedResult(wait): ERROR_OPERATION_ABORTED", K(GetOverlappedResult, p2, P64(&cn2), P64(&n), 1) == 0 && LASTERR() == 995, 1);
    CHECK("  CancelIoEx again: ERROR_NOT_FOUND", K(CancelIoEx, p2, 0) == 0 && LASTERR() == 1168, 1);
    uint64_t r, w;
    K(CreatePipe, P64(&r), P64(&w), 0, 0);
    CHECK("CancelIoEx on an anonymous pipe: ERROR_NOT_FOUND", K(CancelIoEx, r, 0) == 0 && LASTERR() == 1168, 1);
    K(CloseHandle, r), K(CloseHandle, w);
    // a Windows client: CreateFileW(\\.\pipe\NAME), synchronous
    K(ConnectNamedPipe, p2, P64(&cn2));
    uint64_t wc = K(CreateFileW, P64(wn), 0xC0000000u, 0, 0, 3, 0, 0);
    CHECK("CreateFileW(\\\\.\\pipe\\NAME): a client end", wc != ~0ull, 1);
    CHECK("  the server's ConnectNamedPipe completes", K(WaitForSingleObject, cn2.event, 2000) == 0 && K(GetOverlappedResult, p2, P64(&cn2), P64(&n), 0), 1);
    CHECK("  client WriteFile (synchronous)", K(WriteFile, wc, P64("ping\n"), 5, P64(&n), 0) && n == 5, 1);
    OV rd2 = ov_new();
    int got = (int)K(ReadFile, p2, P64(buf), sizeof buf, P64(&n), P64(&rd2)) || K(GetOverlappedResult, p2, P64(&rd2), P64(&n), 1);
    CHECK("  the server reads it", got && n == 5 && !memcmp(buf, "ping\n", 5), 1);
    K(WriteFile, p2, P64("pong\n"), 5, 0, P64(&rd2));
    CHECK("  client ReadFile (synchronous) gets the answer", K(ReadFile, wc, P64(buf), sizeof buf, P64(&n), 0) && n == 5 && !memcmp(buf, "pong\n", 5), 1);
    CHECK("  GetFileType(client end): FILE_TYPE_PIPE", (uint32_t)K(GetFileType, wc), 3);
    K(CloseHandle, wc);
    CHECK("CreateFileW of a pipe nobody serves: ERROR_FILE_NOT_FOUND", K(CreateFileW, P64(W("\\\\.\\pipe\\as64test.none")), 0xC0000000u, 0, 0, 3, 0, 0) == ~0ull && LASTERR() == 2, 1);
    // closing every handle: the name goes (its socket file too), and can be made again
    cl = client_connect();
    K(ConnectNamedPipe, p2, P64(&cn2));
    K(DisconnectNamedPipe, p2);
    K(CloseHandle, p1), K(CloseHandle, p2);
    usleep(400000);
    CHECK("all handles closed: the socket file is gone", stat(SOCK, &st) != 0, 1);
    uint64_t p3 = K(CreateNamedPipeW, P64(wn), DUPLEX | OVERLAPPED | FIRST, BYTE_WAIT_REJECT, 1, 0, 0, 0, 0);
    CHECK("  the name can be made again (first instance)", p3 != ~0ull, 1);
    CHECK("  max instances 1: another is ERROR_PIPE_BUSY", K(CreateNamedPipeW, P64(wn), DUPLEX, 0, 1, 0, 0, 0, 0) == ~0ull && LASTERR() == 231, 1);
    K(CloseHandle, p3);
    close(cl);
    // a name another process serves: taken
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    snprintf(a.sun_path, sizeof a.sun_path, "%s%sas64mac.pipe.as64test.other%d", getenv("TMPDIR"), getenv("TMPDIR")[strlen(getenv("TMPDIR")) - 1] == '/' ? "" : "/", getpid());
    int ls = socket(AF_UNIX, SOCK_STREAM, 0);
    bind(ls, (struct sockaddr *)&a, sizeof a), listen(ls, 1);
    char on[64];
    snprintf(on, sizeof on, "\\\\.\\pipe\\AS64TEST.other%d", getpid());  // names are case-insensitive
    CHECK("CreateNamedPipeW of a name another process serves: ERROR_ACCESS_DENIED", K(CreateNamedPipeW, P64(W(on)), DUPLEX | FIRST, 0, 255, 0, 0, 0, 0) == ~0ull && LASTERR() == 5, 1);
    close(ls);
    uint64_t p4 = K(CreateNamedPipeW, P64(W(on)), DUPLEX | FIRST, 0, 255, 0, 0, 0, 0);
    CHECK("  once it is gone, its stale socket file is replaced", p4 != ~0ull, 1);
    K(CloseHandle, p4);
    CHECK("CreateNamedPipeW(\"pipe\" without \\\\.\\pipe\\): ERROR_INVALID_NAME", K(CreateNamedPipeW, P64(W("as64")), DUPLEX, 0, 1, 0, 0, 0, 0) == ~0ull && LASTERR() == 123, 1);
}

// ---- TaskDialogIndirect (the updater's install dialog) ----
// What user32.c's SendMessageW does for HWNDs that aren't its windows (the change kernel32_spawn / comctl32 ask for)
HOST(user32, SendMessageW) {
    static uint64_t (*send)(CPU *, uint64_t, uint32_t, uint64_t, uint64_t, int *);
    if (!send) send = dlsym(RTLD_DEFAULT, "comctl32_dialog_send");
    int handled = 0;
    uint64_t r = send ? send(c, ARG(0), (uint32_t)ARG(1), ARG(2), ARG(3), &handled) : 0;
    ret_i64(c, handled ? r : 0);
}
static uint32_t NOTES[64], NNOTES, CLICKS;
static uint64_t PREV_RANGE;
static uint64_t sendm(CPU *c, uint64_t h, uint32_t m, uint64_t wp, uint64_t lp) { return callk(c, "user32.dll", "SendMessageW", 4, (uint64_t[]){h, m, wp, lp}); }
// HRESULT callback(hwnd, notification, wParam, lParam, data): as Updater.cpp onInstallDialog
HOST(test, td_callback) {
    enum { WM_USER = 0x400 };
    uint32_t note = (uint32_t)ARG(1);
    if (NNOTES < 64) NOTES[NNOTES++] = note;
    uint32_t r = 0;
    if (note == 0) PREV_RANGE = sendm(c, ARG(0), WM_USER + 105, 0, 0 | 1000u << 16);  // TDM_SET_PROGRESS_BAR_RANGE
    if (note == 4) {  // TDN_TIMER
        int timers = 0;
        for (uint32_t i = 0; i < NNOTES; i++) timers += NOTES[i] == 4;
        sendm(c, ARG(0), WM_USER + 106, (uint64_t)timers * 150, 0);  // TDM_SET_PROGRESS_BAR_POS
        static uint16_t text[64];
        utf8_to_utf16(timers < 4 ? "Downloading: some of it" : "Installing...", P64(text), 64);
        sendm(c, ARG(0), WM_USER + 108, 0, P64(text));  // TDM_SET_ELEMENT_TEXT TDE_CONTENT
        if (timers >= 4) sendm(c, ARG(0), WM_USER + 102, 2, 0);  // TDM_CLICK_BUTTON IDCANCEL ("finished")
    }
    if (note == 2) r = ++CLICKS == 1;  // TDN_BUTTON_CLICKED: the first is refused (S_FALSE: "files are moving")
    ret_i32(c, r);
}
static void test_task_dialog(void) {
    CHECK("comctl32.dll #345 resolves to TaskDialogIndirect", rt_has_import("comctl32.dll", "#345"), 1);
    uint8_t cfg[160] = {0};
    uint8_t buttons[12];
    uint16_t *skip = W("Skip");
    *(int32_t *)buttons = 2, memcpy(buttons + 4, &(uint64_t){P64(skip)}, 8);  // packed {IDCANCEL, L"Skip"}
    *(uint32_t *)cfg = 160;
    *(uint32_t *)(cfg + 20) = 0x200 | 0x800 | 0x8;  // TDF_SHOW_PROGRESS_BAR | TDF_CALLBACK_TIMER | TDF_ALLOW_DIALOG_CANCELLATION
    uint64_t title = P64(W("AS64")), instr = P64(W("Updating AS64 to 1.0.3 (process_test: closes by itself)")), content = P64(W("Connecting..."));
    memcpy(cfg + 28, &title, 8), memcpy(cfg + 44, &instr, 8), memcpy(cfg + 52, &content, 8);
    *(uint32_t *)(cfg + 60) = 1;
    uint64_t pb = P64(buttons), cb = rt_thunk("test.dll", "td_callback"), data = 0x1234;
    memcpy(cfg + 64, &pb, 8), memcpy(cfg + 140, &cb, 8), memcpy(cfg + 148, &data, 8);
    int32_t button = 0;
    uint32_t hr = (uint32_t)callk(&C, "comctl32.dll", "#345", 4, (uint64_t[]){P64(cfg), P64(&button), 0, 0});
    CHECK("TaskDialogIndirect: S_OK", hr, 0);
    CHECK("  the button: IDCANCEL (TDM_CLICK_BUTTON, accepted the second time)", button, 2);
    CHECK("  TDN_DIALOG_CONSTRUCTED, TDN_CREATED first", NNOTES >= 2 && NOTES[0] == 7 && NOTES[1] == 0, 1);
    CHECK("  TDM_SET_PROGRESS_BAR_RANGE returned the old range 0-100", PREV_RANGE, 100u << 16);
    int timers = 0, clicks = 0;
    for (uint32_t i = 0; i < NNOTES; i++) timers += NOTES[i] == 4, clicks += NOTES[i] == 2;
    CHECK("  timer callbacks", timers >= 5, 1);
    CHECK("  two TDN_BUTTON_CLICKED (the first refused with S_FALSE)", clicks, 2);
    CHECK("  TDN_DESTROYED last", NOTES[NNOTES - 1], 5);
    CHECK("  SendMessageW to the dialog's HWND after it closed: not handled", sendm(&C, 0x7d000000, 0x400 + 106, 1, 0), 0);
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "-sleep")) { sleep(10); return 0; }
    if (argc > 3 && !strcmp(argv[1], "-child")) {  // the restarted copy: report the folder and arguments
        char out[1024];
        host_path(argv[2], out, sizeof out);
        FILE *f = fopen(out, "w");
        fprintf(f, "dir=%s args=", getenv("AS64_DIR") ? getenv("AS64_DIR") : "");
        for (int i = 1; i < argc; i++) fprintf(f, "%s|", argv[i]);
        fprintf(f, "\n");
        fclose(f);
        return 5;
    }
    rt_init();
    rt_thread_init(&C);
    // a game folder with an as64.exe (crt_init: the module path GetModuleFileName gives)
    char dir[1024], exe[1100], exe_win[1200];
    snprintf(dir, sizeof dir, "%s%sas64mac_ptest_%d", getenv("TMPDIR"), getenv("TMPDIR")[strlen(getenv("TMPDIR")) - 1] == '/' ? "" : "/", getpid());
    mkdir(dir, 0755);
    snprintf(exe, sizeof exe, "%s/as64.exe", dir);
    FILE *f = fopen(exe, "w");
    fputs("MZ", f), fclose(f);
    crt_init(1, argv, exe);
    K(GetModuleFileNameA, 0, P64(exe_win), sizeof exe_win);
    test_processes(exe_win);
    test_pipes();
    if (!getenv("PROCESS_TEST_NO_DIALOG")) test_task_dialog();
    unlink(exe), rmdir(dir);
    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails != 0;
}
