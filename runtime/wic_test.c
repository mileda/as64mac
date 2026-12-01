// Self-test for runtime/wic.c and ole32.c: pictures made from known pixels (PNGs written here, every filter type,
// Adam7, palettes, 16-bit; a PNG and a JPEG written by ImageIO) decoded through the COM calls DirectXTex makes
// (CoCreateInstance -> CreateStream -> InitializeFromMemory -> CreateDecoderFromStream -> GetFrame -> GetPixelFormat /
// CopyPixels, or a format converter), checked byte for byte against the native format WIC reports.
//   clang -O1 -w -ffp-contract=off -Iruntime runtime/rt.c runtime/proc.c runtime/hle.c runtime/kernel32*.c runtime/com.c \
//       runtime/wic.c runtime/ole32.c runtime/wic_test.c -framework CoreGraphics -framework ImageIO \
//       -framework CoreFoundation -lz -liconv -licucore -framework CoreFoundation -o build/wic_test && build/wic_test
#include <ImageIO/ImageIO.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "com.h"
#include "proc.h"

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
#define P64(p) ((uint64_t)(uintptr_t)(p))
#define N(...) sizeof((uint64_t[]){__VA_ARGS__}) / 8, (uint64_t[]){__VA_ARGS__}
static uint64_t call(const char *dll, const char *fn, int n, const uint64_t *a) { return call_guest(&C, rt_thunk(dll, fn), n, a); }
static uint64_t method(uint64_t obj, int slot, int n, const uint64_t *a) { return call_guest(&C, rd64(rd64(obj) + 8 * (uint64_t)slot), n, a); }
#define M(obj, slot, ...) (uint32_t) method(obj, slot, N(obj, __VA_ARGS__))

// ---- a PNG writer: rows filtered with type (y % 5), optionally Adam7 ----
static uint8_t OUT[1 << 20];
static size_t ON;
static void put32(uint32_t v) { OUT[ON++] = (uint8_t)(v >> 24), OUT[ON++] = (uint8_t)(v >> 16), OUT[ON++] = (uint8_t)(v >> 8), OUT[ON++] = (uint8_t)v; }
static void chunk(const char *t, const uint8_t *d, uint32_t n) {
    put32(n);
    memcpy(OUT + ON, t, 4), memcpy(OUT + ON + 4, d, n);
    uint32_t crc = (uint32_t)crc32(0, OUT + ON, n + 4);
    ON += 4 + n;
    put32(crc);
}
static int paeth(int a, int b, int c) {
    int p = a + b - c, pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);
    return pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
}
static unsigned getbits(const uint8_t *r, unsigned bit, unsigned n) { return (r[bit / 8] >> (8 - n - bit % 8)) & ((1u << n) - 1); }
static void setbits(uint8_t *r, unsigned bit, unsigned n, unsigned v) { r[bit / 8] |= (uint8_t)(v << (8 - n - bit % 8)); }
// raw: non-interlaced PNG rows (no filter bytes) of w x h pixels of `pbits` bits
static size_t png_write(uint32_t w, uint32_t h, int depth, int ct, int lace, const uint8_t *raw, const uint8_t *plte, int nplte,
                        const uint8_t *trns, int ntrns) {
    ON = 0;
    memcpy(OUT, "\x89PNG\r\n\x1a\n", 8), ON = 8;
    uint8_t ih[13] = {w >> 24, w >> 16, w >> 8, w, h >> 24, h >> 16, h >> 8, h, depth, ct, 0, 0, lace};
    chunk("IHDR", ih, 13);
    if (plte) chunk("PLTE", plte, 3 * nplte);
    if (trns) chunk("tRNS", trns, ntrns);
    static const int CH[7] = {1, 0, 3, 1, 2, 0, 4};
    unsigned pbits = CH[ct] * depth, bpp = pbits < 8 ? 1 : pbits / 8, rb = (w * pbits + 7) / 8;
    static const int X0[7] = {0, 4, 0, 2, 0, 1, 0}, Y0[7] = {0, 0, 4, 0, 2, 0, 1}, DX[7] = {8, 8, 4, 4, 2, 2, 1}, DY[7] = {8, 8, 8, 4, 4, 2, 2};
    static uint8_t f[1 << 20], pass[1 << 18], prev[1 << 14];
    size_t fn = 0;
    for (int p = 0; p < (lace ? 7 : 1); p++) {
        unsigned pw = lace ? (w + DX[p] - 1 - X0[p]) / DX[p] : w, ph = lace ? (h + DY[p] - 1 - Y0[p]) / DY[p] : h;
        if (!pw || !ph) continue;
        unsigned prb = (pw * pbits + 7) / 8;
        memset(prev, 0, prb);
        for (unsigned y = 0; y < ph; y++) {
            memset(pass, 0, prb);
            const uint8_t *src = raw + (lace ? Y0[p] + y * DY[p] : y) * rb;
            for (unsigned x = 0; x < pw; x++) {
                unsigned X = lace ? X0[p] + x * DX[p] : x;
                if (pbits < 8) setbits(pass, x * pbits, pbits, getbits(src, X * pbits, pbits));
                else memcpy(pass + x * bpp, src + X * bpp, bpp);
            }
            int t = (int)(y % 5);
            f[fn++] = (uint8_t)t;
            for (unsigned i = 0; i < prb; i++) {
                int a = i >= bpp ? pass[i - bpp] : 0, b = prev[i], c = i >= bpp ? prev[i - bpp] : 0;
                int pr = t == 0 ? 0 : t == 1 ? a : t == 2 ? b : t == 3 ? (a + b) >> 1 : paeth(a, b, c);
                f[fn++] = (uint8_t)(pass[i] - pr);
            }
            memcpy(prev, pass, prb);
        }
    }
    static uint8_t z[1 << 20];
    uLongf zn = sizeof z;
    compress(z, &zn, f, fn);
    chunk("IDAT", z, (uint32_t)zn / 2);  // split in two IDATs
    chunk("IDAT", z + zn / 2, (uint32_t)(zn - zn / 2));
    chunk("IEND", NULL, 0);
    return ON;
}

