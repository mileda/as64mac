// WINMM (x64): the multimedia timer calls and waveOut, the output of the recompiled Miles (mss64.dll), and DSOUND's
// speaker query (below: Miles' DirectSound output is refused, so it opens waveOut). Each waveOut device is an
// AudioQueue in the device's own format: 8/16/24/32-bit PCM or float, 1-8 channels, a WAVE_FORMAT_EXTENSIBLE channel
// mask as the queue's channel bitmap (Windows' SPEAKER_* bits and CoreAudio's kAudioChannelBit_* are the same).
// A written block (WAVEHDR) is copied into a queue buffer at once; when the queue has played it the block gets
// WHDR_DONE and the device's callback gets WOM_DONE, called from a guest thread of its own (Windows calls it from the
// driver's thread), in the order the blocks were written.
// waveIn (recording) is not here: AS64 never opens Miles input (no AIL_open_input among its imports); a call stops
// with "unimplemented import".
// AS64MAC_AUDIO_DUMP=<path prefix>: each device's output also goes to <prefix>.<n>.wav (n counts the opens), as played (blocks a reset discarded are not in it).
// Self-test: runtime/miles_test.c (the recompiled Miles through these).
#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "com.h"
#include "hle.h"
#include "host.h"
#include "proc.h"

enum { WHDR_DONE = 1, WHDR_PREPARED = 2, WHDR_INQUEUE = 0x10 };
enum { WOM_OPEN = 0x3BB, WOM_CLOSE = 0x3BC, WOM_DONE = 0x3BD };
enum { MMSYSERR_NOERROR = 0, MMSYSERR_BADDEVICEID = 2, MMSYSERR_INVALHANDLE = 5, MMSYSERR_NOMEM = 7,
       MMSYSERR_INVALPARAM = 11, WAVERR_BADFORMAT = 32, WAVERR_STILLPLAYING = 33, WAVERR_UNPREPARED = 34 };
enum { CALLBACK_TYPEMASK = 0x70000, CALLBACK_NULL = 0, CALLBACK_FUNCTION = 0x30000, WAVE_FORMAT_QUERY = 1 };
enum { NDEV = 8, MAXQ = 256, HWO_LO = 0x7ff100000000ull };
// WAVEHDR (x64): lpData @0, dwBufferLength @8, dwBytesRecorded @12, dwUser @16, dwFlags @24, dwLoops @28, lpNext @32

typedef struct Dev {
    int used, running;
    AudioQueueRef q;
    uint64_t proc, inst;      // CALLBACK_FUNCTION: void CALLBACK proc(hwo, msg, instance, param1, param2)
    int bytes, ch, flt, in8;  // source sample size; 8-bit PCM (unsigned) widened to 16 for the queue
    uint64_t pend[MAXQ];      // written blocks not yet played, oldest first; the first nq are in the queue
    int npend, nq;
    uint32_t rate, qframes;   // frames in the queue
    AudioQueueBufferRef pool[MAXQ];
    int npool;
    FILE *dump;  // AS64MAC_AUDIO_DUMP
    uint32_t dumped;
} Dev;
static Dev D[NDEV];
static pthread_mutex_t LOCK = PTHREAD_MUTEX_INITIALIZER;

