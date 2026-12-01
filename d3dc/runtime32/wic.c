// Windows Imaging Component (windowscodecs) on ImageIO, as far as the game's image loader uses it: it loads
// .bmp/.png/.jpg resources from memory through IWICImagingFactory -> IWICStream::InitializeFromMemory ->
// CreateDecoderFromStream -> GetFrame -> GetSize / GetPixelFormat / CopyPixels (optionally through an
// IWICFormatConverter). Every image is decoded once, to 32bppBGRA, when its decoder is created; a method the game
// calls that is not here exits naming itself (com.h).
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "com.h"
#include "hle.h"

enum { WINCODEC_ERR_UNSUPPORTEDOPERATION = 0x88982F81u, WINCODEC_ERR_UNKNOWNIMAGEFORMAT = 0x88982F07u,
       WINCODEC_ERR_INSUFFICIENTBUFFER = 0x88982F8Cu };
// GUIDs as stored in memory. Pixel formats: 6fddc324-4e03-4bfe-b185-3d77768dc9xx, xx = 0f BGRA.
static const uint8_t PF_BGRA[16] = {0x24, 0xc3, 0xdd, 0x6f, 0x03, 0x4e, 0xfe, 0x4b, 0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x0f};
static const uint8_t PF_RGBA[16] = {0x2d, 0xad, 0xc7, 0xf5, 0x8d, 0x6a, 0xdd, 0x43, 0xa7, 0xa8, 0xa2, 0x99, 0x35, 0x26, 0x1a, 0xe9};
// Formats the encoder takes (index = frame format k): 32bppBGRA, 32bppBGR, 32bppRGBA, 24bppBGR.
static const uint8_t PF_BGR32[16] = {0x24, 0xc3, 0xdd, 0x6f, 0x03, 0x4e, 0xfe, 0x4b, 0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x0e};
static const uint8_t PF_BGR24[16] = {0x24, 0xc3, 0xdd, 0x6f, 0x03, 0x4e, 0xfe, 0x4b, 0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x0c};
static const uint8_t *const ENC_PF[4] = {PF_BGRA, PF_BGR32, PF_RGBA, PF_BGR24};
static int enc_pf(uint32_t guid) { int k = 0; while (k < 4 && memcmp(P(guid), ENC_PF[k], 16)) k++; return k < 4 ? k : -1; }
static const uint8_t CF_BMP[16] = {0x7e, 0xd8, 0xf1, 0x0a, 0xfe, 0xfc, 0x88, 0x41, 0xbd, 0xeb, 0xa7, 0x90, 0x64, 0x71, 0xcb, 0xe3};
static const uint8_t CF_PNG[16] = {0xf4, 0xfa, 0x7c, 0x1b, 0x3f, 0x71, 0x3c, 0x47, 0xbb, 0xcd, 0x61, 0x37, 0x42, 0x5f, 0xae, 0xaf};
static const uint8_t CF_JPEG[16] = {0xaa, 0xa5, 0xe4, 0x19, 0x62, 0x56, 0xc5, 0x4f, 0xa0, 0xc0, 0x17, 0x58, 0x02, 0x8e, 0x10, 0x57};

// Decoded images live on the host: slot index in the guest object at +8 (decoder, frame, converter), +12 = converter's
// red/blue swap. A slot is shared by the objects made from it and freed when the last one is released.
typedef struct { uint8_t *px; uint32_t w, h; int refs; const uint8_t *container; } Img;
enum { NIMG = 256 };
static Img IMG[NIMG];
static pthread_mutex_t IMG_M = PTHREAD_MUTEX_INITIALIZER;

static uint32_t FACTORY_VT, STREAM_VT, DECODER_VT, FRAME_VT, CONV_VT, BITMAP_VT;
static const char *const FACTORY_M[] = {"QueryInterface", "AddRef", "Release", "CreateDecoderFromFilename", "CreateDecoderFromStream",
    "CreateDecoderFromFileHandle", "CreateComponentInfo", "CreateDecoder", "CreateEncoder", "CreatePalette", "CreateFormatConverter",
    "CreateBitmapScaler", "CreateBitmapClipper", "CreateBitmapFlipRotator", "CreateStream", "CreateColorContext",
    "CreateColorTransformer", "CreateBitmap", "CreateBitmapFromSource", "CreateBitmapFromSourceRect", "CreateBitmapFromMemory",
    "CreateBitmapFromHBITMAP", "CreateBitmapFromHICON", "CreateComponentEnumerator", "CreateFastMetadataEncoderFromDecoder",
    "CreateFastMetadataEncoderFromFrameDecode", "CreateQueryWriter", "CreateQueryWriterFromReader", "CreateImageEncoder"};
static const char *const STREAM_M[] = {"QueryInterface", "AddRef", "Release", "Read", "Write", "Seek", "SetSize", "CopyTo", "Commit",
    "Revert", "LockRegion", "UnlockRegion", "Stat", "Clone", "InitializeFromIStream", "InitializeFromFilename",
    "InitializeFromMemory", "InitializeFromIStreamRegion"};
static const char *const DECODER_M[] = {"QueryInterface", "AddRef", "Release", "QueryCapability", "Initialize", "GetContainerFormat",
    "GetDecoderInfo", "CopyPalette", "GetMetadataQueryReader", "GetPreview", "GetColorContexts", "GetThumbnail", "GetFrameCount",
    "GetFrame"};
