// Self-test for runtime/gdi32.m and its user32 parts, as AS64 uses them: the splash (a BMP file through LoadImageW
// in a memory DC, BitBlt/StretchBlt into a window's DC, FillRect, TextOutW, shown on the SDL window), the cursor (a
// bottom-up V5 DIB section + 1-bit mask -> CreateIconIndirect -> an SDL cursor), GetDIBits, a screenshot on the
// clipboard (CreateBitmap + SetClipboardData(CF_BITMAP) -> PNG on the macOS pasteboard; the user's pasteboard text is
// put back afterwards).
//   clang -O1 -w -ffp-contract=off -Iruntime -I/opt/homebrew/include/SDL2 -D_THREAD_SAFE runtime/rt.c runtime/proc.c \
//       runtime/hle.c runtime/kernel32*.c runtime/user32.c -x objective-c runtime/gdi32.m runtime/gdi_test.c -x none \
//       -L/opt/homebrew/lib -lSDL2 -framework Cocoa -framework CoreGraphics -framework CoreFoundation -framework CoreText \
//       -framework ImageIO -liconv -licucore -framework CoreFoundation -o build/gdi_test && build/gdi_test
#define SDL_MAIN_HANDLED
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#import <AppKit/AppKit.h>

#include "gdi.h"
#include "hle.h"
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
#define N(...) sizeof((uint64_t[]){__VA_ARGS__}) / 8, (uint64_t[]){__VA_ARGS__}
#define G(fn, ...) call_guest(&C, rt_thunk("gdi32.dll", #fn), N(__VA_ARGS__))
#define U(fn, ...) call_guest(&C, rt_thunk("user32.dll", #fn), N(__VA_ARGS__))
#define P64(p) ((uint64_t)(uintptr_t)(p))

HOST(test, wndproc) { ret_i64(c, ARG(1) == 0x81); }  // WM_NCCREATE -> TRUE, else 0

