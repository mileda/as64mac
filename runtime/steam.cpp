// steam_api64.dll (x64) over the Mac Steam client's own libsteam_api.dylib (build/steam/, a copy of the one in
// Steam.app; AS64MAC_STEAM_LIB overrides). AS64 is built with Steamworks SDK 1.65 and asks for its interfaces by
// version string (SteamInternal_FindOrCreateUserInterface): the native library is asked for the same versions, so each
// native object implements exactly the SDK 1.65 class this file is compiled against. The game gets a guest object per
// native interface whose vtable is host thunks, one per MSVC slot (build/steam/steam_gen.inc, tools/steam_gen.py):
// a thunk reads the Windows x64 arguments, converts structs laid out differently (Windows pack 8 vs the SDK's pack 4
// on macOS), calls the native C++ method, and returns the Windows way (structs through the hidden pointer).
// Callbacks: the library runs in manual-dispatch mode; SteamAPI_RunCallbacks / SteamGameServer_RunCallbacks hand each
// callback to the guest CCallbackBase objects registered for it (converted), call results to their CCallResult.
// Calls that change the user's Steam account (stats, achievements, leaderboards, cloud files, workshop items,
// inventory: tools/steam_gen.py WRITES) run (user's choice, 2026-11-24); AS64MAC_STEAM_WRITE=0 blocks them: they fail as an offline call
// would, logged once each. AS64MAC_STEAM_TRACE=1 logs every interface call.
// Self-test: runtime/steam_test.c.
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <map>
#include <mutex>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#define protected public  // ISteamClient's and ISteamGameServer's protected slots are bridged like the rest
#include "sdk/all.cpp"        // every SDK 1.65 header (tools/steam_gen.py writes it)
#undef protected

#define restrict __restrict
extern "C" {
#include "hle.h"
#include "host.h"
#include "proc.h"
}

#define DLL "as64mac_steam.dll"  // the thunks' own namespace (the game never imports it)

// ---- the native library ----
static struct {
    decltype(&SteamAPI_IsSteamRunning) IsSteamRunning;
    decltype(&SteamInternal_SteamAPI_Init) Init;
    decltype(&SteamAPI_Shutdown) Shutdown;
    decltype(&SteamAPI_GetHSteamUser) GetHSteamUser;
    decltype(&SteamAPI_GetHSteamPipe) GetHSteamPipe;
    decltype(&SteamGameServer_GetHSteamUser) GSGetHSteamUser;
    decltype(&SteamGameServer_GetHSteamPipe) GSGetHSteamPipe;
    decltype(&SteamInternal_FindOrCreateUserInterface) FindUser;
    decltype(&SteamInternal_FindOrCreateGameServerInterface) FindGS;
    decltype(&SteamInternal_GameServer_Init_V2) GSInit;
    decltype(&SteamGameServer_Shutdown) GSShutdown;
    decltype(&SteamAPI_ManualDispatch_Init) MDInit;
    decltype(&SteamAPI_ManualDispatch_RunFrame) MDRunFrame;
    decltype(&SteamAPI_ManualDispatch_GetNextCallback) MDNext;
    decltype(&SteamAPI_ManualDispatch_FreeLastCallback) MDFree;
    decltype(&SteamAPI_ManualDispatch_GetAPICallResult) MDResult;
} N;
static int load_once(void) {
    char path[1100];
    const char *lib = getenv("AS64MAC_STEAM_LIB");
    if (!lib) {
        side_file("steam/libsteam_api.dylib", path, sizeof path);
        lib = path;
    }
    void *h = dlopen(lib, RTLD_NOW | RTLD_LOCAL);
    if (!h) return fprintf(stderr, "[as64mac] steam: %s: Steam off\n", dlerror()), 0;
    void **f = (void **)&N;
    static const char *names[] = {"SteamAPI_IsSteamRunning", "SteamInternal_SteamAPI_Init", "SteamAPI_Shutdown",
        "SteamAPI_GetHSteamUser", "SteamAPI_GetHSteamPipe", "SteamGameServer_GetHSteamUser", "SteamGameServer_GetHSteamPipe",
        "SteamInternal_FindOrCreateUserInterface", "SteamInternal_FindOrCreateGameServerInterface",
        "SteamInternal_GameServer_Init_V2", "SteamGameServer_Shutdown", "SteamAPI_ManualDispatch_Init",
        "SteamAPI_ManualDispatch_RunFrame", "SteamAPI_ManualDispatch_GetNextCallback",
        "SteamAPI_ManualDispatch_FreeLastCallback", "SteamAPI_ManualDispatch_GetAPICallResult"};
    for (unsigned i = 0; i < sizeof names / sizeof *names; i++)
        if (!(f[i] = dlsym(h, names[i]))) return fprintf(stderr, "[as64mac] steam: %s missing in %s: Steam off\n", names[i], lib), 0;
    return 1;
}
static int loaded(void) {
    static int ok = -1;
    static std::once_flag once;
    std::call_once(once, [] { ok = load_once(); });
    return ok;
}
static int ON, GS_ON, TRACE;
static bool write_ok(void) {  // read at the first write call
    static const bool ok = [] { const char *w = getenv("AS64MAC_STEAM_WRITE"); return !(w && !strcmp(w, "0")); }();
    return ok;
}
__attribute__((constructor)) static void env(void) {
    const char *t = getenv("AS64MAC_STEAM_TRACE");
    TRACE = t && !strcmp(t, "1");
}
[[noreturn]] static void stop(const char *what, const char *why) {
    fprintf(stderr, "unimplemented import steam_api64.dll!%s (%s)\n", what, why);
    exit(9);
}

