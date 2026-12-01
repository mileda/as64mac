// SHELL32 (x64): CommandLineToArgvW (AS64's Updater reads its arguments with it, then LocalFree's the array),
// SHGetKnownFolderPath / SHGetFolderPathW, ShellExecuteExW ("runas" refused, K3), ShellExecuteW ("open": macOS `open`).
// Self-check: clang -DSHELL32_TEST -Iruntime runtime/shell32.c -o build/shell32_test && build/shell32_test
#include <stdlib.h>
#include <string.h>

#ifndef SHELL32_TEST
#include <spawn.h>
#include <stdio.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "hle.h"
#include "host.h"
extern char **environ;
#endif

// shell32's rules: argv[0] is the program name (a quoted one ends at the next quote, no escapes; else at whitespace).
// After it: whitespace separates outside quotes; 2n backslashes + quote -> n backslashes and the quote toggles;
// 2n+1 backslashes + quote -> n backslashes and a literal quote; other backslashes are literal; "" inside quotes ->
// a literal quote, and the quoted part ends. Returns one malloc block: the pointer array (argc + NULL), then the strings.
static uint16_t **cmdline_to_argv(const uint16_t *s, int *argc) {
    size_t len = 0;
    while (s[len]) len++;
    int max = (int)len / 2 + 2;
    uint16_t **v = malloc((size_t)(max + 1) * sizeof *v + (len + (size_t)max + 1) * 2);
    uint16_t *o = (uint16_t *)(v + max + 1);
    int n = 0;
    v[n++] = o;
    if (*s == '"') { s++; while (*s && *s != '"') *o++ = *s++; if (*s) s++; }
    else while (*s && *s != ' ' && *s != '\t') *o++ = *s++;
    *o++ = 0;
    for (;;) {
        while (*s == ' ' || *s == '\t') s++;
        if (!*s) break;
        v[n++] = o;
        int q = 0;
        while (*s && (q || (*s != ' ' && *s != '\t'))) {
            if (*s == '\\') {
                const uint16_t *b = s;
                while (*s == '\\') s++;
                size_t k = (size_t)(s - b);
                if (*s == '"') {
                    for (size_t i = 0; i < k / 2; i++) *o++ = '\\';
                    if (k & 1) *o++ = '"', s++;
                } else for (size_t i = 0; i < k; i++) *o++ = '\\';
            } else if (*s == '"') {
                s++;
                if (q && *s == '"') *o++ = '"', s++, q = 0;
                else q = !q;
            } else *o++ = *s++;
        }
        *o++ = 0;
    }
    v[n] = NULL;
    *argc = n;
    return v;
}

#ifndef SHELL32_TEST
HOST(shell32, CommandLineToArgvW) {  // (LPCWSTR line, int *argc) -> LPWSTR *, freed with LocalFree (= free)
    if (!ARG(1)) return ret_i64(c, 0);
    int n = 0;
    uint16_t **v = cmdline_to_argv((const uint16_t *)(uintptr_t)ARG(0), &n);
    wr32(ARG(1), (uint32_t)n);
    ret_i64(c, (uint64_t)(uintptr_t)v);
}

