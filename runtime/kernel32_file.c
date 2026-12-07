// KERNEL32 files and the file system, implemented natively (x64, adapted from ~/mow4mac/runtime/kernel32_file.c and
// kernel32_mow.c). Paths are Windows paths on drive Z: (hle.h host_path); the host file system is case-insensitive
// (APFS default), as the game expects. File handles are kernel objects (kernel32_obj.h, OBJ_FILE with a host fd).
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/attr.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>
#include <wctype.h>
#include <xlocale.h>

#include "hle.h"
#include "host.h"
#include "kernel32_obj.h"
#include "proc.h"

#define INVALID_HANDLE 0xffffffffffffffffull
enum { INVALID_ATTRIBUTES = 0xffffffffu, INVALID_SET_FILE_POINTER = 0xffffffffu };
enum { FILE_ATTRIBUTE_READONLY = 0x1, FILE_ATTRIBUTE_DIRECTORY = 0x10, FILE_ATTRIBUTE_ARCHIVE = 0x20 };
enum {
    ERROR_FILE_NOT_FOUND = 2, ERROR_PATH_NOT_FOUND = 3, ERROR_ACCESS_DENIED = 5, ERROR_INVALID_HANDLE = 6,
    ERROR_NOT_ENOUGH_MEMORY = 8, ERROR_NO_MORE_FILES = 18, ERROR_WRITE_FAULT = 29, ERROR_SHARING_VIOLATION = 32,
    ERROR_HANDLE_DISK_FULL = 39,
    ERROR_FILE_EXISTS = 80, ERROR_INVALID_PARAMETER = 87, ERROR_DISK_FULL = 112, ERROR_INVALID_NAME = 123,
    ERROR_NEGATIVE_SEEK = 131, ERROR_DIR_NOT_EMPTY = 145, ERROR_ALREADY_EXISTS = 183, ERROR_FILENAME_EXCED_RANGE = 206,
    ERROR_DIRECTORY = 267,
};
enum { FILETIME_UNIX_EPOCH_SECS = 11644473600u };

// errno after a failed call on `host` -> Windows error. ENOENT is FILE_NOT_FOUND when the parent directory exists,
// PATH_NOT_FOUND when it doesn't (as Windows tells them apart).
static uint32_t path_error(const char *host, int e) {
    switch (e) {
    case ENOENT: {
        char parent[PATH_MAX];
        snprintf(parent, sizeof parent, "%s", host);
        char *s = strrchr(parent, '/');
        if (!s) return ERROR_FILE_NOT_FOUND;
        if (s == parent) s[1] = 0; else *s = 0;
        struct stat st;
        return !stat(parent, &st) && S_ISDIR(st.st_mode) ? ERROR_FILE_NOT_FOUND : ERROR_PATH_NOT_FOUND;
    }
    case ENOTDIR: return ERROR_PATH_NOT_FOUND;
    case ENAMETOOLONG: return ERROR_FILENAME_EXCED_RANGE;
    case EEXIST: return ERROR_ALREADY_EXISTS;
    case ENOTEMPTY: return ERROR_DIR_NOT_EMPTY;
    case ENOSPC: return ERROR_DISK_FULL;
    case EINVAL: return ERROR_INVALID_NAME;
    case EISDIR: case EACCES: case EPERM: default: return ERROR_ACCESS_DENIED;
    }
}
static uint32_t io_error(int e) {  // errno after read/write/lseek on an open fd; EPIPE: the pipe's reader is gone
    return e == EPIPE ? 232 /* ERROR_NO_DATA */ : e == ENOSPC ? ERROR_HANDLE_DISK_FULL : e == EBADF ? ERROR_INVALID_HANDLE : e == EINVAL ? ERROR_INVALID_PARAMETER
                                                                                          : ERROR_WRITE_FAULT;
}

// Guest path argument (UTF-16, or ANSI taken as UTF-8: every path the game builds is ASCII) to a host path.
static int path_w(uint64_t ws, char *host, size_t n) {
    char win[PATH_MAX];
    return ws && utf16_to_utf8(ws, win, sizeof win) && host_path(win, host, n);
}
static int path_a(uint64_t s, char *host, size_t n) { return s && host_path((const char *)(uintptr_t)s, host, n); }

