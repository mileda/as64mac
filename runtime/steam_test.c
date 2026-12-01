// Self-test for runtime/steam.cpp against the real Steam client (it must be running, logged in, with AS2 (244450) in
// the library). The calls go the game's way: guest -> steam_api64 thunks -> guest interface objects' vtables.
//   clang++ -std=c++20 -c -O1 -g -w -Iruntime -Ibuild/steam -I "$STEAMWORKS_SDK" \
//       runtime/steam.cpp -o build/steam/steam.o
//   clang -O1 -w -ffp-contract=off -Iruntime runtime/rt.c runtime/proc.c runtime/hle.c runtime/kernel32*.c \
//       runtime/steam_test.c build/steam/steam.o -lc++ -liconv -licucore -framework CoreFoundation -o build/steam_test && build/steam_test
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "hle.h"
#include "host.h"
#include "proc.h"

const FnEntry FN_TABLE[] = {{0, 0}};
const int FN_COUNT = 0;
int steam_bridge_counts(int *ifaces, int *callbacks);

static CPU C;
static int fails;
#define CHECK(name, cond)                                                                                              \
    do {                                                                                                               \
        int ok_ = !!(cond);                                                                                            \
        printf("%s %s\n", ok_ ? "ok  " : "FAIL", name);                                                                \
        fails += !ok_;                                                                                                 \
    } while (0)
#define N(...) sizeof((uint64_t[]){__VA_ARGS__}) / 8, (uint64_t[]){__VA_ARGS__}
#define S(fn, ...) call_guest(&C, rt_thunk("steam_api64.dll", #fn), N(__VA_ARGS__))
#define S0(fn) call_guest(&C, rt_thunk("steam_api64.dll", #fn), 0, 0)
#define P64(p) ((uint64_t)(uintptr_t)(p))
#define VCALL(obj, slot, ...) call_guest(&C, rd64(rd64(obj) + 8 * (slot)), N(obj, __VA_ARGS__))
#define VCALL0(obj, slot) call_guest(&C, rd64(rd64(obj) + 8 * (slot)), N(obj))

// a guest-side accessor init function and CCallbackBase, as the game's compiled SDK code has them
static uint64_t INIT_ARG, INIT_CALLS;
HOST_IN(t, "test.dll", init, "init") { INIT_ARG = ARG(0), INIT_CALLS++, wr64(ARG(0), 0x1234); }
static uint8_t GOT[64];
static uint64_t GOT_CALL, GOT_RUNS, GOT_FAILED;
HOST_IN(t, "test.dll", run3, "run3") { memcpy(GOT, ARG_PTR(1), sizeof GOT), GOT_FAILED = (uint8_t)ARG(2), GOT_CALL = ARG(3), GOT_RUNS++; }
HOST_IN(t, "test.dll", run1, "run1") { memcpy(GOT, ARG_PTR(1), sizeof GOT), GOT_RUNS++; }
HOST_IN(t, "test.dll", size, "size") { ret_i32(c, 24); }

