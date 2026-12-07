// Self-test for runtime/kernel32_file.c: each function is called through its import thunk as guest code calls it
// (call_guest), in a fresh directory under $TMPDIR, and its results and last errors checked against Windows behaviour.
//   clang -O1 -w -ffp-contract=off -Iruntime runtime/rt.c runtime/proc.c runtime/hle.c runtime/kernel32*.c \
//       runtime/file_test.c -liconv -licucore -framework CoreFoundation -o build/file_test && build/file_test
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "hle.h"
#include "host.h"
#include "proc.h"

const FnEntry FN_TABLE[] = {{0, 0}};  // no lifted code here
const int FN_COUNT = 0;

static CPU C;
static int fails;
#define CHECK(name, got, want)                                                                                         \
    do {                                                                                                               \
        uint64_t g_ = (uint64_t)(got), w_ = (uint64_t)(want);                                                          \
        if (g_ != w_) printf("FAIL %-50s got %#llx want %#llx\n", name, (unsigned long long)g_, (unsigned long long)w_); \
        else printf("ok   %s\n", name);                                                                                \
        fails += g_ != w_;                                                                                             \
    } while (0)

// B1 (teftiş 2026-12-01): two threads ReadFile one handle at explicit OVERLAPPED offsets, as Archive.cpp readFileAt
enum { RACE_BLK = 4096, RACE_NB = 64, RACE_ITER = 5000 };
static uint64_t RACE_H;
static int RACE_BAD[2];
static void *race_reader(void *arg) {
    int id = (int)(intptr_t)arg;
    CPU *c = calloc(1, sizeof *c);
    rt_thread_init(c);
    static uint8_t bufs[2][RACE_BLK];
    uint8_t *buf = bufs[id];
    for (int i = 0; i < RACE_ITER; i++) {
        uint32_t blk = (uint32_t)((i * 7 + id * 31) % RACE_NB), got = 0;
        uint64_t ov[4] = {0, 0, (uint64_t)blk * RACE_BLK, 0};  // Offset @16 (OffsetHigh 0)
        uint64_t a[5] = {RACE_H, (uint64_t)(uintptr_t)buf, RACE_BLK, (uint64_t)(uintptr_t)&got, (uint64_t)(uintptr_t)ov};
        call_guest(c, rt_thunk("kernel32.dll", "ReadFile"), 5, a);
        RACE_BAD[id] += got != RACE_BLK || buf[0] != (uint8_t)blk || buf[RACE_BLK - 1] != (uint8_t)blk;
    }
    return NULL;
}
static uint64_t call(const char *fn, int n, const uint64_t *a) { return call_guest(&C, rt_thunk("kernel32.dll", fn), n, a); }
#define K(fn, ...) call(#fn, sizeof((uint64_t[]){__VA_ARGS__}) / 8, (uint64_t[]){__VA_ARGS__})
static uint32_t err(void) { return rd32(C.gs_base + TEB_LAST_ERROR); }
static uint64_t W(const char *s) { return (uint64_t)(uintptr_t)wstrdup_utf8(s); }  // leaked: a test
static char *U(uint64_t ws) { static char b[4096]; utf16_to_utf8(ws, b, sizeof b); return b; }
#define P64(p) ((uint64_t)(uintptr_t)(p))

