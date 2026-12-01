// KERNEL32 (x64) pipes: anonymous pipes (CreatePipe, the CRT's _popen) and named pipes (CreateNamedPipeW,
// ConnectNamedPipe, DisconnectNamedPipe, CancelIoEx, the client's CreateFileW of \\.\pipe\x) with ReadFile / WriteFile /
// GetOverlappedResult's overlapped I/O. AS64's ControlPipe (gem/core/ControlPipe.cpp, `-control`) serves JSON lines on
// \\.\pipe\as64.N this way.
//
// A named pipe is a Unix domain socket: \\.\pipe\NAME listens at $TMPDIR/as64mac.pipe.NAME (a name too long for a socket
// path: as64mac.pipe.<hash>), so a macOS tool talks to the game with e.g. `nc -U "$TMPDIR/as64mac.pipe.as64.0"`. The
// instances of a name share the listening socket; ConnectNamedPipe accepts one client into its instance. Byte mode only.
// Overlapped I/O: an operation that can't finish at once is pending; one host thread (the poller) finishes it when its
// socket is ready, writes OVERLAPPED.Internal (NTSTATUS) / InternalHigh (bytes) and sets its event, as Windows does.
// The pipe table holds a reference to each pipe object; when it holds the last one (every handle closed), the poller
// cancels what is pending and closes the sockets (Windows does that at CloseHandle).
// shortcut: the pipe is always the user's alone (the socket lives in the user's private temp folder), whatever the
//   security descriptor says; ControlPipe asks for exactly that. Upgrade if a caller grants others access.
// shortcut: PIPE_TYPE_MESSAGE / PIPE_READMODE_MESSAGE and PIPE_NOWAIT stop with "unimplemented" (no caller).
// shortcut: a client connects to the listening socket even while no instance waits in ConnectNamedPipe (it waits in
//   the backlog; Windows refuses it with ERROR_PIPE_BUSY); another process can't add instances to a name this process
//   owns (ERROR_ACCESS_DENIED); DisconnectNamedPipe leaves data the client hasn't read yet readable to it (Windows drops
//   it); FlushFileBuffers doesn't wait for the client to read. A name whose last instance closed leaves its socket file
//   behind until the name is made again (it is found stale and replaced).
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "hle.h"
#include "host.h"
#include "kernel32_obj.h"

enum { ERROR_FILE_NOT_FOUND = 2, ERROR_ACCESS_DENIED = 5, ERROR_INVALID_HANDLE = 6, ERROR_NOT_ENOUGH_MEMORY = 8,
       ERROR_INVALID_PARAMETER = 87, ERROR_BROKEN_PIPE = 109, ERROR_INVALID_NAME = 123, ERROR_PIPE_BUSY = 231,
       ERROR_NO_DATA = 232, ERROR_PIPE_NOT_CONNECTED = 233, ERROR_PIPE_CONNECTED = 535, ERROR_PIPE_LISTENING = 536,
       ERROR_OPERATION_ABORTED = 995, ERROR_IO_INCOMPLETE = 996, ERROR_IO_PENDING = 997, ERROR_NOT_FOUND = 1168 };
enum { FILE_FLAG_OVERLAPPED = 0x40000000, FILE_FLAG_FIRST_PIPE_INSTANCE = 0x80000, PIPE_ACCESS_INBOUND = 1,
       PIPE_ACCESS_OUTBOUND = 2, PIPE_NOWAIT = 1, PIPE_READMODE_MESSAGE = 2, PIPE_TYPE_MESSAGE = 4 };
// NTSTATUS in OVERLAPPED.Internal
#define ST_SUCCESS 0u
#define ST_PENDING 0x103u
#define ST_CANCELLED 0xC0000120u
#define ST_PIPE_BROKEN 0xC000014Bu
#define ST_PIPE_DISCONNECTED 0xC00000B0u
#define ST_PIPE_CLOSING 0xC00000B1u
#define ST_PIPE_LISTENING 0xC00000B3u
#define ST_PIPE_CONNECTED 0xC00000B2u  // never stored: ConnectNamedPipe reports it without completing

