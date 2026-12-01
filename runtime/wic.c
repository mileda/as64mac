// WIC (windowscodecs, reached through ole32!CoCreateInstance) for what AS64 uses it for: DirectXTex's
// GetMetadataFromWICMemory / LoadFromWICMemory (AS64 source: third_party/DirectXTex-nov2015/DirectXTexWIC.cpp) decoding
// PNG / JPEG pictures from memory into textures and surfaces (gem/render/dx11/dx11_surfaces.cpp, eBitmapImageStd.cpp).
//   - PNG is decoded here (zlib + our own unfilter / Adam7), into the pixel format WIC's PNG decoder reports for that
//     colour type and depth (24bppBGR, 32bppBGRA, 8bppIndexed, 16bppGray...), so DirectXTex picks the same DXGI format
//     and conversion as on Windows and the pixels are Windows' to the bit.
//   - Other containers (JPEG, BMP, GIF...) go through ImageIO. shortcut: JPEG's IDCT and upsampling are Apple's, not
//     WIC's (a few levels off here and there), and a picture with alpha other than PNG is drawn premultiplied; images
//     only reach the screen, upgrade if a lossy picture ever feeds the simulation.
//   - The format converter does the conversions DirectXTex asks for from these formats (indexed / gray / BGR(A) to
//     32bppRGBA, low-bit gray to 8bppGray, 48bppRGB to 64bppRGBA; for encoding, 32-bit RGB orders to 24bppBGR / 32bppBGR
//     / 32bppBGRA) with WIC's exact integer results.
//   - Encoding (SaveToWICMemory) at the end of the file, through ImageIO's encoders.
//   - Not done: metadata readers / writers (DirectXTex reads them only without WIC_FLAGS_IGNORE_SRGB, which AS64 always
//     passes), palette objects, scalers, multi-frame pictures.
// Self-test: runtime/wic_test.c.
#include <ImageIO/ImageIO.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "com.h"

#define N(a) (int)(sizeof(a) / sizeof *(a))
typedef uint64_t G;

enum { WINCODEC_ERR_COMPONENTNOTFOUND = 0x88982F50u, WINCODEC_ERR_UNSUPPORTEDOPERATION = 0x88982F81u,
       WINCODEC_ERR_PALETTEUNAVAILABLE = 0x88982F45u, WINCODEC_ERR_BADIMAGE = 0x88982F60u,
       WINCODEC_ERR_WRONGSTATE = 0x88982F04u, E_NOTIMPL = 0x80004001u, E_UNEXPECTED = 0x8000FFFFu,
       REGDB_E_CLASSNOTREG = 0x80040154u };

// ---- pixel formats ----
enum { F_NONE, F_BW, F_G2, F_G4, F_G8, F_G16, F_I1, F_I2, F_I4, F_I8, F_BGR24, F_BGR32, F_BGRA32, F_RGB48, F_RGBA64,
       F_RGBA32, F_COUNT };
static const uint8_t BPP[F_COUNT] = {0, 1, 2, 4, 8, 16, 1, 2, 4, 8, 24, 32, 32, 48, 64, 32};
// GUID_WICPixelFormat* {6fddc324-4e03-4bfe-b185-3d77768dc9XX}: XX per format; 32bppRGBA has its own GUID
static const uint8_t WIC_XX[F_COUNT] = {0, 0x05, 0x06, 0x07, 0x08, 0x0b, 0x01, 0x02, 0x03, 0x04, 0x0c, 0x0e, 0x0f, 0x15, 0x16, 0};
static const uint8_t GUID_BASE[16] = {0x24, 0xc3, 0xdd, 0x6f, 0x03, 0x4e, 0xfe, 0x4b, 0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0};
static const uint8_t GUID_RGBA32[16] = {0x2d, 0xad, 0xc7, 0xf5, 0x8d, 0x6a, 0xdd, 0x43, 0xa7, 0xa8, 0xa2, 0x99, 0x35, 0x26, 0x1a, 0xe9};
static void fmt_guid(int f, uint8_t g[16]) {
    if (f == F_RGBA32) { memcpy(g, GUID_RGBA32, 16); return; }
    memcpy(g, GUID_BASE, 16);
    g[15] = WIC_XX[f];
}
static int guid_fmt(G p) {
    uint8_t g[16];
    memcpy(g, (void *)(uintptr_t)p, 16);
    if (!memcmp(g, GUID_RGBA32, 16)) return F_RGBA32;
    if (memcmp(g, GUID_BASE, 15)) return F_NONE;
    for (int f = 1; f < F_COUNT; f++)
        if (WIC_XX[f] == g[15] && f != F_RGBA32) return f;
    return F_NONE;
}
// GUID_ContainerFormatPng / Jpeg / Bmp / Gif
static const uint8_t CONTAINERS[4][16] = {
    {0xf4, 0xfa, 0x7c, 0x1b, 0x3f, 0x71, 0x3c, 0x47, 0xbb, 0xcd, 0x61, 0x37, 0x42, 0x5f, 0xae, 0xaf},
    {0xaa, 0xa5, 0xe4, 0x19, 0x62, 0x56, 0xc5, 0x4f, 0xa0, 0xc0, 0x17, 0x58, 0x02, 0x8e, 0x10, 0x57},
    {0x7e, 0xd8, 0xf1, 0x0a, 0xfe, 0xfc, 0x88, 0x41, 0xbd, 0xeb, 0xa7, 0x90, 0x64, 0x71, 0xcb, 0xe3},
    {0x08, 0x56, 0x1f, 0x1f, 0x5e, 0x6a, 0xa3, 0x40, 0x9e, 0x23, 0x6c, 0xb8, 0xef, 0x7e, 0x9d, 0x41}};

// A decoded picture: rows of `stride` bytes in format `fmt`; `pal` ARGB for the indexed formats.
typedef struct { uint32_t w, h, stride; int fmt; uint8_t *px; uint32_t pal[256]; } Pic;

static void pic_free(Pic *p) {
    if (p) free(p->px), free(p);
}
static Pic *pic_new(uint32_t w, uint32_t h, int fmt) {
    Pic *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->w = w, p->h = h, p->fmt = fmt, p->stride = (uint32_t)(((uint64_t)w * BPP[fmt] + 7) / 8);
    if (!(p->px = calloc(1, (size_t)p->stride * h + 1))) return free(p), NULL;
    return p;
}

// ---- PNG ----
static uint32_t be32(const uint8_t *b) { return (uint32_t)b[0] << 24 | b[1] << 16 | b[2] << 8 | b[3]; }
static unsigned getbits(const uint8_t *row, uint64_t bit, unsigned n) { return (row[bit / 8] >> (8 - n - bit % 8)) & ((1u << n) - 1); }
static void setbits(uint8_t *row, uint64_t bit, unsigned n, unsigned v) {
    unsigned sh = 8 - n - (unsigned)(bit % 8);
    row[bit / 8] = (uint8_t)((row[bit / 8] & ~(((1u << n) - 1) << sh)) | v << sh);
}
static int paeth(int a, int b, int c) {
    int p = a + b - c, pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);
    return pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
}
// Unfilters `h` rows of `rb` bytes (each after its filter byte) in place; 0 on a bad filter type.
static int unfilter(uint8_t *d, uint32_t h, uint64_t rb, unsigned bpp) {
    uint8_t *prev = NULL;
    for (uint32_t y = 0; y < h; y++) {
        uint8_t f = d[y * (rb + 1)], *r = d + y * (rb + 1) + 1;
        for (uint64_t i = 0; i < rb; i++) {
            int a = i >= bpp ? r[i - bpp] : 0, b = prev ? prev[i] : 0, c = prev && i >= bpp ? prev[i - bpp] : 0;
            switch (f) {
            case 0: break;
            case 1: r[i] = (uint8_t)(r[i] + a); break;
            case 2: r[i] = (uint8_t)(r[i] + b); break;
            case 3: r[i] = (uint8_t)(r[i] + ((a + b) >> 1)); break;
            case 4: r[i] = (uint8_t)(r[i] + paeth(a, b, c)); break;
            default: return 0;
            }
        }
        prev = r;
    }
    return 1;
}

