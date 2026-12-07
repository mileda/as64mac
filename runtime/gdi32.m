// GDI32 (x64) for what AS64 draws with it (its 16 GDI32 imports):
//  - the splash (eDeviceWindowSplash.cpp): a BMP file (user32 LoadImageW) in a memory DC, BitBlt/StretchBlt into the
//    window's DC in WM_PAINT, a status bar (user32 FillRect) and TextOutW;
//  - the hardware cursor (eGUICursor.cpp): a 32-bit DIB section the game fills, a 1-bit mask, user32 CreateIconIndirect;
//  - eImage::WriteBitmap (GetCurrentObject + GetDIBits of a DC's bitmap): no caller in AS64's source, but imported, so
//    done for 32-bit bitmaps;
//  - eClipboard::SetBitmap (CreateBitmap with the bits of each screenshot, eScreen::SaveScreenshot): user32's
//    SetClipboardData(CF_BITMAP) puts it on the macOS pasteboard as PNG (gdi_pasteboard_image).
// Objects are a table: a handle is GDI_LO + 4*index. Pixels are 32-bit B,G,R,A bytes (Windows' layout, also
// CoreGraphics' 32Little skip-first). A window's DC (user32: hwnd + 0x30000) draws into the window's backing buffer
// (user32_dc_lock), which the main thread shows after EndPaint/ReleaseDC. Anything else stops by name.
// Self-test: runtime/gdi_test.c.
#include <dlfcn.h>
#include <mach-o/dyld.h>
#import <AppKit/AppKit.h>
#include <CoreGraphics/CoreGraphics.h>
#include <CoreText/CoreText.h>
#include <ImageIO/ImageIO.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gdi.h"
#include "hle.h"
#include "host.h"
#include "user32.h"

enum { OBJ_PEN = 1, OBJ_BRUSH = 2, OBJ_DC = 3, OBJ_BITMAP = 7, OBJ_MEMDC = 10 };
enum { GDI_LO = 0x00100000, NOBJ = 4096 };
typedef struct {
    int type;              // 0 free, OBJ_BITMAP, OBJ_BRUSH, OBJ_MEMDC
    // bitmap
    int w, h, bpp, stride, bottom_up, dib;
    uint8_t *bits;
    int selected;          // the memory DC (index + 1) it is selected into
    // brush
    uint32_t color;        // COLORREF 0x00BBGGRR
    // memory DC
    uint64_t bitmap, brush;
} Obj;
static Obj OBJ[NOBJ];
static pthread_mutex_t LOCK = PTHREAD_MUTEX_INITIALIZER;  // the table and the DC states
static const uint64_t STOCK_BITMAP = GDI_LO;               // index 0: the 1x1 monochrome bitmap a new memory DC holds
static const uint64_t STOCK_BRUSH = GDI_LO + 4;            // index 1: WHITE_BRUSH, a new DC's brush

static void stop(const char *what) {
    fprintf(stderr, "unimplemented import gdi32.dll!%s\n", what);
    exit(9);
}
static Obj *obj(uint64_t h, int type) {
    if (h < GDI_LO || (h - GDI_LO) % 4 || (h - GDI_LO) / 4 >= NOBJ) return NULL;
    Obj *o = &OBJ[(h - GDI_LO) / 4];
    return o->type && (!type || o->type == type) ? o : NULL;
}
static uint64_t new_obj(int type) {  // under LOCK
    static int next = 2;
    for (int k = 0; k < NOBJ; k++) {
        int i = next++ % NOBJ;
        if (i < 2 || OBJ[i].type) continue;
        memset(&OBJ[i], 0, sizeof OBJ[i]);
        OBJ[i].type = type;
        return GDI_LO + 4 * (uint64_t)i;
    }
    static int logged;
    if (!logged++) fprintf(stderr, "[as64mac] gdi32: all %d GDI objects in use (a leak?); creation returns NULL (logged once)\n", NOBJ);
    return 0;
}
__attribute__((constructor)) static void stock(void) {
    OBJ[0] = (Obj){.type = OBJ_BITMAP, .w = 1, .h = 1, .bpp = 1, .stride = 2, .bits = calloc(1, 2)};
    OBJ[1] = (Obj){.type = OBJ_BRUSH, .color = 0xFFFFFF};
}

// Per-DC state of window/screen DCs (memory DCs keep theirs too, by handle). Defaults: OPAQUE, black text, white
// background, BLACKONWHITE stretching.
typedef struct { uint64_t dc; int bkmode, stretch; uint32_t text, bk; } DCState;
static DCState DCS[256];
static DCState *dcs(uint64_t dc) {  // under LOCK
    DCState *free = NULL;
    for (int i = 0; i < 256; i++) {
        if (DCS[i].dc == dc) return &DCS[i];
        if (!DCS[i].dc && !free) free = &DCS[i];
    }
    static int logged;
    if (!free && !logged++) fprintf(stderr, "[as64mac] gdi32: DC state table full, reusing slots (logged once)\n");
    if (!free) free = &DCS[dc % 256];  // full: reuse one (a DC that went away keeps its slot otherwise)
    *free = (DCState){dc, 2, 1, 0, 0xFFFFFF};
    return free;
}

