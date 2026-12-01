// USER32 for mowas_2.exe on host SDL2. Windows are SDL windows (Metal-capable, hidden until ShowWindow);
// HWNDs are small guest values. Coordinates the guest sees are backing pixels (Retina: 2x points), so the
// game renders at native resolution; SDL sizes and mouse positions are converted with user32_scale().
// The message queue is host-side: GetMessageW pumps SDL events (main thread) into WM_* messages, timers
// add WM_TIMER, and DispatchMessageW/SendMessageW call the guest window procedure (a SendMessageW from another thread
// waits until the window's thread runs it in GetMessageW/PeekMessageW or in a SendMessageW of its own).
#define SDL_MAIN_HANDLED
#include <SDL.h>
#include <CoreGraphics/CoreGraphics.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <spawn.h>
#include <unistd.h>

#include "heap.h"
#include "hle.h"
#include "host.h"
#include "proc.h"
#include "sdl2_user32.h"

enum {
    WM_NULL = 0, WM_CREATE = 1, WM_DESTROY = 2, WM_MOVE = 3, WM_SIZE = 5, WM_ACTIVATE = 6, WM_SETFOCUS = 7,
    WM_KILLFOCUS = 8, WM_PAINT = 0xF, WM_CLOSE = 0x10, WM_QUIT = 0x12, WM_ERASEBKGND = 0x14, WM_SHOWWINDOW = 0x18,
    WM_ACTIVATEAPP = 0x1C, WM_SETCURSOR = 0x20, WM_GETMINMAXINFO = 0x24, WM_NCCREATE = 0x81, WM_NCDESTROY = 0x82,
    WM_KEYDOWN = 0x100, WM_KEYUP = 0x101, WM_CHAR = 0x102, WM_SYSKEYDOWN = 0x104, WM_SYSKEYUP = 0x105,
    WM_TIMER = 0x113, WM_MOUSEMOVE = 0x200, WM_LBUTTONDOWN = 0x201, WM_LBUTTONUP = 0x202, WM_LBUTTONDBLCLK = 0x203,
    WM_RBUTTONDOWN = 0x204, WM_RBUTTONUP = 0x205, WM_MBUTTONDOWN = 0x207, WM_MBUTTONUP = 0x208, WM_MOUSEWHEEL = 0x20A,
    WM_XBUTTONDOWN = 0x20B, WM_XBUTTONUP = 0x20C, WM_HOTKEY = 0x312,
};
enum { GWL_WNDPROC = -4, GWL_HINSTANCE = -6, GWL_ID = -12, GWL_STYLE = -16, GWL_EXSTYLE = -20, GWL_USERDATA = -21 };
enum { WS_VISIBLE = 0x10000000, WS_MINIMIZE = 0x20000000 };

static void set_error(CPU *c, uint32_t e) { wr32(c->fs_base + TEB_LAST_ERROR, e); }

// ---- main thread: Cocoa windows exist only there. Other guest threads (the game's splash thread) hand their SDL
// window calls to it and wait; the main thread runs them whenever it pumps events (GetMessageW/PeekMessageW).
static pthread_t MAIN_THREAD;
__attribute__((constructor)) static void record_main(void) { MAIN_THREAD = pthread_self(); }
static int is_main(void) { return pthread_equal(pthread_self(), MAIN_THREAD); }
typedef struct Job { void (^b)(void); int done; struct Job *next; } Job;
static Job *JOBS;
static pthread_mutex_t JLOCK = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t JCV = PTHREAD_COND_INITIALIZER;
static void on_main(void (^b)(void)) {
    if (is_main()) { b(); return; }
    Job j = {b, 0, NULL};
    pthread_mutex_lock(&JLOCK);
    j.next = JOBS, JOBS = &j;
    while (!j.done) pthread_cond_wait(&JCV, &JLOCK);
    pthread_mutex_unlock(&JLOCK);
}
static void run_jobs(void) {  // main thread only
    pthread_mutex_lock(&JLOCK);
    while (JOBS) {
        Job *j = JOBS;
        JOBS = j->next;
        pthread_mutex_unlock(&JLOCK);
        j->b();
        pthread_mutex_lock(&JLOCK);
        j->done = 1;
        pthread_cond_broadcast(&JCV);
    }
    pthread_mutex_unlock(&JLOCK);
}
#define MAIN(call) on_main(^{ call; })
static int cur_slot(CPU *c) { return THREAD_SLOT(rd32(c->fs_base + TEB_TID)); }

// ---- display ---------------------------------------------------------------------------------------------
static double SCALE;
double user32_scale(void) {
    if (!SCALE) {
        CGDirectDisplayID d = CGMainDisplayID();
        CGDisplayModeRef m = CGDisplayCopyDisplayMode(d);
        SCALE = m && CGDisplayModeGetWidth(m) ? (double)CGDisplayModeGetPixelWidth(m) / CGDisplayModeGetWidth(m) : 1.0;
        if (m) CGDisplayModeRelease(m);
        if (SCALE < 1) SCALE = 1;
    }
    return SCALE;
}
static void screen_px(uint32_t *w, uint32_t *h) {
    CGDirectDisplayID d = CGMainDisplayID();
    CGDisplayModeRef m = CGDisplayCopyDisplayMode(d);
    *w = m ? (uint32_t)CGDisplayModeGetPixelWidth(m) : 1920;
    *h = m ? (uint32_t)CGDisplayModeGetPixelHeight(m) : 1080;
    if (m) CGDisplayModeRelease(m);
}
static double up_s(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) * 1e-9; }  // = CACurrentMediaTime (d3d11.m stall lines)
static int px2pt(int v) { return (int)(v / user32_scale() + 0.5); }
static int pt2px(int v) { return (int)(v * user32_scale() + 0.5); }

