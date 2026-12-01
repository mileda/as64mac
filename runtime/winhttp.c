// WINHTTP (x64) on the system libcurl, synchronous (WinHTTP's default mode; WINHTTP_FLAG_ASYNC stops). AS64 uses it
// only in its updater (AS64 source: gem/update/UpdateHttp.cpp): a HEAD of github.com/<repo>/releases/latest without
// following the redirect (its Location names the tag), and a GET download of a release archive (not reached: K3 blocks
// installs, see kernel32_file.c CreateFileW).
// Handles are host pointers to Http structs. Last errors are WinHTTP's (12002 timeout, 12007 name not resolved,
// 12029 cannot connect, 12150 header not found).
#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "hle.h"
#include "host.h"

enum { H_SESSION = 1, H_CONNECT, H_REQUEST };
enum { ERROR_INVALID_PARAMETER = 87, ERROR_INSUFFICIENT_BUFFER = 122, ERROR_WINHTTP_TIMEOUT = 12002,
       ERROR_WINHTTP_NAME_NOT_RESOLVED = 12007, ERROR_WINHTTP_CANNOT_CONNECT = 12029,
       ERROR_WINHTTP_INCORRECT_HANDLE_TYPE = 12018, ERROR_WINHTTP_HEADER_NOT_FOUND = 12150,
       ERROR_WINHTTP_INCORRECT_HANDLE_STATE = 12019, ERROR_WINHTTP_UNRECOGNIZED_SCHEME = 12006 };
typedef struct Http {
    int kind;
    struct Http *parent;
    char agent[128];
    int timeout[4];  // resolve, connect, send, receive (ms; 0 = none)
    char host[256];
    uint16_t port;
    char verb[16], path[2048];
    int secure, follow;  // follow: WINHTTP_OPTION_REDIRECT_POLICY (default: follow, not https -> http)
    long status;         // after WinHttpSendRequest
    char *headers;       // the final response's header block
    size_t nheaders;
    FILE *body;          // the body, read back by WinHttpReadData
} Http;

static Http *handle(uint64_t h, int kind) {
    Http *x = (Http *)(uintptr_t)h;
    return x && x->kind == kind ? x : NULL;
}
static void w2u(uint64_t w, char *out, size_t n) {
    if (!w || !utf16_to_utf8(w, out, n)) out[0] = 0;
}