static uint32_t attributes(const struct stat *st) {
    uint32_t a = S_ISDIR(st->st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_ARCHIVE;  // NTFS: written files carry ARCHIVE
    if (!(st->st_mode & S_IWUSR)) a |= FILE_ATTRIBUTE_READONLY;
    return a;
}
static uint64_t filetime(struct timespec t) {  // 100 ns units since 1601-01-01 UTC
    return ((uint64_t)t.tv_sec + FILETIME_UNIX_EPOCH_SECS) * 10000000 + (uint64_t)t.tv_nsec / 100;
}
// WIN32_FILE_ATTRIBUTE_DATA (36 bytes) = the first 36 bytes of WIN32_FIND_DATAW.
static void attribute_data(uint64_t d, const struct stat *st) {
    wr32(d, attributes(st));
    wr64(d + 4, filetime(st->st_birthtimespec));
    wr64(d + 12, filetime(st->st_atimespec));
    wr64(d + 20, filetime(st->st_mtimespec));
    wr32(d + 28, S_ISDIR(st->st_mode) ? 0 : (uint32_t)((uint64_t)st->st_size >> 32));
    wr32(d + 32, S_ISDIR(st->st_mode) ? 0 : (uint32_t)st->st_size);
}

// ---- standard handles: file objects on host fds 0-2, never closed ----
// shortcut: a GUI program started from Explorer/Steam has no console and gets NULL here; these are the host's
// stdin/out/err, so CRT and game output reaches the terminal. Revisit if the game behaves differently with a console.
static uint64_t STD[3];
static uint64_t std_handle(int i) {
    if (!STD[i]) {
        Obj *o;
        uint64_t h = obj_new(OBJ_FILE, &o);
        if (h) o->fd = i, o->std = 1;
        if (!__atomic_compare_exchange_n(&STD[i], &(uint64_t){0}, h, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) && h)
            o->std = 0, o->fd = -1, obj_close(h);  // another thread made it first (keep its fd open)
    }
    return STD[i];
}
HOST(kernel32, GetStdHandle) {  // STD_INPUT_HANDLE -10, STD_OUTPUT_HANDLE -11, STD_ERROR_HANDLE -12
    int32_t which = (int32_t)ARG(0);
    if (which < -12 || which > -10) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i64(c, INVALID_HANDLE);
    ret_i64(c, std_handle(-10 - which));
}
HOST(kernel32, SetStdHandle) {  // shortcut: redirection is ignored (the CRT calls it only when a console is attached)
    if (rt_once("SetStdHandle")) stub_log("kernel32!SetStdHandle: ignored", rd64(sp));
    ret_i32(c, 1);
}

// FILE_FD(fd, handle): the file's fd, -1 if it isn't one; the object is held to the end of the scope, so another
// thread's CloseHandle meanwhile doesn't close the fd under the call (Windows holds it for the call too).
#define FILE_FD(fd, h) Obj *fd##_o_ OBJ_HELD = obj_get((h), OBJ_FILE); int fd = fd##_o_ ? fd##_o_->fd : -1

HOST(kernel32, GetFileType) {  // FILE_TYPE_UNKNOWN 0, DISK 1, CHAR 2, PIPE 3
    struct stat st;
    if (obj_exists(ARG(0), OBJ_PIPE)) return set_last_error(c, 0), ret_i32(c, 3);  // a named pipe (kernel32_pipe.c)
    FILE_FD(fd, ARG(0));
    if (fd < 0) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    if (fstat(fd, &st)) return ret_i32(c, 0);
    set_last_error(c, 0);
    ret_i32(c, S_ISCHR(st.st_mode) ? 2 : S_ISFIFO(st.st_mode) || S_ISSOCK(st.st_mode) ? 3 : 1);
}

// ---- the console: a std handle on a terminal is a console (mimalloc's _mi_prim_out_stderr, the UCRT's _write /
// _read on stdout / stdin). Its code page is UTF-8 (65001), the terminal's: the UCRT converts console text to it. ----
static int console_fd(uint64_t h) {  // the terminal's fd, -1 if h isn't a console
    Obj *o OBJ_HELD = obj_get(h, OBJ_FILE);
    return o && o->std && isatty(o->fd) ? o->fd : -1;
}
// AttachConsole(pid): a process on a terminal has its console already (ERROR_ACCESS_DENIED), one without has no
// parent console to take (ERROR_INVALID_HANDLE), as for a Windows program started from Explorer.
HOST(kernel32, AttachConsole) {
    set_last_error(c, isatty(0) || isatty(1) || isatty(2) ? 5 : ERROR_INVALID_HANDLE);
    ret_i32(c, 0);
}
HOST(kernel32, GetConsoleOutputCP) { ret_i32(c, 65001); }
// GetConsoleMode(handle, &mode): Windows' defaults, input 0x1f7 (processed, line, echo, insert, quick edit, ...),
// output 0x3 (processed, wrap at end of line)
HOST(kernel32, GetConsoleMode) {
    int fd = console_fd(ARG(0));
    if (fd < 0) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    if (ARG(1)) wr32(ARG(1), fd == 0 ? 0x1f7 : 0x3);
    ret_i32(c, 1);
}
// GetConsoleScreenBufferInfo(handle, CONSOLE_SCREEN_BUFFER_INFO: dwSize @0, dwCursorPosition @4, wAttributes @8,
// srWindow @10, dwMaximumWindowSize @18): the terminal's size; the cursor position isn't known (0, 0)
HOST(kernel32, GetConsoleScreenBufferInfo) {
    int fd = console_fd(ARG(0));
    struct winsize ws;
    if (fd < 0 || fd == 0) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    if (ioctl(fd, TIOCGWINSZ, &ws) || !ws.ws_col) ws.ws_col = 80, ws.ws_row = 25;
    uint64_t i = ARG(1);
    uint16_t v[11] = {ws.ws_col, ws.ws_row, 0, 0, 7, 0, 0, (uint16_t)(ws.ws_col - 1), (uint16_t)(ws.ws_row - 1), ws.ws_col, ws.ws_row};
    for (int k = 0; k < 11; k++) wr16(i + 2 * (uint64_t)k, v[k]);
    ret_i32(c, 1);
}
// WriteConsoleA(handle, text, chars, &written, reserved): UTF-8 (the console code page) as it is; WriteConsoleW: UTF-16
static void write_console(CPU *c, uint64_t sp, int wide) {
    int fd = console_fd(ARG(0));
    uint32_t n = (uint32_t)ARG(2);
    if (fd < 0) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    char *s = (char *)ARG_PTR(1);
    size_t len = n;
    if (wide) {
        s = malloc(3 * (size_t)n + 1);
        len = 0;
        const uint16_t *w = ARG_PTR(1);
        for (uint32_t i = 0; i < n; i++) {
            uint32_t u = w[i];
            if (u >= 0xd800 && u < 0xdc00 && i + 1 < n && w[i + 1] >= 0xdc00 && w[i + 1] < 0xe000)
                u = 0x10000 + ((u - 0xd800) << 10) + (w[++i] - 0xdc00u);
            else if (u >= 0xd800 && u < 0xe000) u = 0xfffd;
            if (u < 0x80) s[len++] = (char)u;
            else if (u < 0x800) s[len++] = (char)(0xc0 | u >> 6), s[len++] = (char)(0x80 | (u & 0x3f));
            else if (u < 0x10000) s[len++] = (char)(0xe0 | u >> 12), s[len++] = (char)(0x80 | ((u >> 6) & 0x3f)), s[len++] = (char)(0x80 | (u & 0x3f));
            else s[len++] = (char)(0xf0 | u >> 18), s[len++] = (char)(0x80 | ((u >> 12) & 0x3f)), s[len++] = (char)(0x80 | ((u >> 6) & 0x3f)), s[len++] = (char)(0x80 | (u & 0x3f));
        }
    }
    size_t done = 0;
    while (done < len) {
        ssize_t k = write(fd, s + done, len - done);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) break;
        done += (size_t)k;
    }
    if (wide) free(s);
    if (ARG(3)) wr32(ARG(3), done == len ? n : 0);
    if (done < len) set_last_error(c, 232 /* ERROR_NO_DATA */);
    ret_i32(c, done == len);
}
HOST(kernel32, WriteConsoleA) { write_console(c, sp, 0); }
HOST(kernel32, WriteConsoleW) { write_console(c, sp, 1); }
// ReadConsoleW(handle, buffer, chars, &read, control): a line from the terminal in UTF-16; Enter ends it with CR LF,
// as the Windows console's line input does
HOST(kernel32, ReadConsoleW) {
    int fd = console_fd(ARG(0));
    uint32_t cap = (uint32_t)ARG(2);
    if (fd != 0 || ARG(4)) {
        if (ARG(4) && fd == 0) { fprintf(stderr, "unimplemented import kernel32.dll!ReadConsoleW with CONSOLE_READCONSOLE_CONTROL\n"); exit(9); }
        return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    }
    size_t want = cap / 2 ? cap / 2 : 1, got = 0;  // a byte gives at most 2 units (LF -> CR LF)
    uint8_t *b = malloc(want + 4);
    ssize_t k;
    while ((k = read(fd, b, want)) < 0 && errno == EINTR) {}
    if (k < 0) return free(b), set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    got = (size_t)k;
    // finish a UTF-8 sequence the read cut
    size_t lead = got;
    while (lead && (b[lead - 1] & 0xc0) == 0x80 && got - lead < 3) lead--;
    if (lead && b[lead - 1] >= 0xc0) {
        size_t need = b[lead - 1] >= 0xf0 ? 4 : b[lead - 1] >= 0xe0 ? 3 : 2, have = got - lead + 1;
        while (have < need && read(fd, b + got, 1) == 1) got++, have++;
    }
    uint16_t *out = ARG_PTR(1);
    uint32_t n = 0;
    for (size_t i = 0; i < got && n < cap;) {
        uint32_t u = b[i], len = u < 0x80 ? 1 : u >= 0xf0 ? 4 : u >= 0xe0 ? 3 : u >= 0xc0 ? 2 : 1;
        if (len > 1 && i + len <= got) {
            u &= 0x3f >> (len - 1);
            for (uint32_t j = 1; j < len; j++) u = u << 6 | (b[i + j] & 0x3f);
        } else if (u >= 0x80) u = 0xfffd, len = 1;
        i += len;
        if (u == '\n') { out[n++] = '\r'; if (n < cap) out[n++] = '\n'; continue; }
        if (u >= 0x10000 && n + 1 < cap) { u -= 0x10000, out[n++] = (uint16_t)(0xd800 | u >> 10), out[n++] = (uint16_t)(0xdc00 | (u & 0x3ff)); continue; }
        out[n++] = (uint16_t)u;
    }
    free(b);
    if (ARG(3)) wr32(ARG(3), n);
    ret_i32(c, 1);
}