// MOW4MAC_INPUT_SCRIPT (a scripted test run): windows are shown without raising or activating them; the game still
// gets its synthetic WM_ACTIVATE (ShowWindow), which is all it needs.
static int SCRIPTED;
volatile int USER32_MINIMIZED;  // the game window is minimized (d3d11.m Present skips the drawable then)
__attribute__((constructor)) static void record_scripted(void) { SCRIPTED = getenv("MOW4MAC_INPUT_SCRIPT") != NULL; }
static int GRAB_WANT;  // the game asked ClipCursor to confine the mouse
static void sdl_init(void) {
    static int done;
    if (done) return;
    done = 1;
    SDL_SetMainReady();
    SDL_SetHint(SDL_HINT_VIDEO_HIGHDPI_DISABLED, "0");
    SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1");
    SDL_SetHint(SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES, "0");  // FULLSCREEN_DESKTOP = a borderless window over the menu bar, set at once
    if (SDL_InitSubSystem(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) fprintf(stderr, "[mow4mac] SDL_Init: %s\n", SDL_GetError());
}

// ---- window classes and windows ------------------------------------------------------------------------------
typedef struct { char name[128]; uint32_t proc, style, icon, cursor; } Class;
static Class CLASSES[64];
static int NCLASSES;
typedef struct {
    int used;
    SDL_Window *sdl;
    uint32_t proc, style, exstyle, userdata, id, cls_style;
    int x, y, w, h;      // guest pixels (client area == window: no frame)
    int visible;
    int fullscreen;  // a fullscreen swap chain's window: covers the display at any client size (stretched by the layer)
    int kept_full;   // the game left fullscreen while another app had the focus: the macOS window was left fullscreen
                     // (changing it then gave the focus back and the game and macOS played focus ping-pong, 2026-11-18)
    int iconic;      // minimized for the game only (ShowWindow minimize without the focus): the macOS window stays
    int owner;       // thread slot whose message queue gets this window's messages
} Win;
enum { HWND_LO = 0x00010010, MAX_WIN = 64 };
static Win WINS[MAX_WIN];
static Win *win(uint32_t h) {
    if (h < HWND_LO || (h - HWND_LO) % 4 || (h - HWND_LO) / 4 >= MAX_WIN) return NULL;
    Win *w = &WINS[(h - HWND_LO) / 4];
    return w->used ? w : NULL;
}
static uint32_t hwnd_of_sdl(uint32_t sdl_id) {
    for (int i = 0; i < MAX_WIN; i++)
        if (WINS[i].used && WINS[i].sdl && SDL_GetWindowID(WINS[i].sdl) == sdl_id) return HWND_LO + 4 * i;
    return 0;
}
struct SDL_Window *user32_sdl_window(uint32_t h) { Win *w = win(h); return w ? w->sdl : NULL; }
void *user32_metal_layer(uint32_t h) {  // a new SDL Metal view on the window (main thread), its CAMetalLayer
    Win *w = win(h);
    __block void *layer = NULL;
    if (w) MAIN(SDL_MetalView v = SDL_Metal_CreateView(w->sdl); layer = v ? SDL_Metal_GetLayer(v) : NULL);
    return layer;
}

static uint32_t wndproc_call(CPU *c, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    Win *w = win(hwnd);
    if (!w || !w->proc) return 0;
    uint32_t args[4] = {hwnd, msg, wp, lp};
    return call_guest(c, w->proc, 4, args);
}
static uint32_t send_msg(CPU *c, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp);  // message queue section
static void post(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp);
static uint32_t FOCUS;
static struct { uint32_t hwnd, id, mods, vk; } HOTKEYS[16];  // RegisterHotKey
static int NHOTKEYS;

static void wstr(uint32_t ws, char *out, size_t n) {  // a class or window name: a string, or an atom (< 0x10000)
    if (!ws) { out[0] = 0; return; }
    if (ws < 0x10000) { snprintf(out, n, "#%u", ws); return; }
    if (!utf16_to_utf8(ws, out, n)) out[0] = 0;
}

// RegisterClassW(WNDCLASSW *): style, lpfnWndProc, cbClsExtra, cbWndExtra, hInstance, hIcon, hCursor, hbrBackground, lpszMenuName, lpszClassName
HOST_STDCALL(user32, RegisterClassW, 4) {
    uint32_t wc = ARG(0);
    if (NCLASSES == 64) return ret_i32(c, 0);
    Class *k = &CLASSES[NCLASSES];
    wstr(rd32(wc + 36), k->name, sizeof k->name);
    k->style = rd32(wc), k->proc = rd32(wc + 4), k->icon = rd32(wc + 20), k->cursor = rd32(wc + 24);
    ret_i32(c, 0xC000 + NCLASSES++);  // an atom
}

// CreateWindowExW(exstyle, class, title, style, x, y, w, h, parent, menu, instance, param)
HOST_STDCALL(user32, CreateWindowExW, 48) {
    char cls[128], title[256];
    wstr(ARG(1), cls, sizeof cls);
    wstr(ARG(2), title, sizeof title);
    Class *k = NULL;
    for (int i = 0; i < NCLASSES && !k; i++)
        if (!strcasecmp(CLASSES[i].name, cls) || (ARG(1) < 0x10000 && ARG(1) == 0xC000u + i)) k = &CLASSES[i];
    int slot = -1;
    for (int i = 0; i < MAX_WIN && slot < 0; i++) if (!WINS[i].used) slot = i;
    if (!k || slot < 0) { fprintf(stderr, "[mow4mac] CreateWindowExW: no class %s\n", cls); set_error(c, 1407); return ret_i32(c, 0); }
    MAIN(sdl_init());
    uint32_t sw, sh;
    screen_px(&sw, &sh);
    int x = (int)ARG(4), y = (int)ARG(5), w = (int)ARG(6), h = (int)ARG(7);
    if (x == (int)0x80000000) x = 0, y = 0;  // CW_USEDEFAULT
    if (w == (int)0x80000000 || w <= 0) w = 1280, h = 720;
    Win *wn = &WINS[slot];
    memset(wn, 0, sizeof *wn);
    wn->used = 1, wn->proc = k->proc, wn->style = ARG(3), wn->exstyle = ARG(0), wn->cls_style = k->style;
    wn->x = x, wn->y = y, wn->w = w, wn->h = h;
    wn->owner = cur_slot(c);
    const char *tp = title;
    int px = x == 0 && y == 0 ? SDL_WINDOWPOS_CENTERED : px2pt(x), py = x == 0 && y == 0 ? SDL_WINDOWPOS_CENTERED : px2pt(y);
    int pw = px2pt(w), ph = px2pt(h);
    uint32_t flags = SDL_WINDOW_HIDDEN | SDL_WINDOW_ALLOW_HIGHDPI | SDL_WINDOW_METAL | ((ARG(3) & 0x00C00000) ? 0 : SDL_WINDOW_BORDERLESS);
    __block SDL_Window *made = NULL;
    MAIN(made = SDL_CreateWindow(tp, px, py, pw, ph, flags));
    wn->sdl = made;
    if (!wn->sdl) { fprintf(stderr, "[mow4mac] SDL_CreateWindow: %s\n", SDL_GetError()); wn->used = 0; return ret_i32(c, 0); }
    uint32_t hwnd = HWND_LO + 4 * slot;
    fprintf(stderr, "[mow4mac] window %#x \"%s\" class %s %dx%d style %#x\n", hwnd, title, cls, w, h, ARG(3));
    // CREATESTRUCTW: param, instance, menu, parent, cy, cx, y, x, style, name, class, exstyle
    uint32_t cs = heap_calloc(1, 48);
    wr32(cs, ARG(11)), wr32(cs + 4, ARG(10)), wr32(cs + 8, ARG(9)), wr32(cs + 12, ARG(8));
    wr32(cs + 16, h), wr32(cs + 20, w), wr32(cs + 24, y), wr32(cs + 28, x), wr32(cs + 32, ARG(3)), wr32(cs + 36, ARG(2)),
    wr32(cs + 40, ARG(1)), wr32(cs + 44, ARG(0));
    wndproc_call(c, hwnd, WM_NCCREATE, 0, cs);
    if ((int32_t)wndproc_call(c, hwnd, WM_CREATE, 0, cs) == -1) { MAIN(SDL_DestroyWindow(wn->sdl)); wn->used = 0; return ret_i32(c, 0); }
    wndproc_call(c, hwnd, WM_SIZE, 0, (uint32_t)(h << 16 | (w & 0xffff)));
    if (ARG(3) & WS_VISIBLE) { MAIN(SDL_ShowWindow(wn->sdl)); wn->visible = 1; }
    ret_i32(c, hwnd);
}
HOST_STDCALL(user32, DestroyWindow, 4) {
    Win *w = win(ARG(0));
    if (!w) return ret_i32(c, 0);
    wndproc_call(c, ARG(0), WM_DESTROY, 0, 0);
    wndproc_call(c, ARG(0), WM_NCDESTROY, 0, 0);
    MAIN(SDL_DestroyWindow(w->sdl));
    w->used = 0;
    ret_i32(c, 1);
}
HOST_STDCALL(user32, ShowWindow, 8) {  // (hwnd, SW_*): SW_HIDE 0, SW_MINIMIZE 6, SW_MAXIMIZE 3
    Win *w = win(ARG(0));
    if (!w) return ret_i32(c, 0);
    fprintf(stderr, "[mow4mac] up %.2f ShowWindow(%#x, %u) from slot %d\n", up_s(), ARG(0), ARG(1), cur_slot(c));
    int was = w->visible;
    if (ARG(1) == 0) MAIN(SDL_HideWindow(w->sdl)), w->visible = 0;
    else if ((ARG(1) == 6 || ARG(1) == 2 || ARG(1) == 7) && !(SDL_GetWindowFlags(w->sdl) & SDL_WINDOW_INPUT_FOCUS)) {
        // The game minimizes its fullscreen window when it loses the focus (as DXGI does on Windows). A miniaturized
        // macOS window doesn't come back with Cmd+Tab, only with a Dock click: the game stayed frozen in the Dock
        // (2026-11-18, build/stall_test). So the window stays where it is, behind the active app, and the game sees
        // it minimized (IsIconic, WM_SIZE SIZE_MINIMIZED) until it gets the focus back (translate: FOCUS_GAINED).
        if (!w->iconic) w->iconic = 1, USER32_MINIMIZED = 1, post(ARG(0), WM_SIZE, 1, 0);
    } else if (ARG(1) == 6 || ARG(1) == 2 || ARG(1) == 7) MAIN(SDL_MinimizeWindow(w->sdl));
    else {
        if (w->iconic) w->iconic = 0, USER32_MINIMIZED = 0;
        MAIN(SDL_ShowWindow(w->sdl)); if (!was || SDL_GetKeyboardFocus()) MAIN(SDL_RaiseWindow(w->sdl)); w->visible = 1;
        // Showing a top-level window activates it on Windows, whatever macOS does with the focus: the game's splash
        // thread reports "ready" from WM_ACTIVATE, and without it the loader waits forever when the app is started
        // in the background (no SDL_WINDOWEVENT_FOCUS_GAINED / EXPOSED then).
        if (!was) {
            FOCUS = ARG(0);
            send_msg(c, ARG(0), WM_ACTIVATE, 1, 0), send_msg(c, ARG(0), WM_SETFOCUS, 0, 0);
            post(ARG(0), WM_PAINT, 0, 0);
        }
    }
    ret_i32(c, was);
}
HOST_STDCALL(user32, UpdateWindow, 4) { ret_i32(c, win(ARG(0)) != NULL); }
HOST_STDCALL(user32, IsWindow, 4) { ret_i32(c, win(ARG(0)) != NULL); }
HOST_STDCALL(user32, IsIconic, 4) { Win *w = win(ARG(0)); ret_i32(c, w && (w->iconic || (SDL_GetWindowFlags(w->sdl) & SDL_WINDOW_MINIMIZED))); }
HOST_STDCALL(user32, EnableWindow, 8) { ret_i32(c, 0); }
HOST_STDCALL(user32, SetWindowTextW, 8) {
    Win *w = win(ARG(0));
    char t[512];
    const char *tp = t;
    if (w && ARG(1) && utf16_to_utf8(ARG(1), t, sizeof t)) MAIN(SDL_SetWindowTitle(w->sdl, tp));
    ret_i32(c, w != NULL);
}
// The client area becomes w x h guest pixels; WM_SIZE is sent to the window procedure (on the window's thread, as
// SendMessageW; the game answers with ResizeBuffers). Also used by IDXGISwapChain::ResizeTarget, as DXGI resizes a windowed target on Windows.
// What macOS really gave the window (it may clamp or move it): logged after a resize and at the first mouse event.
static void log_frame(SDL_Window *sw, const char *why) {
    int ww, wh, x, y, dw, dh;
    SDL_Rect b, u;
    SDL_GetWindowSize(sw, &ww, &wh), SDL_GetWindowPosition(sw, &x, &y), SDL_Metal_GetDrawableSize(sw, &dw, &dh);
    SDL_GetDisplayBounds(0, &b), SDL_GetDisplayUsableBounds(0, &u);
    fprintf(stderr, "[mow4mac] window %s: %dx%d pt at %d,%d, drawable %dx%d; display %dx%d at %d,%d, usable %dx%d at %d,%d\n", why, ww, wh,
            x, y, dw, dh, b.w, b.h, b.x, b.y, u.w, u.h, u.x, u.y);
}
void user32_set_client_size(CPU *c, uint32_t hwnd, int cw, int ch) {
    Win *w = win(hwnd);
    if (!w || cw <= 0 || ch <= 0) return;
    w->w = cw, w->h = ch;
    SDL_Window *sw = w->sdl;
    uint32_t dw, dh;
    screen_px(&dw, &dh);
    // A display-sized client (the game's "windowed fullscreen") must cover the display: a plain window is pushed below
    // the menu bar by macOS (seen: 1728x1117 pt at 0,34), so use SDL's desktop fullscreen; other sizes stay windowed,
    // unless a fullscreen swap chain owns the window: then the smaller back buffer is stretched over the display.
    int full = ((uint32_t)cw == dw && (uint32_t)ch == dh) || w->fullscreen;
    if (w->kept_full && !(SDL_GetWindowFlags(sw) & SDL_WINDOW_INPUT_FOCUS)) {  // behind another app: the game's size only
        fprintf(stderr, "[mow4mac] client %dx%d while in the background: the macOS window is left as it is\n", cw, ch);
        send_msg(c, hwnd, WM_SIZE, 0, (uint32_t)(ch << 16 | (cw & 0xffff)));
        return;
    }
    w->kept_full = 0;
    fprintf(stderr, "[mow4mac] client %dx%d, window origin was %d,%d%s\n", cw, ch, w->x, w->y, full ? " -> 0,0 (covers the display)" : "");
    if (full) w->x = w->y = 0;  // else GetCursorPos/ClientToScreen are offset by the old origin and the right/bottom edges lie off-screen
    MAIN(SDL_SetWindowFullscreen(sw, full ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0); if (!full) SDL_SetWindowSize(sw, px2pt(cw), px2pt(ch));
         log_frame(sw, "resized"));
    send_msg(c, hwnd, WM_SIZE, 0, (uint32_t)(ch << 16 | (cw & 0xffff)));
}
// IDXGISwapChain::SetFullscreenState: the window covers the display (or not) at its current client size; no WM_SIZE.
void user32_set_fullscreen(uint32_t hwnd, int on) {
    Win *w = win(hwnd);
    if (!w || w->fullscreen == !!on) return;
    w->fullscreen = !!on;
    SDL_Window *kw = w->sdl;
    double t1 = up_s();
    if (!on && !(SDL_GetWindowFlags(kw) & SDL_WINDOW_INPUT_FOCUS) && (SDL_GetWindowFlags(kw) & SDL_WINDOW_FULLSCREEN_DESKTOP)) {
        // The game leaves fullscreen because it lost the focus (as DXGI does on Windows). Leave the macOS window alone
        // behind the active app: un-fullscreening it made macOS give it the focus back, and the game went fullscreen
        // again, lost the focus again... (play log fast_20261118_161540, build/test_wake).
        w->kept_full = 1;
        fprintf(stderr, "[mow4mac] up %.2f SetFullscreenState(0) in the background: macOS window kept fullscreen\n", t1);
        return;
    }
    if (on && w->kept_full) {
        w->kept_full = 0, w->x = w->y = 0;
        fprintf(stderr, "[mow4mac] up %.2f SetFullscreenState(1): the macOS window is still fullscreen\n", t1);
        return;
    }
    uint32_t dw, dh;
    screen_px(&dw, &dh);
    int full = on || ((uint32_t)w->w == dw && (uint32_t)w->h == dh), cw = w->w, ch = w->h;
    if (full) w->x = w->y = 0;
    SDL_Window *sw = w->sdl;
    double t0 = up_s();
    MAIN(SDL_SetWindowFullscreen(sw, full ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0); if (!full) SDL_SetWindowSize(sw, px2pt(cw), px2pt(ch));
         log_frame(sw, on ? "fullscreen" : "windowed"));
    fprintf(stderr, "[mow4mac] up %.2f SetFullscreenState(%d) took %.3f s\n", t0, on, up_s() - t0);
}
int user32_fullscreen_client(uint32_t hwnd, int *cw, int *ch) {
    Win *w = win(hwnd);
    if (!w || !w->fullscreen) return 0;
    *cw = w->w, *ch = w->h;
    return 1;
}
// SetWindowPos(hwnd, after, x, y, cx, cy, flags): SWP_NOSIZE 1, SWP_NOMOVE 2, SWP_SHOWWINDOW 0x40, SWP_HIDEWINDOW 0x80
HOST_STDCALL(user32, SetWindowPos, 28) {
    Win *w = win(ARG(0));
    if (!w) return ret_i32(c, 0);
    uint32_t fl = ARG(6);
    if (!(fl & 2)) { w->x = (int)ARG(2), w->y = (int)ARG(3); if (!w->kept_full) MAIN(SDL_SetWindowPosition(w->sdl, px2pt(w->x), px2pt(w->y))); }
    if (!(fl & 1) && (int)ARG(4) > 0 && (int)ARG(5) > 0) user32_set_client_size(c, ARG(0), (int)ARG(4), (int)ARG(5));
    if (fl & 0x40) MAIN(SDL_ShowWindow(w->sdl)), w->visible = 1;
    if (fl & 0x80) MAIN(SDL_HideWindow(w->sdl)), w->visible = 0;
    ret_i32(c, 1);
}
static void put_rect(uint32_t r, int l, int t, int rt, int b) { wr32(r, l), wr32(r + 4, t), wr32(r + 8, rt), wr32(r + 12, b); }
HOST_STDCALL(user32, GetClientRect, 8) {
    Win *w = win(ARG(0));
    if (!w) return ret_i32(c, 0);
    put_rect(ARG(1), 0, 0, w->w, w->h);
    ret_i32(c, 1);
}
HOST_STDCALL(user32, AdjustWindowRect, 12) { ret_i32(c, 1); }  // frames are drawn by macOS outside the content: no change
HOST_STDCALL(user32, ClientToScreen, 8) { Win *w = win(ARG(0)); if (w) wr32(ARG(1), rd32(ARG(1)) + w->x), wr32(ARG(1) + 4, rd32(ARG(1) + 4) + w->y); ret_i32(c, w != NULL); }
HOST_STDCALL(user32, ScreenToClient, 8) { Win *w = win(ARG(0)); if (w) wr32(ARG(1), rd32(ARG(1)) - w->x), wr32(ARG(1) + 4, rd32(ARG(1) + 4) - w->y); ret_i32(c, w != NULL); }
HOST_STDCALL(user32, MapWindowPoints, 16) {  // (from, to, POINT *, count)
    Win *a = win(ARG(0)), *b = win(ARG(1));
    int dx = (a ? a->x : 0) - (b ? b->x : 0), dy = (a ? a->y : 0) - (b ? b->y : 0);
    for (uint32_t i = 0; i < ARG(3); i++) wr32(ARG(2) + 8 * i, rd32(ARG(2) + 8 * i) + dx), wr32(ARG(2) + 8 * i + 4, rd32(ARG(2) + 8 * i + 4) + dy);
    ret_i32(c, (uint32_t)(dy << 16 | (dx & 0xffff)));
}
HOST_STDCALL(user32, GetWindowLongW, 8) {
    Win *w = win(ARG(0));
    if (!w) return ret_i32(c, 0);
    switch ((int32_t)ARG(1)) {
    case GWL_WNDPROC: return ret_i32(c, w->proc);
    case GWL_STYLE: return ret_i32(c, w->style | (w->visible ? WS_VISIBLE : 0));
    case GWL_EXSTYLE: return ret_i32(c, w->exstyle);
    case GWL_USERDATA: return ret_i32(c, w->userdata);
    case GWL_ID: return ret_i32(c, w->id);
    case GWL_HINSTANCE: return ret_i32(c, 0x400000);
    default: return ret_i32(c, 0);
    }
}
HOST_STDCALL(user32, SetWindowLongW, 12) {
    Win *w = win(ARG(0));
    if (!w) return ret_i32(c, 0);
    uint32_t *f = NULL;
    switch ((int32_t)ARG(1)) {
    case GWL_WNDPROC: f = &w->proc; break;
    case GWL_STYLE: f = &w->style; break;
    case GWL_EXSTYLE: f = &w->exstyle; break;
    case GWL_USERDATA: f = &w->userdata; break;
    case GWL_ID: f = &w->id; break;
    }
    if (!f) return ret_i32(c, 0);
    uint32_t old = *f;
    *f = ARG(2);
    if ((int32_t)ARG(1) == GWL_STYLE) MAIN(SDL_SetWindowBordered(w->sdl, (ARG(2) & 0x00C00000) ? SDL_TRUE : SDL_FALSE));  // WS_CAPTION
    ret_i32(c, old);
}
static uint32_t FOCUS, CAPTURE;
// Raising activates the app: only while it already has the keyboard focus (the first ShowWindow excepted), never
// while the user is in another app (Windows' foreground lock does the same; 2026-11-18 the game pulled itself back
// in front after Cmd+Tab / Mission Control).
HOST_STDCALL(user32, SetFocus, 4) { uint32_t o = FOCUS; Win *w = win(ARG(0)); if (w) { if (SDL_GetKeyboardFocus()) MAIN(SDL_RaiseWindow(w->sdl)); FOCUS = ARG(0); } ret_i32(c, o); }
HOST_STDCALL(user32, SetForegroundWindow, 4) { Win *w = win(ARG(0)); if (w) { if (SDL_GetKeyboardFocus()) MAIN(SDL_RaiseWindow(w->sdl)); FOCUS = ARG(0); } ret_i32(c, w != NULL); }
HOST_STDCALL(user32, GetForegroundWindow, 0) { ret_i32(c, FOCUS); }
HOST_STDCALL(user32, GetCapture, 0) { ret_i32(c, CAPTURE); }
HOST_STDCALL(user32, WindowFromPoint, 8) { ret_i32(c, FOCUS); }
HOST_STDCALL(user32, FlashWindowEx, 4) { ret_i32(c, 0); }
HOST_STDCALL(user32, DefWindowProcW, 16) {
    if (ARG(1) == WM_CLOSE) { uint32_t a[1] = {ARG(0)}; (void)a; Win *w = win(ARG(0)); if (w) { wndproc_call(c, ARG(0), WM_DESTROY, 0, 0); } }
    ret_i32(c, ARG(1) == WM_NCCREATE ? 1 : 0);
}

// ---- message queue ---------------------------------------------------------------------------------------
typedef struct { uint32_t hwnd, msg, wp, lp, time, x, y; } Msg;
// A cross-thread SendMessageW waiting for the window's thread to run it; lives on the sender's stack.
typedef struct Sent { uint32_t hwnd, msg, wp, lp, result; int done; struct Sent *next; } Sent;
// One queue per guest thread (as on Windows): a window's messages go to the thread that created it.
enum { QCAP = 1024 };
typedef struct { Msg q[QCAP]; int h, t; Sent *sent; } Queue;
static Queue QS[MAX_THREADS];
static pthread_mutex_t QLOCK = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t QCV = PTHREAD_COND_INITIALIZER;
static uint32_t now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint32_t)(t.tv_sec * 1000 + t.tv_nsec / 1000000); }
static int MX, MY;  // last mouse position, guest client pixels
static void post_q(int slot, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    if (slot < 0 || slot >= MAX_THREADS) slot = 0;
    Queue *q = &QS[slot];
    static int full_logged;
    pthread_mutex_lock(&QLOCK);
    if ((q->t + 1) % QCAP != q->h) { q->q[q->t] = (Msg){hwnd, msg, wp, lp, now_ms(), (uint32_t)MX, (uint32_t)MY}; q->t = (q->t + 1) % QCAP; }
    else if (!full_logged++) fprintf(stderr, "[mow4mac] message queue of thread slot %d full (%d): dropping msg %#x to %#x (logged once)\n", slot, QCAP, msg, hwnd);
    pthread_cond_broadcast(&QCV);
    pthread_mutex_unlock(&QLOCK);
}
static void qwait(int ms) {  // QLOCK held: wait for a broadcast on QCV, or ms
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000};  // relative: wall-clock changes don't matter
    pthread_cond_timedwait_relative_np(&QCV, &QLOCK, &ts);
}
// Runs the messages other threads sent to this thread's windows, on this thread (Windows does this inside
// GetMessage/PeekMessage and while the thread itself waits in a SendMessage).
uint64_t USER32_SEND_WAIT_US, USER32_SEND_N, USER32_SEND_RUN_US;  // cross-thread SendMessageW: senders' total wait, count, time in
                                                                   // the owner's window procedure (d3d11.m [perf] line, TODO P15)
