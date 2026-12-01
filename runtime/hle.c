// Helpers shared by the HLE files (hle.h).
#include "hle.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "proc.h"

#include <mach-o/dyld.h>
#include <unistd.h>

int side_file(const char *name, char *out, size_t n) {
    char exe[1024];
    uint32_t k = sizeof exe;
    if (!_NSGetExecutablePath(exe, &k)) {
        char *slash = strrchr(exe, '/');
        if (slash) *slash = 0;
        snprintf(out, n, "%s/%s", exe, name);
        if (!access(out, F_OK)) return 1;
    }
#ifdef AS64MAC_BUILD_DIR
    snprintf(out, n, "%s/%s", AS64MAC_BUILD_DIR, name);
    if (!access(out, F_OK)) return fprintf(stderr, "[as64mac] %s: not next to the binary, using %s\n", name, out), 1;
#endif
    return 0;
}

int host_path(const char *win, char *out, size_t n) {
    static int trace = -1;
    if (trace < 0) trace = getenv("AS64MAC_TRACE_FILES") && *getenv("AS64MAC_TRACE_FILES") != '0';
    if (trace) fprintf(stderr, "[file] %s\n", win);
    if (!strncmp(win, "\\\\?\\", 4)) win += 4;  // \\?\Z:\... (long-path prefix); \\.\ devices stay unmapped (UNC below)
    if ((win[0] == 'Z' || win[0] == 'z') && win[1] == ':') win += 2;
    else if (win[0] && win[1] == ':') return 0;                    // another drive: nothing there
    else if ((win[0] == '\\' || win[0] == '/') && (win[1] == '\\' || win[1] == '/')) return 0;  // UNC share
    size_t len = strlen(win);
    if (len >= n) return 0;
    for (size_t i = 0; i <= len; i++) out[i] = win[i] == '\\' ? '/' : win[i];
    return 1;
}

int win_path(const char *host, char *out, size_t n) {
    size_t len = strlen(host);
    if (len + 3 > n) return 0;
    out[0] = 'Z', out[1] = ':';
    for (size_t i = 0; i <= len; i++) out[i + 2] = host[i] == '/' ? '\\' : host[i];
    return 1;
}

int utf16_to_utf8(uint64_t ws, char *out, size_t n) {
    size_t o = 0;
    for (uint32_t u; (u = rd16(ws)); ws += 2) {
        if (u >= 0xd800 && u < 0xdc00 && rd16(ws + 2) >= 0xdc00 && rd16(ws + 2) < 0xe000) {
            u = 0x10000 + ((u - 0xd800) << 10) + (rd16(ws + 2) - 0xdc00);
            ws += 2;
        } else if (u >= 0xd800 && u < 0xe000) u = 0xfffd;
        char b[4];
        int k = u < 0x80 ? (b[0] = u, 1)
              : u < 0x800 ? (b[0] = 0xc0 | u >> 6, b[1] = 0x80 | (u & 0x3f), 2)
              : u < 0x10000 ? (b[0] = 0xe0 | u >> 12, b[1] = 0x80 | ((u >> 6) & 0x3f), b[2] = 0x80 | (u & 0x3f), 3)
              : (b[0] = 0xf0 | u >> 18, b[1] = 0x80 | ((u >> 12) & 0x3f), b[2] = 0x80 | ((u >> 6) & 0x3f),
                 b[3] = 0x80 | (u & 0x3f), 4);
        if (o + k >= n) return 0;
        memcpy(out + o, b, k);
        o += k;
    }
    out[o] = 0;
    return 1;
}

uint32_t utf8_to_utf16(const char *s, uint64_t out, uint32_t cap) {
    static __thread uint16_t buf[32768];
    uint32_t n = 0;
    for (const uint8_t *p = (const uint8_t *)s; *p && n + 2 < sizeof buf / 2;) {
        uint32_t u = *p++, extra = u >= 0xf0 ? 3 : u >= 0xe0 ? 2 : u >= 0xc0 ? 1 : 0;
        if (extra) u &= 0x3f >> extra;
        for (; extra && (*p & 0xc0) == 0x80; extra--) u = u << 6 | (*p++ & 0x3f);
        if (extra) u = 0xfffd;  // truncated sequence
        if (u >= 0x10000) buf[n++] = 0xd800 + ((u - 0x10000) >> 10), buf[n++] = 0xdc00 + (u & 0x3ff);
        else buf[n++] = u;
    }
    if (n + 1 > cap) return n + 1;
    for (uint32_t i = 0; i < n; i++) wr16(out + 2 * i, buf[i]);
    wr16(out + 2 * n, 0);
    return n;
}

uint16_t *wstrdup_utf8(const char *s) {
    uint32_t n = utf8_to_utf16(s, 0, 0);
    uint16_t *w = malloc(2 * (size_t)n);
    if (!w) { fprintf(stderr, "out of memory\n"); exit(2); }
    utf8_to_utf16(s, (uint64_t)(uintptr_t)w, n);
    return w;
}

void set_last_error(CPU *c, uint32_t e) { wr32(c->gs_base + TEB_LAST_ERROR, e); }

int rt_once(const char *key) {
    enum { MAX_KEYS = 1024 };
    static char *keys[MAX_KEYS];
    static int n;
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&m);
    int i = 0;
    while (i < n && strcmp(keys[i], key)) i++;
    int first = i == n && n < MAX_KEYS;
    if (first) keys[n++] = strdup(key);
    pthread_mutex_unlock(&m);
    return first;
}

void stub_log(const char *what, uint64_t from) {
    fprintf(stderr, "[as64mac] stub called (logged once): %s (from %#llx)\n", what, (unsigned long long)from);
}
