// Steam bridge, stage 1 (docs/TODO.md "B"): with MOW4MAC_STEAM=1, SteamAPI_Init dlopens the native
// libsteam_api.dylib (build/steam/, next to the launcher; MOW4MAC_STEAM_LIB overrides) and the guest's SteamUser018,
// SteamFriends015, STEAMUSERSTATS011, STEAMAPPS007 and SteamUtils007 objects get some of their vtable slots pointed
// at the library's flat C API: identity, persona name, stats/achievements (read), DLCs, utils. Every other slot and
// interface keeps the offline dummy of mow_stubs.c. Slot numbers come from the shipped steam_api.dll's flat wrappers
// (build/steam/flatmap.py -> build/steam/flatmap.txt), their byte counts from mow_stubs.c STEAM_VT.
// Callbacks: the library runs in manual-dispatch mode; SteamAPI_RunCallbacks hands each callback whose struct we
// know to the guest CCallbackBase objects registered for it, converted to the Windows layout (pack 8: a uint64 after
// a 4-byte field moves, and sizes round up to 8). Unknown callback types are not delivered (logged once).
// Stages 3+4 (online multiplayer): SteamMatchmaking009 (lobbies, chat, lobby game server), SteamNetworking005 P2P
// for the client and, after SteamGameServer_Init, SteamGameServer012 + SteamGameServerNetworking for the host (the game
// hosts a game server in its own process: the host sends through the game server's networking, clients through
// SteamNetworking, 0x566920), SteamUser voice/auth/encrypted ticket, the SteamFriends calls of the lobby and friend
// list UIs, avatars. Packets and lobby data are the game's own bytes, passed through. MOW4MAC_STEAM_LOG=1 (stderr) or
// =<file> logs lobby calls, callbacks and every P2P packet (size, channel, FNV-1a hash) for desync diagnosis.
#include <dlfcn.h>
#include <time.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mach-o/dyld.h>

#include "heap.h"
#include "hle.h"
#include "host.h"
#include "proc.h"
#include "steam_bridge.h"

enum { APPID = 244450 };
#define X(ret, name, args) static ret(*name) args;
STEAM_SYMS(X)
#undef X
static int ON;
static void *USER, *FRIENDS, *STATS, *APPS, *UTILS, *MM, *NET;
static void *volatile GS, *volatile GSNET;  // the game server's, while it runs
static pthread_mutex_t LOCK = PTHREAD_MUTEX_INITIALIZER;

static FILE *LOGF;  // MOW4MAC_STEAM_LOG
__attribute__((constructor)) static void log_open(void) {
    const char *e = getenv("MOW4MAC_STEAM_LOG");
    if (!e || !*e || !strcmp(e, "0")) return;
    LOGF = strcmp(e, "1") ? fopen(e, "a") : stderr;
    if (!LOGF) fprintf(stderr, "[mow4mac] steam: cannot open MOW4MAC_STEAM_LOG=%s\n", e);
    else setvbuf(LOGF, NULL, _IOLBF, 0);
}
#define SLOG(...) do { if (LOGF) { struct timespec ts_; clock_gettime(CLOCK_REALTIME, &ts_); flockfile(LOGF); \
    fprintf(LOGF, "[steam %ld.%03ld] ", (long)ts_.tv_sec, ts_.tv_nsec / 1000000); fprintf(LOGF, __VA_ARGS__); \
    fputc('\n', LOGF); funlockfile(LOGF); } } while (0)
static uint32_t fnv(const void *p, uint32_t n) {
    const uint8_t *b = p;
    uint32_t h = 2166136261u;
    while (b && n--) h = (h ^ *b++) * 16777619u;
    return h;
}

int steam_bridge_wanted(void) { const char *e = getenv("MOW4MAC_STEAM"); return e && strcmp(e, "1") == 0; }
int steam_bridge_on(void) { return ON; }
static int write_ok(const char *what) {
    const char *e = getenv("MOW4MAC_STEAM_WRITE");
    if (e && strcmp(e, "1") == 0) return 1;
    static int n;
    if (__atomic_fetch_add(&n, 1, __ATOMIC_RELAXED) < 50) fprintf(stderr, "[mow4mac] steam: write blocked (MOW4MAC_STEAM_WRITE unset): %s\n", what);
    return 0;
}

static int load_locked(void);
static int load(void) {  // dlopen + resolve, once (IsSteamRunning is called from many threads)
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    static int loaded = -1;
    pthread_mutex_lock(&m);
    if (loaded < 0) loaded = load_locked();
    pthread_mutex_unlock(&m);
    return loaded;
}
static int load_locked(void) {
    char path[1100];
    const char *lib = getenv("MOW4MAC_STEAM_LIB");
    if (!lib) {
        char exe[1024]; uint32_t n = sizeof exe;
        if (_NSGetExecutablePath(exe, &n)) return 0;
        char *slash = strrchr(exe, '/');
        if (slash) *slash = 0;
        snprintf(path, sizeof path, "%s/steam/libsteam_api.dylib", exe);
        lib = path;
    }
    void *h = dlopen(lib, RTLD_NOW | RTLD_LOCAL);
    if (!h) { fprintf(stderr, "[mow4mac] steam: dlopen failed (%s): offline\n", dlerror()); return 0; }
#define X(ret, name, args) if (!(name = (ret(*) args)dlsym(h, #name))) { fprintf(stderr, "[mow4mac] steam: %s missing: offline\n", #name); return 0; }
    STEAM_SYMS(X)
#undef X
    setenv("SteamAppId", "244450", 0);  // not launched by Steam: no steam_appid.txt needed
    setenv("SteamGameId", "244450", 0);
    return 1;
}
// The game asks SteamAPI_IsSteamRunning before it calls SteamAPI_Init (0x752cbf).
int steam_bridge_running(void) { return steam_bridge_wanted() && load() && SteamAPI_IsSteamRunning(); }
int steam_bridge_init(void) {
    if (ON || !steam_bridge_wanted() || !load()) return ON;
    if (!SteamAPI_IsSteamRunning()) { fprintf(stderr, "[mow4mac] steam: the Steam client is not running: offline\n"); return 0; }
    char err[1024] = "";
    int r = SteamAPI_InitFlat(err);
    if (r) { fprintf(stderr, "[mow4mac] steam: SteamAPI_InitFlat %d (%s): offline\n", r, err); return 0; }
    SteamAPI_ManualDispatch_Init();  // after init (the library refuses it before)
    USER = SteamAPI_SteamUser_v024(), FRIENDS = SteamAPI_SteamFriends_v018(), STATS = SteamAPI_SteamUserStats_v013();
    APPS = SteamAPI_SteamApps_v009(), UTILS = SteamAPI_SteamUtils_v011();
    MM = SteamAPI_SteamMatchmaking_v009(), NET = SteamAPI_SteamNetworking_v006();
    if (!USER || !FRIENDS || !STATS || !APPS || !UTILS || !MM || !NET) { fprintf(stderr, "[mow4mac] steam: missing interface: offline\n"); SteamAPI_Shutdown(); return 0; }
    fprintf(stderr, "[mow4mac] steam: on (app %u, logged on %d, %u achievements, %d DLCs)\n", SteamAPI_ISteamUtils_GetAppID(UTILS),
            SteamAPI_ISteamUser_BLoggedOn(USER), SteamAPI_ISteamUserStats_GetNumAchievements(STATS), SteamAPI_ISteamApps_GetDLCCount(APPS));
    __atomic_store_n(&ON, 1, __ATOMIC_RELEASE);
    return 1;
}
void steam_bridge_shutdown(void) { if (ON) steam_bridge_gs_shutdown(), ON = 0, SteamAPI_Shutdown(); }

// The game server (host of an internet game). The old SDK's usSteamPort is gone; the rest is unchanged.
static int GS_ON;
int steam_bridge_gs_on(void) { return __atomic_load_n(&GS_ON, __ATOMIC_ACQUIRE); }
int steam_bridge_gs_init(uint32_t ip, uint16_t game_port, uint16_t query_port, int mode, const char *version) {
    if (!ON) return 0;
    if (GS_ON) return 1;
    static const char IFACES[] = "SteamUtils011\0SteamGameServer016\0SteamGameServerNetworking006\0";  // + the literal's \0
    char err[1024] = "";
    int r = SteamInternal_GameServer_Init_V2(ip, game_port, query_port, mode, version, IFACES, err);
    fprintf(stderr, "[mow4mac] steam: SteamGameServer_Init(ip %#x, port %u, query %u, mode %d, \"%s\") -> %d %s\n", ip,
            game_port, query_port, mode, version ? version : "", r, err);
    SLOG("SteamGameServer_Init port %u query %u mode %d version %s -> %d %s", game_port, query_port, mode, version ? version : "", r, err);
    if (r) return 0;
    GS = SteamAPI_SteamGameServer_v016(), GSNET = SteamAPI_SteamGameServerNetworking_v006();
    if (!GS || !GSNET) { fprintf(stderr, "[mow4mac] steam: no game server interfaces\n"); SteamGameServer_Shutdown(); GS = GSNET = NULL; return 0; }
    __atomic_store_n(&GS_ON, 1, __ATOMIC_RELEASE);
    return 1;
}
void steam_bridge_gs_shutdown(void) {
    if (!__atomic_exchange_n(&GS_ON, 0, __ATOMIC_ACQ_REL)) return;
    SLOG("SteamGameServer_Shutdown");
    GS = GSNET = NULL;
    SteamGameServer_Shutdown();
}