static void serve_sent(CPU *c, int slot) {
    pthread_mutex_lock(&QLOCK);
    for (Sent *s; (s = QS[slot].sent);) {
        QS[slot].sent = s->next;
        pthread_mutex_unlock(&QLOCK);
        uint64_t t = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        uint32_t r = wndproc_call(c, s->hwnd, s->msg, s->wp, s->lp);
        __atomic_add_fetch(&USER32_SEND_RUN_US, (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t) / 1000, __ATOMIC_RELAXED);
        pthread_mutex_lock(&QLOCK);
        s->result = r, s->done = 1;  // the sender may return at once: s is not touched after this
        pthread_cond_broadcast(&QCV);
    }
    pthread_mutex_unlock(&QLOCK);
}
// Where every thread is during a hang (the owner's stack shows what keeps it from serving sent messages): /usr/bin/sample
// for 3 s into /tmp, at most twice per run.
static void sample_self(const char *why) {
    static int n;
    if (n >= 2) return;
    char pid[16], out[64];
    snprintf(pid, sizeof pid, "%d", getpid()), snprintf(out, sizeof out, "/tmp/mow4mac_hang_%d_%d.txt", getpid(), ++n);
    char *argv[] = {"/usr/bin/sample", pid, "3", "-file", out, NULL};
    pid_t p;
    extern char **environ;
    int e = posix_spawn(&p, argv[0], NULL, NULL, argv, environ);
    fprintf(stderr, "[mow4mac] %s: sampling all threads into %s (%s)\n", why, out, e ? strerror(e) : "started");
}
static uint32_t send_msg(CPU *c, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    Win *w = win(hwnd);
    int me = cur_slot(c), owner = w ? w->owner : me;
    if (owner == me || owner < 0 || owner >= MAX_THREADS) return wndproc_call(c, hwnd, msg, wp, lp);
    Sent s = {hwnd, msg, wp, lp, 0, 0, NULL};
    pthread_mutex_lock(&QLOCK);
    Sent **p = &QS[owner].sent;
    while (*p) p = &(*p)->next;
    *p = &s;
    int first = p == &QS[owner].sent;
    pthread_cond_broadcast(&QCV);
    pthread_mutex_unlock(&QLOCK);
    if (first) { SDL_Event e = {.type = SDL_USEREVENT}; SDL_PushEvent(&e); }  // the main thread may sleep in SDL_WaitEventTimeout
    uint32_t t0 = now_ms();
    uint64_t t0ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    int logged = 0;
    pthread_mutex_lock(&QLOCK);
    while (!s.done) {
        // Serve what is sent to us meanwhile (two threads sending to each other), and on the main thread the SDL jobs
        // of other threads (the owner may be waiting in on_main()).
        if (QS[me].sent || is_main()) {
            pthread_mutex_unlock(&QLOCK);
            serve_sent(c, me);
            if (is_main()) run_jobs();
            pthread_mutex_lock(&QLOCK);
            if (s.done) break;
        }
        if (!logged && now_ms() - t0 > 5000)
            logged = 1, fprintf(stderr, "[mow4mac] SendMessageW(%#x, %#x) from thread slot %d waits > 5 s for owner slot %d\n", hwnd, msg, me, owner),
            sample_self("SendMessageW wait");
        qwait(is_main() ? 2 : 100);
    }
    pthread_mutex_unlock(&QLOCK);
    __atomic_add_fetch(&USER32_SEND_WAIT_US, (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0ns) / 1000, __ATOMIC_RELAXED), __atomic_add_fetch(&USER32_SEND_N, 1, __ATOMIC_RELAXED);
    return s.result;
}
static void post(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {  // to the window's thread (no window: main)
    Win *w = win(hwnd);
    post_q(w ? w->owner : 0, hwnd, msg, wp, lp);
}
static int take(int slot, Msg *m, int remove) {
    Queue *q = &QS[slot];
    pthread_mutex_lock(&QLOCK);
    int ok = q->h != q->t;
    if (ok) { *m = q->q[q->h]; if (remove) q->h = (q->h + 1) % QCAP; }
    pthread_mutex_unlock(&QLOCK);
    return ok;
}
static void wait_queue(int slot, int ms) {  // a non-main thread waits for a post or a sent message (or ms)
    pthread_mutex_lock(&QLOCK);
    if (QS[slot].h == QS[slot].t && !QS[slot].sent) qwait(ms);
    pthread_mutex_unlock(&QLOCK);
}
HOST_STDCALL(user32, PostMessageW, 16) {
    if (win(ARG(0))) post(ARG(0), ARG(1), ARG(2), ARG(3)); else post_q(cur_slot(c), ARG(0), ARG(1), ARG(2), ARG(3));
    ret_i32(c, 1);
}
HOST_STDCALL(user32, PostQuitMessage, 4) { post_q(cur_slot(c), 0, WM_QUIT, ARG(0), 0); }
HOST_STDCALL(user32, SendMessageW, 16) { ret_i32(c, send_msg(c, ARG(0), ARG(1), ARG(2), ARG(3))); }

// Timers: SetTimer(hwnd, id, ms, proc) -> WM_TIMER (or the proc) when due. TLOCK, then QLOCK (post_q) if both.
typedef struct { uint32_t hwnd, id, ms, proc, next; int used, owner; } Timer;
static Timer TIMERS[32];
static pthread_mutex_t TLOCK = PTHREAD_MUTEX_INITIALIZER;
// A thread slot is free again (thread.c): its queue, sent messages and timers must not reach the next thread that
// gets the slot. Senders still waiting on it get 0.
void user32_thread_reset(int slot) {
    pthread_mutex_lock(&QLOCK);
    QS[slot].h = QS[slot].t = 0;
    for (Sent *s = QS[slot].sent, *n; s; s = n) n = s->next, s->result = 0, s->done = 1;
    QS[slot].sent = NULL;
    pthread_cond_broadcast(&QCV);
    pthread_mutex_unlock(&QLOCK);
    pthread_mutex_lock(&TLOCK);
    for (int i = 0; i < 32; i++) if (TIMERS[i].owner == slot) TIMERS[i].used = 0;
    pthread_mutex_unlock(&TLOCK);
}
HOST_STDCALL(user32, SetTimer, 16) {
    uint32_t id = 0;
    Win *w = win(ARG(0));
    pthread_mutex_lock(&TLOCK);
    for (int i = 0; i < 32 && !id; i++)
        if (!TIMERS[i].used || (TIMERS[i].hwnd == ARG(0) && TIMERS[i].id == ARG(1))) {
            id = ARG(1) ? ARG(1) : 0x100 + i;
            TIMERS[i] = (Timer){ARG(0), id, ARG(2) ? ARG(2) : 1, ARG(3), now_ms() + ARG(2), 1, w ? w->owner : cur_slot(c)};
        }
    pthread_mutex_unlock(&TLOCK);
    ret_i32(c, id);
}
HOST_STDCALL(user32, KillTimer, 8) {
    pthread_mutex_lock(&TLOCK);
    for (int i = 0; i < 32; i++) if (TIMERS[i].used && TIMERS[i].hwnd == ARG(0) && TIMERS[i].id == ARG(1)) TIMERS[i].used = 0;
    pthread_mutex_unlock(&TLOCK);
    ret_i32(c, 1);
}
static void timers(void) {
    uint32_t t = now_ms();
    pthread_mutex_lock(&TLOCK);
    for (int i = 0; i < 32; i++)
        if (TIMERS[i].used && (int32_t)(t - TIMERS[i].next) >= 0) {
            TIMERS[i].next = t + TIMERS[i].ms;
            post_q(TIMERS[i].owner, TIMERS[i].hwnd, WM_TIMER, TIMERS[i].id, TIMERS[i].proc);
        }
    pthread_mutex_unlock(&TLOCK);
}

// SDL scancode -> Windows virtual-key code.
static uint32_t vk_of(SDL_Scancode s) {
    if (s >= SDL_SCANCODE_A && s <= SDL_SCANCODE_Z) return 'A' + (s - SDL_SCANCODE_A);
    if (s >= SDL_SCANCODE_1 && s <= SDL_SCANCODE_9) return '1' + (s - SDL_SCANCODE_1);
    if (s == SDL_SCANCODE_0) return '0';
    if (s >= SDL_SCANCODE_F1 && s <= SDL_SCANCODE_F12) return 0x70 + (s - SDL_SCANCODE_F1);
    if (s >= SDL_SCANCODE_KP_1 && s <= SDL_SCANCODE_KP_9) return 0x61 + (s - SDL_SCANCODE_KP_1);
    switch (s) {
    case SDL_SCANCODE_RETURN: case SDL_SCANCODE_KP_ENTER: return 0x0D;
    case SDL_SCANCODE_ESCAPE: return 0x1B; case SDL_SCANCODE_BACKSPACE: return 0x08; case SDL_SCANCODE_TAB: return 0x09;
    case SDL_SCANCODE_SPACE: return 0x20; case SDL_SCANCODE_MINUS: return 0xBD; case SDL_SCANCODE_EQUALS: return 0xBB;
    case SDL_SCANCODE_LEFTBRACKET: return 0xDB; case SDL_SCANCODE_RIGHTBRACKET: return 0xDD; case SDL_SCANCODE_BACKSLASH: return 0xDC;
    case SDL_SCANCODE_SEMICOLON: return 0xBA; case SDL_SCANCODE_APOSTROPHE: return 0xDE; case SDL_SCANCODE_GRAVE: return 0xC0;
    case SDL_SCANCODE_COMMA: return 0xBC; case SDL_SCANCODE_PERIOD: return 0xBE; case SDL_SCANCODE_SLASH: return 0xBF;
    case SDL_SCANCODE_CAPSLOCK: return 0x14; case SDL_SCANCODE_PRINTSCREEN: return 0x2C; case SDL_SCANCODE_SCROLLLOCK: return 0x91;
    case SDL_SCANCODE_PAUSE: return 0x13; case SDL_SCANCODE_INSERT: return 0x2D; case SDL_SCANCODE_HOME: return 0x24;
    case SDL_SCANCODE_PAGEUP: return 0x21; case SDL_SCANCODE_DELETE: return 0x2E; case SDL_SCANCODE_END: return 0x23;
    case SDL_SCANCODE_PAGEDOWN: return 0x22; case SDL_SCANCODE_RIGHT: return 0x27; case SDL_SCANCODE_LEFT: return 0x25;
    case SDL_SCANCODE_DOWN: return 0x28; case SDL_SCANCODE_UP: return 0x26; case SDL_SCANCODE_KP_0: return 0x60;
    case SDL_SCANCODE_KP_DIVIDE: return 0x6F; case SDL_SCANCODE_KP_MULTIPLY: return 0x6A; case SDL_SCANCODE_KP_MINUS: return 0x6D;
    case SDL_SCANCODE_KP_PLUS: return 0x6B; case SDL_SCANCODE_KP_PERIOD: return 0x6E; case SDL_SCANCODE_NUMLOCKCLEAR: return 0x90;
    case SDL_SCANCODE_LCTRL: return 0x11; case SDL_SCANCODE_RCTRL: return 0x11; case SDL_SCANCODE_LSHIFT: return 0x10;
    case SDL_SCANCODE_RSHIFT: return 0x10; case SDL_SCANCODE_LALT: return 0x12; case SDL_SCANCODE_RALT: return 0x12;
    case SDL_SCANCODE_LGUI: return 0x11; case SDL_SCANCODE_RGUI: return 0x11;  // Command acts as Control
    default: return 0;
    }
}
// Windows' set-1 scan code (US layout) for lParam bits 16-23, RAWKEYBOARD.MakeCode and MapVirtualKeyW.
static uint32_t scan_of(uint32_t vk) {
    static const uint8_t L[26] = {0x1E,0x30,0x2E,0x20,0x12,0x21,0x22,0x23,0x17,0x24,0x25,0x26,0x32,0x31,0x18,0x19,0x10,0x13,0x1F,0x14,0x16,0x2F,0x11,0x2D,0x15,0x2C};
    static const uint8_t KP[16] = {0x52,0x4F,0x50,0x51,0x4B,0x4C,0x4D,0x47,0x48,0x49,0x37,0x4E,0,0x4A,0x53,0x35};  // VK 0x60-0x6F
    if (vk >= 'A' && vk <= 'Z') return L[vk - 'A'];
    if (vk >= '1' && vk <= '9') return 2 + (vk - '1');
    if (vk == '0') return 0x0B;
    if (vk >= 0x70 && vk <= 0x79) return 0x3B + (vk - 0x70);  // F1-F10
    if (vk >= 0x60 && vk <= 0x6F) return KP[vk - 0x60];
    switch (vk) {
    case 0x1B: return 1; case 0x0D: return 0x1C; case 0x20: return 0x39; case 0x08: return 0x0E; case 0x09: return 0x0F;
    case 0x10: return 0x2A; case 0x11: return 0x1D; case 0x12: return 0x38; case 0x7A: return 0x57; case 0x7B: return 0x58;
    case 0xBD: return 0x0C; case 0xBB: return 0x0D; case 0xDB: return 0x1A; case 0xDD: return 0x1B; case 0xDC: return 0x2B;
    case 0xBA: return 0x27; case 0xDE: return 0x28; case 0xC0: return 0x29; case 0xBC: return 0x33; case 0xBE: return 0x34;
    case 0xBF: return 0x35; case 0x14: return 0x3A; case 0x90: return 0x45; case 0x91: return 0x46; case 0x2C: return 0x37;
    case 0x13: return 0x45; case 0x24: return 0x47; case 0x26: return 0x48; case 0x21: return 0x49; case 0x25: return 0x4B; case 0x27: return 0x4D;
    case 0x23: return 0x4F; case 0x28: return 0x50; case 0x22: return 0x51; case 0x2D: return 0x52; case 0x2E: return 0x53;
    default: return 0;
    }
}
static int extended(SDL_Scancode s) {  // keys Windows flags as E0-prefixed (lParam bit 24, RI_KEY_E0)
    switch (s) {
    case SDL_SCANCODE_RIGHT: case SDL_SCANCODE_LEFT: case SDL_SCANCODE_UP: case SDL_SCANCODE_DOWN: case SDL_SCANCODE_HOME:
    case SDL_SCANCODE_END: case SDL_SCANCODE_PAGEUP: case SDL_SCANCODE_PAGEDOWN: case SDL_SCANCODE_INSERT: case SDL_SCANCODE_DELETE:
    case SDL_SCANCODE_KP_ENTER: case SDL_SCANCODE_KP_DIVIDE: case SDL_SCANCODE_RCTRL: case SDL_SCANCODE_RALT:
    case SDL_SCANCODE_LGUI: case SDL_SCANCODE_RGUI: case SDL_SCANCODE_PRINTSCREEN: case SDL_SCANCODE_NUMLOCKCLEAR: return 1;  // NumLock: 0x45+E0, Pause: 0x45
    default: return 0;
    }
}
static uint8_t KEYSTATE[256];
static uint32_t BUTTONS;    // MK_LBUTTON 1, MK_RBUTTON 2, MK_MBUTTON 0x10, MK_XBUTTON1/2 0x20/0x40, from the events (also injected ones)
static uint32_t MOUSE_HWND; // window the mouse was last over
static uint32_t mouse_wp(void) { return BUTTONS | (KEYSTATE[0x10] ? 4 : 0) | (KEYSTATE[0x11] ? 8 : 0); }
static uint32_t xy(void) { return (uint32_t)((MY & 0xffff) << 16 | (MX & 0xffff)); }

// ---- raw input (WM_INPUT): the game registers the mouse (usage page 1, usage 2) and reads RAWMOUSE lLastX/lLastY,
// then GetCursorPos for the GUI cursor. Records live in a ring; HRAWINPUT = RAW_H + index.
enum { WM_INPUT = 0xFF, RAW_N = 256, RAW_H = 0x00A00000, RAW_MOUSE_SZ = 40, RAW_KBD_SZ = 32 };
static uint8_t RAW[RAW_N][RAW_MOUSE_SZ];
static unsigned RAW_SEQ;
static uint32_t RAW_MOUSE, RAW_KBD;  // target hwnd of a registration (0: none) -- shortcut: RIDEV_NOLEGACY/INPUTSINK ignored, legacy messages always sent
static void raw_post(uint32_t hwnd, uint32_t type, const void *body, uint32_t n) {
    uint8_t *r = RAW[RAW_SEQ % RAW_N];
    uint32_t hdr[4] = {type, 16 + n, type ? 0x00B00002 : 0x00B00001, 0};  // dwType, dwSize, hDevice, wParam RIM_INPUT
    memcpy(r, hdr, 16), memcpy(r + 16, body, n);
    post(hwnd, WM_INPUT, 0, RAW_H + RAW_SEQ++ % RAW_N);
}
// RAWMOUSE: usFlags (0: relative), usButtonFlags, usButtonData, ulRawButtons, lLastX, lLastY, ulExtraInformation
static void raw_mouse(int dx, int dy, uint16_t bflags, int16_t bdata) {
    if (!RAW_MOUSE) return;
    uint8_t m[24] = {0};
    memcpy(m + 4, &bflags, 2), memcpy(m + 6, &bdata, 2), memcpy(m + 12, &dx, 4), memcpy(m + 16, &dy, 4);
    raw_post(RAW_MOUSE, 0, m, 24);
}

// SDL points <-> guest client pixels by the window's actual size, so a window macOS sized differently from the
// client size the game was told (w->w x w->h) can't shift the cursor. Main thread.
static void pt_to_guest(uint32_t sdl_id, int x, int y) {
    Win *w = win(hwnd_of_sdl(sdl_id));
    int pw = 0, ph = 0;
    static int logged;
    if (w && w->sdl) SDL_GetWindowSize(w->sdl, &pw, &ph);
    if (w && !logged++) log_frame(w->sdl, "at first mouse event");
    // last point -> last pixel: SDL2 points are whole, so x * w / pw stopped at 3454,2232 and the game's right/bottom
    // edge scrolling (cursor at w-1/h-1, as Windows clips it) never triggered
    MX = pw > 1 ? (int)((int64_t)x * (w->w - 1) / (pw - 1)) : pt2px(x);
    MY = ph > 1 ? (int)((int64_t)y * (w->h - 1) / (ph - 1)) : pt2px(y);
}
static void guest_to_pt(Win *w, int gx, int gy, int *x, int *y) {  // inverse of pt_to_guest, rounded
    int pw = 0, ph = 0;
    if (w && w->sdl) SDL_GetWindowSize(w->sdl, &pw, &ph);
    *x = pw > 1 && w->w > 1 ? (int)(((int64_t)gx * (pw - 1) + (w->w - 1) / 2) / (w->w - 1)) : px2pt(gx);
    *y = ph > 1 && w->h > 1 ? (int)(((int64_t)gy * (ph - 1) + (w->h - 1) / 2) / (w->h - 1)) : px2pt(gy);
}
// SCRIPTED (above): real mouse/keyboard events are dropped so they cannot disturb a scripted run
enum { INJ = 0x4d4f57 };   // marks injected events (mouse .which, key keysym.unused, text text[31] = 1)
static int real_input(const SDL_Event *e) {
    switch (e->type) {
    case SDL_MOUSEMOTION: return e->motion.which != INJ;
    case SDL_MOUSEBUTTONDOWN: case SDL_MOUSEBUTTONUP: return e->button.which != INJ;
    case SDL_MOUSEWHEEL: return e->wheel.which != INJ;
    case SDL_KEYDOWN: case SDL_KEYUP: return e->key.keysym.unused != INJ;
    case SDL_TEXTINPUT: return e->text.text[31] != 1;
    default: return 0;
    }
}
// The game window gets the focus back: leave the game-only minimized state and activate it (as Windows does).
static void wake(uint32_t h, const char *why) {
    Win *w = win(h);
    if (!w) return;
    if (w->iconic) {
        w->iconic = 0, USER32_MINIMIZED = 0;  // restored (ShowWindow: minimized for the game only)
        fprintf(stderr, "[mow4mac] up %.2f %#x leaves the minimized state: %s\n", up_s(), h, why);
    }
    FOCUS = h; post(h, WM_ACTIVATEAPP, 1, 0); post(h, WM_ACTIVATE, 1, 0); post(h, WM_SETFOCUS, 0, 0);
    if (GRAB_WANT) SDL_SetWindowGrab(w->sdl, SDL_TRUE);  // the game's ClipCursor, back
}
// 2026-11-18 (play log fast_20261118_161540): after a focus loss the game minimized itself and no focus-gained event
// came back, so it stayed frozen on its last (black) frame. A click on the window, or the window being key while the
// game thinks it is minimized, also wakes it.
static void wake_check(SDL_Event *e) {
    if (e && e->type == SDL_MOUSEBUTTONDOWN) {
        uint32_t h = hwnd_of_sdl(e->button.windowID);
        if (h && win(h) && win(h)->iconic) wake(h, "click");
        return;
    }
    SDL_Window *k = SDL_GetKeyboardFocus();
    for (int i = 0; k && i < MAX_WIN; i++)
        if (WINS[i].used && WINS[i].iconic && WINS[i].sdl == k && (SDL_GetWindowFlags(k) & SDL_WINDOW_INPUT_FOCUS))
            wake(hwnd_of_sdl(SDL_GetWindowID(k)), "window is key");
}
static void translate(SDL_Event *e) {
    uint32_t h;
    if (SCRIPTED && real_input(e)) return;
    wake_check(e);
    switch (e->type) {
    case SDL_QUIT: post(FOCUS, WM_CLOSE, 0, 0); break;
    case SDL_WINDOWEVENT:
        h = hwnd_of_sdl(e->window.windowID);
        if (!h) break;
        if (e->window.event <= SDL_WINDOWEVENT_FOCUS_LOST && (1 << e->window.event & 0x3386))  // shown hidden minimized maximized restored focus
            fprintf(stderr, "[mow4mac] up %.2f window event %d (%s) on %#x\n", up_s(), e->window.event,
                    (const char *[]){"", "shown", "hidden", "exposed", "moved", "resized", "size", "minimized", "maximized", "restored",
                                     "enter", "leave", "focus gained", "focus lost"}[e->window.event], h);
        switch (e->window.event) {
        case SDL_WINDOWEVENT_CLOSE: post(h, WM_CLOSE, 0, 0); break;
        case SDL_WINDOWEVENT_FOCUS_GAINED: wake(h, "focus gained"); break;
        case SDL_WINDOWEVENT_FOCUS_LOST:  // Cmd+Tab, Cmd+H, Mission Control: the mouse is free while another app is in front
            if (win(h)) SDL_SetWindowGrab(win(h)->sdl, SDL_FALSE);
            post(h, WM_ACTIVATE, 0, 0); post(h, WM_KILLFOCUS, 0, 0); post(h, WM_ACTIVATEAPP, 0, 0); break;
        case SDL_WINDOWEVENT_SIZE_CHANGED: {
            Win *w = win(h);
            if (w->fullscreen) break;  // the client keeps the swap chain's size; the layer stretches it
            int nw = pt2px(e->window.data1), nh = pt2px(e->window.data2);
            // whole points can't hold an odd pixel size (1117 -> 559 pt -> 1118): keep the size the game set
            if (abs(nw - w->w) <= 1 && abs(nh - w->h) <= 1) break;
            w->w = nw, w->h = nh;
            post(h, WM_SIZE, 0, (uint32_t)(w->h << 16 | (w->w & 0xffff)));
            break;
        }
        case SDL_WINDOWEVENT_MINIMIZED: USER32_MINIMIZED = 1; post(h, WM_SIZE, 1, 0); break;
        case SDL_WINDOWEVENT_HIDDEN: USER32_MINIMIZED = 1; break;
        case SDL_WINDOWEVENT_RESTORED: case SDL_WINDOWEVENT_SHOWN: USER32_MINIMIZED = 0; break;
        case SDL_WINDOWEVENT_EXPOSED: post(h, WM_PAINT, 0, 0); break;
        }
        break;
    case SDL_KEYDOWN: case SDL_KEYUP: {
        uint32_t vk = vk_of(e->key.keysym.scancode);
        if (!vk) break;
        int down = e->type == SDL_KEYDOWN, ext = extended(e->key.keysym.scancode);
        KEYSTATE[vk] = down ? 0x80 : 0;
        int alt = KEYSTATE[0x12] != 0;  // from our own key events, so injected keys agree
        h = hwnd_of_sdl(e->key.windowID);
        if (!h) h = FOCUS;
        uint32_t sc = e->key.keysym.scancode == SDL_SCANCODE_RSHIFT ? 0x36 : scan_of(vk), lp =1 | sc << 16 | (ext ? 1u << 24 : 0) | (e->key.repeat ? 1u << 30 : 0) | (down ? 0 : 3u << 30) | (alt ? 1u << 29 : 0);
        if (down && !e->key.repeat) {
            uint32_t mods = (alt ? 1 : 0) | (KEYSTATE[0x11] ? 2 : 0) | (KEYSTATE[0x10] ? 4 : 0);
            // Mac keyboards have no PrintScreen: F12 stands in for it (user's choice 2026-11-16; the game binds nothing to F12)
            uint32_t hv = vk == 0x7B ? 0x2C : vk;
            for (int i = 0; i < NHOTKEYS; i++)
                if (HOTKEYS[i].vk == hv && HOTKEYS[i].mods == mods) { post(HOTKEYS[i].hwnd ? HOTKEYS[i].hwnd : h, 0x312, HOTKEYS[i].id, hv << 16 | mods); goto key_done; }
        }
        if (RAW_KBD) {  // RAWKEYBOARD: MakeCode, Flags (RI_KEY_BREAK 1, RI_KEY_E0 2), Reserved, VKey, Message, ExtraInformation
            uint16_t k[8] = {(uint16_t)sc, (uint16_t)((down ? 0 : 1) | (ext ? 2 : 0)), 0, (uint16_t)vk, (uint16_t)(down ? WM_KEYDOWN : WM_KEYUP)};
            raw_post(RAW_KBD, 1, k, 16);
        }
        post(h, alt || vk == 0x12 ? (down ? WM_SYSKEYDOWN : WM_SYSKEYUP) : (down ? WM_KEYDOWN : WM_KEYUP), vk, lp);
        if (down && (vk == 0x08 || vk == 0x0D || vk == 0x1B || vk == 0x09)) post(h, WM_CHAR, vk, lp);
    key_done:
        break;
    }
    case SDL_TEXTINPUT: {  // UTF-8 -> WM_CHAR per UTF-16 unit
        uint32_t tmp = heap_alloc(64), n = utf8_to_utf16(e->text.text, tmp, 32);
        for (uint32_t i = 0; i < n && i < 32; i++) post(hwnd_of_sdl(e->text.windowID), WM_CHAR, rd16(tmp + 2 * i), 1);
        heap_free(tmp);
        break;
    }
    case SDL_MOUSEMOTION: {
        int ox = MX, oy = MY;
        pt_to_guest(e->motion.windowID, e->motion.x, e->motion.y);
        if ((h = hwnd_of_sdl(e->motion.windowID))) MOUSE_HWND = h;
        raw_mouse(MX - ox, MY - oy, 0, 0);  // deltas in guest pixels, so a delta-driven cursor tracks the pointer
        post(h, WM_MOUSEMOVE, mouse_wp(), xy());
        break;
    }
    case SDL_MOUSEBUTTONDOWN: case SDL_MOUSEBUTTONUP: {
        pt_to_guest(e->button.windowID, e->button.x, e->button.y);
        int down = e->type == SDL_MOUSEBUTTONDOWN, b = e->button.button;
        uint32_t m = b == SDL_BUTTON_LEFT ? WM_LBUTTONDOWN : b == SDL_BUTTON_RIGHT ? WM_RBUTTONDOWN : b == SDL_BUTTON_MIDDLE ? WM_MBUTTONDOWN : WM_XBUTTONDOWN;
        uint32_t mk = b == SDL_BUTTON_LEFT ? 1 : b == SDL_BUTTON_RIGHT ? 2 : b == SDL_BUTTON_MIDDLE ? 0x10 : b == SDL_BUTTON_X1 ? 0x20 : 0x40;
        // RI_MOUSE_*_DOWN: left 1, right 4, middle 0x10, button 4 0x40, button 5 0x100; *_UP is twice the DOWN flag
        uint16_t rf = (uint16_t)((b == SDL_BUTTON_LEFT ? 1 : b == SDL_BUTTON_RIGHT ? 4 : b == SDL_BUTTON_MIDDLE ? 0x10 : b == SDL_BUTTON_X1 ? 0x40 : 0x100) << (down ? 0 : 1));
        BUTTONS = down ? BUTTONS | mk : BUTTONS & ~mk;
        if (!down) m += 1;
        if ((h = hwnd_of_sdl(e->button.windowID))) MOUSE_HWND = h;
        Win *w = win(h);
        if (down && e->button.clicks >= 2 && w && (w->cls_style & 8) && m != WM_XBUTTONDOWN) m += 2;  // CS_DBLCLKS
        raw_mouse(0, 0, rf, 0);
        post(h, m, mouse_wp() | (m >= WM_XBUTTONDOWN ? (b == SDL_BUTTON_X1 ? 1u : 2u) << 16 : 0), xy());
        break;
    }
    case SDL_MOUSEWHEEL: {
        Win *w = win(MOUSE_HWND);  // MX/MY are relative to it; WM_MOUSEWHEEL carries screen coordinates
        int sx = MX + (w ? w->x : 0), sy = MY + (w ? w->y : 0);
        raw_mouse(0, 0, 0x400, (int16_t)(e->wheel.y * 120));  // RI_MOUSE_WHEEL
        post(hwnd_of_sdl(e->wheel.windowID), WM_MOUSEWHEEL, (uint32_t)(int16_t)(e->wheel.y * 120) << 16 | mouse_wp(), (uint32_t)((sy & 0xffff) << 16 | (sx & 0xffff)));
        break;
    }
    }
}
// MOW4MAC_INPUT_SCRIPT="t:verb:args;..." (t: seconds since start, x,y: guest client pixels, VK decimal or 0x..):
// pushes the SDL events a real pointer/keyboard would, so translate() is exercised as for real input. Verbs:
//   move:x,y                     pointer to x,y
//   click:x,y rclick:x,y mclick:x,y   move, then left/right/middle down (+50 ms) and up (+150 ms)
//   dclick:x,y                   left double click: click, then a second down (+250 ms, clicks = 2) and up (+350 ms)
//   ldown:x,y lup:x,y rdown:x,y rup:x,y mdown:x,y mup:x,y   move, then one button edge (drags: ldown, move..., lup)
//   wheel:n                      n wheel notches at the pointer (+: away from the user, WM_MOUSEWHEEL delta n*120)
//   key:VK[,ms]                  key down, up after ms (default 100)
//   keydown:VK keyup:VK          one key edge; modifiers during a click: keydown:0x11;click:..;keyup:0x11
// Items may overlap (key holds): they are run in time order.
static uint32_t T0;
__attribute__((constructor)) static void record_t0(void) { T0 = now_ms(); }
typedef struct { uint32_t ms; int kind, a, b; } Act;  // kind: 0 move, 1 button down, 2 button up (b: SDL button), 3 key down, 4 key up, 5 wheel
static Act ACTS[256];
static int NACTS, NEXT_ACT = -1;
static void script_load(void) {
    NEXT_ACT = 0;
    const char *s = getenv("MOW4MAC_INPUT_SCRIPT");
    for (; s && *s && NACTS < 250; s = strchr(s, ';') ? strchr(s, ';') + 1 : "") {
        char kind[16] = "";
        double t = 0;
        int x = 0, y = 0;
        if (sscanf(s, "%lf:%15[a-z]:%i,%i", &t, kind, &x, &y) < 3) { fprintf(stderr, "[mow4mac] input script: bad item %s\n", s); continue; }
        uint32_t ms = (uint32_t)(t * 1000);
        const char *bn = strchr("lrm", kind[0]);  // l/r/m prefix -> SDL button
        int b = kind[0] == 'r' ? SDL_BUTTON_RIGHT : kind[0] == 'm' ? SDL_BUTTON_MIDDLE : SDL_BUTTON_LEFT;
        if (!strcmp(kind, "move")) ACTS[NACTS++] = (Act){ms, 0, x, y};
        else if (!strcmp(kind, "click") || (bn && !strcmp(kind + 1, "click")))
            ACTS[NACTS++] = (Act){ms, 0, x, y}, ACTS[NACTS++] = (Act){ms + 50, 1, b, 0}, ACTS[NACTS++] = (Act){ms + 150, 2, b, 0};
        else if (!strcmp(kind, "dclick"))
            ACTS[NACTS++] = (Act){ms, 0, x, y}, ACTS[NACTS++] = (Act){ms + 50, 1, SDL_BUTTON_LEFT, 0}, ACTS[NACTS++] = (Act){ms + 150, 2, SDL_BUTTON_LEFT, 0},
            ACTS[NACTS++] = (Act){ms + 250, 1, SDL_BUTTON_LEFT, 2}, ACTS[NACTS++] = (Act){ms + 350, 2, SDL_BUTTON_LEFT, 2};
        else if (bn && (!strcmp(kind + 1, "down") || !strcmp(kind + 1, "up")))
            ACTS[NACTS++] = (Act){ms, 0, x, y}, ACTS[NACTS++] = (Act){ms + 1, kind[1] == 'd' ? 1 : 2, b, 0};
        else if (!strcmp(kind, "wheel")) ACTS[NACTS++] = (Act){ms, 5, x, 0};
        else if (!strcmp(kind, "key")) ACTS[NACTS++] = (Act){ms, 3, x, 0}, ACTS[NACTS++] = (Act){ms + (y > 0 ? y : 100), 4, x, 0};
        else if (!strcmp(kind, "keydown")) ACTS[NACTS++] = (Act){ms, 3, x, 0};
        else if (!strcmp(kind, "keyup")) ACTS[NACTS++] = (Act){ms, 4, x, 0};
        else fprintf(stderr, "[mow4mac] input script: unknown action %s\n", kind);
    }
    for (int i = 1; i < NACTS; i++)  // stable insertion sort by time
        for (int j = i; j > 0 && ACTS[j - 1].ms > ACTS[j].ms; j--) { Act t = ACTS[j]; ACTS[j] = ACTS[j - 1], ACTS[j - 1] = t; }
}
static void script_step(void) {  // main thread, from pump(): items due in the order given (times should ascend)
    if (NEXT_ACT < 0) script_load();
    uint32_t t = now_ms() - T0;
    while (NEXT_ACT < NACTS && ACTS[NEXT_ACT].ms <= t) {
        Act *a = &ACTS[NEXT_ACT++];
        // a late item (the game was busy) delays the rest, so a key/button release can't land in the same frame as its press
        for (int j = NEXT_ACT; j < NACTS; j++) ACTS[j].ms += t - a->ms;
        uint32_t h = MOUSE_HWND ? MOUSE_HWND : FOCUS ? FOCUS : HWND_LO;
        Win *w = win(h);
        uint32_t id = w && w->sdl ? SDL_GetWindowID(w->sdl) : 0;
        SDL_Event e;
        memset(&e, 0, sizeof e);
        int px, py;
        guest_to_pt(w, a->kind == 0 ? a->a : MX, a->kind == 0 ? a->b : MY, &px, &py);  // buttons/wheel: where the pointer is
        if (a->kind == 0) e.motion = (SDL_MouseMotionEvent){.type = SDL_MOUSEMOTION, .windowID = id, .which = INJ, .x = px, .y = py};
        else if (a->kind <= 2)
            e.button = (SDL_MouseButtonEvent){.type = a->kind == 1 ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP, .windowID = id, .which = INJ, .button = (uint8_t)a->a,
                                              .state = a->kind == 1, .clicks = (uint8_t)(a->b ? a->b : 1), .x = px, .y = py};
        else if (a->kind == 5) e.wheel = (SDL_MouseWheelEvent){.type = SDL_MOUSEWHEEL, .windowID = id, .which = INJ, .y = a->a};
        else {
            SDL_Scancode sc = SDL_SCANCODE_UNKNOWN;
            for (int i = 1; i < SDL_NUM_SCANCODES && !sc; i++) if (vk_of((SDL_Scancode)i) == (uint32_t)a->a) sc = (SDL_Scancode)i;
            e.key = (SDL_KeyboardEvent){.type = a->kind == 3 ? SDL_KEYDOWN : SDL_KEYUP, .windowID = id, .state = a->kind == 3,
                                        .keysym = {.scancode = sc, .sym = SDL_GetKeyFromScancode(sc), .unused = INJ}};
        }
        fprintf(stderr, "[mow4mac] input script t=%.2f s: %s %d,%d -> hwnd %#x\n", t / 1000.0,
                (const char *[]){"move", "down", "up", "keydown", "keyup", "wheel"}[a->kind], a->a, a->b, h);
        translate(&e);  // not SDL_PushEvent: sdl2-compat (SDL3) crashes on synthetic key/text events
        int vk = a->a;
        if (a->kind == 3 && ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9') || vk == ' ')) {  // the text a real key press types
            SDL_Event te;
            memset(&te, 0, sizeof te);
            te.text.type = SDL_TEXTINPUT, te.text.windowID = id, te.text.text[0] = (char)(vk >= 'A' && vk <= 'Z' ? vk + 32 : vk);
            te.text.text[31] = 1;
            translate(&te);
        }
    }
}
static void cursor_apply(void);
static void blits_apply(void);
static void pump(int wait_ms) {  // main thread only
    run_jobs();
    cursor_apply();
    blits_apply();
    script_step();
    SDL_Event e;
    if (wait_ms > 0 ? SDL_WaitEventTimeout(&e, wait_ms) : SDL_PollEvent(&e)) {
        translate(&e);
        while (SDL_PollEvent(&e)) translate(&e);
    }
    wake_check(NULL);
    timers();
}
static void put_msg(uint32_t p, const Msg *m) {
    wr32(p, m->hwnd), wr32(p + 4, m->msg), wr32(p + 8, m->wp), wr32(p + 12, m->lp), wr32(p + 16, m->time), wr32(p + 20, m->x), wr32(p + 24, m->y);
}
// GetMessageW(MSG *, hwnd, min, max): blocks; 0 for WM_QUIT. (Filters are ignored.)
static void sendmsg_selftest(CPU *c);
HOST_STDCALL(user32, GetMessageW, 16) {
    Msg m;
    int slot = cur_slot(c);
    sendmsg_selftest(c);
    for (serve_sent(c, slot); !take(slot, &m, 1); serve_sent(c, slot)) {
        if (is_main()) pump(5);
        else { timers(); wait_queue(slot, 10); }
    }
    put_msg(ARG(0), &m);
    ret_i32(c, m.msg != WM_QUIT);
}
HOST_STDCALL(user32, PeekMessageW, 20) {  // (MSG *, hwnd, min, max, PM_REMOVE 1)
    sendmsg_selftest(c);
    if (is_main()) pump(0); else timers();
    serve_sent(c, cur_slot(c));
    Msg m;
    int ok = take(cur_slot(c), &m, ARG(4) & 1);
    if (ok) put_msg(ARG(0), &m);
    ret_i32(c, ok);
}
HOST_STDCALL(user32, TranslateMessage, 4) { ret_i32(c, 0); }  // WM_CHAR comes from SDL text input already
HOST_STDCALL(user32, DispatchMessageW, 4) {
    uint32_t m = ARG(0), msg = rd32(m + 4);
    if (msg == WM_TIMER && rd32(m + 12)) {  // a TIMERPROC
        uint32_t a[4] = {rd32(m), WM_TIMER, rd32(m + 8), now_ms()};
        return ret_i32(c, call_guest(c, rd32(m + 12), 4, a));
    }
    ret_i32(c, wndproc_call(c, rd32(m), msg, rd32(m + 8), rd32(m + 12)));
}

// MOW4MAC_SENDMSG_TEST=1: at the main thread's first GetMessageW/PeekMessageW, a second guest thread sends to a window
// of the main thread (plain, and one whose handler sends back to the thread's own window while it waits), then both
// threads send to each other's window 200 times at once. Every handler must run on its window's owner.
enum { T_PING = 0x8001, T_NESTED = 0x8002, T_N = 200 };
static uint32_t T_A, T_B;  // windows of the main thread and of the test thread
static int T_WRONG, T_FAILS, T_MAIN_DONE, T_THREAD_DONE;
static uint32_t t_win(CPU *c, uint32_t proc) {
    for (int i = 0; i < MAX_WIN; i++)
        if (!WINS[i].used) { WINS[i] = (Win){.used = 1, .proc = proc, .owner = cur_slot(c)}; return HWND_LO + 4 * i; }
    return 0;
}
static void t_check(const char *what, int ok, uint32_t got) {
    fprintf(stderr, "[mow4mac] SendMessage test: %s: %s (%#x)\n", what, ok ? "ok" : "FAILED", got);
    __atomic_add_fetch(&T_FAILS, !ok, __ATOMIC_RELAXED);
}
static void t_proc(CPU *c) {  // LRESULT __stdcall (hwnd, msg, wp, lp)
    uint32_t hwnd = rd32(c->esp + 4), msg = rd32(c->esp + 8), wp = rd32(c->esp + 12);
    if (cur_slot(c) != win(hwnd)->owner) __atomic_add_fetch(&T_WRONG, 1, __ATOMIC_RELAXED);
    c->eax = msg == T_NESTED ? send_msg(c, T_B, T_PING, 7, 0) + 1 : 0x1234 + wp;
    c->esp += 4 + 16;
}
static void t_thread(CPU *c) {  // unsigned __stdcall start(void *)
    __atomic_store_n(&T_B, t_win(c, rt_thunk("mow4mac.dll", "user32_test_proc")), __ATOMIC_RELEASE);
    uint32_t r = send_msg(c, T_A, T_PING, 1, 0);
    t_check("thread -> main window, result back", r == 0x1235, r);
    r = send_msg(c, T_A, T_NESTED, 0, 0);
    t_check("thread -> main window whose handler sends back to the waiting thread", r == 0x1234 + 7 + 1, r);
    int bad = 0;
    for (uint32_t i = 0; i < T_N; i++) bad += send_msg(c, T_A, T_PING, i, 0) != 0x1234 + i;
    t_check("thread -> main window x200 while main -> thread window: results", !bad, bad);
    while (!__atomic_load_n(&T_MAIN_DONE, __ATOMIC_ACQUIRE)) serve_sent(c, cur_slot(c)), wait_queue(cur_slot(c), 1);
    __atomic_store_n(&T_THREAD_DONE, 1, __ATOMIC_RELEASE);
    c->eax = 0;
    c->esp += 4 + 4;
}
static void sendmsg_selftest(CPU *c) {
    static int done;
    if (done || !is_main() || !getenv("MOW4MAC_SENDMSG_TEST")) return;
    done = 1;
    rt_register_import("mow4mac.dll", "user32_test_proc", t_proc);
    rt_register_import("mow4mac.dll", "user32_test_thread", t_thread);
    T_A = t_win(c, rt_thunk("mow4mac.dll", "user32_test_proc"));
    CPU s = *c;
    c->esp -= 0x100;
    uint32_t h = call_guest(c, rt_thunk("kernel32.dll", "CreateThread"), 6, (uint32_t[]){0, 0, rt_thunk("mow4mac.dll", "user32_test_thread"), 0, 0, 0});
    while (!__atomic_load_n(&T_B, __ATOMIC_ACQUIRE)) serve_sent(c, cur_slot(c)), wait_queue(cur_slot(c), 1);
    int bad = 0;
    for (uint32_t i = 0; i < T_N; i++) bad += send_msg(c, T_B, T_PING, i, 0) != 0x1234 + i;
    t_check("main -> thread window x200 while thread -> main window: results", !bad, bad);
    __atomic_store_n(&T_MAIN_DONE, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&T_THREAD_DONE, __ATOMIC_ACQUIRE)) serve_sent(c, cur_slot(c)), wait_queue(cur_slot(c), 1);
    call_guest(c, rt_thunk("kernel32.dll", "WaitForSingleObject"), 2, (uint32_t[]){h, 0xffffffffu});
    call_guest(c, rt_thunk("kernel32.dll", "CloseHandle"), 1, (uint32_t[]){h});
    t_check("every handler ran on its window's owner thread", !T_WRONG, T_WRONG);
    WINS[(T_A - HWND_LO) / 4].used = WINS[(T_B - HWND_LO) / 4].used = 0;
    *c = s;
    fprintf(stderr, "[mow4mac] SendMessage test: %d failure(s)\n", T_FAILS);
}

