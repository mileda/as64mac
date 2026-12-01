// Self-test for runtime/dwrite.c, as AS64's eTextFont.cpp uses DirectWrite: a custom font file loader and stream
// (host COM objects here, the game's own on Windows) over arial.ttf, the face's metrics, glyph indices, advances,
// OS/2 table and kerning against independent sources (CoreText; the kern values from a Python parse of the file:
// pairs (3, 36) -113 and (586, 15) -387), then glyph drawing (bounds, coverage, subpixel position, bold).
//   clang -O1 -w -ffp-contract=off -Iruntime runtime/rt.c runtime/proc.c runtime/hle.c runtime/kernel32*.c \
//       runtime/com.c runtime/dwrite.c runtime/dwrite_test.c -framework CoreGraphics -framework CoreText \
//       -framework CoreFoundation -liconv -licucore -framework CoreFoundation -o build/dwrite_test && build/dwrite_test
#include <CoreText/CoreText.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "host.h"
#include "proc.h"

const FnEntry FN_TABLE[] = {{0, 0}};
const int FN_COUNT = 0;

static CPU C;
static int fails;
#define CHECK(name, got, want)                                                                                         \
    do {                                                                                                               \
        int64_t g_ = (int64_t)(got), w_ = (int64_t)(want);                                                             \
        if (g_ != w_) printf("FAIL %-56s got %lld want %lld\n", name, (long long)g_, (long long)w_);                   \
        else printf("ok   %s\n", name);                                                                                \
        fails += g_ != w_;                                                                                             \
    } while (0)
#define P64(p) ((uint64_t)(uintptr_t)(p))
// method k of a COM object
static uint64_t M(uint64_t o, int k, int n, const uint64_t *a) { return call_guest(&C, rd64(rd64(o) + 8 * (uint64_t)k), n, a); }
#define CALL(o, k, ...) (uint32_t)M(o, k, sizeof((uint64_t[]){o, __VA_ARGS__}) / 8, (uint64_t[]){o, __VA_ARGS__})
static uint64_t fbits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

// the game's loader and stream: { vtable } and { vtable, data, size }
static uint8_t *FONT;
static uint64_t FONT_LEN;
HOST(test, Nop) { ret_i32(c, 1); }
HOST(test, CreateStreamFromKey) { wr64(ARG(3), rd64(ARG(1))); ret_i32(c, 0); }  // (this, key, size, **stream): key = stream
HOST(test, ReadFileFragment) {  // (this, **start, offset, size, **context)
    if (ARG(2) + ARG(3) > FONT_LEN) return ret_i32(c, 0x80004005u);
    wr64(ARG(1), P64(FONT) + ARG(2)), wr64(ARG(4), 0);
    ret_i32(c, 0);
}
HOST(test, ReleaseFileFragment) {}
HOST(test, GetFileSize) { wr64(ARG(1), FONT_LEN); ret_i32(c, 0); }
static uint64_t LOADER_VT[4], STREAM_VT[7], LOADER[1], STREAM[1];

static uint64_t analysis(uint64_t factory, uint64_t face, uint16_t *glyph, float em, float x) {
    float zero = 0;
    uint8_t run[48] = {0};
    memcpy(run, &face, 8), memcpy(run + 8, &em, 4);
    uint32_t one = 1;
    memcpy(run + 12, &one, 4);
    uint64_t gi = P64(glyph), adv = P64(&zero);
    memcpy(run + 16, &gi, 8), memcpy(run + 24, &adv, 8);
    uint64_t a = 0;
    // NATURAL_SYMMETRIC 5, MEASURING_MODE_NATURAL 0, as eFontBMF::DrawScaledGlyphs
    CALL(factory, 23, P64(run), fbits(1.0f), 0, 5, 0, fbits(x), fbits(0), P64(&a));
    return a;
}
static int64_t coverage(uint64_t a, int32_t r[4], uint8_t **bits) {
    CALL(a, 3, 1, P64(r));  // CLEARTYPE_3x1
    int64_t w = r[2] - r[0], h = r[3] - r[1], sum = 0;
    if (w <= 0 || h <= 0) return 0;
    *bits = calloc((size_t)(w * h * 3), 1);
    CALL(a, 4, 1, P64(r), P64(*bits), (uint64_t)(w * h * 3));
    for (int64_t i = 0; i < w * h * 3; i++) sum += (*bits)[i];
    return sum;
}

