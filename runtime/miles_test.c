// Self-test for runtime/miles.c with the vanilla game's own sounds (tools/miles_sounds.py extracts them from the paks
// into a folder given as argv[1]: t11_1ch_4b.wav (IMA ADPCM), t1_1ch_16b.wav, t1_2ch_16b.wav, t1_1ch_8b.wav,
// t1_1ch_24b.wav, music.mp3). Calls go through the import thunks, as as64.exe's do. Plays about 3 s of sound, and checks
// it in the AS64MAC_AUDIO_DUMP copy of the mix:
//   AIL_WAV_info's x64 AILSOUNDINFO for each format; set_sample_info + ms length; volume levels (xmm1/xmm2) as the
//   left/right ratio; a 3D voice to the listener's right (orientation's up vector in stack slots 4-6); a music stream
//   read through guest file callbacks; the video player's ASI MP3 buffers.
//   clang -O1 -w -ffp-contract=off -Iruntime runtime/rt.c runtime/proc.c runtime/hle.c runtime/kernel32*.c runtime/com.c \
//       runtime/miles.c runtime/miles_test.c -framework AudioToolbox -liconv -licucore -framework CoreFoundation -o build/miles_test && build/miles_test <folder>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "hle.h"
#include "host.h"
#include "proc.h"

