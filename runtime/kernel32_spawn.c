// KERNEL32 (x64) processes: CreateProcessW (the UCRT's _spawn* / system / _popen through __acrt_CreateProcessA, and
// AS64's updater restartSelf), OpenProcess, GetExitCodeProcess (_cwait, installAndRestart), QueryFullProcessImageNameW
// and the process snapshot (Process32FirstW / NextW; CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS) in kernel32.c calls
// process_snapshot) for the updater's countOtherCopies.
//
// A process handle is an OBJ_PROCESS object: tid = the host pid, name = its Windows image path; it is signaled with its
// exit code when the process ends (a host thread waits for it: waitpid for a child, kqueue NOTE_EXIT for another).
// What CreateProcessW runs: as64.exe (this game's module path) is this runtime's own binary (_NSGetExecutablePath) on
// the same game folder (AS64_DIR); cmd.exe /c (or /k) LINE is /bin/sh -c LINE; any other program is a host program
// found by its Windows path (on Z:) or searched as Windows does (cwd, then PATH; "name.exe", then the host's "name").
// This process appears as GetCurrentProcessId's pid (GUEST_PID); another copy of this runtime binary as as64.exe at
// this module path.
// Lua mods' io.popen / os.execute reach this through _popen / system and run on the host as on Windows (user's
// decision, 2026-11-25, TODO 13): no prompt, no block.
// shortcut: cmd.exe's command line runs under sh (built-ins and quoting are sh's); another Windows .exe than as64.exe
//   can't run (ERROR_BAD_EXE_FORMAT); inheritable handles other than STARTUPINFO's std handles aren't passed on (a host
//   program can't use them); console flags (CREATE_NEW_CONSOLE, CREATE_NO_WINDOW, DETACHED_PROCESS) and
//   STARTUPINFO's window fields are ignored (no consoles: the child shares the terminal); exit codes are the host's 8
//   bits (ExitProcess(0x1234) reads 0x34), a signal-ended child reads as Windows' NTSTATUS for the same failure; a
//   process that isn't our child reads exit code 0 (the host doesn't report it); hThread is a second handle to the
//   process (waitable, signaled at its end; the thread functions refuse it).
// CREATE_SUSPENDED and the debug flags stop with "unimplemented" (no caller).
#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/event.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include "hle.h"
#include "host.h"
#include "kernel32_obj.h"
#include "proc.h"

extern char **environ;
enum { ERROR_FILE_NOT_FOUND = 2, ERROR_ACCESS_DENIED = 5, ERROR_INVALID_HANDLE = 6, ERROR_NOT_ENOUGH_MEMORY = 8,
       ERROR_BAD_LENGTH = 24, ERROR_INVALID_PARAMETER = 87, ERROR_INSUFFICIENT_BUFFER = 122, ERROR_BAD_EXE_FORMAT = 193,
       ERROR_NO_MORE_FILES = 18, ERROR_DIRECTORY = 267, STILL_ACTIVE = 259 };

static uint32_t self_pid(void) { return GUEST_PID; }  // what GetCurrentProcessId tells the game
static int is_self(uint32_t pid) { return pid == self_pid() || pid == (uint32_t)getpid(); }

// This runtime's binary and the game's module path (Windows, UTF-8: GetModuleFileNameA), its host path
static int own_binary(char *out, size_t n) {
    char p[4096];
    uint32_t sz = sizeof p;
    return !_NSGetExecutablePath(p, &sz) && realpath(p, out) && strlen(out) < n;
}
static int exe_win(CPU *c, char *out, size_t n) {
    uint64_t a[3] = {0, (uint64_t)(uintptr_t)out, n};
    uint32_t k = (uint32_t)call_guest(c, rt_thunk("kernel32.dll", "GetModuleFileNameA"), 3, a);
    return k && k < n;
}
static uint32_t nt_of_signal(int s) {  // Windows' code for the same way of dying
    return s == SIGSEGV || s == SIGBUS ? 0xC0000005u   // STATUS_ACCESS_VIOLATION
         : s == SIGILL ? 0xC000001Du                   // STATUS_ILLEGAL_INSTRUCTION
         : s == SIGFPE ? 0xC0000094u                   // STATUS_INTEGER_DIVIDE_BY_ZERO
         : s == SIGINT ? 0xC000013Au                   // STATUS_CONTROL_C_EXIT
         : s == SIGABRT ? 3u                           // the CRT's abort()
         : 1u;                                         // killed: TerminateProcess(h, 1) as Task Manager does
}

