// DirectWrite (DWrite.dll!DWriteCreateFactory), for what AS64 uses it for: drawing the glyphs of its TrueType fonts
// (as64/core/resource/interface/font/*.ttf) into scaled font pages when the interface is scaled
// (AS64 source: gem/text/eTextFont.cpp: OpenFontFile, OpenFontFace, GetScaledMetrics/Kerning, DrawScaledGlyphs).
//   - What the game measures text with is read from the font's own tables as DirectWrite does: units per em (head),
//     glyph indices (cmap 4/12), advances and side bearings (hmtx, glyf bounds), kerning pairs (kern format 0),
//     any table (TryGetFontTable). Same numbers as Windows.
//   - The pixels (IDWriteGlyphRunAnalysis) are drawn by CoreGraphics, antialiased at three samples a pixel across for
//     DWRITE_TEXTURE_CLEARTYPE_3x1, without hinting. shortcut: not Windows' rasterizer (no vertical hinting, no
//     ClearType filter; bold simulation is a stroke of em/48 and leaves the advances alone) and GetAlphaBlendParams'
//     enhanced contrast is Windows' default 0.5, not the user's ClearType setting: text looks close, not the same
//     pixels (TODO 20). Text is drawn only; nothing of it reaches the game's simulation.
// Self-test: runtime/dwrite_test.c.
#include <CoreGraphics/CoreGraphics.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "com.h"

#define N(a) (int)(sizeof(a) / sizeof *(a))
typedef uint64_t G;

static const char *const FACTORY_M[] = {"QueryInterface", "AddRef", "Release", "GetSystemFontCollection",
    "CreateCustomFontCollection", "RegisterFontCollectionLoader", "UnregisterFontCollectionLoader", "CreateFontFileReference",
    "CreateCustomFontFileReference", "CreateFontFace", "CreateRenderingParams", "CreateMonitorRenderingParams",
    "CreateCustomRenderingParams", "RegisterFontFileLoader", "UnregisterFontFileLoader", "CreateTextFormat",
    "CreateTypography", "GetGdiInterop", "CreateTextLayout", "CreateGdiCompatibleTextLayout", "CreateEllipsisTrimmingSign",
    "CreateTextAnalyzer", "CreateNumberSubstitution", "CreateGlyphRunAnalysis"};
static const char *const FILE_M[] = {"QueryInterface", "AddRef", "Release", "GetReferenceKey", "GetLoader", "Analyze"};
// IDWriteFontFace then IDWriteFontFace1's methods: AS64 asks every face for IDWriteFontFace1
static const char *const FACE_M[] = {"QueryInterface", "AddRef", "Release", "GetType", "GetFiles", "GetIndex",
    "GetSimulations", "IsSymbolFont", "GetMetrics", "GetGlyphCount", "GetDesignGlyphMetrics", "GetGlyphIndices",
    "TryGetFontTable", "ReleaseFontTable", "GetGlyphRunOutline", "GetRecommendedRenderingMode", "GetGdiCompatibleMetrics",
    "GetGdiCompatibleGlyphMetrics", "GetMetrics1", "GetGdiCompatibleMetrics1", "GetCaretMetrics", "GetUnicodeRanges",
    "IsMonospacedFont", "GetDesignGlyphAdvances", "GetGdiCompatibleGlyphAdvances", "GetKerningPairAdjustments",
    "HasKerningPairs", "GetRecommendedRenderingMode1", "GetVerticalGlyphVariants", "HasVerticalGlyphVariants"};
static const char *const ANALYSIS_M[] = {"QueryInterface", "AddRef", "Release", "GetAlphaTextureBounds",
    "CreateAlphaTexture", "GetAlphaBlendParams"};
static const char *const PARAMS_M[] = {"QueryInterface", "AddRef", "Release", "GetGamma", "GetEnhancedContrast",
    "GetClearTypeLevel", "GetPixelGeometry", "GetRenderingMode"};
static G FACTORY_VT, FILE_VT, FACE_VT, ANALYSIS_VT, PARAMS_VT;
static pthread_mutex_t LOCK = PTHREAD_MUTEX_INITIALIZER;  // the game draws glyphs from its main and render threads

// ---- font data ----
typedef struct {
    uint8_t *data;
    uint32_t len;
    CGFontRef cg;
} Font;
static uint32_t be16(const uint8_t *p) { return (uint32_t)p[0] << 8 | p[1]; }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static int16_t s16(const uint8_t *p) { return (int16_t)be16(p); }
// The table `tag` of a single-face sfnt, or NULL.
static const uint8_t *table(const Font *f, uint32_t tag, uint32_t *len) {
    if (f->len < 12) return NULL;
    uint32_t n = be16(f->data + 4);
    for (uint32_t i = 0; i < n && 12 + 16 * i + 16 <= f->len; i++) {
        const uint8_t *e = f->data + 12 + 16 * i;
        uint32_t off = be32(e + 8), l = be32(e + 12);
        if (be32(e) == tag && off <= f->len && l <= f->len - off) { *len = l; return f->data + off; }
    }
    return NULL;
}
#define TAG(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

