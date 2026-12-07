// The recompiled Miles (mss64.dll + its providers in game/mss, tools/pe.py) on this runtime, called as AS64 calls it
// (gem/device/eDeviceSoundManager.cpp, eDeviceSoundBuffer.cpp), its output taken from waveOut (runtime/winmm.c,
// AS64MAC_AUDIO_DUMP):
//   1. AIL_startup with the redist directory "*mss" loads the providers (LoadLibrary of each *.asi / *.flt).
//   2. The MP3 provider (x87/MMX synthesis: tools/lift.py x87_arith / lift_mmx) decodes the game's menu music
//      (AIL_decompress_ASI); AudioToolbox decodes the same file independently; after the best alignment the two must
//      agree (SNR). A wrong x87 operand order or stack slot gives noise, not a few dB less.
//   3. 3D: a mono sound to the listener's right, then left (stereo, then headphones): the channel energies must flip.
//      5.1: the driver opens 6 channels; a sound behind the listener is louder in the back pair.
//   4. The mixer keeps time: about 0.9 s of playing gives about that much output.
// Needs build/tests_other/miles/ (tools/miles_sounds.py: music.mp3 and t*.wav from the game's packs); opens the audio
// output (short tones, a few seconds in all).
//   MAIN=runtime/miles_test.c OUT=build/miles_test sh tools/build_launcher.sh && build/miles_test game build/tests_other/miles
#include <AudioToolbox/AudioToolbox.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "host.h"
#include "proc.h"
#include "rt.h"

void crt_init(int argc, char **argv, const char *exe_path);  // kernel32.c
void lazy_dll_init(const char *game_dir);                     // lazy_dll.c
uint64_t crt_alias(const char *dll, const char *name);       // crt_dll.c
enum { MSS = 0x14a000000ull, EXE = 0x140000000ull };
enum { MSS_MC_STEREO = 2, MSS_MC_USE_SYSTEM_CONFIG = 0x10, MSS_MC_HEADPHONES = 0x20, MSS_MC_51_DISCRETE = 0x60 };

static int fails;
static void check(const char *what, int ok) { printf("%-4s %s\n", ok ? "ok" : "FAIL", what); fails += !ok; }

static CPU C;
static uint64_t ail(const char *name, int n, const uint64_t *a, unsigned fp) {  // fp: bit i = argument i is a float (xmm i)
    uint64_t f = rt_export(MSS, name);
    if (!f) { printf("FAIL mss64.dll exports no %s\n", name); exit(1); }
    for (int i = 0; i < n && i < 4; i++)
        if (fp >> i & 1) memcpy(&C.xmm[i], &a[i], 8);
    return call_guest(&C, f, n, a);
}
static uint64_t f32(float v) { uint32_t b; memcpy(&b, &v, 4); return b; }
static void *slurp(const char *path, uint32_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    *n = (uint32_t)ftell(f);
    rewind(f);
    void *b = malloc(*n);
    if (fread(b, 1, *n, f) != *n) { free(b); b = NULL; }
    fclose(f);
    return b;
}
// A 16-bit PCM WAV's samples as floats, interleaved: *frames, *rate, *ch, *mask (WAVE_FORMAT_EXTENSIBLE, else 0)
static float *wav_pcm(const uint8_t *w, uint32_t n, uint32_t *frames, uint32_t *rate, int *ch, uint32_t *mask) {
    uint32_t p = 12, fmt = 0, data = 0, dn = 0;
    while (p + 8 <= n) {
        uint32_t sz;
        memcpy(&sz, w + p + 4, 4);
        if (!memcmp(w + p, "fmt ", 4)) fmt = p + 8;
        if (!memcmp(w + p, "data", 4)) { data = p + 8, dn = sz; break; }
        p += 8 + sz + (sz & 1);
    }
    if (!fmt || !data) return NULL;
    uint16_t c16, bits, tag;
    memcpy(&tag, w + fmt, 2), memcpy(&c16, w + fmt + 2, 2), memcpy(rate, w + fmt + 4, 4), memcpy(&bits, w + fmt + 14, 2);
    *ch = c16, *mask = 0;
    if (tag == 0xFFFE) memcpy(mask, w + fmt + 20, 4);
    if (bits != 16 || !c16) return NULL;
    if (dn > n - data) dn = n - data;
    *frames = dn / (2 * c16);
    float *out = malloc(sizeof(float) * *frames * c16 + 1);
    for (uint32_t k = 0; k < *frames * c16; k++) { int16_t s; memcpy(&s, w + data + 2 * k, 2); out[k] = s / 32768.f; }
    return out;
}

