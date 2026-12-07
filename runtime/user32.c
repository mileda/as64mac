// USER32 on host SDL2 (x64, adapted from ~/mow4mac/runtime/sdl2_user32.c). Windows are SDL windows (Metal-capable,
// hidden until ShowWindow); HWNDs are small values. Coordinates the guest sees are backing pixels (Retina: 2x points),
// so the game renders at native resolution; SDL sizes and mouse positions are converted with user32_scale().
// The message queue is host-side, one per guest thread: GetMessageW pumps SDL events (main thread) into WM_* messages,
// timers add WM_TIMER, and DispatchMessageW/SendMessageW call the guest window procedure (a SendMessageW from another
// thread waits until the window's thread runs it in GetMessageW or in a SendMessageW of its own).
// Cocoa windows exist only on the main thread (the guest main thread runs on it): other threads hand their SDL window
// calls to it (on_main) and wait; it runs them whenever it pumps messages or blocks in a kernel wait (Sleep, WaitFor*,
// SRW / condition variable / InitOnce / critical section: kernel32_obj.h obj_main_jobs, set below).
// GDI (gdi32.m) draws into a window's DC through a backing buffer here (user32_dc_lock); the main thread shows it
// after EndPaint / ReleaseDC (paint_apply) and turns the game's icons into cursors (cursor_apply), without the drawing
// thread waiting for it (the splash thread paints while the main thread waits for the splash).
#define SDL_MAIN_HANDLED
#include <SDL.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <wctype.h>
#include <xlocale.h>

#include "gdi.h"
#include "hle.h"
#include "host.h"
#include "kernel32_obj.h"
#include "proc.h"
#include "user32.h"

locale_t nls_locale(void);  // kernel32_str.c

enum {
    WM_NULL = 0, WM_CREATE = 1, WM_DESTROY = 2, WM_MOVE = 3, WM_SIZE = 5, WM_ACTIVATE = 6, WM_SETFOCUS = 7,
    WM_KILLFOCUS = 8, WM_PAINT = 0xF, WM_CLOSE = 0x10, WM_QUIT = 0x12, WM_ERASEBKGND = 0x14, WM_SHOWWINDOW = 0x18,
    WM_ACTIVATEAPP = 0x1C, WM_SETCURSOR = 0x20, WM_GETMINMAXINFO = 0x24, WM_WINDOWPOSCHANGED = 0x47, WM_NCCREATE = 0x81, WM_NCDESTROY = 0x82,
    WM_INPUT = 0xFF, WM_KEYDOWN = 0x100, WM_KEYUP = 0x101, WM_CHAR = 0x102, WM_SYSKEYDOWN = 0x104, WM_SYSKEYUP = 0x105,
    WM_TIMER = 0x113, WM_MOUSEMOVE = 0x200, WM_LBUTTONDOWN = 0x201, WM_RBUTTONDOWN = 0x204, WM_MBUTTONDOWN = 0x207,
    WM_MOUSEWHEEL = 0x20A, WM_XBUTTONDOWN = 0x20B, WM_HOTKEY = 0x312, WM_INPUTLANGCHANGE = 0x51,
};
enum { GWL_HINSTANCE = -6, GWL_ID = -12, GWL_STYLE = -16, GWL_EXSTYLE = -20, GWL_USERDATA = -21 };
enum { WS_VISIBLE = 0x10000000, WS_CAPTION = 0x00C00000, WS_THICKFRAME = 0x00040000 };
enum { ERROR_INVALID_HANDLE = 6, ERROR_NOT_ENOUGH_MEMORY = 8, ERROR_INSUFFICIENT_BUFFER = 122, ERROR_CANNOT_FIND_WND_CLASS = 1407,
       ERROR_NOT_ENOUGH_QUOTA = 1816 };
#define EXE_BASE 0x140000000ull

// ---- main thread ----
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
    obj_signal();  // a main thread in WaitFor* looks at once instead of at its next slice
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
static void cursor_apply(void), paint_apply(void);
static void main_tick(void) { run_jobs(), cursor_apply(), paint_apply(); }  // main thread only
int user32_main_jobs(void) {
    if (!is_main()) return 0;
    main_tick();
    return 1;
}
__attribute__((constructor)) static void main_jobs_hook(void) { obj_main_jobs = main_tick; }
#define MAIN(call) on_main(^{ call; })
static int cur_slot(CPU *c) { return (int)((rd64(c->gs_base + TEB_TID) - THREAD_TID(0)) / 4); }

// ---- display ----
static double SCALE;
double user32_scale(void) {
    if (!SCALE) {
        CGDisplayModeRef m = CGDisplayCopyDisplayMode(CGMainDisplayID());
        SCALE = m && CGDisplayModeGetWidth(m) ? (double)CGDisplayModeGetPixelWidth(m) / CGDisplayModeGetWidth(m) : 1.0;
        if (m) CGDisplayModeRelease(m);
        if (SCALE < 1) SCALE = 1;
    }
    return SCALE;
}
static void screen_px(uint32_t *w, uint32_t *h) {
    CGDisplayModeRef m = CGDisplayCopyDisplayMode(CGMainDisplayID());
    *w = m ? (uint32_t)CGDisplayModeGetPixelWidth(m) : 1920;
    *h = m ? (uint32_t)CGDisplayModeGetPixelHeight(m) : 1080;
    if (m) CGDisplayModeRelease(m);
}
static int px2pt(int v) { return (int)(v / user32_scale() + 0.5); }
static int pt2px(int v) { return (int)(v * user32_scale() + 0.5); }
static void sdl_init(void);
// The work area (MONITORINFO.rcWork, SPI_GETWORKAREA): the main display less the menu bar and the Dock, as Windows
// leaves out the taskbar (AS64's "windowed borderless" mode fills it).
static void work_px(int *l, int *t, int *r, int *b) {
    __block SDL_Rect u = {0, 0, 0, 0};
    __block int ok = 0;
    MAIN(sdl_init(); ok = SDL_GetDisplayUsableBounds(0, &u) == 0 && u.w > 0 && u.h > 0);
    if (!ok) {
        uint32_t w, h;
        screen_px(&w, &h);
        *l = *t = 0, *r = (int)w, *b = (int)h;
        return;
    }
    *l = pt2px(u.x), *t = pt2px(u.y), *r = pt2px(u.x + u.w), *b = pt2px(u.y + u.h);
}