// cmap: the glyph of a code point (format 12 from a 3/10 table, else format 4 from 3/1 or 0/x), 0 if none
static uint32_t cmap_glyph(const Font *f, uint32_t cp) {
    uint32_t len;
    const uint8_t *t = table(f, TAG('c', 'm', 'a', 'p'), &len);
    if (!t || len < 4) return 0;
    const uint8_t *f4 = NULL, *f12 = NULL;
    for (uint32_t i = 0, n = be16(t + 2); i < n && 4 + 8 * i + 8 <= len; i++) {
        const uint8_t *e = t + 4 + 8 * i;
        uint32_t pid = be16(e), eid = be16(e + 2), off = be32(e + 4);
        if (off + 4 > len) continue;
        const uint8_t *s = t + off;
        if (be16(s) == 12 && ((pid == 3 && eid == 10) || pid == 0)) f12 = s;
        if (be16(s) == 4 && ((pid == 3 && (eid == 1 || eid == 0)) || pid == 0) && !f4) f4 = s;
    }
    if (f12) {
        for (uint32_t i = 0, n = be32(f12 + 12); i < n; i++) {
            const uint8_t *g = f12 + 16 + 12 * i;
            if (g + 12 > t + len) break;
            if (cp >= be32(g) && cp <= be32(g + 4)) return be32(g + 8) + (cp - be32(g));
        }
        return 0;
    }
    if (!f4 || cp > 0xffff) return 0;
    uint32_t segs = be16(f4 + 6) / 2;
    const uint8_t *ends = f4 + 14, *starts = ends + 2 * segs + 2, *deltas = starts + 2 * segs, *ranges = deltas + 2 * segs;
    if (ranges + 2 * segs > t + len) return 0;
    for (uint32_t i = 0; i < segs; i++) {
        if (cp > be16(ends + 2 * i)) continue;
        if (cp < be16(starts + 2 * i)) return 0;
        uint32_t ro = be16(ranges + 2 * i), g;
        if (!ro) g = cp + be16(deltas + 2 * i);
        else {
            const uint8_t *p = ranges + 2 * i + ro + 2 * (cp - be16(starts + 2 * i));
            if (p + 2 > t + len) return 0;
            g = be16(p);
            if (g) g += be16(deltas + 2 * i);
        }
        return g & 0xffff;
    }
    return 0;
}
static uint32_t units_per_em(const Font *f) {
    uint32_t len;
    const uint8_t *h = table(f, TAG('h', 'e', 'a', 'd'), &len);
    return h && len >= 20 ? be16(h + 18) : 2048;
}
static uint32_t glyph_count(const Font *f) {
    uint32_t len;
    const uint8_t *m = table(f, TAG('m', 'a', 'x', 'p'), &len);
    return m && len >= 6 ? be16(m + 4) : 0;
}
// hmtx: advance and left side bearing of glyph g
static void hmetrics(const Font *f, uint32_t g, uint32_t *adv, int32_t *lsb) {
    uint32_t hl, ml;
    const uint8_t *hh = table(f, TAG('h', 'h', 'e', 'a'), &hl), *mx = table(f, TAG('h', 'm', 't', 'x'), &ml);
    *adv = 0, *lsb = 0;
    if (!hh || hl < 36 || !mx) return;
    uint32_t nh = be16(hh + 34);
    if (!nh) return;
    if (g < nh) { if (4 * g + 4 <= ml) *adv = be16(mx + 4 * g), *lsb = s16(mx + 4 * g + 2); return; }
    if (4 * nh <= ml) *adv = be16(mx + 4 * (nh - 1));
    uint32_t o = 4 * nh + 2 * (g - nh);
    if (o + 2 <= ml) *lsb = s16(mx + o);
}
// Ascent/descent/line gap as DirectWrite takes them: OS/2 typo metrics when USE_TYPO_METRICS (fsSelection bit 7),
// else the Windows ascent/descent with hhea's extra line gap.
static void vmetrics(const Font *f, int32_t *asc, int32_t *desc, int32_t *gap) {
    uint32_t ol, hl;
    const uint8_t *os = table(f, TAG('O', 'S', '/', '2'), &ol), *hh = table(f, TAG('h', 'h', 'e', 'a'), &hl);
    *asc = *desc = *gap = 0;
    if (os && ol >= 78 && (be16(os + 62) & 0x80)) { *asc = s16(os + 68), *desc = -s16(os + 70), *gap = s16(os + 72); return; }
    if (os && ol >= 78) *asc = be16(os + 74), *desc = be16(os + 76);
    if (hh && hl >= 10) {
        int32_t h = s16(hh + 4) - s16(hh + 6) + s16(hh + 8) - (*asc + *desc);
        *gap = h > 0 ? h : 0;
        if (!os) *asc = s16(hh + 4), *desc = -s16(hh + 6);
    }
}
// kern version 0, horizontal format-0 subtables: the summed value of the pair (l, r)
static int32_t kern_pair(const Font *f, uint32_t l, uint32_t r, int *has) {
    uint32_t len;
    const uint8_t *k = table(f, TAG('k', 'e', 'r', 'n'), &len);
    int32_t v = 0;
    *has = 0;
    if (!k || len < 4 || be16(k)) return 0;
    const uint8_t *s = k + 4, *end = k + len;
    for (uint32_t i = 0, n = be16(k + 2); i < n && s + 6 <= end; i++) {
        uint32_t sl = be16(s + 2), cov = be16(s + 4);
        if ((cov >> 8) == 0 && (cov & 0x7) == 1) {  // format 0, horizontal, not minimum, not cross-stream
            uint32_t np = be16(s + 6);
            *has |= np != 0;
            uint32_t key = l << 16 | r, lo = 0, hi = np;
            while (lo < hi) {  // the pairs are sorted by (left, right)
                uint32_t m = (lo + hi) / 2;
                const uint8_t *p = s + 14 + 6 * m;
                if (p + 6 > end) break;
                uint32_t pk = be32(p);
                if (pk == key) { v += s16(p + 4); break; }
                if (pk < key) lo = m + 1; else hi = m;
            }
        }
        if (sl < 6) break;
        s += sl;
    }
    return v;
}