// The Win32 error of an operation's NTSTATUS (GetOverlappedResult)
uint32_t pipe_status_error(uint32_t st) {
    switch (st) {
    case ST_CANCELLED: return ERROR_OPERATION_ABORTED;
    case ST_PIPE_BROKEN: return ERROR_BROKEN_PIPE;
    case ST_PIPE_DISCONNECTED: return ERROR_PIPE_NOT_CONNECTED;
    case ST_PIPE_CLOSING: return ERROR_NO_DATA;
    case ST_PIPE_LISTENING: return ERROR_PIPE_LISTENING;
    default: return st;  // the Win32 errors themselves (anonymous pipes' sync completions never fail here)
    }
}

// ---- anonymous pipes: CreatePipe(&read, &write, security, size) -> two file handles on a host pipe ----
// shortcut: the size is a hint on Windows too; the host pipe's own buffer (16-64 KB) is used.
HOST(kernel32, CreatePipe) {
    int fd[2];
    if (pipe(fd)) return set_last_error(c, ERROR_NOT_ENOUGH_MEMORY), ret_i32(c, 0);
    fcntl(fd[0], F_SETFD, FD_CLOEXEC), fcntl(fd[1], F_SETFD, FD_CLOEXEC);
    fcntl(fd[1], F_SETNOSIGPIPE, 1);  // writing after the reader is gone: ERROR_NO_DATA, not SIGPIPE
    Obj *r, *w;
    uint64_t hr = obj_new(OBJ_FILE, &r), hw = hr ? obj_new(OBJ_FILE, &w) : 0;
    if (!hw) {
        close(fd[0]), close(fd[1]);
        if (hr) obj_close(hr);
        return set_last_error(c, ERROR_NOT_ENOUGH_MEMORY), ret_i32(c, 0);
    }
    r->fd = fd[0], w->fd = fd[1];
    wr64(ARG(0), hr), wr64(ARG(1), hw);
    ret_i32(c, 1);
}

// ---- named pipes ----
typedef struct Name {
    char *name, path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    int instances, max;
    struct Name *next;
} Name;
typedef struct Op {
    uint64_t ov, buf;  // the caller's OVERLAPPED; buffer
    uint32_t len, done;
    int on;
} Op;
enum { P_LISTENING, P_CONNECTED, P_BROKEN, P_DISCONNECTED };  // BROKEN: the other end closed, not yet disconnected
typedef struct Pipe {
    Obj *o;
    Name *n;           // server end; NULL for a client end
    int lfd, fd;       // listening socket (server), connected socket (-1: none)
    int state, overlapped;
    uint32_t access;   // PIPE_ACCESS_INBOUND (server reads) / OUTBOUND (server writes) bits, as the server sees them
    Op rd, wr, cn;
    struct Pipe *next;
} Pipe;
static pthread_mutex_t PL = PTHREAD_MUTEX_INITIALIZER;  // PL, then the object lock (obj_lock), never the other way
static Pipe *PIPES;
static Name *NAMES;
static int WAKE[2] = {-1, -1};