int main(void) {
    rt_init();
    rt_thread_init(&C);
    setenv("SteamAppId", "244450", 0);
    setenv("AS64MAC_STEAM_WRITE", "0", 1);  // the test must not change the account
    int ifaces, cbs, versions = steam_bridge_counts(&ifaces, &cbs);
    printf("bridge: %d interface classes, %d version strings, %d callback structs\n", ifaces, versions, cbs);
    CHECK("34 interface classes", ifaces == 34);

    // the accessor context: init runs once per API init
    uint64_t ctx[3] = {rt_thunk("test.dll", "init"), 0, 0};
    CHECK("ContextInit returns &ctx[2]", S(SteamInternal_ContextInit, P64(ctx)) == P64(&ctx[2]));
    CHECK("  ran init(&ctx[2])", INIT_CALLS == 1 && INIT_ARG == P64(&ctx[2]) && ctx[2] == 0x1234);
    S(SteamInternal_ContextInit, P64(ctx));
    CHECK("  not again with the same counter", INIT_CALLS == 1);

    if (!(uint32_t)S0(SteamAPI_IsSteamRunning)) {
        printf("FAIL Steam isn't running: start Steam and run again\n");
        return 1;
    }
    char err[1024] = "";
    uint32_t r = (uint32_t)S(SteamInternal_SteamAPI_Init, P64("SteamUser023\0SteamUtils011\0\0"), P64(err));
    printf("init %u %s\n", r, err);
    CHECK("SteamAPI_Init OK", r == 0);
    if (r) return 1;
    S(SteamInternal_ContextInit, P64(ctx));
    CHECK("  ContextInit re-runs init after SteamAPI_Init", INIT_CALLS == 2);
    uint64_t user = (uint32_t)S0(SteamAPI_GetHSteamUser);
    CHECK("GetHSteamUser != 0", user);
    uint64_t utils = S(SteamInternal_FindOrCreateUserInterface, user, P64("SteamUtils011"));
    CHECK("SteamUtils011 object", utils);
    CHECK("  the same object twice", S(SteamInternal_FindOrCreateUserInterface, user, P64("SteamUtils011")) == utils);
    CHECK("  ISteamUtils::GetAppID() == 244450", (uint32_t)VCALL0(utils, 8) == 244450);
    uint64_t su = S(SteamInternal_FindOrCreateUserInterface, user, P64("SteamUser023"));
    uint64_t id = 0xdeadbeef, sret = VCALL(su, 2, P64(&id));  // CSteamID GetSteamID(): returned through the hidden pointer
    printf("steam id %llu\n", (unsigned long long)id);
    CHECK("  ISteamUser::GetSteamID() through the hidden pointer", sret == P64(&id) && (id >> 56) == 1 /* public universe */);
    uint64_t fr = S(SteamInternal_FindOrCreateUserInterface, user, P64("SteamFriends018"));
    const char *name = (const char *)(uintptr_t)VCALL0(fr, 0);
    CHECK("  ISteamFriends::GetPersonaName() non-empty", name && *name);
    // BIsDlcInstalled answers ownership (steam.cpp dlc_installed): the Mac client calls every AS2 DLC not installed
    uint64_t apps = S(SteamInternal_FindOrCreateUserInterface, user, P64("STEAMAPPS_INTERFACE_VERSION009"));
    uint32_t deluxe = 0x425ea, owned = (uint32_t)VCALL(apps, 6, deluxe) & 0xff, inst = (uint32_t)VCALL(apps, 7, deluxe) & 0xff;
    printf("Deluxe DLC %u: owned %u installed %u\n", deluxe, owned, inst);
    CHECK("  ISteamApps::BIsDlcInstalled(Deluxe) == BIsSubscribedApp", inst == owned);
    uint32_t other = 10;  // an app this account doesn't own (Mac Steam answers 1 for some ids that don't exist, e.g. 1)
    CHECK("  ISteamApps::BIsDlcInstalled(app 10) == BIsSubscribedApp", ((uint32_t)VCALL(apps, 7, other) & 0xff) == ((uint32_t)VCALL(apps, 6, other) & 0xff));

    // a call result: RequestUserStats(me) -> UserStatsReceived_t (1101), Windows layout {u64 game @0; i32 result @8; CSteamID user @12 (a pack(1) class); size 24}
    uint64_t vt[3] = {rt_thunk("test.dll", "run3"), rt_thunk("test.dll", "run1"), rt_thunk("test.dll", "size")};
    uint64_t cr[4] = {P64(vt), 1101ull << 32, 0, 0};  // flags 0, m_iCallback 1101 at +12
    uint64_t stats = S(SteamInternal_FindOrCreateUserInterface, user, P64("STEAMUSERSTATS_INTERFACE_VERSION013"));
    uint64_t call = VCALL(stats, 15, id);  // RequestUserStats(CSteamID): an 8-byte struct by value
    CHECK("RequestUserStats -> an API call", call);
    S(SteamAPI_RegisterCallResult, P64(cr), call);
    for (int i = 0; i < 500 && !GOT_RUNS; i++) S0(SteamAPI_RunCallbacks), usleep(10000);
    uint64_t game, user_id;
    int32_t res;
    memcpy(&game, GOT, 8), memcpy(&res, GOT + 8, 4), memcpy(&user_id, GOT + 12, 8);
    printf("call result: runs %llu failed %llu game %llu result %d user %llu\n", (unsigned long long)GOT_RUNS,
           (unsigned long long)GOT_FAILED, (unsigned long long)game, res, (unsigned long long)user_id);
    CHECK("  Run(void *, bool, call) once, for this call", GOT_RUNS == 1 && GOT_CALL == call && !GOT_FAILED);
    CHECK("  UserStatsReceived_t in the Windows layout", game == 244450 && res == 1 && user_id == id);

    // achievements and stats, read only (the game's names: AS64 source: game/steam/eSteamAchievementList.h, eSteamStatList.h)
    uint32_t nach = (uint32_t)VCALL0(stats, 13);  // GetNumAchievements
    const char *ach0 = (const char *)(uintptr_t)VCALL(stats, 14, 0);  // GetAchievementName(0)
    uint32_t got = 0;
    for (uint32_t i = 0; i < nach; i++) {
        uint8_t b = 0;
        const char *nm = (const char *)(uintptr_t)VCALL(stats, 14, i);
        uint32_t t = 0;
        if (nm && (uint8_t)VCALL(stats, 8, P64(nm), P64(&b), P64(&t)) && b) got++, printf("unlocked %s at %u\n", nm, t);
    }
    printf("achievements: %u, first %s, unlocked %u\n", nach, ach0 ? ach0 : "(null)", got);
    CHECK("  GetNumAchievements > 0, GetAchievementName(0) set", nach > 0 && ach0 && *ach0);
    uint8_t ach = 2, uach = 2;
    uint32_t when = 0;
    CHECK("  GetAchievement(skirmish_00_tutorial_easy)", (uint8_t)VCALL(stats, 5, P64("skirmish_00_tutorial_easy"), P64(&ach)) && ach < 2);
    CHECK("  GetAchievementAndUnlockTime agrees", (uint8_t)VCALL(stats, 8, P64("skirmish_00_tutorial_easy"), P64(&uach), P64(&when)) && uach == ach && (!ach || when));
    int32_t xp = -1, uxp = -2;
    CHECK("  GetStat(int32 experience_usa_v0.5)", (uint8_t)VCALL(stats, 1, P64("experience_usa_v0.5"), P64(&xp)) && xp >= 0);
    CHECK("  GetUserStat(me, int32) == GetStat", (uint8_t)VCALL(stats, 17, id, P64("experience_usa_v0.5"), P64(&uxp)) && uxp == xp);
    printf("skirmish_00_tutorial_easy %u (unlocked at %u), experience_usa_v0.5 %d\n", ach, when, xp);

    // writes are blocked with AS64MAC_STEAM_WRITE=0 (set here: the test must not touch the account)
    CHECK("SetAchievement blocked", (uint8_t)VCALL(stats, 6, P64("NO_SUCH_ACH")) == 0);
    S0(SteamAPI_Shutdown);
    CHECK("FindOrCreate after Shutdown -> NULL", S(SteamInternal_FindOrCreateUserInterface, user, P64("SteamUtils011")) == 0);
    printf(fails ? "%d FAILED\n" : "all ok\n", fails);
    return fails != 0;
}