// ---- objects ----
// factory { vt, ref, loader @16 }; file { vt, ref, Font * @16, key @24, key size @32, loader @40 };
// face { vt, ref, file @16, Font * @24, simulations @32 (u32), face type @36 }; params { vt, ref }
// analysis { vt, ref, Alpha * @16 }
enum { F_LOADER = 16, FL_FONT = 16, FL_KEY = 24, FL_KEYLEN = 32, FL_LOADER = 40, FC_FILE = 16, FC_FONT = 24, FC_SIM = 32,
       FC_TYPE = 36, AN_ALPHA = 16 };

HOST_IN(dwrite, "dwrite.dll", DWriteCreateFactory, "DWriteCreateFactory") {  // (type, riid, IUnknown **)
    if (!ARG(2)) return ret_i32(c, E_INVALIDARG);
    pthread_mutex_lock(&LOCK);
    if (!FACTORY_VT) FACTORY_VT = com_vtable("dwrite.dll", "IDWriteFactory", FACTORY_M, N(FACTORY_M));
    pthread_mutex_unlock(&LOCK);
    wr64(ARG(2), com_new(FACTORY_VT, 24));  // shortcut: shared and isolated factories are the same (no system fonts)
    ret_i32(c, S_OK);
}
COM_METHOD(dwrite, IDWriteFactory, RegisterFontFileLoader) {
    if (!ARG(1)) return ret_i32(c, E_INVALIDARG);
    wr64(ARG(0) + F_LOADER, ARG(1));
    ret_i32(c, S_OK);
}
COM_METHOD(dwrite, IDWriteFactory, UnregisterFontFileLoader) {
    if (rd64(ARG(0) + F_LOADER) != ARG(1)) return ret_i32(c, E_INVALIDARG);
    wr64(ARG(0) + F_LOADER, 0);
    ret_i32(c, S_OK);
}
// (this, key, key size, loader, IDWriteFontFile **): the key is copied; the bytes are read through the loader once
COM_METHOD(dwrite, IDWriteFactory, CreateCustomFontFileReference) {
    if (!ARG(1) || !ARG(3) || !ARG(4) || ARG(3) != rd64(ARG(0) + F_LOADER)) return ret_i32(c, E_INVALIDARG);
    pthread_mutex_lock(&LOCK);
    if (!FILE_VT) FILE_VT = com_vtable("dwrite.dll", "IDWriteFontFile", FILE_M, N(FILE_M));
    pthread_mutex_unlock(&LOCK);
    uint32_t n = (uint32_t)ARG(2);
    void *key = malloc(n ? n : 1);
    memcpy(key, ARG_PTR(1), n);
    G f = com_new(FILE_VT, 48);
    wr64(f + FL_KEY, (uint64_t)(uintptr_t)key), wr64(f + FL_KEYLEN, n), wr64(f + FL_LOADER, ARG(3));
    uint64_t l[1] = {ARG(3)};
    call_guest(c, rd64(rd64(ARG(3)) + 8), 1, l);  // the loader is the game's object: its own AddRef, not com_addref
    wr64(ARG(4), f);
    ret_i32(c, S_OK);
}
// The file's bytes: IDWriteFontFileLoader::CreateStreamFromKey (3), then the stream's GetFileSize (5),
// ReadFileFragment (3) and ReleaseFileFragment (4), Release (2). NULL if the loader fails.
static Font *file_font(CPU *c, G f) {
    Font *ft = (Font *)(uintptr_t)rd64(f + FL_FONT);
    if (ft) return ft;
    G loader = rd64(f + FL_LOADER), stream = 0, size = 0, start = 0, ctx = 0;
    uint64_t a[4] = {loader, rd64(f + FL_KEY), rd64(f + FL_KEYLEN), (uint64_t)(uintptr_t)&stream};
    if ((int32_t)call_guest(c, rd64(rd64(loader) + 8 * 3), 4, a) < 0 || !stream) return NULL;
    uint64_t b[2] = {stream, (uint64_t)(uintptr_t)&size};
    if ((int32_t)call_guest(c, rd64(rd64(stream) + 8 * 5), 2, b) < 0 || !size || size >= 1u << 30) return NULL;
    uint64_t d[5] = {stream, (uint64_t)(uintptr_t)&start, 0, size, (uint64_t)(uintptr_t)&ctx};
    if ((int32_t)call_guest(c, rd64(rd64(stream) + 8 * 3), 5, d) < 0 || !start) return NULL;
    ft = calloc(1, sizeof *ft);
    ft->len = (uint32_t)size, ft->data = malloc(size);
    memcpy(ft->data, (void *)(uintptr_t)start, size);
    uint64_t e[2] = {stream, ctx};
    call_guest(c, rd64(rd64(stream) + 8 * 4), 2, e);
    call_guest(c, rd64(rd64(stream) + 8 * 2), 1, e);
    CGDataProviderRef p = CGDataProviderCreateWithData(NULL, ft->data, ft->len, NULL);
    ft->cg = CGFontCreateWithDataProvider(p);
    CGDataProviderRelease(p);
    wr64(f + FL_FONT, (uint64_t)(uintptr_t)ft);
    return ft;
}
// (this, BOOL *supported, file type *, face type *, UINT32 *faces): TrueType (00010000 / 'true') and CFF ('OTTO')
COM_METHOD(dwrite, IDWriteFontFile, Analyze) {
    pthread_mutex_lock(&LOCK);
    Font *f = file_font(c, ARG(0));
    pthread_mutex_unlock(&LOCK);
    uint32_t v = f && f->len >= 4 ? be32(f->data) : 0;
    int tt = v == 0x00010000 || v == TAG('t', 'r', 'u', 'e'), cff = v == TAG('O', 'T', 'T', 'O');
    int ok = (tt || cff) && f->cg;
    if (ARG(1)) wr32(ARG(1), ok);
    if (ARG(2)) wr32(ARG(2), !ok ? 0 : tt ? 2 : 1);  // DWRITE_FONT_FILE_TYPE: UNKNOWN 0, CFF 1, TRUETYPE 2
    if (ARG(3)) wr32(ARG(3), !ok ? 6 : tt ? 1 : 0);  // DWRITE_FONT_FACE_TYPE: CFF 0, TRUETYPE 1, UNKNOWN 6
    wr32(ARG(4), ok);
    ret_i32(c, S_OK);  // an unreadable file is "not supported", not a failure (DirectWrite does the same)
}
// (this, face type, file count, IDWriteFontFile *const *files, face index, simulations, IDWriteFontFace **)
COM_METHOD(dwrite, IDWriteFactory, CreateFontFace) {
    if ((uint32_t)ARG(2) != 1 || !ARG(3) || !ARG(6)) return ret_i32(c, E_INVALIDARG);
    if ((uint32_t)ARG(4)) return ret_i32(c, E_INVALIDARG);  // collections: one face only
    G file = rd64(ARG(3));
    pthread_mutex_lock(&LOCK);
    Font *f = file ? file_font(c, file) : NULL;
    if (!FACE_VT) FACE_VT = com_vtable("dwrite.dll", "IDWriteFontFace", FACE_M, N(FACE_M));
    pthread_mutex_unlock(&LOCK);
    if (!f || !f->cg) return wr64(ARG(6), 0), ret_i32(c, 0x88985002u);  // DWRITE_E_FILEFORMAT
    G o = com_new(FACE_VT, 40);
    wr64(o + FC_FILE, file), wr64(o + FC_FONT, (uint64_t)(uintptr_t)f);
    wr32(o + FC_SIM, (uint32_t)ARG(5) & 3), wr32(o + FC_TYPE, (uint32_t)ARG(1));
    com_addref(file);
    wr64(ARG(6), o);
    ret_i32(c, S_OK);
}
static Font *face_font(G face) { return (Font *)(uintptr_t)rd64(face + FC_FONT); }
COM_METHOD(dwrite, IDWriteFontFace, GetType) { ret_i32(c, rd32(ARG(0) + FC_TYPE)); }
COM_METHOD(dwrite, IDWriteFontFace, GetIndex) { ret_i32(c, 0); }
COM_METHOD(dwrite, IDWriteFontFace, GetSimulations) { ret_i32(c, rd32(ARG(0) + FC_SIM)); }
COM_METHOD(dwrite, IDWriteFontFace, GetGlyphCount) { ret_i32(c, glyph_count(face_font(ARG(0)))); }
COM_METHOD(dwrite, IDWriteFontFace, GetFiles) {  // (this, UINT32 *count, IDWriteFontFile **files)
    if (!ARG(1)) return ret_i32(c, E_INVALIDARG);
    if (ARG(2) && rd32(ARG(1)) >= 1) wr64(ARG(2), rd64(ARG(0) + FC_FILE)), com_addref(rd64(ARG(0) + FC_FILE));
    wr32(ARG(1), 1);
    ret_i32(c, S_OK);
}
// DWRITE_FONT_METRICS: designUnitsPerEm, ascent, descent (u16), lineGap (i16), capHeight, xHeight (u16),
// underlinePosition (i16), underlineThickness (u16), strikethroughPosition (i16), strikethroughThickness (u16)
static void font_metrics(const Font *f, uint64_t m) {
    int32_t asc, desc, gap;
    vmetrics(f, &asc, &desc, &gap);
    uint32_t ol, pl;
    const uint8_t *os = table(f, TAG('O', 'S', '/', '2'), &ol), *post = table(f, TAG('p', 'o', 's', 't'), &pl);
    uint16_t v[10] = {(uint16_t)units_per_em(f), (uint16_t)asc, (uint16_t)desc, (uint16_t)gap};
    if (os && ol >= 90 && be16(os) >= 2) v[4] = (uint16_t)be16(os + 88), v[5] = (uint16_t)be16(os + 86);
    if (post && pl >= 12) v[6] = (uint16_t)be16(post + 8), v[7] = (uint16_t)be16(post + 10);
    if (os && ol >= 30) v[8] = (uint16_t)be16(os + 28), v[9] = (uint16_t)be16(os + 26);
    memcpy((void *)(uintptr_t)m, v, sizeof v);
}
COM_METHOD(dwrite, IDWriteFontFace, GetMetrics) { font_metrics(face_font(ARG(0)), ARG(1)); }  // void
// (this, const UINT32 *code points, count, UINT16 *glyphs)
COM_METHOD(dwrite, IDWriteFontFace, GetGlyphIndices) {
    if ((uint32_t)ARG(2) && (!ARG(1) || !ARG(3))) return ret_i32(c, E_INVALIDARG);
    for (uint32_t i = 0; i < (uint32_t)ARG(2); i++) wr16(ARG(3) + 2 * i, (uint16_t)cmap_glyph(face_font(ARG(0)), rd32(ARG(1) + 4 * i)));
    ret_i32(c, S_OK);
}
// glyph bounds in design units (glyf via CoreGraphics; an empty glyph has none)
static CGRect glyph_box(const Font *f, uint32_t g) {
    CGGlyph cg = (CGGlyph)g;
    CGRect r = CGRectZero;
    if (!CGFontGetGlyphBBoxes(f->cg, &cg, 1, &r)) r = CGRectZero;
    return r;
}
// (this, const UINT16 *glyphs, count, DWRITE_GLYPH_METRICS *, BOOL sideways): leftSideBearing, advanceWidth,
// rightSideBearing, topSideBearing, advanceHeight, bottomSideBearing, verticalOriginY (7 x 32 bits). The vertical
// fields are DirectWrite's for a font without vmtx: advance height ascent + descent, origin at the ascent.
// shortcut: sideways (vertical) metrics and a bold simulation's wider advances aren't given (the game asks neither)
COM_METHOD(dwrite, IDWriteFontFace, GetDesignGlyphMetrics) {
    const Font *f = face_font(ARG(0));
    if ((uint32_t)ARG(2) && (!ARG(1) || !ARG(3))) return ret_i32(c, E_INVALIDARG);
    if ((uint32_t)ARG(4)) { fprintf(stderr, "[dwrite] GetDesignGlyphMetrics: sideways metrics not done\n"); return ret_i32(c, E_INVALIDARG); }
    int32_t asc, desc, gap;
    vmetrics(f, &asc, &desc, &gap);
    for (uint32_t i = 0; i < (uint32_t)ARG(2); i++) {
        uint32_t g = rd16(ARG(1) + 2 * i), adv;
        int32_t lsb;
        hmetrics(f, g, &adv, &lsb);
        CGRect b = glyph_box(f, g);
        int32_t w = (int32_t)b.size.width, top = (int32_t)(b.origin.y + b.size.height), bot = (int32_t)b.origin.y;
        int32_t m[7] = {lsb, (int32_t)adv, (int32_t)adv - lsb - w, asc - top, asc + desc, bot + desc, asc};
        if (b.size.width <= 0 && b.size.height <= 0) m[2] = (int32_t)adv - lsb, m[3] = asc, m[5] = desc;  // no outline
        memcpy((void *)(uintptr_t)(ARG(3) + 28 * (uint64_t)i), m, 28);
    }
    ret_i32(c, S_OK);
}
COM_METHOD(dwrite, IDWriteFontFace, GetDesignGlyphAdvances) {  // (this, count, const UINT16 *, INT32 *, BOOL sideways)
    if ((uint32_t)ARG(4)) return ret_i32(c, E_INVALIDARG);  // BOOL sideways: 32 bits
    for (uint32_t i = 0; i < (uint32_t)ARG(1); i++) {
        uint32_t adv;
        int32_t lsb;
        hmetrics(face_font(ARG(0)), rd16(ARG(2) + 2 * i), &adv, &lsb);
        wr32(ARG(3) + 4 * i, adv);
    }
    ret_i32(c, S_OK);
}
// (this, UINT32 tag (little-endian bytes: 'O','S','/','2' -> 0x322f534f), const void **data, UINT32 *size,
// void **context, BOOL *exists): a pointer into the file's bytes, which live as long as the process
COM_METHOD(dwrite, IDWriteFontFace, TryGetFontTable) {
    uint32_t t = (uint32_t)ARG(1), len = 0;
    const uint8_t *p = table(face_font(ARG(0)), __builtin_bswap32(t), &len);
    wr64(ARG(2), (uint64_t)(uintptr_t)p), wr32(ARG(3), p ? len : 0), wr64(ARG(4), 0), wr32(ARG(5), p != NULL);
    ret_i32(c, S_OK);
}
COM_METHOD(dwrite, IDWriteFontFace, ReleaseFontTable) {}
COM_METHOD(dwrite, IDWriteFontFace, IsSymbolFont) {
    uint32_t len;
    const uint8_t *t = table(face_font(ARG(0)), TAG('c', 'm', 'a', 'p'), &len);
    int sym = 0;
    for (uint32_t i = 0; t && len >= 4 && i < be16(t + 2) && 4 + 8 * i + 8 <= len; i++) sym |= be16(t + 4 + 8 * i) == 3 && be16(t + 6 + 8 * i) == 0;
    ret_i32(c, sym);
}
COM_METHOD(dwrite, IDWriteFontFace, HasKerningPairs) {
    int has;
    kern_pair(face_font(ARG(0)), 0, 0, &has);
    ret_i32(c, has);
}
// (this, count, const UINT16 *glyphs, INT32 *adjustments): adjustments[i] for the pair (i, i + 1), 0 for the last
COM_METHOD(dwrite, IDWriteFontFace, GetKerningPairAdjustments) {
    uint32_t n = (uint32_t)ARG(1);
    int has;
    for (uint32_t i = 0; i < n; i++)
        wr32(ARG(3) + 4 * i, i + 1 < n ? (uint32_t)kern_pair(face_font(ARG(0)), rd16(ARG(2) + 2 * i), rd16(ARG(2) + 2 * i + 2), &has) : 0);
    ret_i32(c, S_OK);
}