static int GRAB_WANT;  // the game asked ClipCursor to confine the mouse
static void layout_changed(void);
static void sdl_init(void) {
    static int done;
    if (done) return;
    done = 1;
    SDL_SetMainReady();
    SDL_SetHint(SDL_HINT_VIDEO_HIGHDPI_DISABLED, "0");
    SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1");
    SDL_SetHint(SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES, "0");  // FULLSCREEN_DESKTOP = a borderless window over the menu bar
    if (SDL_InitSubSystem(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) fprintf(stderr, "[as64mac] SDL_Init: %s\n", SDL_GetError());
    else mac_menu_install();  // SDL made the app menu
    user32_layout_load(NULL), mac_kbd_watch(layout_changed);
}

// ---- window classes and windows ----
typedef struct { char name[128]; uint64_t proc, icon, cursor, brush; uint32_t style; } Class;
static Class CLASSES[64];
static int NCLASSES;
typedef struct {
    int used;
    SDL_Window *sdl;
    uint64_t proc, userdata;
    uint32_t style, exstyle, id, cls_style;
    int x, y, w, h;  // guest pixels (client area == window: no frame)
    int visible;
    int fullscreen;  // a fullscreen swap chain's window: covers the display at any client size
    int dxgi;        // a swap chain draws in it (user32_metal_layer): Option+Enter toggles fullscreen
    uint8_t winpos[40];  // WM_WINDOWPOSCHANGED's WINDOWPOS (posted: lives with the window)
    int owner;       // thread slot whose message queue gets this window's messages
    uint64_t brush;  // the class background brush (WM_ERASEBKGND in BeginPaint)
    uint32_t *px;    // GDI drawing (DCLOCK): pw x ph top-down ARGB, shown when dirty
    int pw, ph, dirty;
} Win;
enum { HWND_LO = 0x00010010, MAX_WIN = 64 };
static Win WINS[MAX_WIN];
static pthread_mutex_t DCLOCK = PTHREAD_MUTEX_INITIALIZER;  // the windows' GDI buffers (px, pw, ph, dirty)
static Win *win(uint64_t h) {
    if (h < HWND_LO || (h - HWND_LO) % 4 || (h - HWND_LO) / 4 >= MAX_WIN) return NULL;
    Win *w = &WINS[(h - HWND_LO) / 4];
    return w->used ? w : NULL;
}
static uint64_t hwnd_of_sdl(uint32_t sdl_id) {
    for (int i = 0; i < MAX_WIN; i++)
        if (WINS[i].used && WINS[i].sdl && SDL_GetWindowID(WINS[i].sdl) == sdl_id) return HWND_LO + 4 * (uint64_t)i;
    return 0;
}
struct SDL_Window *user32_sdl_window(uint64_t h) { Win *w = win(h); return w ? w->sdl : NULL; }
void *user32_metal_layer(uint64_t h) {  // a new SDL Metal view on the window (main thread), its CAMetalLayer
    Win *w = win(h);
    __block void *layer = NULL;
    if (w) w->dxgi = 1, MAIN(SDL_MetalView v = SDL_Metal_CreateView(w->sdl); layer = v ? SDL_Metal_GetLayer(v) : NULL);
    return layer;
}

// LRESULT WndProc(HWND, UINT, WPARAM, LPARAM)
static uint64_t wndproc_call(CPU *c, uint64_t hwnd, uint32_t msg, uint64_t wp, uint64_t lp) {
    Win *w = win(hwnd);
    if (!w || !w->proc) return 0;
    uint64_t a[4] = {hwnd, msg, wp, lp};
    return call_guest(c, w->proc, 4, a);
}
static uint64_t send_msg(CPU *c, uint64_t hwnd, uint32_t msg, uint64_t wp, uint64_t lp);
static void apply_resizable(CPU *c, uint64_t hwnd, Win *w);
static int post(uint64_t hwnd, uint32_t msg, uint64_t wp, uint64_t lp);
static uint64_t FOCUS, CAPTURE, MOUSE_HWND;  // MOUSE_HWND: the window the mouse was last over
static struct { uint64_t hwnd; uint32_t id, mods, vk; } HOTKEYS[16];  // RegisterHotKey
static int NHOTKEYS;

static void wstr(uint64_t ws, char *out, size_t n) {  // a class or window name: a string, or an atom (< 0x10000)
    if (!ws) { out[0] = 0; return; }
    if (ws < 0x10000) { snprintf(out, n, "#%u", (unsigned)ws); return; }
    if (!utf16_to_utf8(ws, out, n)) out[0] = 0;
}

// RegisterClassW(WNDCLASSW *): x64 layout style @0, lpfnWndProc @8, cbClsExtra @16, cbWndExtra @20, hInstance @24,
// hIcon @32, hCursor @40, hbrBackground @48, lpszMenuName @56, lpszClassName @64.
HOST(user32, RegisterClassW) {
    uint64_t wc = ARG(0);
    if (NCLASSES == 64) {
        fprintf(stderr, "[as64mac] RegisterClassW: all 64 class slots in use\n");
        return set_last_error(c, ERROR_NOT_ENOUGH_MEMORY), ret_i32(c, 0);
    }
    Class *k = &CLASSES[NCLASSES];
    wstr(rd64(wc + 64), k->name, sizeof k->name);
    k->style = rd32(wc), k->proc = rd64(wc + 8), k->icon = rd64(wc + 32), k->cursor = rd64(wc + 40), k->brush = rd64(wc + 48);
    ret_i32(c, 0xC000 + NCLASSES++);  // an atom
}

// CreateWindowExW(exstyle, class, title, style, x, y, w, h, parent, menu, instance, param)
HOST(user32, CreateWindowExW) {
    char cls[128], title[256];
    wstr(ARG(1), cls, sizeof cls);
    wstr(ARG(2), title, sizeof title);
    Class *k = NULL;
    for (int i = 0; i < NCLASSES && !k; i++)
        if (!strcasecmp(CLASSES[i].name, cls) || (ARG(1) < 0x10000 && ARG(1) == 0xC000u + (unsigned)i)) k = &CLASSES[i];
    int slot = -1;
    for (int i = 0; i < MAX_WIN && slot < 0; i++) if (!WINS[i].used) slot = i;
    if (!k || slot < 0) {
        fprintf(stderr, "[as64mac] CreateWindowExW(%s): %s\n", cls, !k ? "no such class" : "all 64 window slots in use");
        return set_last_error(c, !k ? ERROR_CANNOT_FIND_WND_CLASS : ERROR_NOT_ENOUGH_MEMORY), ret_i64(c, 0);
    }
    MAIN(sdl_init());
    uint32_t style = (uint32_t)ARG(3), exstyle = (uint32_t)ARG(0);
    int x = (int)ARG(4), y = (int)ARG(5), w = (int)ARG(6), h = (int)ARG(7);
    if (x == (int)0x80000000) x = 0, y = 0;  // CW_USEDEFAULT
    if (w == (int)0x80000000 || w <= 0) w = 1280, h = 720;
    Win *wn = &WINS[slot];
    memset(wn, 0, sizeof *wn);
    wn->used = 1, wn->proc = k->proc, wn->style = style, wn->exstyle = exstyle, wn->cls_style = k->style;
    wn->x = x, wn->y = y, wn->w = w, wn->h = h, wn->owner = cur_slot(c), wn->brush = k->brush;
    const char *tp = title;
    int px = x == 0 && y == 0 ? SDL_WINDOWPOS_CENTERED : px2pt(x), py = x == 0 && y == 0 ? SDL_WINDOWPOS_CENTERED : px2pt(y);
    int pw = px2pt(w), ph = px2pt(h);
    uint32_t flags = SDL_WINDOW_HIDDEN | SDL_WINDOW_ALLOW_HIGHDPI | SDL_WINDOW_METAL | (style & WS_CAPTION ? 0 : SDL_WINDOW_BORDERLESS);
    __block SDL_Window *made = NULL;
    MAIN(made = SDL_CreateWindow(tp, px, py, pw, ph, flags));
    wn->sdl = made;
    if (!wn->sdl) { fprintf(stderr, "[as64mac] SDL_CreateWindow: %s\n", SDL_GetError()); wn->used = 0; return ret_i64(c, 0); }
    uint64_t hwnd = HWND_LO + 4 * (uint64_t)slot;
    fprintf(stderr, "[as64mac] window %#llx \"%s\" class %s %dx%d style %#x\n", (unsigned long long)hwnd, title, cls, w, h, style);
    // CREATESTRUCTW (x64): lpCreateParams @0, hInstance @8, hMenu @16, hwndParent @24, cy @32, cx @36, y @40, x @44,
    // style @48, lpszName @56, lpszClass @64, dwExStyle @72
    uint8_t cs[80] = {0};
    uint64_t p = (uint64_t)(uintptr_t)cs;
    wr64(p, ARG(11)), wr64(p + 8, ARG(10)), wr64(p + 16, ARG(9)), wr64(p + 24, ARG(8));
    wr32(p + 32, (uint32_t)h), wr32(p + 36, (uint32_t)w), wr32(p + 40, (uint32_t)y), wr32(p + 44, (uint32_t)x), wr32(p + 48, style);
    wr64(p + 56, ARG(2)), wr64(p + 64, ARG(1)), wr32(p + 72, exstyle);
    wndproc_call(c, hwnd, WM_NCCREATE, 0, p);
    if ((int64_t)wndproc_call(c, hwnd, WM_CREATE, 0, p) == -1) { MAIN(SDL_DestroyWindow(wn->sdl)); wn->used = 0; return ret_i64(c, 0); }
    wndproc_call(c, hwnd, WM_SIZE, 0, (uint64_t)((uint32_t)h << 16 | ((uint32_t)w & 0xffff)));
    if (style & WS_THICKFRAME) apply_resizable(c, hwnd, wn);
    if (style & WS_VISIBLE) { MAIN(SDL_ShowWindow(wn->sdl)); wn->visible = 1; }
    ret_i64(c, hwnd);
}
HOST(user32, DestroyWindow) {
    Win *w = win(ARG(0));
    if (!w) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    wndproc_call(c, ARG(0), WM_DESTROY, 0, 0);
    wndproc_call(c, ARG(0), WM_NCDESTROY, 0, 0);
    SDL_Window *s = w->sdl;
    pthread_mutex_lock(&DCLOCK);  // not held across MAIN: the main thread takes it in paint_apply
    free(w->px), w->px = NULL, w->dirty = 0;
    pthread_mutex_unlock(&DCLOCK);
    MAIN(SDL_DestroyWindow(s));
    w->used = 0;
    if (FOCUS == ARG(0)) FOCUS = 0;
    ret_i32(c, 1);
}
HOST(user32, ShowWindow) {  // (hwnd, SW_*): SW_HIDE 0, SW_MINIMIZE 6/2/7 (minimize variants); returns: was visible
    Win *w = win(ARG(0));
    if (!w) return ret_i32(c, 0);
    int was = w->visible;
    uint64_t sw = ARG(1);
    SDL_Window *s = w->sdl;
    if (sw == 0) MAIN(SDL_HideWindow(s)), w->visible = 0;
    else if (sw == 6 || sw == 2 || sw == 7) MAIN(SDL_MinimizeWindow(s));
    else {
        MAIN(SDL_ShowWindow(s); SDL_RaiseWindow(s));
        w->visible = 1;
        // Showing a top-level window activates it on Windows, whatever macOS does with the focus (mow4mac: the game
        // waited for WM_ACTIVATE when started in the background).
        if (!was) {
            FOCUS = ARG(0);
            send_msg(c, ARG(0), WM_ACTIVATE, 1, 0), send_msg(c, ARG(0), WM_SETFOCUS, 0, 0);
            post(ARG(0), WM_PAINT, 0, 0);
        }
    }
    ret_i32(c, was);
}
HOST(user32, UpdateWindow) { ret_i32(c, win(ARG(0)) != NULL); }
// TODO 75: a window of the game's first copy (g_singleInstance ActivateFirst in a second copy): an HWND in this copy's
// range that names no window here, while another copy holds the instance mapping (kernel32_obj.c foreign_instance_pid).
int foreign_instance_pid(void);
// the Objective-C runtime by hand: <objc/runtime.h>'s Class clashes with this file's
void *objc_getClass(const char *), *sel_registerName(const char *);
void objc_msgSend(void);
static int foreign_window(uint64_t h) {
    return !win(h) && h >= HWND_LO && !((h - HWND_LO) % 4) && (h - HWND_LO) / 4 < MAX_WIN ? foreign_instance_pid() : 0;
}
HOST(user32, IsWindow) { ret_i32(c, win(ARG(0)) != NULL || foreign_window(ARG(0))); }
HOST(user32, IsIconic) { Win *w = win(ARG(0)); ret_i32(c, w && (SDL_GetWindowFlags(w->sdl) & SDL_WINDOW_MINIMIZED)); }
HOST(user32, SetWindowTextW) {
    Win *w = win(ARG(0));
    char t[512];
    const char *tp = t;
    if (w && ARG(1) && utf16_to_utf8(ARG(1), t, sizeof t)) { SDL_Window *s = w->sdl; MAIN(SDL_SetWindowTitle(s, tp)); }
    ret_i32(c, w != NULL);
}
// The client area becomes w x h guest pixels; WM_SIZE is sent to the window procedure (on the window's thread).
// A display-sized client (the game's "windowed fullscreen") must cover the display: a plain window is pushed below
// the menu bar by macOS, so SDL's desktop fullscreen is used (mow4mac); other sizes stay windowed, unless a fullscreen
// swap chain owns the window: then the smaller back buffer is stretched over the display.
void user32_set_client_size(CPU *c, uint64_t hwnd, int cw, int ch) {
    Win *w = win(hwnd);
    if (!w || cw <= 0 || ch <= 0) return;
    w->w = cw, w->h = ch;
    SDL_Window *sw = w->sdl;
    uint32_t dw, dh;
    screen_px(&dw, &dh);
    int full = ((uint32_t)cw == dw && (uint32_t)ch == dh) || w->fullscreen;
    if (full) w->x = w->y = 0;
    MAIN(SDL_SetWindowFullscreen(sw, full ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0); if (!full) SDL_SetWindowSize(sw, px2pt(cw), px2pt(ch)));
    send_msg(c, hwnd, WM_SIZE, 0, (uint64_t)((uint32_t)ch << 16 | ((uint32_t)cw & 0xffff)));
}
void user32_set_fullscreen(uint64_t hwnd, int on) {  // IDXGISwapChain::SetFullscreenState: cover the display or not
    Win *w = win(hwnd);
    if (!w || w->fullscreen == !!on) return;
    w->fullscreen = !!on;
    uint32_t dw, dh;
    screen_px(&dw, &dh);
    int full = on || ((uint32_t)w->w == dw && (uint32_t)w->h == dh), cw = w->w, ch = w->h;
    if (full) w->x = w->y = 0;
    SDL_Window *sw = w->sdl;
    MAIN(SDL_SetWindowFullscreen(sw, full ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0); if (!full) SDL_SetWindowSize(sw, px2pt(cw), px2pt(ch)));
}
int user32_fullscreen_client(uint64_t hwnd, int *cw, int *ch) {
    Win *w = win(hwnd);
    if (!w || !w->fullscreen) return 0;
    *cw = w->w, *ch = w->h;
    return 1;
}
// SetWindowPos(hwnd, after, x, y, cx, cy, flags): SWP_NOSIZE 1, SWP_NOMOVE 2, SWP_SHOWWINDOW 0x40, SWP_HIDEWINDOW 0x80
HOST(user32, SetWindowPos) {
    Win *w = win(ARG(0));
    if (!w) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    uint32_t fl = (uint32_t)ARG(6);
    SDL_Window *s = w->sdl;
    if (!(fl & 2)) { w->x = (int)ARG(2), w->y = (int)ARG(3); int x = px2pt(w->x), y = px2pt(w->y); MAIN(SDL_SetWindowPosition(s, x, y)); }
    if (!(fl & 1) && (int)ARG(4) > 0 && (int)ARG(5) > 0) user32_set_client_size(c, ARG(0), (int)ARG(4), (int)ARG(5));
    if (fl & 0x40) MAIN(SDL_ShowWindow(s)), w->visible = 1;
    if (fl & 0x80) MAIN(SDL_HideWindow(s)), w->visible = 0;
    ret_i32(c, 1);
}
static void put_rect(uint64_t r, int l, int t, int rt, int b) { wr32(r, (uint32_t)l), wr32(r + 4, (uint32_t)t), wr32(r + 8, (uint32_t)rt), wr32(r + 12, (uint32_t)b); }
// WS_THICKFRAME: the user may resize the window by its border (SDL resizable); the least size is what the window
// procedure answers to WM_GETMINMAXINFO (ptMinTrackSize; AS64: a 1280x720 client), as Windows asks it. The new size
// reaches the game as WM_SIZE (SDL_WINDOWEVENT_SIZE_CHANGED).
static void apply_resizable(CPU *c, uint64_t hwnd, Win *w) {
    SDL_Window *s = w->sdl;
    int on = !!(w->style & WS_THICKFRAME);
    if (on) {
        uint8_t mmi[40] = {0};  // MINMAXINFO: ptReserved, ptMaxSize, ptMaxPosition, ptMinTrackSize @24, ptMaxTrackSize @32
        send_msg(c, hwnd, WM_GETMINMAXINFO, 0, (uint64_t)(uintptr_t)mmi);
        int mw = (int)rd32((uint64_t)(uintptr_t)mmi + 24), mh = (int)rd32((uint64_t)(uintptr_t)mmi + 28);
        if (mw > 0 && mh > 0) MAIN(SDL_SetWindowMinimumSize(s, px2pt(mw), px2pt(mh)));
    }
    MAIN(SDL_SetWindowResizable(s, on ? SDL_TRUE : SDL_FALSE));
}
HOST(user32, GetClientRect) {
    Win *w = win(ARG(0));
    if (!w) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    put_rect(ARG(1), 0, 0, w->w, w->h);
    ret_i32(c, 1);
}
HOST(user32, AdjustWindowRect) { ret_i32(c, 1); }  // macOS draws frames outside the content: the client is the window
HOST(user32, ClientToScreen) {
    Win *w = win(ARG(0));
    if (w) wr32(ARG(1), rd32(ARG(1)) + (uint32_t)w->x), wr32(ARG(1) + 4, rd32(ARG(1) + 4) + (uint32_t)w->y);
    ret_i32(c, w != NULL);
}
HOST(user32, ScreenToClient) {
    Win *w = win(ARG(0));
    if (w) wr32(ARG(1), rd32(ARG(1)) - (uint32_t)w->x), wr32(ARG(1) + 4, rd32(ARG(1) + 4) - (uint32_t)w->y);
    ret_i32(c, w != NULL);
}
HOST(user32, MapWindowPoints) {  // (from, to, POINT *, count) -> MAKELONG(dx, dy)
    Win *a = win(ARG(0)), *b = win(ARG(1));
    int dx = (a ? a->x : 0) - (b ? b->x : 0), dy = (a ? a->y : 0) - (b ? b->y : 0);
    for (uint64_t i = 0, p = ARG(2); i < (uint32_t)ARG(3); i++, p += 8)
        wr32(p, rd32(p) + (uint32_t)dx), wr32(p + 4, rd32(p + 4) + (uint32_t)dy);
    ret_i32(c, (uint32_t)dy << 16 | ((uint32_t)dx & 0xffff));
}
// GetWindowLongW/SetWindowLongW: the 32-bit fields (the window procedure and user data are pointer-sized on x64 and
// need GetWindowLongPtrW, which as64.exe doesn't import).
HOST(user32, GetWindowLongW) {
    Win *w = win(ARG(0));
    if (!w) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    switch ((int32_t)ARG(1)) {
    case GWL_STYLE: return ret_i32(c, w->style | (w->visible ? WS_VISIBLE : 0));
    case GWL_EXSTYLE: return ret_i32(c, w->exstyle);
    case GWL_ID: return ret_i32(c, w->id);
    case GWL_USERDATA: return ret_i32(c, (uint32_t)w->userdata);
    case GWL_HINSTANCE: return ret_i32(c, (uint32_t)EXE_BASE);
    default: return set_last_error(c, 1413 /* ERROR_INVALID_INDEX */), ret_i32(c, 0);
    }
}
// ---- the ANSI and enumeration calls mss64.dll makes to find the game's main window (Miles' AIL_HWND: the top-level window
// of this process that is not owned and not a child, else the active, else the foreground one). The windows here are all
// top-level and unowned.
// shortcut: slot order stands in for the z-order (as in WindowFromPoint), upgrade with a z-order if overlapping
// windows appear.
HOST(user32, GetWindowLongA) { host_user32_GetWindowLongW(c, sp); }
// GetWindowLongPtrA(hwnd, index): the pointer-sized fields too (GWLP_WNDPROC -4, GWLP_HWNDPARENT -8: no owners here)
HOST(user32, GetWindowLongPtrA) {
    Win *w = win(ARG(0));
    if (!w) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i64(c, 0);
    switch ((int32_t)ARG(1)) {
    case -4: return ret_i64(c, w->proc);
    case -8: return ret_i64(c, 0);
    case GWL_HINSTANCE: return ret_i64(c, EXE_BASE);
    case GWL_USERDATA: return ret_i64(c, w->userdata);
    default: return host_user32_GetWindowLongW(c, sp);
    }
}
static uint64_t win_from(int i, int step) {  // the first used slot from i on, stepping by step (+1 / -1); 0 if none
    for (; i >= 0 && i < MAX_WIN; i += step)
        if (WINS[i].used) return HWND_LO + 4 * (uint64_t)i;
    return 0;
}
HOST(user32, GetTopWindow) { ret_i64(c, ARG(0) ? 0 : win_from(0, 1)); }  // a window's children: none here
// GetWindow(hwnd, GW_HWNDFIRST 0 / LAST 1 / NEXT 2 / PREV 3 / OWNER 4 / CHILD 5 / ENABLEDPOPUP 6)
HOST(user32, GetWindow) {
    if (!win(ARG(0))) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i64(c, 0);
    int i = (int)((ARG(0) - HWND_LO) / 4);
    switch ((uint32_t)ARG(1)) {
    case 0: return ret_i64(c, win_from(0, 1));
    case 1: return ret_i64(c, win_from(MAX_WIN - 1, -1));
    case 2: return ret_i64(c, win_from(i + 1, 1));
    case 3: return ret_i64(c, win_from(i - 1, -1));
    default: return ret_i64(c, 0);  // no owners, children or popups
    }
}
// GetWindowThreadProcessId(hwnd, &pid) -> the creating thread's id (the thread whose queue gets its messages)
HOST(user32, GetWindowThreadProcessId) {
    Win *w = win(ARG(0));
    if (!w) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    if (ARG(1)) wr32(ARG(1), GUEST_PID);
    ret_i32(c, THREAD_TID(w->owner));
}
HOST(user32, GetActiveWindow) { ret_i64(c, win(FOCUS) ? FOCUS : 0); }
HOST(user32, GetForegroundWindow) { ret_i64(c, win(FOCUS) && SDL_GetKeyboardFocus() ? FOCUS : 0); }

// wsprintfA(out, format, ...) -> characters written. Windows' own small printf: flags - 0 #, width, precision, size
// prefixes l h I64 I32, types c C d i u x X s S p; no floats; at most 1024 bytes with the NUL (Miles' driver and error
// text). A type it doesn't know is copied as itself, as Windows does. Arguments: 8-byte slots after the format.
int wsprintf_a(CPU *c, uint64_t sp, char *out, const char *f, int first) {
    int n = 0, k = first;
    enum { MAX = 1024 };
    for (; *f && n < MAX - 1; f++) {
        if (*f != '%') { out[n++] = *f; continue; }
        f++;
        if (*f == '%') { out[n++] = '%'; continue; }
        char spec[32] = "%";
        int sl = 1;
        while (strchr("-0#", *f) && sl < 8) spec[sl++] = *f++;
        while (*f >= '0' && *f <= '9' && sl < 16) spec[sl++] = *f++;
        if (*f == '.') { spec[sl++] = *f++; while (*f >= '0' && *f <= '9' && sl < 24) spec[sl++] = *f++; }
        int wide = 0, big = 0;
        if (*f == 'l') wide = 1, f++;
        else if (*f == 'h') wide = -1, f++;
        else if (!strncmp(f, "I64", 3)) big = 1, f += 3;
        else if (!strncmp(f, "I32", 3)) f += 3;
        char t[1024];
        uint64_t v = ARG(k);
        switch (*f) {
        case 'c': case 'C': {
            int w = *f == 'C' ? wide >= 0 : wide > 0;  // C: wide unless h
            char ch[8] = {(char)(w && (uint16_t)v > 127 ? '?' : (char)v), 0};
            k++, spec[sl++] = 's', spec[sl] = 0;
            snprintf(t, sizeof t, spec, ch);
            break;
        }
        case 'd': case 'i': case 'u': case 'x': case 'X':
            k++;
            if (big) spec[sl++] = 'l', spec[sl++] = 'l';
            spec[sl++] = *f == 'i' ? 'd' : *f, spec[sl] = 0;
            if (big) snprintf(t, sizeof t, spec, (unsigned long long)v);
            else if (*f == 'd' || *f == 'i') snprintf(t, sizeof t, spec, wide < 0 ? (int)(int16_t)v : (int)(int32_t)v);
            else snprintf(t, sizeof t, spec, wide < 0 ? (unsigned)(uint16_t)v : (unsigned)(uint32_t)v);
            break;
        case 'p':
            k++;
            snprintf(t, sizeof t, "%016llX", (unsigned long long)v);
            break;
        case 's': case 'S': {
            int w = *f == 'S' ? wide >= 0 : wide > 0;
            char u[1024];
            const char *str = !v ? "(null)" : w ? (utf16_to_utf8(v, u, sizeof u) ? u : "") : (const char *)P(v);
            k++, spec[sl++] = 's', spec[sl] = 0;
            snprintf(t, sizeof t, spec, str);
            break;
        }
        default:
            if (!*f) { f--; t[0] = 0; break; }
            t[0] = *f, t[1] = 0;
        }
        for (const char *q = t; *q && n < MAX - 1; q++) out[n++] = *q;
    }
    out[n] = 0;
    return n;
}
HOST(user32, wsprintfA) {
    char buf[1024];
    int n = wsprintf_a(c, sp, buf, ARG_STR(1), 2);
    memcpy(ARG_PTR(0), buf, (size_t)n + 1);
    ret_i32(c, n);
}

HOST(user32, SetWindowLongW) {
    Win *w = win(ARG(0));
    if (!w) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    uint32_t v = (uint32_t)ARG(2), old;
    switch ((int32_t)ARG(1)) {
    case GWL_STYLE: {
        old = w->style, w->style = v;
        SDL_Window *s = w->sdl;
        MAIN(SDL_SetWindowBordered(s, v & WS_CAPTION ? SDL_TRUE : SDL_FALSE));
        if ((v ^ old) & WS_THICKFRAME) apply_resizable(c, ARG(0), w);
        if ((v & WS_VISIBLE) != (old & WS_VISIBLE)) { if (v & WS_VISIBLE) MAIN(SDL_ShowWindow(s)); else MAIN(SDL_HideWindow(s)); w->visible = !!(v & WS_VISIBLE); }
        break;
    }
    case GWL_EXSTYLE: old = w->exstyle, w->exstyle = v; break;
    case GWL_ID: old = w->id, w->id = v; break;
    case GWL_USERDATA: old = (uint32_t)w->userdata, w->userdata = v; break;
    default: return set_last_error(c, 1413), ret_i32(c, 0);
    }
    ret_i32(c, old);
}
// Raising activates the app: only while it already has the keyboard focus (never while the user is in another app,
// as Windows' foreground lock).
HOST(user32, SetFocus) {
    uint64_t o = FOCUS;
    Win *w = win(ARG(0));
    if (w) { SDL_Window *s = w->sdl; if (SDL_GetKeyboardFocus()) MAIN(SDL_RaiseWindow(s)); FOCUS = ARG(0); }
    ret_i64(c, o);
}
HOST(user32, SetForegroundWindow) {
    int pid = foreign_window(ARG(0));
    if (pid) {  // [[NSRunningApplication runningApplicationWithProcessIdentifier:pid] activateWithOptions:AllWindows]
        void *app = ((void *(*)(void *, void *, int))objc_msgSend)(objc_getClass("NSRunningApplication"),
                                                                   sel_registerName("runningApplicationWithProcessIdentifier:"), pid);
        int ok = app && ((signed char (*)(void *, void *, unsigned long))objc_msgSend)(app, sel_registerName("activateWithOptions:"), 1);
        fprintf(stderr, "[as64mac] SetForegroundWindow: the game's first copy (pid %d) %s\n", pid, ok ? "brought to the front" : "could not be activated");
        return ret_i32(c, ok);
    }
    Win *w = win(ARG(0));
    if (w) { SDL_Window *s = w->sdl; if (SDL_GetKeyboardFocus()) MAIN(SDL_RaiseWindow(s)); FOCUS = ARG(0); }
    ret_i32(c, w != NULL);
}
HOST(user32, GetCapture) { ret_i64(c, CAPTURE); }
// WindowFromPoint(POINT by value, screen pixels as GetCursorPos gives them) -> the visible window containing it, else 0.
// It no longer depends on focus (teftiş: AS64's eGUICursor sets its cursor back only while this names its window, so the
// cursor stayed hidden over an unfocused window after SetCursor(NULL)). shortcut: windows have no z-order here: the one the
// mouse was last over wins, then the focused one, then the lowest slot; child windows are not looked into (AS64 has
// none); upgrade with a z-order if overlapping windows appear.
HOST(user32, WindowFromPoint) {
    int x = (int32_t)ARG(0), y = (int32_t)(ARG(0) >> 32);
    uint64_t cand[2 + MAX_WIN] = {MOUSE_HWND, FOCUS};
    for (int i = 0; i < MAX_WIN; i++) cand[2 + i] = HWND_LO + 4 * (uint64_t)i;
    for (int k = 0; k < 2 + MAX_WIN; k++) {
        Win *w = win(cand[k]);
        if (w && w->visible && (w->fullscreen || (x >= w->x && x < w->x + w->w && y >= w->y && y < w->y + w->h)))
            return ret_i64(c, cand[k]);  // a fullscreen swap chain's window covers the (one) display
    }
    ret_i64(c, 0);
}
// FlashWindowEx(FLASHWINFO *: cbSize, hwnd at 8, dwFlags at 16, uCount, dwTimeout) -> was the window active. The Dock icon
// bounces: FLASHW_STOP (0) stops it, FLASHW_TIMER (4) and FLASHW_TIMERNOFG (0xC) keep it bouncing (a critical request),
// any other flags once.
// shortcut: uCount/dwTimeout and the caption-only flash (FLASHW_CAPTION) are not separate on a Mac; FLASHW_TIMER alone
// flashes on Windows until FLASHW_STOP even while the window is in front, but macOS ends a critical request when the app
// is activated and ignores one from the active app (teftiş k6; AS64 uses FLASHW_ALL | FLASHW_TIMERNOFG). Upgrade if a
// caller relies on either.
HOST(user32, FlashWindowEx) {
    uint64_t fi = ARG(0);
    uint32_t fl = rd32(fi + 16);
    Win *w = win(rd64(fi + 8));
    __block int active = 0;
    if (w) {
        SDL_Window *s = w->sdl;
        SDL_FlashOperation op = fl == 0 ? SDL_FLASH_CANCEL : fl & 4 ? SDL_FLASH_UNTIL_FOCUSED : SDL_FLASH_BRIEFLY;
        MAIN(active = SDL_GetKeyboardFocus() == s; SDL_FlashWindow(s, op));
    }
    ret_i32(c, active);
}
HOST(user32, DefWindowProcW) {
    uint32_t msg = (uint32_t)ARG(1);
    if (msg == WM_CLOSE) { uint64_t a[1] = {ARG(0)}; call_guest(c, rt_thunk("user32.dll", "DestroyWindow"), 1, a); }
    ret_i64(c, msg == WM_NCCREATE ? 1 : 0);
}
// GetDpiForWindow: guest pixels are backing pixels, so the DPI is the backing scale's (96 per point), as a per-monitor
// DPI-aware program sees a Retina-class display on Windows (200% -> 192).
HOST(user32, GetDpiForWindow) { ret_i32(c, win(ARG(0)) ? (uint32_t)(96 * user32_scale() + 0.5) : 0); }

// ---- message queue ----
typedef struct { uint64_t hwnd, wp, lp; uint32_t msg, time; int32_t x, y; } Msg;
// A cross-thread SendMessageW waiting for the window's thread to run it; lives on the sender's stack.
typedef struct Sent { uint64_t hwnd, wp, lp, result; uint32_t msg; int done; struct Sent *next; } Sent;
enum { QCAP = 10000 };  // Windows' default posted-message limit per queue (USERPostMessageLimit)
typedef struct { Msg q[QCAP]; int h, t; Sent *sent; } Queue;
static Queue QS[MAX_THREADS];
static pthread_mutex_t QLOCK = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t QCV = PTHREAD_COND_INITIALIZER;
static uint32_t now_ms(void) { return (uint32_t)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000); }
static int MX, MY;  // last mouse position, guest client pixels
static int post_q(int slot, uint64_t hwnd, uint32_t msg, uint64_t wp, uint64_t lp) {  // 0: the queue is full
    if (slot < 0 || slot >= MAX_THREADS) slot = 0;
    Queue *q = &QS[slot];
    static int full_logged;
    pthread_mutex_lock(&QLOCK);
    int ok = (q->t + 1) % QCAP != q->h;
    if (ok) q->q[q->t] = (Msg){hwnd, wp, lp, msg, now_ms(), MX, MY}, q->t = (q->t + 1) % QCAP;
    else if (!full_logged++) fprintf(stderr, "[as64mac] message queue of thread slot %d full: dropping msg %#x (logged once)\n", slot, msg);
    pthread_cond_broadcast(&QCV);
    pthread_mutex_unlock(&QLOCK);
    return ok;
}
static void qwait(int ms) {  // QLOCK held
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000};
    pthread_cond_timedwait_relative_np(&QCV, &QLOCK, &ts);
}
// Runs the messages other threads sent to this thread's windows, on this thread (Windows does this inside GetMessage
// and while the thread itself waits in a SendMessage).
static void serve_sent(CPU *c, int slot) {
    pthread_mutex_lock(&QLOCK);
    for (Sent *s; (s = QS[slot].sent);) {
        QS[slot].sent = s->next;
        pthread_mutex_unlock(&QLOCK);
        // a kernel callback on Windows: an exception out of the window procedure ends there (host.h), so the sender
        // is always answered (teftiş 3 k13)
        Win *w = win(s->hwnd);
        uint64_t a[4] = {s->hwnd, s->msg, s->wp, s->lp}, r = w && w->proc ? call_guest_boundary(c, w->proc, 4, a) : 0;
        pthread_mutex_lock(&QLOCK);
        s->result = r, s->done = 1;  // the sender may return at once: s is not touched after this
        pthread_cond_broadcast(&QCV);
    }
    pthread_mutex_unlock(&QLOCK);
}
static uint64_t send_msg(CPU *c, uint64_t hwnd, uint32_t msg, uint64_t wp, uint64_t lp) {
    Win *w = win(hwnd);
    if (!w) {  // a task dialog's HWND (comctl32.c); dlsym so the user32 test needn't link comctl32.c
        static uint64_t (*tdm)(CPU *, uint64_t, uint32_t, uint64_t, uint64_t, int *);
        static int looked;
        if (!looked) tdm = dlsym(RTLD_DEFAULT, "comctl32_dialog_send"), looked = 1;
        int handled = 0;
        uint64_t r = tdm ? tdm(c, hwnd, msg, wp, lp, &handled) : 0;
        if (handled) return r;
    }
    int me = cur_slot(c), owner = w ? w->owner : me;
    if (owner == me || owner < 0 || owner >= MAX_THREADS) return wndproc_call(c, hwnd, msg, wp, lp);
    Sent s = {hwnd, wp, lp, 0, msg, 0, NULL};
    pthread_mutex_lock(&QLOCK);
    Sent **p = &QS[owner].sent;
    while (*p) p = &(*p)->next;
    *p = &s;
    int first = p == &QS[owner].sent;
    pthread_cond_broadcast(&QCV);
    pthread_mutex_unlock(&QLOCK);
    if (first) { SDL_Event e = {.type = SDL_USEREVENT}; SDL_PushEvent(&e); }  // the main thread may sleep in SDL_WaitEventTimeout
    uint32_t t0 = now_ms();
    int logged = 0;
    pthread_mutex_lock(&QLOCK);
    while (!s.done) {
        // serve what is sent to us meanwhile (two threads sending to each other), and on the main thread the SDL jobs
        // of other threads (the owner may be waiting in on_main)
        if (QS[me].sent || is_main()) {
            pthread_mutex_unlock(&QLOCK);
            serve_sent(c, me);
            if (is_main()) run_jobs();
            pthread_mutex_lock(&QLOCK);
            if (s.done) break;
        }
        if (!logged && now_ms() - t0 > 5000)
            logged = 1, fprintf(stderr, "[as64mac] SendMessageW(%#llx, %#x) from slot %d waits > 5 s for slot %d\n",
                                (unsigned long long)hwnd, msg, me, owner);
        qwait(is_main() ? 2 : 100);
    }
    pthread_mutex_unlock(&QLOCK);
    return s.result;
}
static int post(uint64_t hwnd, uint32_t msg, uint64_t wp, uint64_t lp) {  // to the window's thread (no window: main)
    Win *w = win(hwnd);
    return post_q(w ? w->owner : 0, hwnd, msg, wp, lp);
}
static int take(int slot, Msg *m) {
    Queue *q = &QS[slot];
    pthread_mutex_lock(&QLOCK);
    int ok = q->h != q->t;
    if (ok) *m = q->q[q->h], q->h = (q->h + 1) % QCAP;
    pthread_mutex_unlock(&QLOCK);
    return ok;
}
static void wait_queue(int slot, int ms) {  // a non-main thread waits for a post or a sent message (or ms)
    pthread_mutex_lock(&QLOCK);
    if (QS[slot].h == QS[slot].t && !QS[slot].sent) qwait(ms);
    pthread_mutex_unlock(&QLOCK);
}
HOST(user32, PostMessageW) {
    int ok = win(ARG(0)) ? post(ARG(0), (uint32_t)ARG(1), ARG(2), ARG(3))
                         : post_q(cur_slot(c), ARG(0), (uint32_t)ARG(1), ARG(2), ARG(3));  // shortcut: HWND_BROADCAST goes to this thread
    if (!ok) set_last_error(c, ERROR_NOT_ENOUGH_QUOTA);
    ret_i32(c, ok);
}
HOST(user32, PostQuitMessage) { post_q(cur_slot(c), 0, WM_QUIT, (uint64_t)(int64_t)(int32_t)ARG(0), 0); }
HOST(user32, SendMessageW) { ret_i64(c, send_msg(c, ARG(0), (uint32_t)ARG(1), ARG(2), ARG(3))); }