const FnEntry FN_TABLE[] = {{0, 0}};
const int FN_COUNT = 0;
static int fails;
#define CHECK(name, cond) do { int ok_ = !!(cond); printf("%s %s\n", ok_ ? "ok  " : "FAIL", name); fails += !ok_; } while (0)
#define P64(p) ((uint64_t)(uintptr_t)(p))
static CPU C;
static uint64_t F(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static uint64_t ail(const char *name, int n, const uint64_t *a) { return call_guest(&C, rt_thunk("mss64.dll", name), n, (uint64_t *)a); }
#define AIL(name, ...) ail(name, sizeof((uint64_t[]){__VA_ARGS__}) / 8, (uint64_t[]){__VA_ARGS__})
#define AIL0(name) ail(name, 0, NULL)

static const char *DIR, REDIST[] = "*mss";
static uint8_t *slurp(const char *name, uint32_t *n) {
    char p[1024];
    snprintf(p, sizeof p, "%s/%s", DIR, name);
    FILE *f = fopen(p, "rb");
    if (!f) { printf("FAIL can't read %s\n", p); exit(1); }
    fseek(f, 0, SEEK_END);
    *n = (uint32_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *d = malloc(*n);
    fread(d, 1, *n, f), fclose(f);
    return d;
}

// the game's file callbacks (eDeviceSoundManager.cpp): open(name, UINTa *handle) -> U32, close(handle),
// seek(handle, S32, type) -> S32 position, read(handle, buffer, U32) -> U32; the handle is a FILE * here
static int OPENS, CLOSES;
HOST_IN(t, "test.dll", open, "Open") {
    char p[1024];
    snprintf(p, sizeof p, "%s/%s", DIR, ARG_STR(0));
    FILE *f = fopen(p, "rb");
    wr64(ARG(1), P64(f)), OPENS++;
    ret_i32(c, f != NULL);
}
HOST_IN(t, "test.dll", close, "Close") { fclose(ARG_PTR(0)), CLOSES++; }
HOST_IN(t, "test.dll", seek, "Seek") {
    FILE *f = ARG_PTR(0);
    fseek(f, (int32_t)ARG(1), (int)(uint32_t)ARG(2) == 2 ? SEEK_END : (uint32_t)ARG(2) == 1 ? SEEK_CUR : SEEK_SET);
    ret_i32(c, (uint32_t)ftell(f));
}
HOST_IN(t, "test.dll", read, "Read") { ret_i32(c, (uint32_t)fread(ARG_PTR(1), 1, (uint32_t)ARG(2), ARG_PTR(0))); }

// the mix written since byte `from` of the dump: mean |left|, mean |right|
static char DUMP[1100];
static long dump_size(void) { FILE *f = fopen(DUMP, "rb"); if (!f) return 44; fseek(f, 0, SEEK_END); long n = ftell(f); fclose(f); return n; }
static void dump_level(long from, double *l, double *r) {
    FILE *f = fopen(DUMP, "rb");
    int16_t s[2];
    double sl = 0, sr = 0;
    long n = 0;
    fseek(f, from, SEEK_SET);
    while (fread(s, 4, 1, f) == 1) sl += fabs(s[0]), sr += fabs(s[1]), n++;
    fclose(f);
    *l = n ? sl / n : 0, *r = n ? sr / n : 0;
}

static uint32_t rd(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rdq(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

int main(int argc, char **argv) {
    if (argc != 2) return fprintf(stderr, "usage: miles_test <folder with the extracted sounds>\n"), 2;
    DIR = argv[1];
    snprintf(DUMP, sizeof DUMP, "%s/mix_dump.wav", DIR);
    unlink(DUMP);
    setenv("AS64MAC_AUDIO_DUMP", DUMP, 1);
    rt_init();
    rt_thread_init(&C);

    CHECK("AIL_set_redist_directory returns its argument", AIL("AIL_set_redist_directory", P64(REDIST)) == P64(REDIST));
    CHECK("AIL_startup -> 1", (uint32_t)AIL0("AIL_startup") == 1);
    uint64_t dig = AIL("AIL_open_digital_driver", 44100, 16, 2, 0);
    CHECK("AIL_open_digital_driver: a driver whose dsHwnd (+0xf05) reads 0", dig && rdq((uint8_t *)(uintptr_t)dig + 0xf05) == 0);
    int32_t maxs = 0;
    CHECK("\"Maximum supported samples\" -> 64", (uint32_t)AIL("AIL_output_filter_driver_property", dig, P64("Maximum supported samples"), P64(&maxs), 0, 0) == 1 && maxs == 64);
    uint64_t cb[4] = {rt_thunk("test.dll", "Open"), rt_thunk("test.dll", "Close"), rt_thunk("test.dll", "Seek"), rt_thunk("test.dll", "Read")};
    AIL("AIL_set_file_callbacks", cb[0], cb[1], cb[2], cb[3]);

    // AIL_WAV_info + set_sample_info for every format sound.pak has
    static const struct { const char *file; uint32_t tag, ch, bits; } W[] = {
        {"t11_1ch_4b.wav", 0x11, 1, 4}, {"t1_1ch_16b.wav", 1, 1, 16}, {"t1_2ch_16b.wav", 1, 2, 16}, {"t1_1ch_8b.wav", 1, 1, 8}, {"t1_1ch_24b.wav", 1, 1, 24}};
    uint8_t *mono16 = NULL, info16[48];
    for (int k = 0; k < 5; k++) {
        uint32_t n;
        uint8_t *d = slurp(W[k].file, &n), info[48];
        memset(info, 0xcc, sizeof info);
        int ok = (uint32_t)AIL("AIL_WAV_info", P64(d), P64(info)) == 1;
        uint64_t data = rdq(info + 4);
        uint32_t len = rd(info + 12), rate = rd(info + 16), samples = rd(info + 32);
        ok = ok && rd(info) == W[k].tag && data > P64(d) && data + len <= P64(d) + n && rate >= 8000 && rate <= 48000 && rd(info + 20) == W[k].bits &&
             rd(info + 24) == W[k].ch && samples && (W[k].tag != 1 || samples == len / (W[k].ch * W[k].bits / 8)) && rdq(info + 40) == data;
        uint64_t s = AIL("AIL_allocate_sample_handle", dig);
        ok = ok && s && (uint32_t)AIL("AIL_set_sample_info", s, P64(info)) == 1;
        int32_t total = -1, cur = -1;
        AIL("AIL_sample_ms_position", s, P64(&total), P64(&cur));
        int32_t want = (int32_t)((uint64_t)samples * 1000 / rate);
        ok = ok && cur == 0 && abs(total - want) <= 30;  // IMA: the decoded length vs the fact chunk's
        char name[160];
        snprintf(name, sizeof name, "%s: WAV_info (format %#x, %u Hz, %u ch, %u bits, %u samples) + set_sample_info, %d ms", W[k].file, rd(info), rate,
                 rd(info + 24), rd(info + 20), samples, total);
        CHECK(name, ok);
        if (k == 1) mono16 = d, memcpy(info16, info, 48);
        AIL("AIL_release_sample_handle", s);
    }

    // volume levels: a mono voice at 0.25 left, 1.0 right (slots 1 and 2 in xmm1/xmm2)
    long from = dump_size();
    uint64_t s = AIL("AIL_allocate_sample_handle", dig);
    AIL("AIL_set_sample_info", s, P64(info16));
    AIL("AIL_set_sample_volume_levels", s, F(0.25f), F(1.0f));
    AIL("AIL_start_sample", s);
    CHECK("start_sample: SMP_PLAYING", (uint32_t)AIL("AIL_sample_status", s) == 4);
    usleep(600000);
    CHECK("  playing on: the byte position moved", (uint32_t)AIL("AIL_sample_position", s) > 0);
    AIL("AIL_end_sample", s);
    usleep(200000);
    double l, r;
    dump_level(from, &l, &r);
    printf("     mix: left %.1f right %.1f\n", l, r);
    CHECK("  in the mix, left/right = 0.25", r > 50 && fabs(l / r - 0.25) < 0.02);

    // 3D: listener at 0 facing +z, up +y (up in stack slots 4-6); the voice at +x is to the right
    AIL("AIL_set_listener_3D_position", dig, F(0), F(0), F(0));
    AIL("AIL_set_listener_3D_orientation", dig, F(0), F(0), F(1), F(0), F(1), F(0));
    AIL("AIL_set_sample_volume_levels", s, F(1), F(1));
    AIL("AIL_set_sample_3D_distances", s, F(1000), F(1), 1);
    AIL("AIL_set_sample_3D_position", s, F(10), F(0), F(0));
    from = dump_size();
    AIL("AIL_start_sample", s);
    usleep(600000);
    AIL("AIL_end_sample", s);
    usleep(200000);
    dump_level(from, &l, &r);
    printf("     mix: left %.1f right %.1f\n", l, r);
    CHECK("3D voice to the right: right much louder", r > 50 && l < r / 5);
    AIL("AIL_release_sample_handle", s);

    // a music stream read through the game's callbacks
    from = dump_size();
    uint64_t st = AIL("AIL_open_stream", dig, P64("music.mp3"), 0);
    CHECK("AIL_open_stream(music.mp3) through the file callbacks: opened and closed once", st && OPENS == 1 && CLOSES == 1);
    uint64_t ss = AIL("AIL_stream_sample_handle", st);
    AIL("AIL_set_sample_volume_levels", ss, F(0.5f), F(0.5f));
    AIL("AIL_set_stream_loop_count", st, 1);
    AIL("AIL_start_stream", st);
    usleep(800000);
    int32_t pos = (int32_t)AIL("AIL_stream_position", st);
    CHECK("  playing, position moving", (uint32_t)AIL("AIL_stream_status", st) == 4 && pos > 0);
    AIL("AIL_pause_stream", st, 1);
    CHECK("  paused: SMP_STOPPED", (uint32_t)AIL("AIL_stream_status", st) == 8);
    AIL("AIL_close_stream", st);
    dump_level(from, &l, &r);
    printf("     mix: left %.1f right %.1f\n", l, r);
    CHECK("  heard in the mix", l > 50 && r > 50);
    CHECK("  closed: status -1", (int32_t)AIL("AIL_stream_status", st) == -1);

    // the video player's ASI path: MP3 bytes in 4096-byte buffers
    uint32_t mn;
    uint8_t *mp3 = slurp("music.mp3", &mn);
    uint64_t prov = AIL("RIB_find_file_provider", P64("ASI codec"), P64("Input file types"), P64("1.mp3"));
    CHECK("RIB_find_file_provider(ASI codec, .mp3): a provider", prov != 0);
    uint64_t v = AIL("AIL_allocate_sample_handle", dig);
    AIL("AIL_set_sample_buffer_count", v, 2);
    AIL("AIL_set_sample_address", v, P64(mp3), 0x2000);
    AIL("AIL_set_sample_processor", v, 0, prov);
    uint32_t bs = (uint32_t)AIL("AIL_minimum_sample_buffer_size", dig, 44100, 3);
    void *buf = (void *)(uintptr_t)AIL("AIL_mem_alloc_lock_info", bs, P64(__FILE__), __LINE__);
    CHECK("  two buffers available", (uint32_t)AIL("AIL_sample_buffer_available", v) == 2);
    memcpy(buf, mp3 + 4096, bs);  // from the middle of a frame, as the video's audio may start
    AIL("AIL_load_sample_buffer", v, (uint64_t)-1, P64(buf), bs);
    memcpy(buf, mp3 + 4096 + bs, bs);
    AIL("AIL_load_sample_buffer", v, (uint64_t)-1, P64(buf), bs);
    int32_t total = 0;
    AIL("AIL_sample_ms_position", v, P64(&total), 0);
    printf("     last buffer: %d ms\n", total);
    CHECK("  two loads: none available, the last one ~0.1-0.4 s", (uint32_t)AIL("AIL_sample_buffer_available", v) == 0 && total > 100 && total < 400);
    AIL("AIL_load_sample_buffer", v, (uint64_t)-1, P64(buf), 0);
    AIL("AIL_mem_free_lock", P64(buf));
    AIL("AIL_release_sample_handle", v);
    free(mp3), free(mono16);

    AIL("AIL_close_digital_driver", dig);
    AIL0("AIL_shutdown");
    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails != 0;
}