// ---- open, read, write, seek ----
// Share mode 0 (deny all) takes flock(LOCK_EX | LOCK_NB): another share-0 open, in this process or another copy, gets
// ERROR_SHARING_VIOLATION (TODO 75: mp.cpp's Steam P2P claim file keeps a second copy out). FILE_FLAG_DELETE_ON_CLOSE
// unlinks the file with the handle's last close (mp.cpp claim, Updater.cpp temporary file).
// shortcut: other share modes aren't enforced (a share-0 file still opens without share 0, and a share-0 open is let in
// beside a sharing one), a killed process leaves a DELETE_ON_CLOSE file behind (its lock goes), and
// FILE_FLAG_OVERLAPPED's asynchrony and the attributes are ignored; upgrade if the game relies on one.
static uint64_t create_file(CPU *c, const char *host, uint32_t access, uint32_t share, uint32_t disp, uint32_t flags) {
    enum { GENERIC_READ = 0x80000000u, GENERIC_WRITE = 0x40000000u, GENERIC_ALL = 0x10000000u,
           FILE_READ_DATA = 1, FILE_WRITE_DATA = 2, FILE_APPEND_DATA = 4 };
    int w = (access & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA)) != 0;
    int r = (access & (GENERIC_READ | GENERIC_ALL | FILE_READ_DATA)) != 0;
    int fl = r && w ? O_RDWR : w ? O_WRONLY : O_RDONLY;  // access 0 (attributes only) opens read-only
    struct stat st;
    int existed = !stat(host, &st);
    switch (disp) {
    case 1: fl |= O_CREAT | O_EXCL; break;   // CREATE_NEW
    case 2: fl |= O_CREAT | O_TRUNC; break;  // CREATE_ALWAYS
    case 3: break;                           // OPEN_EXISTING
    case 4: fl |= O_CREAT; break;            // OPEN_ALWAYS
    case 5: fl |= O_TRUNC; break;            // TRUNCATE_EXISTING
    default: set_last_error(c, ERROR_INVALID_PARAMETER); return INVALID_HANDLE;
    }
    if (existed && S_ISDIR(st.st_mode)) {
        if (fl & (O_CREAT | O_TRUNC) || w) { set_last_error(c, ERROR_ACCESS_DENIED); return INVALID_HANDLE; }
        fl = O_RDONLY;  // a directory handle (FILE_FLAG_BACKUP_SEMANTICS)
    }
    int deny = !share && !(existed && S_ISDIR(st.st_mode)), trunc = deny && (fl & O_TRUNC);
    if (trunc) fl &= ~O_TRUNC;  // not before the lock: a refused open must leave the holder's file as it is
    int fd = open(host, fl | O_CLOEXEC, 0644);
    if (fd >= 0 && deny && flock(fd, LOCK_EX | LOCK_NB)) {
        close(fd), errno = 0;
        set_last_error(c, ERROR_SHARING_VIOLATION);
        return INVALID_HANDLE;
    }
    if (fd >= 0 && trunc && ftruncate(fd, 0)) { close(fd); set_last_error(c, ERROR_ACCESS_DENIED); return INVALID_HANDLE; }
    if (rt_trace) fprintf(stderr, "[as64mac] CreateFile(%s, access %#x, disp %u) -> fd %d\n", host, access, disp, fd);
    if (fd < 0) {
        set_last_error(c, errno == EEXIST ? ERROR_FILE_EXISTS : path_error(host, errno));
        return INVALID_HANDLE;
    }
    Obj *o;
    uint64_t h = obj_new(OBJ_FILE, &o);
    if (!h) { close(fd); set_last_error(c, ERROR_NOT_ENOUGH_MEMORY); return INVALID_HANDLE; }
    o->fd = fd;
    if (flags & 0x04000000u) o->delete_on_close = 1, o->name = strdup(host);  // FILE_FLAG_DELETE_ON_CLOSE
    set_last_error(c, existed && (disp == 2 || disp == 4) ? ERROR_ALREADY_EXISTS : 0);
    return h;
}
// CreateFileW/A(name, access, share, security, disposition, flags and attributes, template)
uint64_t pipe_open_client(CPU *c, uint64_t wname, uint32_t access, uint32_t flags);  // kernel32_pipe.c
HOST(kernel32, CreateFileW) {
    char host[PATH_MAX];
    const uint16_t *wn = ARG_WSTR(0);  // \\.\pipe\NAME: the client end of a named pipe
    if (wn && wn[0] == '\\' && wn[1] == '\\' && wn[2] == '.' && wn[3] == '\\' && (wn[4] | 32) == 'p' && (wn[5] | 32) == 'i' &&
        (wn[6] | 32) == 'p' && (wn[7] | 32) == 'e' && wn[8] == '\\')
        return ret_i64(c, pipe_open_client(c, ARG(0), (uint32_t)ARG(1), (uint32_t)ARG(5)));
    if (!path_w(ARG(0), host, sizeof host)) return set_last_error(c, ERROR_PATH_NOT_FOUND), ret_i64(c, INVALID_HANDLE);
    // K3 (docs/PLAN.md): AS64's updater must not install (a new as64.exe needs translating again), only say a new release
    // is out. Its write probe (Updater.cpp canWriteInstall) is refused, so it asks "update with administrator rights?"
    // instead of installing; the elevated start it would then make fails (shell32.c ShellExecuteExW "runas").
    const char *base = strrchr(host, '/');
    if (base && !strcmp(base + 1, "as64.update.probe")) return set_last_error(c, ERROR_ACCESS_DENIED), ret_i64(c, INVALID_HANDLE);
    ret_i64(c, create_file(c, host, (uint32_t)ARG(1), (uint32_t)ARG(2), (uint32_t)ARG(4), (uint32_t)ARG(5)));
}
HOST(kernel32, CreateFileA) {
    char host[PATH_MAX];
    if (!path_a(ARG(0), host, sizeof host)) return set_last_error(c, ERROR_PATH_NOT_FOUND), ret_i64(c, INVALID_HANDLE);
    ret_i64(c, create_file(c, host, (uint32_t)ARG(1), (uint32_t)ARG(2), (uint32_t)ARG(4), (uint32_t)ARG(5)));
}

// OVERLAPPED (x64): Internal @0 (status), InternalHigh @8 (bytes transferred), Offset @16, OffsetHigh @20, hEvent @24.
// I/O with one completes synchronously at its offset, with pread/pwrite: AS64's pak reader (Archive.cpp readFileAt)
// reads one handle from several threads at once, and a seek then read let one thread's offset move another's read
// (teftiş 2026-12-01 B1). A synchronous handle's file pointer moves past it too, as on Windows; the event, if any, is set.
static off_t overlapped_offset(uint64_t ov) { return (off_t)((uint64_t)rd32(ov + 20) << 32 | rd32(ov + 16)); }
static void overlapped_done(uint64_t ov, uint64_t n) {
    if (!ov) return;
    wr64(ov, 0), wr64(ov + 8, n);
    Obj *e OBJ_HELD = rd64(ov + 24) ? obj_get(rd64(ov + 24), OBJ_EVENT) : NULL;
    if (e) obj_lock(), e->signaled = 1, obj_signal(), obj_unlock();
}
int pipe_rw(CPU *c, Obj *o, int write, uint64_t buf, uint32_t len, uint64_t bytes, uint64_t ov);  // kernel32_pipe.c
static _Atomic uint64_t IO_CALLS[2], IO_BYTES[2];  // ReadFile / WriteFile on files and pipes, for GetProcessIoCounters
void io_count(int write, uint64_t n) { IO_CALLS[write]++, IO_BYTES[write] += n; }  // also kernel32_pipe.c
HOST(kernel32, ReadFile) {  // (handle, buffer, bytes, &read, overlapped)
    Obj *pipe OBJ_HELD = obj_get(ARG(0), OBJ_PIPE);
    if (pipe) return ret_i32(c, (uint32_t)pipe_rw(c, pipe, 0, ARG(1), (uint32_t)ARG(2), ARG(3), ARG(4)));
    FILE_FD(fd, ARG(0));
    uint64_t buf = ARG(1), ov = ARG(4), got = 0, want = (uint32_t)ARG(2);
    if (ARG(3)) wr32(ARG(3), 0);
    if (fd < 0) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    off_t at = ov ? overlapped_offset(ov) : 0;
    while (got < want) {  // a disk file reads all it can; a pipe or console returns what's there
        void *dst = (void *)(uintptr_t)(buf + got);
        ssize_t n = ov ? pread(fd, dst, want - got, at + (off_t)got) : read(fd, dst, want - got);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return set_last_error(c, ov && errno == ESPIPE ? ERROR_INVALID_PARAMETER : io_error(errno)), ret_i32(c, 0);
        got += (uint64_t)n;
        if (!n || fd <= 2) break;
    }
    struct stat st;  // an anonymous pipe whose writers are all gone: ERROR_BROKEN_PIPE, as Windows ends a pipe
    if (!got && want && !fstat(fd, &st) && (S_ISFIFO(st.st_mode) || S_ISSOCK(st.st_mode)))
        return set_last_error(c, 109 /* ERROR_BROKEN_PIPE */), ret_i32(c, 0);
    if (ARG(3)) wr32(ARG(3), (uint32_t)got);
    if (ov) lseek(fd, at + (off_t)got, SEEK_SET);
    overlapped_done(ov, got);
    IO_CALLS[0]++, IO_BYTES[0] += got;
    ret_i32(c, 1);
}
HOST(kernel32, WriteFile) {  // (handle, buffer, bytes, &written, overlapped)
    Obj *pipe OBJ_HELD = obj_get(ARG(0), OBJ_PIPE);
    if (pipe) return ret_i32(c, (uint32_t)pipe_rw(c, pipe, 1, ARG(1), (uint32_t)ARG(2), ARG(3), ARG(4)));
    FILE_FD(fd, ARG(0));
    uint64_t buf = ARG(1), ov = ARG(4), done = 0, want = (uint32_t)ARG(2);
    if (ARG(3)) wr32(ARG(3), 0);
    if (fd < 0) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    off_t at = ov ? overlapped_offset(ov) : 0;
    while (done < want) {
        const void *src = (const void *)(uintptr_t)(buf + done);
        ssize_t n = ov ? pwrite(fd, src, want - done, at + (off_t)done) : write(fd, src, want - done);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && ov && errno == ESPIPE) return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
        if (n < 0) {
            if (ARG(3)) wr32(ARG(3), (uint32_t)done);
            return set_last_error(c, io_error(errno)), ret_i32(c, 0);
        }
        done += (uint64_t)n;
    }
    if (ARG(3)) wr32(ARG(3), (uint32_t)done);
    if (ov) lseek(fd, at + (off_t)done, SEEK_SET);
    overlapped_done(ov, done);
    IO_CALLS[1]++, IO_BYTES[1] += done;
    ret_i32(c, 1);
}
// GetProcessIoCounters(process, IO_COUNTERS *) (AS64 1.2.2's `io_probe` console command): read / write / other operation
// counts @0/@8/@16, then their byte counts @24/@32/@40, from the process's successful ReadFile / WriteFile calls on
// files and named pipes (a pipe's when its operation completes).
// shortcut: "other" operations (DeviceIoControl...) aren't counted, Windows counts them; only io_probe reads these
// (reads alone), upgrade if something else does.
HOST(kernel32, GetProcessIoCounters) {
    if (ARG(0) != H_CURRENT_PROCESS || !ARG(1)) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    uint64_t d = ARG(1);
    wr64(d, IO_CALLS[0]), wr64(d + 8, IO_CALLS[1]), wr64(d + 16, 0);
    wr64(d + 24, IO_BYTES[0]), wr64(d + 32, IO_BYTES[1]), wr64(d + 40, 0);
    ret_i32(c, 1);
}
// GetOverlappedResult: kernel32_pipe.c (named pipes' I/O may be pending; a file's completed already)