// Timers: SetTimer(hwnd, id, ms, proc) -> WM_TIMER (lParam: the proc) when due. TLOCK, then QLOCK (post_q) if both.
typedef struct { uint64_t hwnd, id, proc; uint32_t ms, next; int used, owner; } Timer;
enum { NTIMERS = 256 };
static Timer TIMERS[NTIMERS];
static pthread_mutex_t TLOCK = PTHREAD_MUTEX_INITIALIZER;
// A thread slot is free again (kernel32_thread.c): its queue, sent messages and timers must not reach the next thread
// that gets the slot. Senders still waiting on it get 0.
void user32_thread_reset(int slot) {
    pthread_mutex_lock(&QLOCK);
    QS[slot].h = QS[slot].t = 0;
    for (Sent *s = QS[slot].sent, *n; s; s = n) n = s->next, s->result = 0, s->done = 1;
    QS[slot].sent = NULL;
    pthread_cond_broadcast(&QCV);
    pthread_mutex_unlock(&QLOCK);
    pthread_mutex_lock(&TLOCK);
    for (int i = 0; i < NTIMERS; i++) if (TIMERS[i].owner == slot) TIMERS[i].used = 0;
    pthread_mutex_unlock(&TLOCK);
}
HOST(user32, SetTimer) {  // -> the timer id (nonzero), 0 if none is free
    uint64_t id = 0;
    Win *w = win(ARG(0));
    uint32_t ms = (uint32_t)ARG(2) < 10 ? 10 : (uint32_t)ARG(2);  // USER_TIMER_MINIMUM
    pthread_mutex_lock(&TLOCK);
    for (int i = 0; i < NTIMERS && !id; i++)
        if (!TIMERS[i].used || (ARG(0) && TIMERS[i].hwnd == ARG(0) && TIMERS[i].id == ARG(1))) {
            id = ARG(0) && ARG(1) ? ARG(1) : 0x100 + (uint64_t)i;  // a thread timer (no window) gets a new id
            TIMERS[i] = (Timer){ARG(0), id, ARG(3), ms, now_ms() + ms, 1, w ? w->owner : cur_slot(c)};
        }
    pthread_mutex_unlock(&TLOCK);
    if (!id) fprintf(stderr, "[as64mac] SetTimer: all %d timers in use\n", NTIMERS), set_last_error(c, ERROR_NOT_ENOUGH_MEMORY);
    ret_i64(c, id);
}
HOST(user32, KillTimer) {
    int found = 0;
    pthread_mutex_lock(&TLOCK);
    for (int i = 0; i < NTIMERS; i++)
        if (TIMERS[i].used && TIMERS[i].hwnd == ARG(0) && TIMERS[i].id == ARG(1)) TIMERS[i].used = 0, found = 1;
    pthread_mutex_unlock(&TLOCK);
    ret_i32(c, found);
}
static void timers(void) {
    uint32_t t = now_ms();
    pthread_mutex_lock(&TLOCK);
    for (int i = 0; i < NTIMERS; i++)
        if (TIMERS[i].used && (int32_t)(t - TIMERS[i].next) >= 0) {
            TIMERS[i].next = t + TIMERS[i].ms;
            post_q(TIMERS[i].owner, TIMERS[i].hwnd, WM_TIMER, TIMERS[i].id, TIMERS[i].proc);
        }
    pthread_mutex_unlock(&TLOCK);
}