// ---- process objects and their waiters ----
static void ended(Obj *o, uint32_t code) {
    obj_lock();
    if (!o->terminate) o->exit_code = code;  // TerminateProcess set its own code
    o->signaled = 1;
    obj_signal();
    obj_unlock();
    obj_put(o);  // the waiter's hold
}
static void *child_waiter(void *arg) {
    Obj *o = arg;
    int st;
    pid_t pid = (pid_t)o->tid;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    ended(o, WIFEXITED(st) ? (uint32_t)WEXITSTATUS(st) : WIFSIGNALED(st) ? nt_of_signal(WTERMSIG(st)) : 1);
    return NULL;
}
static void *other_waiter(void *arg) {
    Obj *o = arg;
    int kq = (int)(intptr_t)o->data;
    struct kevent ev;
    while (kevent(kq, NULL, 0, &ev, 1, NULL) < 0 && errno == EINTR) {}
    close(kq);
    ended(o, 0);  // shortcut: not our child, its exit status isn't reported; upgrade as the file header says
    return NULL;
}
// The children made here: OpenProcess of one of them gives its object (the exit code is known only to its waiter)
enum { MAX_CHILDREN = 256 };
static Obj *CHILDREN[MAX_CHILDREN];
static pthread_mutex_t CL = PTHREAD_MUTEX_INITIALIZER;

static uint64_t new_process(CPU *c, uint32_t pid, const char *image_win, Obj **out) {
    Obj *o;
    uint64_t h = obj_new(OBJ_PROCESS, &o);
    if (!h) return set_last_error(c, ERROR_NOT_ENOUGH_MEMORY), 0;
    o->tid = pid, o->name = strdup(image_win);
    *out = o;
    return h;
}

// ---- image paths ----
// A process's Windows image path: this runtime's binary is as64.exe here; else the host path on Z:
static int image_of(CPU *c, uint32_t pid, char *out, size_t n) {
    char host[PROC_PIDPATHINFO_MAXSIZE], own[4096];
    if (is_self(pid)) return exe_win(c, out, n);
    if (proc_pidpath((int)pid, host, sizeof host) <= 0) return 0;
    char real[4096];
    if (own_binary(own, sizeof own) && realpath(host, real) && !strcmp(real, own)) return exe_win(c, out, n);
    return win_path(host, out, n);
}

