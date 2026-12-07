// The as64mac launcher (adapted from ~/mow4mac/runtime/main.c): map as64.exe from the game directory, set up the guest
// process and main thread, bind imports to host thunks, run the TLS callbacks and then the exe's entry point
// (CpuGate -> wWinMainCRTStartup -> __scrt_common_main_seh -> wWinMain).
//   as64mac [args]       (game files from $AS64_DIR, default <repo>/game; args go to the game)
//   AS64MAC_TRACE=1      log every host import call to stderr
//   AS64MAC_TRACE=a,b    only the imports whose dll!name contains a or b
//   AS64MAC_LOG=<path>   where stderr is also written (default: the game's log folder, as64mac.log); 0: nowhere
//   AS64MAC_ICPROF=<file> write indirect-call (site, target) counts at exit (a lift with AS64MAC_ICPROF_BUILD=1)
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "hle.h"
#include "host.h"
#include "proc.h"
#include "rt.h"

enum { DLL_PROCESS_DETACH = 0, DLL_PROCESS_ATTACH = 1 };
#define EXE_BASE 0x140000000ull
#define EXE_ENTRY 0x140f947e0ull  // CpuGate; as64.exe AS64 1.2.15
#define EXIT_RET 0x0badf00d0badf00dull

void crt_init(int argc, char **argv, const char *exe_path);  // kernel32.c: command line, module path
uint64_t crt_alias(const char *dll, const char *name);       // crt_dll.c: DLL CRT import -> as64.exe's static CRT
void lazy_dll_init(const char *game_dir);                     // lazy_dll.c
void lazy_dll_detach(CPU *c);

// The game's DLLs that are recompiled guest code (tools/pe.py bases), in load order: a DLL after the ones it imports.
static const struct { const char *dll; uint64_t base; } DLLS[] = {
    {"icudt77.dll", 0x150800000ull},  // data only (icudt77_dat)
    {"icuuc77.dll", 0x150000000ull},
    {"icuin77.dll", 0x150400000ull},
    {"mss64.dll", 0x14a000000ull},  // Miles Sound System, recompiled (its providers in game/mss: lazy_dll.c)
};
enum { NDLLS = sizeof DLLS / sizeof *DLLS };

// ExitProcess (kernel32_proc.c): as the Windows loader at process exit, the exe's TLS callbacks then each DLL's
// DllMain(base, DLL_PROCESS_DETACH, nonzero: the process is ending) in reverse load order, on the exiting thread.
static uint64_t *DLL_ENTRY;
static void process_detach(CPU *c) {
    rt_tls_callbacks(c, DLL_PROCESS_DETACH);
    lazy_dll_detach(c);  // dynamically loaded DLLs first: they were loaded after the static ones
    for (int i = NDLLS - 1; i >= 0; i--)
        if (DLL_ENTRY[i]) {
            uint64_t a[3] = {DLLS[i].base, DLL_PROCESS_DETACH, 1};
            call_guest(c, DLL_ENTRY[i], 3, a);
        }
}

// stderr also goes to a file, so a session played from a terminal (or Finder) keeps its runtime log: the game's own
// log folder, as64mac.log (the previous three kept as as64mac.prev.log, .prev2, .prev3). File lines start with the time
// since start in game.log's form, [hh:mm:ss], so the two logs line up. Unbuffered: a crash loses nothing written.
static int LOG_FD = -1, LOG_BOL = 1;
static double LOG_T0;
static double log_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static int log_write(void *cookie, const char *buf, int n) {  // under stderr's FILE lock
    (void)cookie;
    for (int done = 0; done < n;) { ssize_t w = write(2, buf + done, n - done); if (w <= 0) break; done += (int)w; }
    for (int i = 0; i < n;) {
        if (LOG_BOL) {
            char ts[16];
            int t = (int)(log_now() - LOG_T0);
            write(LOG_FD, ts, snprintf(ts, sizeof ts, "[%02d:%02d:%02d] ", t / 3600, t / 60 % 60, t % 60));
        }
        const char *nl = memchr(buf + i, '\n', n - i);
        int end = nl ? (int)(nl - buf) + 1 : n;
        write(LOG_FD, buf + i, end - i);
        LOG_BOL = nl != NULL, i = end;
    }
    return n;
}
// macOS's perror writes to fileno(stderr), which the log's funopen stream doesn't have: it would print nothing at
// all. This one (bound by the runtime's own perror calls: rt.c, proc.c, main.c) goes through stderr.
void perror(const char *s) {
    int e = errno;
    fprintf(stderr, "%s%s%s\n", s && *s ? s : "", s && *s ? ": " : "", strerror(e));
}
static void log_open(void) {
    const char *e = getenv("AS64MAC_LOG");
    if (e && !strcmp(e, "0")) return;
    char dir[4096], path[4096], prev[4096];
    snprintf(dir, sizeof dir, "%s/Documents/My Games/men of war - assault squad 2/log", getenv("HOME"));
    if (e && *e) snprintf(path, sizeof path, "%s", e);
    else {
        mkdir(dir, 0755);  // (exists once the game has run; the parents are the game's)
        snprintf(path, sizeof path, "%s/as64mac.log", dir);
        // Keep the last four runs: as64mac.log -> .prev.log -> .prev2.log -> .prev3.log (one .prev lost a match's log).
        char older[4096];
        for (int k = 3; k >= 2; k--) {
            snprintf(older, sizeof older, "%s/as64mac.prev%d.log", dir, k);
            if (k == 2) snprintf(prev, sizeof prev, "%s/as64mac.prev.log", dir);
            else snprintf(prev, sizeof prev, "%s/as64mac.prev%d.log", dir, k - 1);
            rename(prev, older);
        }
        snprintf(prev, sizeof prev, "%s/as64mac.prev.log", dir);
        rename(path, prev);
    }
    LOG_FD = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (LOG_FD < 0) { fprintf(stderr, "[as64mac] log %s: not opened\n", path); return; }
    LOG_T0 = log_now();
    FILE *f = funopen(NULL, NULL, log_write, NULL, NULL);
    if (!f) return;
    setvbuf(f, NULL, _IONBF, 0);
    stderr = f;
    time_t now = time(NULL);
    char when[64];
    strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", localtime(&now));
    fprintf(stderr, "[as64mac] started %s, log %s\n", when, path);
}