// Host strings returned to the guest: one guest copy per distinct string, never freed (names, languages: few).
static uint32_t gstr(const char *s) {
    static struct GS { struct GS *next; uint32_t g; char s[]; } *list;
    if (!s) return 0;
    pthread_mutex_lock(&LOCK);
    struct GS *e = list;
    while (e && strcmp(e->s, s)) e = e->next;
    if (!e) {
        size_t n = strlen(s) + 1;
        e = malloc(sizeof *e + n);
        memcpy(e->s, s, n);
        e->g = heap_alloc(n), memcpy(P(e->g), s, n);
        e->next = list, list = e;
    }
    pthread_mutex_unlock(&LOCK);
    return e->g;
}
static bool *gbool(uint32_t a) { return host_ptr(a); }
// Strings that change all the time (lobby data, names, rich presence): a fresh guest copy, freed 256 copies later
// (steam_api.dll's pointers are also short-lived; the game copies them right away).
static uint32_t gtmp(const char *s) {
    static uint32_t ring[256];
    static unsigned k;
    if (!s) return 0;
    size_t n = strlen(s) + 1;
    uint32_t g = heap_alloc(n), old;
    memcpy(P(g), s, n);
    pthread_mutex_lock(&LOCK);
    old = ring[k & 255], ring[k++ & 255] = g;
    pthread_mutex_unlock(&LOCK);
    if (old) heap_free(old);
    return g;
}
static void ret_id(CPU *c, uint32_t p, uint64_t id) { if (p) wr64(p, id); ret_i32(c, p); }  // CSteamID via hidden pointer
#define A64(n) ARG_I64(n)
#define ABOOL(n) ((bool)(ARG(n) & 0xff))

// ---- the bridged slots (thiscall: ecx = the guest object, ignored; the bytes popped match STEAM_VT) ----
#define B(id, n) HOST(steam_api, b_##id, "steamb::" #id, n)
B(user_hsteamuser, 0) { ret_i32(c, SteamAPI_ISteamUser_GetHSteamUser(USER)); }
B(user_loggedon, 0) { ret_i32(c, SteamAPI_ISteamUser_BLoggedOn(USER)); }
B(user_steamid, 4) { if (ARG(0)) wr64(ARG(0), SteamAPI_ISteamUser_GetSteamID(USER)); ret_i32(c, ARG(0)); }  // CSteamID via hidden pointer
B(user_level, 0) { ret_i32(c, SteamAPI_ISteamUser_GetPlayerSteamLevel(USER)); }
B(friends_name, 0) { ret_i32(c, gstr(SteamAPI_ISteamFriends_GetPersonaName(FRIENDS))); }

// Stats: the current library loads the user's stats by itself (RequestCurrentStats is gone, and no
// UserStatsReceived_t came in 5 s in build/steam/steam_test); the guest still waits for one, so a request is answered
// with a synthesized one at the next SteamAPI_RunCallbacks.
static int STATS_PENDING;
B(stats_request, 0) { __atomic_store_n(&STATS_PENDING, 1, __ATOMIC_RELAXED); ret_i32(c, 1); }
// Stats safety (inspection 2026-11-17): a stat may only be written after this session read it successfully, so a
// failed read (game sees 0) can never overwrite the user's real lifetime value with "0 + n". Every write is logged.
static char READ_OK[512][64];
static int NREAD;
static pthread_mutex_t READ_LOCK = PTHREAD_MUTEX_INITIALIZER;
static void mark_read(const char *n) {
    if (!n) return;
    pthread_mutex_lock(&READ_LOCK);
    int i; for (i = 0; i < NREAD && strcmp(READ_OK[i], n); i++) {}
    if (i == NREAD && NREAD < 512) snprintf(READ_OK[NREAD++], 64, "%s", n);
    pthread_mutex_unlock(&READ_LOCK);
}
static int was_read(const char *n) {
    int ok = 0;
    pthread_mutex_lock(&READ_LOCK);
    for (int i = 0; n && i < NREAD && !ok; i++) ok = !strcmp(READ_OK[i], n);
    pthread_mutex_unlock(&READ_LOCK);
    return ok;
}
static int stat_write_ok(const char *what, const char *name) {
    if (!write_ok(what)) return 0;
    if (!was_read(name)) { fprintf(stderr, "[mow4mac] steam: %s(%s) blocked: never read successfully this session\n", what, name ? name : "?"); return 0; }
    return 1;
}
B(stats_getf, 8) { int r = SteamAPI_ISteamUserStats_GetStatFloat(STATS, ARG_STR(0), ARG_PTR(1)); if (r) mark_read(ARG_STR(0)); ret_i32(c, r); }
B(stats_geti, 8) { int r = SteamAPI_ISteamUserStats_GetStatInt32(STATS, ARG_STR(0), ARG_PTR(1)); if (r) mark_read(ARG_STR(0)); ret_i32(c, r); }
B(stats_ach, 8) { ret_i32(c, SteamAPI_ISteamUserStats_GetAchievement(STATS, ARG_STR(0), gbool(ARG(1)))); }
B(stats_achtime, 12) { ret_i32(c, SteamAPI_ISteamUserStats_GetAchievementAndUnlockTime(STATS, ARG_STR(0), gbool(ARG(1)), ARG_PTR(2))); }
B(stats_achattr, 8) { ret_i32(c, gstr(SteamAPI_ISteamUserStats_GetAchievementDisplayAttribute(STATS, ARG_STR(0), ARG_STR(1)))); }
B(stats_numach, 0) { ret_i32(c, SteamAPI_ISteamUserStats_GetNumAchievements(STATS)); }
B(stats_achname, 4) { ret_i32(c, gstr(SteamAPI_ISteamUserStats_GetAchievementName(STATS, ARG(0)))); }
// Per-user reads (slots 16-20; MSVC reverses overloads, so 17 = float, 18 = int as with 1/2). The game reads its own
// ranked stats this way ("GetStatValue(...) for user [id] failed" in game.log while these slots were unbridged).
// A successful read of the player's own stat also counts as "read" for the write safety above.
static void mark_user_read(u64 id, const char *n) { if (id == SteamAPI_ISteamUser_GetSteamID(USER)) mark_read(n); }
B(stats_requser, 8) { u64 r = SteamAPI_ISteamUserStats_RequestUserStats(STATS, A64(0)); SLOG("RequestUserStats %llx -> call %llx", (unsigned long long)A64(0), (unsigned long long)r); ret_i64(c, r); }
B(stats_usergetf, 16) { int own = A64(0) == SteamAPI_ISteamUser_GetSteamID(USER);  // the player: the stats Steam already loaded
    int r = own ? SteamAPI_ISteamUserStats_GetStatFloat(STATS, ARG_STR(2), ARG_PTR(3)) : SteamAPI_ISteamUserStats_GetUserStatFloat(STATS, A64(0), ARG_STR(2), ARG_PTR(3)); if (r) mark_user_read(A64(0), ARG_STR(2)); { static int n_; if (n_++ < 2000) SLOG("GetUserStatFloat %llx %s -> %d value %g", (unsigned long long)A64(0), ARG_STR(2) ? ARG_STR(2) : "?", r, r && ARG(3) ? (double)*(float *)ARG_PTR(3) : 0.0); } ret_i32(c, r); }
B(stats_usergeti, 16) { int own = A64(0) == SteamAPI_ISteamUser_GetSteamID(USER);  // the player: the stats Steam already loaded
    int r = own ? SteamAPI_ISteamUserStats_GetStatInt32(STATS, ARG_STR(2), ARG_PTR(3)) : SteamAPI_ISteamUserStats_GetUserStatInt32(STATS, A64(0), ARG_STR(2), ARG_PTR(3)); if (r) mark_user_read(A64(0), ARG_STR(2)); { static int n_; if (n_++ < 2000) SLOG("GetUserStatInt32 %llx %s -> %d value %d", (unsigned long long)A64(0), ARG_STR(2) ? ARG_STR(2) : "?", r, r && ARG(3) ? (int)rd32(ARG(3)) : 0); } ret_i32(c, r); }
B(stats_userach, 16) { ret_i32(c, SteamAPI_ISteamUserStats_GetUserAchievement(STATS, A64(0), ARG_STR(2), gbool(ARG(3)))); }
B(stats_userachtime, 20) { ret_i32(c, SteamAPI_ISteamUserStats_GetUserAchievementAndUnlockTime(STATS, A64(0), ARG_STR(2), gbool(ARG(3)), ARG_PTR(4))); }
// Writes: only with MOW4MAC_STEAM_WRITE=1 (they change the user's real Steam account); otherwise false.
B(stats_setf, 8) { int r = stat_write_ok("SetStat(float)", ARG_STR(0)) && SteamAPI_ISteamUserStats_SetStatFloat(STATS, ARG_STR(0), ARG_F32(1));
    if (r) fprintf(stderr, "[mow4mac] steam: WRITE SetStat(%s) = %g\n", ARG_STR(0), (double)ARG_F32(1)); ret_i32(c, r); }
B(stats_seti, 8) { int r = stat_write_ok("SetStat(int)", ARG_STR(0)) && SteamAPI_ISteamUserStats_SetStatInt32(STATS, ARG_STR(0), (int32_t)ARG(1));
    if (r) fprintf(stderr, "[mow4mac] steam: WRITE SetStat(%s) = %d\n", ARG_STR(0), (int32_t)ARG(1)); ret_i32(c, r); }
B(stats_setach, 4) { int r = write_ok("SetAchievement") && SteamAPI_ISteamUserStats_SetAchievement(STATS, ARG_STR(0));
    if (r) fprintf(stderr, "[mow4mac] steam: WRITE SetAchievement(%s)\n", ARG_STR(0)); ret_i32(c, r); }