// ---- cursor and mouse --------------------------------------------------------------------------------------
static int CURSOR_COUNT;
HOST_STDCALL(user32, ShowCursor, 4) {
    CURSOR_COUNT += ARG(0) ? 1 : -1;
    MAIN(SDL_ShowCursor(CURSOR_COUNT >= 0 ? SDL_ENABLE : SDL_DISABLE));
    ret_i32(c, (uint32_t)CURSOR_COUNT);
}
// The game's hardware cursor (eGUICursor.cpp: the attack/move/enter/... shapes): every change of shape it fills a
// 32x32 32-bit DIB section from its cursor texture, makes an icon with CreateIconIndirect and sets it with SetCursor
// (0x9f4ab0, each frame while the mouse is over its window, from the game's render thread). An icon is an SDL surface
// copied from that DIB (gdi in mow_stubs.c); the main thread turns it into an SDL color cursor and shows it in pump()
// (cursor_apply). Nothing here waits for the main thread: it may be blocked waiting for the calling thread (a first
// version with on_main deadlocked the menu, build/suite/out/200501_R_1). macOS shows it at 32x32 points.
uint32_t gdi_bitmap(uint32_t h, int32_t *w, int32_t *hgt);
uint32_t gdi_load_bmp(const char *path);
enum { ICON_LO = 0x30010, ICONS = 64 };
static struct { SDL_Surface *sf; SDL_Cursor *cur; int hx, hy, used, dead; } ICON[ICONS];
static pthread_mutex_t ICON_LOCK = PTHREAD_MUTEX_INITIALIZER;
static uint32_t ICON_WANT, ICON_SHOWN, NEXT_ICON;
static void cursor_apply(void) {  // main thread (pump)
    pthread_mutex_lock(&ICON_LOCK);
    uint32_t want = ICON_WANT;
    int w = (int)(want - ICON_LO) / 4;
    if (want != ICON_SHOWN) {
        if (want >= ICON_LO && w < ICONS && ICON[w].used) {
            if (!ICON[w].cur) ICON[w].cur = SDL_CreateColorCursor(ICON[w].sf, ICON[w].hx, ICON[w].hy);
            if (ICON[w].cur) SDL_SetCursor(ICON[w].cur);
        } else SDL_SetCursor(SDL_GetDefaultCursor());  // NULL (the splash) or a stock icon: the system arrow
        ICON_SHOWN = want;
    }
    for (int i = 0; i < ICONS; i++)  // destroyed icons, once not shown
        if (ICON[i].used && ICON[i].dead && ICON_SHOWN != ICON_LO + 4u * i) {
            if (ICON[i].cur) SDL_FreeCursor(ICON[i].cur);
            SDL_FreeSurface(ICON[i].sf);
            memset(&ICON[i], 0, sizeof ICON[i]);
        }
    pthread_mutex_unlock(&ICON_LOCK);
}
HOST_STDCALL(user32, SetCursor, 4) { ret_i32(c, __atomic_exchange_n(&ICON_WANT, ARG(0), __ATOMIC_RELAXED)); }
HOST_STDCALL(user32, LoadIconW, 8) { ret_i32(c, 0x30001); }
HOST_STDCALL(user32, LoadImageW, 24) {  // (instance, name, type, cx, cy, flags): a bitmap file (the splash) is loaded
    char name[1024] = "", hp[1024];
    uint32_t h = 0;
    if (ARG(2) == 0 && (ARG(5) & 0x10) && ARG(1) >= 0x10000 && utf16_to_utf8(ARG(1), name, sizeof name) && host_path(name, hp, sizeof hp))
        h = gdi_load_bmp(hp);  // IMAGE_BITMAP, LR_LOADFROMFILE
    if (ARG(2) == 0 && (ARG(5) & 0x10) && !h) fprintf(stderr, "[mow4mac] LoadImageW(%s): not loaded\n", name);
    ret_i32(c, h ? h : 0x30002);
}
HOST_STDCALL(user32, CreateIconIndirect, 4) {  // (ICONINFO *: fIcon, xHotspot, yHotspot, hbmMask, hbmColor)
    uint32_t ii = ARG(0);
    int32_t w, ht;
    uint32_t bits = gdi_bitmap(rd32(ii + 16), &w, &ht);
    if (!bits) return ret_i32(c, 0x30003);  // shortcut: a mask-only (monochrome) icon is not made
    int ah = ht < 0 ? -ht : ht, hx = (int)rd32(ii + 4), hy = (int)rd32(ii + 8);
    SDL_Surface *sf = SDL_CreateRGBSurfaceWithFormat(0, w, ah, 32, SDL_PIXELFORMAT_ARGB8888);
    if (!sf) return ret_i32(c, 0);
    for (int y = 0; y < ah; y++)  // a positive height is bottom-up
        memcpy((uint8_t *)sf->pixels + (size_t)y * sf->pitch, P(bits + (uint32_t)((ht < 0 ? y : ah - 1 - y) * w * 4)), (size_t)w * 4);
    pthread_mutex_lock(&ICON_LOCK);
    for (int k = 0; k < ICONS; k++) {
        int i = (int)(NEXT_ICON++ % ICONS);
        if (ICON[i].used) continue;
        ICON[i].sf = sf, ICON[i].hx = hx, ICON[i].hy = hy, ICON[i].used = 1;
        pthread_mutex_unlock(&ICON_LOCK);
        static int logged;
        if (!logged++) fprintf(stderr, "[mow4mac] cursor: game cursor %dx%d hot spot %d,%d\n", w, ah, hx, hy);
        return ret_i32(c, ICON_LO + 4 * i);
    }
    pthread_mutex_unlock(&ICON_LOCK);
    SDL_FreeSurface(sf);
    ret_i32(c, 0);
}
HOST_STDCALL(user32, DestroyIcon, 4) {
    int i = (int)(ARG(0) - ICON_LO) / 4;
    pthread_mutex_lock(&ICON_LOCK);
    if (ARG(0) >= ICON_LO && i < ICONS && ICON[i].used) ICON[i].dead = 1;  // freed by cursor_apply
    pthread_mutex_unlock(&ICON_LOCK);
    ret_i32(c, 1);
}
static Win *mouse_win(void) { Win *w = win(MOUSE_HWND); return w ? w : win(FOCUS); }  // MX/MY are relative to it
HOST_STDCALL(user32, GetCursorPos, 4) {  // screen pixels; ScreenToClient(hwnd) subtracts the same w->x, w->y
    Win *w = mouse_win();
    wr32(ARG(0), MX + (w ? w->x : 0)), wr32(ARG(0) + 4, MY + (w ? w->y : 0));
    ret_i32(c, 1);
}
HOST_STDCALL(user32, SetCursorPos, 8) {
    Win *w = mouse_win();
    static int n;
    if (n++ < 5) fprintf(stderr, "[mow4mac] SetCursorPos %d,%d\n", (int)ARG(0), (int)ARG(1));
    if (w) { MX = (int)ARG(0) - w->x, MY = (int)ARG(1) - w->y; int gx = MX, gy = MY; on_main(^{ int wx, wy; guest_to_pt(w, gx, gy, &wx, &wy); SDL_WarpMouseInWindow(w->sdl, wx, wy); }); }
    ret_i32(c, 1);
}
HOST_STDCALL(user32, ClipCursor, 4) {
    Win *w = win(FOCUS);
    static uint32_t last[4];
    uint32_t r[4] = {0};
    if (ARG(0)) for (int i = 0; i < 4; i++) r[i] = rd32(ARG(0) + 4 * i);
    if (memcmp(r, last, sizeof r)) memcpy(last, r, sizeof r), fprintf(stderr, "[mow4mac] ClipCursor %d,%d,%d,%d\n", r[0], r[1], r[2], r[3]);
    GRAB_WANT = ARG(0) != 0;
    // grab only while the window has the keyboard focus; FOCUS_GAINED re-applies it (translate())
    if (w) MAIN(SDL_SetWindowGrab(w->sdl, GRAB_WANT && (SDL_GetWindowFlags(w->sdl) & SDL_WINDOW_INPUT_FOCUS) ? SDL_TRUE : SDL_FALSE));
    ret_i32(c, 1);
}
HOST_STDCALL(user32, mouse_event, 20) {}
HOST_STDCALL(user32, GetDoubleClickTime, 0) { ret_i32(c, 500); }
HOST_STDCALL(user32, PtInRect, 12) {  // (RECT *, POINT by value)
    int32_t x = (int32_t)ARG(1), y = (int32_t)ARG(2), r = ARG(0);
    ret_i32(c, x >= (int32_t)rd32(r) && x < (int32_t)rd32(r + 8) && y >= (int32_t)rd32(r + 4) && y < (int32_t)rd32(r + 12));
}
HOST_STDCALL(user32, SetRect, 20) { put_rect(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4)); ret_i32(c, 1); }
HOST_STDCALL(user32, IsCharAlphaW, 4) { uint32_t ch = ARG(0) & 0xffff; ret_i32(c, (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || ch >= 0xC0); }
HOST_STDCALL(user32, IsCharAlphaNumericW, 4) { uint32_t ch = ARG(0) & 0xffff; ret_i32(c, (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || ch >= 0xC0); }

// ---- keyboard layout -----------------------------------------------------------------------------------------
HOST_STDCALL(user32, GetKeyboardLayout, 4) { ret_i32(c, 0x04090409); }
HOST_STDCALL(user32, GetKeyboardLayoutNameA, 4) { strcpy((char *)P(ARG(0)), "00000409"); ret_i32(c, 1); }
HOST_STDCALL(user32, MapVirtualKeyW, 8) {  // (code, MAPVK_VK_TO_VSC 0 / VSC_TO_VK 1 / VK_TO_CHAR 2 / VSC_TO_VK_EX 3)
    uint32_t code = ARG(0), t = ARG(1);
    if (t == 0) return ret_i32(c, scan_of(code));
    if (t == 2) return ret_i32(c, (code >= 'A' && code <= 'Z') || (code >= '0' && code <= '9') || code == ' ' ? code : 0);
    // VSC_TO_VK_EX tells left from right: the game (0x5bb5c0) maps VK_SHIFT's scan code through it and sets its SHIFT
    // modifier only from VK_LSHIFT/VK_RSHIFT, so returning VK_SHIFT here made every Shift binding dead
    if (t == 3) switch (code) {
        case 0x2A: return ret_i32(c, 0xA0); case 0x36: return ret_i32(c, 0xA1); case 0x1D: return ret_i32(c, 0xA2);
        case 0xE01D: return ret_i32(c, 0xA3); case 0x38: return ret_i32(c, 0xA4); case 0xE038: return ret_i32(c, 0xA5);
    }
    for (uint32_t vk = 1; vk < 256; vk++) if (scan_of(vk) == code && code && vk != 0x13) return ret_i32(c, vk);  // 0x45 is NumLock, not Pause
    ret_i32(c, 0);
}
// Hot keys (the game registers PrintScreen 0x2C as id 0x2710 = screenshot and Alt+F4 as 0x2711): a matching key press
// posts WM_HOTKEY (wParam id, lParam vk << 16 | MOD_ALT 1 / CONTROL 2 / SHIFT 4) instead of WM_KEYDOWN, as on Windows.
HOST_STDCALL(user32, RegisterHotKey, 16) {  // (hwnd, id, modifiers, vk)
    if (NHOTKEYS == 16) return ret_i32(c, 0);
    HOTKEYS[NHOTKEYS].hwnd = ARG(0), HOTKEYS[NHOTKEYS].id = ARG(1), HOTKEYS[NHOTKEYS].mods = ARG(2) & 7, HOTKEYS[NHOTKEYS].vk = ARG(3);
    NHOTKEYS++;
    ret_i32(c, 1);
}
HOST_STDCALL(user32, UnregisterHotKey, 8) {
    for (int i = 0; i < NHOTKEYS; i++)
        if (HOTKEYS[i].hwnd == ARG(0) && HOTKEYS[i].id == ARG(1)) { HOTKEYS[i] = HOTKEYS[--NHOTKEYS]; return ret_i32(c, 1); }
    ret_i32(c, 0);
}
// RegisterRawInputDevices(RAWINPUTDEVICE *, n, cbSize 12): usUsagePage, usUsage, dwFlags (RIDEV_REMOVE 1), hwndTarget
HOST_STDCALL(user32, RegisterRawInputDevices, 12) {
    for (uint32_t i = 0, d = ARG(0); i < ARG(1); i++, d += 12) {
        uint32_t page = rd16(d), usage = rd16(d + 2), tgt = rd32(d + 8) ? rd32(d + 8) : FOCUS ? FOCUS : HWND_LO;
        if (rd32(d + 4) & 1) tgt = 0;
        if (page == 1 && usage == 2) RAW_MOUSE = tgt;
        if (page == 1 && usage == 6) RAW_KBD = tgt;
    }
    ret_i32(c, 1);
}
// GetRawInputData(HRAWINPUT, RID_INPUT 0x10000003 / RID_HEADER 0x10000005, pData, pcbSize, cbSizeHeader 16)
HOST_STDCALL(user32, GetRawInputData, 20) {
    uint32_t h = ARG(0) - RAW_H, sz;
    if (h >= RAW_N || ARG(4) != 16 || !ARG(3)) { set_error(c, 6); return ret_i32(c, 0xffffffffu); }  // ERROR_INVALID_HANDLE
    const uint8_t *r = RAW[h];
    memcpy(&sz, r + 4, 4);
    if (ARG(1) == 0x10000005) sz = 16;
    if (!ARG(2)) { wr32(ARG(3), sz); return ret_i32(c, 0); }
    if (rd32(ARG(3)) < sz) { wr32(ARG(3), sz); set_error(c, 122); return ret_i32(c, 0xffffffffu); }  // ERROR_INSUFFICIENT_BUFFER
    memcpy(P(ARG(2)), r, sz);
    ret_i32(c, sz);
}

// ---- display metrics and monitors ---------------------------------------------------------------------------
HOST_STDCALL(user32, GetSystemMetrics, 4) {
    uint32_t w, h;
    screen_px(&w, &h);
    switch (ARG(0)) {
    case 0: case 78: return ret_i32(c, w);   // SM_CXSCREEN, SM_CXVIRTUALSCREEN
    case 1: case 79: return ret_i32(c, h);   // SM_CYSCREEN, SM_CYVIRTUALSCREEN
    case 16: return ret_i32(c, w);           // SM_CXFULLSCREEN
    case 17: return ret_i32(c, h);
    case 80: return ret_i32(c, 1);           // SM_CMONITORS
    case 36: case 37: return ret_i32(c, 4);  // SM_CXDOUBLECLK
    case 43: return ret_i32(c, 3);           // SM_CMOUSEBUTTONS
    case 19: return ret_i32(c, 1);           // SM_MOUSEPRESENT
    default: return ret_i32(c, 0);
    }
}
HOST_STDCALL(user32, MonitorFromWindow, 8) { ret_i32(c, 0x10001); }
HOST_STDCALL(user32, MonitorFromRect, 8) { ret_i32(c, 0x10001); }
HOST_STDCALL(user32, GetMonitorInfoW, 8) {  // MONITORINFO(EX): cbSize, rcMonitor, rcWork, dwFlags[, szDevice[32]]
    uint32_t mi = ARG(1), w, h;
    screen_px(&w, &h);
    put_rect(mi + 4, 0, 0, w, h);
    put_rect(mi + 20, 0, 0, w, h);
    wr32(mi + 36, 1);  // MONITORINFOF_PRIMARY
    if (rd32(mi) >= 104) utf8_to_utf16("\\\\.\\DISPLAY1", mi + 40, 32);
    ret_i32(c, 1);
}
// EnumDisplaySettingsW(device, mode index or ENUM_CURRENT_SETTINGS -1, DEVMODEW *): the current mode only.
HOST_STDCALL(user32, EnumDisplaySettingsW, 12) {
    if (ARG(1) != 0xffffffffu && ARG(1) != 0xfffffffeu && ARG(1) != 0) return ret_i32(c, 0);
    uint32_t d = ARG(2), w, h;
    screen_px(&w, &h);
    // DEVMODEW: dmDeviceName[32] 0, dmSize 68, dmFields 72, dmFormName[32] 102, dmBitsPerPel 168, dmPelsWidth 172,
    // dmPelsHeight 176, dmDisplayFlags 180, dmDisplayFrequency 184
    wr32(d + 168, 32);
    wr32(d + 172, w);
    wr32(d + 176, h);
    wr32(d + 184, 60);
    wr32(d + 72, rd32(d + 72) | 0x5C0000);  // DM_BITSPERPEL | DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY
    ret_i32(c, 1);
}
// SystemParametersInfoW(action, uiParam, pvParam, winini)
HOST_STDCALL(user32, SystemParametersInfoW, 16) {
    uint32_t a = ARG(0), p = ARG(2), w, h;
    screen_px(&w, &h);
    switch (a) {
    case 0x30: if (p) put_rect(p, 0, 0, w, h); break;            // SPI_GETWORKAREA
    case 0x68: if (p) wr32(p, 3); break;                         // SPI_GETWHEELSCROLLLINES
    case 0x3A: case 0x34: case 0x3B: if (p) memset(P(p), 0, 8); break; // sticky/toggle/filter keys: off
    default: if (p) wr32(p, 0);
    }
    ret_i32(c, 1);
}

// ---- painting, dialogs, message boxes ------------------------------------------------------------------------
// A window's DC is its hwnd + WINDC (the screen's: 0x40001). GDI blits into it land in the window's SDL surface
// (the splash window only: the game window is Metal's), drawn by the main thread (blits_apply).
enum { WINDC = 0x30000 };
HOST_STDCALL(user32, GetDC, 4) { ret_i32(c, win(ARG(0)) ? ARG(0) + WINDC : 0x40001); }
HOST_STDCALL(user32, ReleaseDC, 8) { ret_i32(c, 1); }
HOST_STDCALL(user32, BeginPaint, 8) {
    uint32_t dc = win(ARG(0)) ? ARG(0) + WINDC : 0x40001;
    memset(P(ARG(1)), 0, 64); wr32(ARG(1), dc);
    ret_i32(c, dc);
}
HOST_STDCALL(user32, EndPaint, 8) { ret_i32(c, 1); }
HOST_STDCALL(user32, InvalidateRect, 12) { ret_i32(c, 1); }
HOST_STDCALL(user32, FillRect, 12) { ret_i32(c, 1); }
HOST_STDCALL(user32, GetDlgItem, 8) { ret_i32(c, 0); }
HOST_STDCALL(user32, EndDialog, 8) { ret_i32(c, 1); }
// For gdi32 BitBlt/StretchBlt (mow_stubs.c): source rectangle of a 32-bit bitmap (bh < 0: top-down) into a window DC's
// rectangle, in guest pixels. Queued and drawn by the main thread in pump() (blits_apply), scaled to the window
// surface (points): the splash thread must not wait for the main thread, which is loading the game meanwhile.
static struct Blit { SDL_Surface *src; SDL_Window *win; SDL_Rect s, d; int gw, gh; struct Blit *next; } *BLITS;
static pthread_mutex_t BLIT_LOCK = PTHREAD_MUTEX_INITIALIZER;
void user32_blit(uint32_t dc, int dx, int dy, int dw, int dh, uint32_t bits, int32_t bw, int32_t bh, int sx, int sy, int sw, int sh) {
    Win *w = win(dc - WINDC);
    if (!w || dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0 || w->w <= 0 || w->h <= 0) return;
    int ah = bh < 0 ? -bh : bh;
    SDL_Surface *src = SDL_CreateRGBSurfaceWithFormat(0, bw, ah, 32, SDL_PIXELFORMAT_ARGB8888);
    if (!src) return;
    for (int y = 0; y < ah; y++)
        memcpy((uint8_t *)src->pixels + (size_t)y * src->pitch, P(bits + (uint32_t)((bh < 0 ? y : ah - 1 - y) * bw * 4)), (size_t)bw * 4);
    struct Blit *b = calloc(1, sizeof *b);
    *b = (struct Blit){src, w->sdl, {sx, sy, sw, sh}, {dx, dy, dw, dh}, w->w, w->h, NULL};
    pthread_mutex_lock(&BLIT_LOCK);
    b->next = BLITS, BLITS = b;
    pthread_mutex_unlock(&BLIT_LOCK);
}
static void blits_apply(void) {  // main thread (pump)
    pthread_mutex_lock(&BLIT_LOCK);
    struct Blit *b = BLITS;
    BLITS = NULL;
    pthread_mutex_unlock(&BLIT_LOCK);
    while (b) {
        struct Blit *n = b->next;
        SDL_Surface *ws = NULL;
        for (int i = 0; i < MAX_WIN; i++) if (WINS[i].used && WINS[i].sdl == b->win) ws = SDL_GetWindowSurface(b->win);  // still open
        int ok = 0;
        if (ws) {
            SDL_Rect d = {b->d.x * ws->w / b->gw, b->d.y * ws->h / b->gh, b->d.w * ws->w / b->gw, b->d.h * ws->h / b->gh};
            ok = SDL_BlitScaled(b->src, &b->s, ws, &d) == 0 && SDL_UpdateWindowSurface(b->win) == 0;
        }
        static int logged;
        if (!logged++) fprintf(stderr, "[mow4mac] GDI blit %dx%d into a window: %s\n", b->s.w, b->s.h, ok ? "shown" : SDL_GetError());
        SDL_FreeSurface(b->src), free(b);
        b = n;
    }
}
// MessageBoxW(hwnd, text, caption, type): the buttons of MB_OK..MB_RETRYCANCEL (type & 0xF), returning the IDxxx the
// user picks (the game's "Error creating filestream" box is Retry/Cancel and retries on anything but IDCANCEL).
HOST_STDCALL(user32, MessageBoxW, 16) {
    char t[2048], cap[256];
    wstr(ARG(1), t, sizeof t), wstr(ARG(2), cap, sizeof cap);
    fprintf(stderr, "[mow4mac] MessageBox \"%s\" (type %#x): %s\n", cap, ARG(3), t);
    static const struct { int n; int id[3]; const char *name[3]; } B[6] = {
        {1, {1}, {"OK"}}, {2, {1, 2}, {"OK", "Cancel"}}, {3, {3, 4, 5}, {"Abort", "Retry", "Ignore"}},
        {3, {6, 7, 2}, {"Yes", "No", "Cancel"}}, {2, {6, 7}, {"Yes", "No"}}, {2, {4, 2}, {"Retry", "Cancel"}}};
    int k = (ARG(3) & 0xF) < 6 ? (int)(ARG(3) & 0xF) : 0;
    SDL_MessageBoxButtonData bt[3];
    for (int i = 0; i < B[k].n; i++)
        bt[i] = (SDL_MessageBoxButtonData){(i == 0 ? SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT : 0) |
                    (B[k].id[i] == 2 ? SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT : 0), B[k].id[i], B[k].name[i]};
    SDL_MessageBoxData md = {(ARG(3) & 0xF0) == 0x10 ? SDL_MESSAGEBOX_ERROR : SDL_MESSAGEBOX_INFORMATION, NULL, cap, t, B[k].n, bt, NULL};
    __block int pick = -1;
    const SDL_MessageBoxData *mp = &md;
    if (getenv("MOW4MAC_INPUT_SCRIPT")) {  // a scripted test run: nobody answers; log and take the default below
    } else if (is_main()) MAIN(sdl_init(); SDL_ShowMessageBox(mp, &pick));
    else {
        // Another thread (the file-stream retry box can come from a loader thread): an SDL box would need the main
        // thread, which may be waiting for this one (its waits don't serve on_main jobs) -> deadlock. CFUserNotification
        // shows the alert from any thread.
        CFStringRef ct = CFStringCreateWithCString(NULL, cap, kCFStringEncodingUTF8), tt = CFStringCreateWithCString(NULL, t, kCFStringEncodingUTF8);
        CFStringRef b[3] = {NULL, NULL, NULL};
        for (int i = 0; i < B[k].n; i++) b[i] = CFStringCreateWithCString(NULL, B[k].name[i], kCFStringEncodingUTF8);
        CFOptionFlags r = 0;
        if (!CFUserNotificationDisplayAlert(0, (ARG(3) & 0xF0) == 0x10 ? kCFUserNotificationStopAlertLevel : kCFUserNotificationNoteAlertLevel,
                                            NULL, NULL, NULL, ct, tt, b[0], b[1], b[2], &r))
            pick = B[k].id[(r & 3) == kCFUserNotificationAlternateResponse ? 1 : (r & 3) == kCFUserNotificationOtherResponse ? 2 : 0];
        for (int i = 0; i < 3; i++) if (b[i]) CFRelease(b[i]);
        CFRelease(ct), CFRelease(tt);
    }
    // no answer (closed, failed): Cancel where there is one, else the first button
    if (pick < 0) pick = (k == 1 || k == 3 || k == 5) ? 2 : k == 4 ? 7 : B[k].id[0];
    ret_i32(c, (uint32_t)pick);
}

// ---- clipboard (CF_UNICODETEXT 13; global memory handles are guest pointers, kernel32_mow.c) ------------------------
HOST_STDCALL(user32, OpenClipboard, 4) { ret_i32(c, 1); }
HOST_STDCALL(user32, CloseClipboard, 0) { ret_i32(c, 1); }
// The game empties the clipboard before putting a (never filled) CF_BITMAP of every screenshot on it: keep the user's
// text; SetClipboardData(CF_UNICODETEXT) replaces it when the game really copies text.
HOST_STDCALL(user32, EmptyClipboard, 0) { ret_i32(c, 1); }
HOST_STDCALL(user32, SetClipboardData, 8) {
    char t[65536];
    if (ARG(0) == 13 && ARG(1) && utf16_to_utf8(ARG(1), t, sizeof t)) SDL_SetClipboardText(t);
    else if (ARG(0) == 1 && ARG(1)) SDL_SetClipboardText((const char *)P(ARG(1)));
    ret_i32(c, ARG(1));
}
HOST_STDCALL(user32, GetClipboardData, 4) {
    char *t = SDL_GetClipboardText();
    if (!t) return ret_i32(c, 0);
    uint32_t n = (uint32_t)strlen(t) + 1, g;
    if (ARG(0) == 13) { g = heap_alloc(2 * n); utf8_to_utf16(t, g, n); }
    else { g = heap_alloc(n); memcpy(P(g), t, n); }
    SDL_free(t);
    ret_i32(c, g);
}

// For waits elsewhere (kernel32_mow.c Sleep): let the main thread serve other threads' window calls meanwhile.
void user32_main_jobs(void) { if (is_main()) run_jobs(); }