void io_count(int write, uint64_t n);  // kernel32_file.c, for GetProcessIoCounters
static void complete(Op *op, uint32_t st) {  // PL held
    op->on = 0;
    wr64(op->ov, st), wr64(op->ov + 8, op->done);
    Obj *e OBJ_HELD = rd64(op->ov + 24) & ~1ull ? obj_get(rd64(op->ov + 24) & ~1ull, OBJ_EVENT) : NULL;
    if (e) obj_lock(), e->signaled = 1, obj_unlock();
    obj_signal();  // also wakes GetOverlappedResult's wait without an event
}
static void cancel_all(Pipe *p, uint32_t st) {  // PL held
    if (p->rd.on) complete(&p->rd, st);
    if (p->wr.on) complete(&p->wr, st);
    if (p->cn.on) complete(&p->cn, st);
}
static void drop_connection(Pipe *p, int state) {  // PL held
    if (p->fd >= 0) close(p->fd);
    p->fd = -1, p->state = state;
}
// Each try_* moves its operation on as far as it can without blocking; 1 if it completed
static int try_read(Pipe *p) {
    Op *op = &p->rd;
    if (p->fd < 0) {
        complete(op, p->state == P_LISTENING ? ST_PIPE_LISTENING : p->state == P_BROKEN ? ST_PIPE_BROKEN : ST_PIPE_DISCONNECTED);
        return 1;
    }
    ssize_t n = recv(p->fd, (void *)(uintptr_t)op->buf, op->len, MSG_DONTWAIT);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
    if (n <= 0 && op->len) {  // the other end closed (or reset)
        p->state = P_BROKEN;
        complete(op, ST_PIPE_BROKEN);
        return 1;
    }
    op->done = n > 0 ? (uint32_t)n : 0;
    io_count(0, op->done);
    complete(op, ST_SUCCESS);
    return 1;
}
static int try_write(Pipe *p) {
    Op *op = &p->wr;
    if (p->fd < 0) {
        complete(op, p->state == P_LISTENING ? ST_PIPE_LISTENING : p->state == P_BROKEN ? ST_PIPE_CLOSING : ST_PIPE_DISCONNECTED);
        return 1;
    }
    while (op->done < op->len) {
        ssize_t n = send(p->fd, (const void *)(uintptr_t)(op->buf + op->done), op->len - op->done, MSG_DONTWAIT);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == ENOBUFS)) return 0;
        if (n < 0) {  // EPIPE: the other end closed
            p->state = P_BROKEN;
            complete(op, ST_PIPE_CLOSING);
            return 1;
        }
        op->done += (uint32_t)n;
    }
    io_count(1, op->done);
    complete(op, ST_SUCCESS);
    return 1;
}
// Connected sockets are O_NONBLOCK: macOS blocks a MSG_DONTWAIT send bigger than the free buffer space.
// shortcut: so a named pipe end given to a child as a std handle is non-blocking for it too (no caller does that).
static void set_socket(int fd, uint32_t out, uint32_t in) {
    int one = 1;
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);  // Windows has no SIGPIPE: ERROR_NO_DATA instead
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (out) setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &out, sizeof out);
    if (in) setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &in, sizeof in);
}
static int accept_one(Pipe *p) {  // 1 if a client was taken into p
    for (;;) {
        int fd = accept(p->lfd, NULL, NULL);
        if (fd < 0 && (errno == EINTR || errno == ECONNABORTED)) continue;
        if (fd < 0) return 0;
        set_socket(fd, 0, 0);
        p->fd = fd, p->state = P_CONNECTED;
        return 1;
    }
}
static int try_connect(Pipe *p) {
    if (!accept_one(p)) return 0;
    complete(&p->cn, ST_SUCCESS);
    return 1;
}

// The poller: finishes pending operations, and closes pipes whose handles are all closed
static void *poller(void *arg) {
    (void)arg;
    for (;;) {
        struct pollfd fds[256];
        Pipe *of[256];
        int n = 1, any = 0;
        fds[0] = (struct pollfd){WAKE[0], POLLIN, 0};
        pthread_mutex_lock(&PL);
        for (Pipe **pp = &PIPES; *pp;) {
            Pipe *p = *pp;
            obj_lock();
            int orphan = p->o->refs == 1;  // the table's reference alone: every handle is closed
            obj_unlock();
            if (orphan) {
                cancel_all(p, ST_CANCELLED);
                drop_connection(p, P_DISCONNECTED);
                if (p->lfd >= 0) close(p->lfd);
                if (p->n && !--p->n->instances) {  // the name's last instance: the name goes
                    unlink(p->n->path);
                    for (Name **np = &NAMES; *np; np = &(*np)->next)
                        if (*np == p->n) { *np = p->n->next; break; }
                    free(p->n->name), free(p->n);
                }
                *pp = p->next;
                obj_put(p->o);
                free(p);
                continue;
            }
            any = 1;
            short ev = 0;
            int fd = p->fd;
            if (p->rd.on && fd >= 0) ev |= POLLIN;
            if (p->wr.on && fd >= 0) ev |= POLLOUT;
            if (p->cn.on) fd = p->lfd, ev = POLLIN;
            if (ev && n < 256) of[n] = p, fds[n++] = (struct pollfd){fd, ev, 0};
            pp = &p->next;
        }
        pthread_mutex_unlock(&PL);
        // 100 ms: how soon a pipe whose handles were closed lets its client see the end
        poll(fds, (nfds_t)n, any ? 100 : -1);
        if (fds[0].revents) { char b[64]; while (read(WAKE[0], b, sizeof b) == (ssize_t)sizeof b) {} }
        pthread_mutex_lock(&PL);
        for (int i = 1; i < n; i++) {
            if (!fds[i].revents) continue;
            Pipe *p = of[i];  // only this thread frees pipes: still there
            if (p->cn.on) try_connect(p);
            if (p->rd.on) try_read(p);
            if (p->wr.on) try_write(p);
        }
        pthread_mutex_unlock(&PL);
    }
    return NULL;
}
static void wake(void) { if (WAKE[1] >= 0) (void)!write(WAKE[1], "", 1); }
static int start_poller(void) {  // PL held
    if (WAKE[0] >= 0) return 1;
    if (pipe(WAKE)) return WAKE[0] = WAKE[1] = -1, 0;
    fcntl(WAKE[0], F_SETFL, O_NONBLOCK), fcntl(WAKE[1], F_SETFL, O_NONBLOCK);
    fcntl(WAKE[0], F_SETFD, FD_CLOEXEC), fcntl(WAKE[1], F_SETFD, FD_CLOEXEC);
    pthread_t t;
    if (pthread_create(&t, NULL, poller, NULL)) { close(WAKE[0]), close(WAKE[1]), WAKE[0] = WAKE[1] = -1; return 0; }
    pthread_detach(t);
    return 1;
}
static uint64_t add_pipe(CPU *c, Pipe *p) {  // PL held; p's handle, or 0 (p freed, error set)
    Obj *o;
    uint64_t h = start_poller() ? obj_new(OBJ_PIPE, &o) : 0;
    if (!h) { free(p); set_last_error(c, ERROR_NOT_ENOUGH_MEMORY); return 0; }
    obj_ref(o);  // the table's reference
    o->data = p, p->o = o, p->next = PIPES, PIPES = p;
    return h;
}

