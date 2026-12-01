// xvidcore.dll (Xvid 1.1 API: xvid_global, xvid_decore) on macOS VideoToolbox: the default. With MOW4MAC_XVID_NEW=1
// runtime/main.c loads the recompiled xvidcore.dll instead (full ASP decoder, B-VOPs), whose static CRT needs the
// kernel32 functions at the end of this file.
//
// How the game's eVideoPlayer uses it (mowas_2.exe 0x63dce0..0x63e440):
//   - xvid_global(0, XVID_GBL_INIT, {version 0x10100, cpu_flags 0, debug 0}, 0)
//   - xvid_decore(0, XVID_DEC_CREATE, {version 0x10100, width 0, height 0, &handle}, 0)
//   - first XVID_DEC_DECODE on the first AVI chunk with output plane NULL: must return XVID_TYPE_VOL (-1) with the
//     size in stats, and the bytes used (the player advances by them).
//   - every frame: append one AVI chunk, then XVID_DEC_DECODE (general 0, csp XVID_CSP_BGRA, plane[0] = the locked
//     texture, stride[0] = its pitch) until stats.type > 0 or <= 1 byte is left; one VOP per call, the return value is
//     the bytes used. At the end of the file: length -1 (flush) until it returns < 0.
//   - XVID_DEC_DESTROY.
// The AVIs (menu.avi, 42 briefings) are Xvid ASP in DivX "packed bitstream" form: chunk k = P(k+1) B(k), the next
// chunk B(k+1) or a 7-byte not-coded VOP that stands for the delayed P. Output is in display order, one frame per
// chunk: a coded I/P is held back only when a B-VOP follows it in the buffer, and is output by the next reference or
// not-coded VOP (as xvid's non-low-delay decoder does).
// shortcut: VideoToolbox's MPEG-4 decoder rejects every B-VOP (kVTVideoDecoderBadDataErr), about half of the frames;
// a B-VOP repeats the previous frame, so videos play at about half their frame rate. Upgrade: a full ASP decoder
// (xvidcore or libavcodec, a download) or lifting the shipped xvidcore.dll.
#include <CoreMedia/CoreMedia.h>
#include <VideoToolbox/VideoToolbox.h>
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <strings.h>

#include "hle.h"
#include "host.h"
#include "proc.h"
#include "rt.h"

enum { ERR_FAIL = -1, ERR_VERSION = -4, ERR_END = -5 };
enum { T_VOL = -1, T_NOTHING = 0, T_I = 1, T_P = 2, T_B = 3, T_S = 4 };
enum { CSP_BGRA = 1 << 6, CSP_VFLIP = 1u << 31 };
#define VER_OK(v) (((v) >> 16 & 0xff) == 1)

typedef struct {
    int used, w, h, tbits;
    VTDecompressionSessionRef s;
    CMVideoFormatDescriptionRef fd;
    CVPixelBufferRef got, pending, last;  // got: VT's output; pending: a decoded reference not shown yet
    int pending_type, last_type;
} Dec;
static Dec D[4];

typedef struct { const uint8_t *b; uint32_t n, p; } Bits;
static uint32_t bits(Bits *r, int k) {
    uint32_t v = 0;
    for (; k > 0; k--, r->p++) v = v << 1 | (r->p < 8 * r->n ? r->b[r->p >> 3] >> (7 - (r->p & 7)) & 1 : 0);
    return v;
}
// Offset of the next start code 00 00 01 at or after `from`, or n.
static uint32_t next_sc(const uint8_t *b, uint32_t n, uint32_t from) {
    for (uint32_t i = from; i + 3 < n; i++)
        if (!b[i] && !b[i + 1] && b[i + 2] == 1) return i;
    return n;
}

// video_object_layer header (ISO 14496-2 6.2.3) up to the size; returns 0 if it is not one we can decode.
static int parse_vol(Dec *d, const uint8_t *b, uint32_t n) {
    Bits r = {b, n, 32};
    bits(&r, 1), bits(&r, 8);                       // random_accessible_vol, video_object_type_indication
    if (bits(&r, 1)) bits(&r, 7);                   // is_object_layer_identifier: verid, priority
    if (bits(&r, 4) == 15) bits(&r, 16);            // aspect_ratio_info: extended PAR
    if (bits(&r, 1)) {                              // vol_control_parameters
        bits(&r, 3);                                // chroma_format, low_delay
        if (bits(&r, 1)) bits(&r, 79);              // vbv_parameters
    }
    if (bits(&r, 2) != 0) return 0;                 // video_object_layer_shape: rectangular only
    bits(&r, 1);
    uint32_t res = bits(&r, 16);
    bits(&r, 1);
    int tb = 1;
    while ((1u << tb) < res) tb++;
    if (bits(&r, 1)) bits(&r, tb);                  // fixed_vop_rate
    bits(&r, 1);
    uint32_t w = bits(&r, 13);
    bits(&r, 1);
    uint32_t h = bits(&r, 13);
    if (!w || !h) return 0;
    d->w = (int)w, d->h = (int)h, d->tbits = tb;
    return 1;
}