// WinHttpOpen(agent, access type, proxy, bypass, flags). shortcut: proxies are curl's (http(s)_proxy environment
// variables), not the macOS system proxy settings WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY means; upgrade if a player needs one.
HOST(winhttp, WinHttpOpen) {
    if ((uint32_t)ARG(4) & 0x10000000) { fprintf(stderr, "unimplemented import winhttp.dll!WinHttpOpen(WINHTTP_FLAG_ASYNC)\n"); exit(9); }
    static int inited;
    if (!__atomic_exchange_n(&inited, 1, __ATOMIC_ACQ_REL)) curl_global_init(CURL_GLOBAL_DEFAULT);
    Http *x = calloc(1, sizeof *x);
    x->kind = H_SESSION;
    w2u(ARG(0), x->agent, sizeof x->agent);
    x->timeout[0] = 0, x->timeout[1] = 60000, x->timeout[2] = 30000, x->timeout[3] = 30000;  // WinHTTP's defaults
    ret_i64(c, (uint64_t)(uintptr_t)x);
}
HOST(winhttp, WinHttpSetTimeouts) {  // (handle, resolve, connect, send, receive)
    Http *x = (Http *)(uintptr_t)ARG(0);
    if (!x) return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
    for (int i = 0; i < 4; i++) x->timeout[i] = (int32_t)ARG(1 + i) < 0 ? 0 : (int)(int32_t)ARG(1 + i);
    ret_i32(c, 1);
}
HOST(winhttp, WinHttpConnect) {  // (session, host, port (0: the scheme's), reserved)
    Http *s = handle(ARG(0), H_SESSION);
    if (!s) return set_last_error(c, ERROR_WINHTTP_INCORRECT_HANDLE_TYPE), ret_i64(c, 0);
    Http *x = calloc(1, sizeof *x);
    *x = *s, x->kind = H_CONNECT, x->parent = s;
    w2u(ARG(1), x->host, sizeof x->host);
    x->port = (uint16_t)ARG(2);
    ret_i64(c, (uint64_t)(uintptr_t)x);
}
// WinHttpOpenRequest(connect, verb (NULL: GET), object, version, referrer, accept types, flags: SECURE 0x800000)
HOST(winhttp, WinHttpOpenRequest) {
    Http *cn = handle(ARG(0), H_CONNECT);
    if (!cn) return set_last_error(c, ERROR_WINHTTP_INCORRECT_HANDLE_TYPE), ret_i64(c, 0);
    Http *x = calloc(1, sizeof *x);
    *x = *cn, x->kind = H_REQUEST, x->parent = cn;
    w2u(ARG(1), x->verb, sizeof x->verb);
    if (!x->verb[0]) strcpy(x->verb, "GET");
    w2u(ARG(2), x->path, sizeof x->path);
    if (!x->path[0]) strcpy(x->path, "/");
    x->secure = ((uint32_t)ARG(6) & 0x800000) != 0;
    x->follow = 1;
    ret_i64(c, (uint64_t)(uintptr_t)x);
}
HOST(winhttp, WinHttpSetOption) {  // (handle, option, buffer, length)
    Http *x = (Http *)(uintptr_t)ARG(0);
    uint32_t opt = (uint32_t)ARG(1);
    if (x && opt == 88 && ARG(2) && (uint32_t)ARG(3) >= 4) {  // WINHTTP_OPTION_REDIRECT_POLICY: NEVER 0, DISALLOW_HTTPS_TO_HTTP 1, ALWAYS 2
        x->follow = rd32(ARG(2)) != 0;
        return ret_i32(c, 1);
    }
    fprintf(stderr, "unimplemented import winhttp.dll!WinHttpSetOption(option %u)\n", opt);
    exit(9);
}

static size_t on_header(char *p, size_t size, size_t n, void *u) {
    Http *x = u;
    size_t len = size * n;
    if (len >= 5 && !strncmp(p, "HTTP/", 5)) x->nheaders = 0;  // a new response (after a followed redirect, 100 Continue)
    x->headers = realloc(x->headers, x->nheaders + len + 1);
    memcpy(x->headers + x->nheaders, p, len);
    x->nheaders += len;
    x->headers[x->nheaders] = 0;
    return len;
}
static size_t on_body(char *p, size_t size, size_t n, void *u) { return fwrite(p, size, n, ((Http *)u)->body); }

