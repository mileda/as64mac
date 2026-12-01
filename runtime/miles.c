// Miles Sound System 9.3b x64 (mss64.dll) on the host: the 48 imports of as64.exe, with a small software mixer played
// through an AudioToolbox output queue (44.1 kHz stereo float). Ported from ~/mow4mac/runtime/miles.c (the vanilla
// game's mss32.dll, the same 48 functions); the mixer and decoders are unchanged, the bodies follow the x64 convention
// and Miles 9.3's x64 header (AS64 source: third_party/miles-9.3/include/mss.h, packed 1 on Windows: the game reads the
// driver's dsHwnd at +0xf05).
//
// How AS64 hands data to Miles (gem/device/eDeviceSound*.cpp, eDeviceMedia.cpp, gui/eVideoPlayer.cpp):
//   - Music: AIL_open_stream(dig, "/music/main_theme.mp3", 0). Miles reads the file through the game's
//     AIL_set_file_callbacks (open/close/seek/read; the handle is a UINTa), which go to the game's .pak layer. The
//     stream reads the whole file through them and decodes it with AudioFile + ExtAudioFile (MP3, WAV, ...).
//   - Sound effects: the game loads a .wav into its own memory, calls AIL_WAV_info on it and passes the
//     AILSOUNDINFO to AIL_set_sample_info. Formats in sound.pak: PCM 8/16/24-bit and IMA ADPCM (0x11).
//   - Video sound (eVideoPlayer): RIB_find_file_provider("ASI codec", "Input file types", "1.mp3"), then a sample with
//     set_sample_buffer_count(2), set_sample_processor(SP_ASI_DECODER) and per tick, while sample_buffer_available:
//     load_sample_buffer(S, -1, next minimum_sample_buffer_size bytes of the AVI's MP3 stream), start_sample, and
//     sample_ms_position's total (the loaded buffer's length) for its clock. Each buffer is decoded at load (AudioFileStream
//     + AudioConverter, state kept across buffers) and queued; a buffer is free again once the mixer has played it.
//   - Multiplayer voice (eAudioPlayer): init_sample(DIG_F_MONO_16), set_sample_playback_rate, buffers of 16-bit PCM.
//
// Handles: sample i is SBASE + 16*i, its stream (if any) is TBASE + 16*i, so AIL_stream_sample_handle
// gives the stream's own voice (the game sets music volume through it). The game never reads through them; it does
// read the driver (HDIGDRIVER), which is a zeroed block of the header's size.
// AS64MAC_AUDIO_DUMP=<absolute path> also writes the mix to a 16-bit stereo WAV. Self-test: runtime/miles_test.c.
#include <AudioToolbox/AudioToolbox.h>
#include <math.h>
#include <os/lock.h>
#include <pthread.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "hle.h"
#include "host.h"

enum { SMP_FREE = 1, SMP_DONE = 2, SMP_PLAYING = 4, SMP_STOPPED = 8 };
// NBUF: 6 x 23 ms queued (was 3: busy crowd scenes starved the queue and the sound skipped)
enum { RATE = 44100, FRAMES = 1024, NBUF = 6, NV = 512, SBASE = 0x50000, TBASE = 0x58000 };
#define MASTER 0.5f  // output volume (the dump gets the unscaled mix)

typedef struct {
    int used, stream, status, ch, loops;  // loops: 0 = forever
    int16_t *pcm;                          // interleaved, ch = 1 or 2
    uint32_t frames, rate, src_bytes;      // src_bytes: size of the source data (positions are reported in it)
    double pos, factor;
    float vl, vr;
    int is3d;
    float p[3], dmin, dmax;
    float lp, z[2][2];  // low-pass cutoff (fraction of the sample's Nyquist, >= 1: off) and its filter state
    char name[96];
    int nbuf, qn, eod;     // buffered sample: buffer count, decoded buffers queued behind pcm, 0-byte load seen
    int16_t *q[4];
    uint32_t qf[4], last_ms;
    struct Asi *asi;       // MP3 decoder (SP_ASI_DECODER)
    struct Dec *dec;       // stream still being decoded by its thread (pcm holds avail frames so far), or NULL
    uint32_t avail;
} Voice;
static void asi_free(struct Asi *a);

static Voice V[NV];
static os_unfair_lock LOCK = OS_UNFAIR_LOCK_INIT;
static uint64_t CB_OPEN, CB_CLOSE, CB_SEEK, CB_READ;  // the game's file callbacks (AIL_set_file_callbacks)
static AudioQueueRef Q;
static FILE *DUMP;
static uint32_t DUMP_BYTES;
static float LPOS[3], LFACE[3] = {0, 0, 1}, LUP[3] = {0, 1, 0}, ROLLOFF = 1;
static int NO_LPF;  // AS64MAC_AUDIO_NO_LPF=1: skip the low-pass, to A/B it

static Voice *sample(uint64_t h) {
    uint64_t i = (h - SBASE) / 16;
    return h >= SBASE && h < SBASE + 16 * NV && !((h - SBASE) & 15) && V[i].used ? &V[i] : NULL;
}
static Voice *stream(uint64_t h) {
    uint64_t i = (h - TBASE) / 16;
    return h >= TBASE && h < TBASE + 16 * NV && !((h - TBASE) & 15) && V[i].used && V[i].stream ? &V[i] : NULL;
}
static uint32_t voice_new(int is_stream) {
    os_unfair_lock_lock(&LOCK);
    for (int i = 0; i < NV; i++)
        if (!V[i].used) {
            V[i] = (Voice){.used = 1, .stream = is_stream, .status = SMP_DONE, .loops = 1, .factor = 1, .vl = 1, .vr = 1, .ch = 1, .lp = 1};
            os_unfair_lock_unlock(&LOCK);
            return (uint32_t)i;
        }
    os_unfair_lock_unlock(&LOCK);
    static int logged;
    if (!logged++) fprintf(stderr, "[as64mac] miles: all %d sample/stream handles in use (logged once)\n", NV);
    return NV;
}
static void voice_free(Voice *v) {
    os_unfair_lock_lock(&LOCK);
    Voice old = *v;
    *v = (Voice){0};
    os_unfair_lock_unlock(&LOCK);
    free(old.pcm);
    for (int i = 0; i < old.qn; i++) free(old.q[i]);
    asi_free(old.asi);
}
static void set_pcm(Voice *v, int16_t *pcm, uint32_t frames, int ch, uint32_t rate, uint32_t src_bytes) {
    os_unfair_lock_lock(&LOCK);
    int16_t *old = v->pcm;
    v->pcm = pcm, v->frames = frames, v->ch = ch, v->rate = rate, v->src_bytes = src_bytes, v->pos = 0, v->status = SMP_DONE;
    os_unfair_lock_unlock(&LOCK);
    free(old);
}

