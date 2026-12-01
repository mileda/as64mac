// mowas_2.exe's remaining third-party and system DLLs, as stand-ins good enough to boot:
// Steam (offline), OpenMP (thread pool), Winsock on BSD sockets,
// IPHLPAPI, GDI32, ole32, shell32, dbghelp (xvidcore.dll is recompiled).
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <mach-o/dyld.h>

#include "heap.h"
#include "hle.h"
#include "host.h"
#include "proc.h"
#include "steam_bridge.h"

static void set_error(CPU *c, uint32_t e) { wr32(c->fs_base + TEB_LAST_ERROR, e); }

// ---- Steam: not running. SteamAPI_Init fails; the interface accessors return dummies. ----------------------------
// A deliberate stub logs its first call (kernel32.c stub_log), so a run log lists the stubs the game reached.
void stub_log(const char *what, uint32_t from);
#define STUB(what) do { static int once_; if (!__atomic_exchange_n(&once_, 1, __ATOMIC_RELAXED)) stub_log(what, rd32(argp - 4)); } while (0)
// MOW4MAC_STEAM=1: SteamAPI_Init tries the native library (steam_bridge.c); if it works, the bridged interfaces
// (User, Friends, UserStats, Apps, Utils) go to every caller and callbacks are delivered. Unset: all offline.
HOST_CDECL(steam_api, SteamAPI_Init) {
    int on = steam_bridge_init();
    if (!on) fprintf(stderr, "[mow4mac] SteamAPI_Init: offline\n");
    ret_i32(c, on);
}
HOST_CDECL(steam_api, SteamAPI_IsSteamRunning) { ret_i32(c, steam_bridge_running()); }
HOST_CDECL(steam_api, SteamAPI_Shutdown) { steam_bridge_shutdown(); }
HOST_CDECL(steam_api, SteamAPI_RunCallbacks) { steam_bridge_run(c); }
HOST_CDECL(steam_api, SteamGameServer_RunCallbacks) { steam_bridge_gs_run(c); }
HOST_CDECL(steam_api, SteamGameServer_Shutdown) { steam_bridge_gs_shutdown(); }
// The old SDK's (unIP, usSteamPort, usGamePort, usQueryPort, eServerMode, pchVersionString): the host of an internet
// game runs a game server in its own process (0x566060). Offline (bridge off): fails, as before.
HOST_CDECL(steam_api, SteamGameServer_Init) {
    ret_i32(c, steam_bridge_on() && steam_bridge_gs_init(ARG(0), (uint16_t)ARG(2), (uint16_t)ARG(3), (int)ARG(4), ARG_STR(5)));
}
// (CCallbackBase *, int iCallback) / (CCallbackBase *, SteamAPICall_t): recorded even before SteamAPI_Init (the
// game's CCallback members register in their constructors).
HOST_CDECL(steam_api, SteamAPI_RegisterCallback) {
    if (steam_bridge_wanted()) steam_bridge_register(ARG(0), (int)ARG(1));
    else STUB("steam_api!SteamAPI_RegisterCallback: Steam offline, never called back");
}
HOST_CDECL(steam_api, SteamAPI_UnregisterCallback) { if (steam_bridge_wanted()) steam_bridge_unregister(ARG(0)); }
HOST_CDECL(steam_api, SteamAPI_RegisterCallResult) {
    if (steam_bridge_wanted()) steam_bridge_register_result(ARG(0), ARG_I64(1));
    else STUB("steam_api!SteamAPI_RegisterCallResult: Steam offline, never called back");
}
HOST_CDECL(steam_api, SteamAPI_UnregisterCallResult) { if (steam_bridge_wanted()) steam_bridge_unregister_result(ARG(0), ARG_I64(1)); }
HOST_CDECL(steam_api, SteamAPI_SetMiniDumpComment) {}
HOST_CDECL(steam_api, SteamAPI_WriteMiniDump) {}
// The interface accessors: the game calls some of them without checking for NULL (e.g. SteamUserStats at 0x5b3680,
// "no function at 0" in the menu), so those callers get an object whose every method
// fails: 0 / false, "" for the methods returning a string, and a zeroed CSteamID (or struct) for those returning one
// through a hidden pointer. thiscall methods pop their own arguments, so each slot names its byte count. The tables are
// read from the shipped steam_api.dll's flat API wrappers (SteamAPI_ISteamX_Method: vtable offset, bytes pushed), i.e.
// SteamUser018, SteamFriends015, SteamUtils007, STEAMAPPS007, STEAMUSERSTATS011, STEAMUGC007, STEAMREMOTESTORAGE013, ...
// Slot tokens: N = return 0, sN = return "", hN:S = zero S bytes at the hidden return pointer (first stack arg), return it.
static uint32_t STEAM_EMPTY;  // ""
// MOW4MAC_STEAM_SITES=1 logs every distinct call site of an accessor or a dummy method once (build/fg/steam_sites.py
// maps them to features; docs/FEATURE_GATES.md).
static int steam_site_new(uint32_t ra) {
    static int on = -1;
    static uint32_t seen[4096];
    if (on < 0) on = getenv("MOW4MAC_STEAM_SITES") != NULL;
    if (!on) return 0;
    for (uint32_t i = (ra * 2654435761u) >> 20;; i = (i + 1) & 4095) {
        uint32_t v = __atomic_load_n(&seen[i], __ATOMIC_RELAXED);
        if (v == ra) return 0;
        if (!v && __atomic_compare_exchange_n(&seen[i], &v, ra, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return 1;
        if (v == ra) return 0;
    }
}
#define STEAM_M do { STUB("steam_api: a method of an offline Steam interface object (0, \"\" or a zeroed result)"); \
    if (steam_site_new(rd32(argp - 4))) fprintf(stderr, "[mow4mac] steam site: method %s from %#x\n", __func__, rd32(argp - 4)); } while (0)
#define SRET0(n) HOST(steam_api, r##n, "steam::" #n, n) { STEAM_M; ret_i64(c, 0); }
#define SRETS(n) HOST(steam_api, s##n, "steam::s" #n, n) { STEAM_M; ret_i32(c, STEAM_EMPTY); }
#define SRETH(n, s) HOST(steam_api, h##n##_##s, "steam::h" #n ":" #s, n) { STEAM_M; if (ARG(0)) memset(P(ARG(0)), 0, s); ret_i32(c, ARG(0)); }
SRET0(0) SRET0(4) SRET0(8) SRET0(12) SRET0(16) SRET0(20) SRET0(24) SRET0(28) SRET0(32) SRET0(36)
SRETS(0) SRETS(4) SRETS(8) SRETS(12) SRETS(20)
SRETH(4, 8) SRETH(8, 8) SRETH(12, 8) SRETH(16, 8) SRETH(20, 2) SRETH(20, 13)
static const char *const STEAM_VT[S_N] = {
    "0 0 0 0 s0 s0 4 4 4 0 0 20 4 4 4 8 4 12 12 4 h4:8 s4 12 0",
    "0 0 0 4 8 4 16 8 4 h20:2 28 4 h20:13 28 16 16",
    "s0 4 0 4 h12:8 8 8 s8 12 s12 8 s8 0 4 s4 4 12 12 0 h8:8 s8 s8 20 8 8 h16:8 16 12 4 12 4 8 8 8 8 8 8 12 8 h12:8 8 "
    "h16:8 0 8 0 s12 8 s12 8 12 0 h8:8 8 8 8 8 8 h16:8 12 28 16 8 8 8 4 12 24 8 8 4",
    "24 4 4 4 4 4 0 0 0 0 h4:8 0 4 4 4 4 4 4 4 0 8 4 4 4 16 h4:8 8 16 12 16 8 4 12 16 0 0 0 16 16 4 4 0 8 8",
    "4 0 0 8 4 12 12 4 4 4 4 12 8 8 8 8 12 8 12 12 12 8 8 8 4 4 4 16 4 12 28 16 8 8 8 8",
    "8 12 8 12 12 8 8 4 4 12 16 8 12 16 4 8 16 4 4 16 8 8 8 8 8",
    "4 12 4 12 4 4 12 12 16 16 4 8 12 16 28 24 0 8 36 0 8 16",
    "0 28 24 20 0 12 12 8 4 4 4 8 h8:8 8 8 8 16 8 h16:8 s12 16 8 28 12 s20 16 16 28 8 24 20 12 8 12 12 h12:8 16 16",
    "24 8 20 8 8 12 12 4 16 20 12 8 8 16 8 16 12 20 20 12 4 4",
    "12 12 12 12 16 4 4 4 8 4 16 8 8 4 4 4 4 4 0 s8 8 0 0 4 12 16 24 24 0 4 32 8 12 12 12 12 12 12 8 12 8 4 8 4 8 12 8 "
    "12 8 20 36 12 8 24 16",
    "28 20 8 8 16 20 20 20 20 12 28 12 32 8 12 12 12 12 12 12 12 12 12 12 12 12 12 12 16 12 8 12 12 12 12 12 12 12 12 12 "
    "12 16 12 16 12 8 12 12 8 8 0 8 8 24 16 12 8 4",
    "0 0 h4:8 28 8 16 8 0 0 12 36 24 0 12 16 8 4 12 0 16 8 12 8 0 4",
    "0 8 8 8 8 16 8 4 4 12 0 4 s8 12 0 s4 8 16 16 16 20 4 12 4 s8 8 8 8 20 16 24 24 16 0 0 16 20 8 4 8 8 12 12",
    "0 0 0 0 s0 12 12 8 0 0 4 12 8 24 0 0 4 0 0 4 20 0 8 0 0 8",
    "24 8 20 8 8 12 12 4 16 20 12 8 8 16 8 16 12 20 20 12 4 4",  // SteamGameServerNetworking (= SteamNetworking005)
};
// SteamApps answers from the DLCs the user owns: `steam_dlc.txt` next to the executable (app ids, generated from the
// user's Steam appmanifest_244450.acf "dlcappid" entries). The game builds its DLC table from GetDLCCount /
// BGetDLCDataByIndex (0x583ee0) and gates content on it, e.g. the "AI Player" lobby slots on 357760 (0x5843a0).
static uint32_t DLC[32], NDLC = (uint32_t)-1;
static void dlc_load(void) {
    if (NDLC != (uint32_t)-1) return;
    NDLC = 0;
    char path[1024]; uint32_t n = sizeof path;
    if (_NSGetExecutablePath(path, &n)) return;
    char *slash = strrchr(path, '/');
    if (!slash || (size_t)(slash - path) + 16 > sizeof path) return;
    strcpy(slash + 1, "steam_dlc.txt");
    FILE *f = fopen(path, "r");
    if (!f) { fprintf(stderr, "[mow4mac] steam: no %s, no DLCs\n", path); return; }
    unsigned id;
    while (NDLC < 32 && fscanf(f, "%u", &id) == 1) DLC[NDLC++] = id;
    fclose(f);
    fprintf(stderr, "[mow4mac] steam: %u owned DLC(s) from %s\n", NDLC, path);
}
static int dlc_owned(uint32_t id) { dlc_load(); for (uint32_t i = 0; i < NDLC; i++) if (DLC[i] == id) return 1; return 0; }
static uint32_t steam_str(const char *s) { uint32_t a = heap_alloc(strlen(s) + 1); memcpy(P(a), s, strlen(s) + 1); return a; }
HOST(steam_api, apps_true, "steam::apps_true", 0) { ret_i32(c, 1); }
HOST(steam_api, apps_lang, "steam::apps_lang", 0) { static uint32_t s; if (!s) s = steam_str("english"); ret_i32(c, s); }
HOST(steam_api, apps_owned, "steam::apps_owned", 4) { ret_i32(c, ARG(0) == 244450 || dlc_owned(ARG(0))); }
HOST(steam_api, apps_dlccount, "steam::apps_dlccount", 0) { dlc_load(); ret_i32(c, NDLC); }
HOST(steam_api, apps_dlcdata, "steam::apps_dlcdata", 20) {  // (index, AppId_t*, bool *available, char *name, int size)
    dlc_load();
    uint32_t i = ARG(0);
    if (i >= NDLC) { ret_i32(c, 0); return; }
    if (ARG(1)) wr32(ARG(1), DLC[i]);
    if (ARG(2)) wr8(ARG(2), 1);
    if (ARG(3) && (int32_t)ARG(4) > 0) snprintf((char *)P(ARG(3)), ARG(4), "%u", DLC[i]);
    ret_i32(c, 1);
}
static pthread_mutex_t STEAM_LOCK = PTHREAD_MUTEX_INITIALIZER;
static uint32_t steam_iface(int i) {
    static uint32_t objs[2][S_N];
    int on = steam_bridge_on() && steam_bridge_iface(i);
    uint32_t *obj = objs[on];  // the offline object stays as it was for callers that got it before SteamAPI_Init
    pthread_mutex_lock(&STEAM_LOCK);
    if (!STEAM_EMPTY) STEAM_EMPTY = heap_alloc(4), wr32(STEAM_EMPTY, 0);
    if (!obj[i]) {
        uint32_t vt = heap_alloc(4 * 80), n = 0;
        char tok[16];
        for (const char *p = STEAM_VT[i]; sscanf(p, "%15s", tok) == 1; p = strchr(p, ' ') ? strchr(p, ' ') + 1 : "", n++) {
            char name[32];
            snprintf(name, sizeof name, "steam::%s", tok);
            wr32(vt + 4 * n, rt_thunk("steam_api.dll", name));
        }
        if (i == S_APPS) {  // BIsSubscribed, languages, BIsSubscribedApp, BIsDlcInstalled, GetDLCCount, BGetDLCDataByIndex
            static const struct { int slot; const char *name; } A[] = {{0, "steam::apps_true"}, {4, "steam::apps_lang"},
                {5, "steam::apps_lang"}, {6, "steam::apps_owned"}, {7, "steam::apps_owned"}, {10, "steam::apps_dlccount"},
                {11, "steam::apps_dlcdata"}};
            for (unsigned k = 0; k < sizeof A / sizeof *A; k++) wr32(vt + 4 * A[k].slot, rt_thunk("steam_api.dll", A[k].name));
        }
        if (on) steam_bridge_patch(i, vt);
        obj[i] = heap_alloc(4), wr32(obj[i], vt);
    }
    pthread_mutex_unlock(&STEAM_LOCK);
    return obj[i];
}
// A caller that tests the result (`test eax, eax` right after the call, or after one `mov reg, reg` / `mov reg,
// [ebp+d8]`: 272 of the exe's 857 accessor calls, all of its tested ones) gets NULL, so it sees Steam off and skips its
// Steam path as before (given an object, 0x598c9b goes on with a zero CSteamID and the loading screen hangs); the
// other callers get the dummy.
static int steam_checked(uint32_t ra) {
    uint8_t op = rd8(ra), m = rd8(ra + 1);
    if ((op == 0x8b || op == 0x89) && m >= 0xc0) ra += 2;
    else if (op == 0x8b && (m & 0xc7) == 0x45) ra += 3;
    return rd8(ra) == 0x85 && rd8(ra + 1) == 0xc0;
}
// SteamApps always gets the object (it answers the DLC questions truthfully), checked callers included.
HOST_CDECL(steam_api, SteamApps) { ret_i32(c, steam_iface(S_APPS)); }
#define STEAM_IFACE(n, i) HOST_CDECL(steam_api, n) { \
    STUB("steam_api!" #n ": Steam offline (NULL or a fail-everything object)"); \
    int chk_ = steam_checked(rd32(argp - 4)) && !(steam_bridge_on() && steam_bridge_iface(i)); \
    if (steam_site_new(rd32(argp - 4))) fprintf(stderr, "[mow4mac] steam site: " #n " from %#x -> %s\n", rd32(argp - 4), chk_ ? "NULL" : steam_bridge_on() && steam_bridge_iface(i) ? "bridged" : "dummy"); \
    ret_i32(c, chk_ ? 0 : steam_iface(i)); }
STEAM_IFACE(SteamController, S_CONTROLLER) STEAM_IFACE(SteamFriends, S_FRIENDS)
STEAM_IFACE(SteamHTMLSurface, S_HTML) STEAM_IFACE(SteamHTTP, S_HTTP)
STEAM_IFACE(SteamInventory, S_INVENTORY) STEAM_IFACE(SteamMatchmaking, S_MATCHMAKING)
STEAM_IFACE(SteamNetworking, S_NETWORKING)
// Bridge on: like steam_api.dll, the game-server accessors return NULL until SteamGameServer_Init succeeded
// (0x62cf20 tests it to tell a host from a client). Off: as before.
#define STEAM_GS_IFACE(n, i, off) HOST_CDECL(steam_api, n) { \
    if (steam_bridge_on()) { ret_i32(c, steam_bridge_gs_on() ? steam_iface(i) : 0); return; } \
    STUB("steam_api!" #n ": Steam offline (NULL or a fail-everything object)"); \
    int chk_ = steam_checked(rd32(argp - 4)); \
    if (steam_site_new(rd32(argp - 4))) fprintf(stderr, "[mow4mac] steam site: " #n " from %#x -> %s\n", rd32(argp - 4), chk_ ? "NULL" : "dummy"); \
    ret_i32(c, chk_ ? 0 : steam_iface(off)); }
STEAM_GS_IFACE(SteamGameServer, S_GAMESERVER, S_GAMESERVER) STEAM_GS_IFACE(SteamGameServerNetworking, S_GSNETWORKING, S_NETWORKING)
STEAM_IFACE(SteamRemoteStorage, S_REMOTESTORAGE) STEAM_IFACE(SteamUGC, S_UGC) STEAM_IFACE(SteamUser, S_USER)
STEAM_IFACE(SteamUserStats, S_USERSTATS) STEAM_IFACE(SteamUtils, S_UTILS)

// ---- OpenMP (VCOMP140): a team on a pool of guest threads -----------------------------------------------------
// The exe imports only _vcomp_fork, _vcomp_for_static_simple_init and _vcomp_for_static_end. Its one parallel
// region is DirectXTex's CompressBC_Parallel (fork at 0xc11bc0, body 0xc117a0: `omp parallel for` over the 4x4
// blocks, a shared "failed" flag). Its callers, DirectXTex::Compress (0xc10da0, 0xc10f30), have no call or
// pointer referencing them in the exe, so it is probably never run; the first fork is logged to show otherwise.
// Team size: the performance cores, at most OMP_MAX. MOW4MAC_VCOMP_TEST=1 runs vcomp_selftest (from AIL_startup).
#include <pthread.h>
#include <sys/sysctl.h>
#include "sched.h"
enum { OMP_MAX = 8, OMP_ARGS_MAX = 16 };
static __thread int OMP_NUM, OMP_SIZE = 1;  // the calling thread's number and team size (vcomp's thread data)
static pthread_once_t OMP_ONCE = PTHREAD_ONCE_INIT;
static pthread_mutex_t OMP_M = PTHREAD_MUTEX_INITIALIZER, OMP_BUSY = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t OMP_GO = PTHREAD_COND_INITIALIZER, OMP_DONE = PTHREAD_COND_INITIALIZER;
static int OMP_N = 1;  // team size, the forking thread included
static unsigned OMP_GEN, OMP_LEFT;
static uint32_t OMP_FN, OMP_NARGS, OMP_ARGV[OMP_ARGS_MAX];
static uint16_t OMP_CW;

static void *omp_worker(void *p) {
    CPU c = {.fpu_cw = 0x27f};
    rt_thread_setup(&c, rt_thread_reserve());
    sched_thread_start();
    pthread_setname_np("guest omp");
    OMP_NUM = (int)(intptr_t)p, OMP_SIZE = OMP_N;
    unsigned seen = 0;
    for (;;) {
        pthread_mutex_lock(&OMP_M);
        while (OMP_GEN == seen) pthread_cond_wait(&OMP_GO, &OMP_M);
        seen = OMP_GEN;
        uint32_t fn = OMP_FN, n = OMP_NARGS, a[OMP_ARGS_MAX];
        memcpy(a, OMP_ARGV, sizeof a);
        c.fpu_cw = OMP_CW;
        pthread_mutex_unlock(&OMP_M);
        call_guest(&c, fn, (int)n, a);
        pthread_mutex_lock(&OMP_M);
        if (!--OMP_LEFT) pthread_cond_signal(&OMP_DONE);
        pthread_mutex_unlock(&OMP_M);
    }
    return NULL;
}
static void omp_start(void) {
    int pc = 0;
    size_t sz = sizeof pc;
    if (sysctlbyname("hw.perflevel0.physicalcpu", &pc, &sz, NULL, 0) || pc < 1) pc = (int)sched_ncpu();
    int n = pc < OMP_MAX ? pc : OMP_MAX;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 64 << 20);  // recompiled code keeps its C frames on the host stack (thread.c)
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    OMP_N = n;  // read by the workers before their first region
    for (int i = 1; i < n; i++) {
        pthread_t t;
        if (pthread_create(&t, &a, omp_worker, (void *)(intptr_t)i)) { fprintf(stderr, "[mow4mac] vcomp: pthread_create failed\n"); exit(2); }
    }
    pthread_attr_destroy(&a);
    fprintf(stderr, "[mow4mac] vcomp: team of %d threads\n", n);
}

// _vcomp_fork(if, nargs, fn, args...): fn(args...) on every thread of a team, then join. Serial (a team of 1)
// when `if` is false, when nested (the caller is already in a team) or while another team runs.
static void omp_fork(CPU *c, int par, uint32_t fn, uint32_t n, const uint32_t *args) {
    pthread_once(&OMP_ONCE, omp_start);
    if (!par || OMP_SIZE > 1 || OMP_N < 2 || pthread_mutex_trylock(&OMP_BUSY)) {
        int num = OMP_NUM, size = OMP_SIZE;
        OMP_NUM = 0, OMP_SIZE = 1;
        call_guest(c, fn, (int)n, args);
        OMP_NUM = num, OMP_SIZE = size;
        return;
    }
    pthread_mutex_lock(&OMP_M);
    OMP_FN = fn, OMP_NARGS = n, OMP_CW = c->fpu_cw, OMP_LEFT = (unsigned)OMP_N - 1, OMP_GEN++;
    memcpy(OMP_ARGV, args, n * 4);
    pthread_cond_broadcast(&OMP_GO);
    pthread_mutex_unlock(&OMP_M);
    OMP_NUM = 0, OMP_SIZE = OMP_N;
    call_guest(c, fn, (int)n, args);
    OMP_SIZE = 1;
    pthread_mutex_lock(&OMP_M);
    while (OMP_LEFT) pthread_cond_wait(&OMP_DONE, &OMP_M);
    pthread_mutex_unlock(&OMP_M);
    pthread_mutex_unlock(&OMP_BUSY);
}
HOST_CDECL(vcomp140, _vcomp_fork) {
    uint32_t n = ARG(1), args[OMP_ARGS_MAX];
    if (n > OMP_ARGS_MAX) { fprintf(stderr, "[mow4mac] vcomp: _vcomp_fork with %u args\n", n); exit(2); }
    for (uint32_t i = 0; i < n; i++) args[i] = ARG(3 + i);
    static int logged;
    if (!logged++) fprintf(stderr, "[mow4mac] vcomp: first parallel region, fn %#x (%u args)\n", ARG(2), n);
    omp_fork(c, ARG(0) != 0, ARG(2), n, args);
}

// Static schedule as vcomp (and Wine) splits it: equal chunks, the first `remaining` threads get one more
// iteration; a thread with none gets end = begin - step (an empty loop).
static void omp_range(uint32_t first, uint32_t last, int step, int inc, int num, int size, uint32_t *b, uint32_t *e) {
    if (size == 1) { *b = first, *e = last; return; }
    if (step <= 0) { *b = 0, *e = inc ? ~0u : 1; return; }
    uint32_t it = inc ? 1 + (last - first) / (uint32_t)step : 1 + (first - last) / (uint32_t)step;
    if (!inc) step = -step;
    uint32_t per = it / (uint32_t)size, rem = it - per * (uint32_t)size;
    if ((uint32_t)num < rem) per++;
    else if (per) first += rem * (uint32_t)step;
    else { *b = first, *e = first - (uint32_t)step; return; }
    *b = first + per * (uint32_t)num * (uint32_t)step, *e = *b + (per - 1) * (uint32_t)step;
}
__attribute__((constructor)) static void omp_range_check(void) {  // every iteration exactly once, in order
    for (int size = 1; size <= OMP_MAX; size++)
        for (uint32_t it = 1; it <= 40; it++)
            for (int inc = 0; inc < 2; inc++) {
                uint32_t next = inc ? 5 : 5 + 3 * (it - 1), b, e;
                for (int num = 0; num < size; num++) {
                    omp_range(inc ? 5 : 5 + 3 * (it - 1), inc ? 5 + 3 * (it - 1) : 5, 3, inc, num, size, &b, &e);
                    if (inc ? (int32_t)(e - b) < 0 : (int32_t)(b - e) < 0) continue;  // empty
                    if (b != next) { fprintf(stderr, "omp_range self-check failed\n"); abort(); }
                    next = inc ? e + 3 : e - 3;
                }
                if (next != (inc ? 5 + 3 * it : 5 - 3)) { fprintf(stderr, "omp_range self-check failed (end)\n"); abort(); }
            }
}
// _vcomp_for_static_simple_init(first, last, step, increment, &begin, &end): this thread's share.
HOST_CDECL(vcomp140, _vcomp_for_static_simple_init) {
    uint32_t b, e;
    omp_range(ARG(0), ARG(1), (int)ARG(2), ARG(3) != 0, OMP_NUM, OMP_SIZE, &b, &e);
    wr32(ARG(4), b), wr32(ARG(5), e);
}
HOST_CDECL(vcomp140, _vcomp_for_static_end) {}  // nothing to release: the static schedule keeps no state

// Self test: a parallel loop of N iterations writes i*i+7 to out[i] and its thread number to who[i], once with
// `if` false and once as a team: out must match and every team member must have taken part.
static uint32_t T_INIT;
static void t_body(CPU *c) {  // cdecl (out, who, n), called as guest code
    uint32_t out = rd32(c->esp + 4), who = rd32(c->esp + 8), n = rd32(c->esp + 12), be = heap_alloc(8);
    call_guest(c, T_INIT, 6, (uint32_t[]){0, n - 1, 1, 1, be, be + 4});
    for (uint32_t i = rd32(be); (int32_t)i <= (int32_t)rd32(be + 4); i++) wr32(out + 4 * i, i * i + 7), wr32(who + 4 * i, (uint32_t)OMP_NUM);
    heap_free(be);
    c->esp += 4;
}
void vcomp_selftest(CPU *c) {
    enum { N = 1000 };
    static int done;
    if (done++) return;
    rt_register_import("mow4mac.dll", "vcomp_test_body", t_body);
    T_INIT = rt_thunk("vcomp140.dll", "_vcomp_for_static_simple_init");
    uint32_t a = heap_alloc(4 * N), b = heap_alloc(4 * N), who = heap_alloc(4 * N), fn = rt_thunk("mow4mac.dll", "vcomp_test_body");
    memset(P(a), 0, 4 * N), memset(P(b), 0, 4 * N);
    omp_fork(c, 0, fn, 3, (uint32_t[]){a, who, N});
    omp_fork(c, 1, fn, 3, (uint32_t[]){b, who, N});
    int seen[OMP_MAX] = {0}, members = 0;
    for (int i = 0; i < N; i++) seen[rd32(who + 4 * i) % OMP_MAX] = 1;
    for (int i = 0; i < OMP_MAX; i++) members += seen[i];
    int same = !memcmp(P(a), P(b), 4 * N);
    fprintf(stderr, "[mow4mac] vcomp self test: serial and team results %s, %d of %d threads took part: %s\n",
            same ? "equal" : "DIFFER", members, OMP_N, same && members == OMP_N ? "ok" : "FAILED");
    heap_free(a), heap_free(b), heap_free(who);
}

// ---- Winsock (by ordinal + a few by name) on BSD sockets ----------------------------------------------------------
// A guest SOCKET is the host fd. Winsock error codes are 10000 + the BSD errno, which is what macOS has.
// IPv4 only. WSAGetLastError is the thread's last error, as on Windows.
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>

enum { SOCKET_ERROR = 0xffffffffu, WSAEINVAL = 10022, WSAEAFNOSUPPORT = 10047, WSA_NEVENTS = 64 };
static void wfail(CPU *c, uint32_t ret) { set_error(c, 10000 + errno); ret_i32(c, ret); }
static void wret(CPU *c, long r) { if (r < 0) wfail(c, SOCKET_ERROR); else ret_i32(c, (uint32_t)r); }

// Windows sockaddr_in { u16 family; u16 port; u32 addr; 8 zero } <-> the host's (which has sin_len first).
static int sa_in(uint32_t g, struct sockaddr_in *h) {
    if (!g || rd16(g) != 2) return 0;
    memset(h, 0, sizeof *h);
    h->sin_len = sizeof *h, h->sin_family = AF_INET;
    memcpy(&h->sin_port, P(g + 2), 2), memcpy(&h->sin_addr, P(g + 4), 4);
    return 1;
}
static void sa_out(uint32_t g, const struct sockaddr_in *h) {
    memset(P(g), 0, 16);
    wr16(g, 2), memcpy(P(g + 2), &h->sin_port, 2), memcpy(P(g + 4), &h->sin_addr, 4);
}

HOST(ws2_32, o115, "#115", 8) {  // WSAStartup(version, WSADATA *): returns the error, doesn't set it
    if (ARG(1)) memset(P(ARG(1)), 0, 400), wr16(ARG(1), 0x0202), wr16(ARG(1) + 2, 0x0202);
    ret_i32(c, 0);
}
HOST(ws2_32, o116, "#116", 0) { ret_i32(c, 0); }                                   // WSACleanup
HOST(ws2_32, o111, "#111", 0) { ret_i32(c, rd32(c->fs_base + TEB_LAST_ERROR)); }  // WSAGetLastError
HOST(ws2_32, o23, "#23", 12) {  // socket(af, type, protocol)
    if (ARG(0) != 2) return set_error(c, WSAEAFNOSUPPORT), ret_i32(c, SOCKET_ERROR);  // INVALID_SOCKET
    int s = socket(AF_INET, (int)ARG(1), (int)ARG(2)), on = 1;
    if (s >= 0) setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
    wret(c, s);
}
HOST(ws2_32, o2, "#2", 12) {  // bind(s, sockaddr *, len)
    struct sockaddr_in a;
    if (!sa_in(ARG(1), &a)) return set_error(c, WSAEINVAL), ret_i32(c, SOCKET_ERROR);
    // A UDP socket bound to a unicast address gets broadcasts on Windows but not on BSD: the LAN router binds one per
    // adapter address (GetAdaptersInfo) and answers broadcast game queries, so it binds to any address here.
    // shortcut: two adapters then share the port (REUSEPORT); a peer's reply may arrive on either socket.
    int type = 0;
    socklen_t tl = sizeof type;
    if (a.sin_addr.s_addr != INADDR_ANY && (ntohl(a.sin_addr.s_addr) >> 24) != 127 && !getsockopt((int)ARG(0), SOL_SOCKET, SO_TYPE, &type, &tl) &&
        type == SOCK_DGRAM) {
        int on = 1;
        setsockopt((int)ARG(0), SOL_SOCKET, SO_REUSEPORT, &on, sizeof on);
        a.sin_addr.s_addr = INADDR_ANY;
    }
    wret(c, bind((int)ARG(0), (struct sockaddr *)&a, sizeof a));
}
HOST(ws2_32, o3, "#3", 4) { wret(c, close((int)ARG(0))); }  // closesocket
HOST(ws2_32, o10, "#10", 12) {  // ioctlsocket(s, cmd, u_long *)
    int s = (int)ARG(0), n = 0;
    if (ARG(1) == 0x8004667Eu) {  // FIONBIO
        int f = fcntl(s, F_GETFL);
        wret(c, f < 0 ? -1 : fcntl(s, F_SETFL, rd32(ARG(2)) ? f | O_NONBLOCK : f & ~O_NONBLOCK));
    } else if (ARG(1) == 0x4004667Fu) {  // FIONREAD
        long r = ioctl(s, FIONREAD, &n);
        if (r >= 0) wr32(ARG(2), (uint32_t)n);
        wret(c, r);
    } else set_error(c, WSAEINVAL), ret_i32(c, SOCKET_ERROR);
}
HOST(ws2_32, o17, "#17", 24) {  // recvfrom(s, buf, len, flags, sockaddr *from, int *fromlen)
    struct sockaddr_in a;
    socklen_t al = sizeof a;
    long r = recvfrom((int)ARG(0), P(ARG(1)), ARG(2), ARG(3) & MSG_PEEK, (struct sockaddr *)&a, &al);
    if (r >= 0 && ARG(4)) { sa_out(ARG(4), &a); if (ARG(5)) wr32(ARG(5), 16); }
    wret(c, r);
}
HOST(ws2_32, o20, "#20", 24) {  // sendto(s, buf, len, flags, sockaddr *to, tolen)
    struct sockaddr_in a;
    int to = sa_in(ARG(4), &a);
    wret(c, sendto((int)ARG(0), P(ARG(1)), ARG(2), 0, to ? (struct sockaddr *)&a : NULL, to ? sizeof a : 0));
}
// select(ignored, r, w, e, timeval *). A Windows fd_set is { u32 count; SOCKET array[64] }; timeval is two i32.
static int fds_in(uint32_t g, fd_set *h, int max) {
    FD_ZERO(h);
    for (uint32_t i = 0; g && i < rd32(g) && i < 64; i++) {
        int s = (int)rd32(g + 4 + 4 * i);
        if (s < 0 || s >= FD_SETSIZE) continue;
        FD_SET(s, h);
        if (s > max) max = s;
    }
    return max;
}
static void fds_out(uint32_t g, const fd_set *h) {
    uint32_t n = 0;
    for (uint32_t i = 0; g && i < rd32(g) && i < 64; i++) {
        uint32_t s = rd32(g + 4 + 4 * i);
        if (s < FD_SETSIZE && FD_ISSET((int)s, h)) wr32(g + 4 + 4 * n++, s);
    }
    if (g) wr32(g, n);
}
HOST(ws2_32, o18, "#18", 20) {
    fd_set r, w, e;
    int max = fds_in(ARG(3), &e, fds_in(ARG(2), &w, fds_in(ARG(1), &r, -1)));
    struct timeval tv = {0, 0};
    if (ARG(4)) tv.tv_sec = (int32_t)rd32(ARG(4)), tv.tv_usec = (int32_t)rd32(ARG(4) + 4);
    long n = select(max + 1, &r, &w, &e, ARG(4) ? &tv : NULL);
    if (n >= 0) fds_out(ARG(1), &r), fds_out(ARG(2), &w), fds_out(ARG(3), &e);
    wret(c, n);
}
// setsockopt(s, level, name, val, len): SOL_SOCKET (0xffff) and IPPROTO_IP option numbers and their int/BOOL values
// are the same on macOS (both come from BSD). An option macOS refuses is reported as set: the game only tunes.
// SO_RCVTIMEO/SO_SNDTIMEO (0x1006/0x1005) are a DWORD of milliseconds on Windows, a struct timeval on macOS.
HOST(ws2_32, o21, "#21", 20) {
    int lvl = (int)ARG(1), opt = (int)ARG(2);
    if (lvl == 0xffff && (opt == 0x1006 || opt == 0x1005) && ARG(3) && ARG(4) >= 4) {
        uint32_t ms = rd32(ARG(3));
        struct timeval tv = {ms / 1000, (int)(ms % 1000) * 1000};
        if (setsockopt((int)ARG(0), SOL_SOCKET, opt == 0x1006 ? SO_RCVTIMEO : SO_SNDTIMEO, &tv, sizeof tv) < 0) return wfail(c, SOCKET_ERROR);
        return ret_i32(c, 0);
    }
    if (setsockopt((int)ARG(0), lvl, opt, P(ARG(3)), ARG(4)) < 0 && errno == EBADF) return wfail(c, SOCKET_ERROR);
    if (lvl == 0xffff && opt == 4) setsockopt((int)ARG(0), SOL_SOCKET, SO_REUSEPORT, P(ARG(3)), ARG(4));  // Windows SO_REUSEADDR shares the port as BSD's REUSEPORT does
    ret_i32(c, 0);
}
HOST(ws2_32, o8, "#8", 4) { ret_i32(c, __builtin_bswap32(ARG(0))); }  // htonl
HOST(ws2_32, o9, "#9", 4) { ret_i32(c, (uint16_t)__builtin_bswap16((uint16_t)ARG(0))); }  // htons
HOST(ws2_32, o15, "#15", 4) { ret_i32(c, (uint16_t)__builtin_bswap16((uint16_t)ARG(0))); } // ntohs
// getaddrinfo(node, service, hints, ADDRINFOA **): IPv4 results only, as a guest list { flags, family, socktype,
// protocol, addrlen, canonname, addr, next }. The game imports no freeaddrinfo, so the list is never freed.
HOST_STDCALL(ws2_32, getaddrinfo, 16) {
    struct addrinfo hints = {.ai_family = AF_INET}, *res, *p;
    if (ARG(2)) hints.ai_socktype = (int)rd32(ARG(2) + 8), hints.ai_protocol = (int)rd32(ARG(2) + 12), hints.ai_flags = (int)rd32(ARG(2)) & (AI_PASSIVE | AI_NUMERICHOST);
    if (!ARG(3) || (!ARG(0) && !ARG(1))) return ret_i32(c, 10022);  // WSAEINVAL
    if (getaddrinfo(ARG_STR(0), ARG_STR(1), &hints, &res)) return ret_i32(c, 11001);  // WSAHOST_NOT_FOUND
    uint32_t head = 0, tail = 0;
    for (p = res; p; p = p->ai_next) {
        uint32_t g = heap_calloc(1, 32 + 16);
        wr32(g + 4, 2), wr32(g + 8, (uint32_t)p->ai_socktype), wr32(g + 12, (uint32_t)p->ai_protocol), wr32(g + 16, 16), wr32(g + 24, g + 32);
        sa_out(g + 32, (struct sockaddr_in *)p->ai_addr);
        if (tail) wr32(tail + 28, g); else head = g;
        tail = g;
    }
    freeaddrinfo(res);
    wr32(ARG(3), head);
    ret_i32(c, head ? 0 : 11001);
}
HOST_STDCALL(ws2_32, inet_pton, 12) { ret_i32(c, ARG(0) == 2 && inet_pton(AF_INET, ARG_STR(1), P(ARG(2))) == 1); }
HOST_STDCALL(ws2_32, inet_ntop, 16) { ret_i32(c, ARG(0) == 2 && inet_ntop(AF_INET, P(ARG(1)), (char *)P(ARG(2)), ARG(3)) ? ARG(2) : 0); }
// WSA events: handles 0x57a00001.., usable only with the WSA* functions (which is all the game imports for them).
// shortcut: WSAWaitForMultipleEvents polls every 1 ms instead of blocking; use kqueue if it shows in a profile.
static struct { int used, set, fd; } WEV[WSA_NEVENTS];
static int wev(uint32_t h) { uint32_t i = h - 0x57a00001u; return i < WSA_NEVENTS && WEV[i].used ? (int)i : -1; }
HOST_STDCALL(ws2_32, WSACreateEvent, 0) {
    for (int i = 0; i < WSA_NEVENTS; i++)
        if (!__atomic_exchange_n(&WEV[i].used, 1, __ATOMIC_ACQ_REL)) return WEV[i].set = 0, WEV[i].fd = -1, ret_i32(c, 0x57a00001u + (uint32_t)i);
    set_error(c, 8), ret_i32(c, 0);
}
HOST_STDCALL(ws2_32, WSACloseEvent, 4) { int i = wev(ARG(0)); if (i >= 0) WEV[i].used = 0; ret_i32(c, i >= 0); }
HOST_STDCALL(ws2_32, WSASetEvent, 4) { int i = wev(ARG(0)); if (i >= 0) WEV[i].set = 1; ret_i32(c, i >= 0); }
HOST_STDCALL(ws2_32, WSAResetEvent, 4) { int i = wev(ARG(0)); if (i >= 0) WEV[i].set = 0; ret_i32(c, i >= 0); }
HOST_STDCALL(ws2_32, WSAEventSelect, 12) {  // (s, event, mask): the event is signalled while the socket is readable
    int i = wev(ARG(1)), f = fcntl((int)ARG(0), F_GETFL);
    if (i < 0 || f < 0) return set_error(c, WSAEINVAL), ret_i32(c, SOCKET_ERROR);
    fcntl((int)ARG(0), F_SETFL, f | O_NONBLOCK);  // as on Windows: WSAEventSelect makes the socket non-blocking
    WEV[i].fd = ARG(2) ? (int)ARG(0) : -1;
    ret_i32(c, 0);
}
HOST_STDCALL(ws2_32, WSAWaitForMultipleEvents, 20) {  // (n, handles, wait all, timeout ms, alertable): wait-any only
    for (uint32_t waited = 0;; waited++) {
        for (uint32_t k = 0; k < ARG(0) && k < 64; k++) {
            int i = wev(rd32(ARG(1) + 4 * k));
            if (i < 0) continue;
            struct pollfd p = {WEV[i].fd, POLLIN, 0};
            if (WEV[i].set || (WEV[i].fd >= 0 && poll(&p, 1, 0) > 0)) return ret_i32(c, k);  // WSA_WAIT_EVENT_0 + k
        }
        if (ARG(3) != 0xffffffffu && waited >= ARG(3)) return ret_i32(c, 0x102);  // WSA_WAIT_TIMEOUT
        usleep(1000);
    }
}
// IPHLPAPI: the game's LAN router (mp_router.cpp, 0xb1dfc0) lists the adapters with GetAdaptersInfo, keeps the
// ones whose type isn't loopback and whose GetIfEntry status is up, and opens one UDP socket per adapter address
// (0xb1bca0, buffer = the MTU). With none it prints "WARNING! Failed to enumerate available network interfaces." in
// the LAN screen and GetBestInterface finds no socket for a peer. The host's IPv4 interfaces that are up, not
// loopback; the Windows interface index is the host's if_nametoindex.
#include <ifaddrs.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/if_types.h>
typedef struct { char name[IFNAMSIZ]; uint32_t index, addr, mask, mtu, type; uint8_t mac[6]; } Adapter;
static int adapters(Adapter *out, int max) {
    struct ifaddrs *l, *a;
    int n = 0;
    if (getifaddrs(&l)) return 0;
    for (a = l; a && n < max; a = a->ifa_next) {
        if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET || (a->ifa_flags & IFF_LOOPBACK) || !(a->ifa_flags & IFF_UP) ||
            !(a->ifa_flags & IFF_RUNNING)) continue;
        Adapter *d = &out[n++];
        memset(d, 0, sizeof *d);
        snprintf(d->name, sizeof d->name, "%s", a->ifa_name);
        d->index = if_nametoindex(a->ifa_name);
        d->addr = ((struct sockaddr_in *)a->ifa_addr)->sin_addr.s_addr;
        d->mask = a->ifa_netmask ? ((struct sockaddr_in *)a->ifa_netmask)->sin_addr.s_addr : 0xffffffu;
        d->mtu = 1500, d->type = 6;  // MIB_IF_TYPE_ETHERNET
        for (struct ifaddrs *b = l; b; b = b->ifa_next)  // the link-level entry: MAC and MTU
            if (b->ifa_addr && b->ifa_addr->sa_family == AF_LINK && !strcmp(b->ifa_name, a->ifa_name)) {
                struct sockaddr_dl *dl = (struct sockaddr_dl *)b->ifa_addr;
                if (dl->sdl_alen == 6) memcpy(d->mac, LLADDR(dl), 6);
                if (b->ifa_data) d->mtu = ((struct if_data *)b->ifa_data)->ifi_mtu;
                if (dl->sdl_type == 0x47) d->type = 71;  // IFT_IEEE80211 -> IF_TYPE_IEEE80211
            }
    }
    freeifaddrs(l);
    return n;
}
static void ip_str(uint32_t g, uint32_t a) { char t[16]; inet_ntop(AF_INET, &a, t, sizeof t); memset(P(g), 0, 16); memcpy(P(g), t, strlen(t)); }
HOST_STDCALL(iphlpapi, GetAdaptersInfo, 8) {  // (IP_ADAPTER_INFO *, ULONG *size): 648 bytes each, linked by Next
    Adapter a[16];
    int n = adapters(a, 16);
    if (!ARG(1)) return ret_i32(c, 87);  // ERROR_INVALID_PARAMETER
    if (!n) return wr32(ARG(1), 0), ret_i32(c, 232);  // ERROR_NO_DATA
    if (rd32(ARG(1)) < 648u * n || !ARG(0)) return wr32(ARG(1), 648u * n), ret_i32(c, 111);  // ERROR_BUFFER_OVERFLOW
    for (int i = 0; i < n; i++) {
        uint32_t g = ARG(0) + 648u * i;
        memset(P(g), 0, 648);
        wr32(g, i + 1 < n ? g + 648 : 0), wr32(g + 4, a[i].index);
        memcpy(P(g + 8), a[i].name, strlen(a[i].name)), memcpy(P(g + 0x10c), a[i].name, strlen(a[i].name));
        wr32(g + 0x190, 6), memcpy(P(g + 0x194), a[i].mac, 6);
        wr32(g + 0x19c, a[i].index), wr32(g + 0x1a0, a[i].type);
        ip_str(g + 0x1b0, a[i].addr), ip_str(g + 0x1c0, a[i].mask);  // IpAddressList.IpAddress / IpMask
    }
    fprintf(stderr, "[mow4mac] GetAdaptersInfo: %d adapter(s), first %s\n", n, a[0].name);
    ret_i32(c, 0);
}
HOST_STDCALL(iphlpapi, GetIfEntry, 4) {  // (MIB_IFROW *): dwIndex (+0x200) in; type, MTU, speed, status out
    Adapter a[16];
    int n = adapters(a, 16);
    uint32_t r = ARG(0);
    for (int i = 0; i < n; i++)
        if (a[i].index == rd32(r + 0x200)) {
            wr32(r + 0x204, a[i].type), wr32(r + 0x208, a[i].mtu), wr32(r + 0x20c, 1000000000u);
            wr32(r + 0x210, 6), memcpy(P(r + 0x214), a[i].mac, 6);
            wr32(r + 0x21c, 1), wr32(r + 0x220, 5);  // admin up, IF_OPER_STATUS_OPERATIONAL
            return ret_i32(c, 0);
        }
    ret_i32(c, 2);  // ERROR_FILE_NOT_FOUND
}
HOST_STDCALL(iphlpapi, GetBestInterface, 8) {  // (dest IPv4, DWORD *index): the adapter on the peer's subnet, else the first
    Adapter a[16];
    int n = adapters(a, 16), best = -1;
    for (int i = 0; i < n && best < 0; i++)
        if (((ARG(0) ^ a[i].addr) & a[i].mask) == 0) best = i;
    if (best < 0 && n) best = 0;  // shortcut: the first adapter stands in for the default route
    if (best < 0) return ret_i32(c, 1231);  // ERROR_NETWORK_UNREACHABLE
    wr32(ARG(1), a[best].index);
    ret_i32(c, 0);
}

// ---- xvidcore: recompiled from the shipped xvidcore.dll (runtime/main.c DLLS) -----------------------------------

// ---- GDI32: just enough for the game's two GDI users ---------------------------------------------------------------
// The hardware cursor (eGUICursor.cpp 0x9f4bd0/0x9f4f70: a 32x32 32-bit DIB section the game fills from its cursor
// texture, a mask bitmap, CreateIconIndirect, SetCursor; sdl2_user32.c makes the SDL color cursor) and the splash
// window (eDeviceWindowSplash.cpp 0x5c1350: LoadImageW of resource/interface/splash.bmp, a memory DC, BitBlt or
// StretchBlt into the window's paint DC; sdl2_user32.c user32_blit). Bitmaps are 32-bit guest pixel buffers; a
// window DC is the hwnd + WINDC (sdl2_user32.c GetDC/BeginPaint). Text (TextOutW: the splash's loading line) and
// brushes draw nothing.
enum { GDI_MAX = 256 };
static struct Gdi { uint32_t h, bits, dc_bmp; int32_t w, hgt; } GDI[GDI_MAX];  // hgt < 0: top-down rows
static pthread_mutex_t GDI_LOCK = PTHREAD_MUTEX_INITIALIZER;
static uint32_t NEXT_GDI = 0x60000;
static struct Gdi *gdi_new(void) {
    uint32_t h = __atomic_add_fetch(&NEXT_GDI, 4, __ATOMIC_RELAXED);
    pthread_mutex_lock(&GDI_LOCK);
    struct Gdi *g = &GDI[(h / 4) % GDI_MAX];
    if (g->bits) heap_free(g->bits);  // shortcut: a 256-handle ring; the game keeps at most a handful alive
    memset(g, 0, sizeof *g), g->h = h;
    pthread_mutex_unlock(&GDI_LOCK);
    return g;
}
static struct Gdi *gdi(uint32_t h) { struct Gdi *g = &GDI[(h / 4) % GDI_MAX]; return h && g->h == h ? g : NULL; }
// For sdl2_user32.c: a bitmap's 32-bit pixels (guest address), width, height (negative: top-down rows).
uint32_t gdi_bitmap(uint32_t h, int32_t *w, int32_t *hgt) {
    struct Gdi *g = gdi(h);
    if (!g || !g->bits) return 0;
    *w = g->w, *hgt = g->hgt;
    return g->bits;
}
static uint32_t gdi_bitmap_new(int32_t w, int32_t hgt) {
    struct Gdi *g = gdi_new();
    uint32_t n = (uint32_t)(w < 0 ? -w : w) * (uint32_t)(hgt < 0 ? -hgt : hgt) * 4;
    g->w = w, g->hgt = hgt, g->bits = heap_calloc(1, n + 4);
    return g->h;
}
// LoadImageW(LR_LOADFROMFILE) of a BMP (24 or 32 bits, uncompressed) as a 32-bit bitmap; 0 if it can't.
uint32_t gdi_load_bmp(const char *path) {
    FILE *f = fopen(path, "rb");
    uint8_t hd[54];
    if (!f) return 0;
    uint32_t h = 0;
    if (fread(hd, 1, 54, f) == 54 && hd[0] == 'B' && hd[1] == 'M') {
        uint32_t off = *(uint32_t *)(hd + 10);
        int32_t w = *(int32_t *)(hd + 18), ht = *(int32_t *)(hd + 22);
        int bpp = *(uint16_t *)(hd + 28), comp = *(uint32_t *)(hd + 30), ah = ht < 0 ? -ht : ht;
        if (w > 0 && w <= 8192 && ah <= 8192 && (bpp == 24 || bpp == 32) && comp == 0 && !fseek(f, off, SEEK_SET)) {
            uint32_t stride = ((uint32_t)w * bpp / 8 + 3) & ~3u, x;
            uint8_t *row = malloc(stride);
            h = gdi_bitmap_new(w, ht);
            uint8_t *dst = P(gdi(h)->bits);
            for (int y = 0; y < ah && fread(row, 1, stride, f) == stride; y++)
                for (x = 0; x < (uint32_t)w; x++) {
                    uint8_t *d = dst + ((size_t)y * w + x) * 4, *s = row + x * bpp / 8;
                    d[0] = s[0], d[1] = s[1], d[2] = s[2], d[3] = 255;
                }
            free(row);
        }
    }
    fclose(f);
    return h;
}
HOST_STDCALL(gdi32, CreateCompatibleDC, 4) { ret_i32(c, gdi_new()->h); }
HOST_STDCALL(gdi32, DeleteDC, 4) { ret_i32(c, 1); }
HOST_STDCALL(gdi32, CreateSolidBrush, 4) { ret_i32(c, gdi_new()->h); }
HOST_STDCALL(gdi32, CreateBitmap, 20) { ret_i32(c, gdi_bitmap_new((int32_t)ARG(0), -(int32_t)ARG(1))); }  // (w, h, planes, bpp, bits): the cursor's mask, unused (the color DIB has alpha)
HOST_STDCALL(gdi32, CreateDIBSection, 24) {  // (dc, BITMAPINFO *, usage, void **bits, section, offset)
    uint32_t bi = ARG(1);
    int32_t w = (int32_t)rd32(bi + 4), h = (int32_t)rd32(bi + 8);
    uint32_t bpp = rd16(bi + 14);
    if (bpp != 32 || w <= 0 || w > 8192 || h == 0 || h > 8192 || h < -8192) {
        STUB("gdi32!CreateDIBSection: only 32-bit sections");
        return ret_i32(c, 0);
    }
    uint32_t hb = gdi_bitmap_new(w, h);
    if (ARG(3)) wr32(ARG(3), gdi(hb)->bits);
    ret_i32(c, hb);
}
HOST_STDCALL(gdi32, SelectObject, 8) {  // (dc, object): a memory DC remembers its bitmap
    struct Gdi *d = gdi(ARG(0)), *o = gdi(ARG(1));
    uint32_t old = d ? d->dc_bmp : 0;
    if (d && o && o->bits) d->dc_bmp = ARG(1);
    ret_i32(c, old ? old : 0x60001);
}
HOST_STDCALL(gdi32, DeleteObject, 4) { ret_i32(c, 1); }
HOST_STDCALL(gdi32, GetCurrentObject, 8) { STUB("gdi32!GetCurrentObject: a dummy handle"); ret_i32(c, 0x60001); }
HOST_STDCALL(gdi32, GetObjectW, 12) {  // (object, size, BITMAP *): type, w, h, stride, planes, bpp, bits
    struct Gdi *g = gdi(ARG(0));
    if (ARG(2)) memset(P(ARG(2)), 0, ARG(1));
    if (g && g->bits && ARG(2) && ARG(1) >= 24) {
        int32_t ah = g->hgt < 0 ? -g->hgt : g->hgt;
        wr32(ARG(2) + 4, g->w), wr32(ARG(2) + 8, ah), wr32(ARG(2) + 12, g->w * 4), wr16(ARG(2) + 16, 1), wr16(ARG(2) + 18, 32);
        wr32(ARG(2) + 20, g->bits);
    }
    ret_i32(c, ARG(1));
}
HOST_STDCALL(gdi32, SetBkMode, 8) { ret_i32(c, 1); }
HOST_STDCALL(gdi32, SetTextColor, 8) { ret_i32(c, 0); }
HOST_STDCALL(gdi32, SetStretchBltMode, 8) { ret_i32(c, 1); }
void user32_blit(uint32_t dc, int dx, int dy, int dw, int dh, uint32_t bits, int32_t bw, int32_t bh, int sx, int sy, int sw, int sh);
static void blit(uint32_t dst, int dx, int dy, int dw, int dh, uint32_t src, int sx, int sy, int sw, int sh) {
    struct Gdi *s = gdi(src), *b = s ? gdi(s->dc_bmp) : NULL;
    if (b && b->bits) user32_blit(dst, dx, dy, dw, dh, b->bits, b->w, b->hgt, sx, sy, sw, sh);
}
HOST_STDCALL(gdi32, BitBlt, 36) {  // (dst, x, y, w, h, src, sx, sy, rop)
    blit(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), ARG(6), ARG(7), ARG(3), ARG(4));
    ret_i32(c, 1);
}
HOST_STDCALL(gdi32, StretchBlt, 44) {  // (dst, x, y, w, h, src, sx, sy, sw, sh, rop)
    blit(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), ARG(6), ARG(7), ARG(8), ARG(9));
    ret_i32(c, 1);
}
HOST_STDCALL(gdi32, TextOutW, 20) { STUB("gdi32!TextOutW: draws nothing (the splash's loading line)"); ret_i32(c, 1); }
HOST_STDCALL(gdi32, GetDIBits, 28) { STUB("gdi32!GetDIBits: fails"); ret_i32(c, 0); }