// ---- keyboard: SDL scancode -> Windows virtual-key code and set-1 scan code ----
static uint32_t us_vk(SDL_Scancode s) {  // the US layout's VK of a physical key
    if (s >= SDL_SCANCODE_A && s <= SDL_SCANCODE_Z) return 'A' + (s - SDL_SCANCODE_A);
    if (s >= SDL_SCANCODE_1 && s <= SDL_SCANCODE_9) return '1' + (s - SDL_SCANCODE_1);
    if (s == SDL_SCANCODE_0) return '0';
    if (s >= SDL_SCANCODE_F1 && s <= SDL_SCANCODE_F12) return 0x70 + (s - SDL_SCANCODE_F1);
    if (s >= SDL_SCANCODE_F13 && s <= SDL_SCANCODE_F24) return 0x7C + (s - SDL_SCANCODE_F13);  // VK_F13..VK_F24
    if (s >= SDL_SCANCODE_KP_1 && s <= SDL_SCANCODE_KP_9) return 0x61 + (s - SDL_SCANCODE_KP_1);
    switch (s) {
    case SDL_SCANCODE_RETURN: case SDL_SCANCODE_KP_ENTER: return 0x0D;
    case SDL_SCANCODE_ESCAPE: return 0x1B; case SDL_SCANCODE_BACKSPACE: return 0x08; case SDL_SCANCODE_TAB: return 0x09;
    case SDL_SCANCODE_SPACE: return 0x20; case SDL_SCANCODE_MINUS: return 0xBD; case SDL_SCANCODE_EQUALS: return 0xBB;
    case SDL_SCANCODE_LEFTBRACKET: return 0xDB; case SDL_SCANCODE_RIGHTBRACKET: return 0xDD; case SDL_SCANCODE_BACKSLASH: return 0xDC;
    case SDL_SCANCODE_SEMICOLON: return 0xBA; case SDL_SCANCODE_APOSTROPHE: return 0xDE; case SDL_SCANCODE_GRAVE: return 0xC0;
    case SDL_SCANCODE_NONUSBACKSLASH: return 0xE2;  // ISO key left of Z: VK_OEM_102
    case SDL_SCANCODE_KP_EQUALS: return 0x92;  // Mac keypad '=': VK_OEM_NEC_EQUAL, as Windows maps HID keypad = (0x67)
    case SDL_SCANCODE_COMMA: return 0xBC; case SDL_SCANCODE_PERIOD: return 0xBE; case SDL_SCANCODE_SLASH: return 0xBF;
    case SDL_SCANCODE_CAPSLOCK: return 0x14; case SDL_SCANCODE_PRINTSCREEN: return 0x2C; case SDL_SCANCODE_SCROLLLOCK: return 0x91;
    case SDL_SCANCODE_PAUSE: return 0x13; case SDL_SCANCODE_INSERT: return 0x2D; case SDL_SCANCODE_HOME: return 0x24;
    case SDL_SCANCODE_PAGEUP: return 0x21; case SDL_SCANCODE_DELETE: return 0x2E; case SDL_SCANCODE_END: return 0x23;
    case SDL_SCANCODE_PAGEDOWN: return 0x22; case SDL_SCANCODE_RIGHT: return 0x27; case SDL_SCANCODE_LEFT: return 0x25;
    case SDL_SCANCODE_DOWN: return 0x28; case SDL_SCANCODE_UP: return 0x26; case SDL_SCANCODE_KP_0: return 0x60;
    case SDL_SCANCODE_KP_DIVIDE: return 0x6F; case SDL_SCANCODE_KP_MULTIPLY: return 0x6A; case SDL_SCANCODE_KP_MINUS: return 0x6D;
    case SDL_SCANCODE_KP_PLUS: return 0x6B; case SDL_SCANCODE_KP_PERIOD: return 0x6E; case SDL_SCANCODE_NUMLOCKCLEAR: return 0x90;
    case SDL_SCANCODE_LCTRL: case SDL_SCANCODE_RCTRL: return 0x11;
    case SDL_SCANCODE_LSHIFT: case SDL_SCANCODE_RSHIFT: return 0x10;
    case SDL_SCANCODE_LALT: case SDL_SCANCODE_RALT: return 0x12;
    case SDL_SCANCODE_LGUI: case SDL_SCANCODE_RGUI: return 0x11;  // Command acts as Control
    default: return 0;
    }
}
// The active macOS layout moves the letter and OEM VKs, as Windows' layout does (docs/TODO.md 39): a key whose Shift
// character is an ASCII letter gets that letter's VK (AZERTY A/Q, QWERTZ Y/Z, Dvorak; Turkish-Q's ı key stays VK_I, its
// i key, Shift İ, does not take it); one whose plain character is US OEM punctuation gets that VK; the digit row and
// every other key keep their US VK. A VK two keys want goes to the one at its US position; a key that then has none
// takes the VK the other key left. Layouts with fewer than 20 ASCII letter keys keep every US VK, as Windows' do.
// shortcut: non-ASCII OEM keys keep their US position's VK (Windows' German ß is VK_OEM_4, ours VK_OEM_MINUS, swapped with
// '-'), so a binding on such a key may differ from Windows; upgrade with Windows' kbd*.dll tables if a player reports it.
static const uint8_t MAC_KEY[SDL_NUM_SCANCODES] = {  // Mac virtual key code + 1 of the keys a layout moves
    [SDL_SCANCODE_A] = 0x01, [SDL_SCANCODE_S] = 0x02, [SDL_SCANCODE_D] = 0x03, [SDL_SCANCODE_F] = 0x04, [SDL_SCANCODE_H] = 0x05,
    [SDL_SCANCODE_G] = 0x06, [SDL_SCANCODE_Z] = 0x07, [SDL_SCANCODE_X] = 0x08, [SDL_SCANCODE_C] = 0x09, [SDL_SCANCODE_V] = 0x0A,
    [SDL_SCANCODE_B] = 0x0C, [SDL_SCANCODE_Q] = 0x0D, [SDL_SCANCODE_W] = 0x0E,
    [SDL_SCANCODE_E] = 0x0F, [SDL_SCANCODE_R] = 0x10, [SDL_SCANCODE_Y] = 0x11, [SDL_SCANCODE_T] = 0x12,
    [SDL_SCANCODE_EQUALS] = 0x19, [SDL_SCANCODE_MINUS] = 0x1C, [SDL_SCANCODE_RIGHTBRACKET] = 0x1F, [SDL_SCANCODE_O] = 0x20,
    [SDL_SCANCODE_U] = 0x21, [SDL_SCANCODE_LEFTBRACKET] = 0x22, [SDL_SCANCODE_I] = 0x23, [SDL_SCANCODE_P] = 0x24,
    [SDL_SCANCODE_L] = 0x26, [SDL_SCANCODE_J] = 0x27, [SDL_SCANCODE_APOSTROPHE] = 0x28, [SDL_SCANCODE_K] = 0x29,
    [SDL_SCANCODE_SEMICOLON] = 0x2A, [SDL_SCANCODE_BACKSLASH] = 0x2B, [SDL_SCANCODE_COMMA] = 0x2C, [SDL_SCANCODE_SLASH] = 0x2D,
    [SDL_SCANCODE_N] = 0x2E, [SDL_SCANCODE_M] = 0x2F, [SDL_SCANCODE_PERIOD] = 0x30,  // not Grave / ISO key: their VK stays
};
static uint8_t LAYOUT_VK[SDL_NUM_SCANCODES];  // 0: the US VK
static char KL_NAME[9] = "00000409";          // GetKeyboardLayoutNameA
static uint64_t KL_HKL = 0x04090409;          // GetKeyboardLayout
static uint32_t vk_of(SDL_Scancode s) { return (unsigned)s < SDL_NUM_SCANCODES && LAYOUT_VK[s] ? LAYOUT_VK[s] : us_vk(s); }
static uint32_t oem_vk(uint32_t ch) {  // the US key that types ch unshifted
    switch (ch) {
    case ';': return 0xBA; case '=': case '+': return 0xBB; case ',': return 0xBC; case '-': return 0xBD; case '.': return 0xBE;
    case '/': return 0xBF; case '[': return 0xDB;  // not '`': VK_OEM_3 stays on the key left of 1 case '\\': return 0xDC; case ']': return 0xDD;
    case '\'': return 0xDE;
    default: return 0;
    }
}
// plain/shifted: per Mac key code (mac_kbd_layout).
static void layout_apply(const uint16_t plain[128], const uint16_t shifted[128]) {
    uint8_t want[SDL_NUM_SCANCODES] = {0};
    int owner[256], letters = 0;
    for (int i = 0; i < 256; i++) owner[i] = -1;
    for (int sc = 0; sc < SDL_NUM_SCANCODES; sc++) {
        if (!MAC_KEY[sc]) continue;
        int k = MAC_KEY[sc] - 1;
        uint32_t up = shifted[k], lo = plain[k];
        want[sc] = up >= 'A' && up <= 'Z' ? up : lo >= 'a' && lo <= 'z' && (!up || up == lo - 32) ? lo - 32 : oem_vk(lo);
        letters += want[sc] >= 'A' && want[sc] <= 'Z';
    }
    if (letters < 20) memset(want, 0, sizeof want);  // Cyrillic, Greek...: Windows keeps the US VKs there
    for (int sc = 0; sc < SDL_NUM_SCANCODES; sc++)  // a VK goes first to the key at its US position
        if (want[sc] && want[sc] == us_vk((SDL_Scancode)sc)) owner[want[sc]] = sc;
    for (int sc = 0; sc < SDL_NUM_SCANCODES; sc++)
        if (want[sc] && owner[want[sc]] < 0) owner[want[sc]] = sc;
    for (int sc = 0; sc < SDL_NUM_SCANCODES; sc++) LAYOUT_VK[sc] = 0;
    for (int v = 0; v < 256; v++) if (owner[v] >= 0) LAYOUT_VK[owner[v]] = (uint8_t)v;
    for (int sc = 0; sc < SDL_NUM_SCANCODES; sc++) {  // a key left without a VK: its US one, else the one its taker left...
        if (!MAC_KEY[sc] || LAYOUT_VK[sc]) continue;
        uint32_t u = us_vk((SDL_Scancode)sc);
        for (int hop = 0; hop < 64 && owner[u] >= 0; hop++) u = us_vk((SDL_Scancode)owner[u]);
        if (owner[u] < 0) owner[u] = sc, LAYOUT_VK[sc] = (uint8_t)u;
        else fprintf(stderr, "[user32] keyboard layout: no free VK for scancode %d, it keeps %#x\n", sc, us_vk((SDL_Scancode)sc));
    }
    for (int sc = 0; sc < SDL_NUM_SCANCODES; sc++) if (LAYOUT_VK[sc] == us_vk((SDL_Scancode)sc)) LAYOUT_VK[sc] = 0;
}
// Reads the layout (main thread). id: a TIS id for the self-test, NULL for the current one. 1 if read.
int user32_layout_load(const char *id) {
    uint16_t plain[128], shifted[128];
    char name[128];
    uint32_t lcid = 0;
    int iso = 0;
    if (!mac_kbd_layout(id, plain, shifted, name, sizeof name, &lcid, &iso)) {
        fprintf(stderr, "[user32] keyboard layout %s: not read, keys stay US\n", id ? id : "(current)");
        return 0;
    }
    layout_apply(plain, shifted);
    // KLID: the layout's language. Variants with their own Windows KLID are told apart by name.
    // shortcut: other variants (e.g. Polish 214, Czech QWERTY) report their language's base KLID; it only names the
    // game's languageswitcher/<KLID> sound, upgrade if a layout's sound is missing.
    uint32_t lang = lcid & 0x3ff ? (lcid & 0xfc00 ? lcid & 0xffff : 0x400 | (lcid & 0x3ff)) : 0x409, var = 0;  // "tr": SUBLANG_DEFAULT
    const char *n = strrchr(name, '.') ? strrchr(name, '.') + 1 : name;
    static const struct { const char *n; uint16_t lang; } REGION[] = {  // a language's other countries' layouts
        {"British", 0x809}, {"British-PC", 0x809}, {"Irish", 0x1809}, {"IrishExtended", 0x1809}, {"Canadian", 0x1009},
        {"Australian", 0xC09}, {"NewZealand", 0x1409}, {"CanadianFrench-PC", 0xC0C}, {"Canadian-CSA", 0xC0C},
        {"Belgian", 0x80C}, {"SwissFrench", 0x100C}, {"SwissGerman", 0x807}, {"Austrian", 0xC07}, {"Brazilian", 0x416},
        {"Brazilian-ABNT2", 0x416}, {"Brazilian-Pro", 0x416}, {"Portuguese", 0x816}, {"LatinAmerican", 0x80A},
    };
    for (unsigned i = 0; i < sizeof REGION / sizeof *REGION; i++) if (!strcmp(n, REGION[i].n)) lang = REGION[i].lang;
    if (!strcmp(n, "Dvorak")) var = 1;
    else if (!strcmp(n, "USInternational-PC")) var = 2;
    else if (!strcmp(n, "Turkish") || !strcmp(n, "Turkish-Standard")) var = 1;  // Turkish F
    snprintf(KL_NAME, sizeof KL_NAME, "%04X%04X", var, lang);
    KL_HKL = (uint64_t)(var ? 0xF000 | var : lang) << 16 | lang;
    int moved = 0;
    for (int sc = 0; sc < SDL_NUM_SCANCODES; sc++) moved += LAYOUT_VK[sc] != 0;
    fprintf(stderr, "[user32] keyboard layout %s (%s, %s): %d keys differ from US\n", name, KL_NAME, iso ? "ISO" : "ANSI", moved);
    return 1;
}
static void layout_changed(void) {  // the user picked another input source: the game hears it as Windows tells it
    if (!user32_layout_load(NULL)) return;
    post(FOCUS, WM_INPUTLANGCHANGE, 1 /* DEFAULT_CHARSET */, KL_HKL);
}
static uint32_t side_vk(SDL_Scancode s) {  // VK_LSHIFT..VK_RMENU for GetAsyncKeyState
    switch (s) {
    case SDL_SCANCODE_LSHIFT: return 0xA0; case SDL_SCANCODE_RSHIFT: return 0xA1;
    case SDL_SCANCODE_LCTRL: case SDL_SCANCODE_LGUI: return 0xA2; case SDL_SCANCODE_RCTRL: case SDL_SCANCODE_RGUI: return 0xA3;
    case SDL_SCANCODE_LALT: return 0xA4; case SDL_SCANCODE_RALT: return 0xA5;
    default: return 0;
    }
}
static uint32_t scan_of(uint32_t vk) {
    static const uint8_t L[26] = {0x1E,0x30,0x2E,0x20,0x12,0x21,0x22,0x23,0x17,0x24,0x25,0x26,0x32,0x31,0x18,0x19,0x10,0x13,0x1F,0x14,0x16,0x2F,0x11,0x2D,0x15,0x2C};
    static const uint8_t KP[16] = {0x52,0x4F,0x50,0x51,0x4B,0x4C,0x4D,0x47,0x48,0x49,0x37,0x4E,0,0x4A,0x53,0x35};  // VK 0x60-0x6F
    if (vk >= 'A' && vk <= 'Z') return L[vk - 'A'];
    if (vk >= '1' && vk <= '9') return 2 + (vk - '1');
    if (vk == '0') return 0x0B;
    if (vk >= 0x70 && vk <= 0x79) return 0x3B + (vk - 0x70);  // F1-F10
    if (vk >= 0x60 && vk <= 0x6F) return KP[vk - 0x60];
    if (vk >= 0x7C && vk <= 0x87) return vk == 0x87 ? 0x76 : 0x64 + (vk - 0x7C);  // F13-F23 0x64-0x6E, F24 0x76
    if (vk == 0xE2) return 0x56;  // VK_OEM_102
    if (vk == 0x92) return 0x59;  // VK_OEM_NEC_EQUAL: keypad '='
    switch (vk) {
    case 0x1B: return 1; case 0x0D: return 0x1C; case 0x20: return 0x39; case 0x08: return 0x0E; case 0x09: return 0x0F;
    case 0x10: case 0xA0: return 0x2A; case 0xA1: return 0x36; case 0x11: case 0xA2: case 0xA3: return 0x1D;
    case 0x12: case 0xA4: case 0xA5: return 0x38; case 0x7A: return 0x57; case 0x7B: return 0x58;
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
    case SDL_SCANCODE_LGUI: case SDL_SCANCODE_RGUI: case SDL_SCANCODE_PRINTSCREEN: case SDL_SCANCODE_NUMLOCKCLEAR: return 1;
    default: return 0;
    }
}
static volatile uint8_t KEYSTATE[256];  // 0x80: down, from the events translate() saw
static uint8_t PRESSED[256];  // went down since GetAsyncKeyState last read it (its bit 0)
static uint32_t BUTTONS;    // MK_LBUTTON 1, MK_RBUTTON 2, MK_MBUTTON 0x10, MK_XBUTTON1/2 0x20/0x40
static uint64_t mouse_wp(void) { return BUTTONS | (KEYSTATE[0x10] ? 4 : 0) | (KEYSTATE[0x11] ? 8 : 0); }
static uint64_t xy(void) { return (uint32_t)((MY & 0xffff) << 16 | (MX & 0xffff)); }
// GetAsyncKeyState(vk): bit 15 while down, bit 0 if it went down since the last call (any thread's; Windows documents
// the bit as unreliable). Keys change only when the main thread pumps events, as messages do.
HOST(user32, GetAsyncKeyState) {
    uint32_t vk = (uint32_t)ARG(0) & 0xff, down;
    if (vk == 1 || vk == 2) down = BUTTONS & vk;          // VK_LBUTTON 1 / VK_RBUTTON 2 = MK_ bits
    else if (vk == 4) down = BUTTONS & 0x10;               // VK_MBUTTON
    else if (vk == 5 || vk == 6) down = BUTTONS & (vk == 5 ? 0x20 : 0x40);
    else down = KEYSTATE[vk];
    ret_i32(c, (down ? 0x8000 : 0) | __atomic_exchange_n(&PRESSED[vk], 0, __ATOMIC_RELAXED));
}