// ---- CreateProcessW ----
// cmdline_to_argv as shell32's CommandLineToArgvW (one block, freed with free)
static uint16_t **argv_of(CPU *c, uint64_t line, int *argc) {
    int32_t n = 0;
    uint64_t a[2] = {line, (uint64_t)(uintptr_t)&n};
    uint16_t **v = (uint16_t **)(uintptr_t)call_guest(c, rt_thunk("shell32.dll", "CommandLineToArgvW"), 2, a);
    *argc = n;
    return v;
}
static char *utf8_of(const uint16_t *w) {
    char *s = malloc(32768);
    if (!utf16_to_utf8((uint64_t)(uintptr_t)w, s, 32768)) s[0] = 0;
    return s;
}
static int executable(const char *host) {
    struct stat st;
    return !stat(host, &st) && S_ISREG(st.st_mode);
}
// A program name (Windows) to a host file, searched as CreateProcess does (here: the name, then cwd, then PATH;
// "name.exe" before the host's "name" when it has no extension)
static int find_program(const char *win, char *host, size_t n) {
    const char *base = strrchr(win, '\\');
    base = base ? base + 1 : win;
    int has_ext = strchr(base, '.') != NULL;
    if (strchr(win, '\\') || strchr(win, '/') || strchr(win, ':')) {
        char w2[4096];
        if (!has_ext) {
            snprintf(w2, sizeof w2, "%s.exe", win);
            if (host_path(w2, host, n) && executable(host)) return 1;
        }
        return host_path(win, host, n) && executable(host);
    }
    char dirs[8192];
    snprintf(dirs, sizeof dirs, ".:%s", getenv("PATH") ? getenv("PATH") : "/usr/bin:/bin");
    for (char *d = strtok(dirs, ":"); d; d = strtok(NULL, ":")) {
        if (!has_ext) {
            snprintf(host, n, "%s/%s.exe", d, win);
            if (executable(host)) return 1;
        }
        snprintf(host, n, "%s/%s", d, win);
        if (executable(host)) return 1;
    }
    return 0;
}
static int is_pe(const char *host) {
    char m[2] = {0};
    int fd = open(host, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    int r = read(fd, m, 2) == 2 && m[0] == 'M' && m[1] == 'Z';
    close(fd);
    return r;
}
static int std_fd(uint64_t h) {  // a handle's fd for a child's std stream (dup'd; -1: none)
    Obj *o OBJ_HELD = h && h != ~0ull ? obj_get(h, OBJ_ANY) : NULL;
    int pipe_fd(Obj *o);  // kernel32_pipe.c
    if (!o) return -1;
    if (o->kind == OBJ_PIPE) return pipe_fd(o);
    return o->kind == OBJ_FILE && o->fd >= 0 ? dup(o->fd) : -1;
}
static char **env_of(uint64_t block, int wide) {  // the environment block (NULL: ours) as envp
    if (!block) return NULL;
    int n = 0, cap = 64;
    char **e = malloc(sizeof *e * (size_t)cap);
    for (uint64_t p = block;;) {
        char *s;
        size_t len;
        if (wide) {
            if (!rd16(p)) break;
            s = utf8_of((const uint16_t *)(uintptr_t)p);
            len = 0;
            while (rd16(p + 2 * len)) len++;
            p += 2 * (len + 1);
        } else {
            if (!rd8(p)) break;
            s = strdup((const char *)(uintptr_t)p);
            p += strlen(s) + 1;
        }
        if (s[0] == '=') { free(s); continue; }  // Windows' per-drive "=C:=C:\x" entries
        if (n + 2 > cap) e = realloc(e, sizeof *e * (size_t)(cap *= 2));
        e[n++] = s;
    }
    e[n] = NULL;
    return e;
}

// CreateProcessW(application, command line, process security, thread security, inherit handles, flags, environment,
// current directory, STARTUPINFOW *, PROCESS_INFORMATION *)
HOST(kernel32, CreateProcessW) {
    enum { DEBUG_PROCESS = 1, DEBUG_ONLY_THIS_PROCESS = 2, CREATE_SUSPENDED = 4, CREATE_NEW_PROCESS_GROUP = 0x200,
           CREATE_UNICODE_ENVIRONMENT = 0x400, STARTF_USESTDHANDLES = 0x100 };
    uint64_t app = ARG(0), line = ARG(1), env = ARG(6), cwd = ARG(7), si = ARG(8), pi = ARG(9);
    uint32_t flags = (uint32_t)ARG(5);
    if (flags & (DEBUG_PROCESS | DEBUG_ONLY_THIS_PROCESS | CREATE_SUSPENDED)) {
        fprintf(stderr, "unimplemented import kernel32.dll!CreateProcessW(flags %#x: suspended / debugged)\n", flags);
        exit(9);
    }
    if (!app && !line) return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
    int argc = 0;
    uint16_t **wv = line && rd16(line) ? argv_of(c, line, &argc) : NULL;
    char *prog = app ? utf8_of(ARG_WSTR(0)) : argc ? utf8_of(wv[0]) : strdup("");
    char host[4096], own[4096], exe_host[4096], cwd_host[4096];
    const char *base = strrchr(prog, '\\');
    base = base ? base + 1 : prog;
    char **argv = calloc((size_t)argc + 4, sizeof *argv);
    int k = 0;
    uint32_t err = 0;
    int self = 0;
    if (!strcasecmp(base, "cmd.exe") || !strcasecmp(base, "cmd")) {  // cmd.exe /c LINE -> sh -c LINE
        // the text after the /c (or /k) switch, as cmd reads it from the raw command line
        char *raw = line ? utf8_of(ARG_WSTR(1)) : strdup(""), *at = raw, *sw = NULL, *s = raw;
        if (*s == '"') { s++; while (*s && *s != '"') s++; if (*s) s++; }  // past the program name
        else while (*s && *s != ' ' && *s != '\t') s++;
        for (; *s && !sw; s++)
            if (*s == '/' && ((s[1] | 32) == 'c' || (s[1] | 32) == 'k')) sw = s;
        at = sw ? sw + 2 : raw + strlen(raw);
        while (*at == ' ' || *at == '\t') at++;
        // cmd's quotes: "LINE" keeps its quotes only when they are the only two and hold a program's name with a
        // space; otherwise the first quote and the last go
        char *last = strrchr(at, '"');
        if (*at == '"' && last > at) {
            int quotes = 0;
            for (char *q = at; *q; q++) quotes += *q == '"';
            char inner[4096], found[4096];
            snprintf(inner, sizeof inner, "%.*s", (int)(last - at - 1), at + 1);
            if (!(quotes == 2 && strpbrk(inner, " \t") && !strpbrk(inner, "&<>()@^|") && find_program(inner, found, sizeof found)))
                memmove(last, last + 1, strlen(last)), at++;
        }
        argv[k++] = strdup("/bin/sh"), argv[k++] = strdup("-c"), argv[k++] = strdup(at);
        snprintf(host, sizeof host, "/bin/sh");
        free(raw);
    } else if (!find_program(prog, host, sizeof host)) err = ERROR_FILE_NOT_FOUND;
    else {
        char real[4096], exe[4096], me[4096];
        self = exe_win(c, exe, sizeof exe) && host_path(exe, exe_host, sizeof exe_host) && realpath(host, real) &&
               realpath(exe_host, me) && !strcmp(real, me);
        if (self && !own_binary(own, sizeof own)) err = ERROR_FILE_NOT_FOUND;
        else if (!self && is_pe(host)) {
            fprintf(stderr, "[as64mac] CreateProcessW: %s is a Windows program (only as64.exe runs here)\n", host);
            err = ERROR_BAD_EXE_FORMAT;
        }
        argv[k++] = strdup(self ? own : host);
        for (int i = 1; i < argc; i++) argv[k++] = utf8_of(wv[i]);
        if (self) snprintf(host, sizeof host, "%s", own);
    }
    free(wv);
    if (!err && cwd) {
        char w[4096];
        struct stat st;
        if (!utf16_to_utf8(cwd, w, sizeof w) || !host_path(w, cwd_host, sizeof cwd_host) || stat(cwd_host, &st) || !S_ISDIR(st.st_mode))
            err = ERROR_DIRECTORY;
    }
    char **envp = err ? NULL : env_of(env, (flags & CREATE_UNICODE_ENVIRONMENT) != 0);
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t at;
    posix_spawn_file_actions_init(&fa);
    posix_spawnattr_init(&at);
    int dups[3] = {-1, -1, -1};
    if (!err && si && (rd32(si + 60) & STARTF_USESTDHANDLES)) {
        for (int i = 0; i < 3; i++) {
            int fd = dups[i] = std_fd(rd64(si + 80 + 8 * (uint64_t)i));
            if (fd >= 0) fcntl(fd, F_SETFD, FD_CLOEXEC), posix_spawn_file_actions_adddup2(&fa, fd, i);
            else posix_spawn_file_actions_addopen(&fa, i, "/dev/null", i ? O_WRONLY : O_RDONLY, 0);  // no such stream
        }
    } else for (int i = 0; i < 3; i++) posix_spawn_file_actions_addinherit_np(&fa, i);  // ours, as a console's
    if (!err && cwd) posix_spawn_file_actions_addchdir(&fa, cwd_host);
    // the child gets its std streams only (the host's other fds are no handles it could use)
    posix_spawnattr_setflags(&at, POSIX_SPAWN_CLOEXEC_DEFAULT | (flags & CREATE_NEW_PROCESS_GROUP ? POSIX_SPAWN_SETPGROUP : 0));
    if (flags & CREATE_NEW_PROCESS_GROUP) posix_spawnattr_setpgroup(&at, 0);
    pid_t pid = 0;
    if (!err) {
        char **use = envp ? envp : environ;
        if (self) {  // the same game folder, whatever AS64_DIR the caller's environment has
            int n = 0;
            while (use[n]) n++;
            char **e2 = calloc((size_t)n + 2, sizeof *e2);
            int j = 0;
            for (int i = 0; i < n; i++)
                if (strncmp(use[i], "AS64_DIR=", 9)) e2[j++] = use[i];
            // the module's folder as main.c found it (as64.exe may be a link into the AS64 package: not resolved)
            char *dir = strdup(exe_host), *slash = strrchr(dir, '/'), *kv = malloc(strlen(dir) + 16);
            if (slash) *slash = 0;
            sprintf(kv, "AS64_DIR=%s", dir);
            e2[j++] = kv;
            int r = posix_spawn(&pid, host, &fa, &at, argv, e2);
            free(kv), free(dir), free(e2);
            if (r) errno = r, err = ERROR_FILE_NOT_FOUND;
        } else {
            int r = posix_spawn(&pid, host, &fa, &at, argv, use);
            if (r) err = r == EACCES ? ERROR_ACCESS_DENIED : r == ENOEXEC ? ERROR_BAD_EXE_FORMAT : ERROR_FILE_NOT_FOUND;
        }
    }
    for (int i = 0; i < 3; i++) if (dups[i] >= 0) close(dups[i]);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&at);
    if (rt_trace) fprintf(stderr, "[as64mac] CreateProcessW(%s) -> pid %d, error %u\n", host, pid, err);
    for (int i = 0; i < k; i++) free(argv[i]);
    free(argv), free(prog);
    if (envp) { for (char **e = envp; *e; e++) free(*e); free(envp); }
    if (err) return set_last_error(c, err), ret_i32(c, 0);
    char image[4096];
    if (!image_of(c, (uint32_t)pid, image, sizeof image)) win_path(host, image, sizeof image);
    Obj *o;
    uint64_t hp = new_process(c, (uint32_t)pid, image, &o), ht = hp ? obj_dup(o) : 0;
    if (!ht) {  // no handles left: the child runs unwatched
        if (hp) obj_close(hp);
        return set_last_error(c, ERROR_NOT_ENOUGH_MEMORY), ret_i32(c, 0);
    }
    obj_ref(o);  // the waiter's hold
    pthread_t t;
    if (pthread_create(&t, NULL, child_waiter, o)) obj_put(o);
    else pthread_detach(t);
    pthread_mutex_lock(&CL);
    for (int i = 0; i < MAX_CHILDREN; i++)  // remember it (forget the ended ones)
        if (CHILDREN[i] && CHILDREN[i]->signaled) obj_put(CHILDREN[i]), CHILDREN[i] = NULL;
    int kept = 0;
    for (int i = 0; i < MAX_CHILDREN && !kept; i++)
        if (!CHILDREN[i]) obj_ref(o), CHILDREN[i] = o, kept = 1;
    if (!kept) fprintf(stderr, "[as64mac] CreateProcessW: %d children running; OpenProcess won't find pid %d\n", MAX_CHILDREN, (int)pid);
    pthread_mutex_unlock(&CL);
    wr64(pi, hp), wr64(pi + 8, ht), wr32(pi + 16, (uint32_t)pid), wr32(pi + 20, (uint32_t)pid);  // thread id: see header
    set_last_error(c, 0);
    ret_i32(c, 1);
}