// The native format WIC's PNG decoder gives each colour type / depth.
// shortcut: a tRNS chunk on a gray or RGB picture is expanded to an alpha format (32bppBGRA / 64bppRGBA), not checked
// against WIC; no AS64 picture is known to have one.
static int png_fmt(int ct, int depth, int trns) {
    if (ct == 0 && !trns) return depth == 1 ? F_BW : depth == 2 ? F_G2 : depth == 4 ? F_G4 : depth == 8 ? F_G8 : F_G16;
    if (ct == 3) return depth == 1 ? F_I1 : depth == 2 ? F_I2 : depth == 4 ? F_I4 : F_I8;
    if (ct == 2 && !trns) return depth == 8 ? F_BGR24 : F_RGB48;
    return depth == 16 ? F_RGBA64 : F_BGRA32;  // gray + tRNS, RGB + tRNS, gray + alpha, RGBA
}

static Pic *png_decode(const uint8_t *b, size_t n) {
    if (n < 33 || memcmp(b, "\x89PNG\r\n\x1a\n", 8) || be32(b + 12) != 0x49484452) return NULL;  // IHDR first
    uint32_t w = be32(b + 16), h = be32(b + 20);
    int depth = b[24], ct = b[25], lace = b[28];
    static const int CH[7] = {1, 0, 3, 1, 2, 0, 4};
    if (!w || !h || w > 1u << 24 || h > 1u << 24 || ct > 6 || !CH[ct] || b[26] || b[27] || lace > 1) return NULL;
    if (depth != 1 && depth != 2 && depth != 4 && depth != 8 && depth != 16) return NULL;
    if ((ct == 3 && depth == 16) || ((ct == 2 || ct == 4 || ct == 6) && depth < 8)) return NULL;
    unsigned ch = (unsigned)CH[ct], pbits = ch * (unsigned)depth, bpp = pbits < 8 ? 1 : pbits / 8;
    uint32_t pal[256];
    for (int i = 0; i < 256; i++) pal[i] = 0xff000000u;
    int trns = 0;
    uint16_t key[3] = {0};
    // chunks: collect IDAT into one buffer
    size_t zn = 0, zcap = 0;
    uint8_t *z = NULL;
    for (size_t o = 8; o + 12 <= n;) {
        uint32_t len = be32(b + o), type = be32(b + o + 4);
        if (len > n - o - 12) break;
        const uint8_t *d = b + o + 8;
        if (type == 0x504c5445)  // PLTE
            for (uint32_t i = 0; i < len / 3 && i < 256; i++) pal[i] = 0xff000000u | (uint32_t)d[3 * i] << 16 | d[3 * i + 1] << 8 | d[3 * i + 2];
        else if (type == 0x74524e53) {  // tRNS
            trns = 1;
            if (ct == 3) for (uint32_t i = 0; i < len && i < 256; i++) pal[i] = (pal[i] & 0xffffff) | (uint32_t)d[i] << 24;
            else for (uint32_t i = 0; i < 3 && 2 * i + 1 < len; i++) key[i] = (uint16_t)(d[2 * i] << 8 | d[2 * i + 1]);
        } else if (type == 0x49444154) {  // IDAT
            if (zn + len > zcap) {
                uint8_t *g = realloc(z, zcap = (zn + len) * 2);
                if (!g) return free(z), NULL;
                z = g;
            }
            memcpy(z + zn, d, len), zn += len;
        } else if (type == 0x49454e44) break;  // IEND
        o += 12 + (size_t)len;
    }
    if (ct == 3) trns = 0;
    // the passes (one, or Adam7's seven), unfiltered into a raw non-interlaced image of PNG rows
    static const int X0[7] = {0, 4, 0, 2, 0, 1, 0}, Y0[7] = {0, 0, 4, 0, 2, 0, 1}, DX[7] = {8, 8, 4, 4, 2, 2, 1}, DY[7] = {8, 8, 8, 4, 4, 2, 2};
    int np = lace ? 7 : 1;
    uint64_t rb = ((uint64_t)w * pbits + 7) / 8, total = 0;
    for (int p = 0; p < np; p++) {
        uint64_t pw = lace ? (w + DX[p] - 1 - X0[p]) / DX[p] : w, ph = lace ? (h + DY[p] - 1 - Y0[p]) / DY[p] : h;
        if (pw && ph) total += ph * (1 + (pw * pbits + 7) / 8);
    }
    uint8_t *f = malloc(total + 1), *raw = calloc(1, rb * h + 1);
    z_stream s = {0};
    int ok = f && raw && z && inflateInit(&s) == Z_OK;
    if (ok) {
        s.next_in = z, s.avail_in = (uInt)zn, s.next_out = f, s.avail_out = (uInt)total;
        int r = inflate(&s, Z_FINISH);
        ok = (r == Z_STREAM_END || r == Z_OK || r == Z_BUF_ERROR) && s.total_out == total;
        inflateEnd(&s);
    }
    uint64_t off = 0;
    for (int p = 0; ok && p < np; p++) {
        uint64_t pw = lace ? (w + DX[p] - 1 - X0[p]) / DX[p] : w, ph = lace ? (h + DY[p] - 1 - Y0[p]) / DY[p] : h;
        if (!pw || !ph) continue;
        uint64_t prb = (pw * pbits + 7) / 8;
        if (!(ok = unfilter(f + off, (uint32_t)ph, prb, bpp))) break;
        for (uint64_t y = 0; y < ph; y++) {
            const uint8_t *src = f + off + y * (prb + 1) + 1;
            uint8_t *dst = raw + (lace ? Y0[p] + y * DY[p] : y) * rb;
            if (!lace) { memcpy(dst, src, prb); continue; }
            for (uint64_t x = 0; x < pw; x++) {
                uint64_t X = X0[p] + x * DX[p];
                if (pbits < 8) setbits(dst, X * pbits, pbits, getbits(src, x * pbits, pbits));
                else memcpy(dst + X * bpp, src + x * bpp, bpp);
            }
        }
        off += ph * (prb + 1);
    }
    free(f), free(z);
    Pic *pic = ok ? pic_new(w, h, png_fmt(ct, depth, trns)) : NULL;
    if (!pic) return free(raw), NULL;
    memcpy(pic->pal, pal, sizeof pal);
    // raw PNG samples -> the native format (16-bit samples are big-endian in PNG, little-endian in WIC)
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *r = raw + y * rb;
        uint8_t *o = pic->px + (size_t)y * pic->stride;
        if (BPP[pic->fmt] < 8 || pic->fmt == F_G8 || pic->fmt == F_I8) { memcpy(o, r, rb); continue; }
        for (uint32_t x = 0; x < w; x++) {
            uint16_t v[4];
            for (unsigned k = 0; k < ch; k++) v[k] = depth == 16 ? (uint16_t)(r[(x * ch + k) * 2] << 8 | r[(x * ch + k) * 2 + 1]) : r[x * ch + k];
            uint16_t R, Gc, B, A;
            if (ch <= 2) R = Gc = B = v[0], A = ch == 2 ? v[1] : depth == 16 ? 0xffff : 0xff;
            else R = v[0], Gc = v[1], B = v[2], A = ch == 4 ? v[3] : depth == 16 ? 0xffff : 0xff;
            if (trns && ch <= 3 && (ch == 1 ? v[0] == key[0] : v[0] == key[0] && v[1] == key[1] && v[2] == key[2])) A = 0;
            switch (pic->fmt) {
            case F_G16: o[2 * x] = (uint8_t)R, o[2 * x + 1] = (uint8_t)(R >> 8); break;
            case F_BGR24: o[3 * x] = (uint8_t)B, o[3 * x + 1] = (uint8_t)Gc, o[3 * x + 2] = (uint8_t)R; break;
            case F_BGRA32: o[4 * x] = (uint8_t)B, o[4 * x + 1] = (uint8_t)Gc, o[4 * x + 2] = (uint8_t)R, o[4 * x + 3] = (uint8_t)A; break;
            case F_RGB48: case F_RGBA64: {
                uint16_t q[4] = {R, Gc, B, A};
                for (int k = 0; k < (pic->fmt == F_RGB48 ? 3 : 4); k++)
                    o[(pic->fmt == F_RGB48 ? 6 : 8) * x + 2 * k] = (uint8_t)q[k], o[(pic->fmt == F_RGB48 ? 6 : 8) * x + 2 * k + 1] = (uint8_t)(q[k] >> 8);
                break;
            }
            }
        }
    }
    free(raw);
    return pic;
}