static const char *const FRAME_M[] = {"QueryInterface", "AddRef", "Release", "GetSize", "GetPixelFormat", "GetResolution", "CopyPalette",
    "CopyPixels", "GetMetadataQueryReader", "GetColorContexts", "GetThumbnail"};
static const char *const CONV_M[] = {"QueryInterface", "AddRef", "Release", "GetSize", "GetPixelFormat", "GetResolution", "CopyPalette",
    "CopyPixels", "Initialize", "CanConvert"};

// An object sharing image slot `slot` (or -1: none yet). Its Release (slot 2 of these vtables) frees the slot.
static uint32_t img_obj(uint32_t vt, int slot) {
    uint32_t o = com_new(vt, 16);
    wr32(o + 8, (uint32_t)slot);
    if (slot >= 0) { pthread_mutex_lock(&IMG_M); IMG[slot].refs++; pthread_mutex_unlock(&IMG_M); }
    return o;
}
HOST(wincodec, Release, "WIC::Release", 4) {
    uint32_t o = ARG(0), n = com_release(o);
    // com_release also returns 0 for a release past the last one: the exchange makes only one caller free the slot
    int slot = n ? -1 : (int32_t)__atomic_exchange_n((uint32_t *)P(o + 8), 0xffffffffu, __ATOMIC_ACQ_REL);
    if (slot >= 0 && slot < NIMG) {
        pthread_mutex_lock(&IMG_M);
        if (!--IMG[slot].refs) free(IMG[slot].px), IMG[slot].px = NULL;
        pthread_mutex_unlock(&IMG_M);
    }
    ret_i32(c, n);
}
static uint32_t vt(const char *iface, const char *const *m, int n, int owns) {
    uint32_t v = com_vtable("wincodec.dll", iface, m, n);
    if (owns) wr32(v + 8, rt_thunk("wincodec.dll", "WIC::Release"));
    return v;
}

// CoCreateInstance(CLSID_WICImagingFactory or ...Factory2): the factory, or 0 for another class.
uint32_t wic_create(uint32_t clsid) {
    static const uint8_t F1[16] = {0x62, 0xf2, 0xca, 0xca, 0x70, 0x93, 0x15, 0x46, 0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a};
    static const uint8_t F2[16] = {0xe8, 0x06, 0x7d, 0x31, 0x24, 0x5f, 0x3d, 0x43, 0xbd, 0xf7, 0x79, 0xce, 0x68, 0xd8, 0xab, 0xc2};
    if (memcmp(P(clsid), F1, 16) && memcmp(P(clsid), F2, 16)) return 0;
    pthread_mutex_lock(&IMG_M);
    if (!FACTORY_VT) {
        STREAM_VT = vt("IWICStream", STREAM_M, 18, 0);
        DECODER_VT = vt("IWICBitmapDecoder", DECODER_M, 14, 1), FRAME_VT = vt("IWICBitmapFrameDecode", FRAME_M, 11, 1);
        CONV_VT = vt("IWICFormatConverter", CONV_M, 10, 1), FACTORY_VT = vt("IWICImagingFactory", FACTORY_M, 29, 0);
    }
    pthread_mutex_unlock(&IMG_M);
    return com_new(FACTORY_VT, 8);
}

// ---- stream: only memory streams; { +8 guest data, +12 size } ----
COM_METHOD(wincodec, IWICImagingFactory, CreateStream, 8) { wr32(ARG(1), com_new(STREAM_VT, 16)); ret_i32(c, S_OK); }
COM_METHOD(wincodec, IWICStream, InitializeFromMemory, 12) { wr32(ARG(0) + 8, ARG(1)), wr32(ARG(0) + 12, ARG(2)); ret_i32(c, S_OK); }