// GetExitCodeProcess(process, &code): STILL_ACTIVE while it runs
HOST(kernel32, GetExitCodeProcess) {
    if (ARG(0) == H_CURRENT_PROCESS) return wr32(ARG(1), STILL_ACTIVE), ret_i32(c, 1);
    Obj *o OBJ_HELD = obj_get(ARG(0), OBJ_PROCESS);
    if (!o) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    obj_lock();
    uint32_t code = o->signaled ? o->exit_code : STILL_ACTIVE;
    obj_unlock();
    wr32(ARG(1), code);
    ret_i32(c, 1);
}

// OpenProcess(access, inherit, pid): this process (never signaled), a child made here (its object), or another host
// process (waited for with kqueue).
HOST(kernel32, OpenProcess) {
    uint32_t pid = (uint32_t)ARG(2);
    if (!pid) return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i64(c, 0);  // the idle process, as Windows refuses
    char image[4096];
    if (is_self(pid)) {
        Obj *o;
        if (!image_of(c, pid, image, sizeof image)) image[0] = 0;
        return ret_i64(c, new_process(c, self_pid(), image, &o));
    }
    pthread_mutex_lock(&CL);
    Obj *child = NULL;
    for (int i = 0; i < MAX_CHILDREN && !child; i++)
        if (CHILDREN[i] && CHILDREN[i]->tid == pid) child = CHILDREN[i];
    uint64_t h = child ? obj_dup(child) : 0;
    pthread_mutex_unlock(&CL);
    if (child) return h ? ret_i64(c, h) : (set_last_error(c, ERROR_NOT_ENOUGH_MEMORY), ret_i64(c, 0));
    if (kill((pid_t)pid, 0) && errno == ESRCH) return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i64(c, 0);
    int kq = kqueue();
    struct kevent ev;
    EV_SET(&ev, pid, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, NULL);
    if (kq < 0 || kevent(kq, &ev, 1, NULL, 0, NULL)) {
        int e = errno;
        if (kq >= 0) close(kq);
        return set_last_error(c, e == ESRCH ? ERROR_INVALID_PARAMETER : ERROR_ACCESS_DENIED), ret_i64(c, 0);
    }
    if (!image_of(c, pid, image, sizeof image)) image[0] = 0;  // not ours to read: QueryFullProcessImageNameW refuses
    Obj *o;
    h = new_process(c, pid, image, &o);
    if (!h) return close(kq), ret_i64(c, 0);
    o->data = (void *)(intptr_t)kq;
    obj_ref(o);
    pthread_t t;
    if (pthread_create(&t, NULL, other_waiter, o)) close(kq), obj_put(o);
    else pthread_detach(t);
    set_last_error(c, 0);
    ret_i64(c, h);
}