// ---- raw input (WM_INPUT): records live in a ring; HRAWINPUT = RAW_H + index. RAWINPUTHEADER (x64, 24 bytes):
// dwType, dwSize, hDevice (8), wParam (8); then RAWMOUSE (24) or RAWKEYBOARD (16).
enum { RAW_N = 256, RAW_H = 0x00A00000, RAW_HDR = 24, RAW_MAX = RAW_HDR + 24 };
static uint8_t RAW[RAW_N][RAW_MAX];
static unsigned RAW_SEQ;
static uint64_t RAW_MOUSE, RAW_KBD;  // target hwnd of a registration (0: none). shortcut: RIDEV_NOLEGACY/INPUTSINK ignored
static void raw_post(uint64_t hwnd, uint32_t type, const void *body, uint32_t n) {
    uint8_t *r = RAW[RAW_SEQ % RAW_N];
    uint32_t hdr[2] = {type, RAW_HDR + n};
    uint64_t dev = type ? 0x00B00002 : 0x00B00001, wparam = 0;  // RIM_INPUT
    memcpy(r, hdr, 8), memcpy(r + 8, &dev, 8), memcpy(r + 16, &wparam, 8), memcpy(r + RAW_HDR, body, n);
    post(hwnd, WM_INPUT, 0, RAW_H + RAW_SEQ++ % RAW_N);
}
// RAWMOUSE: usFlags (0: relative) @0, usButtonFlags @4, usButtonData @6, ulRawButtons @8, lLastX @12, lLastY @16, extra @20
static void raw_mouse(int dx, int dy, uint16_t bflags, int16_t bdata) {
    if (!RAW_MOUSE) return;
    uint8_t m[24] = {0};
    memcpy(m + 4, &bflags, 2), memcpy(m + 6, &bdata, 2), memcpy(m + 12, &dx, 4), memcpy(m + 16, &dy, 4);
    raw_post(RAW_MOUSE, 0, m, 24);
}
// RegisterRawInputDevices(RAWINPUTDEVICE *, n, cbSize 16): usUsagePage, usUsage, dwFlags (RIDEV_REMOVE 1), hwndTarget @8
HOST(user32, RegisterRawInputDevices) {
    if ((uint32_t)ARG(2) != 16) return set_last_error(c, 87), ret_i32(c, 0);
    for (uint64_t i = 0, d = ARG(0); i < (uint32_t)ARG(1); i++, d += 16) {
        uint32_t page = rd16(d), usage = rd16(d + 2);
        uint64_t tgt = rd64(d + 8) ? rd64(d + 8) : FOCUS ? FOCUS : HWND_LO;
        if (rd32(d + 4) & 1) tgt = 0;
        if (page == 1 && usage == 2) RAW_MOUSE = tgt;
        if (page == 1 && usage == 6) RAW_KBD = tgt;
    }
    ret_i32(c, 1);
}
// GetRawInputData(HRAWINPUT, RID_INPUT 0x10000003 / RID_HEADER 0x10000005, pData, pcbSize, cbSizeHeader 24)
HOST(user32, GetRawInputData) {
    uint64_t h = ARG(0) - RAW_H;
    uint32_t sz;
    if (h >= RAW_N || (uint32_t)ARG(4) != RAW_HDR || !ARG(3)) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0xffffffffu);
    const uint8_t *r = RAW[h];
    memcpy(&sz, r + 4, 4);
    if ((uint32_t)ARG(1) == 0x10000005) sz = RAW_HDR;
    if (!ARG(2)) { wr32(ARG(3), sz); return ret_i32(c, 0); }
    if (rd32(ARG(3)) < sz) { wr32(ARG(3), sz); return set_last_error(c, ERROR_INSUFFICIENT_BUFFER), ret_i32(c, 0xffffffffu); }
    memcpy(ARG_PTR(2), r, sz);
    ret_i32(c, sz);
}