// ---- decoder: decodes here, to straight (not premultiplied) BGRA with the stored values: an 8-bit RGBA/BGRA/RGBX
// image's bytes are copied as they are; anything else is drawn into a float premultiplied bitmap (CoreGraphics has
// no straight-alpha bitmap) and divided back in float, which is exact at 8 bits.
static uint8_t *raw_bgra(CGImageRef im, size_t w, size_t h) {
    CGBitmapInfo bi = CGImageGetBitmapInfo(im);
    CGImageAlphaInfo ai = CGImageGetAlphaInfo(im);
    uint32_t order = bi & kCGBitmapByteOrderMask;
    CGColorSpaceRef cs = CGImageGetColorSpace(im);
    if (CGImageGetBitsPerComponent(im) != 8 || CGImageGetBitsPerPixel(im) != 32 || (bi & kCGBitmapFloatComponents) ||
        !cs || CGColorSpaceGetModel(cs) != kCGColorSpaceModelRGB ||
        (order != kCGBitmapByteOrderDefault && order != kCGBitmapByteOrder32Big && order != kCGBitmapByteOrder32Little))
        return NULL;
    int first = ai == kCGImageAlphaFirst || ai == kCGImageAlphaNoneSkipFirst;
    if (!first && ai != kCGImageAlphaLast && ai != kCGImageAlphaNoneSkipLast) return NULL;  // premultiplied or none
    int pr = first ? 1 : 0, pa = first ? 0 : 3, rev = order == kCGBitmapByteOrder32Little;  // positions in memory
    if (rev) pr = 3 - pr, pa = 3 - pa;
    int pg = rev ? pr - 1 : pr + 1, pb = rev ? pr - 2 : pr + 2, opaque = ai == kCGImageAlphaNoneSkipFirst || ai == kCGImageAlphaNoneSkipLast;
    CFDataRef d = CGDataProviderCopyData(CGImageGetDataProvider(im));
    size_t bpr = CGImageGetBytesPerRow(im);
    uint8_t *px = d && (size_t)CFDataGetLength(d) >= bpr * (h - 1) + w * 4 ? malloc(w * h * 4) : NULL;
    for (size_t y = 0; px && y < h; y++) {
        const uint8_t *s = CFDataGetBytePtr(d) + y * bpr;
        for (size_t x = 0; x < w; x++, s += 4) {
            uint8_t *p = px + (y * w + x) * 4;
            p[0] = s[pb], p[1] = s[pg], p[2] = s[pr], p[3] = opaque ? 255 : s[pa];
        }
    }
    if (d) CFRelease(d);
    return px;
}
static uint8_t *drawn_bgra(CGImageRef im, size_t w, size_t h) {
    // The image's own colour space, so no colour conversion happens (the game wants the stored values).
    CGColorSpaceRef cs = CGImageGetColorSpace(im);
    if (cs && CGColorSpaceGetModel(cs) == kCGColorSpaceModelRGB) CGColorSpaceRetain(cs); else cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    float *f = calloc(w * h, 16);
    uint8_t *px = f ? malloc(w * h * 4) : NULL;
    CGContextRef ctx = px ? CGBitmapContextCreate(f, w, h, 32, w * 16, cs,
        kCGImageAlphaPremultipliedLast | kCGBitmapFloatComponents | kCGBitmapByteOrder32Little) : NULL;
    if (ctx) {
        CGContextSetBlendMode(ctx, kCGBlendModeCopy);
        CGContextSetInterpolationQuality(ctx, kCGInterpolationNone);
        CGContextDrawImage(ctx, CGRectMake(0, 0, w, h), im);
        CGContextRelease(ctx);
        for (size_t i = 0; i < w * h; i++) {
            float *s = f + 4 * i, a = s[3] < 0 ? 0 : s[3] > 1 ? 1 : s[3];
            uint8_t *p = px + 4 * i;
            for (int k = 0; k < 3; k++) {
                float v = a > 0 ? s[2 - k] / a : 0;  // BGRA from RGBA
                p[k] = (uint8_t)(v <= 0 ? 0 : v >= 1 ? 255 : (int)(v * 255 + 0.5f));
            }
            p[3] = (uint8_t)(a * 255 + 0.5f);
        }
    } else free(px), px = NULL;
    free(f);
    CGColorSpaceRelease(cs);
    return px;
}
static int decode(const uint8_t *data, uint32_t len) {
    CFDataRef d = CFDataCreateWithBytesNoCopy(NULL, data, len, kCFAllocatorNull);
    CGImageSourceRef src = d ? CGImageSourceCreateWithData(d, NULL) : NULL;
    CGImageRef im = src ? CGImageSourceCreateImageAtIndex(src, 0, NULL) : NULL;
    int slot = -1;
    if (im) {
        size_t w = CGImageGetWidth(im), h = CGImageGetHeight(im);
        uint8_t *px = raw_bgra(im, w, h);
        if (!px) px = drawn_bgra(im, w, h);
        if (px) {
            pthread_mutex_lock(&IMG_M);
            for (int i = 0; i < NIMG && slot < 0; i++) if (!IMG[i].px) slot = i;
            if (slot >= 0) IMG[slot] = (Img){px, (uint32_t)w, (uint32_t)h, 0,
                len > 1 && data[0] == 'B' && data[1] == 'M' ? CF_BMP : len > 1 && data[0] == 0xff && data[1] == 0xd8 ? CF_JPEG : CF_PNG};
            pthread_mutex_unlock(&IMG_M);
        }
        if (slot < 0) free(px);
        CGImageRelease(im);
    }
    if (src) CFRelease(src);
    if (d) CFRelease(d);
    return slot;
}
COM_METHOD(wincodec, IWICImagingFactory, CreateDecoderFromStream, 20) {  // (this, stream, vendor, options, decoder **)
    uint32_t st = ARG(1);
    int slot = st && rd32(st + 8) ? decode(P(rd32(st + 8)), rd32(st + 12)) : -1;
    if (slot < 0) return wr32(ARG(4), 0), ret_i32(c, WINCODEC_ERR_UNKNOWNIMAGEFORMAT);
    wr32(ARG(4), img_obj(DECODER_VT, slot));
    ret_i32(c, S_OK);
}
static Img *img_of(uint32_t obj) { return &IMG[rd32(obj + 8) % NIMG]; }
COM_METHOD(wincodec, IWICBitmapDecoder, GetContainerFormat, 8) { memcpy(P(ARG(1)), img_of(ARG(0))->container, 16); ret_i32(c, S_OK); }
COM_METHOD(wincodec, IWICBitmapDecoder, GetFrameCount, 8) { wr32(ARG(1), 1); ret_i32(c, S_OK); }
COM_METHOD(wincodec, IWICBitmapDecoder, GetFrame, 12) {
    if (ARG(1)) return wr32(ARG(2), 0), ret_i32(c, E_INVALIDARG);
    wr32(ARG(2), img_obj(FRAME_VT, (int)rd32(ARG(0) + 8)));
    ret_i32(c, S_OK);
}
COM_METHOD(wincodec, IWICBitmapDecoder, GetMetadataQueryReader, 8) { wr32(ARG(1), 0); ret_i32(c, WINCODEC_ERR_UNSUPPORTEDOPERATION); }