// WinHttpSendRequest(request, headers, length, data, length, total, context): the whole exchange runs here (the body
// goes to a temporary file). shortcut: extra headers and request data aren't sent (AS64 sends none; stops if given);
// a download is fetched whole before WinHttpReadData, so the updater's progress bar jumps; upgrade if downloads are
// ever let through.
HOST(winhttp, WinHttpSendRequest) {
    Http *x = handle(ARG(0), H_REQUEST);
    if (!x) return set_last_error(c, ERROR_WINHTTP_INCORRECT_HANDLE_TYPE), ret_i32(c, 0);
    if ((ARG(1) && (uint32_t)ARG(2)) || (ARG(3) && (uint32_t)ARG(4))) {
        fprintf(stderr, "unimplemented import winhttp.dll!WinHttpSendRequest(headers or data)\n");
        exit(9);
    }
    if (x->body) return set_last_error(c, ERROR_WINHTTP_INCORRECT_HANDLE_STATE), ret_i32(c, 0);
    char url[2600];
    snprintf(url, sizeof url, "%s://%s:%u%s", x->secure ? "https" : "http", x->host,
             x->port ? x->port : x->secure ? 443 : 80, x->path);
    CURL *e = curl_easy_init();
    x->body = tmpfile();
    x->nheaders = 0;
    curl_easy_setopt(e, CURLOPT_URL, url);
    curl_easy_setopt(e, CURLOPT_USERAGENT, x->agent);
    if (!strcmp(x->verb, "HEAD")) curl_easy_setopt(e, CURLOPT_NOBODY, 1L);
    else if (strcmp(x->verb, "GET")) curl_easy_setopt(e, CURLOPT_CUSTOMREQUEST, x->verb);
    curl_easy_setopt(e, CURLOPT_FOLLOWLOCATION, (long)x->follow);
    curl_easy_setopt(e, CURLOPT_REDIR_PROTOCOLS_STR, "https");  // DISALLOW_HTTPS_TO_HTTP
    curl_easy_setopt(e, CURLOPT_CONNECTTIMEOUT_MS, (long)(x->timeout[0] + x->timeout[1]));
    if (x->timeout[3]) curl_easy_setopt(e, CURLOPT_LOW_SPEED_LIMIT, 1L), curl_easy_setopt(e, CURLOPT_LOW_SPEED_TIME, (long)((x->timeout[3] + 999) / 1000));
    curl_easy_setopt(e, CURLOPT_HEADERFUNCTION, on_header);
    curl_easy_setopt(e, CURLOPT_HEADERDATA, x);
    curl_easy_setopt(e, CURLOPT_WRITEFUNCTION, on_body);
    curl_easy_setopt(e, CURLOPT_WRITEDATA, x);
    curl_easy_setopt(e, CURLOPT_NOSIGNAL, 1L);
    CURLcode r = curl_easy_perform(e);
    curl_easy_getinfo(e, CURLINFO_RESPONSE_CODE, &x->status);
    curl_easy_cleanup(e);
    rewind(x->body);
    if (rt_once("winhttp")) fprintf(stderr, "[as64mac] WinHTTP %s %s -> %ld (%s)\n", x->verb, url, x->status, curl_easy_strerror(r));
    if (r != CURLE_OK) {
        set_last_error(c, r == CURLE_OPERATION_TIMEDOUT ? ERROR_WINHTTP_TIMEOUT
                          : r == CURLE_COULDNT_RESOLVE_HOST ? ERROR_WINHTTP_NAME_NOT_RESOLVED : ERROR_WINHTTP_CANNOT_CONNECT);
        return ret_i32(c, 0);
    }
    ret_i32(c, 1);
}
HOST(winhttp, WinHttpReceiveResponse) {  // (request, reserved): the response came with WinHttpSendRequest
    Http *x = handle(ARG(0), H_REQUEST);
    if (!x || !x->body) return set_last_error(c, x ? ERROR_WINHTTP_INCORRECT_HANDLE_STATE : ERROR_WINHTTP_INCORRECT_HANDLE_TYPE), ret_i32(c, 0);
    ret_i32(c, 1);
}
// The value of header `name` in the final response, or NULL. Writes its length.
static const char *find_header(Http *x, const char *name, size_t *len) {
    size_t n = strlen(name);
    for (const char *p = x->headers; p && *p;) {
        const char *eol = strstr(p, "\r\n");
        if (!eol) eol = p + strlen(p);
        if ((size_t)(eol - p) > n && !strncasecmp(p, name, n) && p[n] == ':') {
            const char *v = p + n + 1;
            while (v < eol && (*v == ' ' || *v == '\t')) v++;
            *len = (size_t)(eol - v);
            return v;
        }
        p = *eol ? eol + 2 : eol;
    }
    return NULL;
}
// WinHttpQueryHeaders(request, info level | flags, name, buffer, DWORD *bytes, DWORD *index): STATUS_CODE (19),
// CONTENT_LENGTH (5), LOCATION (33); FLAG_NUMBER 0x20000000 gives a DWORD. Strings are UTF-16; a small or NULL buffer
// gets ERROR_INSUFFICIENT_BUFFER with the bytes needed (with the NUL), success the bytes written (without it).
HOST(winhttp, WinHttpQueryHeaders) {
    Http *x = handle(ARG(0), H_REQUEST);
    uint32_t info = (uint32_t)ARG(1), level = info & 0xffff, number = (info & 0x20000000) != 0;
    uint64_t buf = ARG(3), plen = ARG(4);
    if (!x || !x->body) return set_last_error(c, x ? ERROR_WINHTTP_INCORRECT_HANDLE_STATE : ERROR_WINHTTP_INCORRECT_HANDLE_TYPE), ret_i32(c, 0);
    if ((info & ~0x2000ffffu) || ARG(5) || !plen) {
        fprintf(stderr, "unimplemented import winhttp.dll!WinHttpQueryHeaders(info %#x%s)\n", info, ARG(5) ? ", index" : "");
        exit(9);
    }
    char val[2048];
    if (level == 19) snprintf(val, sizeof val, "%ld", x->status);
    else if (level == 5 || level == 33) {
        size_t n;
        const char *v = find_header(x, level == 5 ? "Content-Length" : "Location", &n);
        if (!v) return set_last_error(c, ERROR_WINHTTP_HEADER_NOT_FOUND), ret_i32(c, 0);
        snprintf(val, sizeof val, "%.*s", (int)(n < sizeof val ? n : sizeof val - 1), v);
    } else {
        fprintf(stderr, "unimplemented import winhttp.dll!WinHttpQueryHeaders(level %u)\n", level);
        exit(9);
    }
    if (number) {
        if (!buf || rd32(plen) < 4) return wr32(plen, 4), set_last_error(c, ERROR_INSUFFICIENT_BUFFER), ret_i32(c, 0);
        wr32(buf, (uint32_t)strtoul(val, NULL, 10)), wr32(plen, 4);
        return ret_i32(c, 1);
    }
    uint32_t units = utf8_to_utf16(val, 0, 0);  // needed size with the NUL (nothing fits in 0)
    if (!buf || rd32(plen) < 2 * units) return wr32(plen, 2 * units), set_last_error(c, ERROR_INSUFFICIENT_BUFFER), ret_i32(c, 0);
    wr32(plen, 2 * utf8_to_utf16(val, buf, units));
    ret_i32(c, 1);
}
HOST(winhttp, WinHttpReadData) {  // (request, buffer, bytes, DWORD *read)
    Http *x = handle(ARG(0), H_REQUEST);
    if (!x || !x->body) return set_last_error(c, x ? ERROR_WINHTTP_INCORRECT_HANDLE_STATE : ERROR_WINHTTP_INCORRECT_HANDLE_TYPE), ret_i32(c, 0);
    size_t n = fread((void *)(uintptr_t)ARG(1), 1, (uint32_t)ARG(2), x->body);
    if (ARG(3)) wr32(ARG(3), (uint32_t)n);
    ret_i32(c, 1);
}
HOST(winhttp, WinHttpCloseHandle) {
    Http *x = (Http *)(uintptr_t)ARG(0);
    if (!x || x->kind < H_SESSION || x->kind > H_REQUEST) return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
    if (x->body) fclose(x->body);
    free(x->headers);
    x->kind = 0;
    free(x);  // shortcut: closing a parent first leaves children valid (they copied what they need), as WinHTTP allows
    ret_i32(c, 1);
}