// \\.\pipe\NAME (UTF-16) -> NAME's socket path; 0 if it isn't a local pipe name
static int pipe_path(uint64_t wname, char *name, size_t nn, char *path, size_t np) {
    char full[1024];
    if (!wname || !utf16_to_utf8(wname, full, sizeof full)) return 0;
    if (strncasecmp(full, "\\\\.\\pipe\\", 9) || !full[9]) return 0;
    snprintf(name, nn, "%s", full + 9);
    for (char *s = name; *s; s++) *s = (char)tolower((unsigned char)*s);  // pipe names are case-insensitive
    const char *tmp = getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp/";
    char safe[1024];
    size_t j = 0;
    for (const char *s = name; *s && j < sizeof safe - 1; s++) safe[j++] = *s == '/' || *s == '\\' ? '_' : *s;
    safe[j] = 0;
    int k = snprintf(path, np, "%s%sas64mac.pipe.%s", tmp, tmp[strlen(tmp) - 1] == '/' ? "" : "/", safe);
    if (k < 0 || (size_t)k >= np) {  // too long for a socket path: a hash of the name
        uint64_t h = 1469598103934665603ull;
        for (const char *s = name; *s; s++) h = (h ^ (uint8_t)*s) * 1099511628211ull;
        k = snprintf(path, np, "%s%sas64mac.pipe.%016llx", tmp, tmp[strlen(tmp) - 1] == '/' ? "" : "/", (unsigned long long)h);
        if (k < 0 || (size_t)k >= np) return 0;
    }
    return 1;
}
static int connect_to(const char *path) {  // a connected client socket, or -1 (errno)
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    if (connect(fd, (struct sockaddr *)&a, sizeof a)) { int e = errno; close(fd); errno = e; return -1; }
    return fd;
}