// ---- 2. MP3 against AudioToolbox ----
static float *at_decode(const char *path, uint32_t *frames, uint32_t *rate) {  // mono float
    CFURLRef u = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, (CFIndex)strlen(path), false);
    ExtAudioFileRef f;
    OSStatus st = ExtAudioFileOpenURL(u, &f);
    CFRelease(u);
    if (st) return NULL;
    AudioStreamBasicDescription in, out;
    UInt32 sz = sizeof in;
    ExtAudioFileGetProperty(f, kExtAudioFileProperty_FileDataFormat, &sz, &in);
    *rate = (uint32_t)in.mSampleRate;
    uint32_t ch = in.mChannelsPerFrame;
    out = (AudioStreamBasicDescription){.mSampleRate = in.mSampleRate, .mFormatID = kAudioFormatLinearPCM,
        .mFormatFlags = kLinearPCMFormatFlagIsFloat | kLinearPCMFormatFlagIsPacked, .mBytesPerPacket = 4 * ch,
        .mFramesPerPacket = 1, .mBytesPerFrame = 4 * ch, .mChannelsPerFrame = ch, .mBitsPerChannel = 32};
    ExtAudioFileSetProperty(f, kExtAudioFileProperty_ClientDataFormat, sizeof out, &out);
    uint32_t cap = 1 << 20, n = 0;
    float *mono = malloc(sizeof(float) * cap);
    static float buf[4096 * 8];
    for (;;) {
        AudioBufferList bl = {1, {{ch, sizeof buf, buf}}};
        UInt32 fr = 4096;
        if (ExtAudioFileRead(f, &fr, &bl) || !fr) break;
        if (n + fr > cap) mono = realloc(mono, sizeof(float) * (cap *= 2));
        for (UInt32 k = 0; k < fr; k++) { float s = 0; for (uint32_t j = 0; j < ch; j++) s += buf[k * ch + j]; mono[n++] = s / ch; }
    }
    ExtAudioFileDispose(f);
    *frames = n;
    return mono;
}
// The decoders' start delays differ: the lag in +-4096 frames with the best correlation over 3 s from the 1 s mark,
// then the SNR there of x (least-squares gain) against ref.
static double best_snr(const float *ref, uint32_t nr, const float *x, uint32_t nx, int *lag_out) {
    uint32_t a = 44100, len = 3 * 44100;
    if (nr < a + len + 8192 || nx < a + len + 8192) return -1;
    double best = -1e300;
    int lag = 0;
    for (int l = -4096; l <= 4096; l++) {
        double s = 0;
        for (uint32_t k = a; k < a + len; k += 7) s += (double)ref[k] * x[k + l];
        if (s > best) best = s, lag = l;
    }
    double rx = 0, xx = 0, rr = 0;
    for (uint32_t k = a; k < a + len; k++) rx += (double)ref[k] * x[k + lag], xx += (double)x[k + lag] * x[k + lag], rr += (double)ref[k] * ref[k];
    double g = xx > 0 ? rx / xx : 0, e = 0;
    for (uint32_t k = a; k < a + len; k++) { double d = ref[k] - g * x[k + lag]; e += d * d; }
    *lag_out = lag;
    return e > 0 ? 10 * log10(rr / e) : 200;
}

