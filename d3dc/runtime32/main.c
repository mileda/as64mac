// The mina4mac launcher: map noita.exe and the recompiled DLLs (msvcp120.dll) from the game directory, set
// up the guest process and main thread, bind imports (to recompiled DLLs' exports, otherwise to host
// thunks), run the DLLs' entry points (DllMain) and then the exe's recompiled entry point.
//   mina4mac [args]     (game files from $NOITA_DIR, default build/game; args go to the game)
//   MINA4MAC_TRACE=1    log every host import call to stderr
//   MINA4MAC_TRACE=a,b  only the imports whose dll!name contains a or b (e.g. SDL_SetWindow,glViewport)
//   MINA4MAC_COUNT_IMPORTS=<file>   write per-import call counts to <file> at exit
//   MINA4MAC_ICPROF=<file>          write indirect-call (site, target) counts at exit or SIGTERM (--icprof builds)
//   MINA4MAC_JOBLOG=<file>          log the job system (worker jobs, main-thread waits), see joblog.c
//   MINA4MAC_CPUS, MINA4MAC_QOS, MINA4MAC_YIELD   scheduling knobs, see sched.h
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "host.h"
#include "joblog.h"
#include "msvcr120.h"
#include "proc.h"
#include "rt.h"
#include "sched.h"

enum { EXE_BASE = 0x400000, EXE_ENTRY = 0xc0a184, EXIT_RET = 0x0badf000 };  // mowas_2.exe (Oct 2019 Steam build, SteamStub removed)

// Recompiled DLLs, in load order, at their bases from tools/pe.py MODULES.
// MoW AS2 links its CRT statically; ICU 56 is recompiled (its data DLL is only mapped: entry == base, no DllMain).
// optin: loaded only when that environment variable is set (not 0) until the recompiled DLL is verified; without it
// the game's imports of the DLL go to the host versions (xvid.c: VideoToolbox; D3DCompile: none).
typedef struct { const char *file; uint32_t base, entry; const char *optin; } Dll;
static const Dll DLLS[] = {
    {"icudt56.dll", 0x18500000, 0x18500000, NULL},
    {"icuuc56.dll", 0x18000000, 0x180e4fea, NULL},
    {"icuin56.dll", 0x18200000, 0x1837226d, NULL},
    {"xvidcore.dll", 0x19d00000, 0x19d704f1, NULL},          // Xvid 1.1 (MPEG-4 ASP, B-VOPs); default since 2026-11-17 (menu video 30 fps, t_1ui)
    {"d3dcompiler_47.dll", 0x17000000, 0x1730e737, NULL},    // D3DCompile: on-demand shader permutations (default since 2026-11-17: selftest 26/26 byte-identical)
};
enum { NDLLS = sizeof DLLS / sizeof *DLLS, DLL_PROCESS_ATTACH = 1 };

#ifdef MINA4MAC_PGO_GEN
// The instrumented build (tools/build_all.py --pgo gen) writes its profile at exit, but perfbench stops the game
// with SIGTERM: write it from the handler too. Guest threads keep counting meanwhile; the profile is a sample.
int __llvm_profile_write_file(void);
static void pgo_term(int sig) {
    (void)sig;
    __llvm_profile_write_file();
    _exit(0);
}
#endif

static void icprof_term(int sig) {  // perfbench stops the game with SIGTERM
    (void)sig;
    rt_icprof_write();
    _exit(0);
}

// MOW4MAC_XVID_LOG=1: once a second, how many frames of each VOP type xvid_decore output (checks B-VOPs decode
// and the video frame rate). Hooked before binding, so the game's bound import reaches the hook.
void d3dc_selftest(CPU *c, uint32_t base, const char *list);
static GuestFn XVID_DECORE;
static void xvid_log(CPU *c) {
    static uint32_t n[6];
    static double t0;
    uint32_t opt = rd32(c->esp + 8), st = rd32(c->esp + 16);
    XVID_DECORE(c);
    if (opt != 2 || !st) return;
    int t = (int)rd32(st + 4) + 1;  // VOL -1, nothing 0, I 1, P 2, B 3, S 4
    if (t >= 0 && t < 6) n[t]++;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    double now = ts.tv_sec + ts.tv_nsec * 1e-9;
    if (now - t0 < 1) return;
    if (t0) fprintf(stderr, "[mow4mac] xvid: %.2f s: VOL %u, none %u, I %u, P %u, B %u, S %u\n", now - t0, n[0], n[1], n[2], n[3], n[4], n[5]);
    t0 = now, memset(n, 0, sizeof n);
}