// QueryFullProcessImageNameW(process, flags (PROCESS_NAME_NATIVE 1), buffer, &size in wchars: in, the room; out, the
// length without the NUL)
HOST(kernel32, QueryFullProcessImageNameW) {
    char image[4096], out[4200];
    if (ARG(0) == H_CURRENT_PROCESS) {
        if (!exe_win(c, image, sizeof image)) return set_last_error(c, ERROR_ACCESS_DENIED), ret_i32(c, 0);
    } else {
        Obj *o OBJ_HELD = obj_get(ARG(0), OBJ_PROCESS);
        if (!o) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
        if (!o->name || !o->name[0]) return set_last_error(c, ERROR_ACCESS_DENIED), ret_i32(c, 0);
        snprintf(image, sizeof image, "%s", o->name);
    }
    // the native form names the volume device; Z: is the one volume here. shortcut: always HarddiskVolume1
    if (ARG(1) & 1) snprintf(out, sizeof out, "\\Device\\HarddiskVolume1%s", image + 2);
    else snprintf(out, sizeof out, "%s", image);
    uint32_t cap = rd32(ARG(3)), n = utf8_to_utf16(out, ARG(2), cap);
    if (n >= cap) return set_last_error(c, ERROR_INSUFFICIENT_BUFFER), ret_i32(c, 0);
    wr32(ARG(3), n);
    ret_i32(c, 1);
}