static void *sdl3_sym(const char *n) {  // the SDL3 under sdl2-compat (as gdi32.m finds it)
    for (uint32_t i = 0; i < _dyld_image_count(); i++)
        if (strstr(_dyld_get_image_name(i), "/libSDL3")) return dlsym(dlopen(_dyld_get_image_name(i), RTLD_LAZY | RTLD_NOLOAD), n);
    return NULL;
}
static uint32_t px_at(const uint32_t *p, int stride_px, int x, int y) { return p[(size_t)y * stride_px + x] & 0xFFFFFF; }

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    rt_init();
    rt_thread_init(&C);
    // a 4x2 24-bit BMP (bottom-up file rows): top row red, green, blue, white; bottom row black
    char bmp[] = "/tmp/as64mac_gdi_test.bmp";
    {
        uint8_t f[54 + 2 * 12] = {'B', 'M'};
        *(uint32_t *)(f + 2) = sizeof f, *(uint32_t *)(f + 10) = 54, *(uint32_t *)(f + 14) = 40;
        *(int32_t *)(f + 18) = 4, *(int32_t *)(f + 22) = 2, *(uint16_t *)(f + 26) = 1, *(uint16_t *)(f + 28) = 24;
        uint8_t top[12] = {0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255};  // B,G,R
        memcpy(f + 54 + 12, top, 12);
        FILE *fp = fopen(bmp, "wb");
        fwrite(f, 1, sizeof f, fp), fclose(fp);
    }
    char win[300];
    win_path(bmp, win, sizeof win);
    uint16_t *wname = wstrdup_utf8(win);
    uint64_t pic = U(LoadImageW, 0, P64(wname), 0, 0, 0, 0x10);
    CHECK("LoadImageW bmp file", pic != 0, 1);
    uint8_t bm[32];
    CHECK("GetObjectW BITMAP", (uint32_t)G(GetObjectW, pic, 32, P64(bm)), 32);
    CHECK("  4x2, 32 bpp", *(int32_t *)(bm + 4) == 4 && *(int32_t *)(bm + 8) == 2 && *(uint16_t *)(bm + 18) == 32, 1);
    uint64_t mdc = G(CreateCompatibleDC, 0);
    uint64_t stock = G(SelectObject, mdc, pic);
    CHECK("SelectObject -> the stock bitmap", stock != 0 && stock != pic, 1);
    CHECK("DeleteObject of a selected bitmap fails", (uint32_t)G(DeleteObject, pic), 0);
    CHECK("GetCurrentObject(OBJ_BITMAP)", G(GetCurrentObject, mdc, 7), pic);
    // GetDIBits: the header, then bottom-up rows (row 0 = the bitmap's bottom, black)
    uint8_t v4[108] = {0};
    *(uint32_t *)v4 = 108;
    CHECK("GetDIBits header", (uint32_t)G(GetDIBits, mdc, pic, 0, 2, 0, P64(v4), 0), 2);
    CHECK("  32 bpp, 4x2, size 32", *(uint16_t *)(v4 + 14) == 32 && *(int32_t *)(v4 + 4) == 4 && *(int32_t *)(v4 + 8) == 2 && *(uint32_t *)(v4 + 20) == 32, 1);
    uint32_t dib[8];
    CHECK("GetDIBits bits", (uint32_t)G(GetDIBits, mdc, pic, 0, 2, P64(dib), P64(v4), 0), 2);
    CHECK("  bottom-up: black, then red green blue white", (dib[0] & 0xFFFFFF) == 0 && (dib[4] & 0xFFFFFF) == 0xFF0000 &&
          (dib[5] & 0xFFFFFF) == 0xFF00 && (dib[6] & 0xFFFFFF) == 0xFF && (dib[7] & 0xFFFFFF) == 0xFFFFFF, 1);

    // memory DC -> memory DC: BitBlt exact, StretchBlt 2x nearest
    uint64_t big = G(CreateBitmap, 8, 4, 1, 32, 0), ddc = G(CreateCompatibleDC, 0);
    G(SelectObject, ddc, big);
    uint8_t bb[32];
    G(GetObjectW, big, 32, P64(bb));
    CHECK("BitBlt SRCCOPY", (uint32_t)G(BitBlt, ddc, 1, 1, 4, 2, mdc, 0, 0, 0xCC0020), 1);
    uint32_t got[32];
    G(GetDIBits, ddc, big, 0, 4, P64(got), P64(v4), 0);  // v4 height 2 > 0: bottom-up, 4 lines
    CHECK("  pixel (1,1) red, (4,1) white, (1,2) black", (got[(3 - 1) * 8 + 1] & 0xFFFFFF) == 0xFF0000 &&
          (got[(3 - 1) * 8 + 4] & 0xFFFFFF) == 0xFFFFFF && (got[(3 - 2) * 8 + 1] & 0xFFFFFF) == 0, 1);
    G(SetStretchBltMode, ddc, 3);
    CHECK("StretchBlt 2x", (uint32_t)G(StretchBlt, ddc, 0, 0, 8, 4, mdc, 0, 0, 4, 2, 0xCC0020), 1);
    G(GetDIBits, ddc, big, 0, 4, P64(got), P64(v4), 0);
    CHECK("  (0,0),(1,1) red, (2,0) green, (7,1) white, (0,2) black", (got[3 * 8 + 0] & 0xFFFFFF) == 0xFF0000 && (got[2 * 8 + 1] & 0xFFFFFF) == 0xFF0000 &&
          (got[3 * 8 + 2] & 0xFFFFFF) == 0xFF00 && (got[2 * 8 + 7] & 0xFFFFFF) == 0xFFFFFF && (got[1 * 8 + 0] & 0xFFFFFF) == 0, 1);

    // the cursor: a bottom-up V5 DIB section, a mask, CreateIconIndirect copies the pixels top-down
    uint8_t v5[124] = {0};
    *(uint32_t *)v5 = 124, *(int32_t *)(v5 + 4) = 4, *(int32_t *)(v5 + 8) = 4, *(uint16_t *)(v5 + 12) = 1, *(uint16_t *)(v5 + 14) = 32;
    *(uint32_t *)(v5 + 16) = 3, *(uint32_t *)(v5 + 40) = 0xFF0000, *(uint32_t *)(v5 + 44) = 0xFF00, *(uint32_t *)(v5 + 48) = 0xFF;
    *(uint32_t *)(v5 + 52) = 0xFF000000;
    uint64_t bitsp = 0, sdc = U(GetDC, 0);
    uint64_t color = G(CreateDIBSection, sdc, P64(v5), 0, P64(&bitsp), 0, 0);
    uint64_t mask = G(CreateBitmap, 4, 4, 1, 1, 0);
    CHECK("CreateDIBSection / CreateBitmap mask", color && bitsp && mask, 1);
    ((uint32_t *)(uintptr_t)bitsp)[12] = 0xFF112233;  // memory row 3 of a bottom-up DIB = the top row
    uint8_t ii[32] = {0};
    *(uint32_t *)(ii + 4) = 1, *(uint32_t *)(ii + 8) = 2, *(uint64_t *)(ii + 16) = mask, *(uint64_t *)(ii + 24) = color;
    uint64_t icon = U(CreateIconIndirect, P64(ii));
    CHECK("CreateIconIndirect", icon != 0, 1);
    int w, h;
    uint32_t *cp = gdi_bitmap_pixels(color, &w, &h);
    CHECK("  the copy is top-down", cp && w == 4 && h == 4 && cp[0] == 0xFF112233, 1);
    free(cp);
    U(SetCursor, icon);
    CHECK("SDL video", SDL_InitSubSystem(SDL_INIT_VIDEO), 0);
    user32_main_jobs();  // cursor_apply makes and sets it
    void *(*get3)(void) = sdl3_sym("SDL_GetCursor"), *(*def3)(void) = sdl3_sym("SDL_GetDefaultCursor");
    CHECK("  SDL3 found", get3 && def3, 1);
    CHECK("  the cursor is set", get3 && get3() != def3(), 1);
    U(SetCursor, 0), U(DestroyIcon, icon);
    user32_main_jobs();
    CHECK("  back to the arrow", get3 && get3() == def3(), 1);

    // a window's DC: the class brush in BeginPaint, BitBlt, FillRect, TextOutW, shown after EndPaint
    uint64_t brush = G(CreateSolidBrush, 0x000080);  // RGB(128, 0, 0)
    uint8_t wc[72] = {0};
    *(uint64_t *)(wc + 8) = rt_thunk("test.dll", "wndproc"), *(uint64_t *)(wc + 48) = brush, *(uint64_t *)(wc + 64) = P64(u"gdi_test");
    U(RegisterClassW, P64(wc));
    uint64_t hwnd = U(CreateWindowExW, 0, P64(u"gdi_test"), P64(u"gdi"), 0, 10, 10, 64, 32, 0, 0, 0, 0);
    CHECK("CreateWindowExW", hwnd != 0, 1);
    uint8_t ps[72];
    uint64_t dc = U(BeginPaint, hwnd, P64(ps));
    G(BitBlt, dc, 2, 3, 4, 2, mdc, 0, 0, 0xCC0020);
    uint64_t black = G(CreateSolidBrush, 0);
    int32_t bar[4] = {0, 24, 64, 32};
    CHECK("FillRect", (uint32_t)U(FillRect, dc, P64(bar), black), 1);
    G(DeleteObject, black);
    G(SetBkMode, dc, 1), G(SetTextColor, dc, 0x00FFFF);  // yellow
    CHECK("TextOutW", (uint32_t)G(TextOutW, dc, 30, 0, P64(u"WW"), 2), 1);
    int bw, bh;
    uint32_t *wp = user32_dc_lock(dc, &bw, &bh);
    int yellow = 0;
    for (int i = 0; i < bw * bh; i++) yellow += (wp[i] & 0xFFFFFF) == 0xFFFF00 || ((wp[i] >> 16 & 0xFF) > 0xC0 && (wp[i] >> 8 & 0xFF) > 0xC0 && (wp[i] & 0xFF) < 0x40);
    CHECK("  64x32 buffer", bw == 64 && bh == 32, 1);
    CHECK("  class brush at (0,0), red at (2,3), white at (5,3)", px_at(wp, bw, 0, 0) == 0x800000 && px_at(wp, bw, 2, 3) == 0xFF0000 &&
          px_at(wp, bw, 5, 3) == 0xFFFFFF, 1);
    CHECK("  bar black at (10,28)", px_at(wp, bw, 10, 28), 0);
    CHECK("  text drew yellow pixels", yellow > 4, 1);
    user32_dc_unlock();
    U(EndPaint, hwnd, P64(ps));
    user32_main_jobs();  // paint_apply
    SDL_Surface *ws = SDL_GetWindowSurface(user32_sdl_window(hwnd));
    uint32_t wpx = 0;
    if (ws) {
        SDL_LockSurface(ws);
        SDL_Color col;
        Uint8 r, g, b;
        SDL_GetRGB(*(uint32_t *)((uint8_t *)ws->pixels + 1 * ws->pitch + 4), ws->format, &r, &g, &b);
        (void)col;
        wpx = (uint32_t)r << 16 | (uint32_t)g << 8 | b;
        SDL_UnlockSurface(ws);
    }
    CHECK("  shown on the SDL window surface (class brush colour)", wpx, 0x800000);
    U(DestroyWindow, hwnd);
    CHECK("DeleteDC", (uint32_t)G(DeleteDC, mdc), 1);
    CHECK("DeleteObject after the DC is gone", (uint32_t)G(DeleteObject, pic), 1);
    unlink(bmp);

    // the screenshot path (eClipboard::SetBitmap): a top-down 32-bit CreateBitmap, then EmptyClipboard and
    // SetClipboardData(CF_BITMAP); the pasteboard gets an opaque PNG of the same pixels, the bitmap is freed
    NSPasteboard *pb = [NSPasteboard generalPasteboard];
    NSString *saved = [pb stringForType:NSPasteboardTypeString];
    uint32_t shot[2 * 2] = {0x00ff0000, 0x0000ff00, 0x000000ff, 0x00ffffff};  // top: red, green; bottom: blue, white
    uint64_t sb = G(CreateBitmap, 2, 2, 1, 32, P64(shot));
    U(OpenClipboard, 0);
    U(EmptyClipboard);
    CHECK("EmptyClipboard empties the pasteboard", [pb stringForType:NSPasteboardTypeString] == nil, 1);
    CHECK("SetClipboardData(CF_BITMAP) returns the handle", U(SetClipboardData, 2, sb), sb);
    U(CloseClipboard);
    NSData *png = [pb dataForType:NSPasteboardTypePNG];
    uint32_t cpx[4] = {0};
    if (png) {
        CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)png, NULL);
        CGImageRef img = src ? CGImageSourceCreateImageAtIndex(src, 0, NULL) : NULL;
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGContextRef cg = CGBitmapContextCreate(cpx, 2, 2, 8, 8, cs, kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
        if (img && cg) CGContextDrawImage(cg, CGRectMake(0, 0, 2, 2), img);
        if (cg) CGContextRelease(cg);
        CGColorSpaceRelease(cs);
        if (img) CGImageRelease(img);
        if (src) CFRelease(src);
    }
    CHECK("  a PNG on the pasteboard", png != nil, 1);
    CHECK("  pixels top-down, opaque: red, green / blue, white",
          cpx[0] == 0xffff0000 && cpx[1] == 0xff00ff00 && cpx[2] == 0xff0000ff && cpx[3] == 0xffffffff, 1);
    CHECK("  the bitmap is the clipboard's (freed: DeleteObject fails)", (uint32_t)G(DeleteObject, sb), 0);
    [pb clearContents];
    if (saved) [pb setString:saved forType:NSPasteboardTypeString];
    // The app menu's MetalFX switch (mac_menu_install, from user32's SDL init; defaults domain "gdi_test" here)
    NSMenu *app = [[[NSApp mainMenu] itemArray] firstObject].submenu;
    NSInteger fi = app ? [app indexOfItemWithTitle:@"MetalFX Upscaling"] : -1;
    CHECK("app menu has the MetalFX item", fi >= 0, 1);
    if (fi >= 0) {
        int was = mac_metalfx_wanted();
        CHECK("  its check mark shows the state", [app itemAtIndex:fi].state == (was ? NSControlStateValueOn : NSControlStateValueOff), 1);
        [app performActionForItemAtIndex:fi];
        CHECK("  choosing it flips the state, mark and saved default", mac_metalfx_wanted() == !was &&
              [app itemAtIndex:fi].state == (was ? NSControlStateValueOff : NSControlStateValueOn) &&
              [[NSUserDefaults standardUserDefaults] boolForKey:@"AS64MetalFX"] == !was, 1);
        [app performActionForItemAtIndex:fi];
        CHECK("  choosing it again flips it back", mac_metalfx_wanted() == was, 1);
    }
    NSInteger pi = app ? [app indexOfItemWithTitle:@"FPS Counter"] : -1;
    CHECK("app menu has the FPS Counter item", pi >= 0, 1);
    if (pi >= 0) {
        int was = mac_fps_wanted();
        [app performActionForItemAtIndex:pi];
        CHECK("  choosing it flips the FPS counter", mac_fps_wanted() == !was, 1);
        [app performActionForItemAtIndex:pi];
        CHECK("  and back", mac_fps_wanted() == was, 1);
    }
    printf("%d failure(s)\n", fails);
    return fails != 0;
}