// ---- record layouts: Win<T> converts between the Windows (guest) and macOS (native) layouts ----
struct Copy { int w, m, n; };
template <class T> struct Win {
    static constexpr int size = sizeof(T);
    static constexpr bool conv = false;
    static void to_win(uint8_t *w, const void *m) { memcpy(w, m, sizeof(T)); }
    static void to_mac(void *m, const uint8_t *w) { memcpy(m, w, sizeof(T)); }
};
#define STEAM_CONV(T, wsize, ...)                                                                                     \
    template <> struct Win<T> {                                                                                       \
        static constexpr int size = wsize;                                                                            \
        static constexpr bool conv = true;                                                                            \
        static constexpr Copy f[] = {__VA_ARGS__};                                                                    \
        static void to_win(uint8_t *w, const void *m) {                                                               \
            memset(w, 0, wsize);                                                                                      \
            for (const Copy &c : f) memcpy(w + c.w, (const uint8_t *)m + c.m, c.n);                                   \
        }                                                                                                             \
        static void to_mac(void *m, const uint8_t *w) {                                                               \
            memset(m, 0, sizeof(T));                                                                                  \
            for (const Copy &c : f) memcpy((uint8_t *)m + c.m, w + c.w, c.n);                                         \
        }                                                                                                             \
    };
#define STEAM_IFACE(cls, ver)
#define STEAM_CLASS(cls, n)
#define STEAM_SLOT(cls, slot, name, write, ...)
#define STEAM_DTOR(cls, slot)
#define STEAM_RECORD(T)
#include "steam_gen.inc"
#undef STEAM_CONV
#undef STEAM_IFACE
#undef STEAM_CLASS
#undef STEAM_SLOT
#undef STEAM_DTOR
#undef STEAM_RECORD

