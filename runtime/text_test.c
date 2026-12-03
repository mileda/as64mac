// Self-test for kernel32's text functions added for inspection 2 Ö4 (kernel32_str.c FormatMessage, ...): called
// through their import thunks as guest code calls them, results checked against what Windows returns.
//   clang -O1 -w -ffp-contract=off -Iruntime runtime/rt.c runtime/proc.c runtime/hle.c runtime/kernel32*.c \
//       runtime/text_test.c -liconv -licucore \
//       -framework CoreFoundation -o build/text_test && build/text_test
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <util.h>

#include "hle.h"
#include "host.h"
#include "proc.h"

const FnEntry FN_TABLE[] = {{0, 0}};  // no lifted code here
const int FN_COUNT = 0;

static CPU C;
static int fails;
static uint64_t call(const char *fn, int n, const uint64_t *a) { return call_guest(&C, rt_thunk("kernel32.dll", fn), n, a); }
#define K(fn, ...) call(#fn, sizeof((uint64_t[]){__VA_ARGS__}) / 8, (uint64_t[]){__VA_ARGS__})
static uint32_t err(void) { return rd32(C.gs_base + TEB_LAST_ERROR); }
static uint64_t W(const char *s) { return (uint64_t)(uintptr_t)wstrdup_utf8(s); }  // leaked: a test
static char *U(uint64_t ws) { static char b[4096]; utf16_to_utf8(ws, b, sizeof b); return b; }
#define P64(p) ((uint64_t)(uintptr_t)(p))
#define CHECK(name, cond) do { int ok_ = !!(cond); printf("%s %s\n", ok_ ? "ok  " : "FAIL", name); fails += !ok_; } while (0)

