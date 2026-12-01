// Self-test for runtime/shell32.c's Documents folder (SHGetFolderPathW, SHGetKnownFolderPath FOLDERID_Documents).
//   clang -O1 -w -ffp-contract=off -Iruntime runtime/rt.c runtime/proc.c runtime/hle.c runtime/kernel32*.c \
//       runtime/shell32.c runtime/shell32_test.c -liconv -licucore -framework CoreFoundation -o build/shell32_test && build/shell32_test
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hle.h"
#include "host.h"
#include "proc.h"

const FnEntry FN_TABLE[] = {{0, 0}};
const int FN_COUNT = 0;
static CPU C;
static int fails;
#define CHECK(name, cond) do { int ok_ = !!(cond); printf("%s %s\n", ok_ ? "ok  " : "FAIL", name); fails += !ok_; } while (0)
#define N(...) sizeof((uint64_t[]){__VA_ARGS__}) / 8, (uint64_t[]){__VA_ARGS__}
#define S(fn, ...) call_guest(&C, rt_thunk("shell32.dll", #fn), N(__VA_ARGS__))
#define P64(p) ((uint64_t)(uintptr_t)(p))

int main(void) {
    rt_init();
    rt_thread_init(&C);
    char want[1024], host[1024], got[1024];
    snprintf(host, sizeof host, "%s/Documents", getenv("HOME"));
    win_path(host, want, sizeof want);
    uint16_t path[260] = {0};
    CHECK("SHGetFolderPathW(CSIDL_PERSONAL | CSIDL_FLAG_CREATE) S_OK", (uint32_t)S(SHGetFolderPathW, 0, 0x8005, 0, 0, P64(path)) == 0);
    utf16_to_utf8(P64(path), got, sizeof got);
    printf("     %s\n", got);
    CHECK("  ~/Documents as a Windows path", !strcmp(got, want) && got[0] == 'Z' && got[1] == ':');
    uint64_t p = 1;
    static const uint8_t DOCS[16] = {0xd0, 0x9a, 0xd3, 0xfd, 0x8f, 0x23, 0xaf, 0x46, 0xad, 0xb4, 0x6c, 0x85, 0x48, 0x03, 0x69, 0xc7};
    CHECK("SHGetKnownFolderPath(FOLDERID_Documents) S_OK", (uint32_t)S(SHGetKnownFolderPath, P64(DOCS), 0x8000, 0, P64(&p)) == 0 && p);
    utf16_to_utf8(p, got, sizeof got);
    CHECK("  the same path", !strcmp(got, want));
    // ShellExecuteW "open": a missing document is ERROR_FILE_NOT_FOUND (2), without starting anything. (A URL or an
    // existing file would open the browser / Finder: not done in a test.)
    CHECK("ShellExecuteW(open, missing file) = 2", S(ShellExecuteW, 0, (uint64_t)(uintptr_t)wstrdup_utf8("open"), (uint64_t)(uintptr_t)wstrdup_utf8("Z:\\nonexistent\\x.txt"), 0, 0, 1) == 2);
    CHECK("ShellExecuteW(explore, a file) = 31, opens nothing", S(ShellExecuteW, 0, (uint64_t)(uintptr_t)wstrdup_utf8("explore"), (uint64_t)(uintptr_t)wstrdup_utf8("Z:\\bin\\sh"), 0, 0, 1) == 31);
    CHECK("ShellExecuteW(explore, missing folder) = 2", S(ShellExecuteW, 0, (uint64_t)(uintptr_t)wstrdup_utf8("explore"), (uint64_t)(uintptr_t)wstrdup_utf8("Z:\\nonexistent"), 0, 0, 1) == 2);
    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails != 0;
}