// ---- ole32 / shell32 / dbghelp ----------------------------------------------------------------------------------------
uint32_t wic_create(uint32_t clsid);  // wic.c: the WIC imaging factory, the only COM class provided
HOST_STDCALL(ole32, CoCreateInstance, 20) {  // (clsid, outer, context, iid, void **)
    uint32_t o = ARG(0) ? wic_create(ARG(0)) : 0;
    if (ARG(4)) wr32(ARG(4), o);
    ret_i32(c, o ? 0 : 0x80040154u);  // REGDB_E_CLASSNOTREG
}
HOST_STDCALL(ole32, CoCreateGuid, 4) { for (int i = 0; i < 16; i++) wr8(ARG(0) + i, (uint8_t)arc4random()); ret_i32(c, 0); }
uint32_t wic_hglobal_stream(void);  // wic.c: a growable memory stream
HOST_STDCALL(ole32, CreateStreamOnHGlobal, 12) {  // (HGLOBAL, delete on release, IStream **)
    // shortcut: only a new stream (HGLOBAL NULL, what DirectXTex's SaveToWICMemory asks); wrapping a given HGLOBAL
    // would need the stream's data to live in that block.
    if (ARG(0)) fprintf(stderr, "[mow4mac] CreateStreamOnHGlobal(%#x): an existing HGLOBAL is not supported\n", ARG(0));
    uint32_t s = ARG(0) || !ARG(2) ? 0 : wic_hglobal_stream();
    if (ARG(2)) wr32(ARG(2), s);
    ret_i32(c, s ? 0 : 0x80004001u);  // E_NOTIMPL
}
HOST_STDCALL(ole32, PropVariantClear, 4) { if (ARG(0)) memset(P(ARG(0)), 0, 16); ret_i32(c, 0); }
// ShellExecuteW(hwnd, verb, file, params, dir, show): the game opens web pages with it (0x753db0 and the Steam
// profile/achievement links at 0x753a90/0x753bc0, used when the Steam overlay is off): http(s) URLs go to the
// default browser through open(1). Anything else is logged and fails (SE_ERR_NOASSOC).
#include <spawn.h>
#include <sys/wait.h>
extern char **environ;
HOST_STDCALL(shell32, ShellExecuteW, 24) {
    char what[2048] = "", verb[32] = "open";
    if (ARG(2)) utf16_to_utf8(ARG(2), what, sizeof what);
    if (ARG(1)) utf16_to_utf8(ARG(1), verb, sizeof verb);
    int url = !strncasecmp(what, "http://", 7) || !strncasecmp(what, "https://", 8);
    pid_t pid;
    char *argv[] = {"/usr/bin/open", what, NULL};
    if (url && !strcmp(verb, "open") && !posix_spawn(&pid, argv[0], NULL, NULL, argv, environ)) {
        int st;
        waitpid(pid, &st, 0);
        fprintf(stderr, "[mow4mac] ShellExecuteW(%s): opened in the browser\n", what);
        return ret_i32(c, WIFEXITED(st) && !WEXITSTATUS(st) ? 33 : 31);
    }
    fprintf(stderr, "[mow4mac] ShellExecuteW(%s, %s): not supported, ignored\n", verb, what);
    ret_i32(c, 31);  // SE_ERR_NOASSOC
}
HOST_STDCALL(dbghelp, ImageNtHeader, 4) { ret_i32(c, ARG(0) ? ARG(0) + rd32(ARG(0) + 0x3c) : 0); }