// ---- other containers, through ImageIO ----
static Pic *imageio_decode(const uint8_t *b, size_t n, int *container) {
    CFDataRef data = CFDataCreateWithBytesNoCopy(NULL, b, (CFIndex)n, kCFAllocatorNull);
    CGImageSourceRef src = data ? CGImageSourceCreateWithData(data, NULL) : NULL;
    CGImageRef img = src ? CGImageSourceCreateImageAtIndex(src, 0, NULL) : NULL;
    Pic *p = NULL;
    if (img) {
        CFStringRef t = CGImageSourceGetType(src);
        *container = t && CFEqual(t, CFSTR("public.jpeg")) ? 1 : t && CFEqual(t, CFSTR("com.microsoft.bmp")) ? 2
                   : t && CFEqual(t, CFSTR("com.compuserve.gif")) ? 3 : 0;
        uint32_t w = (uint32_t)CGImageGetWidth(img), h = (uint32_t)CGImageGetHeight(img);
        CGColorSpaceRef cs = CGImageGetColorSpace(img);
        int gray = cs && CGColorSpaceGetModel(cs) == kCGColorSpaceModelMonochrome;
        CGImageAlphaInfo ai = CGImageGetAlphaInfo(img);
        int alpha = ai != kCGImageAlphaNone && ai != kCGImageAlphaNoneSkipFirst && ai != kCGImageAlphaNoneSkipLast;
        // drawn in the picture's own colour space where a bitmap context takes it, so no colour conversion happens
        CGColorSpaceRef dcs = gray ? CGColorSpaceCreateDeviceGray() : CGColorSpaceCreateDeviceRGB();
        if (cs && CGColorSpaceGetModel(cs) == (gray ? kCGColorSpaceModelMonochrome : kCGColorSpaceModelRGB) && CGColorSpaceSupportsOutput(cs))
            CGColorSpaceRelease(dcs), dcs = CGColorSpaceRetain(cs);
        uint32_t stride = gray ? w : 4 * w;
        uint8_t *tmp = calloc((size_t)stride, h);
        CGContextRef cg = tmp ? CGBitmapContextCreate(tmp, w, h, 8, stride, dcs, gray ? kCGImageAlphaNone
                                                      : alpha ? kCGImageAlphaPremultipliedLast : kCGImageAlphaNoneSkipLast) : NULL;
        if (cg) {
            CGContextSetBlendMode(cg, kCGBlendModeCopy);
            CGContextDrawImage(cg, CGRectMake(0, 0, w, h), img);
            CGContextRelease(cg);
            if ((p = pic_new(w, h, gray ? F_G8 : alpha ? F_BGRA32 : F_BGR24)))
                for (uint32_t y = 0; y < h; y++) {
                    const uint8_t *s = tmp + (size_t)y * stride;
                    uint8_t *o = p->px + (size_t)y * p->stride;
                    if (gray) { memcpy(o, s, w); continue; }
                    for (uint32_t x = 0; x < w; x++) {
                        uint8_t r = s[4 * x], g = s[4 * x + 1], bl = s[4 * x + 2], a = s[4 * x + 3];
                        if (alpha && a && a != 255)  // un-premultiply
                            r = (uint8_t)((r * 255 + a / 2) / a), g = (uint8_t)((g * 255 + a / 2) / a), bl = (uint8_t)((bl * 255 + a / 2) / a);
                        if (alpha) o[4 * x] = bl, o[4 * x + 1] = g, o[4 * x + 2] = r, o[4 * x + 3] = a;
                        else o[3 * x] = bl, o[3 * x + 1] = g, o[3 * x + 2] = r;
                    }
                }
        }
        free(tmp);
        CGColorSpaceRelease(dcs);
        CGImageRelease(img);
    }
    if (src) CFRelease(src);
    if (data) CFRelease(data);
    return p;
}

// ---- conversion: a pixel as 16-bit RGBA (8-bit values v as v * 257, so >> 8 gives them back) ----
static void px16(const Pic *p, uint32_t x, uint32_t y, uint16_t o[4]) {
    const uint8_t *r = p->px + (size_t)y * p->stride;
    unsigned bits = BPP[p->fmt], v;
    switch (p->fmt) {
    case F_BW: case F_G2: case F_G4:
        v = getbits(r, (uint64_t)x * bits, bits) * (0xffffu / ((1u << bits) - 1));
        o[0] = o[1] = o[2] = (uint16_t)v, o[3] = 0xffff; return;
    case F_G8: o[0] = o[1] = o[2] = (uint16_t)(r[x] * 257), o[3] = 0xffff; return;
    case F_G16: o[0] = o[1] = o[2] = (uint16_t)(r[2 * x] | r[2 * x + 1] << 8), o[3] = 0xffff; return;
    case F_I1: case F_I2: case F_I4: case F_I8: {
        uint32_t c = p->pal[getbits(r, (uint64_t)x * bits, bits > 8 ? 8 : bits)];
        if (bits == 8) c = p->pal[r[x]];
        o[0] = (uint16_t)((c >> 16 & 255) * 257), o[1] = (uint16_t)((c >> 8 & 255) * 257), o[2] = (uint16_t)((c & 255) * 257), o[3] = (uint16_t)((c >> 24) * 257);
        return;
    }
    case F_BGR24: o[0] = (uint16_t)(r[3 * x + 2] * 257), o[1] = (uint16_t)(r[3 * x + 1] * 257), o[2] = (uint16_t)(r[3 * x] * 257), o[3] = 0xffff; return;
    case F_BGR32: case F_BGRA32:
        o[0] = (uint16_t)(r[4 * x + 2] * 257), o[1] = (uint16_t)(r[4 * x + 1] * 257), o[2] = (uint16_t)(r[4 * x] * 257);
        o[3] = p->fmt == F_BGR32 ? 0xffff : (uint16_t)(r[4 * x + 3] * 257); return;
    case F_RGBA32: for (int k = 0; k < 4; k++) o[k] = (uint16_t)(r[4 * x + k] * 257); return;
    case F_RGB48: case F_RGBA64: {
        int n = p->fmt == F_RGB48 ? 3 : 4;
        for (int k = 0; k < n; k++) o[k] = (uint16_t)(r[2 * (n * x + k)] | r[2 * (n * x + k) + 1] << 8);
        if (n == 3) o[3] = 0xffff;
        return;
    }
    }
}
static int is_gray(int f) { return f == F_BW || f == F_G2 || f == F_G4 || f == F_G8; }
// What this converter does: DirectXTex's table from the formats our decoders give.
static int can_convert(int from, int to) {
    if (from == F_NONE || to == F_NONE) return 0;
    if (from == to) return 1;
    if (to == F_G8) return is_gray(from);
    if (to == F_RGBA32 || to == F_BGRA32 || to == F_BGR24 || to == F_BGR32) return BPP[from] <= 32 && from != F_G16;
    if (to == F_RGBA64) return from == F_RGB48 || from == F_RGBA64;
    return 0;
}
static Pic *convert(const Pic *s, int to) {
    Pic *d = pic_new(s->w, s->h, to);
    if (!d) return NULL;
    for (uint32_t y = 0; y < s->h; y++) {
        uint8_t *o = d->px + (size_t)y * d->stride;
        for (uint32_t x = 0; x < s->w; x++) {
            uint16_t v[4];
            px16(s, x, y, v);
            if (to == F_G8) o[x] = (uint8_t)(v[0] >> 8);
            else if (to == F_RGBA32) for (int k = 0; k < 4; k++) o[4 * x + k] = (uint8_t)(v[k] >> 8);
            else if (to == F_BGRA32 || to == F_BGR32)  // 32bppBGR's fourth byte: 255 as WIC writes it
                o[4 * x] = (uint8_t)(v[2] >> 8), o[4 * x + 1] = (uint8_t)(v[1] >> 8), o[4 * x + 2] = (uint8_t)(v[0] >> 8), o[4 * x + 3] = to == F_BGR32 ? 255 : (uint8_t)(v[3] >> 8);
            else if (to == F_BGR24) o[3 * x] = (uint8_t)(v[2] >> 8), o[3 * x + 1] = (uint8_t)(v[1] >> 8), o[3 * x + 2] = (uint8_t)(v[0] >> 8);
            else for (int k = 0; k < 4; k++) o[8 * x + 2 * k] = (uint8_t)v[k], o[8 * x + 2 * k + 1] = (uint8_t)(v[k] >> 8);
        }
    }
    return d;
}