// ---- the callback thread: a guest thread that calls the devices' procs in order ----
typedef struct { uint64_t proc, hwo, msg, inst, p1; } Msg;
static Msg MQ[4096];
static int MHEAD, MTAIL;
static pthread_cond_t MCOND = PTHREAD_COND_INITIALIZER, MDONE = PTHREAD_COND_INITIALIZER;
static pthread_t CB_THREAD;
static int CB_STARTED, CB_BUSY;
// AS64MAC_WINMM_TRACE=1: every waveOut call, played block and callback, with milliseconds since the first
static void tr(const char *f, ...) {
    static int on = -1;
    static uint64_t t0;
    if (on < 0) on = getenv("AS64MAC_WINMM_TRACE") && *getenv("AS64MAC_WINMM_TRACE") == '1', t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (!on) return;
    va_list a;
    va_start(a, f);
    fprintf(stderr, "[winmm %8.1f] ", (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e6);
    vfprintf(stderr, f, a);
    fputc('\n', stderr);
    va_end(a);
}
static void *cb_main(void *arg) {
    (void)arg;
    CPU *c = calloc(1, sizeof *c);
    rt_thread_init(c);
    rt_thread_cpu = c;
    seh_thread_signal_stack();
    pthread_setname_np("guest winmm callbacks");
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    rt_tls_callbacks(c, 2);  // DLL_THREAD_ATTACH, as for any thread of the process
    pthread_mutex_lock(&LOCK);
    for (;;) {
        while (MHEAD == MTAIL) pthread_cond_wait(&MCOND, &LOCK);
        Msg m = MQ[MHEAD];
        MHEAD = (MHEAD + 1) % 4096, CB_BUSY = 1;
        pthread_mutex_unlock(&LOCK);
        uint64_t a[5] = {m.hwo, m.msg, m.inst, m.p1, 0};
        tr("cb   %#llx %#llx", (unsigned long long)m.msg, (unsigned long long)m.p1);
        call_guest(c, m.proc, 5, a);
        tr("cb   done");
        pthread_mutex_lock(&LOCK);
        CB_BUSY = 0;
        pthread_cond_broadcast(&MDONE);
    }
    return NULL;
}
static void post(Dev *d, uint64_t hwo, uint64_t msg, uint64_t p1) {  // LOCK held
    tr("post %#llx msg %#llx %#llx", (unsigned long long)hwo, (unsigned long long)msg, (unsigned long long)p1);
    if (!d->proc) return;
    if (!CB_STARTED) CB_STARTED = 1, pthread_create(&CB_THREAD, NULL, cb_main, NULL);
    if ((MTAIL + 1) % 4096 == MHEAD) { fprintf(stderr, "[as64mac] winmm: callback queue full\n"); exit(9); }
    MQ[MTAIL] = (Msg){d->proc, hwo, msg, d->inst, p1};
    MTAIL = (MTAIL + 1) % 4096;
    pthread_cond_signal(&MCOND);
}
static void drain(void) {  // LOCK held: until every posted callback has run (open/close return after theirs, as Windows)
    if (pthread_equal(pthread_self(), CB_THREAD)) return;  // from inside a callback: it can't wait for itself
    while (MHEAD != MTAIL || CB_BUSY) pthread_cond_wait(&MDONE, &LOCK);
}

static Dev *dev(uint64_t h) {
    uint64_t i = h - HWO_LO;
    return i < NDEV && D[i].used ? &D[i] : NULL;
}

// ---- the queue ----
// A written block's data is read when it goes into the queue, as late as keeps the output fed (at least 2 blocks and
// 40 ms ahead), not at waveOutWrite: a Windows driver reads a block when it reaches it, and Miles fills a block after
// handing it back with waveOutWrite (4 more are ahead of it). Copying at the write played the block's old contents.
static void feed(Dev *d) {  // LOCK held
    while (d->nq < d->npend && (d->nq < 2 || d->qframes < d->rate / 25)) {
        uint64_t hdr = d->pend[d->nq];
        uint32_t n = rd32(hdr + 8);
        // a block that ends inside a frame (Miles times the device with 4-byte blocks, a third of a 5.1 frame) is
        // padded with silence to a whole frame: each queue buffer starts on a frame, so the channels never shift
        uint32_t fr = (uint32_t)(d->bytes * d->ch), whole = (n + fr - 1) / fr * fr;
        uint32_t qn = d->in8 ? 2 * whole : whole;
        AudioQueueBufferRef b = NULL;
        for (int k = 0; k < d->npool; k++)
            if (d->pool[k]->mAudioDataBytesCapacity >= qn) { b = d->pool[k], d->pool[k] = d->pool[--d->npool]; break; }
        if (!b && AudioQueueAllocateBuffer(d->q, qn ? qn : fr, &b)) { fprintf(stderr, "[as64mac] winmm: AudioQueueAllocateBuffer failed\n"); exit(9); }
        const uint8_t *src = (const uint8_t *)(uintptr_t)rd64(hdr);
        if (d->in8)
            for (uint32_t k = 0; k < whole; k++) ((int16_t *)b->mAudioData)[k] = k < n ? (int16_t)((src[k] - 128) << 8) : 0;
        else memcpy(b->mAudioData, src, n), memset((uint8_t *)b->mAudioData + n, 0, whole - n);
        b->mAudioDataByteSize = qn, b->mUserData = (void *)(uintptr_t)hdr;
        d->nq++, d->qframes += whole / fr;
        OSStatus st = AudioQueueEnqueueBuffer(d->q, b, 0, NULL);
        if (!st && !d->running) st = AudioQueueStart(d->q, NULL), d->running = !st;
        if (st) fprintf(stderr, "[as64mac] winmm: AudioQueue enqueue/start %d\n", (int)st);
    }
}
static void played(void *user, AudioQueueRef q, AudioQueueBufferRef b) {  // the queue's thread: b has been played
    Dev *d = user;
    pthread_mutex_lock(&LOCK);
    uint64_t hdr = (uint64_t)(uintptr_t)b->mUserData;
    if (d->used && d->q == q) {
        if (d->npool < MAXQ) d->pool[d->npool++] = b;
        else AudioQueueFreeBuffer(q, b);
        // the oldest pending block is this one unless a reset already finished it
        if (hdr && d->npend && d->pend[0] == hdr) {
            memmove(d->pend, d->pend + 1, (size_t)--d->npend * sizeof *d->pend);
            d->nq--, d->qframes -= b->mAudioDataByteSize / (uint32_t)((d->in8 ? 2 : d->bytes) * d->ch);
            if (d->dump) {  // what was played: a block a reset discarded never sounds (Miles resets once to resync)
                uint32_t n = b->mAudioDataByteSize;
                if (d->in8) {
                    n /= 2;
                    for (uint32_t k = 0; k < n; k++) fputc(((int16_t *)b->mAudioData)[k] / 256 + 128, d->dump);
                } else fwrite(b->mAudioData, 1, n, d->dump);
                d->dumped += n;
            }
            wr32(hdr + 24, (rd32(hdr + 24) | WHDR_DONE) & ~WHDR_INQUEUE);
            post(d, HWO_LO + (uint64_t)(d - D), WOM_DONE, hdr);
            feed(d);
        }
    }
    pthread_mutex_unlock(&LOCK);
}

static int format_of(uint64_t fx, AudioStreamBasicDescription *f, uint32_t *mask, int *in8) {
    uint16_t tag = rd16(fx), ch = rd16(fx + 2), bits = rd16(fx + 14);
    uint32_t rate = rd32(fx + 4);
    int flt = tag == 3;
    *mask = 0;
    if (tag == 0xFFFE) {
        if (rd16(fx + 16) < 22) return 0;
        uint32_t sub = rd32(fx + 24);  // SubFormat GUID's first field: KSDATAFORMAT_SUBTYPE_PCM 1, IEEE_FLOAT 3
        if (sub != 1 && sub != 3) return 0;
        flt = sub == 3, *mask = rd32(fx + 20);
    } else if (tag != 1 && tag != 3) return 0;
    if (!ch || ch > 8 || rate < 1000 || rate > 384000) return 0;
    if (flt ? bits != 32 : bits != 8 && bits != 16 && bits != 24 && bits != 32) return 0;
    *in8 = !flt && bits == 8;
    int qbits = *in8 ? 16 : bits;
    *f = (AudioStreamBasicDescription){.mSampleRate = rate, .mFormatID = kAudioFormatLinearPCM,
        .mFormatFlags = kLinearPCMFormatFlagIsPacked | (flt ? kLinearPCMFormatFlagIsFloat : kLinearPCMFormatFlagIsSignedInteger),
        .mBytesPerPacket = ch * qbits / 8, .mFramesPerPacket = 1, .mBytesPerFrame = ch * qbits / 8,
        .mChannelsPerFrame = ch, .mBitsPerChannel = qbits};
    if (!*mask) *mask = ch == 1 ? 0x4 : ch == 2 ? 0x3 : ch == 4 ? 0x33 : ch == 6 ? 0x3F : ch == 8 ? 0x63F : (1u << ch) - 1;  // ksmedia defaults
    return 1;
}

// waveOutOpen(&hwo, device, WAVEFORMATEX *, callback, instance, flags)
HOST(winmm, waveOutOpen) {
    uint32_t id = (uint32_t)ARG(1), fl = (uint32_t)ARG(5);
    AudioStreamBasicDescription f;
    uint32_t mask;
    int in8;
    if (id != 0 && id != 0xFFFFFFFFu) return ret_i32(c, MMSYSERR_BADDEVICEID);  // one device: 0, or WAVE_MAPPER
    if (!ARG(2) || !format_of(ARG(2), &f, &mask, &in8)) return ret_i32(c, WAVERR_BADFORMAT);
    if (fl & WAVE_FORMAT_QUERY) return ret_i32(c, MMSYSERR_NOERROR);
    if ((fl & CALLBACK_TYPEMASK) != CALLBACK_FUNCTION && (fl & CALLBACK_TYPEMASK) != CALLBACK_NULL) {
        fprintf(stderr, "unimplemented import winmm.dll!waveOutOpen(callback type %#x)\n", fl & CALLBACK_TYPEMASK);
        exit(9);
    }
    pthread_mutex_lock(&LOCK);
    int i = 0;
    while (i < NDEV && D[i].used) i++;
    if (i == NDEV) return pthread_mutex_unlock(&LOCK), ret_i32(c, MMSYSERR_NOMEM);
    Dev *d = &D[i];
    *d = (Dev){.used = 1, .proc = (fl & CALLBACK_TYPEMASK) == CALLBACK_FUNCTION ? ARG(3) : 0, .inst = ARG(4),
               .bytes = rd16(ARG(2) + 14) / 8, .ch = rd16(ARG(2) + 2), .flt = f.mFormatFlags & kLinearPCMFormatFlagIsFloat ? 1 : 0, .in8 = in8,
               .rate = (uint32_t)f.mSampleRate};
    OSStatus st = AudioQueueNewOutput(&f, played, d, NULL, NULL, 0, &d->q);
    if (!st) {
        size_t sz = offsetof(AudioChannelLayout, mChannelDescriptions);
        AudioChannelLayout lay = {.mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelBitmap, .mChannelBitmap = mask};
        AudioQueueSetProperty(d->q, kAudioQueueProperty_ChannelLayout, &lay, (UInt32)sz);
    }
    fprintf(stderr, "[as64mac] winmm: waveOutOpen %u Hz, %d ch (mask %#x), %d-bit %s -> %s\n", (unsigned)f.mSampleRate,
            d->ch, mask, d->bytes * 8, d->flt ? "float" : "PCM", st ? "AudioQueueNewOutput failed" : "ok");
    if (st) { d->used = 0; pthread_mutex_unlock(&LOCK); return ret_i32(c, MMSYSERR_NOMEM); }
    uint64_t h = HWO_LO + (uint64_t)i;
    const char *dp = getenv("AS64MAC_AUDIO_DUMP");
    if (dp && *dp) {
        static int opens;
        char path[1024];
        snprintf(path, sizeof path, "%s.%d.wav", dp, opens++);
        if ((d->dump = fopen(path, "wb"))) {  // RIFF header with the device's own WAVEFORMAT(EX); sizes set at close
            uint32_t fx = 18 + rd16(ARG(2) + 16) * (rd16(ARG(2)) != 1), z = 0, hdr = 4 + 8 + fx + 8;
            fwrite("RIFF", 1, 4, d->dump), fwrite(&hdr, 4, 1, d->dump), fwrite("WAVEfmt ", 1, 8, d->dump);
            fwrite(&fx, 4, 1, d->dump), fwrite(ARG_PTR(2), 1, fx, d->dump), fwrite("data", 1, 4, d->dump), fwrite(&z, 4, 1, d->dump);
        }
    }
    if (ARG(0)) wr64(ARG(0), h);
    post(d, h, WOM_OPEN, 0);
    drain();
    pthread_mutex_unlock(&LOCK);
    ret_i32(c, MMSYSERR_NOERROR);
}
HOST(winmm, waveOutPrepareHeader) {  // (hwo, WAVEHDR *, size)
    if (!dev(ARG(0))) return ret_i32(c, MMSYSERR_INVALHANDLE);
    if (!ARG(1) || (uint32_t)ARG(2) < 48) return ret_i32(c, MMSYSERR_INVALPARAM);
    wr32(ARG(1) + 24, rd32(ARG(1) + 24) | WHDR_PREPARED);
    ret_i32(c, MMSYSERR_NOERROR);
}
HOST(winmm, waveOutUnprepareHeader) {
    if (!dev(ARG(0))) return ret_i32(c, MMSYSERR_INVALHANDLE);
    if (!ARG(1)) return ret_i32(c, MMSYSERR_INVALPARAM);
    if (rd32(ARG(1) + 24) & WHDR_INQUEUE) return ret_i32(c, WAVERR_STILLPLAYING);
    wr32(ARG(1) + 24, rd32(ARG(1) + 24) & ~WHDR_PREPARED);
    ret_i32(c, MMSYSERR_NOERROR);
}
// waveOutWrite(hwo, WAVEHDR *, size). shortcut: dwLoops / WHDR_BEGINLOOP|ENDLOOP are not looped (Miles writes plain
// blocks); upgrade if a caller sets them.
HOST(winmm, waveOutWrite) {
    uint64_t hdr = ARG(1);
    pthread_mutex_lock(&LOCK);
    Dev *d = dev(ARG(0));
    if (!d) return pthread_mutex_unlock(&LOCK), ret_i32(c, MMSYSERR_INVALHANDLE);
    uint32_t fl = rd32(hdr + 24), n = rd32(hdr + 8);
    if (!(fl & WHDR_PREPARED)) return pthread_mutex_unlock(&LOCK), ret_i32(c, WAVERR_UNPREPARED);
    if (fl & 0xC) {
        fprintf(stderr, "unimplemented import winmm.dll!waveOutWrite(looped block)\n");
        exit(9);
    }
    if (d->npend == MAXQ) { fprintf(stderr, "[as64mac] winmm: %d blocks queued\n", MAXQ); exit(9); }
    tr("write %#llx %u bytes, %d pending", (unsigned long long)hdr, n, d->npend);
    wr32(hdr + 24, (fl & ~WHDR_DONE) | WHDR_INQUEUE);
    d->pend[d->npend++] = hdr;
    feed(d);
    pthread_mutex_unlock(&LOCK);
    ret_i32(c, MMSYSERR_NOERROR);
}
// waveOutReset(hwo): stops; every block still queued is marked done before it returns (WOM_DONE each, in order)
HOST(winmm, waveOutReset) {
    pthread_mutex_lock(&LOCK);
    Dev *d = dev(ARG(0));
    if (!d) return pthread_mutex_unlock(&LOCK), ret_i32(c, MMSYSERR_INVALHANDLE);
    uint64_t pend[MAXQ];
    int n = d->npend;
    tr("reset, %d pending", n);
    memcpy(pend, d->pend, (size_t)n * sizeof *pend);
    d->npend = d->nq = 0, d->qframes = 0, d->running = 0;  // the queue's late "played" calls find nothing pending
    pthread_mutex_unlock(&LOCK);
    // outside LOCK: it waits for the queue's thread, which takes LOCK in played(); synchronous, so no block of before
    // the reset is reported played after it
    AudioQueueStop(d->q, true);
    pthread_mutex_lock(&LOCK);
    for (int k = 0; k < n; k++) {
        wr32(pend[k] + 24, (rd32(pend[k] + 24) | WHDR_DONE) & ~WHDR_INQUEUE);
        post(d, ARG(0), WOM_DONE, pend[k]);
    }
    // no drain(): the caller may hold a lock that a callback already queued (an ordinary WOM_DONE from before the
    // reset) waits for. Miles does: its service thread resets under its own lock, its callback (0x14a02ee20) takes that
    // lock. The blocks' DONE bits are set here, before the return; their WOM_DONE come after.
    pthread_mutex_unlock(&LOCK);
    ret_i32(c, MMSYSERR_NOERROR);
}
HOST(winmm, waveOutClose) {
    pthread_mutex_lock(&LOCK);
    Dev *d = dev(ARG(0));
    if (!d) return pthread_mutex_unlock(&LOCK), ret_i32(c, MMSYSERR_INVALHANDLE);
    if (d->npend) return pthread_mutex_unlock(&LOCK), ret_i32(c, WAVERR_STILLPLAYING);
    AudioQueueRef q = d->q;
    if (d->dump) {
        long fx = ftell(d->dump) - 8 - (long)d->dumped;  // the data chunk's size field
        uint32_t riff = (uint32_t)ftell(d->dump) - 8;
        fseek(d->dump, 4, SEEK_SET), fwrite(&riff, 4, 1, d->dump);
        fseek(d->dump, fx + 4, SEEK_SET), fwrite(&d->dumped, 4, 1, d->dump);
        fclose(d->dump), d->dump = NULL;
    }
    post(d, ARG(0), WOM_CLOSE, 0);
    drain();
    d->used = 0;
    pthread_mutex_unlock(&LOCK);
    AudioQueueDispose(q, true);
    ret_i32(c, MMSYSERR_NOERROR);
}
HOST(winmm, waveOutGetID) {  // (hwo, &device id)
    if (!dev(ARG(0))) return ret_i32(c, MMSYSERR_INVALHANDLE);
    if (!ARG(1)) return ret_i32(c, MMSYSERR_INVALPARAM);
    wr32(ARG(1), 0);
    ret_i32(c, MMSYSERR_NOERROR);
}

// The default output device's name and output channel count (CoreAudio)
static void out_device(char *name, size_t n, int *channels) {
    AudioObjectID id = 0;
    UInt32 sz = sizeof id;
    AudioObjectPropertyAddress a = {kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    snprintf(name, n, "Mac audio output");
    *channels = 2;
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &sz, &id) || !id) return;
    CFStringRef s = NULL;
    sz = sizeof s;
    a = (AudioObjectPropertyAddress){kAudioObjectPropertyName, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    if (!AudioObjectGetPropertyData(id, &a, 0, NULL, &sz, &s) && s) CFStringGetCString(s, name, (CFIndex)n, kCFStringEncodingUTF8), CFRelease(s);
    a = (AudioObjectPropertyAddress){kAudioDevicePropertyStreamConfiguration, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain};
    if (AudioObjectGetPropertyDataSize(id, &a, 0, NULL, &sz) || !sz) return;
    AudioBufferList *bl = malloc(sz);
    if (bl && !AudioObjectGetPropertyData(id, &a, 0, NULL, &sz, bl)) {
        int ch = 0;
        for (UInt32 k = 0; k < bl->mNumberBuffers; k++) ch += (int)bl->mBuffers[k].mNumberChannels;
        if (ch) *channels = ch;
    }
    free(bl);
}
// ---- DSOUND: only what Miles asks of it. Miles (AIL_open_digital_driver with MSS_MC_USE_SYSTEM_CONFIG, the game's
// default "use system settings") loads DSOUND.DLL for DirectSoundCreate + DirectSoundEnumerateA and reads the speaker
// setup with IDirectSound::GetSpeakerConfig; without it the open fails and the game falls back to stereo.
// GetSpeakerConfig answers from the default output device: headphones in the jack (data source 'hdpn') HEADPHONE,
// otherwise by its output channels (1 MONO, 2 STEREO, 4 QUAD, 6+ 5.1, 8+ 7.1).
// Miles then tries DirectSound output first; SetCooperativeLevel refuses (and GetCaps), so it opens waveOut above as
// before. shortcut: DirectSound output is not provided (Miles plays through waveOut), upgrade if a DirectSound-only
// provider (DS3D, EAX) is wanted. shortcut: Bluetooth headphones count by channels (STEREO), not HEADPHONE: macOS
// says nothing reliable about the form; upgrade with a per-device setting if the HRTF mix is wanted for them.
enum { DSSPEAKER_HEADPHONE = 1, DSSPEAKER_MONO = 2, DSSPEAKER_QUAD = 3, DSSPEAKER_STEREO = 4, DSSPEAKER_5POINT1 = 6,
       DSSPEAKER_7POINT1 = 7, DSERR_UNSUPPORTED = 0x80004001u, DSERR_NODRIVER = 0x88780078u };
static uint32_t speaker_config(void) {
    char name[256];
    int ch;
    out_device(name, sizeof name, &ch);
    AudioObjectID id = 0;
    UInt32 src = 0, sz = sizeof id;
    AudioObjectPropertyAddress a = {kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    if (!AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &sz, &id) && id) {
        a = (AudioObjectPropertyAddress){kAudioDevicePropertyDataSource, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain};
        sz = sizeof src;
        if (AudioObjectGetPropertyData(id, &a, 0, NULL, &sz, &src)) src = 0;
    }
    if (src == 'hdpn' && ch <= 2) return DSSPEAKER_HEADPHONE;
    return ch >= 8 ? DSSPEAKER_7POINT1 : ch >= 6 ? DSSPEAKER_5POINT1 : ch >= 4 ? DSSPEAKER_QUAD : ch == 1 ? DSSPEAKER_MONO : DSSPEAKER_STEREO;
}
static const char *const DS_M[] = {"QueryInterface", "AddRef", "Release", "CreateSoundBuffer", "GetCaps",
    "DuplicateSoundBuffer", "SetCooperativeLevel", "Compact", "GetSpeakerConfig", "SetSpeakerConfig", "Initialize"};
static uint64_t DS_VT;
static pthread_once_t DS_ONCE = PTHREAD_ONCE_INIT;
static void ds_vt(void) { DS_VT = com_vtable("dsound.dll", "IDirectSound", DS_M, (int)(sizeof DS_M / sizeof *DS_M)); }
// DirectSoundCreate(device guid, IDirectSound **, outer): the default device only (NULL or DSDEVID_DefaultPlayback)
HOST_IN(dsound, "dsound.dll", DirectSoundCreate, "DirectSoundCreate") {
    static const uint8_t DEFAULT_PLAYBACK[16] = {0x00, 0x00, 0xf0, 0xde, 0x6d, 0x9c, 0xed, 0x47,
                                                 0xaa, 0xf1, 0x4d, 0xda, 0x8f, 0x2b, 0x5c, 0x03};  // DSDEVID_DefaultPlayback {DEF00000-9C6D-47ED-AAF1-4DDA8F2B5C03}
    if (!ARG(1)) return ret_i32(c, E_INVALIDARG);
    wr64(ARG(1), 0);
    if (ARG(0) && memcmp(ARG_PTR(0), DEFAULT_PLAYBACK, 16)) return ret_i32(c, DSERR_NODRIVER);
    pthread_once(&DS_ONCE, ds_vt);
    wr64(ARG(1), com_new(DS_VT, COM_FIELDS));
    ret_i32(c, S_OK);
}
// DirectSoundEnumerateA(callback(guid, description, module, context) -> BOOL, context): the one default device
HOST_IN(dsound, "dsound.dll", DirectSoundEnumerateA, "DirectSoundEnumerateA") {
    static char desc[256], module[] = "";
    int ch;
    out_device(desc, sizeof desc, &ch);
    if (!ARG(0)) return ret_i32(c, E_INVALIDARG);
    uint64_t a[4] = {0, (uint64_t)(uintptr_t)desc, (uint64_t)(uintptr_t)module, ARG(1)};
    call_guest(c, ARG(0), 4, a);
    ret_i32(c, S_OK);
}
COM_METHOD(dsound, IDirectSound, GetSpeakerConfig) {
    if (!ARG(1)) return ret_i32(c, E_INVALIDARG);
    wr32(ARG(1), speaker_config());
    ret_i32(c, S_OK);
}
static void ds_refuse(CPU *c, const char *what) {
    if (rt_once(what)) fprintf(stderr, "[as64mac] dsound.dll!IDirectSound::%s: DirectSound output not provided, DSERR_UNSUPPORTED (Miles uses waveOut)\n", what);
    ret_i32(c, DSERR_UNSUPPORTED);
}
COM_METHOD(dsound, IDirectSound, GetCaps) { ds_refuse(c, "GetCaps"); }
COM_METHOD(dsound, IDirectSound, SetCooperativeLevel) { ds_refuse(c, "SetCooperativeLevel"); }
// waveOutGetDevCapsA(device or hwo, WAVEOUTCAPSA *, size): wMid @0, wPid @2, vDriverVersion @4, szPname[32] @8,
// dwFormats @40, wChannels @44, dwSupport @48 (52 bytes)
HOST(winmm, waveOutGetDevCapsA) {
    uint64_t id = ARG(0);
    if (id != 0 && id != 0xFFFFFFFFull && (uint32_t)id != 0xFFFFFFFFu && !dev(id)) return ret_i32(c, MMSYSERR_BADDEVICEID);
    if (!ARG(1)) return ret_i32(c, MMSYSERR_INVALPARAM);
    uint8_t caps[52] = {0};
    char name[256];
    int ch;
    out_device(name, sizeof name, &ch);
    caps[0] = 1, caps[2] = 100;  // MM_MICROSOFT, MM_MSFT_WDMAUDIO_WAVEOUT (what the Windows audio stack reports)
    caps[4] = 0, caps[5] = 10;   // driver version 10.0
    snprintf((char *)caps + 8, 32, "%s", name);
    uint32_t formats = 0xFFFFF, support = 0x1 | 0x2 | 0x20;  // every WAVE_FORMAT_*; VOLUME, LRVOLUME, SAMPLEACCURATE
    memcpy(caps + 40, &formats, 4);
    uint16_t c16 = (uint16_t)(ch > 8 ? 8 : ch);
    memcpy(caps + 44, &c16, 2);
    memcpy(caps + 48, &support, 4);
    uint32_t n = (uint32_t)ARG(2) < 52 ? (uint32_t)ARG(2) : 52;
    memcpy(ARG_PTR(1), caps, n);
    ret_i32(c, MMSYSERR_NOERROR);
}

// ---- timers: macOS timers are precise without a period request; timeGetTime is GetTickCount's clock ----
HOST(winmm, timeBeginPeriod) { ret_i32(c, (uint32_t)ARG(0) ? 0 : 97); }  // TIMERR_NOERROR, TIMERR_NOCANDO for 0
HOST(winmm, timeEndPeriod) { ret_i32(c, (uint32_t)ARG(0) ? 0 : 97); }
HOST(winmm, timeGetTime) { ret_i32(c, (uint32_t)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000)); }