// WinHttpCrackUrl(url, length (0: NUL-terminated), flags, URL_COMPONENTS *). x64 URL_COMPONENTS: dwStructSize @0,
// lpszScheme @8 / len @16, nScheme @20 (HTTP 1, HTTPS 2), lpszHostName @24 / len @32, nPort @36 (WORD),
// lpszUserName @40 / @48, lpszPassword @56 / @64, lpszUrlPath @72 / @80, lpszExtraInfo @88 / @96.
// Each part: buffer + length -> copied (length = units without the NUL); NULL buffer + nonzero length -> pointer into
// the URL; length 0 -> not wanted. The extra info (?query#fragment) stays on the path when it isn't asked for.
static int crack_part(uint64_t comp, int off, uint64_t from, uint32_t n) {
    uint64_t p = rd64(comp + off);
    uint32_t cap = rd32(comp + off + 8);
    if (!cap && !p) return 1;
    if (!p) return wr64(comp + off, from), wr32(comp + off + 8, n), 1;
    if (cap <= n) return wr32(comp + off + 8, n + 1), 0;
    memcpy((void *)(uintptr_t)p, (void *)(uintptr_t)from, 2 * (size_t)n), wr16(p + 2 * (uint64_t)n, 0);
    wr32(comp + off + 8, n);
    return 1;
}
HOST(winhttp, WinHttpCrackUrl) {
    uint64_t u = ARG(0), comp = ARG(3);
    uint32_t len = (uint32_t)ARG(1);
    if (!u || !comp || rd32(comp) != 104 || ((uint32_t)ARG(2) & ~0x10000000u)) {  // ICU_DECODE/ESCAPE not done
        if (u && comp && rd32(comp) == 104) { fprintf(stderr, "unimplemented import winhttp.dll!WinHttpCrackUrl(flags %#x)\n", (uint32_t)ARG(2)); exit(9); }
        return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
    }
    if (!len) while (rd16(u + 2 * (uint64_t)len)) len++;
    uint32_t i = 0;
    while (i < len && rd16(u + 2 * (uint64_t)i) != ':') i++;
    if (i + 2 >= len || rd16(u + 2 * (uint64_t)i + 2) != '/' || rd16(u + 2 * (uint64_t)i + 4) != '/')
        return set_last_error(c, ERROR_WINHTTP_UNRECOGNIZED_SCHEME), ret_i32(c, 0);
    char scheme[8] = {0};
    for (uint32_t k = 0; k < i && k < 7; k++) scheme[k] = (char)rd16(u + 2 * (uint64_t)k);
    int https = !strcasecmp(scheme, "https");
    if (!https && strcasecmp(scheme, "http")) return set_last_error(c, ERROR_WINHTTP_UNRECOGNIZED_SCHEME), ret_i32(c, 0);
    uint32_t h0 = i + 3, h1 = h0;
    while (h1 < len && rd16(u + 2 * (uint64_t)h1) != '/' && rd16(u + 2 * (uint64_t)h1) != '?' && rd16(u + 2 * (uint64_t)h1) != '#') h1++;
    uint32_t at = h0;  // user:password@ is not split out (not wanted by AS64): a URL with one stops
    for (; at < h1; at++) if (rd16(u + 2 * (uint64_t)at) == '@') { fprintf(stderr, "unimplemented import winhttp.dll!WinHttpCrackUrl(user info)\n"); exit(9); }
    uint32_t hend = h1, port = https ? 443 : 80;
    for (uint32_t k = h0; k < h1; k++)
        if (rd16(u + 2 * (uint64_t)k) == ':') {
            hend = k, port = 0;
            for (uint32_t d = k + 1; d < h1; d++) port = port * 10 + (rd16(u + 2 * (uint64_t)d) - '0');
            break;
        }
    uint32_t p0 = h1, p1 = h1;
    while (p1 < len && rd16(u + 2 * (uint64_t)p1) != '?' && rd16(u + 2 * (uint64_t)p1) != '#') p1++;
    int want_extra = rd64(comp + 88) || rd32(comp + 96);
    if (!want_extra) p1 = len;
    int ok = crack_part(comp, 8, u, i) & crack_part(comp, 24, u + 2 * (uint64_t)h0, hend - h0) &
             crack_part(comp, 40, u, 0) & crack_part(comp, 56, u, 0) &
             crack_part(comp, 72, u + 2 * (uint64_t)p0, p1 - p0) & crack_part(comp, 88, u + 2 * (uint64_t)p1, len - p1);
    wr32(comp + 20, https ? 2 : 1), wr16(comp + 36, (uint16_t)port);
    if (!ok) return set_last_error(c, ERROR_INSUFFICIENT_BUFFER), ret_i32(c, 0);
    ret_i32(c, 1);
}