// ---- mixer ------------------------------------------------------------------------------------------------------
static void gains3d(const Voice *v, float *l, float *r) {
    float d[3] = {v->p[0] - LPOS[0], v->p[1] - LPOS[1], v->p[2] - LPOS[2]};
    float dist = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]), g = 1;
    if (v->dmax > 0 && dist > v->dmax) g = 0;
    else if (dist > v->dmin && v->dmin > 0) g = v->dmin / (v->dmin + ROLLOFF * (dist - v->dmin));
    // Left-handed (Miles/D3D): right = up x face.
    float rt[3] = {LUP[1] * LFACE[2] - LUP[2] * LFACE[1], LUP[2] * LFACE[0] - LUP[0] * LFACE[2], LUP[0] * LFACE[1] - LUP[1] * LFACE[0]};
    float rn = sqrtf(rt[0] * rt[0] + rt[1] * rt[1] + rt[2] * rt[2]);
    float pan = dist > 1e-3f && rn > 1e-6f ? (d[0] * rt[0] + d[1] * rt[1] + d[2] * rt[2]) / (dist * rn) : 0;
    *l *= g * sqrtf((1 - pan) / 2) * 1.41421356f, *r *= g * sqrtf((1 + pan) / 2) * 1.41421356f;
}
// RBJ biquad low-pass (Q = 1/sqrt 2) at fc Hz on the output rate, transposed direct form II.
typedef struct { float b0, b1, b2, a1, a2; } Biquad;
static Biquad lowpass(float fc) {
    float w = 2 * (float)M_PI * fc / RATE, cw = cosf(w), al = sinf(w) * 0.70710678f, a0 = 1 + al;
    return (Biquad){(1 - cw) / 2 / a0, (1 - cw) / a0, (1 - cw) / 2 / a0, -2 * cw / a0, (1 - al) / a0};
}
static float biquad(const Biquad *q, float *z, float x) {
    float y = q->b0 * x + z[0];
    z[0] = q->b1 * x - q->a1 * y + z[1], z[1] = q->b2 * x - q->a2 * y;
    return y;
}
__attribute__((constructor)) static void lowpass_check(void) {  // 1 kHz cutoff: 100 Hz passes, 10 kHz is cut
    float g[2];
    for (int t = 0; t < 2; t++) {
        Biquad q = lowpass(1000);
        float z[2] = {0}, peak = 0;
        for (int k = 0; k < RATE / 10; k++) {
            float y = biquad(&q, z, sinf(2 * (float)M_PI * (t ? 10000 : 100) * k / RATE));
            if (k > RATE / 20 && fabsf(y) > peak) peak = fabsf(y);
        }
        g[t] = peak;
    }
    if (g[0] < 0.95f || g[0] > 1.05f || g[1] > 0.02f) { fprintf(stderr, "miles low-pass self-check failed (%g, %g)\n", g[0], g[1]); abort(); }
}
static void mix(float *out, int n) {
    memset(out, 0, sizeof(float) * 2 * n);
    os_unfair_lock_lock(&LOCK);
    for (int i = 0; i < NV; i++) {
        Voice *v = &V[i];
        if (!v->used || v->status != SMP_PLAYING || !v->pcm || !v->frames) continue;
        float gl = v->vl, gr = v->vr;
        if (v->is3d) gains3d(v, &gl, &gr);
        double step = v->rate * v->factor / RATE;
        // Miles' cutoff is a fraction of the sample's Nyquist (the game sends min(k / distance, 1)).
        int lpf = v->lp < 1 && !NO_LPF;
        float fc = v->lp * (float)(v->rate * v->factor) / 2;
        Biquad q = lowpass(fc < 10 ? 10 : fc > 0.45f * RATE ? 0.45f * RATE : fc);
        for (int k = 0; k < n; k++) {
            uint32_t f = (uint32_t)v->pos;
            if (f >= v->frames && v->nbuf) {  // buffered: on to the next loaded buffer; none left = starved, done
                free(v->pcm), v->pos -= v->frames, v->pcm = NULL, v->frames = 0;
                if (!v->qn) { v->status = SMP_DONE, v->pos = 0; break; }
                v->pcm = v->q[0], v->frames = v->qf[0], v->qn--;
                memmove(v->q, v->q + 1, sizeof v->q[0] * v->qn), memmove(v->qf, v->qf + 1, sizeof v->qf[0] * v->qn);
                f = (uint32_t)v->pos;
            }
            if (v->dec && f + 1 >= v->avail) break;  // the stream's decoder is behind (it runs ~100x real time)
            if (f >= v->frames) {
                if (v->loops != 1) { v->pos -= v->frames, f = (uint32_t)v->pos; if (v->loops > 1) v->loops--; }
                else { v->status = SMP_DONE, v->pos = 0; break; }
            }
            uint32_t g = f + 1 < v->frames ? f + 1 : (v->loops != 1 ? 0 : f);
            float t = (float)(v->pos - f);
            const int16_t *a = v->pcm + f * v->ch, *b = v->pcm + g * v->ch;
            float sl = (a[0] + (b[0] - a[0]) * t) * (1 / 32768.f);
            float sr = v->ch == 2 ? (a[1] + (b[1] - a[1]) * t) * (1 / 32768.f) : sl;
            if (lpf) sl = biquad(&q, v->z[0], sl), sr = v->ch == 2 ? biquad(&q, v->z[1], sr) : sl;
            out[2 * k] += sl * gl, out[2 * k + 1] += sr * gr;
            v->pos += step;
        }
    }
    os_unfair_lock_unlock(&LOCK);
    for (int k = 0; k < 2 * n; k++) out[k] = out[k] > 1 ? 1 : out[k] < -1 ? -1 : out[k];
}
static void dump(const float *buf, int n) {
    int16_t s[2 * FRAMES];
    for (int k = 0; k < 2 * n; k++) s[k] = (int16_t)lrintf(buf[k] * 32767);
    fwrite(s, 4, (size_t)n, DUMP);
    DUMP_BYTES += 4 * (uint32_t)n;
    uint32_t riff = 36 + DUMP_BYTES;
    fseek(DUMP, 4, SEEK_SET), fwrite(&riff, 4, 1, DUMP);  // keep the header valid: the run is killed, not exited
    fseek(DUMP, 40, SEEK_SET), fwrite(&DUMP_BYTES, 4, 1, DUMP);
    fseek(DUMP, 0, SEEK_END), fflush(DUMP);
}
// Between AIL_close_digital_driver and the next open the queue keeps running and plays silence (no mix, no dump):
// stopping/disposing and recreating it synchronously blocked the game thread 1.7-2.5 s (Bluetooth output, 2026-11-17).
static volatile int CLOSED;
static void on_buffer(void *u, AudioQueueRef q, AudioQueueBufferRef b) {
    (void)u;
    static int qos;
    if (!qos++) pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);  // the queue's thread: ahead of the game's workers
    static double last, worst;
    static int late;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    double now = ts.tv_sec + ts.tv_nsec * 1e-9, gap = last ? now - last : 0;
    last = now;
    if (gap > (NBUF - 1) * (double)FRAMES / RATE) {  // nearly a whole queue between callbacks: it ran dry (a skip)
        late++;
        if (gap > worst) worst = gap;
        if (late == 1 || late % 50 == 0) fprintf(stderr, "[as64mac] miles: audio queue starved %d times (worst gap %.0f ms)\n", late, worst * 1e3);
    }
    float *f = b->mAudioData;
    if (CLOSED) memset(f, 0, FRAMES * 8);
    else {
        mix(f, FRAMES);
        if (DUMP) dump(f, FRAMES);
    }
    b->mAudioDataByteSize = FRAMES * 8;
    AudioQueueEnqueueBuffer(q, b, 0, NULL);
}
static double up_s(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) * 1e-9; }  // = CACurrentMediaTime (d3d11.m stall lines)
static void output_start(void) {
    if (Q) return;
    double t0 = up_s();
    const char *p = getenv("AS64MAC_AUDIO_DUMP"), *nl = getenv("AS64MAC_AUDIO_NO_LPF");
    NO_LPF = nl && *nl == '1';
    if (p && *p && !DUMP && (DUMP = fopen(p, "wb"))) {
        uint8_t h[44] = "RIFF\0\0\0\0WAVEfmt \x10\0\0\0\x01\0\x02\0\x44\xac\0\0\x10\xb1\x02\0\x04\0\x10\0data";
        fwrite(h, 1, 44, DUMP);
        fprintf(stderr, "[as64mac] miles: dumping the mix to %s\n", p);
    }
    AudioStreamBasicDescription f = {.mSampleRate = RATE, .mFormatID = kAudioFormatLinearPCM,
        .mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked, .mBytesPerPacket = 8, .mFramesPerPacket = 1,
        .mBytesPerFrame = 8, .mChannelsPerFrame = 2, .mBitsPerChannel = 32};
    OSStatus e = AudioQueueNewOutput(&f, on_buffer, NULL, NULL, NULL, 0, &Q);
    if (e) { fprintf(stderr, "[as64mac] miles: AudioQueueNewOutput failed (%d)\n", (int)e); Q = NULL; return; }
    AudioQueueSetParameter(Q, kAudioQueueParam_Volume, MASTER);
    for (int i = 0; i < NBUF; i++) {
        AudioQueueBufferRef b;
        if (!AudioQueueAllocateBuffer(Q, FRAMES * 8, &b)) on_buffer(NULL, Q, b);
    }
    double t1 = up_s();
    e = AudioQueueStart(Q, NULL);
    fprintf(stderr, "[as64mac] miles: output %d Hz stereo float, AudioQueueStart=%d (up %.2f: new+buffers %.3f s, start %.3f s)\n", RATE, (int)e,
            t0, t1 - t0, up_s() - t1);
}