// ---- 3. 3D: play a sound at a position, the output's channel energies ----
static char DUMP[1100];
static int OPENS;  // winmm's dump counter: the n-th waveOutOpen writes DUMP.n.wav
static void energies(int open, double *e, int *ch, uint32_t *mask, uint32_t *frames) {
    char p[1200];
    snprintf(p, sizeof p, "%s.%d.wav", DUMP, open);
    uint32_t n = 0, rate;
    uint8_t *w = slurp(p, &n);
    float *s = w ? wav_pcm(w, n, frames, &rate, ch, mask) : NULL;
    for (int j = 0; j < 8; j++) e[j] = 0;
    if (!s) { *ch = 0, *frames = 0; free(w); return; }
    for (uint32_t k = 0; k < *frames; k++)
        for (int j = 0; j < *ch && j < 8; j++) e[j] += (double)s[k * *ch + j] * s[k * *ch + j];
    free(s), free(w);
}
// seconds between the first and last output frame louder than -40 dBFS on any channel
static double active(int open) {
    char p[1200];
    snprintf(p, sizeof p, "%s.%d.wav", DUMP, open);
    uint32_t n = 0, rate, frames;
    int ch;
    uint32_t mask;
    uint8_t *w = slurp(p, &n);
    float *s = w ? wav_pcm(w, n, &frames, &rate, &ch, &mask) : NULL;
    long a = -1, b = -1;
    for (uint32_t k = 0; s && k < frames * ch; k++)
        if (fabsf(s[k]) > 0.01f) b = k / ch, a = a < 0 ? b : a;
    free(s), free(w);
    return a < 0 ? 0 : (b - a) / 44100.0;
}
// The output's left channel against the mono file: the best lag in 0..256 frames, the least-squares gain there, and
// the SNR of the remainder (a 2D sample at the center: each channel should be the file itself)
static double exact(int open, const void *file, uint32_t fn, double *gain) {
    char p[1200];
    snprintf(p, sizeof p, "%s.%d.wav", DUMP, open);
    uint32_t n = 0, rate, of, ff, mask;
    int ch, fch;
    uint8_t *w = slurp(p, &n);
    float *o = w ? wav_pcm(w, n, &of, &rate, &ch, &mask) : NULL, *f = wav_pcm(file, fn, &ff, &rate, &fch, &mask);
    double best = -1;
    *gain = 0;
    for (uint32_t lag = 0; o && f && lag <= 256 && lag + ff <= of; lag++) {
        double xy = 0, yy = 0;
        for (uint32_t k = 0; k < ff; k++) xy += (double)o[(lag + k) * ch] * f[k * fch], yy += (double)f[k * fch] * f[k * fch];
        double g = yy > 0 ? xy / yy : 0, e = 0, ss = 0;
        for (uint32_t k = 0; k < ff; k++) { double d = o[(lag + k) * ch] - g * f[k * fch]; e += d * d, ss += g * g * f[k * fch] * f[k * fch]; }
        double snr = e > 0 ? 10 * log10(ss / e) : 200;
        if (snr > best) best = snr, *gain = g;
    }
    free(o), free(f), free(w);
    return best;
}
static uint64_t open_driver(int spec) {
    uint64_t a[4] = {44100, 16, (uint64_t)spec, 0};
    uint64_t dig = ail("AIL_open_digital_driver", 4, a, 0);
    if (dig) OPENS++;
    return dig;
}
static void close_driver(uint64_t dig) { uint64_t a[1] = {dig}; ail("AIL_close_digital_driver", 1, a, 0); }
static void listener(uint64_t dig) {
    uint64_t a[4] = {dig, f32(0), f32(0), f32(0)};
    ail("AIL_set_listener_3D_position", 4, a, 0b1110);
}
// The game's order (eDeviceSoundBuffer): allocate, sample data, distances (max, min, auto wet), position, start.
// threed 0: a plain 2D play (no distances or position)
static void play(uint64_t dig, const void *wav, int threed, float x, float z, double secs) {
    uint64_t a[4] = {dig};
    uint64_t s = ail("AIL_allocate_sample_handle", 1, a, 0);
    if (!s) { printf("FAIL AIL_allocate_sample_handle\n"); fails++; return; }
    a[0] = s, a[1] = (uint64_t)(uintptr_t)wav, a[2] = 0;
    if (!ail("AIL_set_sample_file", 3, a, 0)) { printf("FAIL AIL_set_sample_file\n"); fails++; }
    if (threed) {
        a[0] = s, a[1] = f32(200), a[2] = f32(1), a[3] = 1;
        ail("AIL_set_sample_3D_distances", 4, a, 0b0110);
        a[0] = s, a[1] = f32(x), a[2] = f32(0), a[3] = f32(z);
        ail("AIL_set_sample_3D_position", 4, a, 0b1110);
    }
    a[0] = s;
    ail("AIL_start_sample", 1, a, 0);
    usleep((useconds_t)(secs * 1e6));
    a[0] = s;
    ail("AIL_release_sample_handle", 1, a, 0);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc < 3) { fprintf(stderr, "usage: miles_test <game dir> <sounds dir>\n"); return 2; }
    char game[4096], snd[1024], exe[4200], mp[4200];
    if (!realpath(argv[1], game) || !realpath(argv[2], snd)) { perror("realpath"); return 2; }
    snprintf(exe, sizeof exe, "%s/as64.exe", game);
    snprintf(DUMP, sizeof DUMP, "%s/miles_test_out", snd);
    setenv("AS64MAC_AUDIO_DUMP", DUMP, 1);

    // the launcher's loading (runtime/main.c) with mss64.dll as the one static DLL, without running the game
    rt_init();
    rt_map_pe(exe, EXE);
    snprintf(mp, sizeof mp, "%s/mss64.dll", game);
    uint64_t entry = rt_map_pe(mp, MSS);
    rt_register_module("mss64.dll", MSS);
    rt_process_init(EXE);
    rt_thread_init(&C);
    rt_import_alias = crt_alias;
    rt_bind_imports(EXE);
    rt_bind_imports(MSS);
    crt_init(argc, argv, exe);
    lazy_dll_init(game);
    if (chdir(game)) { perror(game); return 2; }
    uint64_t da[3] = {MSS, 1, 1};
    check("mss64.dll DllMain(DLL_PROCESS_ATTACH)", (uint32_t)call_guest(&C, entry, 3, da) != 0);

    // 1. startup with the game's redist directory
    static char redist[] = "*mss";
    uint64_t a[6] = {(uint64_t)(uintptr_t)redist};
    ail("AIL_set_redist_directory", 1, a, 0);
    check("AIL_startup", (uint32_t)ail("AIL_startup", 0, a, 0) != 0);
    int loaded = 0;
    const char *dll;
    uint64_t base;
    for (int i = 0; rt_module_at(i, &dll, &base); i++) loaded += base >= 0x14a100000ull && base < 0x14a300000ull;
    printf("     providers loaded: %d of 8\n", loaded);
    check("AIL_startup loaded the providers (*.asi, *.flt) of game/mss", loaded == 8);

    // 2. MP3
    char mp3[1200];
    snprintf(mp3, sizeof mp3, "%s/music.mp3", snd);
    uint32_t mn;
    void *m = slurp(mp3, &mn);
    if (!m) { printf("FAIL no %s (tools/miles_sounds.py)\n", mp3); return 1; }
    uint64_t wav = 0;
    uint32_t wavn = 0;
    static char ext[] = ".mp3";
    a[0] = (uint64_t)(uintptr_t)m, a[1] = mn, a[2] = (uint64_t)(uintptr_t)ext, a[3] = (uint64_t)(uintptr_t)&wav,
    a[4] = (uint64_t)(uintptr_t)&wavn, a[5] = 0;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int ok = (int)ail("AIL_decompress_ASI", 6, a, 0);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    uint32_t mf = 0, mr = 0, mmask;
    int mch = 0;
    float *ms = ok && wav ? wav_pcm((uint8_t *)(uintptr_t)wav, wavn, &mf, &mr, &mch, &mmask) : NULL;
    printf("     AIL_decompress_ASI: %u bytes of MP3 -> %u frames, %d ch, %u Hz in %.2f s\n", mn, mf, mch, mr,
           (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) * 1e-9);
    check("the MP3 provider decodes the menu music", ms && mf > 44100 * 10);
    uint32_t rf = 0, rr = 0;
    float *ref = ms ? at_decode(mp3, &rf, &rr) : NULL;
    if (ms && !ref) printf("     AudioToolbox could not decode it: no reference (not a Miles failure)\n");
    if (ms && ref) {
        float *mono = malloc(sizeof(float) * mf);
        for (uint32_t k = 0; k < mf; k++) { float s = 0; for (int j = 0; j < mch; j++) s += ms[k * mch + j]; mono[k] = s / mch; }
        int lag = 0;
        double snr = best_snr(ref, rf, mono, mf, &lag);
        printf("     against AudioToolbox: SNR %.1f dB at a lag of %d frames (rates %u / %u)\n", snr, lag, mr, rr);
        check("Miles' MP3 decode matches an independent decoder (SNR > 30 dB)", mr == rr && snr > 30);
    }
    if (wav) { a[0] = wav; ail("AIL_mem_free_lock", 1, a, 0); }

    // 3. 3D
    char tp[1200];
    snprintf(tp, sizeof tp, "%s/t1_1ch_16b.wav", snd);
    uint32_t tn;
    void *tone = slurp(tp, &tn);
    if (!tone) { printf("FAIL no %s\n", tp); return 1; }
    double r[8], l[8];
    int ch = 0;
    uint32_t mask, frames;
    double tf = 0;  // the file's own span above -40 dBFS, as active() measures the output
    {
        uint32_t fr, rate, mk;
        int c1;
        float *t1 = wav_pcm(tone, tn, &fr, &rate, &c1, &mk);
        long a1 = -1, b1 = -1;
        for (uint32_t k = 0; t1 && k < fr * c1; k++)
            if (fabsf(t1[k]) > 0.01f) b1 = k / c1, a1 = a1 < 0 ? b1 : a1;
        tf = a1 < 0 ? 0 : (b1 - a1) / (double)rate;
        free(t1);
    }
    // The game's own open (eDeviceSoundManager.cpp:685, spec 16: the system's speaker setup). Miles reads that setup
    // through DirectSound (DSOUND.DLL DirectSoundCreate, IDirectSound::GetSpeakerConfig: runtime/winmm.c), then
    // tries DirectSound output, is refused, and opens waveOut: the open must succeed, play through waveOut (a new
    // dump) in as many channels as the speaker setup says, and the game's stereo fallback must still open.
    {
        uint32_t cfg = 0;
        uint64_t ds = 0, a3[3] = {0, (uint64_t)(uintptr_t)&ds, 0};
        int created = (uint32_t)call_guest(&C, rt_thunk("dsound.dll", "DirectSoundCreate"), 3, a3) == 0 && ds;
        if (created) {
            uint64_t g[2] = {ds, (uint64_t)(uintptr_t)&cfg};
            call_guest(&C, rd64(rd64(ds) + 0x40), 2, g);
            call_guest(&C, rd64(rd64(ds) + 0x10), 1, g);
        }
        int want = (cfg & 0xff) == 7 ? 8 : (cfg & 0xff) == 6 ? 6 : (cfg & 0xff) == 3 ? 4 : 2;
        check("DirectSoundCreate + GetSpeakerConfig answer", created && cfg >= 1 && cfg <= 7);
        int before = OPENS;
        uint64_t dig = open_driver(MSS_MC_USE_SYSTEM_CONFIG);
        const char *err = dig ? "" : (const char *)(uintptr_t)ail("AIL_last_error", 0, a, 0);
        double e[8];
        int ch = 0;
        uint32_t mask, frames;
        if (dig) listener(dig), play(dig, tone, 0, 0, 0, 0.3), close_driver(dig);
        if (dig) energies(OPENS - 1, e, &ch, &mask, &frames);
        printf("     MSS_MC_USE_SYSTEM_CONFIG: %s, speaker config %u, waveOut output %d ch\n", dig ? "opened" : err, cfg, ch);
        check("the game's open (system speaker setup) opens through waveOut in the speaker setup's channels",
              dig && OPENS == before + 1 && ch == want && frames > 0);
        dig = open_driver(MSS_MC_STEREO);
        check("  the game's fallback, stereo, opens", dig != 0);
        if (dig) close_driver(dig);
    }
    // The options' "directsound3d" (0xA0) and "eax" (0xC0) speaker setups need DirectSound output, which runtime/winmm.c
    // refuses (TODO 100(a)): the open fails and the game falls back to stereo and writes "stereo_speakers" into the
    // option (eDeviceSoundManager.cpp OpenDriver). This pins that behaviour until DirectSound output exists.
    for (int k = 0; k < 2; k++) {
        int spec = k ? 0xC0 : 0xA0;
        uint64_t dig = open_driver(spec);
        const char *err = dig ? "opened" : (const char *)(uintptr_t)ail("AIL_last_error", 0, a, 0);
        printf("     %s: %s\n", k ? "MSS_MC_EAX2" : "MSS_MC_DIRECTSOUND3D", err);
        check(k ? "  eax setup is refused (no DirectSound output)" : "  directsound3d setup is refused (no DirectSound output)", !dig);
        if (dig) close_driver(dig);
    }
    // a 2D sample (as the game's music and interface sounds) plays whole, once, at its rate
    for (int k = 0; k < 3; k++) {
        uint64_t dig = open_driver(MSS_MC_STEREO);
        if (!dig) { fails++; break; }
        if (k == 2) usleep(500000);  // the third: after the driver's startup timing (the game opens it once, at start)
        play(dig, tone, 0, 0, 0, 1.0);
        close_driver(dig);
        double t = active(OPENS - 1);
        double g, snr = exact(OPENS - 1, tone, tn, &g);
        int ok2 = fabs(t - tf) < 0.02 && snr > 60 && fabs(g - 1) < 0.01;
        printf("%-4s 2D play %d: the file's %.3f s of sound lasts %.3f s in the output, equal to it (gain %.4f, %.0f dB)\n",
               ok2 ? "ok" : "FAIL", k, tf, t, g, snr);
        fails += !ok2;
    }
    for (int hp = 0; hp < 2; hp++) {
        const char *nm = hp ? "headphones" : "stereo";
        int spec = hp ? MSS_MC_HEADPHONES : MSS_MC_STEREO;
        uint64_t dig = open_driver(spec);
        printf("%-4s AIL_open_digital_driver(%s)\n", dig ? "ok" : "FAIL", nm);
        if (!dig) { fails++; continue; }
        listener(dig);
        play(dig, tone, 1, 5, 0, 0.9);  // +x: the listener's right (Miles: left-handed, facing +z)
        close_driver(dig);
        energies(OPENS - 1, r, &ch, &mask, &frames);
        if (!(dig = open_driver(spec))) { fails++; continue; }
        listener(dig);
        play(dig, tone, 1, -5, 0, 0.9);
        close_driver(dig);
        energies(OPENS - 1, l, &ch, &mask, &frames);
        printf("     %s (%d ch): sound at the right L %.1f R %.1f, at the left L %.1f R %.1f\n", nm, ch, r[0], r[1], l[0], l[1]);
        printf("%-4s %s 3D: right louder on the right, left louder on the left\n",
               ch == 2 && r[1] > 2 * r[0] && l[0] > 2 * l[1] ? "ok" : "FAIL", nm);
        fails += !(ch == 2 && r[1] > 2 * r[0] && l[0] > 2 * l[1]);
    }
    // 5.1: the sound at +z, -z, +x, -x of the listener; each position's channel energies
    static const struct { const char *name; float x, z; } P51[] = {{"+z", 0, 5}, {"-z", 0, -5}, {"+x", 5, 0}, {"-x", -5, 0}};
    double e51[4][8];
    int ok51 = 1;
    for (int k = 0; k < 4; k++) {
        uint64_t d51 = open_driver(MSS_MC_51_DISCRETE);
        if (!d51) { ok51 = 0; break; }
        listener(d51);
        play(d51, tone, 1, P51[k].x, P51[k].z, 0.9);
        close_driver(d51);
        energies(OPENS - 1, e51[k], &ch, &mask, &frames);
        printf("     5.1 %s: %d ch, mask %#x, FL %.1f FR %.1f C %.1f LFE %.1f BL %.1f BR %.1f\n", P51[k].name, ch, mask,
               e51[k][0], e51[k][1], e51[k][2], e51[k][3], e51[k][4], e51[k][5]);
        ok51 &= ch == 6 && mask == 0x3f;
    }
    check("AIL_open_digital_driver(5.1): 6 channels, mask FL FR C LFE BL BR", ok51);
    if (ok51) {  // Miles' listener faces +z, +x on its right; e: FL FR C LFE BL BR
        double (*e)[8] = e51;
        check("5.1 +z (ahead): center and front pair louder than the back pair",
              e[0][2] > 4 * (e[0][4] + e[0][5]) && e[0][0] + e[0][1] > 4 * (e[0][4] + e[0][5]));
        check("5.1 -z (behind): back pair louder than front pair and center",
              e[1][4] + e[1][5] > 4 * (e[1][0] + e[1][1] + e[1][2]));
        check("5.1 +x (right): right speakers louder", e[2][1] + e[2][5] > 4 * (e[2][0] + e[2][4]));
        check("5.1 -x (left): left speakers louder", e[3][0] + e[3][4] > 4 * (e[3][1] + e[3][5]));
        check("5.1: the LFE stays low (no 3D content in it)", e[0][3] < 0.05 * e[0][2] && e[2][3] < 0.05 * (e[2][1] + e[2][5]));
    }
    if (ok51) {
        printf("     5.1 output: %u frames (%.2f s) for 0.9 s of playing\n", frames, frames / 44100.0);
        check("the mixer runs in real time (0.5-2 s of output for 0.9 s)", frames > 22050 && frames < 88200);
    }
    ail("AIL_shutdown", 0, a, 0);
    printf("%s\n", fails ? "FAILED" : "all passed");
    return fails != 0;
}