static int whence(uint64_t m) { return m == 0 ? SEEK_SET : m == 1 ? SEEK_CUR : m == 2 ? SEEK_END : -1; }
// Windows refuses a seek before the start (ERROR_NEGATIVE_SEEK) and leaves the pointer where it was.
static int64_t seek(CPU *c, int fd, int64_t off, uint64_t method) {
    int w = whence(method);
    if (fd < 0) return set_last_error(c, ERROR_INVALID_HANDLE), -1;
    if (w < 0) return set_last_error(c, ERROR_INVALID_PARAMETER), -1;
    off_t base = w == SEEK_SET ? 0 : lseek(fd, 0, w);
    if (base < 0) return set_last_error(c, io_error(errno)), -1;
    if (off < 0 && -off > base) return set_last_error(c, ERROR_NEGATIVE_SEEK), -1;
    off_t r = lseek(fd, base + off, SEEK_SET);
    if (r < 0) return set_last_error(c, io_error(errno)), -1;
    return r;
}
// SetFilePointer(handle, low, &high, method): with &high the distance is 64-bit high:low, else low sign-extended.
// Returns the new low half (and the high half in *&high); INVALID_SET_FILE_POINTER with the last error set on failure
// (0 on success, which tells a real position 0xffffffff apart).
HOST(kernel32, SetFilePointer) {
    uint64_t hp = ARG(2);
    int64_t off = hp ? (int64_t)((uint64_t)rd32(hp) << 32 | (uint32_t)ARG(1)) : (int64_t)(int32_t)ARG(1);
    FILE_FD(fd, ARG(0));
    int64_t r = seek(c, fd, off, ARG(3));
    if (r < 0) return ret_i32(c, INVALID_SET_FILE_POINTER);
    if (hp) wr32(hp, (uint32_t)((uint64_t)r >> 32));
    set_last_error(c, 0);
    ret_i32(c, (uint32_t)r);
}
HOST(kernel32, SetFilePointerEx) {  // (handle, LARGE_INTEGER distance (by value), &new position, method)
    FILE_FD(fd, ARG(0));
    int64_t r = seek(c, fd, (int64_t)ARG(1), ARG(3));
    if (r < 0) return ret_i32(c, 0);
    if (ARG(2)) wr64(ARG(2), (uint64_t)r);
    ret_i32(c, 1);
}
HOST(kernel32, GetFileSize) {  // (handle, &high) -> low; INVALID_FILE_SIZE with the last error set on failure
    struct stat st;
    FILE_FD(fd, ARG(0));
    if (fd < 0 || fstat(fd, &st)) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0xffffffffu);
    if (ARG(1)) wr32(ARG(1), (uint32_t)((uint64_t)st.st_size >> 32));
    set_last_error(c, 0);
    ret_i32(c, (uint32_t)st.st_size);
}
HOST(kernel32, GetFileSizeEx) {
    struct stat st;
    FILE_FD(fd, ARG(0));
    if (fd < 0 || fstat(fd, &st)) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    wr64(ARG(1), (uint64_t)st.st_size);
    ret_i32(c, 1);
}
// GetFileInformationByHandle(handle, BY_HANDLE_FILE_INFORMATION *) (AS64 1.2.2): attributes, three FILETIMEs, size at
// @0..@28 as WIN32_FILE_ATTRIBUTE_DATA but with the volume serial at @28 between them, so: serial @28, size high/low @32/@36,
// links @40, file index high/low @44/@48 (the host's device and inode: the same file gives the same values, as on NTFS).
HOST(kernel32, GetFileInformationByHandle) {
    struct stat st;
    FILE_FD(fd, ARG(0));
    if (fd < 0 || fstat(fd, &st)) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    uint64_t d = ARG(1);
    wr32(d, attributes(&st));
    wr64(d + 4, filetime(st.st_birthtimespec)), wr64(d + 12, filetime(st.st_atimespec)), wr64(d + 20, filetime(st.st_mtimespec));
    wr32(d + 28, (uint32_t)st.st_dev);
    wr32(d + 32, S_ISDIR(st.st_mode) ? 0 : (uint32_t)((uint64_t)st.st_size >> 32)), wr32(d + 36, S_ISDIR(st.st_mode) ? 0 : (uint32_t)st.st_size);
    wr32(d + 40, (uint32_t)st.st_nlink);
    wr32(d + 44, (uint32_t)((uint64_t)st.st_ino >> 32)), wr32(d + 48, (uint32_t)st.st_ino);
    ret_i32(c, 1);
}
HOST(kernel32, SetEndOfFile) {
    FILE_FD(fd, ARG(0));
    off_t pos = fd < 0 ? -1 : lseek(fd, 0, SEEK_CUR);
    if (pos < 0) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    if (ftruncate(fd, pos)) return set_last_error(c, io_error(errno)), ret_i32(c, 0);
    ret_i32(c, 1);
}
HOST(kernel32, FlushFileBuffers) {
    if (obj_exists(ARG(0), OBJ_PIPE)) return ret_i32(c, 1);  // shortcut: doesn't wait for the client to read (kernel32_pipe.c)
    FILE_FD(fd, ARG(0));
    if (fd < 0) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    ret_i32(c, fd <= 2 || !fsync(fd));
}

static int64_t unix_secs(uint64_t ft) { return (int64_t)(ft / 10000000) - FILETIME_UNIX_EPOCH_SECS; }
HOST(kernel32, GetFileTime) {  // (handle, &creation, &last access, &last write)
    struct stat st;
    FILE_FD(fd, ARG(0));
    if (fd < 0 || fstat(fd, &st)) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    if (ARG(1)) wr64(ARG(1), filetime(st.st_birthtimespec));
    if (ARG(2)) wr64(ARG(2), filetime(st.st_atimespec));
    if (ARG(3)) wr64(ARG(3), filetime(st.st_mtimespec));
    ret_i32(c, 1);
}
// (handle, &creation, &access, &write); NULL or 0 keeps a time. AS64 1.2.15 sets the running flag's creation time
// (its "started" in the previous-run notice): APFS keeps it as the birth time.
HOST(kernel32, SetFileTime) {
    FILE_FD(fd, ARG(0));
    if (fd < 0) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    uint64_t cft = ARG(1) ? rd64(ARG(1)) : 0;
    if (cft && cft != ~0ull) {
        struct attrlist al = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_CRTIME};
        struct timespec ct = {(time_t)unix_secs(cft), (long)(cft % 10000000) * 100};
        if (fsetattrlist(fd, &al, &ct, sizeof ct, 0)) return set_last_error(c, io_error(errno)), ret_i32(c, 0);
    }
    struct timespec t[2] = {{0, UTIME_OMIT}, {0, UTIME_OMIT}};
    for (int i = 0; i < 2; i++) {
        uint64_t ft = ARG(2 + i) ? rd64(ARG(2 + i)) : 0;
        if (ft && ft != ~0ull) t[i].tv_sec = (time_t)unix_secs(ft), t[i].tv_nsec = (long)(ft % 10000000) * 100;
    }
    if (futimens(fd, t)) return set_last_error(c, io_error(errno)), ret_i32(c, 0);
    ret_i32(c, 1);
}

// ---- attributes, directories, delete/move/copy ----
static uint32_t get_attributes(CPU *c, const char *host) {
    struct stat st;
    if (stat(host, &st)) return set_last_error(c, path_error(host, errno)), INVALID_ATTRIBUTES;
    return attributes(&st);
}
HOST(kernel32, GetFileAttributesW) {
    char host[PATH_MAX];
    if (!path_w(ARG(0), host, sizeof host)) return set_last_error(c, ERROR_PATH_NOT_FOUND), ret_i32(c, INVALID_ATTRIBUTES);
    ret_i32(c, get_attributes(c, host));
}
HOST(kernel32, GetFileAttributesA) {
    char host[PATH_MAX];
    if (!path_a(ARG(0), host, sizeof host)) return set_last_error(c, ERROR_PATH_NOT_FOUND), ret_i32(c, INVALID_ATTRIBUTES);
    ret_i32(c, get_attributes(c, host));
}
HOST(kernel32, GetFileAttributesExW) {  // (name, GetFileExInfoStandard, WIN32_FILE_ATTRIBUTE_DATA *)
    char host[PATH_MAX];
    struct stat st;
    if (ARG(1)) return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
    if (!path_w(ARG(0), host, sizeof host)) return set_last_error(c, ERROR_PATH_NOT_FOUND), ret_i32(c, 0);
    if (stat(host, &st)) return set_last_error(c, path_error(host, errno)), ret_i32(c, 0);
    attribute_data(ARG(2), &st);
    ret_i32(c, 1);
}
// Only FILE_ATTRIBUTE_READONLY has a host equivalent (the owner write bit); hidden/system/archive are dropped.
HOST(kernel32, SetFileAttributesW) {
    char host[PATH_MAX];
    struct stat st;
    if (!path_w(ARG(0), host, sizeof host)) return set_last_error(c, ERROR_PATH_NOT_FOUND), ret_i32(c, 0);
    if (stat(host, &st)) return set_last_error(c, path_error(host, errno)), ret_i32(c, 0);
    mode_t m = ARG(1) & FILE_ATTRIBUTE_READONLY ? st.st_mode & ~(mode_t)0222 : st.st_mode | S_IWUSR;
    if (chmod(host, m & 07777)) return set_last_error(c, path_error(host, errno)), ret_i32(c, 0);
    ret_i32(c, 1);
}