// The user's Documents folder (~/Documents as Z:\Users\<name>\Documents). User decision (2026-11-24, "2"): AS64 keeps its
// user folder where Windows does, Documents\My Games\Men of War - Assault Squad 2 (gem/core/eResourceName.cpp
// GetUserDir: profiles, logs, options, the shader cache — its own "dx11.0-as64/" subfolder), shared with vanilla AS2 as
// on Windows; the updater's as64_update.log/.cfg/.skip go there too (Updater.cpp getUserDirectory). Created if missing.
static int documents(char *win, size_t n) {
    char host[1024];
    const char *home = getenv("HOME");
    if (!home) return 0;
    snprintf(host, sizeof host, "%s/Documents", home);
    mkdir(host, 0755);
    return win_path(host, win, n);
}
// SHGetKnownFolderPath(rfid, flags, token, PWSTR *path): FOLDERID_Documents (freed with CoTaskMemFree = free); other
// folders stop with their GUID.
HOST(shell32, SHGetKnownFolderPath) {
    static const uint8_t DOCUMENTS[16] = {0xd0, 0x9a, 0xd3, 0xfd, 0x8f, 0x23, 0xaf, 0x46, 0xad, 0xb4, 0x6c, 0x85, 0x48, 0x03, 0x69, 0xc7};
    if (ARG(3)) wr64(ARG(3), 0);
    const uint8_t *g = (const uint8_t *)(uintptr_t)ARG(0);
    if (g && !memcmp(g, DOCUMENTS, 16)) {
        char win[1024];
        if (!documents(win, sizeof win)) return ret_i32(c, 0x80004005u /* E_FAIL */);
        uint64_t w = (uint64_t)(uintptr_t)malloc(2 * (strlen(win) + 1));
        utf8_to_utf16(win, w, (uint32_t)strlen(win) + 1);
        if (ARG(3)) wr64(ARG(3), w);
        return ret_i32(c, 0);
    }
    fprintf(stderr, "unimplemented import shell32.dll!SHGetKnownFolderPath(folder %02x%02x%02x%02x-...)\n", g ? g[3] : 0,
            g ? g[2] : 0, g ? g[1] : 0, g ? g[0] : 0);
    exit(9);
}
// SHGetFolderPathW(hwnd, csidl, token, flags, WCHAR path[MAX_PATH]) -> HRESULT: CSIDL_PERSONAL (5, with
// CSIDL_FLAG_CREATE 0x8000 or not); other folders stop. The engine looks it up with GetProcAddress (GetDocumentsDir).
HOST(shell32, SHGetFolderPathW) {
    uint32_t csidl = (uint32_t)ARG(1) & 0xff;
    if (csidl != 5) {
        fprintf(stderr, "unimplemented import shell32.dll!SHGetFolderPathW(CSIDL %#x) (called from %#llx)\n", csidl,
                (unsigned long long)rd64(sp));
        exit(9);
    }
    char win[1024];
    if (!ARG(4) || !documents(win, sizeof win) || strlen(win) >= 260) return ret_i32(c, 0x80004005u /* E_FAIL */);
    utf8_to_utf16(win, ARG(4), 260);
    ret_i32(c, 0);
}
HOST(ole32, CoTaskMemFree) { free((void *)(uintptr_t)ARG(0)); }
// ShellExecuteExW(SHELLEXECUTEINFOW *): x64 layout cbSize @0, fMask @4, hwnd @8, lpVerb @16, lpFile @24,
// lpParameters @32, lpDirectory @40, nShow @48, hInstApp @56, ..., hProcess @104 (112 bytes). "runas" (AS64's
// updater asking to install with administrator rights, Updater.cpp installAndRestart) fails as a declined
// elevation prompt does: K3 lets the updater only say a new release is out. Other verbs stop until a caller turns up.
HOST(shell32, ShellExecuteExW) {
    uint64_t e = ARG(0);
    char verb[32] = "";
    if (e && rd64(e + 16)) utf16_to_utf8(rd64(e + 16), verb, sizeof verb);
    if (e && !strcmp(verb, "runas")) {
        fprintf(stderr, "[as64mac] ShellExecuteExW(runas): refused, AS64 updates aren't installed here (K3)\n");
        wr64(e + 56, 5 /* SE_ERR_ACCESSDENIED */), wr64(e + 104, 0);
        set_last_error(c, 1223 /* ERROR_CANCELLED */);
        return ret_i32(c, 0);
    }
    fprintf(stderr, "unimplemented import shell32.dll!ShellExecuteExW(verb \"%s\")\n", verb);
    exit(9);
}
// ShellExecuteW(hwnd, verb, file, parameters, directory, show) -> > 32 on success. eSteam.cpp opens Steam community
// pages with it when the Steam overlay isn't there (it isn't on macOS): verb "open" (or NULL) on a URL, or on a document
// or folder, goes to macOS's `open` (the default browser / app), as Windows' shell gives it to the default handler;
// "explore" on a folder opens it in Finder (Explorer), on anything else fails as Windows does (workshop_gui's "open
// folder" button uses it). Programs (.exe, .bat, .cmd, .com) and other verbs stop: as64.exe has no such caller.
HOST(shell32, ShellExecuteW) {
    char verb[32] = "", file[2048] = "", host[2048];
    if (ARG(1)) utf16_to_utf8(ARG(1), verb, sizeof verb);
    if (ARG(2)) utf16_to_utf8(ARG(2), file, sizeof file);
    const char *dot = strrchr(file, '.');
    int url = strstr(file, "://") || !strncasecmp(file, "mailto:", 7);
    int program = !url && dot && (!strcasecmp(dot, ".exe") || !strcasecmp(dot, ".bat") || !strcasecmp(dot, ".cmd") || !strcasecmp(dot, ".com"));
    int explore = !strcmp(verb, "explore");
    if ((*verb && strcmp(verb, "open") && !explore) || program || (url && ARG(3))) {
        fprintf(stderr, "unimplemented import shell32.dll!ShellExecuteW(verb \"%s\", file \"%s\")\n", verb, file);
        exit(9);
    }
    if (!*file) return ret_i64(c, 2);  // ERROR_FILE_NOT_FOUND
    if (!url) {
        struct stat st;
        if (!host_path(file, host, sizeof host) || stat(host, &st)) return ret_i64(c, 2);
        if (explore && !S_ISDIR(st.st_mode)) return ret_i64(c, 31);  // SE_ERR_NOASSOC: Explorer opens folders only
    } else if (explore) return ret_i64(c, 31);
    else snprintf(host, sizeof host, "%s", file);
    char *argv[] = {"/usr/bin/open", host, NULL};
    pid_t pid;
    if (posix_spawn(&pid, argv[0], NULL, NULL, argv, environ)) return ret_i64(c, 31);  // SE_ERR_NOASSOC
    int status;
    waitpid(pid, &status, 0);
    fprintf(stderr, "[as64mac] ShellExecuteW: opened %s\n", host);
    ret_i64(c, WIFEXITED(status) && !WEXITSTATUS(status) ? 42 : 31);
}
#else
#include <stdio.h>
static int fails;
static void t(const char *line, int want_n, const char *const *want) {
    uint16_t w[256];
    size_t i = 0;
    for (; line[i]; i++) w[i] = (uint8_t)line[i];
    w[i] = 0;
    int n;
    uint16_t **v = cmdline_to_argv(w, &n);
    int ok = n == want_n;
    for (int k = 0; ok && k < n; k++) {
        size_t j = 0;
        while (want[k][j] && v[k][j] == (uint8_t)want[k][j]) j++;
        ok = !want[k][j] && !v[k][j];
    }
    printf("%s %s\n", ok ? "ok  " : "FAIL", line);
    fails += !ok;
    free(v);
}
int main(void) {
    t("\"C:\\a b\\as64.exe\"", 1, (const char *[]){"C:\\a b\\as64.exe"});
    t("\"C:\\x\\as64.exe\" -wait 123  \"two words\"", 4, (const char *[]){"C:\\x\\as64.exe", "-wait", "123", "two words"});
    t("p a\\\\\\\"b c\\\\\"d e\"", 3, (const char *[]){"p", "a\\\"b", "c\\d e"});
    t("p a\\b \"x\"\"y\"", 3, (const char *[]){"p", "a\\b", "x\"y"});
    t("p \"\"", 2, (const char *[]){"p", ""});
    printf("%d failure(s)\n", fails);
    return fails != 0;
}
#endif