int main(void) {
    rt_init();
    rt_thread_init(&C);
    FILE *f = fopen("game/as64/core/resource/interface/font/arial.ttf", "rb");
    if (!f) { printf("run from ~/as64mac (needs game/as64/core/resource/interface/font/arial.ttf)\n"); return 1; }
    fseek(f, 0, SEEK_END), FONT_LEN = (uint64_t)ftell(f), fseek(f, 0, SEEK_SET);
    FONT = malloc(FONT_LEN);
    fread(FONT, 1, FONT_LEN, f), fclose(f);
    LOADER_VT[0] = LOADER_VT[1] = LOADER_VT[2] = rt_thunk("test.dll", "Nop"), LOADER_VT[3] = rt_thunk("test.dll", "CreateStreamFromKey");
    for (int i = 0; i < 3; i++) STREAM_VT[i] = rt_thunk("test.dll", "Nop");
    STREAM_VT[3] = rt_thunk("test.dll", "ReadFileFragment"), STREAM_VT[4] = rt_thunk("test.dll", "ReleaseFileFragment");
    STREAM_VT[5] = rt_thunk("test.dll", "GetFileSize"), STREAM_VT[6] = rt_thunk("test.dll", "Nop");
    LOADER[0] = P64(LOADER_VT), STREAM[0] = P64(STREAM_VT);

    uint64_t factory = 0, file = 0, face = 0, face1 = 0, key = P64(STREAM);
    static const uint8_t IID_FACTORY[16] = {0x5a, 0xee, 0x59, 0xb8, 0x38, 0xd8, 0x5b, 0x4b, 0xa2, 0xe8, 0x1a, 0xdc, 0x7d, 0x93, 0xdb, 0x48};
    static const uint8_t IID_FACE1[16] = {0xb4, 0xfd, 0x1e, 0xa7, 0xdb, 0x9f, 0x38, 0x48, 0xad, 0x90, 0xcf, 0xc3, 0xbe, 0x8c, 0x3d, 0xaf};
    uint64_t a3[3] = {1 /* ISOLATED */, P64(IID_FACTORY), P64(&factory)};
    CHECK("DWriteCreateFactory", (uint32_t)call_guest(&C, rt_thunk("dwrite.dll", "DWriteCreateFactory"), 3, a3) == 0 && factory, 1);
    CHECK("RegisterFontFileLoader", CALL(factory, 13, P64(LOADER)), 0);
    CHECK("CreateCustomFontFileReference", CALL(factory, 8, P64(&key), 8, P64(LOADER), P64(&file)) == 0 && file, 1);
    uint32_t sup = 0, ftype = 0, fctype = 9, nfaces = 0;
    CALL(file, 5, P64(&sup), P64(&ftype), P64(&fctype), P64(&nfaces));
    CHECK("Analyze: supported TrueType file, TrueType face, 1 face", sup == 1 && ftype == 2 && fctype == 1 && nfaces == 1, 1);
    CHECK("CreateFontFace", CALL(factory, 9, fctype, 1, P64(&file), 0, 0, P64(&face)) == 0 && face, 1);
    CHECK("QueryInterface(IDWriteFontFace1)", CALL(face, 0, P64(IID_FACE1), P64(&face1)) == 0 && face1 == face, 1);

    CGDataProviderRef dp = CGDataProviderCreateWithData(NULL, FONT, FONT_LEN, NULL);
    CGFontRef cg = CGFontCreateWithDataProvider(dp);
    CTFontRef ct = CTFontCreateWithGraphicsFont(cg, 100, NULL, NULL);
    uint16_t m[10];
    CALL(face, 8, P64(m));
    CHECK("GetMetrics: designUnitsPerEm = CoreGraphics'", m[0], CGFontGetUnitsPerEm(cg));
    const UniChar text[] = {'A', 'V', 'a', 0xE4, 0x20AC, 0x4E2D, ' ', '0'};
    enum { NT = sizeof text / sizeof *text };
    uint32_t cps[NT];
    uint16_t mine[NT];
    CGGlyph theirs[NT];
    for (int i = 0; i < NT; i++) cps[i] = text[i];
    CALL(face, 11, P64(cps), NT, P64(mine));
    CTFontGetGlyphsForCharacters(ct, text, theirs, NT);
    int same = 1;
    for (int i = 0; i < NT; i++) same &= mine[i] == theirs[i];
    CHECK("GetGlyphIndices = CoreText's (A V a ä € 中 space 0)", same, 1);
    CHECK("  a code point the font lacks -> glyph 0", mine[5], 0);
    int32_t gm[NT][7];
    CALL(face, 10, P64(mine), NT, P64(gm), 0);
    int adv[NT];
    CGFontGetGlyphAdvances(cg, theirs, NT, adv);
    same = 1;
    for (int i = 0; i < NT; i++) same &= gm[i][1] == adv[i];
    CHECK("GetDesignGlyphMetrics advances = CoreGraphics'", same, 1);
    CGRect box;
    CGFontGetGlyphBBoxes(cg, &theirs[0], 1, &box);
    CHECK("  'A' left side bearing = its bounds' left", gm[0][0], (int32_t)box.origin.x);
    uint64_t data = 0, ctx = 1;
    uint32_t size = 0, exists = 0;
    CALL(face, 12, 0x322f534f /* 'OS/2' */, P64(&data), P64(&size), P64(&ctx), P64(&exists));
    CHECK("TryGetFontTable(OS/2): exists, usWeightClass 400", exists && size >= 78 && data && (rd8(data + 4) << 8 | rd8(data + 5)) == 400, 1);
    CALL(face, 12, 0x7a7a7a7a, P64(&data), P64(&size), P64(&ctx), P64(&exists));
    CHECK("TryGetFontTable(missing): not there", exists == 0 && data == 0, 1);
    CHECK("HasKerningPairs", CALL(face, 26), 1);
    uint16_t pair[6] = {3, 36, 586, 15, 36, 36};
    int32_t k[2];
    CALL(face, 25, 2, P64(pair), P64(k));
    CHECK("GetKerningPairAdjustments (3, 36)", k[0], -113);
    CHECK("  the last glyph's adjustment is 0", k[1], 0);
    CALL(face, 25, 2, P64(pair + 2), P64(k));
    CHECK("GetKerningPairAdjustments (586, 15)", k[0], -387);
    CALL(face, 25, 2, P64(pair + 4), P64(k));
    CHECK("GetKerningPairAdjustments (36, 36): no pair", k[0], 0);

    // drawing 'A' at 32 px: bounds about the glyph's (cap height 1466/2048 em, advance 1366/2048 em), on the baseline
    int32_t r[4], r2[4], rb[4];
    uint8_t *bits = NULL, *bits2 = NULL, *bitsb = NULL;
    uint64_t an = analysis(factory, face, &mine[0], 32, 0);
    int64_t sum = coverage(an, r, &bits);
    printf("     'A' 32 px bounds (%d, %d)-(%d, %d)\n", r[0], r[1], r[2], r[3]);
    CHECK("'A' drawn: width 21-23 px", r[2] - r[0] >= 21 && r[2] - r[0] <= 23, 1);
    CHECK("  top 23-24 px above the baseline, bottom on it", r[1] >= -24 && r[1] <= -22 && r[3] >= 0 && r[3] <= 1, 1);
    int full = 0;
    for (int64_t i = 0; i < (int64_t)(r[2] - r[0]) * (r[3] - r[1]) * 3; i++) full += bits[i] == 255;
    CHECK("  coverage has fully covered samples", full > 50, 1);
    int32_t ra[4];
    CALL(an, 3, 0, P64(ra));
    CHECK("  aliased bounds of a ClearType analysis are empty", ra[2] - ra[0], 0);
    float gm3[3], e = -1, l = -1;
    CALL(an, 5, 1, P64(gm3), P64(&e), P64(&l));
    CHECK("GetAlphaBlendParams enhanced contrast 0.5", (int)(e * 100), 50);
    int64_t sum2 = coverage(analysis(factory, face, &mine[0], 32, 0.5f), r2, &bits2);
    CHECK("half a pixel to the right: same ink (+-2%)", sum2 * 50 > sum * 49 && sum2 * 50 < sum * 51, 1);
    CHECK("  but different samples", r2[0] != r[0] || r2[2] != r[2] || memcmp(bits, bits2, (size_t)(r[2] - r[0]) * (r[3] - r[1]) * 3) != 0, 1);
    uint64_t bold = 0;
    CALL(factory, 9, fctype, 1, P64(&file), 0, 1 /* SIMULATIONS_BOLD */, P64(&bold));
    int64_t sumb = coverage(analysis(factory, bold, &mine[0], 32, 0), rb, &bitsb);
    CHECK("bold simulation: more ink than plain", sumb > sum * 11 / 10, 1);
    uint64_t space = analysis(factory, face, &mine[6], 32, 0);
    int32_t rs[4];
    CALL(space, 3, 1, P64(rs));
    CHECK("space: empty bounds", rs[2] - rs[0] == 0 && rs[3] - rs[1] == 0, 1);
    uint64_t params = 0;
    CHECK("CreateRenderingParams", CALL(factory, 10, P64(&params)) == 0 && params, 1);

    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails != 0;
}