// ---- the process snapshot (CreateToolhelp32Snapshot TH32CS_SNAPPROCESS) ----
// Its data begins as kernel32_thread.c's thread snapshot does (thread count 0, cursor), so Thread32First on it finds
// no threads, as Windows' process-only snapshot; MAGIC tells Process32First it is one.
#define SNAP_MAGIC 0x434f5250u  // "PROC"
typedef struct { uint32_t pid, ppid, threads; char exe[260]; } PEntry;
typedef struct { uint32_t nthreads, tcursor, magic, n, next; PEntry e[]; } PSnap;
uint64_t process_snapshot(CPU *c) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0};
    size_t len = 0;
    struct kinfo_proc *kp = NULL;
    for (int tries = 0; tries < 8; tries++) {  // the list may grow between the two calls
        if (sysctl(mib, 4, NULL, &len, NULL, 0)) break;
        len += len / 8 + sizeof *kp * 16;
        kp = realloc(kp, len);
        if (!sysctl(mib, 4, kp, &len, NULL, 0)) break;
        if (errno != ENOMEM) { len = 0; break; }
    }
    size_t np = kp ? len / sizeof *kp : 0;
    PSnap *s = calloc(1, sizeof *s + sizeof(PEntry) * (np + 1));
    s->magic = SNAP_MAGIC;
    char own[4096], exe[4096];
    int have_own = own_binary(own, sizeof own);
    const char *exe_name = exe_win(c, exe, sizeof exe) && strrchr(exe, '\\') ? strrchr(exe, '\\') + 1 : "as64.exe";
    for (size_t i = 0; i < np; i++) {
        uint32_t pid = (uint32_t)kp[i].kp_proc.p_pid, ppid = (uint32_t)kp[i].kp_eproc.e_ppid;
        PEntry *e = &s->e[s->n++];
        char path[PROC_PIDPATHINFO_MAXSIZE], real[4096];
        int ours = pid == (uint32_t)getpid() || (have_own && proc_pidpath((int)pid, path, sizeof path) > 0 &&
                                                 realpath(path, real) && !strcmp(real, own));
        e->pid = pid == (uint32_t)getpid() ? self_pid() : pid;
        e->ppid = ppid == (uint32_t)getpid() ? self_pid() : ppid;
        struct proc_taskinfo ti;
        e->threads = proc_pidinfo((int)pid, PROC_PIDTASKINFO, 0, &ti, sizeof ti) == sizeof ti ? (uint32_t)ti.pti_threadnum : 1;
        if (ours) snprintf(e->exe, sizeof e->exe, "%s", exe_name);
        else if (proc_pidpath((int)pid, path, sizeof path) > 0) snprintf(e->exe, sizeof e->exe, "%s", strrchr(path, '/') ? strrchr(path, '/') + 1 : path);
        else snprintf(e->exe, sizeof e->exe, "%s", kp[i].kp_proc.p_comm);  // another user's: its short name
    }
    free(kp);
    Obj *o;
    uint64_t h = obj_new(OBJ_SNAPSHOT, &o);
    if (!h) return free(s), set_last_error(c, ERROR_NOT_ENOUGH_MEMORY), ~0ull;
    o->data = s;
    set_last_error(c, 0);
    return h;
}
// Process32FirstW / Process32NextW(snapshot, PROCESSENTRY32W: dwSize @0, cntUsage @4, th32ProcessID @8,
// th32DefaultHeapID @16, th32ModuleID @24, cntThreads @28, th32ParentProcessID @32, pcPriClassBase @36, dwFlags @40,
// szExeFile[260] @44; 568 bytes)
static void process_entry(CPU *c, uint64_t sp, int first) {
    Obj *o OBJ_HELD = obj_get(ARG(0), OBJ_SNAPSHOT);
    uint64_t e = ARG(1);
    if (!o) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    if (rd32(e) < 568) return set_last_error(c, ERROR_BAD_LENGTH), ret_i32(c, 0);
    PSnap *s = o->data;
    if (s->magic != SNAP_MAGIC) return set_last_error(c, ERROR_NO_MORE_FILES), ret_i32(c, 0);  // a thread snapshot
    if (first) s->next = 0;
    if (s->next >= s->n) return set_last_error(c, ERROR_NO_MORE_FILES), ret_i32(c, 0);
    PEntry *p = &s->e[s->next++];
    wr32(e + 4, 0), wr32(e + 8, p->pid), wr64(e + 16, 0), wr32(e + 24, 0), wr32(e + 28, p->threads);
    wr32(e + 32, p->ppid), wr32(e + 36, 8), wr32(e + 40, 0);  // base priority 8: normal
    memset((void *)(uintptr_t)(e + 44), 0, 520);
    utf8_to_utf16(p->exe, e + 44, 260);
    ret_i32(c, 1);
}
HOST(kernel32, Process32FirstW) { process_entry(c, sp, 1); }
HOST(kernel32, Process32NextW) { process_entry(c, sp, 0); }

// For kernel32_proc.c TerminateProcess on another process's handle: kills it; its exit code becomes `code`
// (Windows' TerminateProcess(h, code)). 1 if h is such a handle.
int process_terminate(uint64_t h, uint32_t code) {
    Obj *o OBJ_HELD = obj_get(h, OBJ_PROCESS);
    if (!o || is_self((uint32_t)o->tid)) return 0;
    obj_lock();
    int done = o->signaled, was = o->terminate;
    if (!done) o->terminate = 1, o->exit_code = code;  // the waiter keeps this code
    obj_unlock();
    if (!done && kill((pid_t)o->tid, SIGKILL) && errno != ESRCH) {
        obj_lock(), o->terminate = was, obj_unlock();
        return 0;
    }
    return 1;
}