// SDL points <-> guest client pixels by the window's actual size (main thread). The last point maps to the last
// pixel, so the game's edge scrolling (cursor at w-1/h-1) triggers (mow4mac).
// A fullscreen window shows its client aspect-kept, centred, black bars around (d3d11.m kCAGravityResizeAspect):
// the client's rectangle in the window's points; 0 when it fills the window.
static int letterbox(Win *w, int pw, int ph, double *ox, double *oy, double *fw, double *fh) {
    if (!w->fullscreen || w->w < 2 || w->h < 2 || pw < 2 || ph < 2 || (int64_t)w->w * ph == (int64_t)w->h * pw) return 0;
    double s = (double)pw / w->w < (double)ph / w->h ? (double)pw / w->w : (double)ph / w->h;
    *fw = w->w * s, *fh = w->h * s, *ox = (pw - *fw) / 2, *oy = (ph - *fh) / 2;
    return 1;
}
static void pt_to_guest(uint32_t sdl_id, int x, int y) {
    Win *w = win(hwnd_of_sdl(sdl_id));
    int pw = 0, ph = 0;
    if (w && w->sdl) SDL_GetWindowSize(w->sdl, &pw, &ph);
    double ox, oy, fw, fh;
    if (w && letterbox(w, pw, ph, &ox, &oy, &fw, &fh)) {  // a point on a bar is the nearest edge pixel (edge scrolling)
        double gx = (x - ox) * (w->w - 1) / (fw - 1), gy = (y - oy) * (w->h - 1) / (fh - 1);
        MX = gx < 0 ? 0 : gx > w->w - 1 ? w->w - 1 : (int)gx;
        MY = gy < 0 ? 0 : gy > w->h - 1 ? w->h - 1 : (int)gy;
        return;
    }
    MX = w && pw > 1 ? (int)((int64_t)x * (w->w - 1) / (pw - 1)) : pt2px(x);
    MY = w && ph > 1 ? (int)((int64_t)y * (w->h - 1) / (ph - 1)) : pt2px(y);
}
static void guest_to_pt(Win *w, int gx, int gy, int *x, int *y) {  // inverse of pt_to_guest, rounded
    int pw = 0, ph = 0;
    if (w && w->sdl) SDL_GetWindowSize(w->sdl, &pw, &ph);
    double ox, oy, fw, fh;
    if (w && letterbox(w, pw, ph, &ox, &oy, &fw, &fh)) {
        *x = (int)(ox + (double)gx * (fw - 1) / (w->w - 1) + 0.5), *y = (int)(oy + (double)gy * (fh - 1) / (w->h - 1) + 0.5);
        return;
    }
    *x = pw > 1 && w->w > 1 ? (int)(((int64_t)gx * (pw - 1) + (w->w - 1) / 2) / (w->w - 1)) : px2pt(gx);
    *y = ph > 1 && w->h > 1 ? (int)(((int64_t)gy * (ph - 1) + (w->h - 1) / 2) / (w->h - 1)) : px2pt(gy);
}
static void activate(uint64_t h) {
    Win *w = win(h);
    if (!w) return;
    FOCUS = h;
    post(h, WM_ACTIVATEAPP, 1, 0), post(h, WM_ACTIVATE, 1, 0), post(h, WM_SETFOCUS, 0, 0);
    if (GRAB_WANT) SDL_SetWindowGrab(w->sdl, SDL_TRUE);  // the game's ClipCursor, back
}
// AS64MAC_INPUT_SCRIPT="t:verb:args;..." (from mow4mac; t: seconds since start, x,y: guest client pixels, VK decimal
// or 0x..): pushes the SDL events a real pointer/keyboard would, so translate() is exercised as for real input. Verbs:
//   move:x,y   click:x,y rclick:x,y mclick:x,y (move, then down +50 ms, up +150 ms)   dclick:x,y (left double click)
//   ldown:x,y lup:x,y rdown:x,y rup:x,y mdown:x,y mup:x,y   wheel:n   key:VK[,ms]   keydown:VK keyup:VK   char:U (WM_CHAR)
//   close:0 posts WM_CLOSE as the window's close button
//   key/keydown of a printable key also sends its unshifted character, as a real keyboard's text event.
// A scripted run ignores the real mouse and keyboard and the loss of focus, so the game plays on in the background.
enum { INJ = 0x415336 };  // marks injected events (mouse .which, key keysym.unused)
static int SCRIPTED;
__attribute__((constructor)) static void record_scripted(void) {  // an empty variable is no script (teftiş 3 k5)
    const char *s = getenv("AS64MAC_INPUT_SCRIPT");
    SCRIPTED = s && *s;
}
static int real_input(const SDL_Event *e) {
    switch (e->type) {
    case SDL_MOUSEMOTION: return e->motion.which != INJ;
    case SDL_MOUSEBUTTONDOWN: case SDL_MOUSEBUTTONUP: return e->button.which != INJ;
    case SDL_MOUSEWHEEL: return e->wheel.which != INJ;
    case SDL_KEYDOWN: case SDL_KEYUP: return e->key.keysym.unused != INJ;
    case SDL_TEXTINPUT: return 1;
    case SDL_WINDOWEVENT: return e->window.event == SDL_WINDOWEVENT_FOCUS_LOST;
    default: return 0;
    }
}
static uint32_t T0;
__attribute__((constructor)) static void record_t0(void) { T0 = now_ms(); }
typedef struct { uint32_t ms; int kind, a, b; } Act;  // kind: 0 move, 1 button down, 2 button up (a: SDL button), 3 key down, 4 key up, 5 wheel, 6 char, 7 close
static Act ACTS[256];
static int NACTS, NEXT_ACT = -1;
static void script_load(void) {
    NEXT_ACT = 0;
    const char *s = getenv("AS64MAC_INPUT_SCRIPT");
    for (; s && *s && NACTS < 250; s = strchr(s, ';') ? strchr(s, ';') + 1 : "") {
        char kind[16] = "";
        double t = 0;
        int x = 0, y = 0;
        if (sscanf(s, "%lf:%15[a-z]:%i,%i", &t, kind, &x, &y) < 3) { fprintf(stderr, "[as64mac] input script: bad item %s\n", s); continue; }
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
        else if (!strcmp(kind, "char")) ACTS[NACTS++] = (Act){ms, 6, x, 0};
        else if (!strcmp(kind, "close")) ACTS[NACTS++] = (Act){ms, 7, 0, 0};  // the window's close button (profiling runs end via ExitProcess)
        else fprintf(stderr, "[as64mac] input script: unknown action %s\n", kind);
    }
    if (s && *s) {  // teftiş 3 k8: say what was cut instead of dropping it silently
        int left = 1;
        for (const char *p = s; (p = strchr(p, ';')); p++) left++;
        fprintf(stderr, "[as64mac] input script: room for %d actions only, %d items not run: %s\n", NACTS, left, s);
    }
    for (int i = 1; i < NACTS; i++)  // stable insertion sort by time
        for (int j = i; j > 0 && ACTS[j - 1].ms > ACTS[j].ms; j--) { Act t = ACTS[j]; ACTS[j] = ACTS[j - 1], ACTS[j - 1] = t; }
}
static void translate(SDL_Event *e);
static void script_step(void) {  // main thread, from pump(): the items due, in time order
    if (!SCRIPTED) return;
    if (NEXT_ACT < 0) script_load();
    uint32_t t = now_ms() - T0;
    // items wait for the game's window: before it there is nowhere to send them (teftiş 3 k9)
    while (NEXT_ACT < NACTS && ACTS[NEXT_ACT].ms <= t && win(FOCUS ? FOCUS : HWND_LO)) {
        Act *a = &ACTS[NEXT_ACT++];
        // a late item (the game was busy) delays the rest, so a release can't land in the same frame as its press
        for (int j = NEXT_ACT; j < NACTS; j++) ACTS[j].ms += t - a->ms;
        uint64_t h = FOCUS ? FOCUS : HWND_LO;
        Win *w = win(h);
        uint32_t id = w && w->sdl ? SDL_GetWindowID(w->sdl) : 0;
        SDL_Event e;
        memset(&e, 0, sizeof e);
        int px = 0, py = 0;
        if (w) guest_to_pt(w, a->kind == 0 ? a->a : MX, a->kind == 0 ? a->b : MY, &px, &py);  // buttons/wheel: at the pointer
        if (a->kind == 0) e.motion = (SDL_MouseMotionEvent){.type = SDL_MOUSEMOTION, .windowID = id, .which = INJ, .x = px, .y = py};
        else if (a->kind <= 2)
            e.button = (SDL_MouseButtonEvent){.type = a->kind == 1 ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP, .windowID = id, .which = INJ, .button = (uint8_t)a->a,
                                              .state = a->kind == 1, .clicks = (uint8_t)(a->b ? a->b : 1), .x = px, .y = py};
        else if (a->kind == 7) {
            fprintf(stderr, "[as64mac] input script t=%.2f s: close -> hwnd %#llx\n", t / 1000.0, (unsigned long long)h);
            post(h, WM_CLOSE, 0, 0);
            continue;
        }
        else if (a->kind == 6) {  // a typed character (UTF-16 unit), as SDL_TEXTINPUT gives the game
            fprintf(stderr, "[as64mac] input script t=%.2f s: char %#x -> hwnd %#llx\n", t / 1000.0, a->a, (unsigned long long)h);
            post(h, WM_CHAR, (uint64_t)(uint16_t)a->a, 1);
            continue;
        }
        else if (a->kind == 5) e.wheel = (SDL_MouseWheelEvent){.type = SDL_MOUSEWHEEL, .windowID = id, .which = INJ, .y = a->a};
        else {
            SDL_Scancode sc = SDL_SCANCODE_UNKNOWN;
            for (int i = 1; i < SDL_NUM_SCANCODES && !sc; i++) if (vk_of((SDL_Scancode)i) == (uint32_t)a->a) sc = (SDL_Scancode)i;
            if (!sc) fprintf(stderr, "[as64mac] input script: VK %#x has no key here, not sent\n", a->a);  // teftiş 3 k7
            e.key = (SDL_KeyboardEvent){.type = a->kind == 3 ? SDL_KEYDOWN : SDL_KEYUP, .windowID = id, .state = a->kind == 3,
                                        .keysym = {.scancode = sc, .sym = SDL_GetKeyFromScancode(sc), .unused = INJ}};
        }
        fprintf(stderr, "[as64mac] input script t=%.2f s: %s %d,%d -> hwnd %#llx\n", t / 1000.0,
                (const char *[]){"move", "down", "up", "keydown", "keyup", "wheel"}[a->kind], a->a, a->b, (unsigned long long)h);
        translate(&e);  // not SDL_PushEvent: sdl2-compat (SDL3) crashes on synthetic key/text events
        // a real printable key also types its character (the text event SDL sends after it; unshifted) (teftiş 3 k7)
        if (a->kind == 3 && e.key.keysym.sym >= 32 && e.key.keysym.sym < 127) post(h, WM_CHAR, (uint64_t)e.key.keysym.sym, 1);
    }
}
static void translate(SDL_Event *e) {
    uint64_t h;
    if (SCRIPTED && real_input(e)) {  // the game plays on, but the user's pointer is not kept in it (teftiş 3 k6)
        if (e->type == SDL_WINDOWEVENT && (h = hwnd_of_sdl(e->window.windowID)) && win(h)) SDL_SetWindowGrab(win(h)->sdl, SDL_FALSE);
        return;
    }
    switch (e->type) {
    case SDL_QUIT: post(FOCUS, WM_CLOSE, 0, 0); break;
    case SDL_WINDOWEVENT:
        if (!(h = hwnd_of_sdl(e->window.windowID))) break;
        switch (e->window.event) {
        case SDL_WINDOWEVENT_CLOSE: post(h, WM_CLOSE, 0, 0); break;
        case SDL_WINDOWEVENT_FOCUS_GAINED: activate(h); break;
        case SDL_WINDOWEVENT_FOCUS_LOST:  // Cmd+Tab, Mission Control: the mouse is free while another app is in front
            if (win(h)) SDL_SetWindowGrab(win(h)->sdl, SDL_FALSE);
            post(h, WM_ACTIVATE, 0, 0), post(h, WM_KILLFOCUS, 0, 0), post(h, WM_ACTIVATEAPP, 0, 0);
            break;
        case SDL_WINDOWEVENT_SIZE_CHANGED: {
            Win *w = win(h);
            if (w->fullscreen) break;  // the client keeps the swap chain's size; the layer stretches it
            // A display-sized client (windowed fullscreen) keeps its size too: minimizing takes the SDL window out of
            // desktop fullscreen to its old windowed size (1280x720), and the game would shrink its back buffer to it
            // and keep that after the restore (2026-11-24: picture squeezed between black bars).
            uint32_t dw, dh;
            screen_px(&dw, &dh);
            if ((uint32_t)w->w == dw && (uint32_t)w->h == dh) break;
            int nw = pt2px(e->window.data1), nh = pt2px(e->window.data2);
            if (abs(nw - w->w) <= 1 && abs(nh - w->h) <= 1) break;  // whole points can't hold an odd pixel size
            w->w = nw, w->h = nh;
            post(h, WM_SIZE, 0, (uint64_t)((uint32_t)w->h << 16 | ((uint32_t)w->w & 0xffff)));
            break;
        }
        case SDL_WINDOWEVENT_MINIMIZED:
            if (win(h) && win(h)->dxgi) USER32_MINIMIZED = 1;
            post(h, WM_SIZE, 1, 0);  // SIZE_MINIMIZED
            break;
        case SDL_WINDOWEVENT_MOVED: {  // dragged (or SetWindowPos): its place, and WM_WINDOWPOSCHANGED (AS64 saves window/location)
            Win *w = win(h);
            uint32_t dw, dh;
            screen_px(&dw, &dh);
            if (!w || w->fullscreen || ((uint32_t)w->w == dw && (uint32_t)w->h == dh)) break;  // covers the display at 0,0
            w->x = pt2px(e->window.data1), w->y = pt2px(e->window.data2);
            uint64_t p = (uint64_t)(uintptr_t)w->winpos;  // WINDOWPOS: hwnd, hwndInsertAfter, x @16, y @20, cx, cy, flags @32
            memset(w->winpos, 0, sizeof w->winpos);
            wr64(p, h), wr32(p + 16, (uint32_t)w->x), wr32(p + 20, (uint32_t)w->y), wr32(p + 24, (uint32_t)w->w), wr32(p + 28, (uint32_t)w->h);
            wr32(p + 32, 0x5);  // SWP_NOSIZE | SWP_NOZORDER
            post(h, WM_WINDOWPOSCHANGED, 0, p);
            break;
        }
        case SDL_WINDOWEVENT_RESTORED: {  // SIZE_RESTORED with the client size, as Windows sends after a minimize
            Win *w = win(h);
            if (w && w->dxgi) USER32_MINIMIZED = 0;
            if (w) post(h, WM_SIZE, 0, (uint64_t)((uint32_t)w->h << 16 | ((uint32_t)w->w & 0xffff)));
            break;
        }
        case SDL_WINDOWEVENT_EXPOSED: post(h, WM_PAINT, 0, 0); break;
        }
        break;
    case SDL_KEYDOWN: case SDL_KEYUP: {
        static uint8_t held[SDL_NUM_SCANCODES];  // the VK a key went down as: its up is the same key even if the layout changed
        SDL_Scancode ks = e->key.keysym.scancode;
        int down = e->type == SDL_KEYDOWN, ext = extended(ks);
        uint32_t vk = (unsigned)ks < SDL_NUM_SCANCODES && !down && held[ks] ? held[ks] : vk_of(ks), sv = side_vk(ks);
        if (!vk) break;
        if ((unsigned)ks < SDL_NUM_SCANCODES) held[ks] = down ? (uint8_t)vk : 0;
        KEYSTATE[vk] = down ? 0x80 : 0;
        if (sv) KEYSTATE[sv] = down ? 0x80 : 0;
        if (down) __atomic_store_n(&PRESSED[vk], 1, __ATOMIC_RELAXED), __atomic_store_n(&PRESSED[sv ? sv : vk], 1, __ATOMIC_RELAXED);
        int alt = KEYSTATE[0x12] != 0;
        if (!(h = hwnd_of_sdl(e->key.windowID))) h = FOCUS;
        uint32_t sc = ks == SDL_SCANCODE_RSHIFT ? 0x36 : scan_of(us_vk(ks));  // the physical key's scan code
        uint32_t lp = 1 | sc << 16 | (ext ? 1u << 24 : 0) | (e->key.repeat ? 1u << 30 : 0) | (down ? 0 : 3u << 30) | (alt ? 1u << 29 : 0);
        if (down && !e->key.repeat) {
            uint32_t mods = (alt ? 1 : 0) | (KEYSTATE[0x11] ? 2 : 0) | (KEYSTATE[0x10] ? 4 : 0);
            uint32_t hv = vk == 0x7B ? 0x2C : vk;  // Mac keyboards have no PrintScreen: F12 stands in for it (mow4mac)
            for (int i = 0; i < NHOTKEYS; i++)
                if (HOTKEYS[i].vk == hv && HOTKEYS[i].mods == mods) {
                    post(HOTKEYS[i].hwnd ? HOTKEYS[i].hwnd : h, WM_HOTKEY, HOTKEYS[i].id, hv << 16 | mods);
                    return;
                }
        }
        if (RAW_KBD) {  // RAWKEYBOARD: MakeCode, Flags (RI_KEY_BREAK 1, RI_KEY_E0 2), Reserved, VKey, Message, ExtraInformation
            uint16_t k[8] = {(uint16_t)sc, (uint16_t)((down ? 0 : 1) | (ext ? 2 : 0)), 0, (uint16_t)vk, (uint16_t)(down ? WM_KEYDOWN : WM_KEYUP)};
            raw_post(RAW_KBD, 1, k, 16);
        }
        post(h, alt || vk == 0x12 ? (down ? WM_SYSKEYDOWN : WM_SYSKEYUP) : (down ? WM_KEYDOWN : WM_KEYUP), vk, lp);
        // DXGI's Alt+Enter (AS64 doesn't turn it off with DXGI_MWA_NO_ALT_ENTER): a swap chain's window goes fullscreen
        // or back; the game reads it through GetFullscreenState / GetDesc (d3d11.m sync_windowed), as on Windows.
        Win *kw = win(h);
        if (down && !e->key.repeat && vk == 0x0D && alt && kw && kw->dxgi) {
            fprintf(stderr, "[user32] Option+Enter: fullscreen %s\n", kw->fullscreen ? "off" : "on");
            user32_set_fullscreen(h, !kw->fullscreen);
        }
        if (down && (vk == 0x08 || vk == 0x0D || vk == 0x1B || vk == 0x09)) post(h, WM_CHAR, vk, lp);  // no SDL text for these
        break;
    }
    case SDL_TEXTINPUT: {  // UTF-8 -> WM_CHAR per UTF-16 unit
        uint16_t u[32];
        uint32_t n = utf8_to_utf16(e->text.text, (uint64_t)(uintptr_t)u, 32);
        for (uint32_t i = 0; i < n && i < 32; i++) post(hwnd_of_sdl(e->text.windowID), WM_CHAR, u[i], 1);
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
        if (down) __atomic_store_n(&PRESSED[mk == 0x10 ? 4 : mk >= 0x20 ? 5 + (mk == 0x40) : mk], 1, __ATOMIC_RELAXED);  // VK_*BUTTON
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
        post(hwnd_of_sdl(e->wheel.windowID), WM_MOUSEWHEEL, (uint64_t)((uint32_t)(uint16_t)(int16_t)(e->wheel.y * 120) << 16 | mouse_wp()),
             (uint32_t)((sy & 0xffff) << 16 | (sx & 0xffff)));
        break;
    }
    }
}
static void pump(int wait_ms) {  // main thread only
    main_tick();
    script_step();
    SDL_Event e;
    if (SDL_WasInit(SDL_INIT_EVENTS) && (wait_ms > 0 ? SDL_WaitEventTimeout(&e, wait_ms) : SDL_PollEvent(&e))) {
        translate(&e);
        while (SDL_PollEvent(&e)) translate(&e);
    } else if (wait_ms > 0 && !SDL_WasInit(SDL_INIT_EVENTS)) usleep((useconds_t)wait_ms * 1000);
    timers();
}
// MSG (x64, 48 bytes): hwnd @0, message @8, wParam @16, lParam @24, time @32, pt @36, lPrivate @44
static void put_msg(uint64_t p, const Msg *m) {
    wr64(p, m->hwnd), wr32(p + 8, m->msg), wr32(p + 12, 0), wr64(p + 16, m->wp), wr64(p + 24, m->lp), wr32(p + 32, m->time);
    wr32(p + 36, (uint32_t)m->x), wr32(p + 40, (uint32_t)m->y), wr32(p + 44, 0);
}
// GetMessageW(MSG *, hwnd, min, max): blocks; 0 for WM_QUIT. shortcut: the filters are ignored.
HOST(user32, GetMessageW) {
    Msg m;
    int slot = cur_slot(c);
    // Test only: AS64MAC_TEST_STALL=<s> stalls this (window) thread 12 s once, <s> s after its first GetMessageW, so the
    // game's hang watchdog (8 s, eMainThread.cpp) writes log/hang_*.txt with every thread's stack (StackWalk64, TODO 30).
    static time_t stall_at = -2;
    if (stall_at == -2) { const char *e = getenv("AS64MAC_TEST_STALL"); stall_at = e ? time(NULL) + atoi(e) : -1; }
    if (stall_at >= 0 && time(NULL) >= stall_at) {
        stall_at = -1;
        fprintf(stderr, "[as64mac] AS64MAC_TEST_STALL: window thread sleeps 12 s\n");
        sleep(12);
    }
    for (serve_sent(c, slot); !take(slot, &m); serve_sent(c, slot)) {
        if (is_main()) pump(5);
        else timers(), wait_queue(slot, 10);
    }
    put_msg(ARG(0), &m);
    ret_i32(c, m.msg != WM_QUIT);
}
HOST(user32, TranslateMessage) { ret_i32(c, 0); }  // WM_CHAR comes from SDL text input already
HOST(user32, DispatchMessageW) {
    uint64_t m = ARG(0);
    uint32_t msg = rd32(m + 8);
    if (msg == WM_TIMER && rd64(m + 24)) {  // a TIMERPROC(hwnd, WM_TIMER, id, time)
        uint64_t a[4] = {rd64(m), WM_TIMER, rd64(m + 16), now_ms()};
        return ret_i64(c, call_guest(c, rd64(m + 24), 4, a));
    }
    ret_i64(c, wndproc_call(c, rd64(m), msg, rd64(m + 16), rd64(m + 24)));
}