// CreateNamedPipeW(name, open mode, pipe mode, max instances, out buffer, in buffer, default timeout, security)
HOST(kernel32, CreateNamedPipeW) {
    uint32_t open_mode = (uint32_t)ARG(1), mode = (uint32_t)ARG(2), max = (uint32_t)ARG(3);
    char name[1024], path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    if (!pipe_path(ARG(0), name, sizeof name, path, sizeof path)) return set_last_error(c, ERROR_INVALID_NAME), ret_i64(c, ~0ull);
    if (mode & (PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_NOWAIT)) {
        fprintf(stderr, "unimplemented import kernel32.dll!CreateNamedPipeW(pipe mode %#x: message mode / PIPE_NOWAIT)\n", mode);
        exit(9);
    }
    if (!(open_mode & 3) || !max || max > 255) return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i64(c, ~0ull);
    pthread_mutex_lock(&PL);
    Name *n = NAMES;
    while (n && strcmp(n->name, name)) n = n->next;
    uint32_t err = 0;
    int lfd = -1;
    if (n) {
        if (open_mode & FILE_FLAG_FIRST_PIPE_INSTANCE) err = ERROR_ACCESS_DENIED;
        else if (n->instances >= n->max) err = ERROR_PIPE_BUSY;
        else {  // a later instance shares the listening socket
            for (Pipe *p = PIPES; p && lfd < 0; p = p->next)
                if (p->n == n) lfd = dup(p->lfd);
            if (lfd < 0) err = ERROR_NOT_ENOUGH_MEMORY;
        }
    } else {
        struct sockaddr_un a = {.sun_family = AF_UNIX};
        snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
        lfd = socket(AF_UNIX, SOCK_STREAM, 0);
        int ok = lfd >= 0 && !bind(lfd, (struct sockaddr *)&a, sizeof a);
        if (!ok && lfd >= 0 && errno == EADDRINUSE) {
            int other = connect_to(path);
            if (other >= 0) close(other), err = ERROR_ACCESS_DENIED;  // another process serves this name
            else unlink(path), ok = !bind(lfd, (struct sockaddr *)&a, sizeof a);  // a dead one's socket file
        }
        if (ok) chmod(path, 0600), ok = !listen(lfd, SOMAXCONN);
        if (!ok && !err) err = errno == EACCES ? ERROR_ACCESS_DENIED : ERROR_INVALID_NAME;
        if (!ok && lfd >= 0) close(lfd), lfd = -1;
        if (ok) {
            fcntl(lfd, F_SETFL, O_NONBLOCK), fcntl(lfd, F_SETFD, FD_CLOEXEC);
            n = calloc(1, sizeof *n);
            n->name = strdup(name), n->max = (int)max, n->next = NAMES, NAMES = n;
            snprintf(n->path, sizeof n->path, "%s", path);
        }
    }
    if (err) {
        pthread_mutex_unlock(&PL);
        if (lfd >= 0) close(lfd);
        return set_last_error(c, err), ret_i64(c, ~0ull);
    }
    Pipe *p = calloc(1, sizeof *p);
    p->n = n, p->lfd = lfd, p->fd = -1, p->state = P_LISTENING;
    p->overlapped = (open_mode & FILE_FLAG_OVERLAPPED) != 0, p->access = open_mode & 3;
    n->instances++;
    uint64_t h = add_pipe(c, p);
    if (!h) {
        close(lfd);
        n->instances--;  // the name itself stays (its socket is bound): a later CreateNamedPipeW reuses it
    }
    pthread_mutex_unlock(&PL);
    if (h) set_last_error(c, 0);
    ret_i64(c, h ? h : ~0ull);
}

// The client end: CreateFileW of \\.\pipe\NAME (kernel32_file.c hands those here); ~0 with the error set
uint64_t pipe_open_client(CPU *c, uint64_t wname, uint32_t access, uint32_t flags) {
    enum { GENERIC_READ = 0x80000000u, GENERIC_WRITE = 0x40000000u, GENERIC_ALL = 0x10000000u };
    char name[1024], path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    if (!pipe_path(wname, name, sizeof name, path, sizeof path)) return set_last_error(c, ERROR_INVALID_NAME), ~0ull;
    int fd = connect_to(path);
    if (fd < 0) return set_last_error(c, ERROR_FILE_NOT_FOUND), ~0ull;
    set_socket(fd, 0, 0);
    Pipe *p = calloc(1, sizeof *p);
    p->lfd = -1, p->fd = fd, p->state = P_CONNECTED, p->overlapped = (flags & FILE_FLAG_OVERLAPPED) != 0;
    // as the server sees it: reading from the client is "inbound"
    p->access = (access & (GENERIC_WRITE | GENERIC_ALL | 2) ? PIPE_ACCESS_INBOUND : 0) |
                (access & (GENERIC_READ | GENERIC_ALL | 1) ? PIPE_ACCESS_OUTBOUND : 0);
    pthread_mutex_lock(&PL);
    uint64_t h = add_pipe(c, p);
    pthread_mutex_unlock(&PL);
    if (!h) return close(fd), ~0ull;
    set_last_error(c, 0);
    return h;
}