static uint64_t FACTORY;
// Decodes `b` through the COM calls; returns the frame (0 on failure) and its pixel format's last GUID byte / RGBA flag.
static uint64_t decode(const uint8_t *b, size_t n, uint8_t guid[16]) {
    uint64_t stream = 0, dec = 0, frame = 0;
    M(FACTORY, 14, P64(&stream));
    M(stream, 16, P64(b), n);
    if (M(FACTORY, 4, stream, 0, 0, P64(&dec))) return 0;
    M(dec, 13, 0, P64(&frame));
    M(frame, 4, P64(guid));
    M(dec, 2, 0), M(stream, 2, 0);
    return frame;
}
static uint8_t PF(uint8_t xx) { return xx; }
static const uint8_t RGBA32_LAST = 0xe9;

int main(void) {
    rt_init();
    rt_thread_init(&C);
    uint8_t clsid[16] = {0x62, 0xf2, 0xca, 0xca, 0x70, 0x93, 0x15, 0x46, 0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a};
    uint8_t bogus[16] = {1, 2, 3};
    uint64_t out = 1;
    CHECK("CoCreateInstance(unknown class) -> REGDB_E_CLASSNOTREG", (uint32_t)call("ole32.dll", "CoCreateInstance", N(P64(bogus), 0, 1, P64(clsid), P64(&out))), 0x80040154u);
    CHECK("CoCreateInstance(CLSID_WICImagingFactory1) -> S_OK", (uint32_t)call("ole32.dll", "CoCreateInstance", N(P64(clsid), 0, 1, P64(clsid), P64(&FACTORY))), 0);
    uint8_t g1[16], g2[16];
    call("ole32.dll", "CoCreateGuid", N(P64(g1))), call("ole32.dll", "CoCreateGuid", N(P64(g2)));
    CHECK("CoCreateGuid: version 4, variant 10, two differ", (g1[7] >> 4) == 4 && (g1[8] >> 6) == 2 && memcmp(g1, g2, 16), 1);

    // every colour type / depth, plain and Adam7, against the bytes WIC's native format holds
    enum { W = 13, H = 11 };
    struct { int ct, depth; uint8_t xx; unsigned obpp; const char *name; } T[] = {
        {6, 8, 0x0f, 32, "RGBA 8 -> 32bppBGRA"}, {2, 8, 0x0c, 24, "RGB 8 -> 24bppBGR"}, {0, 8, 0x08, 8, "gray 8 -> 8bppGray"},
        {0, 1, 0x05, 1, "gray 1 -> BlackWhite"}, {0, 4, 0x07, 4, "gray 4 -> 4bppGray"}, {0, 16, 0x0b, 16, "gray 16 -> 16bppGray"},
        {4, 8, 0x0f, 32, "gray+alpha 8 -> 32bppBGRA"}, {2, 16, 0x15, 48, "RGB 16 -> 48bppRGB"}, {6, 16, 0x16, 64, "RGBA 16 -> 64bppRGBA"},
        {3, 8, 0x04, 8, "palette 8 -> 8bppIndexed"}, {3, 2, 0x02, 2, "palette 2 -> 2bppIndexed"}};
    static const int CH[7] = {1, 0, 3, 1, 2, 0, 4};
    srand(7);
    for (size_t t = 0; t < sizeof T / sizeof *T; t++)
        for (int lace = 0; lace < 2; lace++) {
            unsigned ch = CH[T[t].ct], pbits = ch * T[t].depth, rb = (W * pbits + 7) / 8;
            uint8_t raw[W * 8 * H], want[W * 8 * H] = {0}, got[W * 8 * H];
            for (unsigned i = 0; i < rb * H; i++) raw[i] = (uint8_t)rand();
            if (T[t].ct == 3 && T[t].depth == 8) for (unsigned i = 0; i < rb * H; i++) raw[i] %= 5;  // palette of 5
            if (W * pbits % 8) for (unsigned y = 0; y < H; y++) raw[y * rb + rb - 1] &= (uint8_t)(0xff << (8 - W * pbits % 8));  // no padding bits
            unsigned orb = (W * T[t].obpp + 7) / 8;
            for (unsigned y = 0; y < H; y++)
                for (unsigned x = 0; x < W; x++) {
                    const uint8_t *s = raw + y * rb;
                    uint8_t *o = want + y * orb;
                    if (pbits < 8 || T[t].obpp == 8) { memcpy(o, s, rb); break; }
                    uint16_t v[4];
                    for (unsigned k = 0; k < ch; k++) v[k] = T[t].depth == 16 ? s[(x * ch + k) * 2] << 8 | s[(x * ch + k) * 2 + 1] : s[x * ch + k];
                    if (T[t].xx == 0x0b) o[2 * x] = (uint8_t)v[0], o[2 * x + 1] = (uint8_t)(v[0] >> 8);
                    else if (T[t].xx == 0x0c) o[3 * x] = (uint8_t)v[2], o[3 * x + 1] = (uint8_t)v[1], o[3 * x + 2] = (uint8_t)v[0];
                    else if (T[t].xx == 0x0f && ch == 4) o[4 * x] = (uint8_t)v[2], o[4 * x + 1] = (uint8_t)v[1], o[4 * x + 2] = (uint8_t)v[0], o[4 * x + 3] = (uint8_t)v[3];
                    else if (T[t].xx == 0x0f) o[4 * x] = o[4 * x + 1] = o[4 * x + 2] = (uint8_t)v[0], o[4 * x + 3] = (uint8_t)v[1];
                    else for (unsigned k = 0; k < 4; k++) {
                        uint16_t q = k < ch ? v[k] : 0xffff;
                        o[(T[t].obpp / 8) * x + 2 * k] = (uint8_t)q, o[(T[t].obpp / 8) * x + 2 * k + 1] = (uint8_t)(q >> 8);
                        if (k == 2 && ch == 3) break;
                    }
                }
            uint8_t plte[15] = {255, 0, 0, 0, 255, 0, 0, 0, 255, 10, 20, 30, 40, 50, 60}, trns[2] = {128, 0};
            size_t n = png_write(W, H, T[t].depth, T[t].ct, lace, raw, T[t].ct == 3 ? plte : NULL, 5, T[t].ct == 3 ? trns : NULL, 2);
            uint8_t g[16] = {0};
            uint64_t fr = decode(OUT, n, g);
            uint32_t w = 0, h = 0;
            if (fr) M(fr, 3, P64(&w), P64(&h));
            memset(got, 0xcc, sizeof got);
            uint32_t hr = fr ? M(fr, 7, 0, orb, orb * H, P64(got)) : 1;
            char name[96];
            snprintf(name, sizeof name, "PNG %s%s", T[t].name, lace ? ", Adam7" : "");
            CHECK(name, fr && !hr && w == W && h == H && g[15] == PF(T[t].xx) && !memcmp(got, want, orb * H), 1);
            if (fr && T[t].ct == 3 && T[t].depth == 8 && !lace) {
                // the converter to 32bppRGBA (DirectXTex's table for indexed): palette colours with tRNS alpha
                uint64_t fc = 0;
                uint8_t to[16];
                memcpy(to, (uint8_t[16]){0x2d, 0xad, 0xc7, 0xf5, 0x8d, 0x6a, 0xdd, 0x43, 0xa7, 0xa8, 0xa2, 0x99, 0x35, 0x26, 0x1a, 0xe9}, 16);
                uint32_t can = 0;
                M(FACTORY, 10, P64(&fc));
                M(fc, 9, P64(g), P64(to), P64(&can));
                uint32_t ini = M(fc, 8, fr, P64(to), 0, 0, 0, 0);
                uint8_t rgba[W * H * 4];
                M(fc, 7, 0, W * 4, sizeof rgba, P64(rgba));
                int ok = can && !ini;
                for (unsigned i = 0; i < W * H && ok; i++) {
                    unsigned k = raw[i / W * rb + i % W];
                    ok = rgba[4 * i] == plte[3 * k] && rgba[4 * i + 1] == plte[3 * k + 1] && rgba[4 * i + 2] == plte[3 * k + 2]
                      && rgba[4 * i + 3] == (k < 2 ? trns[k] : 255);
                }
                CHECK("  FormatConverter 8bppIndexed -> 32bppRGBA", ok, 1);
                M(fc, 2, 0);
            }
            if (fr && T[t].xx == 0x07 && !lace) {  // 4bppGray -> 8bppGray: v * 17
                uint64_t fc = 0;
                uint8_t to[16];
                memcpy(to, g, 16), to[15] = 0x08;
                M(FACTORY, 10, P64(&fc));
                M(fc, 8, fr, P64(to), 0, 0, 0, 0);
                uint8_t g8[W * H];
                M(fc, 7, 0, W, sizeof g8, P64(g8));
                int ok = 1;
                for (unsigned i = 0; i < W * H; i++) ok &= g8[i] == getbits(raw + i / W * rb, (i % W) * 4, 4) * 17;
                CHECK("  FormatConverter 4bppGray -> 8bppGray", ok, 1);
                M(fc, 2, 0);
            }
            if (fr) {
                int32_t past[4] = {0, 1, W, H};
                CHECK("  CopyPixels rect past the edge -> E_INVALIDARG", M(fr, 7, P64(past), orb, sizeof got, P64(got)), 0x80070057u);
                M(fr, 2, 0);
            }
        }

    // a PNG and a JPEG written by ImageIO from an opaque picture: 24bppBGR, the PNG exactly, the JPEG close
    uint8_t px[16 * 16 * 4];
    for (int i = 0; i < 16 * 16; i++) px[4 * i] = (uint8_t)(i * 3), px[4 * i + 1] = (uint8_t)(i * 7), px[4 * i + 2] = (uint8_t)(255 - i), px[4 * i + 3] = 255;
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef cg = CGBitmapContextCreate(px, 16, 16, 8, 64, cs, kCGImageAlphaNoneSkipLast);
    CGImageRef im = CGBitmapContextCreateImage(cg);
    CFStringRef types[2] = {CFSTR("public.png"), CFSTR("public.jpeg")};
    for (int k = 0; k < 2; k++) {
        CFMutableDataRef d = CFDataCreateMutable(NULL, 0);
        CGImageDestinationRef dst = CGImageDestinationCreateWithData(d, types[k], 1, NULL);
        float q = 1.0f;
        CFNumberRef qn = CFNumberCreate(NULL, kCFNumberFloatType, &q);
        CFDictionaryRef opt = CFDictionaryCreate(NULL, (const void **)&kCGImageDestinationLossyCompressionQuality, (const void **)&qn, 1, NULL, NULL);
        CGImageDestinationAddImage(dst, im, opt);
        CGImageDestinationFinalize(dst);
        uint8_t g[16];
        uint64_t fr = decode(CFDataGetBytePtr(d), (size_t)CFDataGetLength(d), g);
        uint8_t bgr[16 * 16 * 3];
        uint32_t hr = fr ? M(fr, 7, 0, 48, sizeof bgr, P64(bgr)) : 1;
        int worst = 0;
        for (int i = 0; i < 256 && fr; i++)
            for (int c = 0; c < 3; c++) {
                int e = abs(bgr[3 * i + c] - px[4 * i + 2 - c]);
                if (e > worst) worst = e;
            }
        if (k) printf("     JPEG worst channel error %d\n", worst);
        CHECK(k ? "ImageIO JPEG -> 24bppBGR, within 8 levels" : "ImageIO PNG -> 24bppBGR, exact",
              fr && !hr && g[15] == 0x0c && worst <= (k ? 8 : 0), 1);
        if (fr) M(fr, 2, 0);
        CFRelease(opt), CFRelease(qn), CFRelease(dst), CFRelease(d);
    }
    CGImageRelease(im), CGContextRelease(cg), CGColorSpaceRelease(cs);

    // SaveToWICMemory's calls: an R8G8B8A8 picture to PNG (32bppBGRA, exact) and to JPEG (24bppBGR through a converter)
    for (int k = 0; k < 2; k++) {
        uint8_t ctn[2][16] = {{0xf4, 0xfa, 0x7c, 0x1b, 0x3f, 0x71, 0x3c, 0x47, 0xbb, 0xcd, 0x61, 0x37, 0x42, 0x5f, 0xae, 0xaf},
                              {0xaa, 0xa5, 0xe4, 0x19, 0x62, 0x56, 0xc5, 0x4f, 0xa0, 0xc0, 0x17, 0x58, 0x02, 0x8e, 0x10, 0x57}};
        uint8_t rgba[16]; memcpy(rgba, (uint8_t[16]){0x2d, 0xad, 0xc7, 0xf5, 0x8d, 0x6a, 0xdd, 0x43, 0xa7, 0xa8, 0xa2, 0x99, 0x35, 0x26, 0x1a, 0xe9}, 16);
        uint8_t pf[16];
        memcpy(pf, rgba, 16);
        uint64_t st = 0, enc = 0, fe = 0, bag = 0, bmp = 0, fc = 0;
        call("ole32.dll", "CreateStreamOnHGlobal", N(0, 1, P64(&st)));
        uint32_t hr = M(FACTORY, 8, P64(ctn[k]), 0, P64(&enc));
        hr |= M(enc, 3, st, 2) | M(enc, 10, P64(&fe), P64(&bag));
        uint8_t prop[40] = {0}, var[24] = {4};  // PROPBAG2 { name @16 }, VARIANT { VT_R4, value @8 }
        uint64_t nm = P64(u"ImageQuality");
        float q = 1.0f;
        memcpy(prop + 16, &nm, 8), memcpy(var + 8, &q, 4);
        hr |= M(bag, 4, 1, P64(prop), P64(var)) | M(fe, 3, bag) | M(fe, 4, 16, 16) | M(fe, 6, P64(pf));
        int conv = memcmp(pf, rgba, 16) != 0;  // the codec's format differs: CreateBitmapFromMemory + converter + WriteSource
        if (conv) {
            hr |= M(FACTORY, 20, 16, 16, P64(rgba), 64, sizeof px, P64(px), P64(&bmp)) | M(FACTORY, 10, P64(&fc));
            hr |= M(fc, 8, bmp, P64(pf), 0, 0, 0, 0);
            int32_t rect[4] = {0, 0, 16, 16};
            hr |= M(fe, 11, fc, P64(rect));
        } else hr |= M(fe, 10, 16, 64, sizeof px, P64(px));
        hr |= M(fe, 12, 0) | M(enc, 11, 0);
        uint8_t statstg[80];
        M(st, 12, P64(statstg), 1);
        uint64_t size = rd64(P64(statstg) + 16);
        static uint8_t blob[1 << 16];
        uint32_t got = 0;
        M(st, 5, 0, 0, 0), M(st, 3, P64(blob), (uint32_t)size, P64(&got));
        uint8_t g[16];
        uint64_t fr = size ? decode(blob, size, g) : 0;
        uint8_t back[16 * 16 * 4];
        int bpp = k ? 3 : 4, worst = 0;
        if (fr) M(fr, 7, 0, 16 * bpp, sizeof back, P64(back));
        for (int i = 0; i < 256 && fr; i++)
            for (int ch = 0; ch < 3; ch++) {
                int e = abs(back[bpp * i + 2 - ch] - px[4 * i + ch]);
                if (e > worst) worst = e;
            }
        CHECK(k ? "SaveToWICMemory JPEG: 24bppBGR via converter, reads back within 8" : "SaveToWICMemory PNG: 32bppBGRA, reads back exact",
              !hr && conv && got == size && fr && g[15] == (k ? 0x0c : 0x0f) && worst <= (k ? 8 : 0), 1);
        if (fr) M(fr, 2, 0);
        if (fc) M(fc, 2, 0);
        if (bmp) M(bmp, 2, 0);
        M(fe, 2, 0), M(bag, 2, 0), M(enc, 2, 0), M(st, 2, 0);
    }

    uint64_t s = 0, dec = 1;
    M(FACTORY, 14, P64(&s));
    M(s, 16, P64("not a picture at all"), 20);
    CHECK("CreateDecoderFromStream(garbage) -> COMPONENTNOTFOUND", M(FACTORY, 4, s, 0, 0, P64(&dec)), 0x88982F50u);
    (void)RGBA32_LAST;
    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails != 0;
}