int main(int argc, char **argv) {
#ifdef MINA4MAC_PGO_GEN
    signal(SIGTERM, pgo_term);
#endif
    const char *dir = getenv("MOW_DIR");
    char defdir[4096];
    if (!dir || !*dir) {
        snprintf(defdir, sizeof defdir, "%s/Games/Men of War Assault Squad 2", getenv("HOME"));
        dir = defdir;
    }
    char path[4096];
    snprintf(path, sizeof path, "%s/mowas_2.unpacked.exe", dir);
    const char *trace = getenv("MINA4MAC_TRACE");
    rt_trace = trace && *trace && strcmp(trace, "0");
    if (rt_trace && strcmp(trace, "1")) rt_trace_filter = trace;
    const char *counts = getenv("MINA4MAC_COUNT_IMPORTS");
    if (counts && *counts) rt_count_imports(counts);
    const char *icprof = getenv("MINA4MAC_ICPROF");
    if (icprof && *icprof) {
        rt_icprof(icprof);
        signal(SIGTERM, icprof_term);
    }

    Dll use[NDLLS];
    int ndlls = 0, xvid_new = 0;
    for (int i = 0; i < NDLLS; i++) {
        const char *on = DLLS[i].optin ? getenv(DLLS[i].optin) : "1";
        if (!on || !*on || *on == '0') continue;
        use[ndlls++] = DLLS[i];
        xvid_new |= !strcmp(DLLS[i].file, "xvidcore.dll");
    }
    sched_init();
    rt_init();
    uint32_t entry = rt_map_pe(path, EXE_BASE);
    if (entry != EXE_ENTRY) {  // the recompiled code is for one specific build of the game
        fprintf(stderr, "%s: entry point %#x, expected %#x (a different mowas_2.exe build?)\n", path, entry, EXE_ENTRY);
        return 2;
    }
    for (int i = 0; i < ndlls; i++) {
        char dll[4096];
        snprintf(dll, sizeof dll, "%s/%s", dir, use[i].file);
        if (rt_map_pe(dll, use[i].base) != use[i].entry) {
            fprintf(stderr, "%s: unexpected entry point (a different build?)\n", dll);
            return 2;
        }
        rt_register_module(use[i].file, use[i].base);
    }
    rt_process_init(EXE_BASE);
    CPU c = {.fpu_cw = 0x27f};  // Windows default: 53-bit precision, round-to-nearest, all masked
    rt_thread_init(&c);
    const char *xl = getenv("MOW4MAC_XVID_LOG");
    if (xvid_new && xl && *xl && *xl != '0') XVID_DECORE = rt_hook(rt_export(0x19d00000, "xvid_decore"), xvid_log);
    int slots = rt_bind_imports(EXE_BASE);
    for (int i = 0; i < ndlls; i++) slots += rt_bind_imports(use[i].base);
    joblog_init(EXE_BASE);
    crt_init(argc, argv);
    if (chdir(dir)) { perror(dir); return 2; }  // the game finds data/ etc. relative to its own directory
    if (rt_trace) fprintf(stderr, "[mina4mac] mapped %s, bound %d import slots, entry %#x\n", path, slots, entry);

    for (int i = 0; i < ndlls; i++) {  // DllMain(hinstDLL, DLL_PROCESS_ATTACH, lpReserved)
        if (use[i].entry == use[i].base) continue;  // a resource-only DLL
        uint32_t args[] = {use[i].base, DLL_PROCESS_ATTACH, 1};  // non-NULL: a static load
        if (rt_trace) fprintf(stderr, "[mina4mac] %s DllMain\n", use[i].file);
        if (!call_guest(&c, use[i].entry, 3, args)) {
            fprintf(stderr, "%s: DllMain failed\n", use[i].file);
            return 2;
        }
    }

    const char *st = getenv("MOW4MAC_D3DC_SELFTEST");  // d3dcompiler.c: recompile shipped shaders, compare, exit
    for (int i = 0; st && *st && i < ndlls; i++)
        if (!strcmp(use[i].file, "d3dcompiler_47.dll")) d3dc_selftest(&c, use[i].base, st);

    // The entry point takes no arguments; it returns only if the CRT's exit path does.
    c.esp -= 4;
    wr32(c.esp, EXIT_RET);
    guest_call(&c, entry);
    fprintf(stderr, "[mina4mac] entry point returned %#x\n", c.eax);
    return (int)c.eax;
}