// ---- decoding -----------------------------------------------------------------------------------------------------
typedef struct { const uint8_t *p; uint32_t n; } Mem;
static OSStatus mem_read(void *u, SInt64 pos, UInt32 n, void *buf, UInt32 *got) {
    Mem *m = u;
    if (pos >= m->n) { *got = 0; return noErr; }
    if (pos + n > m->n) n = m->n - (UInt32)pos;
    memcpy(buf, m->p + pos, n), *got = n;
    return noErr;
}
static SInt64 mem_size(void *u) { return ((Mem *)u)->n; }

// Any file AudioToolbox reads (MP3, WAV, ...) -> 16-bit interleaved PCM at the file's rate, 1 or 2 channels, a piece
// at a time (a stream's first seconds at open, the rest on its own thread: stream_decoder).
typedef struct Dec {
    Mem m;
    uint8_t *file;  // the file's bytes (m reads them), freed with the decoder
    AudioFileID af;
    ExtAudioFileRef ef;
    int ch;
    uint32_t rate, cap;  // cap: frames allocated in the voice's pcm
    Voice *v;
} Dec;
static void dec_free(Dec *d) {
    if (d->ef) ExtAudioFileDispose(d->ef);
    if (d->af) AudioFileClose(d->af);
    free(d->file), free(d);
}
// Takes the file; the total length in frames (an estimate, 0 if unknown) in *len.
static Dec *dec_open(uint8_t *file, uint32_t n, AudioFileTypeID hint, uint32_t *len) {
    Dec *d = calloc(1, sizeof *d);
    d->file = file, d->m = (Mem){file, n};
    if (AudioFileOpenWithCallbacks(&d->m, mem_read, NULL, mem_size, NULL, hint, &d->af)) { d->af = NULL; dec_free(d); return NULL; }
    if (ExtAudioFileWrapAudioFileID(d->af, false, &d->ef)) { d->ef = NULL; dec_free(d); return NULL; }
    AudioStreamBasicDescription in;
    UInt32 sz = sizeof in;
    ExtAudioFileGetProperty(d->ef, kExtAudioFileProperty_FileDataFormat, &sz, &in);
    int c = d->ch = in.mChannelsPerFrame >= 2 ? 2 : 1;
    d->rate = (uint32_t)in.mSampleRate;
    AudioStreamBasicDescription out = {.mSampleRate = in.mSampleRate, .mFormatID = kAudioFormatLinearPCM,
        .mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked, .mBytesPerPacket = 2 * c,
        .mFramesPerPacket = 1, .mBytesPerFrame = 2 * c, .mChannelsPerFrame = c, .mBitsPerChannel = 16};
    ExtAudioFileSetProperty(d->ef, kExtAudioFileProperty_ClientDataFormat, sizeof out, &out);
    SInt64 l = 0;
    sz = sizeof l;
    ExtAudioFileGetProperty(d->ef, kExtAudioFileProperty_FileLengthFrames, &sz, &l);
    *len = l > 0 && l < (1 << 30) ? (uint32_t)l : 0;
    return d;
}
static uint32_t dec_read(Dec *d, int16_t *dst, uint32_t max) {  // up to max frames; 0 at the end (or an error)
    uint32_t have = 0;
    while (have < max) {
        AudioBufferList bl = {1, {{(UInt32)d->ch, (max - have) * 2 * d->ch, dst + have * d->ch}}};
        UInt32 got = max - have;
        if (ExtAudioFileRead(d->ef, &got, &bl) || !got) break;
        have += got;
    }
    return have;
}
// The rest of a stream, appended to its voice's pcm under LOCK (the mixer waits at avail). Ends early when the
// stream is closed meanwhile (v->dec no longer this decoder).
static void *stream_decoder(void *u) {
    Dec *d = u;
    enum { PIECE = 1 << 16 };
    int16_t *tmp = malloc((size_t)PIECE * 2 * d->ch);
    for (;;) {
        uint32_t got = dec_read(d, tmp, PIECE);
        os_unfair_lock_lock(&LOCK);
        Voice *v = d->v;
        int mine = v->dec == d;
        if (mine && got) {
            if (v->avail + got > d->cap) v->pcm = realloc(v->pcm, (size_t)(d->cap = (v->avail + got) * 2) * 2 * d->ch);  // the length was an estimate
            memcpy(v->pcm + (size_t)v->avail * d->ch, tmp, (size_t)got * 2 * d->ch);
            v->avail += got;
            if (v->avail > v->frames) v->frames = v->avail;
        }
        if (mine && !got) v->frames = v->avail, v->dec = NULL;  // done: the exact length
        os_unfair_lock_unlock(&LOCK);
        if (!mine || !got) break;
    }
    free(tmp);
    dec_free(d);
    return NULL;
}