// An operation on pipe p (held by the caller): runs it; an overlapped handle with an OVERLAPPED returns at once
// (pending: FALSE + ERROR_IO_PENDING), else it waits. Returns the BOOL; *bytes when completed.
enum { OP_READ, OP_WRITE, OP_CONNECT };
static int pipe_op(CPU *c, Pipe *p, int kind, uint64_t buf, uint32_t len, uint64_t bytes, uint64_t ov) {
    uint64_t local[4] = {0}, tmp_event = 0;
    int wait = !p->overlapped || !ov;
    if (wait) {  // a synchronous call: our own OVERLAPPED and event
        Obj *e;
        tmp_event = obj_new(OBJ_EVENT, &e);
        if (!tmp_event) return set_last_error(c, ERROR_NOT_ENOUGH_MEMORY), 0;
        e->manual = 1;
        local[3] = tmp_event;
    }
    uint64_t use = wait ? (uint64_t)(uintptr_t)local : ov;
    if (bytes) wr32(bytes, 0);
    pthread_mutex_lock(&PL);
    Op *op = kind == OP_READ ? &p->rd : kind == OP_WRITE ? &p->wr : &p->cn;
    uint32_t err = 0;
    if (op->on) err = ERROR_INVALID_PARAMETER;  // shortcut: one pending operation of each kind per handle (ControlPipe's use)
    else if (kind == OP_READ && !(p->access & PIPE_ACCESS_INBOUND)) err = ERROR_ACCESS_DENIED;
    else if (kind == OP_WRITE && !(p->access & PIPE_ACCESS_OUTBOUND)) err = ERROR_ACCESS_DENIED;
    else if (kind == OP_CONNECT && !p->n) err = ERROR_INVALID_HANDLE;  // a client end
    else if (kind == OP_CONNECT && p->state == P_CONNECTED) err = ERROR_PIPE_CONNECTED;
    else if (kind == OP_CONNECT && p->state == P_BROKEN) err = ERROR_NO_DATA;  // the client came and went: disconnect first
    else if (kind == OP_CONNECT && accept_one(p)) err = ERROR_PIPE_CONNECTED;  // a client was already waiting
    if (err) {
        pthread_mutex_unlock(&PL);
        if (tmp_event) obj_close(tmp_event);
        if (err == ERROR_PIPE_CONNECTED && kind == OP_CONNECT && wait) return set_last_error(c, 0), 1;  // a blocking call: connected
        return set_last_error(c, err), 0;
    }
    *op = (Op){use, buf, len, 0, 1};
    wr64(use, ST_PENDING), wr64(use + 8, 0);
    Obj *ev OBJ_HELD = rd64(use + 24) & ~1ull ? obj_get(rd64(use + 24) & ~1ull, OBJ_EVENT) : NULL;
    if (ev) obj_lock(), ev->signaled = 0, obj_unlock();  // as Windows resets the event when the operation starts
    int done = kind == OP_READ ? try_read(p) : kind == OP_WRITE ? try_write(p) : 0;
    if (!done) wake();  // the poller now watches it
    pthread_mutex_unlock(&PL);
    if (!done && !wait) return set_last_error(c, ERROR_IO_PENDING), 0;
    if (!done) {
        uint64_t h = tmp_event;
        while (rd32(use) == ST_PENDING) obj_wait(c, 1, &h, 0, 0xffffffffu);
    }
    if (tmp_event) obj_close(tmp_event);
    uint32_t st = rd32(use), n = (uint32_t)rd64(use + 8);
    if (wait && ov) {  // a synchronous handle given an OVERLAPPED: report there too
        wr64(ov, st), wr64(ov + 8, n);
        Obj *e OBJ_HELD = rd64(ov + 24) & ~1ull ? obj_get(rd64(ov + 24) & ~1ull, OBJ_EVENT) : NULL;
        if (e) obj_lock(), e->signaled = 1, obj_unlock(), obj_signal();
    }
    if (bytes) wr32(bytes, n);
    if (st) return set_last_error(c, pipe_status_error(st)), 0;
    set_last_error(c, 0);
    return 1;
}
// ReadFile / WriteFile on a pipe handle (kernel32_file.c): (handle, buffer, bytes, &done, overlapped)
int pipe_rw(CPU *c, Obj *o, int write, uint64_t buf, uint32_t len, uint64_t bytes, uint64_t ov) {
    return pipe_op(c, o->data, write ? OP_WRITE : OP_READ, buf, len, bytes, ov);
}