// shortcut: stdio and the profile writer in a signal handler aren't async-signal-safe; profiling runs only, a real
// fix (a flag the main loop polls) when profiles must come from runs that end some other way
static void on_alarm(int sig) { rt_exit_flush(); _exit(128 + sig); }
int main(int argc, char **argv) {
    log_open();
    const char *dir = getenv("AS64_DIR");
    char defdir[4096], path[4096];
    if (!dir || !*dir) {
        // the virtual game root (tools/make_game_root.sh): AS64 + links to the vanilla AS2 data it reads; <repo>/game
        if (!side_file("../game", defdir, sizeof defdir)) {
            fprintf(stderr, "[as64mac] no game folder next to the build: run tools/make_game_root.sh or set AS64_DIR\n");
            return 1;
        }
        dir = defdir;
    }
    snprintf(path, sizeof path, "%s/as64.exe", dir);
    const char *icprof = getenv("AS64MAC_ICPROF");
    if (icprof && *icprof) rt_icprof(icprof);
    atexit(rt_exit_flush);  // a return from main; ExitProcess calls it itself
#ifndef AS64MAC_PGO_GEN
    if (icprof && *icprof)
#endif
        signal(SIGALRM, on_alarm);  // build/mission/run.sh ends a run with SIGALRM: profiles are written first
    const char *trace = getenv("AS64MAC_TRACE");
    rt_trace = trace && *trace && strcmp(trace, "0");
    if (rt_trace && strcmp(trace, "1")) rt_trace_filter = trace;

    rt_init();
    uint64_t entry = rt_map_pe(path, EXE_BASE);
    if (entry != EXE_ENTRY) {  // the recompiled code is for one specific build of the game
        fprintf(stderr, "%s: entry point %#llx, expected %#llx (not AS64 1.2.15?)\n", path, (unsigned long long)entry,
                (unsigned long long)EXE_ENTRY);
        return 2;
    }
    static uint64_t dll_entry[NDLLS];
    for (int i = 0; i < NDLLS; i++) {
        char p[4096];
        snprintf(p, sizeof p, "%s/%s", dir, DLLS[i].dll);
        dll_entry[i] = rt_map_pe(p, DLLS[i].base);
        rt_register_module(DLLS[i].dll, DLLS[i].base);
    }
    rt_process_init(EXE_BASE);
    for (int i = 0; i < NDLLS; i++) rt_tls_module(DLLS[i].base, NULL);  // ICU: 8-byte blocks, no callbacks
    static CPU c;
    rt_thread_init(&c);
    seh_thread_signal_stack();
    rt_import_alias = crt_alias;
    int slots = rt_bind_imports(EXE_BASE);
    for (int i = 0; i < NDLLS; i++) slots += rt_bind_imports(DLLS[i].base);
    crt_init(argc, argv, path);
    lazy_dll_init(dir);
    if (chdir(dir)) { perror(dir); return 2; }  // the game finds its data relative to its own directory
    if (rt_trace) fprintf(stderr, "[as64mac] mapped %s, bound %d import slots (%d direct), entry %#llx\n", path, slots, rt_imp_bound,
                          (unsigned long long)entry);

    // the /GS cookies were set by rt_map_pe from each image's load config, as the Windows loader does
    // As the Windows loader: DllMain(base, DLL_PROCESS_ATTACH, nonzero for a static load) of each DLL in load order,
    // then the exe's TLS callbacks, then its entry point.
    for (int i = 0; i < NDLLS; i++) {
        if (!dll_entry[i]) continue;
        uint64_t a[3] = {DLLS[i].base, DLL_PROCESS_ATTACH, 1};
        if (!(uint32_t)call_guest(&c, dll_entry[i], 3, a)) { fprintf(stderr, "%s: DllMain failed\n", DLLS[i].dll); return 2; }
    }
    rt_tls_callbacks(&c, DLL_PROCESS_ATTACH);
    DLL_ENTRY = dll_entry, rt_process_detach = process_detach;
    // The entry point takes no arguments; it returns only if the CRT's exit path does.
    c.rsp -= 8;
    wr64(c.rsp, EXIT_RET);
    guest_call(&c, entry);
    fprintf(stderr, "[as64mac] entry point returned %#llx\n", (unsigned long long)c.rax);
    return (int)c.rax;
}