// ---- guest objects for native interfaces ----
// A guest object is {vtable, native}; one per native object (the game compares the pointers it gets).
struct GObj { uint64_t vtbl; void *native; };
static std::mutex OBJ_LOCK;
static std::map<void *, GObj *> OBJS;
static std::map<std::string, int> &class_slots() {  // filled by STEAM_CLASS constructors (before static init)
    static std::map<std::string, int> m;
    return m;
}
static uint64_t vtable_of(const char *cls) {    // OBJ_LOCK held
    static std::map<std::string, uint64_t *> vts;
    uint64_t *&v = vts[cls];
    if (!v) {
        int n = class_slots()[cls];
        v = (uint64_t *)calloc((size_t)n + 1, 8);
        for (int k = 0; k < n; k++) v[k] = rt_thunk(DLL, (std::string(cls) + "#" + std::to_string(k)).c_str());
    }
    return (uint64_t)(uintptr_t)v;
}
static uint64_t wrap(void *native, const char *cls) {
    if (!native) return 0;
    std::lock_guard<std::mutex> g(OBJ_LOCK);
    GObj *&o = OBJS[native];
    if (!o) o = new GObj{vtable_of(cls), native};
    return (uint64_t)(uintptr_t)o;
}
template <class I> I *native(uint64_t g) { return g ? (I *)((GObj *)(uintptr_t)g)->native : nullptr; }
template <class I> const char *class_name();
#define STEAM_IFACE(cls, ver)
#define STEAM_CLASS(cls, n)                                                                                           \
    template <> const char *class_name<cls>() { return #cls; }                                                       \
    __attribute__((constructor)) static void class_##cls(void) { class_slots()[#cls] = n; }
#define STEAM_SLOT(cls, slot, name, write, ...)
#define STEAM_DTOR(cls, slot)
#define STEAM_RECORD(T)
#define STEAM_CONV(T, wsize, ...)
#include "steam_gen.inc"
#undef STEAM_CLASS

// ---- the warning hook: SetWarningMessageHook(guest function) ----
static uint64_t WARN_HOOK;
static void warn_tramp(int severity, const char *text) {
    if (rt_thread_cpu && WARN_HOOK) {
        uint64_t a[2] = {(uint64_t)severity, (uint64_t)(uintptr_t)text};
        call_guest(rt_thread_cpu, WARN_HOOK, 2, a);
    } else fprintf(stderr, "[as64mac] steam warning %d: %s\n", severity, text);
}

// ---- argument and return conversion (Windows x64 member function -> native C++ call) ----
template <class T> using bare = std::remove_cv_t<std::remove_pointer_t<std::remove_reference_t<T>>>;
template <class T, class = void> constexpr bool complete = false;
template <class T> constexpr bool complete<T, std::void_t<decltype(sizeof(T))>> = true;
// a pointer the bridge can't hand over: an interface object (a guest one has a guest vtable; a native one would need its
// own guest wrapper), or a type SDK 1.65 only declares (its layout unknown here)
template <class T> constexpr bool opaque = std::disjunction_v<std::bool_constant<!complete<T>>, std::is_polymorphic<T>>;
template <class T> struct is_conv : std::bool_constant<Win<T>::conv> {};
template <class T> constexpr bool conv_v = std::conjunction_v<std::bool_constant<complete<T>>, is_conv<T>>;
struct At { CPU *c; uint64_t sp; int n; const char *what; };
template <class A> struct Hold {
    A v;
    explicit Hold(At a) {
        uint64_t r = host_arg(a.c, a.sp, a.n);
        if constexpr (std::is_same_v<A, float>) v = host_arg_xmm(a.c, a.sp, a.n).f32[0];
        else if constexpr (std::is_same_v<A, double>) v = host_arg_xmm(a.c, a.sp, a.n).f64[0];
        else if constexpr (std::is_same_v<A, bool>) v = (uint8_t)r != 0;
        else if constexpr (std::is_same_v<A, SteamAPIWarningMessageHook_t>) WARN_HOOK = r, v = r ? warn_tramp : nullptr;
        else if constexpr (std::is_pointer_v<A> && std::is_function_v<std::remove_pointer_t<A>>) {
            if (r) stop(a.what, "a guest function pointer handed to Steam");
            v = nullptr;
        } else if constexpr (std::is_pointer_v<A>) v = (A)(uintptr_t)r;
        else if constexpr (std::is_integral_v<A> || std::is_enum_v<A>) v = (A)r;
        else {  // a struct by value: in the register if 1, 2, 4 or 8 bytes on Windows, else a pointer to a copy
            static_assert(std::is_class_v<A> || std::is_union_v<A>);
            constexpr int ws = Win<A>::size;
            uint8_t w[ws];
            if (ws == 1 || ws == 2 || ws == 4 || ws == 8) memcpy(w, &r, ws);
            else memcpy(w, (const void *)(uintptr_t)r, ws);
            Win<A>::to_mac(&v, w);
        }
    }
    A get() { return v; }
};
// a pointer or reference to a struct laid out differently: a native copy, written back unless const
template <class T> struct Conv {
    uint8_t *g;
    std::remove_cv_t<T> tmp;
    Conv(At a) : g((uint8_t *)(uintptr_t)host_arg(a.c, a.sp, a.n)) { if (g) Win<std::remove_cv_t<T>>::to_mac((void *)&tmp, g); }
    ~Conv() { if (g && !std::is_const_v<T>) Win<std::remove_cv_t<T>>::to_win(g, &tmp); }
    T *ptr() { return g ? &tmp : nullptr; }
};
template <class T> struct Hold<T *> {
    std::conditional_t<conv_v<std::remove_cv_t<T>>, Conv<T>, int> cv;
    T *v;
    explicit Hold(At a) : cv(make(a)) {
        if constexpr (conv_v<std::remove_cv_t<T>>) v = cv.ptr();
        else if constexpr (std::is_function_v<T>) { if (host_arg(a.c, a.sp, a.n)) stop(a.what, "a guest function pointer handed to Steam"); v = nullptr; }
        else if constexpr (!std::is_void_v<std::remove_cv_t<T>> && opaque<std::remove_cv_t<T>>) {
            if (host_arg(a.c, a.sp, a.n)) stop(a.what, "an interface object or a struct of unknown layout handed to Steam");
            v = nullptr;
        }
        else v = (T *)(uintptr_t)host_arg(a.c, a.sp, a.n);
    }
    static auto make(At a) { if constexpr (conv_v<std::remove_cv_t<T>>) return Conv<T>(a); else return 0; }
    T *get() { return v; }
};
template <class T> struct Hold<T &> {
    Hold<T *> p;
    explicit Hold(At a) : p(a) {}
    T &get() { return *p.get(); }
};
template <> struct Hold<SteamAPIWarningMessageHook_t> {
    SteamAPIWarningMessageHook_t v;
    explicit Hold(At a) { WARN_HOOK = host_arg(a.c, a.sp, a.n), v = WARN_HOOK ? warn_tramp : nullptr; }
    SteamAPIWarningMessageHook_t get() { return v; }
};

template <class R> static void put_ret(CPU *c, uint64_t sp, R r, const char *what) {
    if constexpr (std::is_same_v<R, bool>) c->rax = r ? 1 : 0;
    else if constexpr (std::is_same_v<R, float>) ret_f32(c, r);
    else if constexpr (std::is_same_v<R, double>) ret_f64(c, r);
    else if constexpr (std::is_pointer_v<R> && !std::is_void_v<bare<R>> && !complete<bare<R>>) {
        if (r) stop(what, "returns an interface or struct SDK 1.65 only declares");
        c->rax = 0;
    } else if constexpr (std::is_pointer_v<R> && std::is_polymorphic_v<bare<R>>)
        c->rax = wrap((void *)r, class_name<bare<R>>());
    else if constexpr (std::is_pointer_v<R>) {
        if constexpr (!std::is_void_v<bare<R>> && !std::is_function_v<std::remove_pointer_t<R>>)
            if constexpr (std::is_class_v<bare<R>>)
                if constexpr (Win<bare<R>>::conv) stop(what, "returns a pointer to a struct laid out differently");
        c->rax = (uint64_t)(uintptr_t)r;
    } else if constexpr (std::is_integral_v<R> || std::is_enum_v<R>) c->rax = (uint64_t)(int64_t)r;
    else {  // a struct: MSVC member functions return it through the hidden pointer (argument 1, after this)
        uint64_t p = host_arg(c, sp, 1);
        Win<R>::to_win((uint8_t *)(uintptr_t)p, &r);
        c->rax = p;
    }
}

template <class M> struct Thunk;
template <class I, class R, class... A> struct Thunk<R (I::*)(A...)> {
    template <R (I::*F)(A...), size_t... K>
    static void call(CPU *c, uint64_t sp, const char *what, std::index_sequence<K...>) {
        constexpr int base = 1 + (std::is_class_v<R> ? 1 : 0);
        I *self = native<I>(c->rcx);
        if (!self) stop(what, "called on a NULL interface");
        std::tuple<Hold<A>...> h{At{c, sp, base + (int)K, what}...};
        if constexpr (std::is_void_v<R>) (self->*F)(std::get<K>(h).get()...);
        else put_ret<R>(c, sp, (self->*F)(std::get<K>(h).get()...), what);
    }
    template <R (I::*F)(A...)> static void run(CPU *c, uint64_t sp, const char *what, int write) {
        if (TRACE) fprintf(stderr, "[as64mac] steam call %s\n", what);
        if (write && !write_ok()) {
            static int logged;
            if (!logged++) fprintf(stderr, "[as64mac] steam: %s blocked (changes the Steam account; AS64MAC_STEAM_WRITE=0)\n", what);
            if constexpr (std::is_class_v<R>) memset((void *)(uintptr_t)host_arg(c, sp, 1), 0, Win<R>::size), c->rax = host_arg(c, sp, 1);
            else if constexpr (std::is_same_v<R, float> || std::is_same_v<R, double>) ret_f64(c, 0);
            else c->rax = 0;  // false, k_uAPICallInvalid, an invalid handle
            return;
        }
        call<F>(c, sp, what, std::index_sequence_for<A...>{});
    }
};
// ISteamApps::BIsDlcInstalled: the Mac client says "not installed" for every DLC, because AS2 is a Windows game it
// never installed; the DLC data is in the game folder (resource/map_dlc_*.pak, map_origins*.pak, video_origins.pak).
// So an owned DLC counts as installed (as mow4mac's steam_dlc.txt did); AS64 checks it for DLC campaigns, DLC maps,
// Airborne AI bots and the Deluxe edition (eGrainParameters.cpp IsDlcInstalled).
// shortcut: ownership only, not a per-DLC check of its data files (no app id -> pak table); upgrade if a DLC turns
// up owned without data.
static void dlc_installed(CPU *c, uint64_t sp) {
    ISteamApps *apps = native<ISteamApps>(c->rcx);
    if (!apps) stop("ISteamApps::BIsDlcInstalled", "called on a NULL interface");
    if (TRACE) fprintf(stderr, "[as64mac] steam call ISteamApps::BIsDlcInstalled (owned = installed)\n");
    c->rax = apps->BIsSubscribedApp((AppId_t)(uint32_t)host_arg(c, sp, 1));
}
// ISteamParties::GetAvailableBeaconLocations(SteamPartyBeaconLocation_t *, uint32 max) fills an array of a struct laid
// out differently: Conv copies one. AS64 doesn't use ISteamParties; it stops if called.
#define STEAM_IFACE(cls, ver)
#define STEAM_CLASS(cls, n)
#define STEAM_SLOT(cls, slot, name, write, ...)                                                                       \
    HOST_IN(st, DLL, cls##_##slot, #cls "#" #slot) {                                                                  \
        if (!strcmp(#cls "::" #name, "ISteamParties::GetAvailableBeaconLocations")) stop(#cls "::" #name, "an array of structs laid out differently"); \
        if (!strcmp(#cls "::" #name, "ISteamApps::BIsDlcInstalled")) return dlc_installed(c, sp);                    \
        Thunk<__VA_ARGS__>::run<&cls::name>(c, sp, #cls "::" #name, write);                                           \
    }
#define STEAM_DTOR(cls, slot)                                                                                         \
    HOST_IN(st, DLL, cls##_##slot, #cls "#" #slot) { stop(#cls "::~" #cls, "the game deleting a Steam interface"); }
#define STEAM_RECORD(T)
#define STEAM_CONV(T, wsize, ...)
#include "steam_gen.inc"
#undef STEAM_IFACE
#undef STEAM_SLOT
#undef STEAM_DTOR

// version string -> interface class
static const struct { const char *version, *cls; } IFACES[] = {
#define STEAM_IFACE(cls, ver) {ver, #cls},
#define STEAM_SLOT(cls, slot, name, write, ...)
#define STEAM_DTOR(cls, slot)
#include "steam_gen.inc"
};
static const char *class_of(const char *version) {
    for (const auto &e : IFACES) if (version && !strcmp(e.version, version)) return e.cls;
    return nullptr;
}
#undef STEAM_IFACE
#undef STEAM_SLOT
#undef STEAM_DTOR

// ---- callbacks ----
// Guest CCallbackBase (MSVC x64): vtable [0] Run(void *, bool bIOFailure, SteamAPICall_t), [1] Run(void *),
// [2] GetCallbackSizeBytes (tools/steam_gen.py checks the order); +8 uint8 m_nCallbackFlags (1 registered,
// 2 game server), +12 int m_iCallback.
struct CbType { int id, mac_size, win_size; void (*to_win)(uint8_t *, const void *); const char *name; };
template <class T, class = void> struct CbOf { static void add(std::vector<CbType> &) {} };
template <class T> struct CbOf<T, std::void_t<decltype(T::k_iCallback)>> {
    static void add(std::vector<CbType> &v) { v.push_back({(int)T::k_iCallback, (int)sizeof(T), Win<T>::size, Win<T>::to_win, typeid(T).name()}); }
};
static std::vector<CbType> &cb_types() {
    static std::vector<CbType> v = [] {
        std::vector<CbType> t;
#define STEAM_IFACE(cls, ver)
#define STEAM_CLASS(cls, n)
#define STEAM_SLOT(cls, slot, name, write, ...)
#define STEAM_DTOR(cls, slot)
#define STEAM_RECORD(T) CbOf<T>::add(t);
#include "steam_gen.inc"
        return t;
    }();
    return v;
}
static const CbType *cb_type(int id) {
    for (const CbType &t : cb_types()) if (t.id == id) return &t;
    return nullptr;
}
// TODO 74: an id with no SDK 1.65 struct is logged once per id and place (any id; ids reach ~6000 in SDK 1.65)
static bool first_unknown(int id, int where) {
    static std::mutex m;
    static std::vector<std::pair<int, int>> seen;
    std::lock_guard<std::mutex> g(m);
    for (auto &e : seen) if (e.first == id && e.second == where) return false;
    seen.push_back({id, where});
    return true;
}
static std::mutex CB_LOCK;
static std::vector<std::pair<uint64_t, int>> CBS;       // (object, callback id)
static std::vector<std::pair<uint64_t, uint64_t>> CRS;  // (object, API call)

// The host buffers of one Steam message's delivery. A Run handler that throws (the game's exception unwinds through
// this host frame, host.h call_guest_cleanup; teftiş 3 k13) leaves the frame for good: held_free frees them and the
// message (FreeLastCallback), as the unwind of Windows' steam_api64 frames would run their destructors.
// shortcut: whether Windows' steam_api64 frees the message there is not known; freeing it keeps the manual dispatch
// usable (the next GetNextCallback needs it), upgrade if a Windows trace shows otherwise.
struct Held {
    HSteamPipe pipe;
    std::vector<uint64_t> objs;
    std::vector<uint8_t> mac, buf, res, resbuf;  // deliver's; call_done's
};
static void held_free(void *p) {
    Held *h = (Held *)p;
    N.MDFree(h->pipe);
    h->~Held();  // the frame is never resumed: no second destruction
}

static void deliver(CPU *c, Held &h, int id, const void *p, int n, int gs) {
    const CbType *t = cb_type(id);
    if (!t) {
        if (first_unknown(id, 0)) fprintf(stderr, "[as64mac] steam: callback %d has no SDK 1.65 struct, dropped\n", id);
        return;
    }
    std::vector<uint64_t> &objs = h.objs;  // a snapshot: a handler may (un)register
    {
        std::lock_guard<std::mutex> g(CB_LOCK);
        for (auto &e : CBS) if (e.second == id) objs.push_back(e.first);
    }
    if (objs.empty()) return;
    if (n != t->mac_size) fprintf(stderr, "[as64mac] steam: callback %d is %d bytes, SDK 1.65 says %d\n", id, n, t->mac_size);
    std::vector<uint8_t> &mac = h.mac, &buf = h.buf;
    mac.resize((size_t)t->mac_size), buf.resize((size_t)t->win_size);
    memcpy(mac.data(), p, (size_t)(n < t->mac_size ? n : t->mac_size));
    for (uint64_t o : objs) {
        if ((rd8(o + 8) & 3) != (gs ? 3 : 1)) continue;  // unregistered meanwhile, or the other side's
        t->to_win(buf.data(), mac.data());               // fresh per object: a handler may change it
        uint64_t a[2] = {o, (uint64_t)(uintptr_t)buf.data()};
        call_guest_cleanup(c, rd64(rd64(o) + 8), 2, a, held_free, &h);  // Run(void *)
    }
}
static void call_done(CPU *c, Held &h, HSteamPipe pipe, const SteamAPICallCompleted_t *done) {
    uint64_t obj = 0;
    {
        std::lock_guard<std::mutex> g(CB_LOCK);
        for (size_t i = 0; i < CRS.size(); i++)
            if (CRS[i].second == done->m_hAsyncCall) { obj = CRS[i].first, CRS.erase(CRS.begin() + (long)i); break; }
    }
    const CbType *t = cb_type(done->m_iCallback);
    if (!t) return (void)fprintf(stderr, "[as64mac] steam: call result %d has no SDK 1.65 struct, dropped\n", done->m_iCallback);
    std::vector<uint8_t> &mac = h.res, &buf = h.resbuf;
    mac.resize((size_t)(done->m_cubParam > (uint32)t->mac_size ? done->m_cubParam : (uint32)t->mac_size)), buf.resize((size_t)t->win_size);
    bool failed = false;
    if (!N.MDResult(pipe, done->m_hAsyncCall, mac.data(), (int)done->m_cubParam, done->m_iCallback, &failed)) failed = true;
    t->to_win(buf.data(), mac.data());
    if (obj) {
        uint64_t a[4] = {obj, (uint64_t)(uintptr_t)buf.data(), failed, done->m_hAsyncCall};
        call_guest_cleanup(c, rd64(rd64(obj)), 4, a, held_free, &h);  // Run(void *, bool, SteamAPICall_t)
    } else if (done->m_iCallback == UserStatsReceived_t::k_iCallback && !failed) {
        // As in mow4mac: in manual dispatch Steam reports RequestUserStats only as this call's result, while the game
        // waits for UserStatsReceived_t through its registered callback.
        deliver(c, h, done->m_iCallback, mac.data(), t->mac_size, 0);
    }
}
static void pump(CPU *c, HSteamPipe pipe, int gs) {
    N.MDRunFrame(pipe);
    CallbackMsg_t m;
    while (N.MDNext(pipe, &m)) {
        Held h{pipe};
        if (m.m_iCallback == SteamAPICallCompleted_t::k_iCallback) call_done(c, h, pipe, (const SteamAPICallCompleted_t *)m.m_pubParam);
        else deliver(c, h, m.m_iCallback, m.m_pubParam, m.m_cubParam, gs);
        N.MDFree(pipe);
    }
}

// ---- steam_api64.dll exports ----
static uint64_t CONTEXT_COUNTER = 1;  // SteamInternal_ContextInit: the accessors re-fetch after each init/shutdown

HOST(steam_api64, SteamAPI_IsSteamRunning) {
    int r = loaded() && N.IsSteamRunning();
    static int logged;
    if (!r && !logged++) fprintf(stderr, "[as64mac] steam: the Steam client isn't running: the game goes on without Steam\n");
    ret_i32(c, (uint32_t)r);
}
// SteamInternal_SteamAPI_Init(interface versions, SteamErrMsg *) -> ESteamAPIInitResult
HOST(steam_api64, SteamInternal_SteamAPI_Init) {
    if (!loaded()) {
        if (ARG(1)) snprintf((char *)ARG_PTR(1), 1024, "as64mac: no libsteam_api.dylib");
        return ret_i32(c, k_ESteamAPIInitResult_NoSteamClient);
    }
    ESteamAPIInitResult r = N.Init(ARG_STR(0), (SteamErrMsg *)ARG_PTR(1));
    fprintf(stderr, "[as64mac] steam: init %d%s%s\n", (int)r, r && ARG(1) ? ": " : "", r && ARG(1) ? ARG_STR(1) : "");
    if (r == k_ESteamAPIInitResult_OK) N.MDInit(), ON = 1, CONTEXT_COUNTER++;
    ret_i32(c, (uint32_t)r);
}
HOST(steam_api64, SteamAPI_Shutdown) {
    if (ON) N.Shutdown(), ON = 0, CONTEXT_COUNTER++;
}
HOST(steam_api64, SteamAPI_GetHSteamUser) { ret_i32(c, ON ? (uint32_t)N.GetHSteamUser() : 0); }
HOST(steam_api64, SteamGameServer_GetHSteamUser) { ret_i32(c, GS_ON ? (uint32_t)N.GSGetHSteamUser() : 0); }
static uint64_t find(CPU *c, void *(*f)(HSteamUser, const char *), uint64_t user, const char *ver, const char *who) {
    const char *cls = class_of(ver);
    if (!cls) {
        fprintf(stderr, "unimplemented import steam_api64.dll!%s(\"%s\": not an SDK 1.65 interface)\n", who, ver ? ver : "NULL");
        exit(9);
    }
    return wrap(f((HSteamUser)user, ver), cls);
}
HOST(steam_api64, SteamInternal_FindOrCreateUserInterface) {
    ret_i64(c, ON ? find(c, N.FindUser, ARG(0), ARG_STR(1), "SteamInternal_FindOrCreateUserInterface") : 0);
}
HOST(steam_api64, SteamInternal_FindOrCreateGameServerInterface) {
    ret_i64(c, GS_ON ? find(c, N.FindGS, ARG(0), ARG_STR(1), "SteamInternal_FindOrCreateGameServerInterface") : 0);
}
// SteamInternal_ContextInit({void (*init)(void *ctx); uintptr counter; void *ctx}): runs init(&ctx) once per
// init/shutdown of the API, returns &ctx (steam_api_internal.h)
HOST(steam_api64, SteamInternal_ContextInit) {
    uint64_t d = ARG(0);
    if (rd64(d + 8) != CONTEXT_COUNTER) {
        uint64_t a[1] = {d + 16};
        call_guest(c, rd64(d), 1, a);
        wr64(d + 8, CONTEXT_COUNTER);
    }
    ret_i64(c, d + 16);
}
// SteamInternal_GameServer_Init_V2(ip, game port, query port, EServerMode, version, interface versions, SteamErrMsg *)
HOST(steam_api64, SteamInternal_GameServer_Init_V2) {
    if (!loaded()) return ret_i32(c, k_ESteamAPIInitResult_NoSteamClient);
    ESteamAPIInitResult r = N.GSInit((uint32)ARG(0), (uint16)ARG(1), (uint16)ARG(2), (EServerMode)ARG(3), ARG_STR(4), ARG_STR(5),
                                     (SteamErrMsg *)ARG_PTR(6));
    fprintf(stderr, "[as64mac] steam: game server init %d (port %u, query %u, mode %d)\n", (int)r, (unsigned)(uint16)ARG(1),
            (unsigned)(uint16)ARG(2), (int)ARG(3));
    if (r == k_ESteamAPIInitResult_OK) GS_ON = 1, CONTEXT_COUNTER++;
    ret_i32(c, (uint32_t)r);
}
HOST(steam_api64, SteamGameServer_Shutdown) {
    if (GS_ON) N.GSShutdown(), GS_ON = 0, CONTEXT_COUNTER++;
}
HOST(steam_api64, SteamAPI_RunCallbacks) { if (ON) pump(c, N.GetHSteamPipe(), 0); }
HOST(steam_api64, SteamGameServer_RunCallbacks) { if (GS_ON) pump(c, N.GSGetHSteamPipe(), 1); }
HOST(steam_api64, SteamAPI_RegisterCallback) {  // (CCallbackBase *, id)
    uint64_t o = ARG(0);
    wr8(o + 8, rd8(o + 8) | 1), wr32(o + 12, (uint32_t)ARG(1));
    // TODO 74: the skip in GetNextCallback / deliver matters only for an id the game registers (101 did, 2026-11-26)
    if (!cb_type((int)ARG(1)) && first_unknown((int)ARG(1), 2))
        fprintf(stderr, "[as64mac] steam: the game registers callback %d, which has no SDK 1.65 struct: it is never delivered\n", (int)ARG(1));
    std::lock_guard<std::mutex> g(CB_LOCK);
    CBS.push_back({o, (int)ARG(1)});
}
HOST(steam_api64, SteamAPI_UnregisterCallback) {
    uint64_t o = ARG(0);
    wr8(o + 8, rd8(o + 8) & ~1);
    std::lock_guard<std::mutex> g(CB_LOCK);
    for (size_t i = CBS.size(); i--;) if (CBS[i].first == o) CBS.erase(CBS.begin() + (long)i);
}
HOST(steam_api64, SteamAPI_RegisterCallResult) {  // (CCallbackBase *, SteamAPICall_t)
    std::lock_guard<std::mutex> g(CB_LOCK);
    CRS.push_back({ARG(0), ARG(1)});
}
HOST(steam_api64, SteamAPI_UnregisterCallResult) {
    std::lock_guard<std::mutex> g(CB_LOCK);
    for (size_t i = CRS.size(); i--;) if (CRS[i].first == ARG(0) && CRS[i].second == ARG(1)) CRS.erase(CRS.begin() + (long)i);
}
// ---- AS64 1.1.0: the game runs the manual dispatch itself (eSteam.cpp pumpLoop / pumpPipe) ----
// GetNextCallback hands the guest a Windows CallbackMsg_t (m_hSteamUser @0, m_iCallback @4, m_pubParam @8,
// m_cubParam @16) whose message is converted to the Windows layout, in a buffer kept until FreeLastCallback.
// SteamAPICallCompleted_t's m_cubParam becomes the result's Windows size: the game passes it back to GetAPICallResult.
// shortcut: a callback with no SDK 1.65 struct (layout unknown) is skipped (freed, the next one taken), as the 1.0.2
// bridge dropped it; upgrade if the game turns out to handle such an id.
static std::mutex MSG_LOCK;
static std::vector<std::pair<HSteamPipe, std::vector<uint8_t>>> MSG_BUF;  // per pipe: the message the guest holds
static std::vector<uint8_t> &msg_buf(HSteamPipe pipe) {
    for (auto &e : MSG_BUF) if (e.first == pipe) return e.second;
    MSG_BUF.push_back({pipe, {}});
    return MSG_BUF.back().second;
}
HOST(steam_api64, SteamAPI_GetHSteamPipe) { ret_i32(c, ON ? (uint32_t)N.GetHSteamPipe() : 0); }
HOST(steam_api64, SteamGameServer_GetHSteamPipe) { ret_i32(c, GS_ON ? (uint32_t)N.GSGetHSteamPipe() : 0); }
HOST(steam_api64, SteamAPI_ManualDispatch_Init) { N.MDInit(); }  // already on since SteamAPI_Init (as on Windows: idempotent)
HOST(steam_api64, SteamAPI_ManualDispatch_RunFrame) { N.MDRunFrame((HSteamPipe)ARG(0)); }
HOST(steam_api64, SteamAPI_ManualDispatch_GetNextCallback) {  // (pipe, CallbackMsg_t *) -> bool
    HSteamPipe pipe = (HSteamPipe)ARG(0);
    CallbackMsg_t m;
    while (N.MDNext(pipe, &m)) {
        const CbType *t = cb_type(m.m_iCallback);
        if (!t) {
            if (first_unknown(m.m_iCallback, 1))
                fprintf(stderr, "[as64mac] steam: callback %d has no SDK 1.65 struct, skipped\n", m.m_iCallback);
            N.MDFree(pipe);
            continue;
        }
        if (m.m_cubParam != t->mac_size) fprintf(stderr, "[as64mac] steam: callback %d is %d bytes, SDK 1.65 says %d\n", m.m_iCallback, m.m_cubParam, t->mac_size);
        std::vector<uint8_t> mac((size_t)t->mac_size);
        memcpy(mac.data(), m.m_pubParam, (size_t)(m.m_cubParam < t->mac_size ? m.m_cubParam : t->mac_size));
        std::lock_guard<std::mutex> g(MSG_LOCK);
        std::vector<uint8_t> &w = msg_buf(pipe);
        w.assign((size_t)t->win_size, 0);
        t->to_win(w.data(), mac.data());
        if (m.m_iCallback == SteamAPICallCompleted_t::k_iCallback) {
            const SteamAPICallCompleted_t *d = (const SteamAPICallCompleted_t *)mac.data();
            const CbType *r = cb_type(d->m_iCallback);
            if (r) wr32((uint64_t)(uintptr_t)w.data() + 12, (uint32_t)r->win_size);  // m_cubParam @12 (both layouts)
        }
        uint64_t o = ARG(1);
        wr32(o, (uint32_t)m.m_hSteamUser), wr32(o + 4, (uint32_t)m.m_iCallback);
        wr64(o + 8, (uint64_t)(uintptr_t)w.data()), wr32(o + 16, (uint32_t)t->win_size), wr32(o + 20, 0);
        return ret_i32(c, 1);
    }
    ret_i32(c, 0);
}
HOST(steam_api64, SteamAPI_ManualDispatch_FreeLastCallback) { N.MDFree((HSteamPipe)ARG(0)); }  // (pipe)
// GetAPICallResult(pipe, call, buffer, size, expected callback id, &failed) -> bool: the result in the Windows layout
HOST(steam_api64, SteamAPI_ManualDispatch_GetAPICallResult) {
    HSteamPipe pipe = (HSteamPipe)ARG(0);
    int id = (int)ARG(4), cub = (int)ARG(3);
    uint64_t out = ARG(2), failed_p = ARG(5);
    const CbType *t = cb_type(id);
    bool failed = true, ok;
    if (!t) {  // unknown layout: Steam's bytes as they are (the game would see the same id unconverted on Windows only if equal)
        fprintf(stderr, "[as64mac] steam: call result %d has no SDK 1.65 struct, passed unconverted\n", id);
        ok = N.MDResult(pipe, (SteamAPICall_t)ARG(1), ARG_PTR(2), cub, id, &failed);
    } else {
        std::vector<uint8_t> mac((size_t)t->mac_size), w((size_t)t->win_size);
        ok = N.MDResult(pipe, (SteamAPICall_t)ARG(1), mac.data(), t->mac_size, id, &failed);
        if (ok) {
            t->to_win(w.data(), mac.data());
            memcpy(ARG_PTR(2), w.data(), (size_t)(cub < t->win_size ? cub : t->win_size));
        }
        if (cub != t->win_size) fprintf(stderr, "[as64mac] steam: call result %d asked as %d bytes, Windows layout is %d\n", id, cub, t->win_size);
    }
    (void)out;
    if (failed_p) wr8(failed_p, failed);
    ret_i32(c, ok);
}

// Steam's crash minidumps (Windows structured exceptions, uploaded by Steam) don't exist on macOS: the comment is
// logged, a dump request says so (the game's own crash log is written apart from this).
HOST(steam_api64, SteamAPI_SetMiniDumpComment) { fprintf(stderr, "[as64mac] steam minidump comment: %s\n", ARG(0) ? ARG_STR(0) : ""); }
HOST(steam_api64, SteamAPI_WriteMiniDump) {
    fprintf(stderr, "[as64mac] steam: WriteMiniDump(exception %#x, build %u): no Steam minidumps on macOS\n", (unsigned)ARG(0), (unsigned)ARG(2));
}

// for runtime/steam_test.c
extern "C" int steam_bridge_counts(int *ifaces, int *callbacks) {
    *ifaces = (int)class_slots().size(), *callbacks = (int)cb_types().size();
    return (int)(sizeof IFACES / sizeof *IFACES);
}