// ---- cursor and mouse ----
int USER32_MINIMIZED;
static int CURSOR_COUNT, CURSOR_NONE, CURSOR_VISIBLE = 1;  // CURSOR_NONE: SetCursor(NULL) is in force
static void cursor_visibility(void) {  // main thread: shown while ShowCursor's count is >= 0 and a cursor is set
    int v = __atomic_load_n(&CURSOR_COUNT, __ATOMIC_RELAXED) >= 0 && !__atomic_load_n(&CURSOR_NONE, __ATOMIC_RELAXED);
    if (v != CURSOR_VISIBLE && SDL_WasInit(SDL_INIT_VIDEO)) SDL_ShowCursor(v ? SDL_ENABLE : SDL_DISABLE), CURSOR_VISIBLE = v;
}
HOST(user32, ShowCursor) {  // -> the new display count
    int n = __atomic_add_fetch(&CURSOR_COUNT, ARG(0) ? 1 : -1, __ATOMIC_RELAXED);
    if (SDL_WasInit(SDL_INIT_VIDEO)) MAIN(cursor_visibility());
    ret_i32(c, (uint32_t)n);
}
// The game's hardware cursor (eGUICursor.cpp): for each new shape it fills a 128x128 32-bit DIB section (the picture
// in its top left, at the interface's scale), makes an icon with CreateIconIndirect, SetCursor's it from its render
// thread, and DestroyIcon's the previous one. An icon here is a copy of the colour bitmap's pixels (the mask is
// unused: the colour bitmap has alpha); the main thread makes it a colour cursor at backing-pixel size and shows
// it (cursor_apply, through SDL3: gdi32.m). Nothing waits for the main thread (mow4mac: an on_main version deadlocked the menu).
// shortcut: a colour bitmap whose alpha is all zero would use the mask on Windows; here it shows nothing; AS64's never is.
enum { ICON_LO = 0x00060010, ICONS = 64 };
static struct { uint32_t *px; void *cur; int w, h, hx, hy, used, dead; } ICON[ICONS];
static pthread_mutex_t ICON_LOCK = PTHREAD_MUTEX_INITIALIZER;
static uint64_t ICON_WANT, ICON_SHOWN;
static int icon_index(uint64_t h) { return h >= ICON_LO && (h - ICON_LO) % 4 == 0 && (h - ICON_LO) / 4 < ICONS ? (int)((h - ICON_LO) / 4) : -1; }
static void cursor_apply(void) {  // main thread
    if (!SDL_WasInit(SDL_INIT_VIDEO)) return;
    cursor_visibility();
    pthread_mutex_lock(&ICON_LOCK);
    uint64_t want = ICON_WANT;
    int i = icon_index(want);
    if (want != ICON_SHOWN) {
        if (i >= 0 && ICON[i].used) {
            if (!ICON[i].cur) ICON[i].cur = gdi_make_cursor(ICON[i].px, ICON[i].w, ICON[i].h, ICON[i].hx, ICON[i].hy);
            gdi_set_cursor(ICON[i].cur);
        } else gdi_set_cursor(NULL);  // NULL or a stock icon: the system arrow
        ICON_SHOWN = want;
    }
    for (int k = 0; k < ICONS; k++)  // destroyed icons, once not shown
        if (ICON[k].used && ICON[k].dead && ICON_SHOWN != ICON_LO + 4u * (uint64_t)k) {
            gdi_free_cursor(ICON[k].cur);
            free(ICON[k].px);
            memset(&ICON[k], 0, sizeof ICON[k]);
        }
    pthread_mutex_unlock(&ICON_LOCK);
}
// SetCursor(NULL) hides the cursor (the splash: eDeviceWindowSplash.cpp) until a cursor is set again; the next
// main_tick applies it (cursor_apply).
HOST(user32, SetCursor) {
    __atomic_store_n(&CURSOR_NONE, ARG(0) == 0, __ATOMIC_RELAXED);
    ret_i64(c, __atomic_exchange_n(&ICON_WANT, ARG(0), __ATOMIC_RELAXED));
}
HOST(user32, LoadIconW) { ret_i64(c, 0x30001); }  // a stock icon handle (the window icon: macOS shows the app's)
HOST(user32, CreateIconIndirect) {  // (ICONINFO *, x64: fIcon @0, xHotspot @4, yHotspot @8, hbmMask @16, hbmColor @24)
    uint64_t ii = ARG(0);
    int w, h;
    uint32_t *px = rd64(ii + 24) ? gdi_bitmap_pixels(rd64(ii + 24), &w, &h) : NULL;
    if (!px) {
        fprintf(stderr, "unimplemented import user32.dll!CreateIconIndirect(colour bitmap %#llx: none or not 32-bit)\n",
                (unsigned long long)rd64(ii + 24));
        exit(9);
    }
    pthread_mutex_lock(&ICON_LOCK);
    for (int i = 0; i < ICONS; i++)
        if (!ICON[i].used) {
            ICON[i].px = px, ICON[i].w = w, ICON[i].h = h, ICON[i].hx = (int)rd32(ii + 4), ICON[i].hy = (int)rd32(ii + 8), ICON[i].used = 1;
            pthread_mutex_unlock(&ICON_LOCK);
            if (rt_once("cursor")) fprintf(stderr, "[as64mac] cursor: game cursor %dx%d hot spot %d,%d\n", w, h, ICON[i].hx, ICON[i].hy);
            return ret_i64(c, ICON_LO + 4 * (uint64_t)i);
        }
    pthread_mutex_unlock(&ICON_LOCK);
    free(px);
    ret_i64(c, 0);  // 64 icons alive at once: the game destroys each before the next
}
HOST(user32, DestroyIcon) {
    int i = icon_index(ARG(0));
    pthread_mutex_lock(&ICON_LOCK);
    if (i >= 0 && ICON[i].used) ICON[i].dead = 1;  // freed by cursor_apply once not shown
    pthread_mutex_unlock(&ICON_LOCK);
    ret_i32(c, 1);
}
// LoadImageW(instance, name, type, cx, cy, flags): a bitmap file (IMAGE_BITMAP 0, LR_LOADFROMFILE 0x10, the splash's
// picture) at its own size; other kinds stop.
HOST(user32, LoadImageW) {
    char name[1024] = "", hp[1024];
    if (ARG(2) != 0 || !(ARG(5) & 0x10) || ARG(3) || ARG(4) || ARG(1) < 0x10000) {
        fprintf(stderr, "unimplemented import user32.dll!LoadImageW(type %llu, flags %#llx, %llux%llu)\n", (unsigned long long)ARG(2),
                (unsigned long long)ARG(5), (unsigned long long)ARG(3), (unsigned long long)ARG(4));
        exit(9);
    }
    uint64_t h = utf16_to_utf8(ARG(1), name, sizeof name) && host_path(name, hp, sizeof hp) ? gdi_load_bmp(hp) : 0;
    if (!h) fprintf(stderr, "[as64mac] LoadImageW(%s): not loaded\n", name), set_last_error(c, 2 /* ERROR_FILE_NOT_FOUND */);
    ret_i64(c, h);
}
static Win *mouse_win(void) { Win *w = win(MOUSE_HWND); return w ? w : win(FOCUS); }  // MX/MY are relative to it
HOST(user32, GetCursorPos) {  // screen pixels; ScreenToClient(hwnd) subtracts the same w->x, w->y
    Win *w = mouse_win();
    wr32(ARG(0), (uint32_t)(MX + (w ? w->x : 0))), wr32(ARG(0) + 4, (uint32_t)(MY + (w ? w->y : 0)));
    ret_i32(c, 1);
}
HOST(user32, SetCursorPos) {
    Win *w = mouse_win();
    if (w) {
        MX = (int)ARG(0) - w->x, MY = (int)ARG(1) - w->y;
        int gx = MX, gy = MY;
        // a scripted run leaves the real cursor to the user (TODO 60): the game sees the position, the pointer stays
        if (!SCRIPTED) on_main(^{ int wx, wy; guest_to_pt(w, gx, gy, &wx, &wy); SDL_WarpMouseInWindow(w->sdl, wx, wy); });
    }
    ret_i32(c, 1);
}
HOST(user32, ClipCursor) {  // grab only while the window has the keyboard focus; FOCUS_GAINED re-applies it
    Win *w = win(FOCUS);
    GRAB_WANT = ARG(0) != 0;
    if (w) { SDL_Window *s = w->sdl; MAIN(SDL_SetWindowGrab(s, GRAB_WANT && (SDL_GetWindowFlags(s) & SDL_WINDOW_INPUT_FOCUS) ? SDL_TRUE : SDL_FALSE)); }
    ret_i32(c, 1);
}
HOST(user32, mouse_event) {}  // synthesized input: shortcut: dropped
HOST(user32, GetDoubleClickTime) { ret_i32(c, 500); }  // the Windows default (ms)
HOST(user32, PtInRect) {  // (RECT *, POINT by value: x low, y high)
    int32_t x = (int32_t)ARG(1), y = (int32_t)(ARG(1) >> 32);
    uint64_t r = ARG(0);
    ret_i32(c, x >= (int32_t)rd32(r) && x < (int32_t)rd32(r + 8) && y >= (int32_t)rd32(r + 4) && y < (int32_t)rd32(r + 12));
}
HOST(user32, SetRect) { put_rect(ARG(0), (int)ARG(1), (int)ARG(2), (int)ARG(3), (int)ARG(4)); ret_i32(c, 1); }
HOST(user32, IsCharAlphaW) {
    uint32_t ch = (uint32_t)ARG(0) & 0xffff;
    ret_i32(c, iswalpha_l(ch, nls_locale()) != 0);  // C1_ALPHA, as GetStringTypeW (kernel32_proc.c) gives it
}
HOST(user32, IsCharAlphaNumericW) {
    uint32_t ch = (uint32_t)ARG(0) & 0xffff;
    ret_i32(c, iswalnum_l(ch, nls_locale()) != 0);
}

// ---- keyboard layout (the active macOS one, user32_layout_load) and hot keys ----
HOST(user32, GetKeyboardLayout) { ret_i64(c, KL_HKL); }
HOST(user32, GetKeyboardLayoutNameA) { memcpy(ARG_PTR(0), KL_NAME, 9); ret_i32(c, 1); }
static uint32_t us_map_vk(uint32_t code, uint32_t t);
static uint32_t map_vk(uint32_t code, uint32_t t) {  // the layout's: a moved key's scan code is where it sits
    if (t == 0) {
        for (int sc = 0; sc < SDL_NUM_SCANCODES; sc++)
            if (LAYOUT_VK[sc] && LAYOUT_VK[sc] == code) return scan_of(us_vk((SDL_Scancode)sc));
        int gone = 0;  // a US VK the layout gave to another key and gave this key none of
        for (int sc = 0; sc < SDL_NUM_SCANCODES; sc++) gone |= LAYOUT_VK[sc] && us_vk((SDL_Scancode)sc) == code;
        return gone ? 0 : us_map_vk(code, t);
    }
    uint32_t u = us_map_vk(code, t);
    for (int sc = 0; sc < SDL_NUM_SCANCODES; sc++)
        if (LAYOUT_VK[sc] && us_vk((SDL_Scancode)sc) == u) return LAYOUT_VK[sc];
    return u;
}
static uint32_t us_map_vk(uint32_t code, uint32_t t) {  // MAPVK_VK_TO_VSC 0, VSC_TO_VK 1, VK_TO_CHAR 2, VSC_TO_VK_EX 3
    if (t == 0) return scan_of(code);
    if (t == 2) return (code >= 'A' && code <= 'Z') || (code >= '0' && code <= '9') || code == ' ' ? code : 0;
    if (t == 3) switch (code) {  // left/right modifiers (mow4mac: Shift bindings read VK_LSHIFT/VK_RSHIFT)
        case 0x2A: return 0xA0; case 0x36: return 0xA1; case 0x1D: return 0xA2; case 0xE01D: return 0xA3;
        case 0x38: return 0xA4; case 0xE038: return 0xA5;
        }
    if (code == 0x35) return 0xBF;  // '/' is VK_OEM_2 (keypad / is the extended 0xE035)
    if (code == 0x37) return 0x6A;  // keypad * is VK_MULTIPLY (PrintScreen is the extended 0xE037)
    // All VKs: below 0xA0 missed the OEM keys (- = [ ] ; ' , . / ` \\ and VK_OEM_102). Ascending, so Shift/Ctrl/Alt beat VK_L*/R*.
    for (uint32_t vk = 1; vk < 0xFF; vk++) if (scan_of(vk) == code && code && vk != 0x13) return vk;  // 0x45 is NumLock, not Pause
    return 0;
}
HOST(user32, MapVirtualKeyW) { ret_i32(c, map_vk((uint32_t)ARG(0), (uint32_t)ARG(1))); }
HOST(user32, MapVirtualKeyExW) { ret_i32(c, map_vk((uint32_t)ARG(0), (uint32_t)ARG(1))); }  // (.., layout): the active one (AS64 passes GetKeyboardLayout's)
// A matching key press posts WM_HOTKEY (wParam id, lParam vk << 16 | MOD_ALT 1 / CONTROL 2 / SHIFT 4) instead of WM_KEYDOWN.
HOST(user32, RegisterHotKey) {  // (hwnd, id, modifiers, vk)
    if (NHOTKEYS == 16) return fprintf(stderr, "[as64mac] RegisterHotKey: all 16 slots in use\n"), ret_i32(c, 0);
    HOTKEYS[NHOTKEYS].hwnd = ARG(0), HOTKEYS[NHOTKEYS].id = (uint32_t)ARG(1), HOTKEYS[NHOTKEYS].mods = (uint32_t)ARG(2) & 7;
    HOTKEYS[NHOTKEYS++].vk = (uint32_t)ARG(3);
    ret_i32(c, 1);
}
HOST(user32, UnregisterHotKey) {
    for (int i = 0; i < NHOTKEYS; i++)
        if (HOTKEYS[i].hwnd == ARG(0) && HOTKEYS[i].id == (uint32_t)ARG(1)) { HOTKEYS[i] = HOTKEYS[--NHOTKEYS]; return ret_i32(c, 1); }
    ret_i32(c, 0);
}