int main(void) {
    rt_init();
    rt_thread_init(&C);
    enum { ALLOC = 0x100, IGNORE = 0x200, STRING = 0x400, SYSTEM = 0x1000, ARRAY = 0x2000, MAXW = 0xff };
    char a[256];
    uint16_t w[256];

    // FormatMessage
    uint32_t n = (uint32_t)K(FormatMessageA, SYSTEM | IGNORE, 0, 2, 0, P64(a), sizeof a, 0);
    CHECK("FormatMessageA(FROM_SYSTEM, 2) = Windows' text + CRLF", n == 44 && !strcmp(a, "The system cannot find the file specified.\r\n"));
    uint64_t p = 0;
    n = (uint32_t)K(FormatMessageW, SYSTEM | IGNORE | ALLOC | MAXW, 0, 0x80070005, 0x400, P64(&p), 0, 0);
    CHECK("FormatMessageW(ALLOCATE | MAX_WIDTH, HRESULT_FROM_WIN32(5)): line end becomes a space", n == 18 && !strcmp(U(p), "Access is denied. "));
    K(LocalFree, p);
    K(FormatMessageA, SYSTEM | IGNORE, 0, 193, 0, P64(a), sizeof a, 0);
    CHECK("  IGNORE_INSERTS keeps %1", !strcmp(a, "%1 is not a valid Win32 application.\r\n"));
    CHECK("  unknown id: 0, ERROR_MR_MID_NOT_FOUND", K(FormatMessageA, SYSTEM | IGNORE, 0, 0x12345, 0, P64(a), sizeof a, 0) == 0 && err() == 317);
    CHECK("  too small a buffer: 0, ERROR_INSUFFICIENT_BUFFER", K(FormatMessageA, SYSTEM | IGNORE, 0, 5, 0, P64(a), 19, 0) == 0 && err() == 122);
    uint64_t args[4] = {P64("disk"), (uint64_t)-7, 255, P64(W("wide"))};
    n = (uint32_t)K(FormatMessageA, STRING | ARRAY, P64("%1: %2!d! %3!04x!%%%n%0tail"), 0, 0, P64(a), sizeof a, P64(args));
    CHECK("FormatMessageA(FROM_STRING | ARGUMENT_ARRAY): inserts, !fmt!, %% %n %0", !strcmp(a, "disk: -7 00ff%\r\n") && n == 16);
    uint64_t va = P64(args);  // x64 va_list: a pointer to the 8-byte slots
    K(FormatMessageW, STRING, W("%4 & %1!S!"), 0, 0, P64(w), 256, P64(&va));
    CHECK("FormatMessageW(FROM_STRING, va_list): %4 wide, !S! narrow", !strcmp(U(P64(w)), "wide & disk"));

    // dates and times (en-US)
    uint16_t st[8] = {2026, 11, 0, 24, 15, 7, 9, 0};
    K(GetDateFormatW, 0x409, 0, P64(st), 0, P64(w), 256);
    CHECK("GetDateFormatW(en-US, short) 2026-11-24 = 11/24/2026", !strcmp(U(P64(w)), "11/24/2026"));
    K(GetDateFormatW, 0x400, 2, P64(st), 0, P64(w), 256);
    CHECK("  long: Tuesday, November 24, 2026 (day of week computed)", !strcmp(U(P64(w)), "Tuesday, November 24, 2026"));
    n = (uint32_t)K(GetDateFormatEx, W("en-US"), 0, P64(st), W("ddd dd MMM yy 'o''clock' gg"), 0, 0, 0);
    K(GetDateFormatEx, W("en-US"), 0, P64(st), W("ddd dd MMM yy 'o''clock' gg"), P64(w), 256, 0);
    CHECK("  GetDateFormatEx picture with quotes; size asked first", !strcmp(U(P64(w)), "Tue 24 Nov 26 o'clock A.D.") && n == 27);
    CHECK("  invalid date (Feb 30): ERROR_INVALID_PARAMETER", K(GetDateFormatW, 0x409, 0, P64(((uint16_t[8]){2026, 2, 0, 30})), 0, P64(w), 256) == 0 && err() == 87);
    K(GetTimeFormatW, 0x409, 0, P64(st), 0, P64(w), 256);
    CHECK("GetTimeFormatW(en-US) 15:07:09 = 3:07:09 PM", !strcmp(U(P64(w)), "3:07:09 PM"));
    K(GetTimeFormatW, 0x409, 2, P64(st), 0, P64(w), 256);
    CHECK("  TIME_NOSECONDS drops the seconds and their separator", !strcmp(U(P64(w)), "3:07 PM"));
    K(GetTimeFormatEx, W(""), 0, P64(st), 0, P64(w), 256);
    CHECK("  invariant locale: HH:mm:ss", !strcmp(U(P64(w)), "15:07:09"));
    K(GetTimeFormatW, 0x409, 1 | 4, P64(st), 0, P64(w), 256);
    CHECK("  TIME_NOMINUTESORSECONDS | TIME_NOTIMEMARKER = 3", !strcmp(U(P64(w)), "3"));
    CHECK("  too small: ERROR_INSUFFICIENT_BUFFER", K(GetTimeFormatW, 0x409, 0, P64(st), 0, P64(w), 5) == 0 && err() == 122);

    // numbers and currency
    K(GetNumberFormatEx, 0, 0, W("-1234567.891"), 0, P64(w), 256);
    CHECK("GetNumberFormatEx(user default, -1234567.891) = -1,234,567.89", !strcmp(U(P64(w)), "-1,234,567.89"));
    K(GetNumberFormatEx, 0, 0, W("0.995"), 0, P64(w), 256);
    CHECK("  0.995 rounds half up to 1.00", !strcmp(U(P64(w)), "1.00"));
    struct { uint32_t digits, lead, grouping; uint64_t dec, thou; uint32_t neg, pos; uint64_t sym; } nf = {0, 0, 32, P64(W(".")), P64(W(",")), 0, 0, 0};
    K(GetNumberFormatEx, 0, 0, W("-123456789"), P64(&nf), P64(w), 256);
    CHECK("  NUMBERFMTW grouping 32, negative order 0: (12,34,56,789)", !strcmp(U(P64(w)), "(12,34,56,789)"));
    nf.grouping = 30;
    K(GetNumberFormatEx, 0, 0, W("123456789"), P64(&nf), P64(w), 256);
    CHECK("  grouping 30: one separator only", !strcmp(U(P64(w)), "123456,789"));
    CHECK("  not a number: ERROR_INVALID_PARAMETER", K(GetNumberFormatEx, 0, 0, W("1e5"), 0, P64(w), 256) == 0 && err() == 87);
    nf.digits = 2, nf.lead = 1, nf.grouping = 3, nf.neg = 1, nf.pos = 0, nf.sym = P64(W("$"));
    K(GetCurrencyFormatEx, W("en-US"), 0, W("-1234.5"), P64(&nf), P64(w), 256, 0);
    CHECK("GetCurrencyFormatEx(CURRENCYFMTW, negative order 1) = -$1,234.50", !strcmp(U(P64(w)), "-$1,234.50"));

    // locale names, the user's country, the Windows zone name
    K(LCIDToLocaleName, 0x405, P64(w), 85, 0);
    CHECK("LCIDToLocaleName(0x405) = cs-CZ (macOS's ICU table)", !strcmp(U(P64(w)), "cs-CZ"));
    K(LCIDToLocaleName, 0x404, P64(w), 85, 0);
    CHECK("LCIDToLocaleName(0x404) = zh-TW (Windows' name; ICU: zh-Hant-TW)", !strcmp(U(P64(w)), "zh-TW"));
    K(LCIDToLocaleName, 0x40a, P64(w), 85, 0);
    CHECK("LCIDToLocaleName(0x40a) = es-ES_tradnl", !strcmp(U(P64(w)), "es-ES_tradnl"));
    K(LCIDToLocaleName, 0x804, P64(w), 85, 0);
    CHECK("LCIDToLocaleName(0x804) = zh-CN", !strcmp(U(P64(w)), "zh-CN"));
    CHECK("LocaleNameToLCID(zh-TW) = 0x404, (es-ES_tradnl) = 0x40a", K(LocaleNameToLCID, W("zh-TW"), 0) == 0x404 && K(LocaleNameToLCID, W("es-ES_tradnl"), 0) == 0x40a);
    CHECK("LocaleNameToLCID(de-DE) = 0x407, (NULL) = 0x409", K(LocaleNameToLCID, W("de-DE"), 0) == 0x407 && K(LocaleNameToLCID, 0, 0) == 0x409);
    K(ResolveLocaleName, W("de"), P64(w), 85);
    CHECK("ResolveLocaleName(de) = de-DE", !strcmp(U(P64(w)), "de-DE"));
    uint32_t geo = (uint32_t)K(GetUserGeoID, 16);
    K(GetGeoInfoW, geo, 4, P64(w), 8, 0);
    printf("     user country: %s\n", U(P64(w)));
    CHECK("GetUserGeoID + GetGeoInfoW(GEO_ISO2): two letters", strlen(U(P64(w))) == 2);
    uint8_t dtz[432];
    K(GetDynamicTimeZoneInformation, P64(dtz));
    printf("     Windows zone: %s\n", U(P64(dtz + 172)));
    CHECK("GetDynamicTimeZoneInformation: a Windows zone name", strstr(U(P64(dtz + 172)), "Time") != NULL);

    // the console: stderr on a pseudo-terminal (fd 2 swapped before its handle is first made), stdout a pipe
    {
        int master, slave, keep = dup(2), pfd[2];
        openpty(&master, &slave, NULL, NULL, &(struct winsize){.ws_row = 40, .ws_col = 132});
        pipe(pfd);
        int keep1 = dup(1);
        dup2(slave, 2), dup2(pfd[1], 1);
        uint64_t herr = K(GetStdHandle, (uint64_t)-12), hout = K(GetStdHandle, (uint64_t)-11);
        uint32_t mode = 0, written = 0;
        uint16_t sb[11] = {0};
        int ok_mode = K(GetConsoleMode, herr, P64(&mode)) == 1 && mode == 3 && K(GetConsoleMode, hout, P64(&mode)) == 0;
        int ok_sbi = K(GetConsoleScreenBufferInfo, herr, P64(sb)) == 1 && sb[0] == 132 && sb[1] == 40 && sb[8] == 39;
        int ok_w = K(WriteConsoleW, herr, P64(W("zł\n")), 3, P64(&written), 0) == 1 && written == 3;
        int ok_attach = K(AttachConsole, (uint64_t)-1) == 0 && err() == 5;
        dup2(keep, 2), dup2(keep1, 1);
        char got[16] = "";
        usleep(20000);
        read(master, got, sizeof got - 1);
        CHECK("GetConsoleMode: stderr on a terminal 0x3, stdout on a pipe FALSE", ok_mode);
        CHECK("GetConsoleScreenBufferInfo: the terminal's 132x40", ok_sbi);
        CHECK("WriteConsoleW: UTF-8 to the terminal", ok_w && !strncmp(got, "z\xc5\x82", 3));
        CHECK("AttachConsole: already on a console, ERROR_ACCESS_DENIED", ok_attach);
        CHECK("GetConsoleOutputCP = 65001", K(GetConsoleOutputCP, 0) == 65001);
    }
    // clipboard memory, process times
    uint64_t g = K(GlobalAlloc, 0x2040, 16);
    CHECK("GlobalAlloc(GMEM_DDESHARE | ZEROINIT) zeroed; GlobalLock gives it; GlobalUnlock 0", g && !((uint64_t *)(uintptr_t)g)[1] && K(GlobalLock, g) == g && K(GlobalUnlock, g) == 0);
    uint64_t times[4];
    for (volatile int i = 0; i < 30000000; i++) {}
    CHECK("GetProcessTimes(current): started before now, some user time", K(GetProcessTimes, (uint64_t)-1, P64(&times[0]), P64(&times[1]), P64(&times[2]), P64(&times[3])) == 1 &&
          times[0] > 116444736000000000ull + 17000000000000000ull && times[3] > 0);

    {  // CompareStringOrdinal (AS64 1.2.10: shared match file paths)
        CHECK("CompareStringOrdinal: equal ignoring case", (uint32_t)K(CompareStringOrdinal, P64(u"Saves\\a.SAV"), -1, P64(u"saves\\A.sav"), -1, 1) == 2);
        CHECK("CompareStringOrdinal: case counts otherwise ('S' < 's')", (uint32_t)K(CompareStringOrdinal, P64(u"S"), -1, P64(u"s"), -1, 0) == 1);
        CHECK("CompareStringOrdinal: lengths given, prefix is less", (uint32_t)K(CompareStringOrdinal, P64(u"abc"), 2, P64(u"abc"), 3, 0) == 1);
        CHECK("CompareStringOrdinal: NULL with a length -> 0", (uint32_t)K(CompareStringOrdinal, 0, 3, P64(u"a"), 1, 0) == 0);
    }
    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails != 0;
}