// ---- frame and converter: both are bitmap sources over a slot; the converter may swap red and blue ----
static void get_size(CPU *c, uint32_t argp) { Img *im = img_of(ARG(0)); wr32(ARG(1), im->w), wr32(ARG(2), im->h); ret_i32(c, S_OK); }
static void get_resolution(CPU *c, uint32_t argp) { wrf64(ARG(1), 96.0), wrf64(ARG(2), 96.0); ret_i32(c, S_OK); }
// CopyPixels(this, WICRect *rc or NULL, stride, buffer size, buffer)
static void copy_pixels(CPU *c, uint32_t argp, int swap) {
    Img *im = img_of(ARG(0));
    uint32_t x = 0, y = 0, w = im->w, h = im->h, stride = ARG(2);
    if (ARG(1)) x = rd32(ARG(1)), y = rd32(ARG(1) + 4), w = rd32(ARG(1) + 8), h = rd32(ARG(1) + 12);
    if (!im->px || x > im->w || y > im->h || w > im->w - x || h > im->h - y) return ret_i32(c, E_INVALIDARG);
    if (stride < w * 4 || (h && ARG(3) < stride * (h - 1) + w * 4)) return ret_i32(c, WINCODEC_ERR_INSUFFICIENTBUFFER);
    for (uint32_t r = 0; r < h; r++) {
        uint8_t *d = P(ARG(4) + r * stride);
        memcpy(d, im->px + ((size_t)(y + r) * im->w + x) * 4, w * 4);
        for (uint32_t i = 0; swap && i < w; i++) { uint8_t t = d[4 * i]; d[4 * i] = d[4 * i + 2], d[4 * i + 2] = t; }
    }
    ret_i32(c, S_OK);
}
COM_METHOD(wincodec, IWICBitmapFrameDecode, GetSize, 12) { get_size(c, argp); }
COM_METHOD(wincodec, IWICBitmapFrameDecode, GetPixelFormat, 8) { memcpy(P(ARG(1)), PF_BGRA, 16); ret_i32(c, S_OK); }
COM_METHOD(wincodec, IWICBitmapFrameDecode, GetResolution, 12) { get_resolution(c, argp); }
COM_METHOD(wincodec, IWICBitmapFrameDecode, CopyPixels, 20) { copy_pixels(c, argp, 0); }
COM_METHOD(wincodec, IWICBitmapFrameDecode, GetMetadataQueryReader, 8) { wr32(ARG(1), 0); ret_i32(c, WINCODEC_ERR_UNSUPPORTEDOPERATION); }

COM_METHOD(wincodec, IWICImagingFactory, CreateFormatConverter, 8) { wr32(ARG(1), img_obj(CONV_VT, -1)); ret_i32(c, S_OK); }
static int conv_ok(uint32_t guid) { return !memcmp(P(guid), PF_BGRA, 16) || !memcmp(P(guid), PF_RGBA, 16); }
COM_METHOD(wincodec, IWICFormatConverter, CanConvert, 16) {  // (this, src format, dst format, BOOL *)
    wr32(ARG(3), (!memcmp(P(ARG(1)), PF_BGRA, 16) && conv_ok(ARG(2))) || (enc_pf(ARG(1)) >= 0 && enc_pf(ARG(2)) >= 0));
    ret_i32(c, S_OK);
}
// Initialize(this, source, dst format, dither, palette, double alpha threshold, palette type). The source must be
// one of our frames (anything else the game could pass would be its own object: not seen), or, for the encoder, a
// bitmap from CreateBitmapFromMemory to any encoder format. shortcut: such a converter is only read by the frame
// encoder's WriteSource (which converts itself); its CopyPixels would give BGRA, add the formats there if needed.
COM_METHOD(wincodec, IWICFormatConverter, Initialize, 32) {
    uint32_t src = ARG(1);
    if (!src || !((rd32(src) == FRAME_VT && conv_ok(ARG(2))) || (BITMAP_VT && rd32(src) == BITMAP_VT && enc_pf(ARG(2)) >= 0))) {
        fprintf(stderr, "[wic] IWICFormatConverter::Initialize: unsupported source or format %08x-%04x\n", rd32(ARG(2)), rd16(ARG(2) + 4));
        return ret_i32(c, WINCODEC_ERR_UNSUPPORTEDOPERATION);
    }
    int slot = (int)rd32(src + 8);
    pthread_mutex_lock(&IMG_M); IMG[slot].refs++; pthread_mutex_unlock(&IMG_M);
    wr32(ARG(0) + 8, (uint32_t)slot), wr32(ARG(0) + 12, !memcmp(P(ARG(2)), PF_RGBA, 16));
    ret_i32(c, S_OK);
}
COM_METHOD(wincodec, IWICFormatConverter, GetSize, 12) { get_size(c, argp); }
COM_METHOD(wincodec, IWICFormatConverter, GetPixelFormat, 8) { memcpy(P(ARG(1)), rd32(ARG(0) + 12) ? PF_RGBA : PF_BGRA, 16); ret_i32(c, S_OK); }
COM_METHOD(wincodec, IWICFormatConverter, GetResolution, 12) { get_resolution(c, argp); }
COM_METHOD(wincodec, IWICFormatConverter, CopyPixels, 20) { copy_pixels(c, argp, (int)rd32(ARG(0) + 12)); }