// ---- COM objects: { vtable, ref, kind @16, Pic * @24 / fields } ----
enum { K_FACTORY = 1, K_STREAM, K_DECODER, K_FRAME, K_CONVERTER };
enum { O_KIND = 16, O_PIC = 24, O_A = 32, O_B = 40, O_C = 48, O_D = 56 };

static const char *const FACTORY_M[] = {"QueryInterface", "AddRef", "Release", "CreateDecoderFromFilename",
    "CreateDecoderFromStream", "CreateDecoderFromFileHandle", "CreateComponentInfo", "CreateDecoder", "CreateEncoder",
    "CreatePalette", "CreateFormatConverter", "CreateBitmapScaler", "CreateBitmapClipper", "CreateBitmapFlipRotator",
    "CreateStream", "CreateColorContext", "CreateColorTransformer", "CreateBitmap", "CreateBitmapFromSource",
    "CreateBitmapFromSourceRect", "CreateBitmapFromMemory", "CreateBitmapFromHBITMAP", "CreateBitmapFromHICON",
    "CreateComponentEnumerator", "CreateFastMetadataEncoderFromDecoder", "CreateFastMetadataEncoderFromFrameDecode",
    "CreateQueryWriter", "CreateQueryWriterFromReader", "CreateImageEncoder"};  // the last: IWICImagingFactory2
static const char *const STREAM_M[] = {"QueryInterface", "AddRef", "Release", "Read", "Write", "Seek", "SetSize",
    "CopyTo", "Commit", "Revert", "LockRegion", "UnlockRegion", "Stat", "Clone", "InitializeFromIStream",
    "InitializeFromFilename", "InitializeFromMemory", "InitializeFromIStreamRegion"};
static const char *const DECODER_M[] = {"QueryInterface", "AddRef", "Release", "QueryCapability", "Initialize",
    "GetContainerFormat", "GetDecoderInfo", "CopyPalette", "GetMetadataQueryReader", "GetPreview", "GetColorContexts",
    "GetThumbnail", "GetFrameCount", "GetFrame"};
static const char *const FRAME_M[] = {"QueryInterface", "AddRef", "Release", "GetSize", "GetPixelFormat",
    "GetResolution", "CopyPalette", "CopyPixels", "GetMetadataQueryReader", "GetColorContexts", "GetThumbnail"};
static const char *const CONVERTER_M[] = {"QueryInterface", "AddRef", "Release", "GetSize", "GetPixelFormat",
    "GetResolution", "CopyPalette", "CopyPixels", "Initialize", "CanConvert"};
static G FACTORY_VT, STREAM_VT, DECODER_VT, FRAME_VT, CONVERTER_VT;
static pthread_once_t VT_ONCE = PTHREAD_ONCE_INIT;
static void make_vts(void) {
    FACTORY_VT = com_vtable("windowscodecs.dll", "IWICImagingFactory", FACTORY_M, N(FACTORY_M));
    STREAM_VT = com_vtable("windowscodecs.dll", "IWICStream", STREAM_M, N(STREAM_M));
    DECODER_VT = com_vtable("windowscodecs.dll", "IWICBitmapDecoder", DECODER_M, N(DECODER_M));
    FRAME_VT = com_vtable("windowscodecs.dll", "IWICBitmapFrameDecode", FRAME_M, N(FRAME_M));
    CONVERTER_VT = com_vtable("windowscodecs.dll", "IWICFormatConverter", CONVERTER_M, N(CONVERTER_M));
    // our own Release, which frees what the object holds at the last reference
    G rel = rt_thunk("windowscodecs.dll", "WIC::Release");
    G vts[] = {FACTORY_VT, STREAM_VT, DECODER_VT, FRAME_VT, CONVERTER_VT};
    for (int i = 0; i < N(vts); i++) wr64(vts[i] + 16, rel);
}
static G obj(G vt, int kind) {
    G o = com_new(vt, 64);
    if (o) wr32(o + O_KIND, (uint32_t)kind);
    return o;
}
static void release(G o);
static void enc_release(G o);
HOST_NAMED(windowscodecs, wic_release, "WIC::Release") { uint32_t n = com_release(ARG(0)); if (!n) release(ARG(0)); ret_i32(c, n); }
static void release(G o) {
    switch (rd32(o + O_KIND)) {
    case K_DECODER: case K_FRAME: pic_free((Pic *)(uintptr_t)rd64(o + O_PIC)); break;
    case K_CONVERTER:
        pic_free((Pic *)(uintptr_t)rd64(o + O_PIC));
        if (rd64(o + O_A) && !com_release(rd64(o + O_A))) release(rd64(o + O_A));
        break;
    default: enc_release(o);
    }
    if (rd32(o + O_KIND) != K_FACTORY) free((void *)(uintptr_t)o);
}
// Our bitmap sources share their Pic: the decoder owns its copy, frames and converters their own.
static Pic *pic_dup(const Pic *p) {
    Pic *q = p ? pic_new(p->w, p->h, p->fmt) : NULL;
    if (q) memcpy(q->px, p->px, (size_t)p->stride * p->h), memcpy(q->pal, p->pal, sizeof q->pal);
    return q;
}
static G BITMAP_VT;
static Pic *pic_of(G o) {
    G vt = rd64(o);
    return vt == FRAME_VT || vt == CONVERTER_VT || (vt && vt == BITMAP_VT) ? (Pic *)(uintptr_t)rd64(o + O_PIC) : NULL;
}

// CLSID_WICImagingFactory1 {cacaf262-9370-4615-a13b-9f5539da4c0a}, CLSID_WICImagingFactory2 {317d06e8-5f24-...}
uint32_t wic_create(G clsid, G out) {
    uint32_t d1 = rd32(clsid);
    if (d1 != 0xcacaf262u && d1 != 0x317d06e8u) return REGDB_E_CLASSNOTREG;
    pthread_once(&VT_ONCE, make_vts);
    static G factory;
    if (!factory) factory = obj(FACTORY_VT, K_FACTORY);  // never freed; shared like Windows' in-proc server
    com_addref(factory);
    wr64(out, factory);
    return S_OK;
}

// ---- IWICImagingFactory ----
COM_METHOD(windowscodecs, IWICImagingFactory, CreateStream) {  // (this, IWICStream **)
    if (!ARG(1)) return ret_i32(c, E_INVALIDARG);
    wr64(ARG(1), obj(STREAM_VT, K_STREAM));
    ret_i32(c, S_OK);
}
COM_METHOD(windowscodecs, IWICStream, InitializeFromMemory) {  // (this, BYTE *, DWORD)
    if (!ARG(1)) return ret_i32(c, E_INVALIDARG);
    wr64(ARG(0) + O_A, ARG(1)), wr64(ARG(0) + O_B, (uint32_t)ARG(2)), wr64(ARG(0) + O_C, 0);
    ret_i32(c, S_OK);
}
COM_METHOD(windowscodecs, IWICImagingFactory, CreateDecoderFromStream) {  // (this, IStream *, vendor GUID *, options, decoder **)
    if (!ARG(1) || !ARG(4)) return ret_i32(c, E_INVALIDARG);
    wr64(ARG(4), 0);
    if (rd64(ARG(1)) != STREAM_VT) {
        fprintf(stderr, "[wic] CreateDecoderFromStream on a stream that isn't ours: not done\n");
        return ret_i32(c, E_NOTIMPL);
    }
    const uint8_t *b = (const uint8_t *)(uintptr_t)rd64(ARG(1) + O_A);
    size_t n = rd64(ARG(1) + O_B);
    if (!b) return ret_i32(c, WINCODEC_ERR_WRONGSTATE);
    int container = 0;
    Pic *p = n >= 8 && !memcmp(b, "\x89PNG", 4) ? png_decode(b, n) : imageio_decode(b, n, &container);
    if (!p) {
        fprintf(stderr, "[wic] no decoder for this picture (%zu bytes, starts %02x %02x %02x %02x)\n", n, n > 0 ? b[0] : 0,
                n > 1 ? b[1] : 0, n > 2 ? b[2] : 0, n > 3 ? b[3] : 0);
        return ret_i32(c, n >= 8 && !memcmp(b, "\x89PNG", 4) ? WINCODEC_ERR_BADIMAGE : WINCODEC_ERR_COMPONENTNOTFOUND);
    }
    G d = obj(DECODER_VT, K_DECODER);
    wr64(d + O_PIC, (uint64_t)(uintptr_t)p), wr32(d + O_A, (uint32_t)container);
    wr64(ARG(4), d);
    ret_i32(c, S_OK);
}
COM_METHOD(windowscodecs, IWICImagingFactory, CreateFormatConverter) {  // (this, IWICFormatConverter **)
    if (!ARG(1)) return ret_i32(c, E_INVALIDARG);
    wr64(ARG(1), obj(CONVERTER_VT, K_CONVERTER));
    ret_i32(c, S_OK);
}