// ---- rendering params ----
COM_METHOD(dwrite, IDWriteFactory, CreateRenderingParams) {  // Windows' defaults (no ClearType tuning)
    if (!ARG(1)) return ret_i32(c, E_INVALIDARG);
    pthread_mutex_lock(&LOCK);
    if (!PARAMS_VT) PARAMS_VT = com_vtable("dwrite.dll", "IDWriteRenderingParams", PARAMS_M, N(PARAMS_M));
    pthread_mutex_unlock(&LOCK);
    wr64(ARG(1), com_new(PARAMS_VT, 16));
    ret_i32(c, S_OK);
}
enum { GAMMA = 18, CONTRAST = 5 };  // tenths: 1.8 and 0.5, DirectWrite's defaults
COM_METHOD(dwrite, IDWriteRenderingParams, GetGamma) { ret_f32(c, GAMMA / 10.0f); }
COM_METHOD(dwrite, IDWriteRenderingParams, GetEnhancedContrast) { ret_f32(c, CONTRAST / 10.0f); }
COM_METHOD(dwrite, IDWriteRenderingParams, GetClearTypeLevel) { ret_f32(c, 1.0f); }
COM_METHOD(dwrite, IDWriteRenderingParams, GetPixelGeometry) { ret_i32(c, 1); }  // RGB
COM_METHOD(dwrite, IDWriteRenderingParams, GetRenderingMode) { ret_i32(c, 0); }  // DEFAULT