// ---- encoding (DirectXTex SaveToWICMemory, used for the save game's preview.jpg / screenshot.jpg) ----
// CreateStreamOnHGlobal(NULL, TRUE, &s) -> factory CreateEncoder(container) -> encoder Initialize(s) -> CreateNewFrame
// (frame, property bag) -> [bag Write "ImageQuality"] -> frame Initialize(bag) / SetSize / SetResolution /
// SetPixelFormat / GetMetadataQueryWriter / WritePixels / Commit -> encoder Commit -> s Stat / Seek(0) / Read.
// The frame's pixel format is kept as the caller asks (no WriteSource conversion path needed); ImageIO encodes on
// the frame's Commit and appends the file to the stream.
static uint32_t MEMSTREAM_VT, ENCODER_VT, FRAMEENC_VT, PROPS_VT;
static const char *const MEMSTREAM_M[] = {"QueryInterface", "AddRef", "Release", "Read", "Write", "Seek", "SetSize", "CopyTo", "Commit",
    "Revert", "LockRegion", "UnlockRegion", "Stat", "Clone"};
static const char *const ENCODER_M[] = {"QueryInterface", "AddRef", "Release", "Initialize", "GetContainerFormat", "GetEncoderInfo",
    "SetColorContexts", "SetPalette", "SetThumbnail", "SetPreview", "CreateNewFrame", "Commit", "GetMetadataQueryWriter"};
static const char *const FRAMEENC_M[] = {"QueryInterface", "AddRef", "Release", "Initialize", "SetSize", "SetResolution", "SetPixelFormat",
    "SetColorContexts", "SetPalette", "SetThumbnail", "WritePixels", "WriteSource", "Commit", "GetMetadataQueryWriter"};
static const char *const BITMAP_M[] = {"QueryInterface", "AddRef", "Release", "GetSize", "GetPixelFormat", "GetResolution", "CopyPalette",
    "CopyPixels", "Lock", "SetPalette", "SetResolution"};
static const char *const PROPS_M[] = {"QueryInterface", "AddRef", "Release", "Read", "Write", "CountProperties", "GetPropertyInfo", "LoadObject"};
static void enc_vtables(void) {
    pthread_mutex_lock(&IMG_M);
    if (!MEMSTREAM_VT) {
        uint32_t s = com_vtable("wincodec.dll", "IStream", MEMSTREAM_M, 14), f = com_vtable("wincodec.dll", "IWICBitmapFrameEncode", FRAMEENC_M, 14);
        wr32(s + 8, rt_thunk("wincodec.dll", "WIC::BlockRelease")), wr32(f + 8, rt_thunk("wincodec.dll", "WIC::BlockRelease"));
        ENCODER_VT = com_vtable("wincodec.dll", "IWICBitmapEncoder", ENCODER_M, 13);
        wr32(ENCODER_VT + 8, rt_thunk("wincodec.dll", "WIC::EncoderRelease"));
        PROPS_VT = com_vtable("wincodec.dll", "IPropertyBag2", PROPS_M, 8);
        BITMAP_VT = vt("IWICBitmap", BITMAP_M, 11, 1);
        FRAMEENC_VT = f, MEMSTREAM_VT = s;
    }
    pthread_mutex_unlock(&IMG_M);
}

// Memory stream { +8 data (guest heap), +12 size, +16 capacity, +20 position }. Only the stream from
// CreateStreamOnHGlobal(NULL, ...): the game never asks for the HGLOBAL (GetHGlobalFromStream is not imported).
uint32_t wic_hglobal_stream(void) { enc_vtables(); return com_new(MEMSTREAM_VT, 24); }
static void block_release(uint32_t o) {  // the last Release of a stream or encoder frame: free its block at +8
    heap_free(__atomic_exchange_n((uint32_t *)P(o + 8), 0u, __ATOMIC_ACQ_REL));
}
HOST(wincodec, BlockRelease, "WIC::BlockRelease", 4) { uint32_t n = com_release(ARG(0)); if (!n) block_release(ARG(0)); ret_i32(c, n); }
static int mem_write(uint32_t s, const void *p, uint32_t n) {
    uint32_t pos = rd32(s + 20), size = rd32(s + 12), cap = rd32(s + 16), end = pos + n;
    if (end < pos) return 0;
    if (end > cap) {
        uint32_t nc = cap > end / 2 ? cap * 2 : end;
        if (nc < 65536) nc = 65536;
        uint32_t d = heap_realloc(rd32(s + 8), nc);
        if (!d) return 0;
        wr32(s + 8, d), wr32(s + 16, cap = nc);
    }
    uint32_t d = rd32(s + 8);
    if (pos > size) memset(P(d + size), 0, pos - size);  // a seek past the end leaves zeros
    memcpy(P(d + pos), p, n);
    wr32(s + 20, end);
    if (end > size) wr32(s + 12, end);
    return 1;
}
COM_METHOD(wincodec, IStream, Read, 16) {  // (this, buffer, bytes, *read)
    uint32_t s = ARG(0), pos = rd32(s + 20), size = rd32(s + 12), n = pos < size ? size - pos : 0;
    if (n > ARG(2)) n = ARG(2);
    if (n) memcpy(P(ARG(1)), P(rd32(s + 8) + pos), n);
    wr32(s + 20, pos + n);
    if (ARG(3)) wr32(ARG(3), n);
    ret_i32(c, S_OK);
}
COM_METHOD(wincodec, IStream, Write, 16) {  // (this, data, bytes, *written)
    int ok = mem_write(ARG(0), P(ARG(1)), ARG(2));
    if (ARG(3)) wr32(ARG(3), ok ? ARG(2) : 0);
    ret_i32(c, ok ? S_OK : 0x80030008u);  // STG_E_MEDIUMFULL
}
COM_METHOD(wincodec, IStream, Seek, 20) {  // (this, LARGE_INTEGER move, origin, ULARGE_INTEGER *new position)
    uint32_t s = ARG(0), o = ARG(3);
    int64_t base = o == 0 ? 0 : o == 1 ? rd32(s + 20) : o == 2 ? rd32(s + 12) : -1, to = base + (int64_t)ARG_I64(1);
    if (base < 0 || to < 0 || to > 0xffffffffLL) return ret_i32(c, 0x80030001u);  // STG_E_INVALIDFUNCTION
    wr32(s + 20, (uint32_t)to);
    if (ARG(4)) wr64(ARG(4), (uint64_t)to);
    ret_i32(c, S_OK);
}
COM_METHOD(wincodec, IStream, Stat, 12) {  // (this, STATSTG *, flags): no name (STATFLAG_NONAME or not)
    memset(P(ARG(1)), 0, 72);
    wr32(ARG(1) + 4, 2), wr64(ARG(1) + 8, rd32(ARG(0) + 12));  // STGTY_STREAM, cbSize
    ret_i32(c, S_OK);
}