// Never clears an achievement on the user's account, whatever the game asks.
B(stats_clrach, 4) { fprintf(stderr, "[mow4mac] steam: ClearAchievement(%s) blocked (never allowed)\n", ARG_STR(0) ? ARG_STR(0) : "?"); ret_i32(c, 0); }
B(stats_store, 0) { int r = write_ok("StoreStats") && SteamAPI_ISteamUserStats_StoreStats(STATS); if (r) fprintf(stderr, "[mow4mac] steam: WRITE StoreStats\n"); ret_i32(c, r); }
B(stats_progress, 12) { ret_i32(c, write_ok("IndicateAchievementProgress") && SteamAPI_ISteamUserStats_IndicateAchievementProgress(STATS, ARG_STR(0), ARG(1), ARG(2))); }

B(apps_sub, 0) { ret_i32(c, SteamAPI_ISteamApps_BIsSubscribed(APPS)); }
B(apps_lowviolence, 0) { ret_i32(c, SteamAPI_ISteamApps_BIsLowViolence(APPS)); }
B(apps_cybercafe, 0) { ret_i32(c, SteamAPI_ISteamApps_BIsCybercafe(APPS)); }
B(apps_lang, 0) { ret_i32(c, gstr(SteamAPI_ISteamApps_GetCurrentGameLanguage(APPS))); }
B(apps_langs, 0) { ret_i32(c, gstr(SteamAPI_ISteamApps_GetAvailableGameLanguages(APPS))); }
B(apps_subapp, 4) { ret_i32(c, SteamAPI_ISteamApps_BIsSubscribedApp(APPS, ARG(0))); }
// The Mac client calls every DLC "not installed" (the game is installed for Windows, outside its library), but the
// user's install has the DLC data: owned = installed, as with build/steam_dlc.txt.
B(apps_dlcinst, 4) { ret_i32(c, SteamAPI_ISteamApps_BIsSubscribedApp(APPS, ARG(0))); }
B(apps_dlccount, 0) { ret_i32(c, SteamAPI_ISteamApps_GetDLCCount(APPS)); }
B(apps_dlcdata, 20) { ret_i32(c, SteamAPI_ISteamApps_BGetDLCDataByIndex(APPS, (int)ARG(0), ARG_PTR(1), gbool(ARG(2)), ARG_PTR(3), (int)ARG(4))); }
B(apps_buildid, 0) { ret_i32(c, SteamAPI_ISteamApps_GetAppBuildId(APPS)); }

B(utils_appactive, 0) { ret_i32(c, SteamAPI_ISteamUtils_GetSecondsSinceAppActive(UTILS)); }
B(utils_pcactive, 0) { ret_i32(c, SteamAPI_ISteamUtils_GetSecondsSinceComputerActive(UTILS)); }
B(utils_universe, 0) { ret_i32(c, SteamAPI_ISteamUtils_GetConnectedUniverse(UTILS)); }
B(utils_time, 0) { ret_i32(c, SteamAPI_ISteamUtils_GetServerRealTime(UTILS)); }
B(utils_country, 0) { ret_i32(c, gstr(SteamAPI_ISteamUtils_GetIPCountry(UTILS))); }
B(utils_battery, 0) { ret_i32(c, SteamAPI_ISteamUtils_GetCurrentBatteryPower(UTILS)); }
B(utils_appid, 0) { ret_i32(c, SteamAPI_ISteamUtils_GetAppID(UTILS)); }
B(utils_uilang, 0) { ret_i32(c, gstr(SteamAPI_ISteamUtils_GetSteamUILanguage(UTILS))); }

// ---- stages 3+4: lobbies (SteamMatchmaking009; CSteamID args take two stack slots) ----
#define ID(x) (unsigned long long)(x)
B(mm_reqlist, 0) { u64 r = SteamAPI_ISteamMatchmaking_RequestLobbyList(MM); SLOG("RequestLobbyList -> call %llx", ID(r)); ret_i64(c, r); }
B(mm_fstr, 12) { SLOG("filter %s %s cmp %d", ARG_STR(0), ARG_STR(1), (int)ARG(2)); SteamAPI_ISteamMatchmaking_AddRequestLobbyListStringFilter(MM, ARG_STR(0), ARG_STR(1), (int)ARG(2)); }
B(mm_fnum, 12) { SLOG("filter %s %d cmp %d", ARG_STR(0), (int)ARG(1), (int)ARG(2)); SteamAPI_ISteamMatchmaking_AddRequestLobbyListNumericalFilter(MM, ARG_STR(0), (int)ARG(1), (int)ARG(2)); }
B(mm_fnear, 8) { SteamAPI_ISteamMatchmaking_AddRequestLobbyListNearValueFilter(MM, ARG_STR(0), (int)ARG(1)); }
B(mm_fslots, 4) { SteamAPI_ISteamMatchmaking_AddRequestLobbyListFilterSlotsAvailable(MM, (int)ARG(0)); }
B(mm_fdist, 4) { SLOG("filter distance %d", (int)ARG(0)); SteamAPI_ISteamMatchmaking_AddRequestLobbyListDistanceFilter(MM, (int)ARG(0)); }
B(mm_fcount, 4) { SLOG("filter count %d", (int)ARG(0)); SteamAPI_ISteamMatchmaking_AddRequestLobbyListResultCountFilter(MM, (int)ARG(0)); }
B(mm_fcompat, 8) { SteamAPI_ISteamMatchmaking_AddRequestLobbyListCompatibleMembersFilter(MM, A64(0)); }
B(mm_byindex, 8) { ret_id(c, ARG(0), SteamAPI_ISteamMatchmaking_GetLobbyByIndex(MM, (int)ARG(1))); }
// MOW4MAC_STEAM_PRIVATE=1 (agent tests): every lobby the game creates is private (ELobbyType 0), nobody can see it.
static int lobby_type(int t) { static int priv = -1; if (priv < 0) priv = getenv("MOW4MAC_STEAM_PRIVATE") != NULL; return priv ? 0 : t; }
B(mm_create, 8) { u64 r = SteamAPI_ISteamMatchmaking_CreateLobby(MM, lobby_type((int)ARG(0)), (int)ARG(1)); SLOG("CreateLobby type %d max %d -> call %llx", (int)ARG(0), (int)ARG(1), ID(r)); ret_i64(c, r); }
B(mm_join, 8) { u64 r = SteamAPI_ISteamMatchmaking_JoinLobby(MM, A64(0)); SLOG("JoinLobby %llx -> call %llx", ID(A64(0)), ID(r)); ret_i64(c, r); }
B(mm_leave, 8) { SLOG("LeaveLobby %llx", ID(A64(0))); SteamAPI_ISteamMatchmaking_LeaveLobby(MM, A64(0)); }
B(mm_invite, 16) { bool r = SteamAPI_ISteamMatchmaking_InviteUserToLobby(MM, A64(0), A64(2)); SLOG("InviteUserToLobby %llx %llx -> %d", ID(A64(0)), ID(A64(2)), r); ret_i32(c, r); }
B(mm_nmembers, 8) { ret_i32(c, SteamAPI_ISteamMatchmaking_GetNumLobbyMembers(MM, A64(0))); }
B(mm_member, 16) { ret_id(c, ARG(0), SteamAPI_ISteamMatchmaking_GetLobbyMemberByIndex(MM, A64(1), (int)ARG(3))); }
B(mm_getdata, 12) { ret_i32(c, gtmp(SteamAPI_ISteamMatchmaking_GetLobbyData(MM, A64(0), ARG_STR(2)))); }
B(mm_setdata, 16) { bool r = SteamAPI_ISteamMatchmaking_SetLobbyData(MM, A64(0), ARG_STR(2), ARG_STR(3)); SLOG("SetLobbyData %llx %s=%s -> %d", ID(A64(0)), ARG_STR(2), ARG_STR(3), r); ret_i32(c, r); }
B(mm_datacount, 8) { ret_i32(c, SteamAPI_ISteamMatchmaking_GetLobbyDataCount(MM, A64(0))); }
B(mm_databyindex, 28) { ret_i32(c, SteamAPI_ISteamMatchmaking_GetLobbyDataByIndex(MM, A64(0), (int)ARG(2), ARG_PTR(3), (int)ARG(4), ARG_PTR(5), (int)ARG(6))); }
B(mm_deldata, 12) { ret_i32(c, SteamAPI_ISteamMatchmaking_DeleteLobbyData(MM, A64(0), ARG_STR(2))); }
B(mm_getmemberdata, 20) { ret_i32(c, gtmp(SteamAPI_ISteamMatchmaking_GetLobbyMemberData(MM, A64(0), A64(2), ARG_STR(4)))); }
B(mm_setmemberdata, 16) { SLOG("SetLobbyMemberData %llx %s=%s", ID(A64(0)), ARG_STR(2), ARG_STR(3)); SteamAPI_ISteamMatchmaking_SetLobbyMemberData(MM, A64(0), ARG_STR(2), ARG_STR(3)); }
B(mm_chatsend, 16) { bool r = SteamAPI_ISteamMatchmaking_SendLobbyChatMsg(MM, A64(0), ARG_PTR(2), (int)ARG(3)); SLOG("SendLobbyChatMsg %llx %d bytes hash %08x -> %d", ID(A64(0)), (int)ARG(3), fnv(ARG_PTR(2), ARG(3)), r); ret_i32(c, r); }
B(mm_chatentry, 28) {  // (lobby, iChatID, CSteamID *user, void *data, int size, EChatEntryType *type)
    int r = SteamAPI_ISteamMatchmaking_GetLobbyChatEntry(MM, A64(0), (int)ARG(2), ARG_PTR(3), ARG_PTR(4), (int)ARG(5), ARG_PTR(6));
    SLOG("GetLobbyChatEntry %llx #%d -> %d bytes hash %08x", ID(A64(0)), (int)ARG(2), r, r > 0 ? fnv(ARG_PTR(4), r) : 0);
    ret_i32(c, r);
}
B(mm_reqdata, 8) { ret_i32(c, SteamAPI_ISteamMatchmaking_RequestLobbyData(MM, A64(0))); }
B(mm_setgs, 24) { SLOG("SetLobbyGameServer %llx ip %#x port %u server %llx", ID(A64(0)), ARG(2), ARG(3) & 0xffff, ID(A64(4))); SteamAPI_ISteamMatchmaking_SetLobbyGameServer(MM, A64(0), ARG(2), (uint16_t)ARG(3), A64(4)); }
B(mm_getgs, 20) { bool r = SteamAPI_ISteamMatchmaking_GetLobbyGameServer(MM, A64(0), ARG_PTR(2), ARG_PTR(3), ARG_PTR(4)); SLOG("GetLobbyGameServer %llx -> %d server %llx", ID(A64(0)), r, ID(ARG(4) ? rd64(ARG(4)) : 0)); ret_i32(c, r); }
B(mm_setlimit, 12) { ret_i32(c, SteamAPI_ISteamMatchmaking_SetLobbyMemberLimit(MM, A64(0), (int)ARG(2))); }
B(mm_getlimit, 8) { ret_i32(c, SteamAPI_ISteamMatchmaking_GetLobbyMemberLimit(MM, A64(0))); }
B(mm_settype, 12) { bool r = SteamAPI_ISteamMatchmaking_SetLobbyType(MM, A64(0), lobby_type((int)ARG(2))); SLOG("SetLobbyType %llx %d -> %d", ID(A64(0)), (int)ARG(2), r); ret_i32(c, r); }
B(mm_setjoinable, 12) { bool r = SteamAPI_ISteamMatchmaking_SetLobbyJoinable(MM, A64(0), ABOOL(2)); SLOG("SetLobbyJoinable %llx %d -> %d", ID(A64(0)), ABOOL(2), r); ret_i32(c, r); }
B(mm_owner, 12) { ret_id(c, ARG(0), SteamAPI_ISteamMatchmaking_GetLobbyOwner(MM, A64(1))); }
B(mm_setowner, 16) { bool r = SteamAPI_ISteamMatchmaking_SetLobbyOwner(MM, A64(0), A64(2)); SLOG("SetLobbyOwner %llx %llx -> %d", ID(A64(0)), ID(A64(2)), r); ret_i32(c, r); }
B(mm_setlinked, 16) { ret_i32(c, SteamAPI_ISteamMatchmaking_SetLinkedLobby(MM, A64(0), A64(2))); }