static uint32_t check(CPU *c, const char *host, int failed) {  // BOOL, the last error from errno on failure
    if (failed) set_last_error(c, path_error(host, errno));
    return !failed;
}
HOST(kernel32, CreateDirectoryW) {  // (path, security)
    char host[PATH_MAX];
    if (!path_w(ARG(0), host, sizeof host)) return set_last_error(c, ERROR_PATH_NOT_FOUND), ret_i32(c, 0);
    ret_i32(c, check(c, host, mkdir(host, 0755) != 0));
}
HOST(kernel32, RemoveDirectoryW) {
    char host[PATH_MAX];
    if (!path_w(ARG(0), host, sizeof host)) return set_last_error(c, ERROR_PATH_NOT_FOUND), ret_i32(c, 0);
    if (!rmdir(host)) return ret_i32(c, 1);
    set_last_error(c, errno == ENOTDIR ? ERROR_DIRECTORY : path_error(host, errno));
    ret_i32(c, 0);
}
HOST(kernel32, DeleteFileW) {
    char host[PATH_MAX];
    struct stat st;
    if (!path_w(ARG(0), host, sizeof host)) return set_last_error(c, ERROR_PATH_NOT_FOUND), ret_i32(c, 0);
    if (!stat(host, &st) && S_ISDIR(st.st_mode)) return set_last_error(c, ERROR_ACCESS_DENIED), ret_i32(c, 0);
    ret_i32(c, check(c, host, unlink(host) != 0));
}
// MoveFileExW(from, to, flags): fails if `to` exists unless MOVEFILE_REPLACE_EXISTING (1). Moving to another volume
// (MOVEFILE_COPY_ALLOWED) can't happen: everything is on Z:.
HOST(kernel32, MoveFileExW) {
    char from[PATH_MAX], to[PATH_MAX];
    struct stat st;
    if (!path_w(ARG(0), from, sizeof from) || !path_w(ARG(1), to, sizeof to))
        return set_last_error(c, ERROR_PATH_NOT_FOUND), ret_i32(c, 0);
    if (stat(from, &st)) return set_last_error(c, path_error(from, errno)), ret_i32(c, 0);
    // rename onto a different-case spelling of the same name is a case change, not an overwrite
    struct stat dst;
    if (!(ARG(2) & 1) && !stat(to, &dst) && !(dst.st_ino == st.st_ino && dst.st_dev == st.st_dev))
        return set_last_error(c, ERROR_ALREADY_EXISTS), ret_i32(c, 0);
    ret_i32(c, check(c, to, rename(from, to) != 0));
}
// CopyFileExW(from, to, progress, data, &cancel, flags): COPY_FILE_FAIL_IF_EXISTS 1. The progress routine isn't called
// (its return can only cancel). The copy keeps the source's modification time, as Windows does.
HOST(kernel32, CopyFileExW) {
    char a[PATH_MAX], b[PATH_MAX];
    if (!path_w(ARG(0), a, sizeof a) || !path_w(ARG(1), b, sizeof b)) return set_last_error(c, ERROR_PATH_NOT_FOUND), ret_i32(c, 0);
    int in = open(a, O_RDONLY | O_CLOEXEC);
    if (in < 0) return set_last_error(c, path_error(a, errno)), ret_i32(c, 0);
    int out = open(b, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | (ARG(5) & 1 ? O_EXCL : 0), 0644);
    if (out < 0) {
        int e = errno;
        close(in);
        return set_last_error(c, e == EEXIST ? ERROR_FILE_EXISTS : path_error(b, e)), ret_i32(c, 0);
    }
    char buf[1 << 14];  // per call: AS64 copies replays / mp service files, possibly from several threads
    ssize_t n;
    while ((n = read(in, buf, sizeof buf)) > 0)
        if (write(out, buf, (size_t)n) != n) { n = -1; break; }
    struct stat st;
    if (!n && !fstat(in, &st)) futimens(out, (struct timespec[]){st.st_atimespec, st.st_mtimespec});
    int e = errno;
    close(in);
    if (close(out)) n = -1;
    if (n) return set_last_error(c, io_error(e)), ret_i32(c, 0);
    ret_i32(c, 1);
}

// ---- directory enumeration ----
// Windows wildcards: * any run, ? one character (or none at the end of a name, the DOS rule is ignored), case-
// insensitive (ASCII), everything else literal; "*.*" matches every name, dot or not.
static int wild(const char *p, const char *s) {
    for (; *p; p++, s++) {
        if (*p == '*') {
            while (p[1] == '*') p++;
            for (const char *t = s;; t++) {
                if (wild(p + 1, t)) return 1;
                if (!*t) return 0;
            }
        }
        if (!*s || (*p != '?' && tolower((unsigned char)*p) != tolower((unsigned char)*s))) return 0;
    }
    return !*s;
}
// The matches are read at FindFirst and handed out in NTFS order (".", "..", then by upcased UTF-16 code units), since
// readdir's APFS order differs and the game hashes and mounts folders in listing order (multiplayer mod CRC).
typedef struct { char path[PATH_MAX], **names; int n, i; } Find;

static locale_t utf8_locale(void) {
    static locale_t l;
    if (!l) l = newlocale(LC_CTYPE_MASK, "en_US.UTF-8", 0);
    return l;
}
// shortcut: towupper's Unicode simple case mapping stands in for the volume's $UpCase table (they agree on ASCII and
// the common scripts); read NTFS's table if a non-ASCII name ever sorts differently.
static int ntfs_cmp(const void *pa, const void *pb) {
    const char *a = *(char *const *)pa, *b = *(char *const *)pb;
    int da = !strcmp(a, ".") ? 0 : !strcmp(a, "..") ? 1 : 2, db = !strcmp(b, ".") ? 0 : !strcmp(b, "..") ? 1 : 2;
    if (da != db || da < 2) return da - db;
    uint16_t wa[NAME_MAX + 1], wb[NAME_MAX + 1];
    int na = utf8_to_utf16(a, (uint64_t)(uintptr_t)wa, NAME_MAX + 1), nb = utf8_to_utf16(b, (uint64_t)(uintptr_t)wb, NAME_MAX + 1);
    for (int k = 0; k < na && k < nb; k++) {
        uint16_t x = wa[k] < 0xd800 || wa[k] > 0xdfff ? (uint16_t)towupper_l(wa[k], utf8_locale()) : wa[k];
        uint16_t y = wb[k] < 0xd800 || wb[k] > 0xdfff ? (uint16_t)towupper_l(wb[k], utf8_locale()) : wb[k];
        if (x != y) return x - y;
    }
    return na - nb;
}
static void find_free(Find *f) {
    for (int k = 0; k < f->n; k++) free(f->names[k]);
    free(f->names);
    free(f);
}
// Reads the directory's matches, sorted; -1 if it can't be opened (errno set).
static int find_read(Find *f, const char *pattern) {
    DIR *d = opendir(f->path);
    if (!d) return -1;
    int cap = 0;
    for (struct dirent *e; (e = readdir(d));) {
        if (!wild(pattern, e->d_name)) continue;
        if (f->n == cap) {
            char **g = realloc(f->names, (cap = cap ? 2 * cap : 64) * sizeof *g);
            if (!g) break;
            f->names = g;
        }
        if (!(f->names[f->n] = strdup(e->d_name))) break;
        f->n++;
    }
    closedir(d);
    qsort(f->names, (size_t)f->n, sizeof *f->names, ntfs_cmp);
    return 0;
}