// ---- IWICBitmapDecoder ----
COM_METHOD(windowscodecs, IWICBitmapDecoder, GetContainerFormat) {  // (this, GUID *)
    if (!ARG(1)) return ret_i32(c, E_INVALIDARG);
    memcpy((void *)(uintptr_t)ARG(1), CONTAINERS[rd32(ARG(0) + O_A) & 3], 16);
    ret_i32(c, S_OK);
}
COM_METHOD(windowscodecs, IWICBitmapDecoder, GetFrameCount) {  // (this, UINT *)
    if (!ARG(1)) return ret_i32(c, E_INVALIDARG);
    wr32(ARG(1), 1);  // shortcut: the first frame only (an animated GIF's others are not read; AS64 asks for frame 0)
    ret_i32(c, S_OK);
}
COM_METHOD(windowscodecs, IWICBitmapDecoder, GetFrame) {  // (this, UINT index, IWICBitmapFrameDecode **)
    if (!ARG(2)) return ret_i32(c, E_INVALIDARG);
    if ((uint32_t)ARG(1)) return wr64(ARG(2), 0), ret_i32(c, E_INVALIDARG);
    Pic *p = pic_dup((Pic *)(uintptr_t)rd64(ARG(0) + O_PIC));
    if (!p) return wr64(ARG(2), 0), ret_i32(c, E_OUTOFMEMORY);
    G f = obj(FRAME_VT, K_FRAME);
    wr64(f + O_PIC, (uint64_t)(uintptr_t)p);
    wr64(ARG(2), f);
    ret_i32(c, S_OK);
}
COM_METHOD(windowscodecs, IWICBitmapDecoder, GetMetadataQueryReader) { if (ARG(1)) wr64(ARG(1), 0); ret_i32(c, WINCODEC_ERR_UNSUPPORTEDOPERATION); }
COM_METHOD(windowscodecs, IWICBitmapFrameDecode, GetMetadataQueryReader) {
    // shortcut: no metadata readers; DirectXTex asks only without WIC_FLAGS_IGNORE_SRGB and takes this answer as "none"
    if (ARG(1)) wr64(ARG(1), 0);
    ret_i32(c, WINCODEC_ERR_UNSUPPORTEDOPERATION);
}

// ---- IWICBitmapSource (frames and converters) ----
static void get_size(CPU *c, G sp) {
    Pic *p = pic_of(ARG(0));
    if (!p) return ret_i32(c, WINCODEC_ERR_WRONGSTATE);
    if (!ARG(1) || !ARG(2)) return ret_i32(c, E_INVALIDARG);
    wr32(ARG(1), p->w), wr32(ARG(2), p->h);
    ret_i32(c, S_OK);
}
static void get_format(CPU *c, G sp) {
    Pic *p = pic_of(ARG(0));
    if (!p) return ret_i32(c, WINCODEC_ERR_WRONGSTATE);
    if (!ARG(1)) return ret_i32(c, E_INVALIDARG);
    uint8_t g[16];
    fmt_guid(p->fmt, g);
    memcpy((void *)(uintptr_t)ARG(1), g, 16);
    ret_i32(c, S_OK);
}
static void get_resolution(CPU *c, G sp) {
    if (!ARG(1) || !ARG(2)) return ret_i32(c, E_INVALIDARG);
    double d = 96.0;  // shortcut: pHYs / JFIF density not read; DirectXTex doesn't ask
    memcpy((void *)(uintptr_t)ARG(1), &d, 8), memcpy((void *)(uintptr_t)ARG(2), &d, 8);
    ret_i32(c, S_OK);
}
static void copy_pixels(CPU *c, G sp) {  // (this, const WICRect *, UINT stride, UINT size, BYTE *)
    Pic *p = pic_of(ARG(0));
    if (!p) return ret_i32(c, WINCODEC_ERR_WRONGSTATE);
    int32_t x = 0, y = 0, w = (int32_t)p->w, h = (int32_t)p->h;
    if (ARG(1)) x = (int32_t)rd32(ARG(1)), y = (int32_t)rd32(ARG(1) + 4), w = (int32_t)rd32(ARG(1) + 8), h = (int32_t)rd32(ARG(1) + 12);
    uint32_t stride = (uint32_t)ARG(2), size = (uint32_t)ARG(3);
    uint64_t bits = BPP[p->fmt], rowb = ((uint64_t)w * bits + 7) / 8;
    if (!ARG(4) || x < 0 || y < 0 || w < 0 || h < 0 || (uint64_t)x + w > p->w || (uint64_t)y + h > p->h || stride < rowb
        || (h && (uint64_t)stride * (h - 1) + rowb > size))
        return ret_i32(c, E_INVALIDARG);
    if (x * bits % 8) return fprintf(stderr, "[wic] CopyPixels at a sub-byte x: not done\n"), ret_i32(c, E_NOTIMPL);
    for (int32_t r = 0; r < h; r++)
        memcpy((void *)(uintptr_t)(ARG(4) + (uint64_t)r * stride), p->px + (size_t)(y + r) * p->stride + x * bits / 8, rowb);
    ret_i32(c, S_OK);
}
static void no_palette(CPU *c, G sp) {
    Pic *p = pic_of(ARG(0));
    if (p && p->fmt >= F_I1 && p->fmt <= F_I8) fprintf(stderr, "[wic] CopyPalette: not done (IWICPalette)\n");
    ret_i32(c, p && p->fmt >= F_I1 && p->fmt <= F_I8 ? E_NOTIMPL : WINCODEC_ERR_PALETTEUNAVAILABLE);
}
COM_METHOD(windowscodecs, IWICBitmapFrameDecode, GetSize) { get_size(c, sp); }
COM_METHOD(windowscodecs, IWICBitmapFrameDecode, GetPixelFormat) { get_format(c, sp); }
COM_METHOD(windowscodecs, IWICBitmapFrameDecode, GetResolution) { get_resolution(c, sp); }
COM_METHOD(windowscodecs, IWICBitmapFrameDecode, CopyPixels) { copy_pixels(c, sp); }
COM_METHOD(windowscodecs, IWICBitmapFrameDecode, CopyPalette) { no_palette(c, sp); }
COM_METHOD(windowscodecs, IWICFormatConverter, GetSize) { get_size(c, sp); }
COM_METHOD(windowscodecs, IWICFormatConverter, GetPixelFormat) { get_format(c, sp); }
COM_METHOD(windowscodecs, IWICFormatConverter, GetResolution) { get_resolution(c, sp); }
COM_METHOD(windowscodecs, IWICFormatConverter, CopyPixels) { copy_pixels(c, sp); }
COM_METHOD(windowscodecs, IWICFormatConverter, CopyPalette) { no_palette(c, sp); }

// ---- IWICFormatConverter ----
COM_METHOD(windowscodecs, IWICFormatConverter, CanConvert) {  // (this, GUID *src, GUID *dst, BOOL *)
    if (!ARG(1) || !ARG(2) || !ARG(3)) return ret_i32(c, E_INVALIDARG);
    wr32(ARG(3), (uint32_t)can_convert(guid_fmt(ARG(1)), guid_fmt(ARG(2))));
    ret_i32(c, S_OK);
}
// (this, IWICBitmapSource *, GUID *dst, dither, IWICPalette *, double alpha threshold, palette type): dithering and
// the palette only matter for conversions to indexed or fewer bits, which this converter doesn't do.
COM_METHOD(windowscodecs, IWICFormatConverter, Initialize) {
    if (!ARG(1) || !ARG(2)) return ret_i32(c, E_INVALIDARG);
    if (rd64(ARG(0) + O_PIC)) return ret_i32(c, WINCODEC_ERR_WRONGSTATE);
    Pic *s = pic_of(ARG(1));
    int to = guid_fmt(ARG(2));
    if (!s) return fprintf(stderr, "[wic] FormatConverter on a source that isn't ours: not done\n"), ret_i32(c, E_NOTIMPL);
    if (!can_convert(s->fmt, to)) {
        fprintf(stderr, "[wic] FormatConverter: format %d to %d not done\n", s->fmt, to);
        return ret_i32(c, WINCODEC_ERR_UNSUPPORTEDOPERATION);
    }
    Pic *d = to == s->fmt ? pic_dup(s) : convert(s, to);
    if (!d) return ret_i32(c, E_OUTOFMEMORY);
    wr64(ARG(0) + O_PIC, (uint64_t)(uintptr_t)d);
    ret_i32(c, S_OK);
}

