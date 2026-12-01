// Self-test for runtime/advapi32.c: Xerces' charset walk (Win32TransService) over HKCR\MIME\Database\Charset, and
// ControlPipe.cpp's token -> SID string -> security descriptor.
//   clang -O1 -w -ffp-contract=off -Iruntime runtime/rt.c runtime/proc.c runtime/hle.c runtime/kernel32*.c \
//       runtime/advapi32.c runtime/advapi32_test.c -liconv -licucore -framework CoreFoundation -o build/advapi32_test && build/advapi32_test
#include <stdio.h>
#include <string.h>
#include <unistd.h>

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
#define N(...) sizeof((uint64_t[]){__VA_ARGS__}) / 8, (uint64_t[]){__VA_ARGS__}
#define A(fn, ...) call_guest(&C, rt_thunk("advapi32.dll", #fn), N(__VA_ARGS__))
#define K(fn, ...) call_guest(&C, rt_thunk("kernel32.dll", #fn), N(__VA_ARGS__))
#define P64(p) ((uint64_t)(uintptr_t)(p))

int main(void) {
    rt_init();
    rt_thread_init(&C);
    uint64_t cs = 0;
    CHECK("RegOpenKeyExA HKCR MIME\\Database\\Charset", (uint32_t)A(RegOpenKeyExA, 0xFFFFFFFF80000000ull, P64("MIME\\Database\\Charset"), 0, 0x20019, P64(&cs)), 0);
    char name[1025];
    uint32_t sz, n = 0, plain = 0, aliases = 0, cp_utf8 = 0;
    for (uint32_t i = 0;; i++) {
        sz = 1024;
        if ((uint32_t)A(RegEnumKeyExA, cs, i, P64(name), P64(&sz), 0, 0, 0, 0) == 259) break;
        n++;
        uint64_t k = 0;
        if (A(RegOpenKeyExA, cs, P64(name), 0, 0x20019, P64(&k))) continue;
        uint32_t type, v, vs = 0;
        if (!A(RegQueryValueExA, k, P64("AliasForCharset"), 0, P64(&type), 0, P64(&vs))) aliases++;
        else {
            vs = 4;
            if (!A(RegQueryValueExA, k, P64("Codepage"), 0, P64(&type), P64(&v), P64(&vs)) && type == 4) plain++;
            vs = 4;
            if (!strcmp(name, "utf-8") && !A(RegQueryValueExA, k, P64("InternetEncoding"), 0, P64(&type), P64(&v), P64(&vs))) cp_utf8 = v;
        }
        A(RegCloseKey, k);
    }
    CHECK("  7 charset keys", n, 7);
    CHECK("  4 with a Codepage, 3 aliases", plain == 4 && aliases == 3, 1);
    CHECK("  utf-8 InternetEncoding 65001", cp_utf8, 65001);
    uint64_t k = 0;
    A(RegOpenKeyExA, cs, P64("latin1"), 0, 0x20019, P64(&k));
    char alias[8];
    sz = sizeof alias;
    CHECK("  small buffer: ERROR_MORE_DATA", (uint32_t)A(RegQueryValueExA, k, P64("AliasForCharset"), 0, 0, P64(alias), P64(&sz)), 234);
    char alias2[32];
    sz = sizeof alias2;
    CHECK("  latin1 -> iso-8859-1", !A(RegQueryValueExA, k, P64("AliasForCharset"), 0, 0, P64(alias2), P64(&sz)) && !strcmp(alias2, "iso-8859-1") && sz == 11, 1);
    A(RegCloseKey, k), A(RegCloseKey, cs);
    CHECK("missing key: ERROR_FILE_NOT_FOUND", (uint32_t)A(RegOpenKeyExA, 0xFFFFFFFF80000000ull, P64("CLSID\\x"), 0, 0x20019, P64(&k)), 2);

    // W forms (icuuc77 wintz.cpp)
    {
        uint64_t wk = 0, wl = 0;
        uint16_t wn[64];
        CHECK("RegOpenKeyExW HKCR MIME\\Database\\Charset\\latin1", (uint32_t)A(RegOpenKeyExW, 0xFFFFFFFF80000000ull, P64(wstrdup_utf8("MIME\\Database\\Charset\\latin1")), 0, 0x20019, P64(&wl)), 0);
        uint32_t type = 0, bytes = sizeof wn;
        CHECK("  RegQueryValueExW AliasForCharset: UTF-16, size in bytes", !A(RegQueryValueExW, wl, P64(wstrdup_utf8("AliasForCharset")), 0, P64(&type), P64(wn), P64(&bytes)) && type == 1 && bytes == 22 && wn[0] == 'i' && wn[10] == 0, 1);
        A(RegOpenKeyExW, 0xFFFFFFFF80000000ull, P64(wstrdup_utf8("MIME\\Database\\Charset")), 0, 0x20019, P64(&wk));
        uint32_t subs = 0, vals = 9, longest = 0;
        CHECK("  RegQueryInfoKeyW: 7 subkeys, no values", !A(RegQueryInfoKeyW, wk, 0, 0, 0, P64(&subs), P64(&longest), 0, P64(&vals), 0, 0, 0, 0) && subs == 7 && vals == 0 && longest == 17, 1);
        uint32_t cap = 64;
        CHECK("  RegEnumKeyExW 0 = utf-8", !A(RegEnumKeyExW, wk, 0, P64(wn), P64(&cap), 0, 0, 0, 0) && cap == 5 && wn[0] == 'u' && wn[5] == 0, 1);
        CHECK("  HKLM time zones: ERROR_FILE_NOT_FOUND", (uint32_t)A(RegOpenKeyExW, 0xFFFFFFFF80000002ull, P64(wstrdup_utf8("SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Time Zones")), 0, 0x20019, P64(&k)), 2);
        A(RegCloseKey, wl), A(RegCloseKey, wk);
    }

    // ControlPipe's makeUserOnlySecurity
    uint64_t tok = 0, size = 0;
    CHECK("OpenProcessToken", (uint32_t)A(OpenProcessToken, 0xffffffffffffffffull, 8, P64(&tok)) && tok, 1);
    uint32_t need = 0;
    CHECK("GetTokenInformation size query fails", (uint32_t)A(GetTokenInformation, tok, 1, 0, 0, P64(&need)), 0);
    CHECK("  ERROR_INSUFFICIENT_BUFFER, 44 bytes", (uint32_t)K(GetLastError, 0) == 122 && need == 44, 1);
    uint8_t user[64];
    CHECK("GetTokenInformation(TokenUser)", (uint32_t)A(GetTokenInformation, tok, 1, P64(user), need, P64(&need)), 1);
    K(CloseHandle, tok);
    uint64_t sid = 0;
    CHECK("ConvertSidToStringSidW", (uint32_t)A(ConvertSidToStringSidW, *(uint64_t *)user, P64(&sid)), 1);
    char s[64], want[64];
    utf16_to_utf8(sid, s, sizeof s);
    snprintf(want, sizeof want, "S-1-5-21-0-0-0-%u", getuid());
    printf("     %s\n", s);
    CHECK("  S-1-5-21-0-0-0-<uid>", !strcmp(s, want), 1);
    uint64_t sd = 0;
    CHECK("ConvertStringSecurityDescriptorToSecurityDescriptorW", (uint32_t)A(ConvertStringSecurityDescriptorToSecurityDescriptorW, P64(u"D:P(A;;GA;;;S-1-5-21-0-0-0-501)"), 1, P64(&sd), 0) && sd, 1);
    K(LocalFree, sd), K(LocalFree, sid);
    // mimalloc's large pages
    uint32_t luid[2];
    CHECK("LookupPrivilegeValueA(SeLockMemoryPrivilege)", (uint32_t)A(LookupPrivilegeValueA, 0, P64("SeLockMemoryPrivilege"), P64(luid)) && luid[0] == 4, 1);
    A(OpenProcessToken, 0xffffffffffffffffull, 0x28, P64(&tok));
    CHECK("AdjustTokenPrivileges: TRUE, ERROR_NOT_ALL_ASSIGNED", (uint32_t)A(AdjustTokenPrivileges, tok, 0, P64(luid), 0, 0, 0) == 1 && (uint32_t)K(GetLastError, 0) == 1300, 1);
    // mimalloc's seed: LoadLibrary(bcrypt.dll) + GetProcAddress + BCryptGenRandom(NULL, buf, 32, SYSTEM_PREFERRED_RNG)
    uint64_t bc = K(LoadLibraryA, P64("bcrypt.dll")), gr = bc ? K(GetProcAddress, bc, P64("BCryptGenRandom")) : 0;
    uint8_t rnd[32] = {0}, zero[32] = {0};
    CHECK("LoadLibraryA(bcrypt.dll), GetProcAddress(BCryptGenRandom)", bc && gr, 1);
    CHECK("BCryptGenRandom(NULL, 32, SYSTEM_PREFERRED_RNG): STATUS_SUCCESS, bytes written",
          (uint32_t)call_guest(&C, gr, N(0, P64(rnd), 32, 2)) == 0 && memcmp(rnd, zero, 32), 1);
    CHECK("BCryptGenRandom(NULL, .., 0): STATUS_INVALID_HANDLE", (uint32_t)call_guest(&C, gr, N(0, P64(rnd), 32, 0)), 0xC0000008u);
    CHECK("BCryptGenRandom bad flags: STATUS_INVALID_PARAMETER", (uint32_t)call_guest(&C, gr, N(0, P64(rnd), 32, 8)), 0xC000000Du);
    // mimalloc's mi_process_info: LoadLibrary(psapi.dll) + GetProcessMemoryInfo(current process, counters, 72)
    uint64_t ps = K(LoadLibraryA, P64("psapi.dll")), pm = ps ? K(GetProcAddress, ps, P64("GetProcessMemoryInfo")) : 0;
    uint64_t pmc[9] = {0};
    CHECK("LoadLibraryA(psapi.dll), GetProcAddress(GetProcessMemoryInfo)", ps && pm, 1);
    CHECK("GetProcessMemoryInfo: TRUE, cb and working set filled",
          pm && (uint32_t)call_guest(&C, pm, N(0xffffffffffffffffull, P64(pmc), 72)) == 1 && (uint32_t)pmc[0] == 72 && pmc[2] > 0, 1);
    printf("%d failure(s)\n", fails);
    return fails != 0;
}