// The next match into WIN32_FIND_DATAW (592 bytes: attribute data, 2 reserved DWORDs, cFileName[260] @44,
// cAlternateFileName[14] @564, left empty); 0 at the end of the directory.
static int find_next(Find *f, uint64_t fd) {
    while (f->i < f->n) {
        const char *name = f->names[f->i++];
        char full[PATH_MAX + NAME_MAX + 2];
        struct stat st;
        snprintf(full, sizeof full, "%s/%s", f->path, name);
        if (stat(full, &st)) continue;  // e.g. a dangling symlink
        memset((void *)(uintptr_t)fd, 0, 592);
        attribute_data(fd, &st);
        if (utf8_to_utf16(name, fd + 44, 260) > 259) continue;  // too long for cFileName
        return 1;
    }
    return 0;
}
static uint64_t find_first(CPU *c, const char *host, uint64_t fd) {
    Find *f = calloc(1, sizeof *f);
    if (!f) return set_last_error(c, ERROR_NOT_ENOUGH_MEMORY), INVALID_HANDLE;
    const char *slash = strrchr(host, '/');
    if (slash) {
        snprintf(f->path, sizeof f->path, "%.*s", (int)(slash - host), host);
        if (!f->path[0]) strcpy(f->path, "/");
    } else strcpy(f->path, ".");
    char pattern[NAME_MAX + 1];
    snprintf(pattern, sizeof pattern, "%s", slash ? slash + 1 : host);
    if (!strcmp(pattern, "*.*")) strcpy(pattern, "*");
    uint64_t h = 0;
    Obj *o;
    if (!pattern[0]) set_last_error(c, ERROR_FILE_NOT_FOUND);  // "dir\" names no file
    else if (find_read(f, pattern)) set_last_error(c, errno == ENOENT || errno == ENOTDIR ? ERROR_PATH_NOT_FOUND : path_error(f->path, errno));
    else if (!find_next(f, fd)) set_last_error(c, ERROR_FILE_NOT_FOUND);
    else if (!(h = obj_new(OBJ_FIND, &o))) set_last_error(c, ERROR_NOT_ENOUGH_MEMORY);
    else o->data = f;
    if (h) return h;
    find_free(f);
    return INVALID_HANDLE;
}
HOST(kernel32, FindFirstFileW) {  // (pattern, WIN32_FIND_DATAW *)
    char host[PATH_MAX];
    if (!path_w(ARG(0), host, sizeof host)) return set_last_error(c, ERROR_PATH_NOT_FOUND), ret_i64(c, INVALID_HANDLE);
    ret_i64(c, find_first(c, host, ARG(1)));
}
// FindFirstFileExW(pattern, info level, WIN32_FIND_DATAW *, search op, filter, flags): both info levels fill the same
// fields (Basic leaves cAlternateFileName empty, as here); FindExSearchLimitToDirectories is advisory on Windows too.
HOST(kernel32, FindFirstFileExW) {
    char host[PATH_MAX];
    if (!path_w(ARG(0), host, sizeof host)) return set_last_error(c, ERROR_PATH_NOT_FOUND), ret_i64(c, INVALID_HANDLE);
    ret_i64(c, find_first(c, host, ARG(2)));
}
HOST(kernel32, FindNextFileW) {
    Obj *o OBJ_HELD = obj_get(ARG(0), OBJ_FIND);
    if (!o) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    if (!find_next(o->data, ARG(1))) return set_last_error(c, ERROR_NO_MORE_FILES), ret_i32(c, 0);
    ret_i32(c, 1);
}
// The ANSI forms (mss64.dll's provider search, "<redist>\*.asi"): WIN32_FIND_DATAA is 320 bytes, the same 44 bytes of
// attribute data, cFileName[260] @44, cAlternateFileName[14] @304 (left empty). Names as UTF-8 (ASCII in practice).
static int find_next_a(Find *f, uint64_t fd) {
    uint8_t w[592];
    char name[4 * 260];
    while (find_next(f, (uint64_t)(uintptr_t)w)) {
        if (!utf16_to_utf8((uint64_t)(uintptr_t)(w + 44), name, sizeof name) || strlen(name) > 259) continue;
        memset((void *)(uintptr_t)fd, 0, 320);
        memcpy((void *)(uintptr_t)fd, w, 44);
        memcpy((void *)(uintptr_t)(fd + 44), name, strlen(name) + 1);
        return 1;
    }
    return 0;
}
HOST(kernel32, FindFirstFileA) {  // (pattern, WIN32_FIND_DATAA *)
    char host[PATH_MAX];
    if (!path_a(ARG(0), host, sizeof host)) return set_last_error(c, ERROR_PATH_NOT_FOUND), ret_i64(c, INVALID_HANDLE);
    uint8_t w[592];
    uint64_t h = find_first(c, host, (uint64_t)(uintptr_t)w);  // the first match, in wide form
    if (h != INVALID_HANDLE) {
        Obj *o OBJ_HELD = obj_get(h, OBJ_FIND);
        Find *f = o->data;
        f->i--;  // the match find_next just consumed, again in the ANSI form (skipped entries lie before it)
        if (!find_next_a(f, ARG(1))) { obj_close(h), find_free(f); return set_last_error(c, ERROR_FILE_NOT_FOUND), ret_i64(c, INVALID_HANDLE); }
    }
    ret_i64(c, h);
}
HOST(kernel32, FindNextFileA) {
    Obj *o OBJ_HELD = obj_get(ARG(0), OBJ_FIND);
    if (!o) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    if (!find_next_a(o->data, ARG(1))) return set_last_error(c, ERROR_NO_MORE_FILES), ret_i32(c, 0);
    ret_i32(c, 1);
}
HOST(kernel32, FindClose) {
    Obj *o OBJ_HELD = obj_get(ARG(0), OBJ_FIND);
    if (!o) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    Find *f = o->data;
    obj_close(ARG(0));
    find_free(f);
    ret_i32(c, 1);
}

// ---- paths ----
static int cwd_win(char *out, size_t n) {
    char host[PATH_MAX];
    return getcwd(host, sizeof host) && win_path(host, out, n);
}
HOST(kernel32, GetCurrentDirectoryW) {  // (buffer size in wchars, buffer)
    char w[PATH_MAX + 3];
    if (!cwd_win(w, sizeof w)) return ret_i32(c, 0);
    ret_i32(c, utf8_to_utf16(w, ARG(1), (uint32_t)ARG(0)));
}
HOST(kernel32, GetCurrentDirectoryA) {
    char w[PATH_MAX + 3];
    if (!cwd_win(w, sizeof w)) return ret_i32(c, 0);
    uint32_t n = (uint32_t)strlen(w);
    if (n + 1 > (uint32_t)ARG(0)) return ret_i32(c, n + 1);
    memcpy(ARG_PTR(1), w, n + 1);
    ret_i32(c, n);
}

