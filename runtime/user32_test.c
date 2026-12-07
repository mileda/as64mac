// Self-test for runtime/user32.c: a hidden SDL window with a host window procedure (reached through its thunk, as a
// lifted one is), the message queue, a SendMessageW from another thread, timers, key maps, raw input records.
//   clang -O1 -w -ffp-contract=off -Iruntime -I/opt/homebrew/include/SDL2 -D_THREAD_SAFE runtime/rt.c runtime/proc.c \
//       runtime/hle.c runtime/kernel32*.c runtime/user32.c -x objective-c runtime/gdi32.m -x none runtime/user32_test.c \
//       -L/opt/homebrew/lib -lSDL2 -framework Cocoa -framework CoreGraphics -framework CoreFoundation -framework CoreText \
//       -framework ImageIO -liconv -licucore -framework CoreFoundation -o build/user32_test && build/user32_test
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <pthread.h>
#include <SDL.h>

#include "host.h"
#include "proc.h"
#include "user32.h"

const FnEntry FN_TABLE[] = {{0, 0}};
const int FN_COUNT = 0;

static CPU C;
static int fails;
#define CHECK(name, got, want)                                                                                         \
    do {                                                                                                               \
        uint64_t g_ = (uint64_t)(got), w_ = (uint64_t)(want);                                                          \
        if (g_ != w_) printf("FAIL %-52s got %#llx want %#llx\n", name, (unsigned long long)g_, (unsigned long long)w_); \
        else printf("ok   %s\n", name);                                                                                \
        fails += g_ != w_;                                                                                             \
    } while (0)
static uint64_t call(CPU *c, const char *dll, const char *fn, int n, const uint64_t *a) { return call_guest(c, rt_thunk(dll, fn), n, a); }
#define N(...) sizeof((uint64_t[]){__VA_ARGS__}) / 8, (uint64_t[]){__VA_ARGS__}
#define U(fn, ...) call(&C, "user32.dll", #fn, N(__VA_ARGS__))
#define UC(c, fn, ...) call(c, "user32.dll", #fn, N(__VA_ARGS__))
#define K(fn, ...) call(&C, "kernel32.dll", #fn, N(__VA_ARGS__))
#define P64(p) ((uint64_t)(uintptr_t)(p))

static volatile uint32_t SEEN[16], NSEEN;
static volatile uint64_t CREATE_PARAM, SENT_TID, SENT_WP;
HOST(test, wndproc) {  // LRESULT (hwnd, msg, wp, lp)
    uint32_t m = (uint32_t)ARG(1);
    if (NSEEN < 16) SEEN[NSEEN++] = m;
    if (m == 1) CREATE_PARAM = rd64(ARG(3));                                        // WM_CREATE: lpCreateParams
    if (m == 0x400) { SENT_TID = K(GetCurrentThreadId, 0); SENT_WP = ARG(2); return ret_i64(c, 0x1234567890ull); }
    ret_i64(c, m == 0x81);
}
static uint64_t HWND;
static volatile uint64_t SEND_RESULT;
HOST(test, sender) {  // a thread: SendMessageW to the main thread's window, then a post so GetMessageW returns
    SEND_RESULT = UC(c, SendMessageW, HWND, 0x400, 77, 0);
    UC(c, PostMessageW, HWND, 0x401, 0, 0);
    ret_i32(c, 0);
}
static void *open_clip_elsewhere(void *arg) {  // another guest thread: OpenClipboard, and CloseClipboard if it got it
    static CPU T;
    rt_thread_init(&T);
    uint64_t ok = UC(&T, OpenClipboard, 0);
    if (ok) UC(&T, CloseClipboard, 0);
    *(uint64_t *)arg = ok;
    return NULL;
}
static uint64_t clip_elsewhere(void) {
    uint64_t ok = 9;
    pthread_t t;
    pthread_create(&t, NULL, open_clip_elsewhere, &ok);
    pthread_join(t, NULL);
    return ok;
}
static void push_sdl(SDL_Event e) { SDL_PushEvent(&e); }
static void until(uint32_t m) {  // GetMessageW until message m (its pump translates the pushed SDL events first)
    uint8_t msg[48];
    do U(GetMessageW, P64(msg), 0, 0, 0); while (rd32(P64(msg) + 8) != m);
}
static void flush_sdl(uint32_t wid) {  // the events pushed so far, then an expose: the WM_PAINT after them
    SDL_Event e = {0};
    e.type = SDL_WINDOWEVENT, e.window.windowID = wid, e.window.event = SDL_WINDOWEVENT_EXPOSED;
    push_sdl(e);
    until(0x0F);
}
static int seen(uint32_t m) { for (uint32_t i = 0; i < NSEEN; i++) if (SEEN[i] == m) return 1; return 0; }