// Encoder { +8 container (0 JPEG, 1 PNG, 2 BMP), +12 stream (a reference) }.
static const CFStringRef UTI[3] = {CFSTR("public.jpeg"), CFSTR("public.png"), CFSTR("com.microsoft.bmp")};
COM_METHOD(wincodec, IWICImagingFactory, CreateEncoder, 16) {  // (this, container, vendor, encoder **)
    const uint8_t *g = P(ARG(1));
    int k = !memcmp(g, CF_JPEG, 16) ? 0 : !memcmp(g, CF_PNG, 16) ? 1 : !memcmp(g, CF_BMP, 16) ? 2 : -1;
    if (k < 0) return wr32(ARG(3), 0), ret_i32(c, 0x88982F50u);  // WINCODEC_ERR_COMPONENTNOTFOUND
    enc_vtables();
    uint32_t e = com_new(ENCODER_VT, 16);
    wr32(e + 8, (uint32_t)k);
    wr32(ARG(3), e);
    ret_i32(c, S_OK);
}
HOST(wincodec, EncoderRelease, "WIC::EncoderRelease", 4) {
    uint32_t n = com_release(ARG(0)), s = n ? 0 : __atomic_exchange_n((uint32_t *)P(ARG(0) + 12), 0u, __ATOMIC_ACQ_REL);
    if (s && !com_release(s)) block_release(s);
    ret_i32(c, n);
}
COM_METHOD(wincodec, IWICBitmapEncoder, Initialize, 12) {  // (this, stream, cache option)
    if (!ARG(1) || rd32(ARG(1)) != MEMSTREAM_VT) {
        fprintf(stderr, "[wic] IWICBitmapEncoder::Initialize: only streams from CreateStreamOnHGlobal are supported\n");
        return ret_i32(c, WINCODEC_ERR_UNSUPPORTEDOPERATION);
    }
    wr32(ARG(0) + 12, com_addref(ARG(1)) ? ARG(1) : 0);
    ret_i32(c, S_OK);
}
// Frame { +8 pixels (guest heap, rows of w * bpp bytes), +12 encoder, +16 w, +20 h, +24 format, +28 rows written,
// +32 property bag }. shortcut: the frame does not hold references to its encoder or bag; DirectXTex releases the
// frame first. Property bag { +8 JPEG quality (float) }.
COM_METHOD(wincodec, IWICBitmapEncoder, CreateNewFrame, 12) {  // (this, frame **, property bag ** or NULL)
    uint32_t f = com_new(FRAMEENC_VT, 36), b = ARG(2) ? com_new(PROPS_VT, 12) : 0;
    wr32(f + 12, ARG(0)), wr32(f + 24, 0xffffffffu);
    if (b) wrf32(b + 8, 0.9f), wr32(ARG(2), b);  // WIC's default quality
    wr32(ARG(1), f);
    ret_i32(c, S_OK);
}
COM_METHOD(wincodec, IWICBitmapEncoder, Commit, 4) { ret_i32(c, S_OK); }  // the frame's Commit wrote the file
COM_METHOD(wincodec, IPropertyBag2, Write, 16) {  // (this, count, PROPBAG2[count], VARIANT[count])
    for (uint32_t i = 0; i < ARG(1); i++) {
        uint32_t name = rd32(ARG(2) + 32 * i + 12), v = ARG(3) + 16 * i;
        char n[64] = "";
        if (name) utf16_to_utf8(name, n, sizeof n);
        if (!strcmp(n, "ImageQuality") && rd16(v) == 4) wrf32(ARG(0) + 8, rdf32(v + 8));  // VT_R4
        else fprintf(stderr, "[wic] IPropertyBag2::Write(%s, vt %u): ignored\n", n, rd16(v));
    }
    ret_i32(c, S_OK);
}
COM_METHOD(wincodec, IWICBitmapFrameEncode, Initialize, 8) { wr32(ARG(0) + 32, ARG(1)); ret_i32(c, S_OK); }
COM_METHOD(wincodec, IWICBitmapFrameEncode, SetSize, 12) { wr32(ARG(0) + 16, ARG(1)), wr32(ARG(0) + 20, ARG(2)); ret_i32(c, S_OK); }
COM_METHOD(wincodec, IWICBitmapFrameEncode, SetResolution, 20) { ret_i32(c, S_OK); }  // (this, double dpi x, double dpi y)
COM_METHOD(wincodec, IWICBitmapFrameEncode, SetPixelFormat, 8) {  // (this, GUID * in/out)
    int k = enc_pf(ARG(1));
    if (k < 0) {
        fprintf(stderr, "[wic] IWICBitmapFrameEncode::SetPixelFormat: unsupported %08x-%04x ..%02x\n", rd32(ARG(1)), rd16(ARG(1) + 4), rd8(ARG(1) + 15));
        return ret_i32(c, 0x88982F80u);  // WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT
    }
    wr32(ARG(0) + 24, (uint32_t)k);
    ret_i32(c, S_OK);
}
COM_METHOD(wincodec, IWICBitmapFrameEncode, GetMetadataQueryWriter, 8) { wr32(ARG(1), 0); ret_i32(c, WINCODEC_ERR_UNSUPPORTEDOPERATION); }
// The frame's buffer for its next n rows (allocated on first use), or 0 with *hr set.
static uint32_t rows_at(uint32_t f, uint32_t n, uint32_t *row, uint32_t *hr) {
    uint32_t w = rd32(f + 16), h = rd32(f + 20), k = rd32(f + 24), done = rd32(f + 28);
    *row = k < 4 ? w * (k == 3 ? 3 : 4) : 0;
    if (!*row || !h || (uint64_t)*row * h > 0x40000000u || n > h - done) return *hr = 0x88982F04u, 0;  // WINCODEC_ERR_WRONGSTATE
    if (!rd32(f + 8)) wr32(f + 8, heap_alloc(*row * h));
    if (!rd32(f + 8)) return *hr = E_OUTOFMEMORY, 0;
    wr32(f + 28, done + n);
    return rd32(f + 8) + done * *row;
}
COM_METHOD(wincodec, IWICBitmapFrameEncode, WritePixels, 20) {  // (this, line count, stride, buffer size, pixels)
    uint32_t n = ARG(1), stride = ARG(2), row = 0, hr = S_OK;
    uint32_t w = rd32(ARG(0) + 16), k = rd32(ARG(0) + 24), need = k < 4 ? w * (k == 3 ? 3 : 4) : 0;
    if (stride < need || (n && ARG(3) < (uint64_t)stride * (n - 1) + need)) return ret_i32(c, E_INVALIDARG);
    uint32_t d = rows_at(ARG(0), n, &row, &hr);
    if (!d) return ret_i32(c, hr);
    for (uint32_t r = 0; r < n; r++) memcpy(P(d + r * row), P(ARG(4) + r * stride), row);
    ret_i32(c, S_OK);
}
// WriteSource(this, source, WICRect * or NULL): a bitmap, decoded frame or converter of ours (BGRA in its slot),
// converted here to the frame's format.
COM_METHOD(wincodec, IWICBitmapFrameEncode, WriteSource, 12) {
    uint32_t f = ARG(0), src = ARG(1), vtab = src ? rd32(src) : 0, k = rd32(f + 24), row = 0, hr = S_OK;
    if (!vtab || (vtab != BITMAP_VT && vtab != FRAME_VT && vtab != CONV_VT) || rd32(src + 8) >= NIMG) {
        fprintf(stderr, "[wic] IWICBitmapFrameEncode::WriteSource: unsupported source\n");
        return ret_i32(c, WINCODEC_ERR_UNSUPPORTEDOPERATION);
    }
    Img *im = img_of(src);
    uint32_t x = 0, y = 0, w = im->w, h = im->h;
    if (ARG(2)) x = rd32(ARG(2)), y = rd32(ARG(2) + 4), w = rd32(ARG(2) + 8), h = rd32(ARG(2) + 12);
    if (!im->px || x > im->w || y > im->h || w > im->w - x || h > im->h - y || w != rd32(f + 16)) return ret_i32(c, E_INVALIDARG);
    uint32_t d = rows_at(f, h, &row, &hr);
    if (!d) return ret_i32(c, hr);
    for (uint32_t r = 0; r < h; r++) {
        const uint8_t *s = im->px + ((size_t)(y + r) * im->w + x) * 4;
        uint8_t *o = P(d + r * row);
        for (uint32_t i = 0; i < w; i++, s += 4)
            if (k == 3) *o++ = s[0], *o++ = s[1], *o++ = s[2];
            else if (k == 2) *o++ = s[2], *o++ = s[1], *o++ = s[0], *o++ = s[3];
            else *o++ = s[0], *o++ = s[1], *o++ = s[2], *o++ = k == 1 ? 255 : s[3];
    }
    ret_i32(c, S_OK);
}
// CreateBitmapFromMemory(this, w, h, format, stride, buffer size, pixels, IWICBitmap **): copied to a slot as BGRA.
COM_METHOD(wincodec, IWICImagingFactory, CreateBitmapFromMemory, 32) {
    uint32_t w = ARG(1), h = ARG(2), stride = ARG(4);
    int k = enc_pf(ARG(3)), bpp = k == 3 ? 3 : 4, slot = -1;
    wr32(ARG(7), 0);
    if (k < 0 || !w || !h || (uint64_t)w * h > 0x10000000u || stride < w * bpp || ARG(5) < (uint64_t)stride * (h - 1) + w * bpp) {
        fprintf(stderr, "[wic] CreateBitmapFromMemory: unsupported %ux%u format %08x ..%02x\n", w, h, rd32(ARG(3)), rd8(ARG(3) + 15));
        return ret_i32(c, E_INVALIDARG);
    }
    uint8_t *px = malloc((size_t)w * h * 4);
    for (uint32_t r = 0; px && r < h; r++) {
        const uint8_t *s = P(ARG(6) + r * stride);
        for (uint32_t i = 0; i < w; i++, s += bpp) {
            uint8_t *p = px + ((size_t)r * w + i) * 4;
            if (k == 2) p[0] = s[2], p[1] = s[1], p[2] = s[0], p[3] = s[3];
            else p[0] = s[0], p[1] = s[1], p[2] = s[2], p[3] = k == 0 ? s[3] : 255;
        }
    }
    pthread_mutex_lock(&IMG_M);
    for (int i = 0; px && i < NIMG && slot < 0; i++) if (!IMG[i].px) slot = i;
    if (slot >= 0) IMG[slot] = (Img){px, w, h, 0, CF_PNG};
    pthread_mutex_unlock(&IMG_M);
    if (slot < 0) return free(px), ret_i32(c, E_OUTOFMEMORY);
    enc_vtables();
    wr32(ARG(7), img_obj(BITMAP_VT, slot));
    ret_i32(c, S_OK);
}
COM_METHOD(wincodec, IWICBitmapFrameEncode, Commit, 4) {
    uint32_t f = ARG(0), w = rd32(f + 16), h = rd32(f + 20), k = rd32(f + 24), px = rd32(f + 8), e = rd32(f + 12), bag = rd32(f + 32);
    uint32_t kind = rd32(e + 8), s = rd32(e + 12);
    if (!px || rd32(f + 28) != h || !s) return ret_i32(c, 0x88982F04u);  // WINCODEC_ERR_WRONGSTATE
    // to RGBA; JPEG has no alpha, the others keep it when the format has one
    int alpha = kind != 0 && (k == 0 || k == 2);
    uint8_t *rgba = malloc((size_t)w * h * 4);
    const uint8_t *src = P(px);
    for (size_t i = 0; rgba && i < (size_t)w * h; i++) {
        const uint8_t *p = src + i * (k == 3 ? 3 : 4);
        uint8_t *d = rgba + 4 * i;
        if (k == 2) memcpy(d, p, 4); else d[0] = p[2], d[1] = p[1], d[2] = p[0], d[3] = k == 0 ? p[3] : 255;
    }
    CFMutableDataRef out = CFDataCreateMutable(NULL, 0);
    CFDataRef in = rgba ? CFDataCreateWithBytesNoCopy(NULL, rgba, (CFIndex)w * h * 4, kCFAllocatorNull) : NULL;
    CGDataProviderRef dp = in ? CGDataProviderCreateWithCFData(in) : NULL;
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGImageRef im = dp ? CGImageCreate(w, h, 8, 32, (size_t)w * 4, cs, kCGBitmapByteOrderDefault | (alpha ? kCGImageAlphaLast : kCGImageAlphaNoneSkipLast),
                                       dp, NULL, false, kCGRenderingIntentDefault) : NULL;
    CGImageDestinationRef dst = im ? CGImageDestinationCreateWithData(out, UTI[kind % 3], 1, NULL) : NULL;
    int ok = 0;
    if (dst) {
        float q = bag ? rdf32(bag + 8) : 0.9f;
        CFNumberRef qn = CFNumberCreate(NULL, kCFNumberFloatType, &q);
        const void *key = kCGImageDestinationLossyCompressionQuality, *val = qn;
        CFDictionaryRef opt = CFDictionaryCreate(NULL, &key, &val, kind == 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CGImageDestinationAddImage(dst, im, opt);
        ok = CGImageDestinationFinalize(dst) && mem_write(s, CFDataGetBytePtr(out), (uint32_t)CFDataGetLength(out));
        CFRelease(opt), CFRelease(qn), CFRelease(dst);
    }
    if (!ok) fprintf(stderr, "[wic] IWICBitmapFrameEncode::Commit: encoding %ux%u failed\n", w, h);
    else fprintf(stderr, "[wic] encoded %ux%u %s: %ld bytes\n", w, h, kind == 0 ? "JPEG" : kind == 1 ? "PNG" : "BMP", (long)CFDataGetLength(out));
    if (im) CGImageRelease(im);
    if (dp) CGDataProviderRelease(dp);
    if (in) CFRelease(in);
    CGColorSpaceRelease(cs), CFRelease(out), free(rgba);
    block_release(f);  // the pixels are no longer needed
    ret_i32(c, ok ? S_OK : E_FAIL);
}