// GetFullPathName: relative to the current directory, "\x" on the current drive (Z:), slashes to backslashes, "."
// and ".." resolved, repeated separators collapsed; a trailing separator is kept. No file system access, as Windows.
// shortcut: "X:rel" (drive-relative) and "\\?\" paths are taken as written; the game doesn't build either.
static int full_path(const char *in, char *out, size_t n) {
    char buf[2 * PATH_MAX + 8];
    if (in[0] && in[1] == ':') snprintf(buf, sizeof buf, "%s", in);
    else if (in[0] == '\\' || in[0] == '/') snprintf(buf, sizeof buf, "Z:%s", in);
    else {
        char cwd[PATH_MAX + 3];
        if (!cwd_win(cwd, sizeof cwd)) return 0;
        snprintf(buf, sizeof buf, "%s\\%s", cwd, in);
    }
    for (char *p = buf; *p; p++) if (*p == '/') *p = '\\';
    if (!strncmp(in, "\\\\", 2) || !strncmp(in, "//", 2)) return snprintf(out, n, "%s", buf) < (int)n;
    // buf = "X:\a\b\..": rebuild component by component after the drive
    size_t o = 2;
    if (n < 4) return 0;
    out[0] = buf[0], out[1] = ':', out[2] = 0;
    int trailing = buf[strlen(buf) - 1] == '\\';
    for (char *s = buf + 2, *e; *s; s = e) {
        while (*s == '\\') s++;
        if (!*s) break;
        e = strchr(s, '\\');
        if (!e) e = s + strlen(s);
        size_t len = (size_t)(e - s);
        if (len == 1 && s[0] == '.') continue;
        if (len == 2 && s[0] == '.' && s[1] == '.') {
            while (o > 2 && out[o - 1] != '\\') o--;
            if (o > 2) o--;
            out[o] = 0;
            continue;
        }
        if (o + 1 + len + 1 > n) return 0;
        out[o++] = '\\';
        memcpy(out + o, s, len), o += len, out[o] = 0;
    }
    if (o == 2 || trailing) {
        if (o + 2 > n) return 0;
        out[o++] = '\\', out[o] = 0;
    }
    return 1;
}
HOST(kernel32, GetFullPathNameW) {  // (name, size in wchars, buffer, &file part) -> length, or needed size with NUL
    char in[PATH_MAX], out[2 * PATH_MAX];
    if (!ARG(0) || !utf16_to_utf8(ARG(0), in, sizeof in) || !in[0] || !full_path(in, out, sizeof out))
        return set_last_error(c, ERROR_INVALID_NAME), ret_i32(c, 0);
    uint32_t cap = (uint32_t)ARG(1), r = utf8_to_utf16(out, ARG(2), cap);
    if (ARG(3) && r < cap) {
        uint32_t last = 0;
        for (uint32_t i = 0; i < r; i++) if (rd16(ARG(2) + 2 * i) == '\\') last = i + 1;
        wr64(ARG(3), last < r ? ARG(2) + 2 * (uint64_t)last : 0);  // NULL when the path ends in a separator
    }
    ret_i32(c, r);
}
HOST(kernel32, GetFullPathNameA) {
    char out[2 * PATH_MAX];
    if (!ARG(0) || !ARG_STR(0)[0] || !full_path(ARG_STR(0), out, sizeof out)) return set_last_error(c, ERROR_INVALID_NAME), ret_i32(c, 0);
    uint32_t l = (uint32_t)strlen(out);
    if (l >= (uint32_t)ARG(1)) return ret_i32(c, l + 1);
    memcpy(ARG_PTR(2), out, l + 1);
    if (ARG(3)) {
        char *s = strrchr(out, '\\');
        wr64(ARG(3), s && s[1] ? ARG(2) + (uint64_t)(s - out) + 1 : 0);
    }
    ret_i32(c, l);
}
HOST(kernel32, GetTempPathW) {  // (size, buffer): $TMPDIR as Z:\...\ (with the trailing backslash)
    char win[PATH_MAX + 4];
    const char *t = getenv("TMPDIR");
    if (!win_path(t && *t ? t : "/tmp", win, sizeof win - 1)) strcpy(win, "Z:\\tmp");
    size_t l = strlen(win);
    if (win[l - 1] != '\\') strcat(win, "\\");
    ret_i32(c, utf8_to_utf16(win, ARG(1), (uint32_t)ARG(0)));
}
// GetTempFileNameW(dir, prefix, unique, out[MAX_PATH]): "<dir>\<first 3 of prefix><hex>.tmp". With unique 0 it picks a
// number and creates the file (empty), trying the next number while one exists, as Windows does.
HOST(kernel32, GetTempFileNameW) {
    char dir[PATH_MAX], pre[64] = "", name[PATH_MAX + 64], host[PATH_MAX];
    if (!utf16_to_utf8(ARG(0), dir, sizeof dir)) return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
    if (ARG(1) && !utf16_to_utf8(ARG(1), pre, sizeof pre)) pre[0] = 0;
    pre[3] = 0;
    size_t l = strlen(dir);
    const char *sep = l && dir[l - 1] != '\\' && dir[l - 1] != '/' ? "\\" : "";
    uint32_t u = (uint32_t)ARG(2) & 0xffff;
    if (u) snprintf(name, sizeof name, "%s%s%s%X.tmp", dir, sep, pre, u);
    else {
        uint32_t start = (uint32_t)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) & 0xffff;
        for (uint32_t k = 0;; k++) {
            if (k == 0x10000) return set_last_error(c, ERROR_FILE_EXISTS), ret_i32(c, 0);
            u = ((start + k) & 0xffff) ? (start + k) & 0xffff : 1;
            snprintf(name, sizeof name, "%s%s%s%X.tmp", dir, sep, pre, u);
            if (!host_path(name, host, sizeof host)) return set_last_error(c, ERROR_PATH_NOT_FOUND), ret_i32(c, 0);
            int fd = open(host, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
            if (fd >= 0) { close(fd); break; }
            if (errno != EEXIST) return set_last_error(c, path_error(host, errno)), ret_i32(c, 0);
        }
    }
    if (utf8_to_utf16(name, ARG(3), 260) >= 260) return set_last_error(c, ERROR_FILENAME_EXCED_RANGE), ret_i32(c, 0);
    ret_i32(c, u);
}

// ---- FILETIME / SYSTEMTIME ----
// SYSTEMTIME is 8 WORDs: year, month, day of week, day, hour, minute, second, milliseconds.
static void wr_systemtime(uint64_t st, const struct tm *tm, uint32_t ms) {
    uint16_t v[8] = {(uint16_t)(tm->tm_year + 1900), (uint16_t)(tm->tm_mon + 1), (uint16_t)tm->tm_wday,
                     (uint16_t)tm->tm_mday, (uint16_t)tm->tm_hour, (uint16_t)tm->tm_min, (uint16_t)tm->tm_sec,
                     (uint16_t)ms};
    for (int i = 0; i < 8; i++) wr16(st + 2 * (uint64_t)i, v[i]);
}
HOST(kernel32, FileTimeToSystemTime) {
    uint64_t ft = rd64(ARG(0));
    time_t secs = (time_t)unix_secs(ft);
    struct tm tm;
    if (ft >> 63 || !gmtime_r(&secs, &tm)) return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
    wr_systemtime(ARG(1), &tm, (uint32_t)(ft / 10000 % 1000));
    ret_i32(c, 1);
}
// UTC -> local with the host's time zone rules at that instant. (Windows uses the current bias for every date; the
// two agree outside DST changeovers. Only display code uses it.)
// SystemTimeToFileTime(&st, &ft): wDayOfWeek ignored; a field out of range (or a day the month lacks) fails as Windows.
// AS64 1.2.15: GetCurrentUnixTime, the previous-run notice.
HOST(kernel32, SystemTimeToFileTime) {
    uint64_t st = ARG(0);
    int y = rd16(st), mo = rd16(st + 2), d = rd16(st + 6), h = rd16(st + 8), mi = rd16(st + 10), se = rd16(st + 12), ms = rd16(st + 14);
    struct tm t = {.tm_sec = se, .tm_min = mi, .tm_hour = h, .tm_mday = d, .tm_mon = mo - 1, .tm_year = y - 1900};
    time_t u = timegm(&t);
    if (y < 1601 || y > 30827 || mo < 1 || mo > 12 || d < 1 || h > 23 || mi > 59 || se > 59 || ms > 999 || t.tm_mday != d)
        return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);  // timegm normalised a day past the month's end
    wr64(ARG(1), (uint64_t)((int64_t)u + FILETIME_UNIX_EPOCH_SECS) * 10000000 + (uint64_t)ms * 10000);
    ret_i32(c, 1);
}
HOST(kernel32, FileTimeToLocalFileTime) {
    uint64_t ft = rd64(ARG(0));
    time_t s = (time_t)unix_secs(ft);
    struct tm lt;
    localtime_r(&s, &lt);
    wr64(ARG(1), ft + (uint64_t)((int64_t)lt.tm_gmtoff * 10000000));
    ret_i32(c, 1);
}
// ---- time zones. TIME_ZONE_INFORMATION (172 bytes): Bias @0 (minutes, UTC = local + bias), StandardName[32] @4,
// StandardDate @68, StandardBias @84, DaylightName[32] @88, DaylightDate @152, DaylightBias @168. The dates are rules
// in "day-in-month" form (wYear 0, wMonth, wDayOfWeek, wDay = n-th such weekday, 5 = the last, wHour, wMinute): when
// DST begins in local standard time and ends in local daylight time. ----
enum { TZ_BIAS = 0, TZ_STD_NAME = 4, TZ_STD_DATE = 68, TZ_STD_BIAS = 84, TZ_DST_NAME = 88, TZ_DST_DATE = 152, TZ_DST_BIAS = 168,
       TZ_SIZE = 172 };