static void on_frame(void *ref, void *src, OSStatus st, VTDecodeInfoFlags fl, CVImageBufferRef img, CMTime pts, CMTime dur) {
    (void)src, (void)fl, (void)pts, (void)dur;
    Dec *d = ref;
    if (!st && img) d->got = CVPixelBufferRetain(img);
}

static void close_session(Dec *d) {
    if (d->s) VTDecompressionSessionInvalidate(d->s), CFRelease(d->s);
    if (d->fd) CFRelease(d->fd);
    CVPixelBufferRelease(d->pending), CVPixelBufferRelease(d->last);
    d->s = NULL, d->fd = NULL, d->pending = d->last = NULL;
}

// The decoder config (VOS..VOL) goes to VideoToolbox in an MPEG-4 'esds' atom.
static int open_session(Dec *d, const uint8_t *cfg, uint32_t n) {
    if (n > 200) n = 200;  // keeps every descriptor length in one byte; the VOL fits in far less
    uint8_t e[256];
    int k = 0;
    memset(e, 0, 4), k = 4;                                                   // version, flags
    e[k++] = 3, e[k++] = (uint8_t)(3 + 15 + 2 + n + 3), e[k++] = 0, e[k++] = 1, e[k++] = 0;  // ES_Descriptor
    e[k++] = 4, e[k++] = (uint8_t)(13 + 2 + n), e[k++] = 0x20, e[k++] = 0x11;  // DecoderConfig: MPEG-4 visual
    memset(e + k, 0, 11), k += 11;                                            // buffer size, bitrates
    e[k++] = 5, e[k++] = (uint8_t)n, memcpy(e + k, cfg, n), k += (int)n;      // DecoderSpecificInfo
    e[k++] = 6, e[k++] = 1, e[k++] = 2;                                       // SLConfig
    CFDataRef esds = CFDataCreate(NULL, e, k);
    const void *ak[] = {CFSTR("esds")}, *av[] = {esds};
    CFDictionaryRef atoms = CFDictionaryCreate(NULL, ak, av, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const void *xk[] = {kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms}, *xv[] = {atoms};
    CFDictionaryRef ext = CFDictionaryCreate(NULL, xk, xv, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    OSStatus st = CMVideoFormatDescriptionCreate(NULL, kCMVideoCodecType_MPEG4Video, d->w, d->h, ext, &d->fd);
    CFRelease(ext), CFRelease(atoms), CFRelease(esds);
    if (st) { fprintf(stderr, "[mow4mac] xvid: CMVideoFormatDescriptionCreate failed (%d)\n", (int)st); return 0; }
    int32_t fmt = kCVPixelFormatType_32BGRA;
    CFNumberRef fn = CFNumberCreate(NULL, kCFNumberSInt32Type, &fmt);
    const void *pk[] = {kCVPixelBufferPixelFormatTypeKey}, *pv[] = {fn};
    CFDictionaryRef attrs = CFDictionaryCreate(NULL, pk, pv, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    VTDecompressionOutputCallbackRecord cb = {on_frame, d};
    st = VTDecompressionSessionCreate(NULL, d->fd, NULL, attrs, &cb, &d->s);
    CFRelease(attrs), CFRelease(fn);
    if (st) { fprintf(stderr, "[mow4mac] xvid: VTDecompressionSessionCreate failed (%d)\n", (int)st); d->s = NULL; return 0; }
    fprintf(stderr, "[mow4mac] xvid: %dx%d MPEG-4 stream on VideoToolbox\n", d->w, d->h);
    return 1;
}

static CVPixelBufferRef decode_vop(Dec *d, const uint8_t *v, uint32_t n) {
    CMBlockBufferRef bb = NULL;
    CMSampleBufferRef sb = NULL;
    size_t sz = n;
    if (CMBlockBufferCreateWithMemoryBlock(NULL, (void *)v, n, kCFAllocatorNull, NULL, 0, n, 0, &bb) ||
        CMSampleBufferCreate(NULL, bb, true, NULL, NULL, d->fd, 1, 0, NULL, 1, &sz, &sb)) {
        if (bb) CFRelease(bb);
        return NULL;
    }
    d->got = NULL;
    OSStatus st = VTDecompressionSessionDecodeFrame(d->s, sb, 0, NULL, NULL);  // synchronous: on_frame has run
    CFRelease(sb), CFRelease(bb);
    static int logged;
    if ((st || !d->got) && logged++ < 5) fprintf(stderr, "[mow4mac] xvid: VideoToolbox decode failed (%d)\n", (int)st);
    return d->got;
}

// Writes img (or nothing, if NULL) to the guest's output image and fills stats for an output frame of `type`.
static void output(CVPixelBufferRef img, int type, uint32_t frame, uint32_t stats) {
    uint32_t csp = rd32(frame + 0x10), plane = rd32(frame + 0x14);
    int32_t stride = (int32_t)rd32(frame + 0x24);
    if (img && plane) {
        static int warned;
        if ((csp & ~CSP_VFLIP) != CSP_BGRA) { if (!warned++) fprintf(stderr, "[mow4mac] xvid: output colourspace %#x not supported\n", csp); }
        else {
            CVPixelBufferLockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
            const uint8_t *src = CVPixelBufferGetBaseAddress(img);
            size_t bpr = CVPixelBufferGetBytesPerRow(img), h = CVPixelBufferGetHeight(img), w = CVPixelBufferGetWidth(img);
            if (!stride) stride = (int32_t)w * 4;
            for (size_t y = 0; y < h; y++)
                memcpy(P(plane + (uint32_t)((int64_t)stride * (int64_t)((csp & CSP_VFLIP) ? h - 1 - y : y))), src + y * bpr, w * 4);
            CVPixelBufferUnlockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
        }
    }
    if (stats) {
        wr32(stats + 4, (uint32_t)type);
        for (uint32_t o = 8; o < 0x20; o += 4) wr32(stats + o, 0);  // data.vop: general, time_base, time_increment, qscale
    }
}
static void show(Dec *d, CVPixelBufferRef img, int type, uint32_t frame, uint32_t stats) {
    output(img, type, frame, stats);
    if (img != d->last) CVPixelBufferRelease(d->last), d->last = CVPixelBufferRetain(img);
    d->last_type = type;
}

// One XVID_DEC_DECODE: returns the bytes used, or an error.
static int32_t decode(Dec *d, uint32_t frame, uint32_t stats) {
    if (!VER_OK(rd32(frame)) || (stats && !VER_OK(rd32(stats)))) return ERR_VERSION;
    const uint8_t *b = host_ptr(rd32(frame + 8));
    int32_t len = (int32_t)rd32(frame + 0xc);
    if (len < 0 || !b) {  // flush: the held-back reference, then the end
        if (d->pending) {
            show(d, d->pending, d->pending_type, frame, stats);
            CVPixelBufferRelease(d->pending), d->pending = NULL;
            return 0;
        }
        if (stats) wr32(stats + 4, T_NOTHING);
        return ERR_END;
    }
    uint32_t n = (uint32_t)len, at = next_sc(b, n, 0);
    while (at < n && b[at + 3] != 0xb6) {
        uint8_t code = b[at + 3];
        if (code >= 0x20 && code <= 0x2f) {  // VOL: (re)open the decoder, report the size, stop before the VOP
            uint32_t vop = at;
            while (vop < n && b[vop + 3] != 0xb6) vop = next_sc(b, n, vop + 3);
            Dec old = *d;
            if (!parse_vol(d, b + at, vop - at)) { fprintf(stderr, "[mow4mac] xvid: unsupported VOL\n"); return ERR_FAIL; }
            if (!d->s || old.w != d->w || old.h != d->h) {
                close_session(d);
                if (!open_session(d, b, vop)) return ERR_FAIL;
            }
            if (stats) {
                uint32_t vol[7] = {(uint32_t)T_VOL, 0, (uint32_t)d->w, (uint32_t)d->h, 1, 1, 1};  // type, general, w, h, par
                for (int i = 0; i < 7; i++) wr32(stats + 4 + 4 * i, vol[i]);
            }
            return (int32_t)vop;
        }
        at = next_sc(b, n, at + 3);  // VOS, VO, user data: skipped
    }
    if (at >= n || !d->s) {
        if (stats) wr32(stats + 4, T_NOTHING);
        return len;
    }
    uint32_t end = next_sc(b, n, at + 4);
    Bits r = {b + at, end - at, 32};
    int type = (int)bits(&r, 2) + 1;  // I, P, B, S
    while (bits(&r, 1)) {}            // modulo_time_base
    bits(&r, 1), bits(&r, d->tbits), bits(&r, 1);
    int coded = (int)bits(&r, 1);
    if (stats) wr32(stats + 4, T_NOTHING);
    if (!coded) {  // not-coded VOP: the delayed reference, or the previous picture again
        if (d->pending) {
            show(d, d->pending, d->pending_type, frame, stats);
            CVPixelBufferRelease(d->pending), d->pending = NULL;
        } else if (d->last) show(d, d->last, d->last_type, frame, stats);
    } else if (type == T_B) {
        if (d->last) show(d, d->last, T_B, frame, stats);  // see the shortcut at the top
    } else {
        CVPixelBufferRef img = decode_vop(d, b + at, end - at);
        uint32_t nx = next_sc(b, n, end);
        while (nx < n && b[nx + 3] != 0xb6) nx = next_sc(b, n, nx + 3);
        int b_follows = nx + 4 < n && (b[nx + 4] >> 6) == 2;
        if (d->pending) {
            show(d, d->pending, d->pending_type, frame, stats);
            CVPixelBufferRelease(d->pending), d->pending = img, d->pending_type = type;
        } else if (b_follows && img) d->pending = img, d->pending_type = type;
        else if (img) show(d, img, type, frame, stats), CVPixelBufferRelease(img);
    }
    return (int32_t)end;
}

HOST_CDECL(xvidcore, xvid_global) {  // (handle, opt, param1, param2)
    uint32_t opt = ARG(1), p = ARG(2);
    if (opt == 0) { ret_i32(c, p && VER_OK(rd32(p)) ? 0 : (uint32_t)ERR_VERSION); return; }  // XVID_GBL_INIT
    if (opt == 1 && p) {  // XVID_GBL_INFO: { version, actual_version, build, cpu_flags, num_threads }
        static uint32_t build;
        if (!build) build = guest_strdup("xvid-1.1.0 (VideoToolbox)");
        wr32(p + 4, 0x010100), wr32(p + 8, build), wr32(p + 12, 0), wr32(p + 16, 1);
        ret_i32(c, 0);
        return;
    }
    ret_i32(c, (uint32_t)ERR_FAIL);  // XVID_GBL_CONVERT: the game never asks
}

HOST_CDECL(xvidcore, xvid_decore) {  // (handle, opt, param1, param2)
    uint32_t h = ARG(0), opt = ARG(1), p1 = ARG(2), p2 = ARG(3);
    if (opt == 0) {  // XVID_DEC_CREATE: { version, width, height, handle (out) }
        if (!p1 || !VER_OK(rd32(p1))) { ret_i32(c, (uint32_t)ERR_VERSION); return; }
        for (int i = 0; i < 4; i++)
            if (!D[i].used) {
                D[i] = (Dec){.used = 1, .w = (int)rd32(p1 + 4), .h = (int)rd32(p1 + 8), .tbits = 1};
                wr32(p1 + 12, 0x7d000 + 16 * (uint32_t)i);
                ret_i32(c, 0);
                return;
            }
        ret_i32(c, (uint32_t)-2);  // XVID_ERR_MEMORY
        return;
    }
    uint32_t i = (h - 0x7d000) / 16;
    Dec *d = h >= 0x7d000 && i < 4 && !(h & 15) && D[i].used ? &D[i] : NULL;
    if (!d) { ret_i32(c, (uint32_t)ERR_FAIL); return; }
    if (opt == 1) { close_session(d), *d = (Dec){0}; ret_i32(c, 0); return; }  // XVID_DEC_DESTROY
    if (opt == 2 && p1) { ret_i32(c, (uint32_t)decode(d, p1, p2)); return; }    // XVID_DEC_DECODE
    ret_i32(c, (uint32_t)ERR_FAIL);
}

// ---- kernel32 functions only xvidcore.dll's static MSVC 6 CRT imports (the game's own CRT uses the W forms) ----
enum { EXE_BASE = 0x400000, KERNEL32_HANDLE = 0xE0000000u, ERROR_MOD_NOT_FOUND = 126, ERROR_ENVVAR_NOT_FOUND = 203 };
static void set_error(CPU *c, uint32_t e) { wr32(c->fs_base + TEB_LAST_ERROR, e); }

HOST_STDCALL(kernel32, GetVersion, 0) { ret_i32(c, 7601u << 16 | 1 << 8 | 6); }  // Windows 7 SP1, as GetVersionExA
HOST_STDCALL(kernel32, GetModuleHandleA, 4) {
    const char *n = ARG(0) ? ARG_STR(0) : NULL;
    if (!n || !strcasecmp(n, "mowas_2.exe")) return ret_i32(c, EXE_BASE);
    if (!strcasecmp(n, "kernel32.dll") || !strcasecmp(n, "kernel32")) return ret_i32(c, KERNEL32_HANDLE);
    uint32_t b = rt_module_base(n);
    if (!b) set_error(c, ERROR_MOD_NOT_FOUND);
    ret_i32(c, b);
}
// The CRT asks only for __MSVCRT_HEAP_SELECT: unset, as on a normal Windows install.
HOST_STDCALL(kernel32, GetEnvironmentVariableA, 12) { set_error(c, ERROR_ENVVAR_NOT_FOUND); ret_i32(c, 0); }
HOST_STDCALL(kernel32, HeapCreate, 12) { ret_i32(c, PROCESS_HEAP); }  // HeapAlloc & co. ignore the handle
HOST_STDCALL(kernel32, HeapDestroy, 4) { ret_i32(c, 1); }
HOST_STDCALL(kernel32, SetHandleCount, 4) { ret_i32(c, ARG(0)); }
HOST_STDCALL(kernel32, GetStartupInfoA, 4) { memset(P(ARG(0)), 0, 68); wr32(ARG(0), 68); }
HOST_STDCALL(kernel32, GetEnvironmentStrings, 0) {  // an empty ANSI block (the CRT prefers the W form anyway)
    static uint32_t b;
    if (!b) b = guest_strdup("");
    wr8(b + 1, 0);
    ret_i32(c, b);
}
HOST_STDCALL(kernel32, FreeEnvironmentStringsA, 4) { ret_i32(c, 1); }
HOST_STDCALL(kernel32, InterlockedIncrement, 4) { ret_i32(c, (uint32_t)__atomic_add_fetch((int32_t *)P(ARG(0)), 1, __ATOMIC_SEQ_CST)); }
HOST_STDCALL(kernel32, InterlockedDecrement, 4) { ret_i32(c, (uint32_t)__atomic_sub_fetch((int32_t *)P(ARG(0)), 1, __ATOMIC_SEQ_CST)); }
// (lcid, info type, src, count or -1, char type out[]): ASCII CT_CTYPE1 only (the CRT uses GetStringTypeW first).
HOST_STDCALL(kernel32, GetStringTypeA, 20) {
    uint32_t src = ARG(2), out = ARG(4);
    int32_t n = (int32_t)ARG(3);
    if (n < 0) n = (int32_t)strlen((const char *)P(src)) + 1;
    for (int32_t i = 0; i < n; i++) {
        int ch = rd8(src + i);
        uint16_t t = ch >= 128 || ARG(1) != 1 ? 0 : (isupper(ch) ? 1 : 0) | (islower(ch) ? 2 : 0) | (isdigit(ch) ? 4 : 0) |
            (isspace(ch) ? 8 : 0) | (ispunct(ch) ? 0x10 : 0) | (iscntrl(ch) ? 0x20 : 0) | (ch == ' ' || ch == '\t' ? 0x40 : 0) |
            (isxdigit(ch) ? 0x80 : 0) | (isalpha(ch) ? 0x100 : 0) | 0x200;
        wr16(out + 2 * i, t);
    }
    ret_i32(c, 1);
}
// (lcid, flags, src, count or -1, dst, dst count): ASCII case mapping only (the CRT uses LCMapStringW first).
HOST_STDCALL(kernel32, LCMapStringA, 24) {
    uint32_t fl = ARG(1), src = ARG(2), dst = ARG(4), dn = ARG(5);
    int32_t n = (int32_t)ARG(3);
    if (n < 0) n = (int32_t)strlen((const char *)P(src)) + 1;
    if (!dn) return ret_i32(c, (uint32_t)n);
    if ((int32_t)dn < n) return set_error(c, 122), ret_i32(c, 0);  // ERROR_INSUFFICIENT_BUFFER
    for (int32_t i = 0; i < n; i++) {
        int ch = rd8(src + i);
        wr8(dst + i, (uint8_t)(fl & 0x100 ? tolower(ch) : fl & 0x200 ? toupper(ch) : ch));
    }
    ret_i32(c, (uint32_t)n);
}