// ---- glyph run analysis: the run drawn once, three samples a pixel across ----
typedef struct {
    int32_t left, top, right, bottom;  // tight bounds of nonzero pixels (RECT), empty if none
    uint8_t *sub;                       // (right - left) * 3 x (bottom - top) coverage samples
} Alpha;
// DWRITE_GLYPH_RUN (x64): fontFace @0, fontEmSize @8 (float), glyphCount @12, glyphIndices @16, glyphAdvances @24,
// glyphOffsets @32 (advanceOffset, ascenderOffset floats), isSideways @40, bidiLevel @44
static Alpha *draw_run(G run, float ppd, float ox, float oy) {
    G face = rd64(run);
    const Font *f = face_font(face);
    float em, adv, off[2];
    memcpy(&em, (void *)(uintptr_t)(run + 8), 4);
    em *= ppd;
    uint32_t n = rd32(run + 12), upem = units_per_em(f);
    Alpha *a = calloc(1, sizeof *a);
    if (!n || em <= 0) return a;
    CGGlyph *gl = malloc(n * sizeof *gl);
    CGPoint *pos = malloc(n * sizeof *pos);
    double x = 0, x0 = 1e30, y0 = 1e30, x1 = -1e30, y1 = -1e30, s = em / upem;
    for (uint32_t i = 0; i < n; i++) {
        gl[i] = (CGGlyph)rd16(rd64(run + 16) + 2 * i);
        double dx = 0, dy = 0;
        if (rd64(run + 32)) memcpy(off, (void *)(uintptr_t)(rd64(run + 32) + 8 * i), 8), dx = off[0] * ppd, dy = off[1] * ppd;
        pos[i] = CGPointMake(x + dx, dy);  // y up: ascenderOffset moves the glyph up
        CGRect b = glyph_box(f, gl[i]);
        if (b.size.width > 0 || b.size.height > 0) {
            x0 = fmin(x0, pos[i].x + b.origin.x * s), x1 = fmax(x1, pos[i].x + (b.origin.x + b.size.width) * s);
            y0 = fmin(y0, dy + b.origin.y * s), y1 = fmax(y1, dy + (b.origin.y + b.size.height) * s);
        }
        if (rd64(run + 24)) memcpy(&adv, (void *)(uintptr_t)(rd64(run + 24) + 4 * i), 4), x += adv * ppd;
        else { uint32_t av; int32_t l; hmetrics(f, gl[i], &av, &l); x += av * s; }
    }
    int bold = rd32(face + FC_SIM) & 1;
    double pad = 2 + (bold ? em / 48 : 0);
    if (x1 < x0) { free(gl), free(pos); return a; }
    // canvas in pixels: [L, R) x [T, B) with y down (DirectWrite's), the baseline at oy
    int32_t L = (int32_t)floor(ox + x0 - pad), R = (int32_t)ceil(ox + x1 + pad), T = (int32_t)floor(oy - y1 - pad), B = (int32_t)ceil(oy - y0 + pad);
    int32_t W = R - L, H = B - T;
    uint8_t *px = calloc((size_t)W * 3 * H, 1);
    CGContextRef g = CGBitmapContextCreate(px, (size_t)W * 3, (size_t)H, 8, (size_t)W * 3, NULL, (CGBitmapInfo)kCGImageAlphaOnly);
    if (g) {
        CGContextSetShouldAntialias(g, true);
        CGContextSetShouldSmoothFonts(g, false);
        CGContextSetAllowsFontSubpixelPositioning(g, true), CGContextSetShouldSubpixelPositionFonts(g, true);
        CGContextSetAllowsFontSubpixelQuantization(g, false), CGContextSetShouldSubpixelQuantizeFonts(g, false);
        CGContextScaleCTM(g, 3, 1);  // three samples a pixel across
        CGContextTranslateCTM(g, ox - L, B - oy);  // CG is y up from the bottom row: the baseline is B - oy above it
        CGContextSetFont(g, f->cg);
        CGContextSetFontSize(g, em);
        CGContextSetGrayFillColor(g, 1, 1);
        if (bold) CGContextSetTextDrawingMode(g, kCGTextFillStroke), CGContextSetGrayStrokeColor(g, 1, 1), CGContextSetLineWidth(g, em / 48);
        CGContextShowGlyphsAtPositions(g, gl, pos, n);
        CGContextRelease(g);
    }
    free(gl), free(pos);
    // tight bounds (the bitmap's first row is the top: CG bitmap contexts store rows top-down)
    int32_t l = W, r = -1, t = H, b = -1;
    for (int32_t yy = 0; yy < H; yy++)
        for (int32_t xx = 0; xx < 3 * W; xx++)
            if (px[(size_t)yy * 3 * W + xx]) l = l < xx / 3 ? l : xx / 3, r = r > xx / 3 ? r : xx / 3, t = t < yy ? t : yy, b = b > yy ? b : yy;
    if (r >= 0) {
        a->left = L + l, a->right = L + r + 1, a->top = T + t, a->bottom = T + b + 1;
        int32_t w = r + 1 - l, h = b + 1 - t;
        a->sub = malloc((size_t)w * 3 * h);
        for (int32_t yy = 0; yy < h; yy++) memcpy(a->sub + (size_t)yy * 3 * w, px + (size_t)(t + yy) * 3 * W + 3 * l, (size_t)w * 3);
    }
    free(px);
    return a;
}
// (this, const DWRITE_GLYPH_RUN *, float pixelsPerDip, const DWRITE_MATRIX *, rendering mode, measuring mode,
// float baselineOriginX, float baselineOriginY, IDWriteGlyphRunAnalysis **)
COM_METHOD(dwrite, IDWriteFactory, CreateGlyphRunAnalysis) {
    if (!ARG(1) || !ARG(8)) return ret_i32(c, E_INVALIDARG);
    if (ARG(3)) {  // a transform: none from the game
        float m[6];
        memcpy(m, ARG_PTR(3), sizeof m);
        if (m[0] != 1 || m[1] || m[2] || m[3] != 1 || m[4] || m[5]) { fprintf(stderr, "[dwrite] CreateGlyphRunAnalysis: transforms not done\n"); return ret_i32(c, E_INVALIDARG); }
    }
    if (rd32(ARG(1) + 40)) { fprintf(stderr, "[dwrite] CreateGlyphRunAnalysis: sideways runs not done\n"); return ret_i32(c, E_INVALIDARG); }
    uint32_t mode = (uint32_t)ARG(4);
    if (mode == 0 || mode == 6) return ret_i32(c, E_INVALIDARG);  // DEFAULT and OUTLINE are refused by DirectWrite too
    pthread_mutex_lock(&LOCK);
    if (!ANALYSIS_VT) ANALYSIS_VT = com_vtable("dwrite.dll", "IDWriteGlyphRunAnalysis", ANALYSIS_M, N(ANALYSIS_M));
    Alpha *a = draw_run(ARG(1), ARG_F32(2), ARG_F32(6), ARG_F32(7));
    pthread_mutex_unlock(&LOCK);
    G o = com_new(ANALYSIS_VT, 32);
    wr64(o + AN_ALPHA, (uint64_t)(uintptr_t)a);
    wr32(o + AN_ALPHA + 8, mode);
    wr64(ARG(8), o);
    ret_i32(c, S_OK);
}
// DWRITE_TEXTURE_ALIASED_1x1 0 (one byte a pixel) / CLEARTYPE_3x1 1 (three). Aliased text exists only in
// DWRITE_RENDERING_MODE_ALIASED (1), ClearType in the others; asking for the other kind gives empty bounds.
static int kind_ok(G o, uint32_t type) { return (rd32(o + AN_ALPHA + 8) == 1) == (type == 0); }
COM_METHOD(dwrite, IDWriteGlyphRunAnalysis, GetAlphaTextureBounds) {  // (this, type, RECT *)
    const Alpha *a = (const Alpha *)(uintptr_t)rd64(ARG(0) + AN_ALPHA);
    if ((uint32_t)ARG(1) > 1 || !ARG(2)) return ret_i32(c, E_INVALIDARG);
    int32_t r[4] = {0};
    if (kind_ok(ARG(0), (uint32_t)ARG(1)) && a->sub) r[0] = a->left, r[1] = a->top, r[2] = a->right, r[3] = a->bottom;
    memcpy(ARG_PTR(2), r, 16);
    ret_i32(c, S_OK);
}
// (this, type, const RECT *bounds, BYTE *buffer, UINT32 size): the bounds' pixels, zero outside the drawing
COM_METHOD(dwrite, IDWriteGlyphRunAnalysis, CreateAlphaTexture) {
    const Alpha *a = (const Alpha *)(uintptr_t)rd64(ARG(0) + AN_ALPHA);
    uint32_t type = (uint32_t)ARG(1), bpp = type ? 3 : 1;
    if (type > 1 || !ARG(2) || !ARG(3)) return ret_i32(c, E_INVALIDARG);
    int32_t b[4];
    memcpy(b, ARG_PTR(2), 16);
    int64_t w = b[2] - b[0], h = b[3] - b[1];
    if (w <= 0 || h <= 0 || (uint64_t)(w * h * bpp) > (uint32_t)ARG(4)) return ret_i32(c, 0x8007007Au);  // ERROR_INSUFFICIENT_BUFFER
    uint8_t *out = ARG_PTR(3);
    memset(out, 0, (size_t)(w * h * bpp));
    if (!kind_ok(ARG(0), type) || !a->sub) return ret_i32(c, S_OK);
    int32_t aw = a->right - a->left;
    for (int32_t y = b[1]; y < b[3]; y++) {
        if (y < a->top || y >= a->bottom) continue;
        for (int32_t x = b[0]; x < b[2]; x++) {
            if (x < a->left || x >= a->right) continue;
            const uint8_t *s = a->sub + ((size_t)(y - a->top) * aw + (x - a->left)) * 3;
            uint8_t *d = out + ((size_t)(y - b[1]) * w + (x - b[0])) * bpp;
            if (bpp == 3) d[0] = s[0], d[1] = s[1], d[2] = s[2];
            else d[0] = s[1] >= 128 ? 255 : 0;  // aliased: the pixel's centre sample, on or off
        }
    }
    ret_i32(c, S_OK);
}
// (this, IDWriteRenderingParams *, FLOAT *blendGamma, FLOAT *blendEnhancedContrast, FLOAT *blendClearTypeLevel)
COM_METHOD(dwrite, IDWriteGlyphRunAnalysis, GetAlphaBlendParams) {
    if (!ARG(1) || !ARG(2) || !ARG(3) || !ARG(4)) return ret_i32(c, E_INVALIDARG);
    float g = GAMMA / 10.0f, e = CONTRAST / 10.0f, l = 1.0f;
    memcpy(ARG_PTR(2), &g, 4), memcpy(ARG_PTR(3), &e, 4), memcpy(ARG_PTR(4), &l, 4);
    ret_i32(c, S_OK);
}