int main(void) {
    rt_init();
    rt_thread_init(&C);
    uint8_t msg[48];

    // WNDCLASSW: style @0, proc @8, className @64
    uint8_t wc[72] = {0};
    uint64_t proc = rt_thunk("test.dll", "wndproc");
    memcpy(wc + 8, &proc, 8);
    uint64_t cn = P64(u"TestClass");
    memcpy(wc + 64, &cn, 8);
    CHECK("RegisterClassW -> atom", U(RegisterClassW, P64(wc)) >= 0xC000, 1);
    HWND = U(CreateWindowExW, 0, P64(u"TestClass"), P64(u"t"), 0, 0, 0, 320, 200, 0, 0, 0, 0xABCDEF);
    CHECK("CreateWindowExW -> hwnd", HWND != 0, 1);
    CHECK("  WM_NCCREATE, WM_CREATE, WM_SIZE sent in order", NSEEN >= 3 && SEEN[0] == 0x81 && SEEN[1] == 1 && SEEN[2] == 5, 1);
    CHECK("  CREATESTRUCTW lpCreateParams", CREATE_PARAM, 0xABCDEF);
    uint8_t r[16];
    CHECK("GetClientRect = 320x200", U(GetClientRect, HWND, P64(r)) && rd32(P64(r) + 8) == 320 && rd32(P64(r) + 12) == 200, 1);
    CHECK("SetWindowLongW(GWL_USERDATA) -> old 0", U(SetWindowLongW, HWND, (uint64_t)-21, 55), 0);
    CHECK("GetWindowLongW(GWL_USERDATA)", (uint32_t)U(GetWindowLongW, HWND, (uint64_t)-21), 55);
    CHECK("IsWindow", U(IsWindow, HWND), 1);

    // posts come back in order, MSG laid out for x64
    U(PostMessageW, HWND, 0x405, 0x1111222233334444ull, 0x5555666677778888ull);
    U(PostMessageW, HWND, 0x406, 0, 0);
    U(GetMessageW, P64(msg), 0, 0, 0);
    CHECK("GetMessageW: first post, hwnd @0", rd64(P64(msg)), HWND);
    CHECK("  message @8", rd32(P64(msg) + 8), 0x405);
    CHECK("  64-bit wParam @16, lParam @24", rd64(P64(msg) + 16) == 0x1111222233334444ull && rd64(P64(msg) + 24) == 0x5555666677778888ull, 1);
    U(GetMessageW, P64(msg), 0, 0, 0);
    CHECK("  then the second", rd32(P64(msg) + 8), 0x406);
    NSEEN = 0;
    U(DispatchMessageW, P64(msg));
    CHECK("DispatchMessageW calls the window procedure", NSEEN == 1 && SEEN[0] == 0x406, 1);

    // SendMessageW from another thread runs on this one, inside GetMessageW
    uint32_t tid;
    uint64_t th = K(CreateThread, 0, 0, rt_thunk("test.dll", "sender"), 0, 0, P64(&tid));
    U(GetMessageW, P64(msg), 0, 0, 0);
    CHECK("cross-thread SendMessageW: ran on the window's thread", SENT_TID, K(GetCurrentThreadId, 0));
    CHECK("  with its wParam", SENT_WP, 77);
    K(WaitForSingleObject, th, 0xffffffffu);
    CHECK("  sender got the 64-bit result", SEND_RESULT, 0x1234567890ull);
    CHECK("  then its post", rd32(P64(msg) + 8), 0x401);
    K(CloseHandle, th);

    // a window timer: WM_TIMER with its id
    CHECK("SetTimer -> id", U(SetTimer, HWND, 9, 20, 0), 9);
    do U(GetMessageW, P64(msg), 0, 0, 0); while (rd32(P64(msg) + 8) != 0x113);
    CHECK("  WM_TIMER, wParam = id", rd64(P64(msg) + 16), 9);
    CHECK("KillTimer", U(KillTimer, HWND, 9), 1);
    CHECK("KillTimer again fails", U(KillTimer, HWND, 9), 0);

    // TODO 64: full tables fail as Windows does (NULL / FALSE and a last error), not silently
    {
        int made = 0;
        for (int i = 0; i < 256; i++) made += U(SetTimer, HWND, 1000 + i, 100000, 0) == 1000u + i;
        CHECK("256 timers", made, 256);
        CHECK("  the 257th: 0", U(SetTimer, HWND, 2000, 100000, 0), 0);
        CHECK("  ERROR_NOT_ENOUGH_MEMORY", (uint32_t)K(GetLastError), 8);
        for (int i = 0; i < 256; i++) U(KillTimer, HWND, 1000 + i);
        int posted = 0;
        for (int i = 0; i < 9999; i++) posted += (uint32_t)U(PostMessageW, HWND, 0x420, i, 0) == 1;
        CHECK("9999 posted messages queue", posted, 9999);
        CHECK("  the 10000th: FALSE", (uint32_t)U(PostMessageW, HWND, 0x420, 0, 0), 0);
        CHECK("  ERROR_NOT_ENOUGH_QUOTA", (uint32_t)K(GetLastError), 1816);
        int got = 0, order = 1;
        while (got < 9999 && U(GetMessageW, P64(msg), 0, 0, 0))
            if (rd32(P64(msg) + 8) == 0x420) order &= rd64(P64(msg) + 16) == (uint64_t)got++;
        CHECK("  all 9999 come back in order", got == 9999 && order, 1);
    }

    U(PostQuitMessage, 3);
    CHECK("PostQuitMessage: GetMessageW returns 0", U(GetMessageW, P64(msg), 0, 0, 0), 0);
    CHECK("  WM_QUIT, exit code", rd32(P64(msg) + 8) == 0x12 && rd64(P64(msg) + 16) == 3, 1);

    // key maps (US layout; the machine's own may be another)
    CHECK("user32_layout_load(US)", user32_layout_load("com.apple.keylayout.US"), 1);
    CHECK("MapVirtualKeyW('A', VK_TO_VSC)", U(MapVirtualKeyW, 'A', 0), 0x1E);
    CHECK("MapVirtualKeyW(0x1E, VSC_TO_VK)", U(MapVirtualKeyW, 0x1E, 1), 'A');
    CHECK("MapVirtualKeyW(0x36, VSC_TO_VK_EX) = VK_RSHIFT", U(MapVirtualKeyW, 0x36, 3), 0xA1);
    CHECK("MapVirtualKeyW(0x45, VSC_TO_VK) = NumLock", U(MapVirtualKeyW, 0x45, 1), 0x90);
    CHECK("MapVirtualKeyExW = MapVirtualKeyW", U(MapVirtualKeyExW, 0x1B, 0, 0x04090409), 1);
    CHECK("MapVirtualKeyW(VK_OEM_NEC_EQUAL, VK_TO_VSC) = keypad =", U(MapVirtualKeyW, 0x92, 0), 0x59);
    CHECK("MapVirtualKeyW(0x56, VSC_TO_VK) = VK_OEM_102", U(MapVirtualKeyW, 0x56, 1), 0xE2);
    CHECK("MapVirtualKeyW(0x0C, VSC_TO_VK) = VK_OEM_MINUS", U(MapVirtualKeyW, 0x0C, 1), 0xBD);
    CHECK("MapVirtualKeyW(0x35, VSC_TO_VK) = VK_OEM_2", U(MapVirtualKeyW, 0x35, 1), 0xBF);
    CHECK("MapVirtualKeyW(0x37, VSC_TO_VK) = VK_MULTIPLY", U(MapVirtualKeyW, 0x37, 1), 0x6A);
    char name[9];
    U(GetKeyboardLayoutNameA, P64(name));
    CHECK("GetKeyboardLayoutNameA", strcmp(name, "00000409"), 0);

    // other layouts (docs/TODO.md 39): VKs follow the layout as Windows' do; scan codes stay where the key sits
    static const struct { const char *id, *klid; int checks[6][2]; } LAYOUTS[] = {
        {"French", "0000040C", {{0x10, 'A'}, {0x1E, 'Q'}, {0x2C, 'W'}, {0x27, 'M'}, {0x32, 0xBC}, {0x02, '1'}}},
        {"German", "00000407", {{0x15, 'Z'}, {0x2C, 'Y'}, {0x35, 0xBD}, {0x1B, 0xBB}, {0x33, 0xBC}, {0x10, 'Q'}}},
        {"Turkish-QWERTY-PC", "0000041F", {{0x17, 'I'}, {0x28, 0xDE}, {0x27, 0xBA}, {0x10, 'Q'}, {0x2B, 0xBC}, {0x35, 0xBE}}},
        {"Turkish", "0001041F", {{0x10, 'F'}, {0x11, 'G'}, {0x13, 'I'}, {0x1E, 'U'}, {0x02, '1'}, {0x2C, 'J'}}},
        {"Dvorak", "00010409", {{0x10, 0xDE}, {0x2C, 0xBA}, {0x13, 'P'}, {0x1F, 'O'}, {0x0C, 0xDB}, {0x35, 'Z'}}},
        {"Russian", "00000419", {{0x10, 'Q'}, {0x1E, 'A'}, {0x2C, 'Z'}, {0x27, 0xBA}, {0x02, '1'}, {0x32, 'M'}}},
    };
    for (unsigned l = 0; l < sizeof LAYOUTS / sizeof *LAYOUTS; l++) {
        char id[96], what[96];
        snprintf(id, sizeof id, "com.apple.keylayout.%s", LAYOUTS[l].id);
        snprintf(what, sizeof what, "%s: loaded", LAYOUTS[l].id);
        CHECK(what, user32_layout_load(id), 1);
        U(GetKeyboardLayoutNameA, P64(name));
        snprintf(what, sizeof what, "%s: GetKeyboardLayoutNameA %s (got %s)", LAYOUTS[l].id, LAYOUTS[l].klid, name);
        CHECK(what, strcmp(name, LAYOUTS[l].klid), 0);
        for (int k = 0; k < 6; k++) {
            int sc = LAYOUTS[l].checks[k][0], vk = LAYOUTS[l].checks[k][1];
            if (!sc) continue;
            snprintf(what, sizeof what, "%s: scan %#x -> VK %#x, back", LAYOUTS[l].id, sc, vk);
            CHECK(what, U(MapVirtualKeyW, sc, 1) == (uint64_t)vk && U(MapVirtualKeyW, vk, 0) == (uint64_t)sc, 1);
        }
        int seen[256] = {0}, dup = 0;
        for (int sc = 1; sc <= 0x58; sc++) { int v = (int)U(MapVirtualKeyW, sc, 1); if (v && v != 0x10 && v != 0x11 && v != 0x12 && seen[v]++) dup++, printf("     VK %#x again at scan %#x\n", v, sc); }
        snprintf(what, sizeof what, "%s: no VK on two keys", LAYOUTS[l].id);
        CHECK(what, dup, 0);
    }
    CHECK("user32_layout_load(US) again", user32_layout_load("com.apple.keylayout.US"), 1);

    // raw input: register, then a record's header and size as GetRawInputData gives them
    uint8_t rid[16] = {1, 0, 2, 0};  // usage page 1, usage 2 (mouse)
    CHECK("RegisterRawInputDevices(mouse)", U(RegisterRawInputDevices, P64(rid), 1, 16), 1);
    CHECK("  wrong cbSize fails", U(RegisterRawInputDevices, P64(rid), 1, 12), 0);

    // misc
    CHECK("GetDoubleClickTime", U(GetDoubleClickTime, 0), 500);
    uint8_t rc[16];
    U(SetRect, P64(rc), 10, 20, 30, 40);
    CHECK("PtInRect inside", U(PtInRect, P64(rc), (uint64_t)25 << 32 | 15), 1);
    CHECK("PtInRect at right edge: outside", U(PtInRect, P64(rc), (uint64_t)25 << 32 | 30), 0);
    CHECK("IsCharAlphaNumericW('7')", U(IsCharAlphaNumericW, '7'), 1);
    CHECK("IsCharAlphaW('7')", U(IsCharAlphaW, '7'), 0);
    CHECK("GetSystemMetrics(SM_CXSCREEN) > 0", (int32_t)U(GetSystemMetrics, 0) > 0, 1);
    uint8_t mi[40] = {40};
    CHECK("GetMonitorInfoW(MonitorFromWindow)", U(GetMonitorInfoW, U(MonitorFromWindow, HWND, 2), P64(mi)) && rd32(P64(mi) + 36) == 1, 1);
    CHECK("GetDpiForWindow = 96 x scale", U(GetDpiForWindow, HWND) % 96 == 0 && U(GetDpiForWindow, HWND) >= 96, 1);
    uint32_t counts[2] = {(uint32_t)U(ShowCursor, 0), (uint32_t)U(ShowCursor, 1)};
    CHECK("ShowCursor counts -1, 0", counts[0] == 0xffffffffu && counts[1] == 0, 1);

    // TODO 15 / 15a / 16 (2026-11-25): IsCharAlphaW's Unicode tables, GetAsyncKeyState bit 0, SetCursor(NULL),
    // FlashWindowEx, one clipboard owner, the minimized flag d3d11.m's Present reads
    CHECK("IsCharAlphaW: e-acute and alpha yes, multiplication sign no", U(IsCharAlphaW, 0xE9) && U(IsCharAlphaW, 0x3B1) && !U(IsCharAlphaW, 0xD7), 1);
    CHECK("IsCharAlphaNumericW: Arabic-Indic 3 yes, '-' no", U(IsCharAlphaNumericW, 0x663) && !U(IsCharAlphaNumericW, '-'), 1);
    alarm(20);  // a lost event would block GetMessageW
    uint32_t wid = 0;
    for (uint32_t i = 1; i < 64 && !wid; i++) if (SDL_GetWindowFromID(i)) wid = i;
    SDL_Event e = {0};
    e.type = SDL_KEYDOWN, e.key.windowID = wid, e.key.keysym.scancode = SDL_SCANCODE_A, e.key.state = SDL_PRESSED;
    push_sdl(e);
    e.type = SDL_KEYUP, e.key.state = SDL_RELEASED;
    push_sdl(e);
    flush_sdl(wid);
    uint32_t ks[2] = {(uint32_t)U(GetAsyncKeyState, 'A'), (uint32_t)U(GetAsyncKeyState, 'A')};
    CHECK("GetAsyncKeyState: A pressed and released: bit 0 once, then 0", ks[0] == 1 && ks[1] == 0, 1);
    e.type = SDL_KEYDOWN, e.key.state = SDL_PRESSED;
    push_sdl(e);
    flush_sdl(wid);
    ks[0] = (uint32_t)U(GetAsyncKeyState, 'A'), ks[1] = (uint32_t)U(GetAsyncKeyState, 'A');
    CHECK("  held down: 0x8001, then 0x8000", ks[0] == 0x8001 && ks[1] == 0x8000, 1);
    e.type = SDL_KEYUP, e.key.state = SDL_RELEASED;
    push_sdl(e);
    U(SetCursor, 0);
    flush_sdl(wid);
    CHECK("SetCursor(NULL) hides the cursor", SDL_ShowCursor(SDL_QUERY), SDL_DISABLE);
    CHECK("  SetCursor(arrow) -> previous NULL", U(SetCursor, 0x30001), 0);
    flush_sdl(wid);
    CHECK("  shows it again", SDL_ShowCursor(SDL_QUERY), SDL_ENABLE);
    uint8_t fi[32] = {32};
    memcpy(fi + 8, &HWND, 8);
    CHECK("FlashWindowEx(FLASHW_STOP) on an unfocused window -> 0", U(FlashWindowEx, P64(fi)), 0);
    CHECK("OpenClipboard", U(OpenClipboard, HWND), 1);
    CHECK("  another thread can't open it meanwhile", clip_elsewhere(), 0);
    CHECK("  CloseClipboard", U(CloseClipboard, 0), 1);
    CHECK("  then it can", clip_elsewhere(), 1);
    CHECK("CloseClipboard when not open fails", U(CloseClipboard, 0), 0);
    user32_metal_layer(HWND);  // makes it a swap chain's window
    e = (SDL_Event){0};
    e.type = SDL_WINDOWEVENT, e.window.windowID = wid, e.window.event = SDL_WINDOWEVENT_MINIMIZED;
    push_sdl(e);
    flush_sdl(wid);
    CHECK("minimized: USER32_MINIMIZED", USER32_MINIMIZED, 1);
    e.window.event = SDL_WINDOWEVENT_RESTORED;
    push_sdl(e);
    flush_sdl(wid);
    CHECK("  restored: 0", USER32_MINIMIZED, 0);
    // WindowFromPoint hit-tests the visible windows, focus or not (teftiş: AS64's cursor comes back only while it names
    // the game's window). SWP_NOSIZE|NOMOVE|NOZORDER|NOACTIVATE + SHOWWINDOW / HIDEWINDOW: no messages
    uint32_t pt[2] = {5, 5};
    U(ClientToScreen, HWND, P64(pt));
    uint64_t in = (uint64_t)pt[1] << 32 | pt[0], out = (uint64_t)(uint32_t)-30000 << 32 | (uint32_t)-30000;
    CHECK("WindowFromPoint over the hidden window: 0", U(WindowFromPoint, in), 0);
    U(SetWindowPos, HWND, 0, 0, 0, 0, 0, 0x57);
    CHECK("  shown: the window", U(WindowFromPoint, in), HWND);
    CHECK("  a point outside every window: 0 (was the focus window)", U(WindowFromPoint, out), 0);
    U(SetWindowPos, HWND, 0, 0, 0, 0, 0, 0x97);
    alarm(0);

    NSEEN = 0;
    CHECK("DestroyWindow", U(DestroyWindow, HWND), 1);
    CHECK("  WM_DESTROY, WM_NCDESTROY", NSEEN == 2 && SEEN[0] == 2 && SEEN[1] == 0x82, 1);
    CHECK("  IsWindow now 0", U(IsWindow, HWND), 0);

    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails != 0;
}