// ---- surfaces: a DC's pixels ----
typedef struct { uint8_t *p; int w, h, stride; int window; } Surf;
// Locks what it returns: a window DC's buffer (user32's lock) or a memory DC's 32-bit top-down bitmap (LOCK held by
// the caller). 0 for a memory DC without one.
static int surf_of(uint64_t dc, Surf *s, const char *who) {
    int w, h;
    uint32_t *px = user32_dc_lock(dc, &w, &h);
    if (px) { *s = (Surf){(uint8_t *)px, w, h, w * 4, 1}; return 1; }
    Obj *d = obj(dc, OBJ_MEMDC);
    if (!d) {
        fprintf(stderr, "unimplemented import gdi32.dll!%s(dc %#llx: not a window or memory DC)\n", who, (unsigned long long)dc);
        exit(9);
    }
    Obj *b = obj(d->bitmap, OBJ_BITMAP);
    if (!b || b->bpp != 32 || b->bottom_up) {
        fprintf(stderr, "unimplemented import gdi32.dll!%s(memory DC with a %d-bit%s bitmap)\n", who, b ? b->bpp : 0,
                b && b->bottom_up ? " bottom-up" : "");
        exit(9);
    }
    *s = (Surf){b->bits, b->w, b->h, b->stride, 0};
    return 1;
}
static void surf_done(Surf *s) { if (s->window) user32_dc_unlock(); }
static CGContextRef surf_cg(Surf *s) {  // Windows coordinates: origin top left, y down
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef g = CGBitmapContextCreate(s->p, (size_t)s->w, (size_t)s->h, 8, (size_t)s->stride, cs,
                                           kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
    CGColorSpaceRelease(cs);
    CGContextTranslateCTM(g, 0, s->h);
    CGContextScaleCTM(g, 1, -1);
    return g;
}
static void fill(Surf *s, int l, int t, int r, int b, uint32_t colorref) {
    uint32_t px = 0xFF000000u | (colorref & 0xFF) << 16 | (colorref & 0xFF00) | (colorref >> 16 & 0xFF);
    if (l < 0) l = 0;
    if (t < 0) t = 0;
    if (r > s->w) r = s->w;
    if (b > s->h) b = s->h;
    for (int y = t; y < b; y++)
        for (int x = l; x < r; x++) ((uint32_t *)(s->p + (size_t)y * s->stride))[x] = px;
}

// ---- for user32 ----
int gdi_fill_rect(uint64_t dc, int l, int t, int r, int b, uint64_t brush) {
    pthread_mutex_lock(&LOCK);
    Obj *br = obj(brush, OBJ_BRUSH);
    if (!br) {  // a system colour (COLOR_* + 1) or a pattern brush
        fprintf(stderr, "unimplemented import user32.dll!FillRect(brush %#llx)\n", (unsigned long long)brush);
        exit(9);
    }
    uint32_t color = br->color;
    Surf s;
    surf_of(dc, &s, "FillRect");
    fill(&s, l, t, r, b, color);
    surf_done(&s);
    pthread_mutex_unlock(&LOCK);
    return 1;
}
uint64_t gdi_load_bmp(const char *path) {  // a top-down 32-bit bitmap, alpha 255
    CFURLRef u = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, (CFIndex)strlen(path), false);
    CGImageSourceRef src = u ? CGImageSourceCreateWithURL(u, NULL) : NULL;
    CGImageRef im = src ? CGImageSourceCreateImageAtIndex(src, 0, NULL) : NULL;
    if (u) CFRelease(u);
    if (src) CFRelease(src);
    if (!im) return 0;
    int w = (int)CGImageGetWidth(im), h = (int)CGImageGetHeight(im);
    uint8_t *bits = calloc((size_t)w * h, 4);
    Surf s = {bits, w, h, w * 4, 0};
    CGContextRef g = surf_cg(&s);
    CGContextScaleCTM(g, 1, -1), CGContextTranslateCTM(g, 0, -h);  // back to CG's y up for an image
    CGContextDrawImage(g, CGRectMake(0, 0, w, h), im);
    CGContextRelease(g);
    CGImageRelease(im);
    for (size_t i = 0; i < (size_t)w * h; i++) bits[4 * i + 3] = 0xFF;
    pthread_mutex_lock(&LOCK);
    uint64_t hb = new_obj(OBJ_BITMAP);
    Obj *o = obj(hb, OBJ_BITMAP);
    if (o) *o = (Obj){.type = OBJ_BITMAP, .w = w, .h = h, .bpp = 32, .stride = w * 4, .bits = bits};
    else free(bits);
    pthread_mutex_unlock(&LOCK);
    return hb;
}
// A copy of a 32-bit bitmap's pixels, rows top-down (malloc; NULL for another depth): CreateIconIndirect copies
// the bitmap as Windows does (the game rewrites the same DIB section for its next cursor).
uint32_t *gdi_bitmap_pixels(uint64_t bitmap, int *w, int *h) {
    pthread_mutex_lock(&LOCK);
    Obj *b = obj(bitmap, OBJ_BITMAP);
    uint32_t *px = NULL;
    if (b && b->bpp == 32) {
        *w = b->w, *h = b->h;
        px = malloc((size_t)b->w * b->h * 4);
        for (int y = 0; y < b->h; y++)
            memcpy(px + (size_t)y * b->w, b->bits + (size_t)(b->bottom_up ? b->h - 1 - y : y) * b->stride, (size_t)b->w * 4);
    }
    pthread_mutex_unlock(&LOCK);
    return px;
}
// DeleteObject for a bitmap user32 owns (one given to the clipboard).
void gdi_delete_bitmap(uint64_t bitmap) {
    pthread_mutex_lock(&LOCK);
    Obj *b = obj(bitmap, OBJ_BITMAP);
    if (b && !b->selected) free(b->bits), b->type = 0, b->bits = NULL;
    pthread_mutex_unlock(&LOCK);
}
// The macOS pasteboard (main thread). An image: top-down B,G,R,x pixels as PNG, opaque (CF_BITMAP has no alpha).
int gdi_pasteboard_image(const uint32_t *px, int w, int h) {
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef cg = CGBitmapContextCreate((void *)px, (size_t)w, (size_t)h, 8, (size_t)w * 4, cs,
                                            kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
    CGImageRef img = cg ? CGBitmapContextCreateImage(cg) : NULL;
    NSMutableData *png = [NSMutableData data];
    CGImageDestinationRef dst = CGImageDestinationCreateWithData((__bridge CFMutableDataRef)png, CFSTR("public.png"), 1, NULL);
    int ok = 0;
    if (img && dst) CGImageDestinationAddImage(dst, img, NULL), ok = CGImageDestinationFinalize(dst);
    if (dst) CFRelease(dst);
    if (img) CGImageRelease(img);
    if (cg) CGContextRelease(cg);
    CGColorSpaceRelease(cs);
    if (ok) {
        NSPasteboard *pb = [NSPasteboard generalPasteboard];
        [pb clearContents];
        ok = [pb setData:png forType:NSPasteboardTypePNG];
    }
    return ok;
}
void gdi_pasteboard_clear(void) { [[NSPasteboard generalPasteboard] clearContents]; }
// Cursors: the SDL here is sdl2-compat over SDL3, whose colour cursors take a high-DPI alternate image (SDL2's take
// one image at one point per pixel: a 128-pixel icon would show twice Windows' size on a Retina display). So the
// cursor is made with SDL3 directly (the same SDL3 that sdl2-compat drives): a
// base image of w/scale points and the full pixels as its alternate. Main thread.
typedef void *(*Fp)();
static struct { Fp create_from, scale, add_alt, destroy_surface, create_cursor, set_cursor, default_cursor, destroy_cursor; } S3;
static int sdl3(void) {
    static int ok = -1;
    if (ok >= 0) return ok;
    void *h = NULL;  // sdl2-compat loads SDL3 RTLD_LOCAL: found among the loaded images
    for (uint32_t i = 0; !h && i < _dyld_image_count(); i++)
        if (strstr(_dyld_get_image_name(i), "/libSDL3")) h = dlopen(_dyld_get_image_name(i), RTLD_LAZY | RTLD_NOLOAD);
    const char *n[] = {"SDL_CreateSurfaceFrom", "SDL_ScaleSurface", "SDL_AddSurfaceAlternateImage", "SDL_DestroySurface",
                       "SDL_CreateColorCursor", "SDL_SetCursor", "SDL_GetDefaultCursor", "SDL_DestroyCursor"};
    Fp *f = (Fp *)&S3;
    ok = h != NULL;
    for (int i = 0; ok && i < 8; i++) ok = (f[i] = (Fp)dlsym(h, n[i])) != NULL;
    if (!ok) fprintf(stderr, "[as64mac] cursor: no SDL3 loaded under SDL2 (not sdl2-compat?): the system arrow stays\n");
    return ok;
}
enum { SDL3_ARGB8888 = 0x16362004, SDL3_SCALEMODE_LINEAR = 1 };
void *gdi_make_cursor(const uint32_t *px, int w, int h, int hx, int hy) {
    if (!sdl3()) return NULL;
    double k = user32_scale();
    int bw = (int)(w / k + 0.5), bh = (int)(h / k + 0.5);
    void *full = ((void *(*)(int, int, uint32_t, const void *, int))S3.create_from)(w, h, SDL3_ARGB8888, px, w * 4);
    void *base = full && (bw != w || bh != h) ? ((void *(*)(void *, int, int, int))S3.scale)(full, bw > 0 ? bw : 1, bh > 0 ? bh : 1, SDL3_SCALEMODE_LINEAR) : NULL;
    void *cur = NULL;
    if (base) {
        ((int (*)(void *, void *))S3.add_alt)(base, full);
        cur = ((void *(*)(void *, int, int))S3.create_cursor)(base, (int)(hx / k), (int)(hy / k));
    } else if (full) cur = ((void *(*)(void *, int, int))S3.create_cursor)(full, hx, hy);  // 1x display
    if (base) ((void (*)(void *))S3.destroy_surface)(base);
    if (full) ((void (*)(void *))S3.destroy_surface)(full);
    return cur;
}
void gdi_set_cursor(void *cur) {  // NULL: the system arrow
    if (!sdl3()) return;
    ((int (*)(void *))S3.set_cursor)(cur ? cur : ((void *(*)(void))S3.default_cursor)());
}
void gdi_free_cursor(void *cur) { if (cur && sdl3()) ((void (*)(void *))S3.destroy_cursor)(cur); }

// ---- objects ----
HOST(gdi32, CreateSolidBrush) {
    pthread_mutex_lock(&LOCK);
    uint64_t h = new_obj(OBJ_BRUSH);
    if (h) obj(h, 0)->color = (uint32_t)ARG(0) & 0xFFFFFF;
    pthread_mutex_unlock(&LOCK);
    ret_i64(c, h);
}
// CreateBitmap(w, h, planes, bpp, bits): a device-dependent bitmap, rows top-down, each a multiple of 2 bytes
static void bitmap_init(Obj *o, int w, int h, int bpp, int bottom_up) {
    o->w = w, o->h = h, o->bpp = bpp, o->bottom_up = bottom_up;
    o->stride = bpp == 1 ? (w + 15) / 16 * 2 : w * 4;
    o->bits = calloc((size_t)o->stride * h, 1);
}
HOST(gdi32, CreateBitmap) {
    int w = (int)ARG(0), h = (int)ARG(1), planes = (int)ARG(2), bpp = (int)ARG(3);
    if (planes != 1 || (bpp != 1 && bpp != 32) || w <= 0 || h <= 0) {
        fprintf(stderr, "unimplemented import gdi32.dll!CreateBitmap(%dx%d, %d planes, %d bpp)\n", w, h, planes, bpp);
        exit(9);
    }
    pthread_mutex_lock(&LOCK);
    uint64_t hb = new_obj(OBJ_BITMAP);
    if (hb) {
        Obj *o = obj(hb, 0);
        bitmap_init(o, w, h, bpp, 0);
        if (ARG(4)) memcpy(o->bits, ARG_PTR(4), (size_t)o->stride * h);
    }
    pthread_mutex_unlock(&LOCK);
    ret_i64(c, hb);
}
// CreateDIBSection(dc, BITMAPINFO *, usage, void **bits, section, offset): 32-bit, BI_RGB or BI_BITFIELDS with the
// standard masks (R 0xff0000, G 0xff00, B 0xff), memory of its own; a positive height is bottom-up.
HOST(gdi32, CreateDIBSection) {
    uint64_t bi = ARG(1);
    uint32_t size = rd32(bi), comp = rd32(bi + 16);
    int w = (int)rd32(bi + 4), h = (int)rd32(bi + 8), bpp = rd16(bi + 14);
    int masks_ok = comp == 0 || (comp == 3 && rd32(bi + 40) == 0xFF0000 && rd32(bi + 44) == 0xFF00 && rd32(bi + 48) == 0xFF);
    if (bpp != 32 || !masks_ok || size < 40 || ARG(4) || ARG(2) != 0 || w <= 0 || !h) {
        fprintf(stderr, "unimplemented import gdi32.dll!CreateDIBSection(%dx%d, %d bpp, compression %u, section %#llx)\n", w, h,
                bpp, comp, (unsigned long long)ARG(4));
        exit(9);
    }
    pthread_mutex_lock(&LOCK);
    uint64_t hb = new_obj(OBJ_BITMAP);
    if (hb) {
        Obj *o = obj(hb, 0);
        bitmap_init(o, w, h < 0 ? -h : h, 32, h > 0);
        o->dib = 1;
        if (ARG(3)) wr64(ARG(3), (uint64_t)(uintptr_t)o->bits);
    } else if (ARG(3)) wr64(ARG(3), 0);
    pthread_mutex_unlock(&LOCK);
    ret_i64(c, hb);
}
HOST(gdi32, CreateCompatibleDC) {  // (dc): any DC (or NULL) gives a 32-bit-compatible memory DC
    pthread_mutex_lock(&LOCK);
    uint64_t h = new_obj(OBJ_MEMDC);
    if (h) obj(h, 0)->bitmap = STOCK_BITMAP, obj(h, 0)->brush = STOCK_BRUSH;
    pthread_mutex_unlock(&LOCK);
    ret_i64(c, h);
}
HOST(gdi32, DeleteDC) {
    pthread_mutex_lock(&LOCK);
    Obj *d = obj(ARG(0), OBJ_MEMDC);
    if (d) {
        Obj *b = obj(d->bitmap, OBJ_BITMAP);
        if (b && d->bitmap != STOCK_BITMAP) b->selected = 0;
        d->type = 0;
        for (int i = 0; i < 256; i++) if (DCS[i].dc == ARG(0)) DCS[i].dc = 0;
    }
    pthread_mutex_unlock(&LOCK);
    ret_i32(c, d != NULL);
}
// SelectObject(dc, obj) -> the previous object of that type. A bitmap goes into one memory DC at a time.
HOST(gdi32, SelectObject) {
    pthread_mutex_lock(&LOCK);
    Obj *d = obj(ARG(0), OBJ_MEMDC), *o = obj(ARG(1), 0);
    uint64_t prev = 0;
    if (d && o && o->type == OBJ_BITMAP) {
        int me = (int)((ARG(0) - GDI_LO) / 4) + 1;
        if (o->selected && o->selected != me) prev = 0;  // in another DC: fails
        else {
            Obj *old = obj(d->bitmap, OBJ_BITMAP);
            if (old && d->bitmap != STOCK_BITMAP) old->selected = 0;
            prev = d->bitmap, d->bitmap = ARG(1);
            if (ARG(1) != STOCK_BITMAP) o->selected = me;
        }
    } else if (d && o && o->type == OBJ_BRUSH) prev = d->brush, d->brush = ARG(1);
    else {
        fprintf(stderr, "unimplemented import gdi32.dll!SelectObject(dc %#llx, object %#llx type %d)\n", (unsigned long long)ARG(0),
                (unsigned long long)ARG(1), o ? o->type : 0);
        exit(9);
    }
    pthread_mutex_unlock(&LOCK);
    ret_i64(c, prev);
}
// DeleteObject: a bitmap still selected into a DC isn't deleted (FALSE), as in Windows (the splash deletes its
// picture right after selecting it, and the DC keeps drawing it); stock objects are never deleted.
HOST(gdi32, DeleteObject) {
    pthread_mutex_lock(&LOCK);
    Obj *o = obj(ARG(0), 0);
    int ok = o && ARG(0) != STOCK_BITMAP && ARG(0) != STOCK_BRUSH && o->type != OBJ_MEMDC && !o->selected;
    if (ok) {
        if (o->type == OBJ_BRUSH)
            for (int i = 0; i < NOBJ; i++) if (OBJ[i].type == OBJ_MEMDC && OBJ[i].brush == ARG(0)) ok = 0;  // selected
        if (ok) free(o->bits), o->type = 0, o->bits = NULL;
    }
    pthread_mutex_unlock(&LOCK);
    ret_i32(c, ok);
}
HOST(gdi32, GetCurrentObject) {  // (dc, OBJ_BITMAP / OBJ_BRUSH) of a memory DC
    pthread_mutex_lock(&LOCK);
    Obj *d = obj(ARG(0), OBJ_MEMDC);
    uint32_t t = (uint32_t)ARG(1);
    if (!d || (t != OBJ_BITMAP && t != OBJ_BRUSH)) {
        fprintf(stderr, "unimplemented import gdi32.dll!GetCurrentObject(dc %#llx, type %u)\n", (unsigned long long)ARG(0), t);
        exit(9);
    }
    uint64_t h = t == OBJ_BITMAP ? d->bitmap : d->brush;
    pthread_mutex_unlock(&LOCK);
    ret_i64(c, h);
}
// GetObjectW(obj, size, buf): a bitmap's BITMAP (x64, 32 bytes: type, width, height, widthBytes, planes, bitsPixel,
// bits @24 (a DIB section's only)); a NULL buf asks for the size.
HOST(gdi32, GetObjectW) {
    pthread_mutex_lock(&LOCK);
    Obj *o = obj(ARG(0), 0);
    int size = (int)ARG(1);
    if (!o || o->type != OBJ_BITMAP || (ARG(2) && size != 32)) {
        fprintf(stderr, "unimplemented import gdi32.dll!GetObjectW(object %#llx type %d, %d bytes)\n", (unsigned long long)ARG(0),
                o ? o->type : 0, size);
        exit(9);
    }
    if (ARG(2)) {
        uint64_t p = ARG(2);
        wr32(p, 0), wr32(p + 4, (uint32_t)o->w), wr32(p + 8, (uint32_t)o->h), wr32(p + 12, (uint32_t)o->stride);
        wr16(p + 16, 1), wr16(p + 18, (uint16_t)o->bpp), wr32(p + 20, 0), wr64(p + 24, o->dib ? (uint64_t)(uintptr_t)o->bits : 0);
    }
    pthread_mutex_unlock(&LOCK);
    ret_i32(c, 32);
}
// GetDIBits(dc, bitmap, start, lines, bits, BITMAPINFO *, usage) of a 32-bit bitmap: NULL bits fills in the header
// (bitcount 0 asks for the bitmap's own format: 32-bit BI_RGB, bottom-up); else lines of 32-bit pixels in the order the
// header's height sign asks. Returns the lines copied.
HOST(gdi32, GetDIBits) {
    uint64_t bi = ARG(5);
    pthread_mutex_lock(&LOCK);
    Obj *o = obj(ARG(1), OBJ_BITMAP);
    uint32_t start = (uint32_t)ARG(2), lines = (uint32_t)ARG(3);
    int bpp = rd16(bi + 14);
    if (!o || o->bpp != 32 || ARG(6) != 0 || (ARG(4) && bpp != 32) || (ARG(4) && rd32(bi + 16) != 0 && rd32(bi + 16) != 3)) {
        fprintf(stderr, "unimplemented import gdi32.dll!GetDIBits(bitmap %#llx %d bpp, to %d bpp)\n", (unsigned long long)ARG(1),
                o ? o->bpp : 0, bpp);
        exit(9);
    }
    uint32_t n = 0;
    if (!ARG(4)) {
        if (bpp == 0) {
            wr32(bi + 4, (uint32_t)o->w), wr32(bi + 8, (uint32_t)o->h), wr16(bi + 12, 1), wr16(bi + 14, 32), wr32(bi + 16, 0);
            wr32(bi + 20, (uint32_t)(o->w * o->h * 4)), wr32(bi + 24, 0), wr32(bi + 28, 0), wr32(bi + 32, 0), wr32(bi + 36, 0);
        }
        n = (uint32_t)o->h;
    } else {
        int top_down = (int32_t)rd32(bi + 8) < 0;
        for (uint32_t i = 0; i < lines && start + i < (uint32_t)o->h; i++, n++) {
            uint32_t dib_row = start + i;                                           // DIB row: from the bottom
            int y = (int)(o->bottom_up ? dib_row : (uint32_t)o->h - 1 - dib_row);   // its memory row in the bitmap
            uint32_t out = top_down ? (uint32_t)o->h - 1 - dib_row : i;
            memcpy((uint8_t *)ARG_PTR(4) + (size_t)out * o->w * 4, o->bits + (size_t)y * o->stride, (size_t)o->w * 4);
        }
    }
    pthread_mutex_unlock(&LOCK);
    ret_i32(c, n);
}

// ---- DC state ----
HOST(gdi32, SetBkMode) {  // TRANSPARENT 1, OPAQUE 2 -> the previous mode
    pthread_mutex_lock(&LOCK);
    DCState *s = dcs(ARG(0));
    int prev = s->bkmode;
    if (ARG(1) == 1 || ARG(1) == 2) s->bkmode = (int)ARG(1);
    pthread_mutex_unlock(&LOCK);
    ret_i32(c, (uint32_t)prev);
}
HOST(gdi32, SetTextColor) {
    pthread_mutex_lock(&LOCK);
    DCState *s = dcs(ARG(0));
    uint32_t prev = s->text;
    s->text = (uint32_t)ARG(1) & 0xFFFFFF;
    pthread_mutex_unlock(&LOCK);
    ret_i32(c, prev);
}
HOST(gdi32, SetStretchBltMode) {  // BLACKONWHITE 1 .. HALFTONE 4
    pthread_mutex_lock(&LOCK);
    DCState *s = dcs(ARG(0));
    int prev = s->stretch;
    if (ARG(1) >= 1 && ARG(1) <= 4) s->stretch = (int)ARG(1);
    pthread_mutex_unlock(&LOCK);
    ret_i32(c, (uint32_t)prev);
}

// ---- drawing ----
enum { SRCCOPY = 0x00CC0020 };
// StretchBlt / BitBlt with SRCCOPY from a memory DC's 32-bit bitmap. A same-size copy is exact; a scaled one goes
// through CoreGraphics (HALFTONE: high-quality filtering, the other modes: nearest pixel).
static int blit(CPU *c, uint64_t sp, int stretched) {
    uint64_t dst = ARG(0), src = ARG(5);
    int dx = (int)ARG(1), dy = (int)ARG(2), dw = (int)ARG(3), dh = (int)ARG(4), sx = (int)ARG(6), sy = (int)ARG(7);
    int sw = stretched ? (int)ARG(8) : dw, sh = stretched ? (int)ARG(9) : dh;
    uint32_t rop = (uint32_t)ARG(stretched ? 10 : 8);
    if (rop != SRCCOPY || dw < 0 || dh < 0 || sw < 0 || sh < 0) {
        fprintf(stderr, "unimplemented import gdi32.dll!%s(rop %#x, %dx%d from %dx%d)\n", stretched ? "StretchBlt" : "BitBlt", rop, dw, dh, sw, sh);
        exit(9);
    }
    pthread_mutex_lock(&LOCK);
    if (!obj(src, OBJ_MEMDC)) {
        fprintf(stderr, "unimplemented import gdi32.dll!%s(from dc %#llx: not a memory DC)\n", stretched ? "StretchBlt" : "BitBlt",
                (unsigned long long)src);
        exit(9);
    }
    int mode = dcs(dst)->stretch;
    Surf s, d;
    surf_of(src, &s, stretched ? "StretchBlt" : "BitBlt");
    surf_of(dst, &d, stretched ? "StretchBlt" : "BitBlt");
    if (sw == dw && sh == dh) {
        int x0 = dx < 0 ? -dx : 0, y0 = dy < 0 ? -dy : 0;
        if (sx + x0 < 0) x0 = -sx;
        if (sy + y0 < 0) y0 = -sy;
        int x1 = dw, y1 = dh;
        if (dx + x1 > d.w) x1 = d.w - dx;
        if (dy + y1 > d.h) y1 = d.h - dy;
        if (sx + x1 > s.w) x1 = s.w - sx;
        if (sy + y1 > s.h) y1 = s.h - sy;
        for (int y = y0; y < y1 && x1 > x0; y++)
            memmove(d.p + (size_t)(dy + y) * d.stride + (size_t)(dx + x0) * 4, s.p + (size_t)(sy + y) * s.stride + (size_t)(sx + x0) * 4,
                    (size_t)(x1 - x0) * 4);
    } else if (dw && dh && sw && sh) {
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGDataProviderRef dp = CGDataProviderCreateWithData(NULL, s.p, (size_t)s.stride * s.h, NULL);
        CGImageRef full = CGImageCreate((size_t)s.w, (size_t)s.h, 8, 32, (size_t)s.stride, cs, kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little,
                                        dp, NULL, false, kCGRenderingIntentDefault);
        CGImageRef part = CGImageCreateWithImageInRect(full, CGRectMake(sx, sy, sw, sh));  // image rects count from the top
        CGContextRef g = surf_cg(&d);
        CGContextSetInterpolationQuality(g, mode == 4 ? kCGInterpolationHigh : kCGInterpolationNone);
        CGContextTranslateCTM(g, dx, dy + dh), CGContextScaleCTM(g, 1, -1);  // the image upright in the flipped context
        if (part) CGContextDrawImage(g, CGRectMake(0, 0, dw, dh), part);
        CGContextRelease(g);
        if (part) CGImageRelease(part);
        CGImageRelease(full), CGDataProviderRelease(dp), CGColorSpaceRelease(cs);
    }
    surf_done(&d), surf_done(&s);
    pthread_mutex_unlock(&LOCK);
    return 1;
}
HOST(gdi32, BitBlt) { ret_i32(c, (uint32_t)blit(c, sp, 0)); }
HOST(gdi32, StretchBlt) { ret_i32(c, (uint32_t)blit(c, sp, 1)); }

// TextOutW(dc, x, y, text, n) with the DC's default font (AS64 selects none; alignment TA_TOP|TA_LEFT: y is the
// top of the line). shortcut: Windows' stock System font (bold, 16 px) is stood in for by the Mac system font, bold
// 16 px, scaled to backing pixels like the rest; replace if a caller shows text where the exact face matters.
HOST(gdi32, TextOutW) {
    int x = (int)ARG(1), y = (int)ARG(2), n = (int)ARG(4);
    if (n <= 0) return ret_i32(c, 1);
    CFStringRef str = CFStringCreateWithCharacters(NULL, (const UniChar *)ARG_PTR(3), n);
    CTFontRef font = CTFontCreateUIFontForLanguage(kCTFontUIFontEmphasizedSystem, 16 * user32_scale(), NULL);
    pthread_mutex_lock(&LOCK);
    DCState st = *dcs(ARG(0));
    Surf d;
    surf_of(ARG(0), &d, "TextOutW");
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGFloat comp[4] = {(st.text & 0xFF) / 255.0, (st.text >> 8 & 0xFF) / 255.0, (st.text >> 16 & 0xFF) / 255.0, 1};
    CGColorRef col = CGColorCreate(cs, comp);
    const void *keys[] = {kCTFontAttributeName, kCTForegroundColorAttributeName};
    const void *vals[] = {font, col};
    CFDictionaryRef attr = CFDictionaryCreate(NULL, keys, vals, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFAttributedStringRef as = CFAttributedStringCreate(NULL, str, attr);
    CTLineRef line = CTLineCreateWithAttributedString(as);
    CGFloat ascent, descent, leading;
    double width = CTLineGetTypographicBounds(line, &ascent, &descent, &leading);
    if (st.bkmode == 2) fill(&d, x, y, x + (int)(width + 0.5), y + (int)(ascent + descent + 0.5), st.bk);
    CGContextRef g = surf_cg(&d);
    CGContextTranslateCTM(g, x, y + ascent), CGContextScaleCTM(g, 1, -1);  // CoreText draws y up from the baseline
    CGContextSetTextPosition(g, 0, 0);
    CTLineDraw(line, g);
    CGContextRelease(g);
    CFRelease(line), CFRelease(as), CFRelease(attr), CGColorRelease(col), CGColorSpaceRelease(cs);
    surf_done(&d);
    pthread_mutex_unlock(&LOCK);
    CFRelease(font), CFRelease(str);
    ret_i32(c, 1);
}

// ---- macOS app menu: "MetalFX Upscaling" and "FPS Counter" switches (user decision 2026-11-25: a menu item, not the game's Video
// menu, whose fields are compiled into as64.exe). d3d11.m's Present reads it every frame; the choice is kept in the
// as64mac user defaults (key AS64MetalFX), so it holds at the next start.
static _Atomic int FX_WANT = -1;
int mac_metalfx_wanted(void) {
    if (FX_WANT < 0) {
        NSUserDefaults *u = [NSUserDefaults standardUserDefaults];
        FX_WANT = [u objectForKey:@"AS64MetalFX"] ? [u boolForKey:@"AS64MetalFX"] : 1;
    }
    return FX_WANT;
}
static _Atomic int FPS_WANT = -1;
int mac_fps_wanted(void) {
    if (FPS_WANT < 0) {
        NSUserDefaults *u = [NSUserDefaults standardUserDefaults];
        FPS_WANT = [u objectForKey:@"AS64FPS"] ? [u boolForKey:@"AS64FPS"] : 1;
    }
    return FPS_WANT;
}
@interface FxMenuTarget : NSObject
@end
@implementation FxMenuTarget
- (void)toggle:(NSMenuItem *)it {
    FX_WANT = !mac_metalfx_wanted();
    [[NSUserDefaults standardUserDefaults] setBool:FX_WANT forKey:@"AS64MetalFX"];
    it.state = FX_WANT ? NSControlStateValueOn : NSControlStateValueOff;
    fprintf(stderr, "[as64mac] menu: MetalFX upscaling %s\n", FX_WANT ? "on" : "off");
}
- (void)toggleFps:(NSMenuItem *)it {
    FPS_WANT = !mac_fps_wanted();
    [[NSUserDefaults standardUserDefaults] setBool:FPS_WANT forKey:@"AS64FPS"];
    it.state = FPS_WANT ? NSControlStateValueOn : NSControlStateValueOff;
    fprintf(stderr, "[as64mac] menu: FPS counter %s\n", FPS_WANT ? "on" : "off");
}
@end
void mac_menu_install(void) {
    static FxMenuTarget *t;
    NSMenu *app = [[[NSApp mainMenu] itemArray] firstObject].submenu;  // SDL's app menu (About, Hide..., Quit)
    if (t || !app) { if (!app) fprintf(stderr, "[as64mac] menu: no app menu, MetalFX item not added\n"); return; }
    t = [FxMenuTarget new];
    NSMenuItem *it = [[[NSMenuItem alloc] initWithTitle:@"MetalFX Upscaling" action:@selector(toggle:) keyEquivalent:@""] autorelease];
    it.target = t;
    it.state = mac_metalfx_wanted() ? NSControlStateValueOn : NSControlStateValueOff;
    it.toolTip = @"Sharpen the picture when the game's resolution is smaller than the screen";
    NSInteger at = app.numberOfItems > 0 ? 1 : 0;  // after "About"
    [app insertItem:[NSMenuItem separatorItem] atIndex:at];
    [app insertItem:it atIndex:at + 1];
    NSMenuItem *fps = [[[NSMenuItem alloc] initWithTitle:@"FPS Counter" action:@selector(toggleFps:) keyEquivalent:@""] autorelease];
    fps.target = t;
    fps.state = mac_fps_wanted() ? NSControlStateValueOn : NSControlStateValueOff;
    fps.toolTip = @"Frames per second, frame time and GPU time per frame in the top-left corner";
    [app insertItem:fps atIndex:at + 2];
}

// ---- the active keyboard layout (user32's VKs, docs/TODO.md 39). HIToolbox through dlsym, so no build needs Carbon.
#include <Carbon/Carbon.h>
static void *carbon(const char *s) {
    static void *h;
    if (!h) h = dlopen("/System/Library/Frameworks/Carbon.framework/Carbon", RTLD_LAZY);
    return h ? dlsym(h, s) : NULL;
}
#define CARBON(f) __typeof__(&f) f##_ = carbon(#f)
int mac_kbd_layout(const char *id, uint16_t plain[128], uint16_t shifted[128], char *name, int n, uint32_t *lcid, int *iso) {
    CARBON(TISCopyCurrentKeyboardLayoutInputSource); CARBON(TISCreateInputSourceList); CARBON(TISGetInputSourceProperty);
    CARBON(UCKeyTranslate); CARBON(LMGetKbdType); CARBON(KBGetLayoutType);
    CFStringRef *p_id = carbon("kTISPropertyInputSourceID"), *p_data = carbon("kTISPropertyUnicodeKeyLayoutData"),
                *p_langs = carbon("kTISPropertyInputSourceLanguages");
    if (!TISCopyCurrentKeyboardLayoutInputSource_ || !TISCreateInputSourceList_ || !TISGetInputSourceProperty_ ||
        !UCKeyTranslate_ || !LMGetKbdType_ || !KBGetLayoutType_ || !p_id || !p_data || !p_langs) return 0;
    TISInputSourceRef src = NULL;
    if (!id) src = TISCopyCurrentKeyboardLayoutInputSource_();
    else {
        CFStringRef s = CFStringCreateWithCString(NULL, id, kCFStringEncodingUTF8);
        const void *k[] = {*p_id}, *v[] = {s};
        CFDictionaryRef d = CFDictionaryCreate(NULL, k, v, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFArrayRef a = TISCreateInputSourceList_(d, true);
        if (a && CFArrayGetCount(a)) src = (TISInputSourceRef)CFRetain(CFArrayGetValueAtIndex(a, 0));
        if (a) CFRelease(a);
        CFRelease(d), CFRelease(s);
    }
    if (!src) return 0;
    CFDataRef data = TISGetInputSourceProperty_(src, *p_data);
    CFStringRef sid = TISGetInputSourceProperty_(src, *p_id);
    CFArrayRef langs = TISGetInputSourceProperty_(src, *p_langs);
    int ok = data != NULL;
    if (ok) {
        const UCKeyboardLayout *lay = (const UCKeyboardLayout *)CFDataGetBytePtr(data);
        UInt32 kbd = LMGetKbdType_();
        for (int k = 0; k < 128; k++)
            for (int sh = 0; sh < 2; sh++) {
                UInt32 dead = 0; UniCharCount len = 0; UniChar ch[4] = {0};
                OSStatus e = UCKeyTranslate_(lay, (UInt16)k, kUCKeyActionDown, sh ? (shiftKey >> 8) & 0xff : 0, kbd,
                                             1 << kUCKeyTranslateNoDeadKeysBit, &dead, 4, &len, ch);
                (sh ? shifted : plain)[k] = e == noErr && len == 1 ? ch[0] : 0;
            }
        *iso = KBGetLayoutType_(kbd) == kKeyboardISO;
    }
    if (!sid || !CFStringGetCString(sid, name, n, kCFStringEncodingUTF8)) snprintf(name, n, "?");
    *lcid = langs && CFArrayGetCount(langs) ? CFLocaleGetWindowsLocaleCodeFromLocaleIdentifier(CFArrayGetValueAtIndex(langs, 0)) : 0;
    CFRelease(src);
    return ok;
}
static void (*KBD_CHANGED)(void);
static void kbd_note(CFNotificationCenterRef c, void *o, CFNotificationName n, const void *obj, CFDictionaryRef u) {
    if (KBD_CHANGED) KBD_CHANGED();
}
void mac_kbd_watch(void (*changed)(void)) {
    CFStringRef *note = carbon("kTISNotifySelectedKeyboardInputSourceChanged");
    if (!note || KBD_CHANGED) return;
    KBD_CHANGED = changed;
    CFNotificationCenterAddObserver(CFNotificationCenterGetDistributedCenter(), NULL, kbd_note, *note, NULL,
                                    CFNotificationSuspensionBehaviorDeliverImmediately);
}