// ---- encoding (DirectXTex SaveToWICMemory: save-game pictures and screenshots, dx11_surfaces.cpp
// SaveSurfaceToMemory), ported from ~/mow4mac/runtime/wic.c to 64 bits and to Pic. The calls: CreateStreamOnHGlobal
// (NULL, TRUE, &s) -> CreateEncoder(container) -> encoder Initialize(s) -> CreateNewFrame(frame, bag) -> [bag Write]
// -> frame Initialize / SetSize / SetResolution / SetPixelFormat (in/out: the codec's nearest format, as WIC's) /
// GetMetadataQueryWriter / WritePixels, or CreateBitmapFromMemory + converter + WriteSource / Commit -> encoder
// Commit -> s Stat / Seek(0) / Read. ImageIO encodes at the frame's Commit and writes the file into the stream.
// shortcut: no metadata writer (Windows' PNG gets a tEXt "Software" chunk DirectXTex adds; ours doesn't) and
// ImageIO's encoders, not WIC's: the files differ in bytes, not in what they show (JPEG: in its losses). Pictures
// only, nothing synchronised reads them.
enum { K_MEMSTREAM = 10, K_ENCODER, K_FRAMEENC, K_BAG, K_BITMAP };
static const char *const MEMSTREAM_M[] = {"QueryInterface", "AddRef", "Release", "Read", "Write", "Seek", "SetSize",
    "CopyTo", "Commit", "Revert", "LockRegion", "UnlockRegion", "Stat", "Clone"};
static const char *const ENCODER_M[] = {"QueryInterface", "AddRef", "Release", "Initialize", "GetContainerFormat",
    "GetEncoderInfo", "SetColorContexts", "SetPalette", "SetThumbnail", "SetPreview", "CreateNewFrame", "Commit",
    "GetMetadataQueryWriter"};
static const char *const FRAMEENC_M[] = {"QueryInterface", "AddRef", "Release", "Initialize", "SetSize", "SetResolution",
    "SetPixelFormat", "SetColorContexts", "SetPalette", "SetThumbnail", "WritePixels", "WriteSource", "Commit",
    "GetMetadataQueryWriter"};
static const char *const BITMAP_M[] = {"QueryInterface", "AddRef", "Release", "GetSize", "GetPixelFormat",
    "GetResolution", "CopyPalette", "CopyPixels", "Lock", "SetPalette", "SetResolution"};
static const char *const BAG_M[] = {"QueryInterface", "AddRef", "Release", "Read", "Write", "CountProperties",
    "GetPropertyInfo", "LoadObject"};
static G MEMSTREAM_VT, ENCODER_VT, FRAMEENC_VT, BAG_VT;
static pthread_once_t ENC_ONCE = PTHREAD_ONCE_INIT;
static void enc_vts(void) {
    pthread_once(&VT_ONCE, make_vts);
    MEMSTREAM_VT = com_vtable("windowscodecs.dll", "IStream", MEMSTREAM_M, N(MEMSTREAM_M));
    ENCODER_VT = com_vtable("windowscodecs.dll", "IWICBitmapEncoder", ENCODER_M, N(ENCODER_M));
    FRAMEENC_VT = com_vtable("windowscodecs.dll", "IWICBitmapFrameEncode", FRAMEENC_M, N(FRAMEENC_M));
    BAG_VT = com_vtable("windowscodecs.dll", "IPropertyBag2", BAG_M, N(BAG_M));
    BITMAP_VT = com_vtable("windowscodecs.dll", "IWICBitmap", BITMAP_M, N(BITMAP_M));
    G rel = rt_thunk("windowscodecs.dll", "WIC::Release"), vts[] = {MEMSTREAM_VT, ENCODER_VT, FRAMEENC_VT, BAG_VT, BITMAP_VT};
    for (int i = 0; i < N(vts); i++) wr64(vts[i] + 16, rel);
}
// Frees what an encoding object holds (release() calls it for these kinds).
static void enc_release(G o) {
    switch (rd32(o + O_KIND)) {
    case K_MEMSTREAM: free((void *)(uintptr_t)rd64(o + O_PIC)); break;
    case K_ENCODER: if (rd64(o + O_A) && !com_release(rd64(o + O_A))) release(rd64(o + O_A)); break;
    case K_FRAMEENC: case K_BITMAP: pic_free((Pic *)(uintptr_t)rd64(o + O_PIC)); break;
    }
}

// Memory stream { data @24, size @32, capacity @40, position @48 }: CreateStreamOnHGlobal(NULL, ...) only (AS64 never
// asks for the HGLOBAL: GetHGlobalFromStream is not imported).
G wic_hglobal_stream(void) {
    pthread_once(&ENC_ONCE, enc_vts);
    return obj(MEMSTREAM_VT, K_MEMSTREAM);
}
static int mem_write(G s, const void *p, uint64_t n) {
    uint64_t pos = rd64(s + O_C), size = rd64(s + O_A), cap = rd64(s + O_B), end = pos + n;
    if (end < pos) return 0;
    if (end > cap) {
        uint64_t nc = cap > end / 2 ? cap * 2 : end;
        if (nc < 65536) nc = 65536;
        void *d = realloc((void *)(uintptr_t)rd64(s + O_PIC), nc);
        if (!d) return 0;
        wr64(s + O_PIC, (uint64_t)(uintptr_t)d), wr64(s + O_B, cap = nc);
    }
    uint8_t *d = (uint8_t *)(uintptr_t)rd64(s + O_PIC);
    if (pos > size) memset(d + size, 0, pos - size);  // a seek past the end leaves zeros
    memcpy(d + pos, p, n);
    wr64(s + O_C, end);
    if (end > size) wr64(s + O_A, end);
    return 1;
}
COM_METHOD(windowscodecs, IStream, Read) {  // (this, buffer, ULONG bytes, ULONG *read)
    G s = ARG(0);
    uint64_t pos = rd64(s + O_C), size = rd64(s + O_A), n = pos < size ? size - pos : 0;
    if (n > (uint32_t)ARG(2)) n = (uint32_t)ARG(2);
    if (n) memcpy((void *)(uintptr_t)ARG(1), (uint8_t *)(uintptr_t)rd64(s + O_PIC) + pos, n);
    wr64(s + O_C, pos + n);
    if (ARG(3)) wr32(ARG(3), (uint32_t)n);
    ret_i32(c, S_OK);
}
COM_METHOD(windowscodecs, IStream, Write) {  // (this, data, ULONG bytes, ULONG *written)
    int ok = mem_write(ARG(0), (void *)(uintptr_t)ARG(1), (uint32_t)ARG(2));
    if (ARG(3)) wr32(ARG(3), ok ? (uint32_t)ARG(2) : 0);
    ret_i32(c, ok ? S_OK : 0x80030008u);  // STG_E_MEDIUMFULL
}
COM_METHOD(windowscodecs, IStream, Seek) {  // (this, LARGE_INTEGER move (by value), origin, ULARGE_INTEGER *)
    G s = ARG(0);
    uint32_t o = (uint32_t)ARG(2);
    int64_t base = o == 0 ? 0 : o == 1 ? (int64_t)rd64(s + O_C) : o == 2 ? (int64_t)rd64(s + O_A) : -1, to = base + (int64_t)ARG(1);
    if (base < 0 || to < 0) return ret_i32(c, 0x80030001u);  // STG_E_INVALIDFUNCTION
    wr64(s + O_C, (uint64_t)to);
    if (ARG(3)) wr64(ARG(3), (uint64_t)to);
    ret_i32(c, S_OK);
}
COM_METHOD(windowscodecs, IStream, Stat) {  // (this, STATSTG * (80 bytes: name @0, type @8, cbSize @16), flags): no name
    if (!ARG(1)) return ret_i32(c, 0x80030009u);  // STG_E_INVALIDPOINTER
    memset((void *)(uintptr_t)ARG(1), 0, 80);
    wr32(ARG(1) + 8, 2), wr64(ARG(1) + 16, rd64(ARG(0) + O_A));  // STGTY_STREAM
    ret_i32(c, S_OK);
}