static int month_days(int year, int mon0) {  // mon0: 0-11
    static const int d[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return d[mon0] + (mon0 == 1 && ((year % 4 == 0 && year % 100) || year % 400 == 0));
}
static void tz_name(uint64_t at, const char *s) {  // the host's abbreviation ("CET"); Windows has long names, nothing reads them
    int i = 0;
    for (; s && s[i] && i < 31; i++) wr16(at + 2 * (uint64_t)i, (uint8_t)s[i]);
    wr16(at + 2 * (uint64_t)i, 0);
}
static void tz_rule(uint64_t at, time_t wall) {  // wall: local wall-clock seconds, read as if UTC
    struct tm t;
    gmtime_r(&wall, &t);
    int nth = t.tm_mday + 7 > month_days(t.tm_year + 1900, t.tm_mon) ? 5 : (t.tm_mday - 1) / 7 + 1;
    uint16_t v[8] = {0, (uint16_t)(t.tm_mon + 1), (uint16_t)t.tm_wday, (uint16_t)nth, (uint16_t)t.tm_hour, (uint16_t)t.tm_min, (uint16_t)t.tm_sec, 0};
    for (int i = 0; i < 8; i++) wr16(at + 2 * (uint64_t)i, v[i]);
}
static int is_dst(time_t t) { struct tm lt; localtime_r(&t, &lt); return lt.tm_isdst > 0; }
static long gmtoff(time_t t) { struct tm lt; localtime_r(&t, &lt); return lt.tm_gmtoff; }
// The host zone this year: its standard and daylight offsets and the instants DST begins and ends (found hour by hour,
// then to the second). -> TIME_ZONE_ID_UNKNOWN 0 (no DST), STANDARD 1, DAYLIGHT 2, as Windows returns.
static uint32_t host_zone(uint64_t tz) {
    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);
    struct tm jan = {.tm_mday = 1, .tm_year = lt.tm_year};
    time_t y0 = timegm(&jan), y1 = y0 + 366 * 86400, on = 0, off = 0;
    long std = lt.tm_isdst > 0 ? 0 : lt.tm_gmtoff, dst = 0;
    int have_std = lt.tm_isdst <= 0;
    for (time_t a = y0; a < y1; a += 3600) {
        int da = is_dst(a), db = is_dst(a + 3600);
        if (!da && !have_std) std = gmtoff(a), have_std = 1;
        if (da == db) continue;
        time_t lo = a, hi = a + 3600;  // is_dst(lo) == da, is_dst(hi) == db
        while (hi - lo > 1) { time_t m = lo + (hi - lo) / 2; if (is_dst(m) == da) lo = m; else hi = m; }
        if (db && !on) on = hi, dst = gmtoff(hi);
        if (!db && !off) off = hi;
    }
    memset((void *)(uintptr_t)tz, 0, TZ_SIZE);
    wr32(tz + TZ_BIAS, (uint32_t)(int32_t)(-std / 60));
    tz_name(tz + TZ_STD_NAME, tzname[0]);
    tz_name(tz + TZ_DST_NAME, tzname[1]);
    if (!on || !off) return 0;
    wr32(tz + TZ_DST_BIAS, (uint32_t)(int32_t)(-(dst - std) / 60));
    tz_rule(tz + TZ_DST_DATE, on + std);
    tz_rule(tz + TZ_STD_DATE, off + dst);
    return lt.tm_isdst > 0 ? 2 : 1;
}
HOST(kernel32, GetTimeZoneInformation) { ret_i32(c, host_zone(ARG(0))); }
// GetDynamicTimeZoneInformation(&DYNAMIC_TIME_ZONE_INFORMATION): the TIME_ZONE_INFORMATION, then TimeZoneKeyName[128]
// @172 (Windows' zone name, "Central Europe Standard Time": CLDR's windowsZones mapping of the host's IANA zone,
// through macOS's ICU) and DynamicDaylightTimeDisabled @428. icuuc77 wintz.cpp maps the name back to an IANA zone.
int32_t ucal_getHostTimeZone(uint16_t *out, int32_t cap, int *status);
int32_t ucal_getWindowsTimeZoneID(const uint16_t *id, int32_t len, uint16_t *out, int32_t cap, int *status);
HOST(kernel32, GetDynamicTimeZoneInformation) {
    uint64_t d = ARG(0);
    uint16_t iana[128], win[128];
    int st = 0;
    memset((void *)(uintptr_t)d, 0, 432);
    uint32_t id = host_zone(d);
    int32_t n = ucal_getHostTimeZone(iana, 127, &st);
    if (st <= 0 && n > 0 && (n = ucal_getWindowsTimeZoneID(iana, n, win, 127, &st)) > 0 && st <= 0)
        for (int32_t i = 0; i < n; i++) wr16(d + 172 + 2 * (uint64_t)i, win[i]);
    else if (rt_once("GetDynamicTimeZoneInformation"))
        fprintf(stderr, "[as64mac] GetDynamicTimeZoneInformation: no Windows name for the host's zone (ICU status %d)\n", st);
    ret_i32(c, id);
}
static time_t st_secs(uint64_t st) {  // SYSTEMTIME -> seconds, read as UTC
    struct tm t = {.tm_sec = rd16(st + 12), .tm_min = rd16(st + 10), .tm_hour = rd16(st + 8), .tm_mday = rd16(st + 6),
                   .tm_mon = rd16(st + 2) - 1, .tm_year = rd16(st) - 1900};
    return timegm(&t);
}
static time_t rule_secs(uint64_t r, int year) {  // a rule's wall-clock instant in `year`, read as UTC
    if (rd16(r)) return st_secs(r);  // absolute form: that date only
    int mon0 = rd16(r + 2) - 1, dow = rd16(r + 4), nth = rd16(r + 6);
    struct tm first = {.tm_mday = 1, .tm_mon = mon0, .tm_year = year - 1900};
    time_t f = timegm(&first);
    gmtime_r(&f, &first);
    int day = 1 + (dow - first.tm_wday + 7) % 7 + 7 * (nth - 1);
    while (day > month_days(year, mon0)) day -= 7;
    struct tm t = {.tm_sec = rd16(r + 12), .tm_min = rd16(r + 10), .tm_hour = rd16(r + 8), .tm_mday = day, .tm_mon = mon0, .tm_year = year - 1900};
    return timegm(&t);
}
// SystemTimeToTzSpecificLocalTime(zone (NULL: the current one), &utc, &local) with the zone's own rules.
HOST(kernel32, SystemTimeToTzSpecificLocalTime) {
    uint8_t here[TZ_SIZE];
    uint64_t tz = ARG(0) ? ARG(0) : (host_zone((uint64_t)(uintptr_t)here), (uint64_t)(uintptr_t)here), utc = ARG(1);
    if (!utc || !ARG(2) || rd16(utc + 2) < 1 || rd16(utc + 2) > 12) return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
    int32_t bias = (int32_t)rd32(tz + TZ_BIAS), sb = (int32_t)rd32(tz + TZ_STD_BIAS), db = (int32_t)rd32(tz + TZ_DST_BIAS);
    time_t u = st_secs(utc);
    int32_t off = bias + sb;
    if (rd16(tz + TZ_DST_DATE + 2)) {
        time_t ls = u - (time_t)bias * 60;
        struct tm y;
        gmtime_r(&ls, &y);
        time_t on = rule_secs(tz + TZ_DST_DATE, y.tm_year + 1900) + (time_t)(bias + sb) * 60;   // given in standard time
        time_t end = rule_secs(tz + TZ_STD_DATE, y.tm_year + 1900) + (time_t)(bias + db) * 60;  // given in daylight time
        int dst = on < end ? u >= on && u < end : !(u >= end && u < on);  // southern zones: DST spans the new year
        if (dst) off = bias + db;
    }
    time_t l = u - (time_t)off * 60;
    struct tm t;
    gmtime_r(&l, &t);
    wr_systemtime(ARG(2), &t, rd16(utc + 14));
    ret_i32(c, 1);
}
HOST(kernel32, CompareFileTime) {
    uint64_t a = rd64(ARG(0)), b = rd64(ARG(1));
    ret_i32(c, a < b ? 0xffffffffu : a > b);
}
HOST(kernel32, DosDateTimeToFileTime) {  // (date, time, &filetime); local fields taken as they are (no time zone)
    uint32_t d = (uint32_t)ARG(0) & 0xffff, t = (uint32_t)ARG(1) & 0xffff;
    struct tm tm = {.tm_year = (int)(d >> 9) + 80, .tm_mon = (int)((d >> 5) & 15) - 1, .tm_mday = (int)(d & 31),
                    .tm_hour = (int)(t >> 11), .tm_min = (int)((t >> 5) & 63), .tm_sec = (int)(t & 31) * 2};
    if (tm.tm_mon < 0 || tm.tm_mon > 11 || !tm.tm_mday || tm.tm_hour > 23 || tm.tm_min > 59 || tm.tm_sec > 59)
        return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
    wr64(ARG(2), ((uint64_t)timegm(&tm) + FILETIME_UNIX_EPOCH_SECS) * 10000000);
    ret_i32(c, 1);
}

// GetDiskFreeSpaceExW(directory, &free to the caller, &total, &total free) (AS64 1.1.0 Diagnostics): the host volume
// holding the directory (Z: is the host root). Another drive fails with ERROR_PATH_NOT_FOUND, as a missing drive does.
HOST(kernel32, GetDiskFreeSpaceExW) {
    char host[PATH_MAX];
    struct statvfs v;
    if (!ARG(0)) strcpy(host, ".");
    else if (!path_w(ARG(0), host, sizeof host)) return set_last_error(c, ERROR_PATH_NOT_FOUND), ret_i32(c, 0);
    if (statvfs(host, &v)) return set_last_error(c, path_error(host, errno)), ret_i32(c, 0);
    uint64_t f = (uint64_t)v.f_frsize;
    if (ARG(1)) wr64(ARG(1), v.f_bavail * f);
    if (ARG(2)) wr64(ARG(2), v.f_blocks * f);
    if (ARG(3)) wr64(ARG(3), v.f_bfree * f);
    ret_i32(c, 1);
}
// DeviceIoControl(handle, code, in, in size, out, out size, &returned, overlapped). Its one caller (AS64 1.1.0
// Diagnostics DriveText: IOCTL_STORAGE_QUERY_PROPERTY's seek penalty on \\.\X:) only gets here with a volume handle,
// which CreateFileW never gives (\\.\ devices aren't mapped), so every handle is refused as Windows refuses a file's.
// shortcut: no device controls; the drive's HDD/SSD note is left out of the log. Upgrade if a caller needs one.
HOST(kernel32, DeviceIoControl) {
    if (ARG(6)) wr32(ARG(6), 0);
    set_last_error(c, 1);  // ERROR_INVALID_FUNCTION
    ret_i32(c, 0);
}
