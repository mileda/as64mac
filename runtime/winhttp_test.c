// Self-test for runtime/winhttp.c: WinHttpCrackUrl cases, and the updater's one real request (UpdateHttp.cpp
// fetchLatestTag): HEAD https://github.com/Pannoniae/as64/releases/latest without following the redirect, status 30x and
// a Location with /releases/tag/. Needs the network (the request is what AS64 itself sends at every start).
//   clang -O1 -w -ffp-contract=off -Iruntime runtime/rt.c runtime/proc.c runtime/hle.c runtime/kernel32*.c \
//       runtime/winhttp.c runtime/winhttp_test.c -lcurl -liconv -licucore -framework CoreFoundation -o build/winhttp_test && build/winhttp_test
#include <stdio.h>
#include <string.h>

#include "hle.h"
#include "host.h"
#include "proc.h"

const FnEntry FN_TABLE[] = {{0, 0}};
const int FN_COUNT = 0;

static CPU C;
static int fails;
#define CHECK(name, got, want)                                                                                         \
    do {                                                                                                               \
        uint64_t g_ = (uint64_t)(got), w_ = (uint64_t)(want);                                                          \
        if (g_ != w_) printf("FAIL %-52s got %#llx want %#llx\n", name, (unsigned long long)g_, (unsigned long long)w_); \
        else printf("ok   %s\n", name);                                                                                \
        fails += g_ != w_;                                                                                             \
    } while (0)
#define NA(...) sizeof((uint64_t[]){__VA_ARGS__}) / 8, (uint64_t[]){__VA_ARGS__}
#define P64(p) ((uint64_t)(uintptr_t)(p))
#define W(fn, ...) call_guest(&C, rt_thunk("winhttp.dll", #fn), NA(__VA_ARGS__))
static uint32_t last_error(void) { return (uint32_t)call_guest(&C, rt_thunk("kernel32.dll", "GetLastError"), 0, NULL); }
static int wstr_is(const uint16_t *w, const char *s) {
    while (*s && *w == (uint8_t)*s) w++, s++;
    return !*s && !*w;
}

int main(void) {
    rt_init();
    rt_thread_init(&C);
    // WinHttpCrackUrl with caller buffers, as downloadFile does
    uint8_t comp[104] = {0};
    uint16_t host[256], path[2048];
    uint64_t v;
    *(uint32_t *)comp = 104;
    v = P64(host), memcpy(comp + 24, &v, 8), *(uint32_t *)(comp + 32) = 256;
    v = P64(path), memcpy(comp + 72, &v, 8), *(uint32_t *)(comp + 80) = 2048;
    CHECK("CrackUrl https", (uint32_t)W(WinHttpCrackUrl, P64(u"https://github.com/a/b/releases/download/1.0.3/AS64.7z"), 0, 0, P64(comp)), 1);
    CHECK("  scheme HTTPS", *(uint32_t *)(comp + 20), 2);
    CHECK("  port 443", *(uint16_t *)(comp + 36), 443);
    CHECK("  host", wstr_is(host, "github.com") && *(uint32_t *)(comp + 32) == 10, 1);
    CHECK("  path", wstr_is(path, "/a/b/releases/download/1.0.3/AS64.7z"), 1);
    *(uint32_t *)(comp + 32) = 256, *(uint32_t *)(comp + 80) = 2048;
    CHECK("CrackUrl port, query on path", (uint32_t)W(WinHttpCrackUrl, P64(u"http://h.example:8080/x?y=1"), 0, 0, P64(comp)), 1);
    CHECK("  scheme HTTP, port", *(uint32_t *)(comp + 20) == 1 && *(uint16_t *)(comp + 36) == 8080, 1);
    CHECK("  host, path", wstr_is(host, "h.example") && wstr_is(path, "/x?y=1"), 1);
    *(uint32_t *)(comp + 32) = 4;
    CHECK("CrackUrl small buffer fails", (uint32_t)W(WinHttpCrackUrl, P64(u"https://github.com/"), 0, 0, P64(comp)), 0);
    CHECK("  ERROR_INSUFFICIENT_BUFFER", last_error(), 122);
    *(uint32_t *)(comp + 32) = 256;
    CHECK("CrackUrl ftp fails", (uint32_t)W(WinHttpCrackUrl, P64(u"ftp://x/"), 0, 0, P64(comp)), 0);

    // fetchLatestTag's request
    uint64_t s = W(WinHttpOpen, P64(u"AS64-updater"), 4, 0, 0, 0);
    CHECK("WinHttpOpen", s != 0, 1);
    CHECK("WinHttpSetTimeouts", (uint32_t)W(WinHttpSetTimeouts, s, 10000, 10000, 10000, 10000), 1);
    uint64_t cn = W(WinHttpConnect, s, P64(u"github.com"), 443, 0);
    uint64_t rq = W(WinHttpOpenRequest, cn, P64(u"HEAD"), P64(u"/Pannoniae/as64/releases/latest"), 0, 0, 0, 0x800000);
    CHECK("WinHttpConnect / OpenRequest", cn && rq, 1);
    uint32_t never = 0;
    CHECK("SetOption REDIRECT_POLICY_NEVER", (uint32_t)W(WinHttpSetOption, rq, 88, P64(&never), 4), 1);
    uint32_t sent = (uint32_t)W(WinHttpSendRequest, rq, 0, 0, 0, 0, 0, 0);
    CHECK("WinHttpSendRequest (network)", sent, 1);
    if (sent) {
        CHECK("WinHttpReceiveResponse", (uint32_t)W(WinHttpReceiveResponse, rq, 0), 1);
        uint32_t status = 0, size = 4;
        W(WinHttpQueryHeaders, rq, 19 | 0x20000000, 0, P64(&status), P64(&size), 0);
        CHECK("status is a redirect", status == 301 || status == 302 || status == 303 || status == 307 || status == 308, 1);
        size = 0;
        CHECK("Location size query fails", (uint32_t)W(WinHttpQueryHeaders, rq, 33, 0, 0, P64(&size), 0), 0);
        CHECK("  ERROR_INSUFFICIENT_BUFFER, size", last_error() == 122 && size > 2, 1);
        uint16_t loc[1024];
        CHECK("Location", (uint32_t)W(WinHttpQueryHeaders, rq, 33, 0, P64(loc), P64(&size), 0), 1);
        char u8[1024];
        utf16_to_utf8(P64(loc), u8, sizeof u8);
        printf("     Location: %s\n", u8);
        CHECK("  has /releases/tag/", strstr(u8, "/releases/tag/") != NULL, 1);
        CHECK("Content-Type not asked: missing header error", (uint32_t)W(WinHttpQueryHeaders, rq, 5, 0, P64(loc), P64(&size), 0) || last_error() == 12150, 1);
    }
    W(WinHttpCloseHandle, rq), W(WinHttpCloseHandle, cn), W(WinHttpCloseHandle, s);
    printf("%d failure(s)\n", fails);
    return fails != 0;
}