// Microsoft IMA ADPCM (format 0x11), 4-bit, 1 or 2 channels.
static const int16_t IMA_STEP[89] = {7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66,
    73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724,
    796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
    5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
static const int8_t IMA_IDX[16] = {-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8};
static int16_t ima_nibble(int *pred, int *idx, int nib) {
    int step = IMA_STEP[*idx], d = step >> 3;
    if (nib & 1) d += step >> 2;
    if (nib & 2) d += step >> 1;
    if (nib & 4) d += step;
    *pred += nib & 8 ? -d : d;
    *pred = *pred > 32767 ? 32767 : *pred < -32768 ? -32768 : *pred;
    *idx += IMA_IDX[nib];
    *idx = *idx < 0 ? 0 : *idx > 88 ? 88 : *idx;
    return (int16_t)*pred;
}
static int16_t *decode_ima(const uint8_t *p, uint32_t n, int ch, uint32_t block, uint32_t *frames) {
    if (block <= 4u * ch) return NULL;
    uint32_t per = (block - 4 * ch) * 2 / ch + 1, nb = (n + block - 1) / block;
    int16_t *out = malloc((size_t)nb * per * ch * 2);
    uint32_t have = 0;
    for (uint32_t off = 0; off + 4 * ch < n; off += block) {
        const uint8_t *b = p + off;
        uint32_t len = n - off < block ? n - off : block;
        int pred[2], idx[2];
        for (int c = 0; c < ch; c++) {
            pred[c] = (int16_t)(b[4 * c] | b[4 * c + 1] << 8), idx[c] = b[4 * c + 2] > 88 ? 88 : b[4 * c + 2];
            out[have * ch + c] = (int16_t)pred[c];
        }
        uint32_t f = 1;
        // After the headers: per channel, 4 bytes = 8 samples, channels interleaved by 4-byte groups.
        for (uint32_t q = 4 * ch; q + 4 * ch <= len; q += 4 * ch, f += 8)
            for (int c = 0; c < ch; c++)
                for (int k = 0; k < 8; k++) {
                    int byte = b[q + 4 * c + k / 2];
                    out[(have + f + k) * ch + c] = ima_nibble(&pred[c], &idx[c], k & 1 ? byte >> 4 : byte & 15);
                }
        have += f;
    }
    *frames = have;
    return out;
}
// ASI MP3 decoder for buffered samples: bytes in any split -> 16-bit PCM, decoder state kept between buffers.
typedef struct Asi {
    AudioFileStreamID fs;
    AudioConverterRef conv;
    AudioStreamBasicDescription in;
    int ch;
    int16_t *out;  // frames decoded from the bytes being parsed
    uint32_t nout, cap;
} Asi;
typedef struct { const void *data; UInt32 n, bytes, ch; AudioStreamPacketDescription *pd; } Feed;
enum { NO_MORE_INPUT = 'nomo' };  // the input proc's "nothing more for now": unlike 0 packets it is not end of stream
static OSStatus asi_feed(AudioConverterRef cv, UInt32 *np, AudioBufferList *bl, AudioStreamPacketDescription **pd, void *u) {
    (void)cv;
    Feed *f = u;
    if (!f->n) { *np = 0; return NO_MORE_INPUT; }
    *np = f->n, bl->mBuffers[0] = (AudioBuffer){f->ch, f->bytes, (void *)f->data};
    if (pd) *pd = f->pd;
    f->n = 0;
    return noErr;
}
static void asi_prop(void *u, AudioFileStreamID fs, AudioFileStreamPropertyID id, AudioFileStreamPropertyFlags *fl) {
    (void)fl;
    Asi *a = u;
    UInt32 sz = sizeof a->in;
    if (id != kAudioFileStreamProperty_DataFormat || a->conv || AudioFileStreamGetProperty(fs, id, &sz, &a->in)) return;
    a->ch = a->in.mChannelsPerFrame >= 2 ? 2 : 1;
    AudioStreamBasicDescription o = {.mSampleRate = a->in.mSampleRate, .mFormatID = kAudioFormatLinearPCM,
        .mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked, .mBytesPerPacket = 2 * a->ch,
        .mFramesPerPacket = 1, .mBytesPerFrame = 2 * a->ch, .mChannelsPerFrame = a->ch, .mBitsPerChannel = 16};
    if (AudioConverterNew(&a->in, &o, &a->conv)) a->conv = NULL;
}
static void asi_packets(void *u, UInt32 bytes, UInt32 n, const void *data, AudioStreamPacketDescription *pd) {
    Asi *a = u;
    if (!a->conv) return;
    Feed f = {data, n, bytes, (UInt32)a->in.mChannelsPerFrame, pd};
    for (;;) {
        uint32_t want = n * (a->in.mFramesPerPacket ? a->in.mFramesPerPacket : 1152) + 4096;
        if (a->cap - a->nout < want) a->out = realloc(a->out, (size_t)(a->cap = a->nout + 2 * want) * 2 * a->ch);
        UInt32 got = a->cap - a->nout;
        AudioBufferList bl = {1, {{(UInt32)a->ch, got * 2 * a->ch, a->out + a->nout * a->ch}}};
        OSStatus e = AudioConverterFillComplexBuffer(a->conv, asi_feed, &f, &got, &bl, NULL);
        a->nout += got;
        if (e || !got) break;
    }
}
static Asi *asi_new(void) {
    Asi *a = calloc(1, sizeof *a);
    if (AudioFileStreamOpen(a, asi_prop, asi_packets, kAudioFileMP3Type, &a->fs)) { free(a); return NULL; }
    return a;
}
static void asi_free(Asi *a) {
    if (!a) return;
    AudioFileStreamClose(a->fs);
    if (a->conv) AudioConverterDispose(a->conv);
    free(a->out), free(a);
}
// Decodes n more bytes; returns the PCM they completed (caller frees) and its frame count, channels, rate.
static int16_t *asi_decode(Asi *a, const uint8_t *p, uint32_t n, uint32_t *frames, int *ch, uint32_t *rate) {
    a->nout = 0;
    AudioFileStreamParseBytes(a->fs, n, p, 0);
    *frames = a->nout, *ch = a->ch, *rate = (uint32_t)a->in.mSampleRate;
    int16_t *pcm = a->out;
    a->out = NULL, a->cap = a->nout = 0;
    if (!*frames) free(pcm), pcm = NULL;
    return pcm;
}

// PCM 8 (unsigned), 16, 24-bit -> 16-bit.
static int16_t *decode_pcm(const uint8_t *p, uint32_t n, int ch, int bits, uint32_t *frames) {
    int bps = bits / 8;
    if (bps < 1 || bps > 3) return NULL;
    uint32_t cnt = n / bps;
    int16_t *out = malloc((size_t)cnt * 2 + 2);
    for (uint32_t i = 0; i < cnt; i++)
        out[i] = bps == 1 ? (int16_t)((p[i] - 128) << 8) : (int16_t)(p[i * bps + bps - 2] | p[i * bps + bps - 1] << 8);
    *frames = cnt / ch;
    return out;
}

// ---- system -------------------------------------------------------------------------------------------------------
enum { DIG_DRIVER_SIZE = 5493 };  // sizeof(DIG_DRIVER) in the x64 header; dsHwnd (+0xf05) stays 0: the game only logs it
static uint8_t DIG[DIG_DRIVER_SIZE + 3];
HOST(mss64, AIL_startup) { ret_i32(c, 1); }
HOST(mss64, AIL_shutdown) {}
HOST(mss64, AIL_last_error) { static char none[1]; ret_i64(c, (uint64_t)(uintptr_t)none); }
HOST(mss64, AIL_set_redist_directory) { ret_i64(c, ARG(0)); }  // ("*mss"): no providers are loaded from it
HOST(mss64, AIL_set_file_callbacks) { CB_OPEN = ARG(0), CB_CLOSE = ARG(1), CB_SEEK = ARG(2), CB_READ = ARG(3); }
// (frequency, bits, channel_spec, flags) -> HDIGDRIVER
HOST(mss64, AIL_open_digital_driver) {
    fprintf(stderr, "[as64mac] miles: AIL_open_digital_driver(%u Hz, %u bits, spec %u, flags %#x)\n", (uint32_t)ARG(0), (uint32_t)ARG(1),
            (uint32_t)ARG(2), (uint32_t)ARG(3));
    CLOSED = 0;
    output_start();
    ret_i64(c, (uint64_t)(uintptr_t)DIG);
}
HOST(mss64, AIL_close_digital_driver) {
    CLOSED = 1;  // the queue stays (see on_buffer)
    fprintf(stderr, "[as64mac] miles: AIL_close_digital_driver (up %.2f): output silenced, queue kept\n", up_s());
}
// (dig, name, before_value, new_value, after_value): the game asks "Maximum supported samples" (an S32) and keeps
// value - 4 voices for its pool.
HOST(mss64, AIL_output_filter_driver_property) {
    if (ARG(2) && ARG_STR(1) && !strcmp(ARG_STR(1), "Maximum supported samples")) { wr32(ARG(2), 64); ret_i32(c, 1); }
    else ret_i32(c, 0);
}
HOST(mss64, AIL_mem_alloc_lock_info) { ret_i64(c, (uint64_t)(uintptr_t)malloc(ARG(0) ? ARG(0) : 1)); }  // (size, file, line)
HOST(mss64, AIL_mem_free_lock) { free(ARG_PTR(0)); }
// (interface, property, file name): the only ASI codec here decodes MP3.
enum { ASI_MP3 = 0x4f100 };
HOST(mss64, RIB_find_file_provider) {
    const char *itf = ARG_STR(0), *f = ARG_STR(2), *ext = f ? strrchr(f, '.') : NULL;
    ret_i64(c, itf && !strcmp(itf, "ASI codec") && ext && !strcasecmp(ext, ".mp3") ? ASI_MP3 : 0);
}

// ---- 3D (floats in xmm by argument slot) --------------------------------------------------------------------------
// (dig, meters per world unit). As in DirectSound 3D, positions and min/max distances share the world unit, so the
// distance rolloff does not depend on it; Miles uses it for Doppler, which the game never asks for (no velocities).
HOST(mss64, AIL_set_3D_distance_factor) {
    static float last = -1;
    if (ARG_F32(1) != last) fprintf(stderr, "[as64mac] miles: 3D distance factor %g (Doppler only: not applied)\n", last = ARG_F32(1));
}
HOST(mss64, AIL_set_3D_rolloff_factor) {
    if (ARG_F32(1) != ROLLOFF) fprintf(stderr, "[as64mac] miles: 3D rolloff factor %g\n", ARG_F32(1));
    ROLLOFF = ARG_F32(1);
}
HOST(mss64, AIL_set_listener_3D_position) { for (int i = 0; i < 3; i++) LPOS[i] = ARG_F32(1 + i); }
HOST(mss64, AIL_set_listener_3D_orientation) {  // (dig, face x y z, up x y z): slots 4-6 on the stack
    for (int i = 0; i < 3; i++) LFACE[i] = ARG_F32(1 + i), LUP[i] = ARG_F32(4 + i);
}
HOST(mss64, AIL_set_sample_3D_position) {
    Voice *v = sample(ARG(0));
    if (v) { for (int i = 0; i < 3; i++) v->p[i] = ARG_F32(1 + i); v->is3d = 1; }
}
HOST(mss64, AIL_set_sample_3D_distances) {  // (S, max, min, auto_wet)
    Voice *v = sample(ARG(0));
    if (v) v->dmax = ARG_F32(1), v->dmin = ARG_F32(2), v->is3d = 1;
}

// ---- samples ------------------------------------------------------------------------------------------------------
HOST(mss64, AIL_allocate_sample_handle) {
    uint32_t i = voice_new(0);
    ret_i64(c, i < NV ? SBASE + 16 * i : 0);
}
HOST(mss64, AIL_release_sample_handle) { Voice *v = sample(ARG(0)); if (v && !v->stream) voice_free(v); }
HOST(mss64, AIL_init_sample) {  // (S, format): DIG_F_STEREO_MASK = 2
    Voice *v = sample(ARG(0));
    if (v) set_pcm(v, NULL, 0, ARG(1) & 2 ? 2 : 1, 22050, 0);
    ret_i32(c, v != NULL);
}
// AILSOUNDINFO (x64, packed 1): S32 format @0, void* data_ptr @4, U32 data_len @12, rate @16, S32 bits @20,
// channels @24, U32 channel_mask @28, samples @32, block_size @36, void* initial_ptr @40; 48 bytes.
enum { SI_FORMAT = 0, SI_DATA = 4, SI_LEN = 12, SI_RATE = 16, SI_BITS = 20, SI_CH = 24, SI_MASK = 28, SI_SAMPLES = 32, SI_BLOCK = 36, SI_INITIAL = 40 };
static uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
// AIL_WAV_info(WAV image, AILSOUNDINFO *) -> 1, or 0 when it isn't a RIFF WAVE with "fmt " and "data"
HOST(mss64, AIL_WAV_info) {
    const uint8_t *d = ARG_PTR(0), *fmt = NULL, *data = NULL;
    uint8_t *info = ARG_PTR(1);
    uint32_t dlen = 0, fact = 0;
    if (!d || !info || memcmp(d, "RIFF", 4) || memcmp(d + 8, "WAVE", 4)) return ret_i32(c, 0);
    const uint8_t *end = d + 8 + get32(d + 4);
    for (const uint8_t *p = d + 12; p + 8 <= end; p += 8 + ((get32(p + 4) + 1) & ~1u)) {
        if (!memcmp(p, "fmt ", 4)) fmt = p + 8;
        else if (!memcmp(p, "fact", 4)) fact = get32(p + 8);
        else if (!memcmp(p, "data", 4)) { data = p + 8, dlen = get32(p + 4); break; }
    }
    if (!fmt || !data) return ret_i32(c, 0);
    uint32_t tag = fmt[0] | fmt[1] << 8, ch = fmt[2] | fmt[3] << 8, rate = get32(fmt + 4), block = fmt[12] | fmt[13] << 8,
             bits = fmt[14] | fmt[15] << 8;
    uint32_t samples = tag == 1 ? dlen / (ch * bits / 8 ? ch * bits / 8 : 1)
                     : fact ? fact : block > 4 * ch ? dlen / block * ((block - 4 * ch) * 2 / ch + 1) : 0;
    memset(info, 0, 48);
    put32(info + SI_FORMAT, tag), put64(info + SI_DATA, (uint64_t)(uintptr_t)data), put32(info + SI_LEN, dlen), put32(info + SI_RATE, rate);
    put32(info + SI_BITS, bits), put32(info + SI_CH, ch), put32(info + SI_SAMPLES, samples), put32(info + SI_BLOCK, block);
    put64(info + SI_INITIAL, (uint64_t)(uintptr_t)data);  // channel_mask stays 0: the game reads only samples, and hands the rest back below
    ret_i32(c, 1);
}
HOST(mss64, AIL_set_sample_info) {
    Voice *v = sample(ARG(0));
    const uint8_t *info = ARG_PTR(1);
    if (!v || !info) return ret_i32(c, 0);
    uint64_t data;
    memcpy(&data, info + SI_DATA, 8);
    uint32_t tag = get32(info + SI_FORMAT), len = get32(info + SI_LEN), rate = get32(info + SI_RATE), frames = 0;
    int bits = (int)get32(info + SI_BITS), ch = get32(info + SI_CH) >= 2 ? 2 : 1;
    const uint8_t *p = (const uint8_t *)(uintptr_t)data;
    int16_t *pcm = !p ? NULL : tag == 1 ? decode_pcm(p, len, ch, bits, &frames) : tag == 0x11 ? decode_ima(p, len, ch, get32(info + SI_BLOCK), &frames) : NULL;
    static int logged;
    if (!pcm) fprintf(stderr, "[as64mac] miles: sample format %#x (%d ch, %d bits) not decoded\n", tag, ch, bits);
    else if (logged++ < 200)  // the game names no file here: format, size and length only
        fprintf(stderr, "[as64mac] miles: sample %#llx: format %#x, %d ch, %d bits, %u Hz, %u bytes, %.2f s\n", (unsigned long long)ARG(0), tag, ch,
                bits, rate, len, rate ? (double)frames / rate : 0);
    set_pcm(v, pcm, frames, ch, rate, len);
    ret_i32(c, pcm != NULL);
}
// The video player passes the first MP3 bytes here before set_sample_processor; the decoder reads the format from the
// buffers themselves, so the address is not kept.
HOST(mss64, AIL_set_sample_address) {}
// (S, stage, provider) -> the old provider: SP_ASI_DECODER (0) with our MP3 provider makes S decode what
// load_sample_buffer gets.
HOST(mss64, AIL_set_sample_processor) {
    Voice *v = sample(ARG(0));
    uint64_t old = v && v->asi ? ASI_MP3 : 0;
    if (v && (uint32_t)ARG(1) == 0) {
        asi_free(v->asi);
        v->asi = ARG(2) == ASI_MP3 ? asi_new() : NULL;
    }
    ret_i64(c, old);
}
// (S, index (-1: next free), data, bytes; 0 bytes = end of data) -> S32. The data is decoded now, so the game may reuse it.
HOST(mss64, AIL_load_sample_buffer) {
    Voice *v = sample(ARG(0));
    uint32_t n = (uint32_t)ARG(3), frames = 0, rate = 0;
    ret_i32(c, 0);
    if (!v) return;
    if (!n) { v->eod = 1, v->last_ms = 0; return; }  // end of data: no buffer is offered again (see below)
    int ch = v->ch;
    int16_t *pcm = v->asi ? asi_decode(v->asi, ARG_PTR(2), n, &frames, &ch, &rate) : decode_pcm(ARG_PTR(2), n, v->ch, 16, &frames);
    if (!v->asi) rate = v->rate;
    v->last_ms = rate ? (uint32_t)((uint64_t)frames * 1000 / rate) : 0;
    if (!pcm) return;
    static int asi_logged;
    if (v->asi && !v->pcm && !v->qn && asi_logged++ < 20)
        fprintf(stderr, "[as64mac] miles: ASI MP3 sample %#llx: %u Hz, %d ch, %u frames from %u bytes\n", (unsigned long long)ARG(0), rate, ch, frames, n);
    os_unfair_lock_lock(&LOCK);
    if (rate) v->rate = rate;
    v->ch = ch, v->eod = 0, v->src_bytes = 0;
    if (!v->pcm) v->pcm = pcm, v->frames = frames, v->pos = 0;
    else if (v->qn < 4) v->q[v->qn] = pcm, v->qf[v->qn++] = frames, pcm = NULL;
    os_unfair_lock_unlock(&LOCK);
    if (pcm && v->pcm != pcm) free(pcm);  // queue full: the game loads only when a buffer is available
}
// Buffers the game may load: the count minus those still queued or playing.
HOST(mss64, AIL_sample_buffer_available) {
    Voice *v = sample(ARG(0));
    os_unfair_lock_lock(&LOCK);
    // After the end-of-data load none: the video player's clock then runs on wall time instead of adding buffers.
    int busy = v ? (v->pcm != NULL) + v->qn : 0, n = v && !v->eod && v->nbuf > busy ? v->nbuf - busy : 0;
    os_unfair_lock_unlock(&LOCK);
    ret_i32(c, (uint32_t)n);
}
HOST(mss64, AIL_set_sample_buffer_count) {
    Voice *v = sample(ARG(0));
    int32_t n = (int32_t)ARG(1);
    if (v) v->nbuf = n > 4 ? 4 : n < 0 ? 0 : n;
    ret_i32(c, (uint32_t)n);
}
// (dig, rate, format): bytes per buffer; the video player loads this many MP3 bytes (4096 = ~0.26 s at 128 kbit/s).
HOST(mss64, AIL_minimum_sample_buffer_size) { ret_i32(c, 4096); }
static void set_status(Voice *v, int s, int rewind) {
    os_unfair_lock_lock(&LOCK);
    if (rewind) v->pos = 0, memset(v->z, 0, sizeof v->z);
    v->status = s == SMP_PLAYING && !v->pcm ? SMP_DONE : s;
    os_unfair_lock_unlock(&LOCK);
}
// The video player calls it after every load_sample_buffer: a buffered sample that is playing keeps its position.
HOST(mss64, AIL_start_sample) {
    Voice *v = sample(ARG(0));
    if (v) set_status(v, SMP_PLAYING, !(v->nbuf && v->status == SMP_PLAYING));
}
HOST(mss64, AIL_stop_sample) { Voice *v = sample(ARG(0)); if (v && v->status == SMP_PLAYING) set_status(v, SMP_STOPPED, 0); }
HOST(mss64, AIL_end_sample) { Voice *v = sample(ARG(0)); if (v) set_status(v, SMP_DONE, 1); }
HOST(mss64, AIL_sample_status) { Voice *v = sample(ARG(0)); ret_i32(c, v ? (uint32_t)v->status : SMP_FREE); }
static uint32_t byte_pos(const Voice *v) { return v->frames ? (uint32_t)((double)v->pos / v->frames * v->src_bytes) : 0; }
static uint32_t ms(const Voice *v, double frames) { return v->rate ? (uint32_t)(frames * 1000 / v->rate) : 0; }
HOST(mss64, AIL_sample_position) { Voice *v = sample(ARG(0)); ret_i32(c, v ? byte_pos(v) : 0); }
HOST(mss64, AIL_sample_ms_position) {  // (S, S32 *total_ms, S32 *current_ms)
    Voice *v = sample(ARG(0));
    if (ARG(1)) wr32(ARG(1), v ? v->nbuf ? v->last_ms : ms(v, v->frames) : 0);  // buffered: the last loaded buffer
    if (ARG(2)) wr32(ARG(2), v ? ms(v, v->pos) : 0);
}
HOST(mss64, AIL_set_sample_loop_count) { Voice *v = sample(ARG(0)); if (v) v->loops = (int32_t)ARG(1); }
HOST(mss64, AIL_set_sample_volume_levels) {  // (S, left, right)
    Voice *v = sample(ARG(0));
    if (v) v->vl = ARG_F32(1), v->vr = ARG_F32(2);
}
HOST(mss64, AIL_set_sample_playback_rate) { Voice *v = sample(ARG(0)); if (v && (int32_t)ARG(1) > 0) v->rate = (uint32_t)ARG(1); }
HOST(mss64, AIL_set_sample_playback_rate_factor) {
    Voice *v = sample(ARG(0));
    if (v && ARG_F32(1) > 0) v->factor = ARG_F32(1);
}
// (S, channel (-1: all), cutoff as a fraction of the sample's Nyquist, 1 = off). shortcut: one cutoff for all
// channels; the game only sends -1.
HOST(mss64, AIL_set_sample_low_pass_cut_off) {
    Voice *v = sample(ARG(0));
    float f = ARG_F32(2);
    static int logged;
    if (logged++ < 12) fprintf(stderr, "[as64mac] miles: sample %#llx low-pass cutoff %g (channel %d)\n", (unsigned long long)ARG(0), f, (int32_t)ARG(1));
    if (v) v->lp = f;
}

// ---- streams ------------------------------------------------------------------------------------------------------
// AIL_open_stream(dig, filename, stream_mem): the whole file is read through the game's file callbacks
// (open(name, UINTa *handle) -> U32, seek(handle, S32, type) -> S32 position, read(handle, buffer, U32) -> U32,
// close(handle)), its first 2 s decoded here and the rest by stream_decoder (decoding a 7-min MP3 at open stalled the
// game ~1 s).
HOST(mss64, AIL_open_stream) {
    const char *name = ARG_STR(1);
    if (!name || !CB_OPEN) return ret_i64(c, 0);
    double t0 = up_s();
    uint64_t h = 0;
    uint32_t size = 0;
    uint64_t a[3] = {(uint64_t)(uintptr_t)name, (uint64_t)(uintptr_t)&h};
    uint8_t *file = NULL;
    if ((uint32_t)call_guest(c, CB_OPEN, 2, a) && h) {
        a[0] = h, a[1] = 0, a[2] = 2;  // AIL_FILE_SEEK_END
        int32_t end = (int32_t)call_guest(c, CB_SEEK, 3, a);
        size = end > 0 ? (uint32_t)end : 0;
        a[2] = 0;
        call_guest(c, CB_SEEK, 3, a);
        file = malloc(size ? size : 1);
        uint32_t have = 0;
        while (have < size) {
            enum { CHUNK = 1 << 20 };
            a[0] = h, a[1] = (uint64_t)(uintptr_t)(file + have), a[2] = size - have < CHUNK ? size - have : CHUNK;
            uint32_t got = (uint32_t)call_guest(c, CB_READ, 3, a);
            if (!got || got > a[2]) break;
            have += got;
        }
        size = have;
        a[0] = h;
        call_guest(c, CB_CLOSE, 1, a);
    }
    const char *ext = strrchr(name, '.');
    AudioFileTypeID hint = ext && !strcasecmp(ext, ".mp3") ? kAudioFileMP3Type : ext && !strcasecmp(ext, ".wav") ? kAudioFileWAVEType : 0;
    uint32_t frames = 0, rate = 0, len = 0;
    int ch = 0;
    double t1 = up_s();
    Dec *d = file && size ? dec_open(file, size, hint, &len) : (free(file), NULL);
    int16_t *pcm = NULL;
    if (d) {
        ch = d->ch, rate = d->rate, d->cap = len ? len + 4096 : 2 * RATE;
        pcm = malloc((size_t)d->cap * 2 * ch);
        frames = dec_read(d, pcm, 2 * RATE < d->cap ? 2 * RATE : d->cap);
        if (!frames) free(pcm), pcm = NULL, dec_free(d), d = NULL;
        else if (frames < (2 * RATE < d->cap ? 2 * RATE : d->cap)) dec_free(d), d = NULL;  // all of it already
    }
    uint32_t i = pcm ? voice_new(1) : NV;
    if (i == NV) {
        if (d) dec_free(d);
        free(pcm);
        fprintf(stderr, "[as64mac] miles: AIL_open_stream(%s): %u bytes, not decoded\n", name, size);
        return ret_i64(c, 0);
    }
    set_pcm(&V[i], pcm, d && len > frames ? len : frames, ch, rate, size);
    snprintf(V[i].name, sizeof V[i].name, "%s", name);
    if (d) {
        pthread_t th;
        os_unfair_lock_lock(&LOCK);
        V[i].avail = frames, V[i].dec = d, d->v = &V[i];
        os_unfair_lock_unlock(&LOCK);
        if (pthread_create(&th, NULL, stream_decoder, d)) stream_decoder(d);  // no thread: decode the rest here
        else pthread_detach(th);
        frames = len;
    }
    fprintf(stderr, "[as64mac] miles: stream %s: %u bytes, %d ch, %u Hz, %u frames (%.1f s) (up %.2f: read %.3f s, open + first 2 s %.3f s)\n", name,
            size, ch, rate, frames, rate ? (double)frames / rate : 0, t0, t1 - t0, up_s() - t1);
    ret_i64(c, TBASE + 16 * i);
}
HOST(mss64, AIL_close_stream) { Voice *v = stream(ARG(0)); if (v) voice_free(v); }
HOST(mss64, AIL_start_stream) { Voice *v = stream(ARG(0)); if (v) set_status(v, SMP_PLAYING, 0); }
HOST(mss64, AIL_pause_stream) {  // (S, onoff)
    Voice *v = stream(ARG(0));
    int32_t on = (int32_t)ARG(1);
    if (v && on && v->status == SMP_PLAYING) set_status(v, SMP_STOPPED, 0);
    else if (v && !on && v->status == SMP_STOPPED) set_status(v, SMP_PLAYING, 0);
}
HOST(mss64, AIL_stream_status) { Voice *v = stream(ARG(0)); ret_i32(c, v ? (uint32_t)v->status : 0xffffffffu); }
HOST(mss64, AIL_stream_position) { Voice *v = stream(ARG(0)); ret_i32(c, v ? byte_pos(v) : 0); }
HOST(mss64, AIL_set_stream_position) {
    Voice *v = stream(ARG(0));
    int32_t off = (int32_t)ARG(1);
    if (!v || !v->src_bytes) return;
    os_unfair_lock_lock(&LOCK);
    double f = off > 0 ? (double)off / v->src_bytes * v->frames : 0;
    v->pos = f < v->frames ? f : 0;
    os_unfair_lock_unlock(&LOCK);
}
HOST(mss64, AIL_set_stream_loop_count) { Voice *v = stream(ARG(0)); if (v) v->loops = (int32_t)ARG(1); }
HOST(mss64, AIL_stream_sample_handle) {
    Voice *v = stream(ARG(0));
    ret_i64(c, v ? SBASE + 16 * (uint64_t)(v - V) : 0);
}