// Encoder { container @24 (0 PNG, 1 JPEG, 2 BMP, as CONTAINERS), stream @32 (a reference) }.
COM_METHOD(windowscodecs, IWICImagingFactory, CreateEncoder) {  // (this, GUID *container, GUID *vendor, encoder **)
    if (!ARG(1) || !ARG(3)) return ret_i32(c, E_INVALIDARG);
    int k = 0;
    while (k < 3 && memcmp((void *)(uintptr_t)ARG(1), CONTAINERS[k], 16)) k++;
    if (k == 3) return wr64(ARG(3), 0), ret_i32(c, WINCODEC_ERR_COMPONENTNOTFOUND);
    pthread_once(&ENC_ONCE, enc_vts);
    G e = obj(ENCODER_VT, K_ENCODER);
    wr32(e + O_PIC, (uint32_t)k);
    wr64(ARG(3), e);
    ret_i32(c, S_OK);
}
COM_METHOD(windowscodecs, IWICBitmapEncoder, Initialize) {  // (this, IStream *, cache option)
    if (!ARG(1) || rd64(ARG(1)) != MEMSTREAM_VT) {
        fprintf(stderr, "[wic] IWICBitmapEncoder::Initialize: only streams from CreateStreamOnHGlobal are done\n");
        return ret_i32(c, WINCODEC_ERR_UNSUPPORTEDOPERATION);
    }
    if (rd64(ARG(0) + O_A)) return ret_i32(c, WINCODEC_ERR_WRONGSTATE);
    com_addref(ARG(1));
    wr64(ARG(0) + O_A, ARG(1));
    ret_i32(c, S_OK);
}
COM_METHOD(windowscodecs, IWICBitmapEncoder, GetContainerFormat) {
    if (!ARG(1)) return ret_i32(c, E_INVALIDARG);
    memcpy((void *)(uintptr_t)ARG(1), CONTAINERS[rd32(ARG(0) + O_PIC) % 3], 16);
    ret_i32(c, S_OK);
}
// Frame { Pic @24 (made at the first write), encoder @32, w @40 / h @44, bag @48, format @56, rows written @60 }; bag { JPEG quality (float) @24, BMP V5 header @28 }. shortcut: the frame holds no
// references to its encoder and bag (DirectXTex releases the frame first, as WIC requires).
COM_METHOD(windowscodecs, IWICBitmapEncoder, CreateNewFrame) {  // (this, frame **, IPropertyBag2 ** or NULL)
    if (!ARG(1)) return ret_i32(c, E_INVALIDARG);
    G f = obj(FRAMEENC_VT, K_FRAMEENC);
    wr64(f + O_A, ARG(0));
    if (ARG(2)) {
        G b = obj(BAG_VT, K_BAG);
        float q = 0.9f;  // WIC's default JPEG quality
        memcpy((void *)(uintptr_t)(b + O_PIC), &q, 4);
        wr64(ARG(2), b);
        wr64(f + O_C, b);
    }
    wr64(ARG(1), f);
    ret_i32(c, S_OK);
}
COM_METHOD(windowscodecs, IWICBitmapEncoder, Commit) { ret_i32(c, S_OK); }  // the frame's Commit wrote the file
COM_METHOD(windowscodecs, IWICBitmapEncoder, GetMetadataQueryWriter) { if (ARG(1)) wr64(ARG(1), 0); ret_i32(c, WINCODEC_ERR_UNSUPPORTEDOPERATION); }
COM_METHOD(windowscodecs, IPropertyBag2, Write) {  // (this, count, PROPBAG2[count] (40 bytes, name @16), VARIANT[count] (24, vt @0, value @8))
    for (uint32_t i = 0; i < (uint32_t)ARG(1); i++) {
        G name = rd64(ARG(2) + 40ull * i + 16), v = ARG(3) + 24ull * i;
        char n[64] = "";
        if (name) for (int k = 0; k < 63 && rd16(name + 2ull * k); k++) n[k] = (char)rd16(name + 2ull * k), n[k + 1] = 0;
        if (!strcmp(n, "ImageQuality") && rd16(v) == 4) memcpy((void *)(uintptr_t)(ARG(0) + O_PIC), (void *)(uintptr_t)(v + 8), 4);  // VT_R4
        else if (!strcmp(n, "EnableV5Header32bppBGRA") && rd16(v) == 11) wr32(ARG(0) + O_PIC + 4, rd16(v + 8) != 0);  // VT_BOOL
        else fprintf(stderr, "[wic] IPropertyBag2::Write(%s, vt %u): ignored\n", n, rd16(v));
    }
    ret_i32(c, S_OK);
}
COM_METHOD(windowscodecs, IWICBitmapFrameEncode, Initialize) { ret_i32(c, S_OK); }  // the bag is the one CreateNewFrame made
COM_METHOD(windowscodecs, IWICBitmapFrameEncode, SetSize) {
    if (!(uint32_t)ARG(1) || !(uint32_t)ARG(2)) return ret_i32(c, E_INVALIDARG);
    wr32(ARG(0) + O_B, (uint32_t)ARG(1)), wr32(ARG(0) + O_B + 4, (uint32_t)ARG(2));
    ret_i32(c, S_OK);
}
COM_METHOD(windowscodecs, IWICBitmapFrameEncode, SetResolution) { ret_i32(c, S_OK); }  // (this, double, double): not stored
// The format each codec writes for the one asked (WIC's encoders: JPEG gray or 24bppBGR; PNG its native formats, 32bpp
// RGB orders to 32bppBGRA; BMP 24bppBGR, 32bppBGR, 32bppBGRA with the V5 header option).
static int enc_format(int container, int f, int v5) {
    if (container == 1) return f == F_G8 ? F_G8 : F_BGR24;
    if (container == 0) {
        if (f == F_RGBA32) return F_BGRA32;
        if (f == F_BGR32) return F_BGR24;
        return f == F_NONE ? F_BGRA32 : f;
    }
    if (f == F_BGR24 || f == F_BGR32) return f;
    return (f == F_BGRA32 || f == F_RGBA32) ? (v5 ? F_BGRA32 : F_BGR32) : F_BGR24;
}
COM_METHOD(windowscodecs, IWICBitmapFrameEncode, SetPixelFormat) {  // (this, GUID * in / out)
    if (!ARG(1)) return ret_i32(c, E_INVALIDARG);
    G f = ARG(0), bag = rd64(f + O_C);
    int k = enc_format((int)rd32(rd64(f + O_A) + O_PIC), guid_fmt(ARG(1)), bag && rd32(bag + O_PIC + 4));
    uint8_t g[16];
    fmt_guid(k, g);
    memcpy((void *)(uintptr_t)ARG(1), g, 16);
    wr32(f + O_D, (uint32_t)k);
    ret_i32(c, S_OK);
}
COM_METHOD(windowscodecs, IWICBitmapFrameEncode, GetMetadataQueryWriter) { if (ARG(1)) wr64(ARG(1), 0); ret_i32(c, WINCODEC_ERR_UNSUPPORTEDOPERATION); }
// The frame's Pic (made on the first write) and the row its next n rows go to, or NULL with *hr set.
static Pic *rows_at(G f, uint32_t n, uint32_t *row0, uint32_t *hr) {
    uint32_t w = rd32(f + O_B), h = rd32(f + O_B + 4), done = rd32(f + O_D + 4);
    int k = (int)rd32(f + O_D);
    if (!w || !h || k == F_NONE || n > h - done) return *hr = WINCODEC_ERR_WRONGSTATE, NULL;
    Pic *p = (Pic *)(uintptr_t)rd64(f + O_PIC);
    if (!p && !(p = pic_new(w, h, k))) return *hr = E_OUTOFMEMORY, NULL;
    wr64(f + O_PIC, (uint64_t)(uintptr_t)p);
    wr32(f + O_D + 4, done + n);
    *row0 = done;
    return p;
}
COM_METHOD(windowscodecs, IWICBitmapFrameEncode, WritePixels) {  // (this, lines, stride, buffer size, pixels)
    uint32_t n = (uint32_t)ARG(1), stride = (uint32_t)ARG(2), row0 = 0, hr = S_OK;
    uint32_t w = rd32(ARG(0) + O_B);
    int k = (int)rd32(ARG(0) + O_D);
    uint64_t need = ((uint64_t)w * BPP[k] + 7) / 8;
    if (!ARG(4) || stride < need || (n && (uint32_t)ARG(3) < (uint64_t)stride * (n - 1) + need)) return ret_i32(c, E_INVALIDARG);
    Pic *p = rows_at(ARG(0), n, &row0, &hr);
    if (!p) return ret_i32(c, hr);
    for (uint32_t r = 0; r < n; r++) memcpy(p->px + (size_t)(row0 + r) * p->stride, (void *)(uintptr_t)(ARG(4) + (uint64_t)r * stride), need);
    ret_i32(c, S_OK);
}
// WriteSource(this, source, WICRect * or NULL): one of our bitmap sources, already in the frame's format (DirectXTex
// puts a converter in front when it isn't).
COM_METHOD(windowscodecs, IWICBitmapFrameEncode, WriteSource) {
    Pic *s = ARG(1) ? pic_of(ARG(1)) : NULL;
    uint32_t row0 = 0, hr = S_OK;
    if (!s) return fprintf(stderr, "[wic] WriteSource: a source that isn't ours: not done\n"), ret_i32(c, WINCODEC_ERR_UNSUPPORTEDOPERATION);
    int k = (int)rd32(ARG(0) + O_D);
    if (s->fmt != k) {  // WIC converts here; DirectXTex never asks it to
        fprintf(stderr, "[wic] WriteSource: format %d into a format %d frame: not done\n", s->fmt, k);
        return ret_i32(c, WINCODEC_ERR_UNSUPPORTEDOPERATION);
    }
    uint32_t x = 0, y = 0, w = s->w, h = s->h;
    if (ARG(2)) x = rd32(ARG(2)), y = rd32(ARG(2) + 4), w = rd32(ARG(2) + 8), h = rd32(ARG(2) + 12);
    if (x > s->w || y > s->h || w > s->w - x || h > s->h - y || w != rd32(ARG(0) + O_B) || (uint64_t)x * BPP[k] % 8) return ret_i32(c, E_INVALIDARG);
    Pic *p = rows_at(ARG(0), h, &row0, &hr);
    if (!p) return ret_i32(c, hr);
    for (uint32_t r = 0; r < h; r++)
        memcpy(p->px + (size_t)(row0 + r) * p->stride, s->px + (size_t)(y + r) * s->stride + (uint64_t)x * BPP[k] / 8, p->stride);
    ret_i32(c, S_OK);
}
// CreateBitmapFromMemory(this, w, h, GUID *format, stride, buffer size, pixels, IWICBitmap **): a copy.
COM_METHOD(windowscodecs, IWICImagingFactory, CreateBitmapFromMemory) {
    uint32_t w = (uint32_t)ARG(1), h = (uint32_t)ARG(2), stride = (uint32_t)ARG(4), size = (uint32_t)ARG(5);
    int k = ARG(3) ? guid_fmt(ARG(3)) : F_NONE;
    if (!ARG(7)) return ret_i32(c, E_INVALIDARG);
    wr64(ARG(7), 0);
    uint64_t need = ((uint64_t)w * BPP[k] + 7) / 8;
    if (k == F_NONE || !w || !h || !ARG(6) || stride < need || size < (uint64_t)stride * (h - 1) + need) {
        fprintf(stderr, "[wic] CreateBitmapFromMemory: %ux%u format %d: not done\n", w, h, k);
        return ret_i32(c, E_INVALIDARG);
    }
    Pic *p = pic_new(w, h, k);
    if (!p) return ret_i32(c, E_OUTOFMEMORY);
    for (uint32_t r = 0; r < h; r++) memcpy(p->px + (size_t)r * p->stride, (void *)(uintptr_t)(ARG(6) + (uint64_t)r * stride), need);
    pthread_once(&ENC_ONCE, enc_vts);
    G b = obj(BITMAP_VT, K_BITMAP);
    wr64(b + O_PIC, (uint64_t)(uintptr_t)p);
    wr64(ARG(7), b);
    ret_i32(c, S_OK);
}
COM_METHOD(windowscodecs, IWICBitmap, GetSize) { get_size(c, sp); }
COM_METHOD(windowscodecs, IWICBitmap, GetPixelFormat) { get_format(c, sp); }
COM_METHOD(windowscodecs, IWICBitmap, GetResolution) { get_resolution(c, sp); }
COM_METHOD(windowscodecs, IWICBitmap, CopyPixels) { copy_pixels(c, sp); }
COM_METHOD(windowscodecs, IWICBitmap, CopyPalette) { no_palette(c, sp); }
static const CFStringRef UTI[3] = {CFSTR("public.png"), CFSTR("public.jpeg"), CFSTR("com.microsoft.bmp")};
COM_METHOD(windowscodecs, IWICBitmapFrameEncode, Commit) {
    G f = ARG(0), e = rd64(f + O_A), bag = rd64(f + O_C);
    Pic *p = (Pic *)(uintptr_t)rd64(f + O_PIC);
    G s = rd64(e + O_A);
    int kind = (int)rd32(e + O_PIC) % 3;
    if (!p || rd32(f + O_D + 4) != p->h || !s) return ret_i32(c, WINCODEC_ERR_WRONGSTATE);
    int alpha = kind != 1 && (p->fmt == F_BGRA32 || p->fmt == F_RGBA32 || p->fmt == F_RGBA64);
    uint8_t *rgba = malloc((size_t)p->w * p->h * 4);
    for (uint32_t y = 0; rgba && y < p->h; y++)
        for (uint32_t x = 0; x < p->w; x++) {
            uint16_t v[4];
            px16(p, x, y, v);
            for (int k = 0; k < 4; k++) rgba[((size_t)y * p->w + x) * 4 + k] = (uint8_t)(v[k] >> 8);
        }
    CFMutableDataRef out = CFDataCreateMutable(NULL, 0);
    CFDataRef in = rgba ? CFDataCreateWithBytesNoCopy(NULL, rgba, (CFIndex)p->w * p->h * 4, kCFAllocatorNull) : NULL;
    CGDataProviderRef dp = in ? CGDataProviderCreateWithCFData(in) : NULL;
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGImageRef im = dp ? CGImageCreate(p->w, p->h, 8, 32, (size_t)p->w * 4, cs, kCGBitmapByteOrderDefault | (alpha ? kCGImageAlphaLast : kCGImageAlphaNoneSkipLast),
                                       dp, NULL, false, kCGRenderingIntentDefault) : NULL;
    CGImageDestinationRef dst = im ? CGImageDestinationCreateWithData(out, UTI[kind], 1, NULL) : NULL;
    int ok = 0;
    if (dst) {
        float q = 0.9f;
        if (bag) memcpy(&q, (void *)(uintptr_t)(bag + O_PIC), 4);
        CFNumberRef qn = CFNumberCreate(NULL, kCFNumberFloatType, &q);
        const void *key = kCGImageDestinationLossyCompressionQuality, *val = qn;
        CFDictionaryRef opt = CFDictionaryCreate(NULL, &key, &val, kind == 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CGImageDestinationAddImage(dst, im, opt);
        ok = CGImageDestinationFinalize(dst) && mem_write(s, CFDataGetBytePtr(out), (uint64_t)CFDataGetLength(out));
        CFRelease(opt), CFRelease(qn), CFRelease(dst);
    }
    if (!ok) fprintf(stderr, "[wic] IWICBitmapFrameEncode::Commit: encoding %ux%u failed\n", p->w, p->h);
    if (im) CGImageRelease(im);
    if (dp) CGDataProviderRelease(dp);
    if (in) CFRelease(in);
    CGColorSpaceRelease(cs), CFRelease(out), free(rgba);
    pic_free(p), wr64(f + O_PIC, 0);  // the pixels are no longer needed
    ret_i32(c, ok ? S_OK : E_FAIL);
}