int main(void) {
    rt_init();
    rt_thread_init(&C);
    char dir[1024], win[1100];
    snprintf(dir, sizeof dir, "%s/as64mac_file_test_XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
    if (!mkdtemp(dir) || chdir(dir)) { perror(dir); return 2; }
    char real[1024];
    realpath(".", real);
    win_path(real, win, sizeof win);
    enum { GR = 0x80000000u, GW = 0x40000000u, CREATE_NEW = 1, CREATE_ALWAYS = 2, OPEN_EXISTING = 3, OPEN_ALWAYS = 4 };
    const uint64_t BAD = ~0ull;

    // create, write, read back, sizes, seeks
    uint64_t h = K(CreateFileW, W("a.txt"), GR | GW, 0, 0, CREATE_NEW, 0x80, 0);
    CHECK("CreateFileW CREATE_NEW new file", h != BAD && err() == 0, 1);
    uint32_t n = 0;
    CHECK("WriteFile 5 bytes", K(WriteFile, h, P64("hello"), 5, P64(&n), 0) && n == 5, 1);
    CHECK("SetFilePointer to 1", (uint32_t)K(SetFilePointer, h, 1, 0, 0), 1);
    char buf[16] = {0};
    CHECK("ReadFile 10 at 1 -> 4", K(ReadFile, h, P64(buf), 10, P64(&n), 0) && n == 4 && !memcmp(buf, "ello", 4), 1);
    CHECK("ReadFile at EOF: TRUE, 0 bytes", K(ReadFile, h, P64(buf), 10, P64(&n), 0) && n == 0, 1);
    uint32_t hi = 7;
    CHECK("GetFileSize", (uint32_t)K(GetFileSize, h, P64(&hi)) == 5 && hi == 0, 1);
    int64_t pos = -1;
    CHECK("SetFilePointerEx end-2", K(SetFilePointerEx, h, (uint64_t)-2, P64(&pos), 2) && pos == 3, 1);
    CHECK("SetFilePointerEx before start fails", K(SetFilePointerEx, h, (uint64_t)-10, P64(&pos), 1), 0);
    CHECK("  ERROR_NEGATIVE_SEEK", err(), 131);
    CHECK("  pointer unchanged", K(SetFilePointerEx, h, 0, P64(&pos), 1) && pos == 3, 1);
    CHECK("SetEndOfFile truncates at 3", K(SetEndOfFile, h) && K(GetFileSizeEx, h, P64(&pos)) && pos == 3, 1);
    // OVERLAPPED: reads at its offset, InternalHigh = bytes
    uint64_t ov[4] = {0, 0, 1, 0};  // Offset 1
    CHECK("ReadFile OVERLAPPED offset 1", K(ReadFile, h, P64(buf), 2, 0, P64(ov)) && ov[1] == 2 && !memcmp(buf, "el", 2), 1);
    CHECK("GetFileType disk", K(GetFileType, h), 1);
    CHECK("CloseHandle", K(CloseHandle, h), 1);
    CHECK("ReadFile on closed handle fails", K(ReadFile, h, P64(buf), 1, P64(&n), 0) == 0 && err() == 6, 1);

    CHECK("CreateFileW CREATE_NEW existing fails", K(CreateFileW, W("a.txt"), GR, 0, 0, CREATE_NEW, 0, 0), BAD);
    CHECK("  ERROR_FILE_EXISTS", err(), 80);
    h = K(CreateFileW, W("a.txt"), GR, 0, 0, OPEN_ALWAYS, 0, 0);
    CHECK("OPEN_ALWAYS existing: ERROR_ALREADY_EXISTS", h != BAD && err() == 183, 1);
    K(CloseHandle, h);
    // share mode 0 and FILE_FLAG_DELETE_ON_CLOSE (TODO 75: mp.cpp's Steam P2P claim, OPEN_ALWAYS + both)
    enum { SHARE_READ = 1, DELETE_ON_CLOSE = 0x04000000 };
    h = K(CreateFileW, W("claim.lock"), GR | GW, 0, 0, OPEN_ALWAYS, 0x100 | DELETE_ON_CLOSE, 0);
    CHECK("claim: share 0 + DELETE_ON_CLOSE opens", h != BAD && err() == 0, 1);
    K(WriteFile, h, P64("x"), 1, P64(&n), 0);
    CHECK("  a second share-0 open: ERROR_SHARING_VIOLATION", K(CreateFileW, W("claim.lock"), GR | GW, 0, 0, OPEN_ALWAYS, 0, 0) == BAD && err() == 32, 1);
    CHECK("  a refused CREATE_ALWAYS leaves the holder's bytes", K(CreateFileW, W("claim.lock"), GW, 0, 0, CREATE_ALWAYS, 0, 0) == BAD && err() == 32 && K(GetFileSize, h, 0) == 1, 1);
    uint64_t h2 = K(CreateFileW, W("claim.lock"), GR, SHARE_READ, 0, OPEN_EXISTING, 0, 0);
    CHECK("  a sharing open is let in (shortcut: not enforced)", h2 != BAD, 1);
    K(CloseHandle, h2);
    CHECK("  the file is there while held", K(GetFileAttributesW, W("claim.lock")) != 0xffffffffu, 1);
    K(CloseHandle, h);
    CHECK("  gone after the last close", K(GetFileAttributesW, W("claim.lock")) == 0xffffffffu, 1);
    h = K(CreateFileW, W("claim.lock"), GR | GW, 0, 0, CREATE_ALWAYS, 0, 0);
    CHECK("  share 0 again after the holder closed", h != BAD, 1);
    K(CloseHandle, h);
    CHECK("  no DELETE_ON_CLOSE: stays", K(GetFileAttributesW, W("claim.lock")) != 0xffffffffu, 1);
    K(DeleteFileW, W("claim.lock"));
    CHECK("OPEN_EXISTING missing file", K(CreateFileW, W("nope.txt"), GR, 0, 0, OPEN_EXISTING, 0, 0), BAD);
    CHECK("  ERROR_FILE_NOT_FOUND", err(), 2);
    CHECK("OPEN_EXISTING missing dir", K(CreateFileW, W("nodir\\x.txt"), GR, 0, 0, OPEN_EXISTING, 0, 0), BAD);
    CHECK("  ERROR_PATH_NOT_FOUND", err(), 3);
    CHECK("another drive: path not found", K(CreateFileW, W("C:\\x.txt"), GR, 0, 0, OPEN_EXISTING, 0, 0) == BAD && err() == 3, 1);

    // attributes
    uint8_t ad[36];
    CHECK("GetFileAttributesExW file: ARCHIVE, size 3", K(GetFileAttributesExW, W("A.TXT"), 0, P64(ad)) && rd32(P64(ad)) == 0x20 && rd32(P64(ad) + 32) == 3, 1);
    CHECK("GetFileAttributesW dir", (uint32_t)K(GetFileAttributesW, W(".")), 0x10);
    CHECK("GetFileAttributesW missing", (uint32_t)K(GetFileAttributesW, W("nope")) == 0xffffffffu && err() == 2, 1);
    CHECK("SetFileAttributesW READONLY", K(SetFileAttributesW, W("a.txt"), 1) && (uint32_t)K(GetFileAttributesW, W("a.txt")) == 0x21, 1);
    CHECK("SetFileAttributesW NORMAL", K(SetFileAttributesW, W("a.txt"), 0x80) && (uint32_t)K(GetFileAttributesW, W("a.txt")) == 0x20, 1);

    // directories, copy, move, delete
    CHECK("CreateDirectoryW", K(CreateDirectoryW, W("sub"), 0), 1);
    CHECK("CreateDirectoryW again: ERROR_ALREADY_EXISTS", K(CreateDirectoryW, W("sub"), 0) == 0 && err() == 183, 1);
    CHECK("CopyFileExW", K(CopyFileExW, W("a.txt"), W("sub\\b.txt"), 0, 0, 0, 0), 1);
    CHECK("CopyFileExW FAIL_IF_EXISTS", K(CopyFileExW, W("a.txt"), W("sub\\b.txt"), 0, 0, 0, 1) == 0 && err() == 80, 1);
    CHECK("MoveFileExW onto existing fails", K(MoveFileExW, W("a.txt"), W("sub\\b.txt"), 0) == 0 && err() == 183, 1);
    CHECK("MoveFileExW REPLACE_EXISTING", K(MoveFileExW, W("a.txt"), W("sub/b.txt"), 1), 1);
    CHECK("MoveFileExW case change only", K(MoveFileExW, W("sub\\b.txt"), W("sub\\B.txt"), 0), 1);
    CHECK("RemoveDirectoryW non-empty: ERROR_DIR_NOT_EMPTY", K(RemoveDirectoryW, W("sub"), 0) == 0 && err() == 145, 1);

    // enumeration
    uint8_t fd[592];
    h = K(FindFirstFileW, W("sub\\*.*"), P64(fd));
    int names = 0, found_b = 0;
    for (int ok = h != BAD; ok; ok = (int)K(FindNextFileW, h, P64(fd))) {
        names++;
        found_b |= !strcmp(U(P64(fd) + 44), "B.txt") && rd32(P64(fd) + 32) == 3;
    }
    CHECK("FindFirst/NextFileW *.*: . .. B.txt", names == 3 && found_b, 1);
    CHECK("  ends with ERROR_NO_MORE_FILES", err(), 18);
    CHECK("FindClose", K(FindClose, h), 1);
    CHECK("FindFirstFileW b??txt (no match)", K(FindFirstFileW, W("sub\\b??txt"), P64(fd)) == BAD && err() == 2, 1);
    h = K(FindFirstFileExW, W("sub\\B.T?T"), 0, P64(fd), 0, 0, 0);
    CHECK("FindFirstFileExW B.T?T (case-insensitive)", h != BAD && !strcmp(U(P64(fd) + 44), "B.txt"), 1);
    K(FindClose, h);
    // NTFS order: . .. first, then by upcased UTF-16 ('[' 0x5b sorts between 'Z' and '_'), whatever readdir gives
    mkdir("ord", 0755);
    const char *mk[] = {"_x", "b", "[", "Z", "a1", "A"}, *order = ". .. A a1 b Z [ _x ";
    for (int k = 0; k < 6; k++) { char p[16]; snprintf(p, sizeof p, "ord/%s", mk[k]); fclose(fopen(p, "w")); }
    char got[64] = "";
    h = K(FindFirstFileW, W("ord\\*"), P64(fd));
    for (int ok = h != BAD; ok; ok = (int)K(FindNextFileW, h, P64(fd))) strcat(strcat(got, U(P64(fd) + 44)), " ");
    K(FindClose, h);
    if (strcmp(got, order)) printf("     order: %s\n", got);
    CHECK("FindFirst/NextFileW: NTFS name order", strcmp(got, order), 0);
    CHECK("FindFirstFileW missing dir", K(FindFirstFileW, W("nodir\\*"), P64(fd)) == BAD && err() == 3, 1);

    CHECK("DeleteFileW", K(DeleteFileW, W("sub\\B.txt")), 1);
    CHECK("DeleteFileW missing", K(DeleteFileW, W("sub\\B.txt")) == 0 && err() == 2, 1);
    CHECK("RemoveDirectoryW", K(RemoveDirectoryW, W("sub")), 1);

    // paths
    uint16_t out[1024];
    uint64_t part = 0;
    char want[1200];
    snprintf(want, sizeof want, "%s\\x\\z.txt", win);
    uint32_t r = (uint32_t)K(GetFullPathNameW, W("x\\.\\y\\..\\\\z.txt"), 1024, P64(out), P64(&part));
    CHECK("GetFullPathNameW resolves . .. //", r == strlen(want) && !strcmp(U(P64(out)), want), 1);
    CHECK("  file part", part == P64(out) + 2 * (strlen(want) - 5), 1);
    r = (uint32_t)K(GetFullPathNameW, W("Z:\\a\\..\\..\\b\\"), 1024, P64(out), P64(&part));
    CHECK("GetFullPathNameW above root, trailing \\", !strcmp(U(P64(out)), "Z:\\b\\") && r == 5 && part == 0, 1);
    CHECK("GetFullPathNameW small buffer: needed size", (uint32_t)K(GetFullPathNameW, W("Z:\\abc"), 3, P64(out), 0), 7);
    r = (uint32_t)K(GetCurrentDirectoryW, 1024, P64(out));
    CHECK("GetCurrentDirectoryW", r == strlen(win) && !strcmp(U(P64(out)), win), 1);
    r = (uint32_t)K(GetTempPathW, 1024, P64(out));
    CHECK("GetTempPathW ends with \\", r > 3 && out[r - 1] == '\\', 1);
    uint32_t u = (uint32_t)K(GetTempFileNameW, W(win), W("tmpfile"), 0, P64(out));
    char tn[1200];
    snprintf(tn, sizeof tn, "%s\\tmp%X.tmp", win, u);
    CHECK("GetTempFileNameW creates <dir>\\tmp<hex>.tmp", u && !strcmp(U(P64(out)), tn) && (uint32_t)K(GetFileAttributesW, P64(out)) == 0x20, 1);
    K(DeleteFileW, P64(out));

    // times
    uint64_t ft = 116444736000000000ull + 10000000ull * 86400 + 234 * 10000ull;  // 1970-01-02 (a Friday) 00:00:00.234
    uint16_t st[8];
    CHECK("FileTimeToSystemTime", K(FileTimeToSystemTime, P64(&ft), P64(st)) && st[0] == 1970 && st[1] == 1 && st[2] == 5 && st[3] == 2 &&
          st[6] == 0 && st[7] == 234, 1);
    uint64_t back = 0;
    CHECK("SystemTimeToFileTime round trip", K(SystemTimeToFileTime, P64(st), P64(&back)) && back == ft, 1);
    uint16_t feb30[8] = {2026, 2, 0, 30, 0, 0, 0, 0};
    CHECK("SystemTimeToFileTime Feb 30 fails", K(SystemTimeToFileTime, P64(feb30), P64(&back)), 0);
    {  // SetFileTime's creation time (AS64 1.2.15 running flag), read back by GetFileTime
        uint64_t th = K(CreateFileW, W("ct.txt"), GR | GW, 0, 0, CREATE_NEW, 0x80, 0), cre = ft + 10000000ull * 3600 * 24 * 365 * 20, got = 0;
        CHECK("SetFileTime creation", K(SetFileTime, th, P64(&cre), 0, 0) && K(GetFileTime, th, P64(&got), 0, 0) && got == cre, 1);
        K(CloseHandle, th);
    }
    uint64_t a = 5, b = 7;
    CHECK("CompareFileTime", (uint32_t)K(CompareFileTime, P64(&a), P64(&b)) == 0xffffffffu && K(CompareFileTime, P64(&b), P64(&a)) == 1, 1);
    // DOS 2000-01-01 12:30:10 -> 946729810 s
    uint64_t dft = 0;
    CHECK("DosDateTimeToFileTime", K(DosDateTimeToFileTime, (20u << 9) | (1 << 5) | 1, (12u << 11) | (30 << 5) | 5, P64(&dft)) &&
          dft == (946729810ull + 11644473600ull) * 10000000, 1);

    CHECK("GetStdHandle(STD_ERROR_HANDLE) has a type", K(GetFileType, K(GetStdHandle, (uint32_t)-12)) != 0, 1);
    CHECK("CloseHandle on std handle keeps it", K(CloseHandle, K(GetStdHandle, (uint32_t)-12)) && K(GetFileType, K(GetStdHandle, (uint32_t)-12)) != 0, 1);

    {
        FILE *f = fopen("race.bin", "wb");
        for (int b = 0; b < RACE_NB; b++) for (int k = 0; k < RACE_BLK; k++) fputc(b, f);
        fclose(f);
        RACE_H = K(CreateFileW, W("race.bin"), GR, 1, 0, OPEN_EXISTING, 0x40000000u, 0);  // FILE_FLAG_OVERLAPPED
        pthread_t t[2];
        for (int k = 0; k < 2; k++) pthread_create(&t[k], NULL, race_reader, (void *)(intptr_t)k);
        for (int k = 0; k < 2; k++) pthread_join(t[k], NULL);
        printf("     concurrent OVERLAPPED reads: %d + %d wrong of %d\n", RACE_BAD[0], RACE_BAD[1], 2 * RACE_ITER);
        CHECK("two threads ReadFile one handle at OVERLAPPED offsets: every block right", RACE_H != BAD && !RACE_BAD[0] && !RACE_BAD[1], 1);
        uint64_t ov[4] = {0, 0, 5 * RACE_BLK, 0};
        uint8_t b1 = 0;
        uint32_t got = 0;
        CHECK("  a synchronous handle's pointer moves past an OVERLAPPED read", (h = K(CreateFileW, W("race.bin"), GR, 1, 0, OPEN_EXISTING, 0, 0)) != BAD &&
              K(ReadFile, h, P64(&b1), 1, P64(&got), P64(ov)) && b1 == 5 && K(ReadFile, h, P64(&b1), 1, P64(&got), 0) && b1 == 5 &&
              (uint32_t)K(SetFilePointer, h, 0, 0, 1) == 5 * RACE_BLK + 2, 1);
        K(CloseHandle, h), K(CloseHandle, RACE_H), K(DeleteFileW, W("race.bin"));
    }

    if (chdir("/") || rmdir(dir)) perror("cleanup");
    // time zones: the host's, against GetLocalTime; then fixed CET and Sydney rules at and around their changeovers
    {
        uint8_t tz[172], cet[172] = {0}, syd[172] = {0};
        uint16_t utc[8], loc[8], got[8];
        uint32_t id = (uint32_t)K(GetTimeZoneInformation, P64(tz));
        K(GetSystemTime, P64(utc)), K(GetLocalTime, P64(loc));
        int ok = K(SystemTimeToTzSpecificLocalTime, P64(tz), P64(utc), P64(got)) == 1;
        printf("     host zone: id %u, bias %d, DST bias %d, DST from %u/%u/%u %u:00 to %u/%u/%u %u:00\n", id, *(int32_t *)tz,
               *(int32_t *)(tz + 168), tz[152 + 2], tz[152 + 6], tz[152 + 4], tz[152 + 8], tz[68 + 2], tz[68 + 6], tz[68 + 4], tz[68 + 8]);
        CHECK("GetTimeZoneInformation + SystemTimeToTzSpecificLocalTime(now) = GetLocalTime", ok && !memcmp(got, loc, 12) && id <= 2, 1);
        // CET: bias -60, DST -60 from the last Sunday of March 02:00 to the last Sunday of October 03:00
        *(int32_t *)cet = -60, *(int32_t *)(cet + 168) = -60;
        uint16_t on[8] = {0, 3, 0, 5, 2, 0, 0, 0}, off[8] = {0, 10, 0, 5, 3, 0, 0, 0};
        memcpy(cet + 152, on, 16), memcpy(cet + 68, off, 16);
        // Sydney: bias -600, DST -60 from the first Sunday of October 02:00 to the first Sunday of April 03:00
        *(int32_t *)syd = -600, *(int32_t *)(syd + 168) = -60;
        uint16_t son[8] = {0, 10, 0, 1, 2, 0, 0, 0}, soff[8] = {0, 4, 0, 1, 3, 0, 0, 0};
        memcpy(syd + 152, son, 16), memcpy(syd + 68, soff, 16);
        const struct { uint8_t *z; uint16_t y, mo, d, h, mi, wh, wmi, wd; } T[] = {
            {cet, 2026, 1, 15, 12, 0, 13, 0, 15}, {cet, 2026, 7, 1, 12, 0, 14, 0, 1},
            {cet, 2026, 3, 29, 0, 59, 1, 59, 29}, {cet, 2026, 3, 29, 1, 0, 3, 0, 29},     // DST begins 01:00 UTC
            {cet, 2026, 10, 25, 0, 59, 2, 59, 25}, {cet, 2026, 10, 25, 1, 0, 2, 0, 25},   // and ends 01:00 UTC
            {syd, 2026, 1, 15, 0, 0, 11, 0, 15}, {syd, 2026, 7, 1, 0, 0, 10, 0, 1},       // southern: DST over new year
        };
        int all = 1;
        for (unsigned i = 0; i < sizeof T / sizeof T[0]; i++) {
            uint16_t u[8] = {T[i].y, T[i].mo, 0, T[i].d, T[i].h, T[i].mi, 0, 0};
            K(SystemTimeToTzSpecificLocalTime, P64(T[i].z), P64(u), P64(got));
            if (got[4] != T[i].wh || got[5] != T[i].wmi || got[3] != T[i].wd) all = 0, printf("     case %u: %u-%u %u:%02u\n", i, got[1], got[3], got[4], got[5]);
        }
        CHECK("SystemTimeToTzSpecificLocalTime: CET and Sydney rules, both changeovers to the minute", all, 1);
    }

    {  // wevtapi (AS64 1.2.15's previous-run notice) under a HOME of its own: a runtime crash event, three macOS
       // crash reports (one before the query's time, one 5 s after the runtime event = the same crash, one 60 s on)
        char home[1100], rep[1200], line[512];
        snprintf(home, sizeof home, "%s/home", dir);
        snprintf(rep, sizeof rep, "%s/Library/Logs/DiagnosticReports", home);
        char cmd[1300];
        snprintf(cmd, sizeof cmd, "mkdir -p '%s'", rep);
        system(cmd);
        setenv("HOME", home, 1);
        time_t now = time(NULL) - 120;  // the "run" began 2 minutes ago
        struct tm b;
        gmtime_r(&now, &b);
        rt_crash_event(0xc0000005u, 0x1234);  // no image there: module "unknown", offset the address
        const int ips_at[3] = {-600, 5, 60};   // seconds from now (+120)
        for (int i = 0; i < 3; i++) {
            time_t t = time(NULL) + ips_at[i];
            struct tm l;
            localtime_r(&t, &l);
            char ts[64], f[1300];
            strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S.00 %z", &l);
            snprintf(f, sizeof f, "%s/as64mac.new-test-%d.ips", rep, i);
            FILE *o = fopen(f, "w");
            fprintf(o, "{\"app_name\":\"as64mac.new\",\"timestamp\":\"%s\",\"name\":\"as64mac.new\"}\n{}\n", ts);
            fclose(o);
        }
        snprintf(line, sizeof line, "*[System[Provider[@Name='Application Error' or @Name='Application Hang'] and "
                 "TimeCreated[@SystemTime>='%04d-%02d-%02dT%02d:%02d:%02d.000Z']]]", b.tm_year + 1900, b.tm_mon + 1,
                 b.tm_mday, b.tm_hour, b.tm_min, b.tm_sec);
        uint64_t q = call_guest(&C, rt_thunk("wevtapi.dll", "EvtQuery"), 4, (uint64_t[]){0, W("Application"), W(line), 0x201});
        uint64_t ev[16] = {0};
        uint32_t got = 0;
        int ok = q && call_guest(&C, rt_thunk("wevtapi.dll", "EvtNext"), 6, (uint64_t[]){q, 16, P64(ev), 0, 0, P64(&got)});
        char xml[2][1200] = {{0}};
        uint16_t buf[2048];
        for (uint32_t i = 0; ok && i < got && i < 2; i++) {
            uint32_t used = 0, props = 0;
            uint64_t small = call_guest(&C, rt_thunk("wevtapi.dll", "EvtRender"), 7, (uint64_t[]){0, ev[i], 1, 8, P64(buf), P64(&used), P64(&props)});
            ok &= !small && err() == 122 && used > 8;
            ok &= (int)call_guest(&C, rt_thunk("wevtapi.dll", "EvtRender"), 7, (uint64_t[]){0, ev[i], 1, sizeof buf, P64(buf), P64(&used), P64(&props)});
            snprintf(xml[i], sizeof xml[i], "%s", U(P64(buf)));
            call_guest(&C, rt_thunk("wevtapi.dll", "EvtClose"), 1, (uint64_t[]){ev[i]});
        }
        uint32_t more = 1;
        int end = !call_guest(&C, rt_thunk("wevtapi.dll", "EvtNext"), 6, (uint64_t[]){q, 16, P64(ev), 0, 0, P64(&more)}) && !more && err() == 259;
        call_guest(&C, rt_thunk("wevtapi.dll", "EvtClose"), 1, (uint64_t[]){q});
        printf("     %s\n     %s\n", xml[0], xml[1]);
        CHECK("EvtQuery/EvtNext: the runtime event and the later crash report, the old and the duplicate one left out", ok && got == 2 && end, 1);
        CHECK("  runtime event: Application Error, as64.exe, module unknown, c0000005, offset 0x1234",
              strstr(xml[0], "<Provider Name='Application Error'/>") && strstr(xml[0], "<Data>as64.exe</Data>") &&
              strstr(xml[0], "<Data>unknown</Data>") && strstr(xml[0], "<Data>c0000005</Data>") &&
              strstr(xml[0], "<Data>0x0000000000001234</Data>") && strstr(xml[0], "SystemTime='") != NULL, 1);
        CHECK("  crash report: one Data (the game says \"a crash at\")", strstr(xml[1], "<Data>as64.exe</Data></EventData>") != NULL, 1);
    }
    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails != 0;
}