// ConnectNamedPipe(pipe, overlapped)
HOST(kernel32, ConnectNamedPipe) {
    Obj *o OBJ_HELD = obj_get(ARG(0), OBJ_PIPE);
    if (!o) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    ret_i32(c, (uint32_t)pipe_op(c, o->data, OP_CONNECT, 0, 0, 0, ARG(1)));
}
// DisconnectNamedPipe(pipe): the client is cut off; the server's pending reads and writes fail
// (ERROR_PIPE_NOT_CONNECTED); the instance may be connected again.
HOST(kernel32, DisconnectNamedPipe) {
    Obj *o OBJ_HELD = obj_get(ARG(0), OBJ_PIPE);
    Pipe *p = o ? o->data : NULL;
    if (!p || !p->n) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    pthread_mutex_lock(&PL);
    if (p->fd >= 0) shutdown(p->fd, SHUT_RDWR);
    drop_connection(p, P_DISCONNECTED);
    if (p->rd.on) complete(&p->rd, ST_PIPE_DISCONNECTED);
    if (p->wr.on) complete(&p->wr, ST_PIPE_DISCONNECTED);
    if (p->cn.on) complete(&p->cn, ST_PIPE_DISCONNECTED);
    pthread_mutex_unlock(&PL);
    wake();
    ret_i32(c, 1);
}
// CancelIoEx(handle, overlapped or NULL: all of the handle's): the operations complete with ERROR_OPERATION_ABORTED.
// A file or anonymous pipe has nothing pending (its I/O completes synchronously).
HOST(kernel32, CancelIoEx) {
    Obj *o OBJ_HELD = obj_get(ARG(0), OBJ_ANY);
    if (!o) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    int n = 0;
    if (o->kind == OBJ_PIPE) {
        Pipe *p = o->data;
        uint64_t ov = ARG(1);
        pthread_mutex_lock(&PL);
        Op *ops[3] = {&p->rd, &p->wr, &p->cn};
        for (int i = 0; i < 3; i++)
            if (ops[i]->on && (!ov || ops[i]->ov == ov)) complete(ops[i], ST_CANCELLED), n++;
        pthread_mutex_unlock(&PL);
    }
    if (!n) return set_last_error(c, ERROR_NOT_FOUND), ret_i32(c, 0);
    ret_i32(c, 1);
}
// GetOverlappedResult(handle, overlapped, &bytes, wait) for any handle: STATUS_PENDING -> ERROR_IO_INCOMPLETE, or
// waits for the event (no event: for the operation itself).
HOST(kernel32, GetOverlappedResult) {
    uint64_t ov = ARG(1), ev = rd64(ov + 24) & ~1ull;
    if (rd32(ov) == ST_PENDING) {
        if (!ARG(3)) return set_last_error(c, ERROR_IO_INCOMPLETE), ret_i32(c, 0);
        // no event: completions broadcast obj_signal, so a 1 ms wait on an event never set wakes on them too
        uint64_t idle = ev ? 0 : obj_new(OBJ_EVENT, NULL);
        if (!ev && !idle) return set_last_error(c, ERROR_NOT_ENOUGH_MEMORY), ret_i32(c, 0);
        while (rd32(ov) == ST_PENDING) {
            if (ev) obj_wait(c, 1, &ev, 0, 0xffffffffu);
            else obj_wait(c, 1, &idle, 0, 1);
        }
        if (idle) obj_close(idle);
    }
    uint32_t st = rd32(ov);
    if (ARG(2)) wr32(ARG(2), (uint32_t)rd64(ov + 8));
    if (st) return set_last_error(c, pipe_status_error(st)), ret_i32(c, 0);
    ret_i32(c, 1);
}
// For CreateProcessW's std handles (kernel32_spawn.c): a pipe end's connected socket, -1 if none
int pipe_fd(Obj *o) {
    Pipe *p = o->data;
    pthread_mutex_lock(&PL);
    int fd = p->fd >= 0 ? dup(p->fd) : -1;
    pthread_mutex_unlock(&PL);
    return fd;
}