// ---- display metrics and monitors (one: the main display, in backing pixels) ----
HOST(user32, GetSystemMetrics) {
    uint32_t w, h;
    screen_px(&w, &h);
    switch ((int32_t)ARG(0)) {
    case 0: case 16: case 78: return ret_i32(c, w);  // SM_CXSCREEN, SM_CXFULLSCREEN, SM_CXVIRTUALSCREEN
    case 1: case 17: case 79: return ret_i32(c, h);
    case 80: return ret_i32(c, 1);                   // SM_CMONITORS
    case 36: case 37: return ret_i32(c, 4);          // SM_CXDOUBLECLK
    case 43: return ret_i32(c, 3);                   // SM_CMOUSEBUTTONS
    case 19: return ret_i32(c, 1);                   // SM_MOUSEPRESENT
    case 75: return ret_i32(c, 1);                   // SM_MOUSEWHEELPRESENT
    default: return ret_i32(c, 0);
    }
}
#define HMONITOR 0x10001ull
HOST(user32, MonitorFromWindow) { ret_i64(c, HMONITOR); }
HOST(user32, MonitorFromRect) { ret_i64(c, HMONITOR); }
HOST(user32, GetMonitorInfoW) {  // MONITORINFO(EX): cbSize, rcMonitor, rcWork, dwFlags[, szDevice[32]]
    uint64_t mi = ARG(1);
    uint32_t w, h;
    if (ARG(0) != HMONITOR) return ret_i32(c, 0);
    screen_px(&w, &h);
    put_rect(mi + 4, 0, 0, (int)w, (int)h);
    int l, t, r, b;
    work_px(&l, &t, &r, &b);
    put_rect(mi + 20, l, t, r, b);
    wr32(mi + 36, 1);  // MONITORINFOF_PRIMARY
    if (rd32(mi) >= 104) utf8_to_utf16("\\\\.\\DISPLAY1", mi + 40, 32);
    ret_i32(c, 1);
}
// EnumDisplaySettingsW(device, mode index or ENUM_CURRENT_SETTINGS -1 / ENUM_REGISTRY_SETTINGS -2, DEVMODEW *): the
// current mode only (index 0 too). DEVMODEW: dmSize @68, dmFields @72, dmBitsPerPel @168, dmPelsWidth @172,
// dmPelsHeight @176, dmDisplayFrequency @184.
HOST(user32, EnumDisplaySettingsW) {
    uint32_t mode = (uint32_t)ARG(1), w, h;
    if (mode != 0xffffffffu && mode != 0xfffffffeu && mode != 0) return ret_i32(c, 0);
    uint64_t d = ARG(2);
    screen_px(&w, &h);
    CGDisplayModeRef m = CGDisplayCopyDisplayMode(CGMainDisplayID());
    double hz = m ? CGDisplayModeGetRefreshRate(m) : 0;
    if (m) CGDisplayModeRelease(m);
    wr32(d + 168, 32), wr32(d + 172, w), wr32(d + 176, h), wr32(d + 184, hz > 0 ? (uint32_t)(hz + 0.5) : 60);
    wr32(d + 72, rd32(d + 72) | 0x5C0000);  // DM_BITSPERPEL | DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY
    ret_i32(c, 1);
}
// SystemParametersInfoW(action, uiParam, pvParam, winini)
HOST(user32, SystemParametersInfoW) {
    uint32_t a = (uint32_t)ARG(0), w, h;
    uint64_t p = ARG(2);
    screen_px(&w, &h);
    switch (a) {
    case 0x30: if (p) { int l, t, r, b; work_px(&l, &t, &r, &b); put_rect(p, l, t, r, b); } break;  // SPI_GETWORKAREA
    case 0x68: if (p) wr32(p, 3); break;                         // SPI_GETWHEELSCROLLLINES
    case 0x32: case 0x33: case 0x34: case 0x35: case 0x3A: case 0x3B:  // SPI_GET/SET FILTERKEYS, TOGGLEKEYS, STICKYKEYS
        if (p && (a & 1) == 0) { uint32_t sz = rd32(p); memset(ARG_PTR(2), 0, sz > 4 && sz <= 64 ? sz : 8), wr32(p, sz); }
        break;  // a SET is accepted and changes nothing
    default:
        if (rt_once("SystemParametersInfoW")) fprintf(stderr, "[as64mac] SystemParametersInfoW(%#x): 0 (logged once)\n", a);
        if (p && (a & 1) == 0) wr32(p, 0);
    }
    ret_i32(c, 1);
}

// ---- painting, message boxes, clipboard ----
// A window's DC is hwnd + WINDC (the screen's: 0x40001, which GDI draws nothing into: AS64 only makes a DIB section
// with it). GDI draws into the window's buffer; EndPaint / ReleaseDC mark it for the main thread to show.
enum { WINDC = 0x30000 };
uint32_t *user32_dc_lock(uint64_t dc, int *w, int *h) {
    Win *wn = dc > WINDC ? win(dc - WINDC) : NULL;
    if (!wn) return NULL;
    pthread_mutex_lock(&DCLOCK);
    if (!wn->px || wn->pw != wn->w || wn->ph != wn->h) {  // new, or the window was resized: starts black
        free(wn->px);
        wn->pw = wn->w > 0 ? wn->w : 1, wn->ph = wn->h > 0 ? wn->h : 1;
        wn->px = calloc((size_t)wn->pw * wn->ph, 4);
    }
    *w = wn->pw, *h = wn->ph;
    return wn->px;
}
void user32_dc_unlock(void) { pthread_mutex_unlock(&DCLOCK); }
static void dc_done(uint64_t dc) {
    Win *wn = dc > WINDC ? win(dc - WINDC) : NULL;
    if (!wn) return;
    pthread_mutex_lock(&DCLOCK);
    if (wn->px) wn->dirty = 1;
    pthread_mutex_unlock(&DCLOCK);
}
// Main thread: the windows GDI drew into, copied to their SDL window surfaces (scaled to them).
static void paint_apply(void) {
    for (int i = 0; i < MAX_WIN; i++) {
        Win *wn = &WINS[i];
        if (!wn->used || !wn->dirty) continue;
        pthread_mutex_lock(&DCLOCK);
        SDL_Surface *src = wn->px ? SDL_CreateRGBSurfaceWithFormatFrom(wn->px, wn->pw, wn->ph, 32, wn->pw * 4, SDL_PIXELFORMAT_ARGB8888) : NULL;
        SDL_Surface *dst = src ? SDL_GetWindowSurface(wn->sdl) : NULL;
        if (dst) {
            SDL_SetSurfaceBlendMode(src, SDL_BLENDMODE_NONE);
            SDL_BlitScaled(src, NULL, dst, NULL);
            SDL_UpdateWindowSurface(wn->sdl);
        } else if (src && rt_once("paint_apply")) fprintf(stderr, "[as64mac] GDI window surface: %s\n", SDL_GetError());
        if (src) SDL_FreeSurface(src);
        wn->dirty = 0;
        pthread_mutex_unlock(&DCLOCK);
    }
}
HOST(user32, GetDC) { ret_i64(c, win(ARG(0)) ? ARG(0) + WINDC : 0x40001); }
HOST(user32, ReleaseDC) { dc_done(ARG(1)); ret_i32(c, 1); }
// BeginPaint(hwnd, PAINTSTRUCT *) (x64, 72 bytes: hdc @0, fErase @8, rcPaint @12): the whole client is the update
// region; WM_ERASEBKGND's default (the class brush) is done here. shortcut: no WM_ERASEBKGND reaches the window
// procedure (AS64's windows don't handle it).
HOST(user32, BeginPaint) {
    Win *wn = win(ARG(0));
    uint64_t dc = wn ? ARG(0) + WINDC : 0x40001;
    memset(ARG_PTR(1), 0, 72), wr64(ARG(1), dc);
    if (wn) {
        put_rect(ARG(1) + 12, 0, 0, wn->w, wn->h);
        if (wn->brush) gdi_fill_rect(dc, 0, 0, wn->w, wn->h, wn->brush);
    }
    ret_i64(c, dc);
}
HOST(user32, EndPaint) { dc_done(rd64(ARG(1))); ret_i32(c, 1); }
HOST(user32, InvalidateRect) { if (win(ARG(0))) post(ARG(0), WM_PAINT, 0, 0); ret_i32(c, 1); }
HOST(user32, FillRect) {  // (dc, RECT *, brush)
    uint64_t r = ARG(1);
    ret_i32(c, (uint32_t)gdi_fill_rect(ARG(0), (int)rd32(r), (int)rd32(r + 4), (int)rd32(r + 8), (int)rd32(r + 12), ARG(2)));
}
// MessageBoxW/A(hwnd, text, caption, type): the buttons of MB_OK..MB_RETRYCANCEL (type & 0xF); returns the IDxxx picked.
static uint32_t message_box(const char *t, const char *cap, uint32_t type) {
    fprintf(stderr, "[as64mac] MessageBox \"%s\" (type %#x): %s\n", cap, type, t);
    static const struct { int n; int id[3]; const char *name[3]; } B[6] = {
        {1, {1}, {"OK"}}, {2, {1, 2}, {"OK", "Cancel"}}, {3, {3, 4, 5}, {"Abort", "Retry", "Ignore"}},
        {3, {6, 7, 2}, {"Yes", "No", "Cancel"}}, {2, {6, 7}, {"Yes", "No"}}, {2, {4, 2}, {"Retry", "Cancel"}}};
    int k = (type & 0xF) < 6 ? (int)(type & 0xF) : 0, pick = -1;
    // CFUserNotification shows the alert from any thread without the main thread (which may be waiting for this one)
    CFStringRef ct = CFStringCreateWithCString(NULL, cap, kCFStringEncodingUTF8), tt = CFStringCreateWithCString(NULL, t, kCFStringEncodingUTF8);
    CFStringRef b[3] = {NULL, NULL, NULL};
    for (int i = 0; i < B[k].n; i++) b[i] = CFStringCreateWithCString(NULL, B[k].name[i], kCFStringEncodingUTF8);
    CFOptionFlags r = 0;
    if (!CFUserNotificationDisplayAlert(0, (type & 0xF0) == 0x10 ? kCFUserNotificationStopAlertLevel : kCFUserNotificationNoteAlertLevel,
                                        NULL, NULL, NULL, ct, tt, b[0], b[1], b[2], &r))
        pick = B[k].id[(r & 3) == kCFUserNotificationAlternateResponse ? 1 : (r & 3) == kCFUserNotificationOtherResponse ? 2 : 0];
    for (int i = 0; i < 3; i++) if (b[i]) CFRelease(b[i]);
    if (ct) CFRelease(ct);
    if (tt) CFRelease(tt);
    if (pick < 0) pick = (k == 1 || k == 3 || k == 5) ? 2 : k == 4 ? 7 : B[k].id[0];  // no answer: Cancel where there is one
    return (uint32_t)pick;
}
HOST(user32, MessageBoxW) {
    char t[4096], cap[256];
    wstr(ARG(1), t, sizeof t), wstr(ARG(2), cap, sizeof cap);
    ret_i32(c, message_box(t, cap, (uint32_t)ARG(3)));
}
HOST(user32, MessageBoxA) {  // ANSI taken as UTF-8 (the game's ANSI strings are ASCII)
    ret_i32(c, message_box(ARG(1) ? ARG_STR(1) : "", ARG(2) ? ARG_STR(2) : "Error", (uint32_t)ARG(3)));
}
// Clipboard (CF_TEXT 1, CF_BITMAP 2, CF_UNICODETEXT 13) over the macOS pasteboard. A text handle is a pointer to the
// text (GlobalAlloc memory, kernel32). CF_BITMAP: AS64 puts each screenshot on the clipboard (eClipboard::SetBitmap,
// a 32-bit CreateBitmap); it goes on the pasteboard as PNG and the bitmap, owned by the clipboard after this call as on
// Windows, is freed (nothing reads CF_BITMAP back: GetClipboardData is text only). EmptyClipboard clears the pasteboard.
// One thread has the clipboard open at a time, as on Windows (OpenClipboard fails while another has it). The text
// GetClipboardData returns belongs to the clipboard: freed when the next GetClipboardData replaces it.
static pthread_mutex_t CLIP_LOCK = PTHREAD_MUTEX_INITIALIZER;
static pthread_t CLIP_OWNER;
static int CLIP_OPEN;
static void *CLIP_COPY;
HOST(user32, OpenClipboard) {
    pthread_mutex_lock(&CLIP_LOCK);
    int ok = !CLIP_OPEN || pthread_equal(CLIP_OWNER, pthread_self());
    if (ok) CLIP_OPEN = 1, CLIP_OWNER = pthread_self();
    pthread_mutex_unlock(&CLIP_LOCK);
    if (!ok) set_last_error(c, 5);  // ERROR_ACCESS_DENIED
    ret_i32(c, ok);
}
HOST(user32, CloseClipboard) {
    pthread_mutex_lock(&CLIP_LOCK);
    int ok = CLIP_OPEN && pthread_equal(CLIP_OWNER, pthread_self());
    if (ok) CLIP_OPEN = 0;
    pthread_mutex_unlock(&CLIP_LOCK);
    if (!ok) set_last_error(c, 1418);  // ERROR_CLIPBOARD_NOT_OPEN
    ret_i32(c, ok);
}
HOST(user32, EmptyClipboard) {
    MAIN(gdi_pasteboard_clear());
    ret_i32(c, 1);
}
HOST(user32, SetClipboardData) {
    if (ARG(0) == 13 && ARG(1)) {
        size_t n = 0;
        while (rd16(ARG(1) + 2 * n)) n++;
        char *t = malloc(3 * n + 1);  // UTF-8: at most 3 bytes per UTF-16 unit
        utf16_to_utf8(ARG(1), t, 3 * n + 1);
        MAIN(sdl_init(); SDL_SetClipboardText(t));
        free(t);
    }
    else if (ARG(0) == 1 && ARG(1)) { const char *s = ARG_STR(1); MAIN(sdl_init(); SDL_SetClipboardText(s)); }
    else if (ARG(0) == 2 && ARG(1)) {
        int w = 0, h = 0;
        uint32_t *px = gdi_bitmap_pixels(ARG(1), &w, &h);
        __block int ok = 0;
        if (px) MAIN(ok = gdi_pasteboard_image(px, w, h));
        free(px);
        gdi_delete_bitmap(ARG(1));
        if (!ok) return ret_i64(c, 0);  // not 32-bit or not encoded: the game reports "Failed to save screenshot"
    }
    ret_i64(c, ARG(1));
}
HOST(user32, GetClipboardData) {
    __block char *t = NULL;
    MAIN(sdl_init(); t = SDL_GetClipboardText());
    if (!t) return ret_i64(c, 0);
    size_t n = strlen(t) + 1;
    void *g;
    if (ARG(0) == 13) g = malloc(2 * n), utf8_to_utf16(t, (uint64_t)(uintptr_t)g, (uint32_t)n);
    else g = malloc(n), memcpy(g, t, n);
    SDL_free(t);
    pthread_mutex_lock(&CLIP_LOCK);
    void *old = CLIP_COPY;
    CLIP_COPY = g;
    pthread_mutex_unlock(&CLIP_LOCK);
    free(old);
    ret_i64(c, (uint64_t)(uintptr_t)g);
}