// ---- P2P (SteamNetworking005): the client's and, while it runs, the game server's ----
#define NET_FNS(p, H)                                                                                                 \
B(p##_send, 24) {  /* (CSteamID to, const void *data, uint32 size, EP2PSend type, int channel) */                     \
    void *h_ = H; bool r = h_ && SteamAPI_ISteamNetworking_SendP2PPacket(h_, A64(0), ARG_PTR(2), ARG(3), (int)ARG(4), (int)ARG(5)); \
    SLOG(#p " send to %llx ch %d type %d %u bytes hash %08x -> %d", ID(A64(0)), (int)ARG(5), (int)ARG(4), ARG(3), fnv(ARG_PTR(2), ARG(3)), r); \
    ret_i32(c, r); }                                                                                                  \
B(p##_avail, 8) { void *h_ = H; ret_i32(c, h_ && SteamAPI_ISteamNetworking_IsP2PPacketAvailable(h_, ARG_PTR(0), (int)ARG(1))); } \
B(p##_read, 20) {  /* (void *dest, uint32 size, uint32 *got, CSteamID *from, int channel) */                          \
    void *h_ = H; bool r = h_ && SteamAPI_ISteamNetworking_ReadP2PPacket(h_, ARG_PTR(0), ARG(1), ARG_PTR(2), ARG_PTR(3), (int)ARG(4)); \
    if (r && LOGF) { uint32_t n_ = ARG(2) ? rd32(ARG(2)) : 0; SLOG(#p " recv from %llx ch %d %u bytes hash %08x", ID(ARG(3) ? rd64(ARG(3)) : 0), (int)ARG(4), n_, fnv(ARG_PTR(0), n_ < ARG(1) ? n_ : ARG(1))); } \
    ret_i32(c, r); }                                                                                                  \
B(p##_accept, 8) { void *h_ = H; bool r = h_ && SteamAPI_ISteamNetworking_AcceptP2PSessionWithUser(h_, A64(0)); SLOG(#p " accept %llx -> %d", ID(A64(0)), r); ret_i32(c, r); } \
B(p##_close, 8) { void *h_ = H; bool r = h_ && SteamAPI_ISteamNetworking_CloseP2PSessionWithUser(h_, A64(0)); SLOG(#p " close %llx -> %d", ID(A64(0)), r); ret_i32(c, r); } \
B(p##_closech, 12) { void *h_ = H; ret_i32(c, h_ && SteamAPI_ISteamNetworking_CloseP2PChannelWithUser(h_, A64(0), (int)ARG(2))); } \
B(p##_state, 12) { void *h_ = H; ret_i32(c, h_ && SteamAPI_ISteamNetworking_GetP2PSessionState(h_, A64(0), ARG_PTR(2))); }  /* P2PSessionState_t: 20 bytes, same layout */ \
B(p##_relay, 4) { void *h_ = H; ret_i32(c, h_ && SteamAPI_ISteamNetworking_AllowP2PPacketRelay(h_, ABOOL(0))); }
NET_FNS(net, NET)
NET_FNS(gsnet, GSNET)

// ---- the game server (SteamGameServer012); NULL after SteamGameServer_Shutdown -> 0 ----
#define G(id, n) static void gs_##id(CPU *c, uint32_t argp, void *gs); B(gs_##id, n) { void *g_ = GS; ret_i64(c, 0); if (g_) gs_##id(c, argp, g_); } \
    static void gs_##id(__attribute__((unused)) CPU *c, __attribute__((unused)) uint32_t argp, void *gs)
G(product, 4) { SteamAPI_ISteamGameServer_SetProduct(gs, ARG_STR(0)); }
G(desc, 4) { SteamAPI_ISteamGameServer_SetGameDescription(gs, ARG_STR(0)); }
G(moddir, 4) { SteamAPI_ISteamGameServer_SetModDir(gs, ARG_STR(0)); }
G(dedicated, 4) { SteamAPI_ISteamGameServer_SetDedicatedServer(gs, ABOOL(0)); }
G(logon, 4) { SteamAPI_ISteamGameServer_LogOn(gs, ARG_STR(0)); }
G(logonanon, 0) { SLOG("gs LogOnAnonymous"); SteamAPI_ISteamGameServer_LogOnAnonymous(gs); }
G(logoff, 0) { SLOG("gs LogOff"); SteamAPI_ISteamGameServer_LogOff(gs); }
G(loggedon, 0) { ret_i32(c, SteamAPI_ISteamGameServer_BLoggedOn(gs)); }
G(secure, 0) { ret_i32(c, SteamAPI_ISteamGameServer_BSecure(gs)); }
G(restart, 0) { ret_i32(c, SteamAPI_ISteamGameServer_WasRestartRequested(gs)); }
G(maxplayers, 4) { SteamAPI_ISteamGameServer_SetMaxPlayerCount(gs, (int)ARG(0)); }
G(bots, 4) { SteamAPI_ISteamGameServer_SetBotPlayerCount(gs, (int)ARG(0)); }
G(name, 4) { SteamAPI_ISteamGameServer_SetServerName(gs, ARG_STR(0)); }
G(map, 4) { SteamAPI_ISteamGameServer_SetMapName(gs, ARG_STR(0)); }
G(password, 4) { SteamAPI_ISteamGameServer_SetPasswordProtected(gs, ABOOL(0)); }
G(specport, 4) { SteamAPI_ISteamGameServer_SetSpectatorPort(gs, (uint16_t)ARG(0)); }
G(specname, 4) { SteamAPI_ISteamGameServer_SetSpectatorServerName(gs, ARG_STR(0)); }
G(clearkv, 0) { SteamAPI_ISteamGameServer_ClearAllKeyValues(gs); }
G(setkv, 8) { SteamAPI_ISteamGameServer_SetKeyValue(gs, ARG_STR(0), ARG_STR(1)); }
G(tags, 4) { SteamAPI_ISteamGameServer_SetGameTags(gs, ARG_STR(0)); }
G(data, 4) { SteamAPI_ISteamGameServer_SetGameData(gs, ARG_STR(0)); }
G(region, 4) { SteamAPI_ISteamGameServer_SetRegion(gs, ARG_STR(0)); }
G(updateuser, 16) { ret_i32(c, SteamAPI_ISteamGameServer_BUpdateUserData(gs, A64(0), ARG_STR(2), ARG(3))); }
G(ticket, 12) { ret_i32(c, SteamAPI_ISteamGameServer_GetAuthSessionTicket(gs, ARG_PTR(0), (int)ARG(1), ARG_PTR(2), NULL)); }
G(beginauth, 16) { int r = SteamAPI_ISteamGameServer_BeginAuthSession(gs, ARG_PTR(0), (int)ARG(1), A64(2)); SLOG("gs BeginAuthSession %llx %d bytes -> %d", ID(A64(2)), (int)ARG(1), r); ret_i32(c, r); }
G(endauth, 8) { SLOG("gs EndAuthSession %llx", ID(A64(0))); SteamAPI_ISteamGameServer_EndAuthSession(gs, A64(0)); }
G(cancelticket, 4) { SteamAPI_ISteamGameServer_CancelAuthTicket(gs, ARG(0)); }
G(license, 12) { ret_i32(c, SteamAPI_ISteamGameServer_UserHasLicenseForApp(gs, A64(0), ARG(2))); }
G(groupstatus, 16) { ret_i32(c, SteamAPI_ISteamGameServer_RequestUserGroupStatus(gs, A64(0), A64(2))); }
G(gameplaystats, 0) { SteamAPI_ISteamGameServer_GetGameplayStats(gs); }
G(reputation, 0) { ret_i64(c, SteamAPI_ISteamGameServer_GetServerReputation(gs)); }
G(publicip, 0) { SteamIPAddress a = SteamAPI_ISteamGameServer_GetPublicIP(gs); uint32_t v; memcpy(&v, a.ip, 4); ret_i32(c, a.type == 0 ? v : 0); }
G(inpacket, 16) { ret_i32(c, SteamAPI_ISteamGameServer_HandleIncomingPacket(gs, ARG_PTR(0), (int)ARG(1), ARG(2), (uint16_t)ARG(3))); }
G(outpacket, 16) { ret_i32(c, SteamAPI_ISteamGameServer_GetNextOutgoingPacket(gs, ARG_PTR(0), (int)ARG(1), ARG_PTR(2), ARG_PTR(3))); }
G(heartbeats, 4) { SteamAPI_ISteamGameServer_SetAdvertiseServerActive(gs, ABOOL(0)); }  // EnableHeartbeats, renamed
B(gs_steamid, 4) { void *g_ = GS; u64 id = g_ ? SteamAPI_ISteamGameServer_GetSteamID(g_) : 0; ret_id(c, ARG(0), id); }
B(gs_unauth, 4) { void *g_ = GS; ret_id(c, ARG(0), g_ ? SteamAPI_ISteamGameServer_CreateUnauthenticatedUserConnection(g_) : 0); }

// ---- SteamUser018: voice, auth tickets, encrypted app ticket ----
B(user_voicestart, 0) { SLOG("StartVoiceRecording"); SteamAPI_ISteamUser_StartVoiceRecording(USER); }
B(user_voicestop, 0) { SLOG("StopVoiceRecording"); SteamAPI_ISteamUser_StopVoiceRecording(USER); }
B(user_voiceavail, 12) { ret_i32(c, SteamAPI_ISteamUser_GetAvailableVoice(USER, ARG_PTR(0), ARG_PTR(1), ARG(2))); }
B(user_voiceget, 36) { ret_i32(c, SteamAPI_ISteamUser_GetVoice(USER, ABOOL(0), ARG_PTR(1), ARG(2), ARG_PTR(3), ABOOL(4), ARG_PTR(5), ARG(6), ARG_PTR(7), ARG(8))); }
B(user_voicedecomp, 24) { ret_i32(c, SteamAPI_ISteamUser_DecompressVoice(USER, ARG_PTR(0), ARG(1), ARG_PTR(2), ARG(3), ARG_PTR(4), ARG(5))); }
B(user_voicerate, 0) { ret_i32(c, SteamAPI_ISteamUser_GetVoiceOptimalSampleRate(USER)); }
B(user_ticket, 12) { uint32_t r = SteamAPI_ISteamUser_GetAuthSessionTicket(USER, ARG_PTR(0), (int)ARG(1), ARG_PTR(2), NULL); SLOG("GetAuthSessionTicket -> %u (%u bytes)", r, ARG(2) ? rd32(ARG(2)) : 0); ret_i32(c, r); }
B(user_beginauth, 16) { int r = SteamAPI_ISteamUser_BeginAuthSession(USER, ARG_PTR(0), (int)ARG(1), A64(2)); SLOG("BeginAuthSession %llx -> %d", ID(A64(2)), r); ret_i32(c, r); }
B(user_endauth, 8) { SteamAPI_ISteamUser_EndAuthSession(USER, A64(0)); }
B(user_cancelticket, 4) { SteamAPI_ISteamUser_CancelAuthTicket(USER, ARG(0)); }
B(user_license, 12) { ret_i32(c, SteamAPI_ISteamUser_UserHasLicenseForApp(USER, A64(0), ARG(2))); }
B(user_nat, 0) { ret_i32(c, SteamAPI_ISteamUser_BIsBehindNAT(USER)); }
B(user_advertise, 16) { SteamAPI_ISteamUser_AdvertiseGame(USER, A64(0), ARG(2), (uint16_t)ARG(3)); }
B(user_encticket_req, 8) { u64 r = SteamAPI_ISteamUser_RequestEncryptedAppTicket(USER, ARG_PTR(0), (int)ARG(1)); SLOG("RequestEncryptedAppTicket -> call %llx", ID(r)); ret_i64(c, r); }
B(user_encticket, 12) { ret_i32(c, SteamAPI_ISteamUser_GetEncryptedAppTicket(USER, ARG_PTR(0), (int)ARG(1), ARG_PTR(2))); }

// ---- SteamFriends015: friend list, invites, rich presence, avatars. No overlay in this process: the overlay
// calls go to the library, which does nothing without one (as on Windows with the overlay off). ----
B(fr_state, 0) { ret_i32(c, SteamAPI_ISteamFriends_GetPersonaState(FRIENDS)); }
B(fr_count, 4) { ret_i32(c, SteamAPI_ISteamFriends_GetFriendCount(FRIENDS, (int)ARG(0))); }
B(fr_byindex, 12) { ret_id(c, ARG(0), SteamAPI_ISteamFriends_GetFriendByIndex(FRIENDS, (int)ARG(1), (int)ARG(2))); }
B(fr_relation, 8) { ret_i32(c, SteamAPI_ISteamFriends_GetFriendRelationship(FRIENDS, A64(0))); }
B(fr_pstate, 8) { ret_i32(c, SteamAPI_ISteamFriends_GetFriendPersonaState(FRIENDS, A64(0))); }
B(fr_name, 8) { ret_i32(c, gtmp(SteamAPI_ISteamFriends_GetFriendPersonaName(FRIENDS, A64(0)))); }
B(fr_game, 12) { ret_i32(c, SteamAPI_ISteamFriends_GetFriendGamePlayed(FRIENDS, A64(0), ARG_PTR(2))); }  // FriendGameInfo_t: 24 bytes, same layout
B(fr_level, 8) { ret_i32(c, SteamAPI_ISteamFriends_GetFriendSteamLevel(FRIENDS, A64(0))); }
B(fr_nick, 8) { ret_i32(c, gtmp(SteamAPI_ISteamFriends_GetPlayerNickname(FRIENDS, A64(0)))); }
B(fr_has, 12) { ret_i32(c, SteamAPI_ISteamFriends_HasFriend(FRIENDS, A64(0), (int)ARG(2))); }
B(fr_voice, 12) { SteamAPI_ISteamFriends_SetInGameVoiceSpeaking(FRIENDS, A64(0), ABOOL(2)); }
B(fr_overlay, 4) { SLOG("ActivateGameOverlay %s (no overlay)", ARG_STR(0)); SteamAPI_ISteamFriends_ActivateGameOverlay(FRIENDS, ARG_STR(0)); }
B(fr_overlayuser, 12) { SLOG("ActivateGameOverlayToUser %s (no overlay)", ARG_STR(0)); SteamAPI_ISteamFriends_ActivateGameOverlayToUser(FRIENDS, ARG_STR(0), A64(1)); }
B(fr_overlayweb, 4) { SLOG("ActivateGameOverlayToWebPage %s (no overlay)", ARG_STR(0)); SteamAPI_ISteamFriends_ActivateGameOverlayToWebPage(FRIENDS, ARG_STR(0), 0); }
B(fr_overlaystore, 8) { SteamAPI_ISteamFriends_ActivateGameOverlayToStore(FRIENDS, ARG(0), (int)ARG(1)); }
B(fr_playedwith, 8) { SteamAPI_ISteamFriends_SetPlayedWith(FRIENDS, A64(0)); }
B(fr_invitedialog, 8) { SLOG("ActivateGameOverlayInviteDialog %llx (no overlay: invite from the game's friend list or Steam's)", ID(A64(0))); SteamAPI_ISteamFriends_ActivateGameOverlayInviteDialog(FRIENDS, A64(0)); }
B(fr_avatar_s, 8) { ret_i32(c, SteamAPI_ISteamFriends_GetSmallFriendAvatar(FRIENDS, A64(0))); }
B(fr_avatar_m, 8) { ret_i32(c, SteamAPI_ISteamFriends_GetMediumFriendAvatar(FRIENDS, A64(0))); }
B(fr_avatar_l, 8) { ret_i32(c, SteamAPI_ISteamFriends_GetLargeFriendAvatar(FRIENDS, A64(0))); }
B(fr_requser, 12) { ret_i32(c, SteamAPI_ISteamFriends_RequestUserInformation(FRIENDS, A64(0), ABOOL(2))); }
B(fr_setrp, 8) { bool r = SteamAPI_ISteamFriends_SetRichPresence(FRIENDS, ARG_STR(0), ARG_STR(1)); SLOG("SetRichPresence %s=%s -> %d", ARG_STR(0), ARG_STR(1) ? ARG_STR(1) : "(null)", r); ret_i32(c, r); }
B(fr_clearrp, 0) { SteamAPI_ISteamFriends_ClearRichPresence(FRIENDS); }
B(fr_getrp, 12) { ret_i32(c, gtmp(SteamAPI_ISteamFriends_GetFriendRichPresence(FRIENDS, A64(0), ARG_STR(2)))); }
B(fr_reqrp, 8) { SteamAPI_ISteamFriends_RequestFriendRichPresence(FRIENDS, A64(0)); }
B(fr_invite, 12) { bool r = SteamAPI_ISteamFriends_InviteUserToGame(FRIENDS, A64(0), ARG_STR(2)); SLOG("InviteUserToGame %llx \"%s\" -> %d", ID(A64(0)), ARG_STR(2), r); ret_i32(c, r); }
// Clan (Steam group) chat: the game's general chat room on the lobby browser (CrossOver shows it; 2026-11-18).
B(fr_officers, 8) { u64 r = SteamAPI_ISteamFriends_RequestClanOfficerList(FRIENDS, A64(0)); SLOG("RequestClanOfficerList %llx -> call %llx", ID(A64(0)), ID(r)); ret_i64(c, r); }
B(fr_clanowner, 12) { if (ARG(0)) wr64(ARG(0), SteamAPI_ISteamFriends_GetClanOwner(FRIENDS, A64(1))); ret_i32(c, ARG(0)); }  // CSteamID via hidden pointer
B(fr_officercount, 8) { ret_i32(c, SteamAPI_ISteamFriends_GetClanOfficerCount(FRIENDS, A64(0))); }
B(fr_officer, 16) { if (ARG(0)) wr64(ARG(0), SteamAPI_ISteamFriends_GetClanOfficerByIndex(FRIENDS, A64(1), (int)ARG(3))); ret_i32(c, ARG(0)); }
B(fr_clanjoin, 8) { u64 r = SteamAPI_ISteamFriends_JoinClanChatRoom(FRIENDS, A64(0)); SLOG("JoinClanChatRoom %llx -> call %llx", ID(A64(0)), ID(r)); ret_i64(c, r); }
B(fr_clanleave, 8) { ret_i32(c, SteamAPI_ISteamFriends_LeaveClanChatRoom(FRIENDS, A64(0))); }
B(fr_clancount, 8) { int r = SteamAPI_ISteamFriends_GetClanChatMemberCount(FRIENDS, A64(0)); static int n_; if (n_++ < 20) SLOG("GetClanChatMemberCount %llx -> %d", ID(A64(0)), r); ret_i32(c, r); }
B(fr_chatmember, 16) { u64 m = SteamAPI_ISteamFriends_GetChatMemberByIndex(FRIENDS, A64(1), (int)ARG(3)); static int n_; if (n_++ < 20) SLOG("GetChatMemberByIndex %llx %d -> %llx", ID(A64(1)), (int)ARG(3), ID(m)); if (ARG(0)) wr64(ARG(0), m); ret_i32(c, ARG(0)); }  // CSteamID via hidden pointer
B(fr_clansend, 12) { bool r = SteamAPI_ISteamFriends_SendClanChatMessage(FRIENDS, A64(0), ARG_STR(2)); SLOG("SendClanChatMessage %llx -> %d", ID(A64(0)), r); ret_i32(c, r); }
B(fr_clanmsg, 28) {
    int32_t type = 0; u64 user = 0;
    int r = SteamAPI_ISteamFriends_GetClanChatMessage(FRIENDS, A64(0), (int)ARG(2), ARG(3) ? ARG_PTR(3) : NULL, (int)ARG(4), &type, &user);
    if (ARG(5)) wr32(ARG(5), (uint32_t)type);
    if (ARG(6)) wr64(ARG(6), user);
    SLOG("GetClanChatMessage %llx #%d -> %d bytes, type %d, from %llx", ID(A64(0)), (int)ARG(2), r, type, ID(user));
    ret_i32(c, r);
}
B(fr_clanadmin, 16) { ret_i32(c, SteamAPI_ISteamFriends_IsClanChatAdmin(FRIENDS, A64(0), A64(2))); }
B(utils_imgsize, 12) { ret_i32(c, SteamAPI_ISteamUtils_GetImageSize(UTILS, (int)ARG(0), ARG_PTR(1), ARG_PTR(2))); }
B(utils_imgrgba, 12) { ret_i32(c, SteamAPI_ISteamUtils_GetImageRGBA(UTILS, (int)ARG(0), ARG_PTR(1), (int)ARG(2))); }

// guest slot -> bridge thunk, per interface (old-version slot numbers: build/steam/flatmap.txt)
static const struct { int iface, slot; const char *name; } SLOTS[] = {
    {S_USER, 0, "user_hsteamuser"}, {S_USER, 1, "user_loggedon"}, {S_USER, 2, "user_steamid"}, {S_USER, 23, "user_level"},
    {S_FRIENDS, 0, "friends_name"},
    {S_USERSTATS, 0, "stats_request"}, {S_USERSTATS, 1, "stats_getf"}, {S_USERSTATS, 2, "stats_geti"},
    {S_USERSTATS, 3, "stats_setf"}, {S_USERSTATS, 4, "stats_seti"}, {S_USERSTATS, 6, "stats_ach"},
    {S_USERSTATS, 7, "stats_setach"}, {S_USERSTATS, 8, "stats_clrach"}, {S_USERSTATS, 9, "stats_achtime"},
    {S_USERSTATS, 10, "stats_store"}, {S_USERSTATS, 12, "stats_achattr"}, {S_USERSTATS, 13, "stats_progress"},
    {S_USERSTATS, 14, "stats_numach"}, {S_USERSTATS, 15, "stats_achname"},
    {S_USERSTATS, 16, "stats_requser"}, {S_USERSTATS, 17, "stats_usergetf"}, {S_USERSTATS, 18, "stats_usergeti"},
    {S_USERSTATS, 19, "stats_userach"}, {S_USERSTATS, 20, "stats_userachtime"},
    {S_APPS, 0, "apps_sub"}, {S_APPS, 1, "apps_lowviolence"}, {S_APPS, 2, "apps_cybercafe"}, {S_APPS, 4, "apps_lang"},
    {S_APPS, 5, "apps_langs"}, {S_APPS, 6, "apps_subapp"}, {S_APPS, 7, "apps_dlcinst"}, {S_APPS, 10, "apps_dlccount"},
    {S_APPS, 11, "apps_dlcdata"}, {S_APPS, 23, "apps_buildid"},
    {S_UTILS, 0, "utils_appactive"}, {S_UTILS, 1, "utils_pcactive"}, {S_UTILS, 2, "utils_universe"},
    {S_UTILS, 3, "utils_time"}, {S_UTILS, 4, "utils_country"}, {S_UTILS, 8, "utils_battery"}, {S_UTILS, 9, "utils_appid"},
    {S_UTILS, 23, "utils_uilang"},
    // stages 3+4
    {S_UTILS, 5, "utils_imgsize"}, {S_UTILS, 6, "utils_imgrgba"},
    {S_MATCHMAKING, 4, "mm_reqlist"}, {S_MATCHMAKING, 5, "mm_fstr"}, {S_MATCHMAKING, 6, "mm_fnum"},
    {S_MATCHMAKING, 7, "mm_fnear"}, {S_MATCHMAKING, 8, "mm_fslots"}, {S_MATCHMAKING, 9, "mm_fdist"},
    {S_MATCHMAKING, 10, "mm_fcount"}, {S_MATCHMAKING, 11, "mm_fcompat"}, {S_MATCHMAKING, 12, "mm_byindex"},
    {S_MATCHMAKING, 13, "mm_create"}, {S_MATCHMAKING, 14, "mm_join"}, {S_MATCHMAKING, 15, "mm_leave"},
    {S_MATCHMAKING, 16, "mm_invite"}, {S_MATCHMAKING, 17, "mm_nmembers"}, {S_MATCHMAKING, 18, "mm_member"},
    {S_MATCHMAKING, 19, "mm_getdata"}, {S_MATCHMAKING, 20, "mm_setdata"}, {S_MATCHMAKING, 21, "mm_datacount"},
    {S_MATCHMAKING, 22, "mm_databyindex"}, {S_MATCHMAKING, 23, "mm_deldata"}, {S_MATCHMAKING, 24, "mm_getmemberdata"},
    {S_MATCHMAKING, 25, "mm_setmemberdata"}, {S_MATCHMAKING, 26, "mm_chatsend"}, {S_MATCHMAKING, 27, "mm_chatentry"},
    {S_MATCHMAKING, 28, "mm_reqdata"}, {S_MATCHMAKING, 29, "mm_setgs"}, {S_MATCHMAKING, 30, "mm_getgs"},
    {S_MATCHMAKING, 31, "mm_setlimit"}, {S_MATCHMAKING, 32, "mm_getlimit"}, {S_MATCHMAKING, 33, "mm_settype"},
    {S_MATCHMAKING, 34, "mm_setjoinable"}, {S_MATCHMAKING, 35, "mm_owner"}, {S_MATCHMAKING, 36, "mm_setowner"},
    {S_MATCHMAKING, 37, "mm_setlinked"},
    {S_NETWORKING, 0, "net_send"}, {S_NETWORKING, 1, "net_avail"}, {S_NETWORKING, 2, "net_read"},
    {S_NETWORKING, 3, "net_accept"}, {S_NETWORKING, 4, "net_close"}, {S_NETWORKING, 5, "net_closech"},
    {S_NETWORKING, 6, "net_state"}, {S_NETWORKING, 7, "net_relay"},
    {S_GSNETWORKING, 0, "gsnet_send"}, {S_GSNETWORKING, 1, "gsnet_avail"}, {S_GSNETWORKING, 2, "gsnet_read"},
    {S_GSNETWORKING, 3, "gsnet_accept"}, {S_GSNETWORKING, 4, "gsnet_close"}, {S_GSNETWORKING, 5, "gsnet_closech"},
    {S_GSNETWORKING, 6, "gsnet_state"}, {S_GSNETWORKING, 7, "gsnet_relay"},
    {S_GAMESERVER, 1, "gs_product"}, {S_GAMESERVER, 2, "gs_desc"}, {S_GAMESERVER, 3, "gs_moddir"},
    {S_GAMESERVER, 4, "gs_dedicated"}, {S_GAMESERVER, 5, "gs_logon"}, {S_GAMESERVER, 6, "gs_logonanon"},
    {S_GAMESERVER, 7, "gs_logoff"}, {S_GAMESERVER, 8, "gs_loggedon"}, {S_GAMESERVER, 9, "gs_secure"},
    {S_GAMESERVER, 10, "gs_steamid"}, {S_GAMESERVER, 11, "gs_restart"}, {S_GAMESERVER, 12, "gs_maxplayers"},
    {S_GAMESERVER, 13, "gs_bots"}, {S_GAMESERVER, 14, "gs_name"}, {S_GAMESERVER, 15, "gs_map"},
    {S_GAMESERVER, 16, "gs_password"}, {S_GAMESERVER, 17, "gs_specport"}, {S_GAMESERVER, 18, "gs_specname"},
    {S_GAMESERVER, 19, "gs_clearkv"}, {S_GAMESERVER, 20, "gs_setkv"}, {S_GAMESERVER, 21, "gs_tags"},
    {S_GAMESERVER, 22, "gs_data"}, {S_GAMESERVER, 23, "gs_region"}, {S_GAMESERVER, 25, "gs_unauth"},
    {S_GAMESERVER, 27, "gs_updateuser"}, {S_GAMESERVER, 28, "gs_ticket"}, {S_GAMESERVER, 29, "gs_beginauth"},
    {S_GAMESERVER, 30, "gs_endauth"}, {S_GAMESERVER, 31, "gs_cancelticket"}, {S_GAMESERVER, 32, "gs_license"},
    {S_GAMESERVER, 33, "gs_groupstatus"}, {S_GAMESERVER, 34, "gs_gameplaystats"}, {S_GAMESERVER, 35, "gs_reputation"},
    {S_GAMESERVER, 36, "gs_publicip"}, {S_GAMESERVER, 37, "gs_inpacket"}, {S_GAMESERVER, 38, "gs_outpacket"},
    {S_GAMESERVER, 39, "gs_heartbeats"},
    {S_USER, 7, "user_voicestart"}, {S_USER, 8, "user_voicestop"}, {S_USER, 9, "user_voiceavail"},
    {S_USER, 10, "user_voiceget"}, {S_USER, 11, "user_voicedecomp"}, {S_USER, 12, "user_voicerate"},
    {S_USER, 13, "user_ticket"}, {S_USER, 14, "user_beginauth"}, {S_USER, 15, "user_endauth"},
    {S_USER, 16, "user_cancelticket"}, {S_USER, 17, "user_license"}, {S_USER, 18, "user_nat"},
    {S_USER, 19, "user_advertise"}, {S_USER, 20, "user_encticket_req"}, {S_USER, 21, "user_encticket"},
    {S_FRIENDS, 2, "fr_state"}, {S_FRIENDS, 3, "fr_count"}, {S_FRIENDS, 4, "fr_byindex"}, {S_FRIENDS, 5, "fr_relation"},
    {S_FRIENDS, 6, "fr_pstate"}, {S_FRIENDS, 7, "fr_name"}, {S_FRIENDS, 8, "fr_game"}, {S_FRIENDS, 10, "fr_level"},
    {S_FRIENDS, 11, "fr_nick"}, {S_FRIENDS, 17, "fr_has"}, {S_FRIENDS, 27, "fr_voice"}, {S_FRIENDS, 28, "fr_overlay"},
    {S_FRIENDS, 29, "fr_overlayuser"}, {S_FRIENDS, 30, "fr_overlayweb"}, {S_FRIENDS, 31, "fr_overlaystore"},
    {S_FRIENDS, 32, "fr_playedwith"}, {S_FRIENDS, 33, "fr_invitedialog"}, {S_FRIENDS, 34, "fr_avatar_s"},
    {S_FRIENDS, 35, "fr_avatar_m"}, {S_FRIENDS, 36, "fr_avatar_l"}, {S_FRIENDS, 37, "fr_requser"},
    {S_FRIENDS, 43, "fr_setrp"}, {S_FRIENDS, 44, "fr_clearrp"}, {S_FRIENDS, 45, "fr_getrp"}, {S_FRIENDS, 48, "fr_reqrp"},
    {S_FRIENDS, 49, "fr_invite"}, {S_FRIENDS, 38, "fr_officers"}, {S_FRIENDS, 39, "fr_clanowner"}, {S_FRIENDS, 40, "fr_officercount"}, {S_FRIENDS, 41, "fr_officer"}, {S_FRIENDS, 54, "fr_clanjoin"}, {S_FRIENDS, 55, "fr_clanleave"}, {S_FRIENDS, 56, "fr_clancount"}, {S_FRIENDS, 57, "fr_chatmember"}, {S_FRIENDS, 58, "fr_clansend"}, {S_FRIENDS, 59, "fr_clanmsg"}, {S_FRIENDS, 60, "fr_clanadmin"},
};
int steam_bridge_iface(int i) {
    return i == S_USER || i == S_FRIENDS || i == S_USERSTATS || i == S_APPS || i == S_UTILS || i == S_MATCHMAKING ||
           i == S_NETWORKING || i == S_GAMESERVER || i == S_GSNETWORKING;
}
void steam_bridge_patch(int i, uint32_t vt) {
    for (unsigned k = 0; k < sizeof SLOTS / sizeof *SLOTS; k++)
        if (SLOTS[k].iface == i) {
            char name[48];
            snprintf(name, sizeof name, "steamb::%s", SLOTS[k].name);
            wr32(vt + 4 * SLOTS[k].slot, rt_thunk("steam_api.dll", name));
        }
}

// ---- callbacks ----
// Guest CCallbackBase (MSVC): vtable [0] Run(void *, bool bIOFailure, SteamAPICall_t), [1] Run(void *),
// [2] GetCallbackSizeBytes; +4 uint8 m_nCallbackFlags (1 registered, 2 game server), +8 int m_iCallback.
enum { MAXREG = 512 };
static struct { uint32_t obj; int id; } CB[MAXREG];
static struct { uint32_t obj; uint64_t call; } CR[MAXREG];
static int NCB, NCR;
void steam_bridge_register(uint32_t obj, int id) {
    SLOG("register callback %d obj %#x%s", id, obj, rd8(obj + 4) & 2 ? " (game server)" : "");
    wr8(obj + 4, rd8(obj + 4) | 1), wr32(obj + 8, id);
    pthread_mutex_lock(&LOCK);
    if (NCB < MAXREG) CB[NCB].obj = obj, CB[NCB++].id = id;
    else fprintf(stderr, "[mow4mac] steam: too many callbacks\n");
    pthread_mutex_unlock(&LOCK);
}
void steam_bridge_unregister(uint32_t obj) {
    wr8(obj + 4, rd8(obj + 4) & ~1);
    pthread_mutex_lock(&LOCK);
    for (int i = 0; i < NCB; i++) if (CB[i].obj == obj) CB[i--] = CB[--NCB];
    pthread_mutex_unlock(&LOCK);
}
void steam_bridge_register_result(uint32_t obj, uint64_t call) {
    pthread_mutex_lock(&LOCK);
    if (NCR < MAXREG) CR[NCR].obj = obj, CR[NCR++].call = call;
    pthread_mutex_unlock(&LOCK);
}
void steam_bridge_unregister_result(uint32_t obj, uint64_t call) {
    pthread_mutex_lock(&LOCK);
    for (int i = 0; i < NCR; i++) if (CR[i].obj == obj && CR[i].call == call) CR[i--] = CR[--NCR];
    pthread_mutex_unlock(&LOCK);
}

// The callback structs we deliver: the Windows (guest) size, the bytes copied as is, and the one 8-byte field that
// moves (pack 4 -> pack 8: a uint64/CSteamID after an odd number of 4-byte fields), `from` -> `to`. Others are not
// delivered (their layout is unchecked).
static const struct { int id, gsize, copy, from, to; } CONV[] = {
    {101, 1, 1},       // SteamServersConnected_t
    {102, 8, 8},       // SteamServerConnectFailure_t
    {103, 4, 4},       // SteamServersDisconnected_t
    {115, 1, 1},       // GSPolicyResponse_t {uint8 secure}
    {143, 24, 12, 12, 16},  // ValidateAuthTicketResponse_t {CSteamID; EAuthSessionResponse; CSteamID owner}
    {154, 4, 4},       // EncryptedAppTicketResponse_t {EResult}
    {163, 8, 8},       // GetAuthSessionTicketResponse_t {HAuthTicket; EResult}
    {201, 16, 16},     // GSClientApprove_t {CSteamID; CSteamID owner}
    {202, 144, 140},   // GSClientDeny_t {CSteamID; EDenyReason; char[128]}
    {203, 16, 12},     // GSClientKick_t {CSteamID; EDenyReason}
    {209, 24, 18},     // GSClientGroupStatus_t {CSteamID user, group; bool member, officer}
    {304, 16, 12},     // PersonaStateChange_t {uint64 id; int flags}
    {331, 1, 1},       // GameOverlayActivated_t (old: uint8 active; newer fields appended)
    {333, 16, 16},     // GameLobbyJoinRequested_t {CSteamID lobby, friend}
    {334, 24, 20},     // AvatarImageLoaded_t {CSteamID; int image, wide, tall}
    {332, 128, 128},   // GameServerChangeRequested_t {char server[64], password[64]}
    {336, 16, 12},     // FriendRichPresenceUpdate_t {CSteamID; AppId_t}
    {337, 264, 264},   // GameRichPresenceJoinRequested_t {CSteamID friend; char connect[256]}
    {335, 16, 13},     // ClanOfficerListResponse_t {CSteamID clan; int officers; uint8 success}
    {338, 24, 20},     // GameConnectedClanChatMsg_t {CSteamID clan chat, user; int message id}
    {339, 16, 16},     // GameConnectedChatJoin_t {CSteamID clan chat, user}
    {340, 24, 18},     // GameConnectedChatLeave_t {CSteamID clan chat, user; bool kicked, dropped}
    {342, 16, 12},     // JoinClanChatRoomCompletionResult_t {CSteamID clan chat; EChatRoomEnterResponse}
    {503, 24, 24},     // LobbyInvite_t {uint64 user, lobby, game}
    {504, 24, 20},     // LobbyEnter_t {uint64 lobby; uint32 perms; bool locked; uint32 response}
    {505, 24, 17},     // LobbyDataUpdate_t {uint64 lobby, member; uint8 success}
    {506, 32, 28},     // LobbyChatUpdate_t {uint64 lobby, changed, making; uint32 state}
    {507, 24, 24},     // LobbyChatMsg_t {uint64 lobby, user; uint8 type; uint32 chat id}
    {509, 24, 22},     // LobbyGameCreated_t {uint64 lobby, server; uint32 ip; uint16 port}
    {510, 4, 4},       // LobbyMatchList_t {uint32 count}
    {512, 24, 17},     // LobbyKicked_t {uint64 lobby, admin; uint8 disconnect}
    {513, 16, 4, 4, 8},  // LobbyCreated_t {EResult; uint64 lobby}
    {714, 8, 8},       // GamepadTextInputDismissed_t {bool submitted; uint32 length} (newer: + app id, not copied)
    {1005, 4, 4},      // DlcInstalled_t
    {1101, 24, 12, 12, 16},  // UserStatsReceived_t {uint64 game; EResult; CSteamID user}
    {1102, 16, 12},    // UserStatsStored_t {uint64 game; EResult}
    {1103, 152, 148},  // UserAchievementStored_t {uint64 game; bool; char[128]; uint32 cur, max}
    {1108, 8, 8},      // UserStatsUnloaded_t
    {1109, 144, 144},  // UserAchievementIconFetched_t {uint64 game; char[128]; bool; int icon}
    {1202, 8, 8},      // P2PSessionRequest_t {CSteamID}
    {1203, 16, 9},     // P2PSessionConnectFail_t {CSteamID; uint8 error}
};
enum { CBMAX = 512 };  // the largest guest struct above, rounded up
static int conv(int id, const uint8_t *src, int n, uint8_t *dst) {  // -> guest size, or -1 if unknown
    for (unsigned k = 0; k < sizeof CONV / sizeof *CONV; k++)
        if (CONV[k].id == id) {
            memset(dst, 0, CONV[k].gsize);
            memcpy(dst, src, n < CONV[k].copy ? n : CONV[k].copy);
            if (CONV[k].to && n >= CONV[k].from + 8) memcpy(dst + CONV[k].to, src + CONV[k].from, 8);
            return CONV[k].gsize;
        }
    static uint8_t seen[8192];
    if (id >= 0 && id < 8192 && !seen[id]) seen[id] = 1, fprintf(stderr, "[mow4mac] steam: callback %d not bridged, dropped\n", id);
    return -1;
}

// flags: 1 = the client's callbacks, 3 = the game server's (CCallbackBase m_nCallbackFlags 2 = game server)
static void deliver(CPU *c, int id, const uint8_t *p, int n, int flags) {
    uint8_t buf[CBMAX];
    int gs = conv(id, p, n, buf);
    if (gs < 0) return;
    uint32_t objs[MAXREG], k = 0;  // snapshot: a handler may (un)register
    pthread_mutex_lock(&LOCK);
    for (int i = 0; i < NCB; i++) if (CB[i].id == id) objs[k++] = CB[i].obj;
    pthread_mutex_unlock(&LOCK);
    if (id != 1101) SLOG("%s callback %d (%d bytes) -> %u registered", flags == 3 ? "gs" : "client", id, n, k);
    if (!k) return;
    uint32_t g = heap_alloc(gs);
    for (uint32_t i = 0; i < k; i++) {
        if ((rd8(objs[i] + 4) & 3) != flags) continue;  // unregistered meanwhile, or the other side's
        memcpy(P(g), buf, gs);
        c->ecx = objs[i];
        call_guest(c, rd32(rd32(objs[i]) + 4), 1, &g);
    }
    heap_free(g);
}

static void call_done(CPU *c, int32_t pipe, const uint8_t *p) {  // SteamAPICallCompleted_t {uint64 call; int id; uint32 size}
    uint64_t call; int id; uint32_t size;
    memcpy(&call, p, 8), memcpy(&id, p + 8, 4), memcpy(&size, p + 12, 4);
    uint32_t obj = 0;
    pthread_mutex_lock(&LOCK);
    for (int i = 0; i < NCR; i++) if (CR[i].call == call) { obj = CR[i].obj; CR[i] = CR[--NCR]; break; }
    pthread_mutex_unlock(&LOCK);
    SLOG("call %llx done: result %d (%u bytes)%s", (unsigned long long)call, id, size, obj ? "" : (id == 1101 ? ", delivered as a callback" : ", nobody waiting"));
    if ((!obj && id != 1101) || size > 4096) return;
    uint8_t src[4096], buf[CBMAX];
    bool failed = false;
    if (!SteamAPI_ManualDispatch_GetAPICallResult(pipe, call, src, size, id, &failed)) failed = true;
    // RequestUserStats: the game waits for UserStatsReceived_t through its registered callback, not a call result
    // (2026-11-18: an opponent's stats came back "nobody waiting" and game.log said GetStatValue(...) failed x214).
    // With the manual dispatch, Steam only reports it as this call's result, so hand it to the callback as well.
    if (id == 342 && size >= 12) { int32_t rr; memcpy(&rr, src + 8, 4); SLOG("JoinClanChatRoom result: EChatRoomEnterResponse %d%s", rr, failed ? " (call failed)" : ""); }
    if (!obj) { int32_t er = 0; if (size >= 12) memcpy(&er, src + 8, 4); SLOG("UserStatsReceived for %llx: EResult %d%s", size >= 20 ? (unsigned long long)*(uint64_t *)(src + 12) : 0ull, er, failed ? " (call failed)" : ""); if (!failed) deliver(c, 1101, src, size, 1); return; }
    int gs = conv(id, src, size, buf);
    if (gs < 0) return;
    uint32_t g = heap_alloc(gs);
    memcpy(P(g), buf, gs);
    uint32_t a[4] = {g, failed, (uint32_t)call, (uint32_t)(call >> 32)};
    c->ecx = obj;
    call_guest(c, rd32(rd32(obj)), 4, a);
    heap_free(g);
}

static void pump(CPU *c, int32_t pipe, int flags) {
    SteamAPI_ManualDispatch_RunFrame(pipe);
    SteamCallbackMsg m;
    while (SteamAPI_ManualDispatch_GetNextCallback(pipe, &m)) {
        if (m.id == 703) call_done(c, pipe, m.param);
        else deliver(c, m.id, m.param, m.size, flags);
        SteamAPI_ManualDispatch_FreeLastCallback(pipe);
    }
}
void steam_bridge_run(CPU *c) {
    if (!ON) return;
    pump(c, SteamAPI_GetHSteamPipe(), 1);
    if (__atomic_exchange_n(&STATS_PENDING, 0, __ATOMIC_RELAXED)) {
        uint8_t u[20];
        uint64_t game = APPID, id = SteamAPI_ISteamUser_GetSteamID(USER);
        int32_t ok = SteamAPI_ISteamUser_BLoggedOn(USER) ? 1 : 3;  // k_EResultOK / k_EResultNoConnection
        memcpy(u, &game, 8), memcpy(u + 8, &ok, 4), memcpy(u + 12, &id, 8);
        deliver(c, 1101, u, 20, 1);
    }
}
void steam_bridge_gs_run(CPU *c) { if (steam_bridge_gs_on()) pump(c, SteamGameServer_GetHSteamPipe(), 3); }

// Self-check of the one non-trivial layout conversion (MOW4MAC_STEAM_SELFTEST=1 from steam_test or a run).
__attribute__((constructor)) static void conv_check(void) {
    if (!getenv("MOW4MAC_STEAM_SELFTEST")) return;
    uint8_t s[20], d[256];
    for (int i = 0; i < 20; i++) s[i] = (uint8_t)(i + 1);
    int ok = conv(1101, s, 20, d) == 24 && !memcmp(d, s, 12) && !d[12] && !d[15] && !memcmp(d + 16, s + 12, 8);
    ok &= conv(1102, s, 12, d) == 16 && !memcmp(d, s, 12) && !d[12];
    ok &= conv(513, s, 12, d) == 16 && !memcmp(d, s, 4) && !d[4] && !d[7] && !memcmp(d + 8, s + 4, 8);
    ok &= conv(143, s, 20, d) == 24 && !memcmp(d, s, 12) && !d[12] && !memcmp(d + 16, s + 12, 8);
    ok &= conv(504, s, 20, d) == 24 && !memcmp(d, s, 20) && !d[20];
    fprintf(stderr, "[mow4mac] steam: conv selftest %s\n", ok ? "ok" : "FAILED");
}
