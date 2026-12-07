// KERNEL32 (x64) code page conversion: MultiByteToWideChar / WideCharToMultiByte. CP_UTF8 (65001) exactly as Windows 10
// (invalid input -> U+FFFD, or ERROR_NO_UNICODE_TRANSLATION with MB_ERR_INVALID_CHARS); single-byte code pages (CP_ACP
// = 1252, CP_OEMCP = 437, 20127, 28591) through a 256-entry table built once from the host's iconv.
#include <iconv.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hle.h"
#include "host.h"

enum { ERROR_INVALID_PARAMETER = 87, ERROR_INSUFFICIENT_BUFFER = 122, ERROR_NO_UNICODE_TRANSLATION = 1113,
       ERROR_INVALID_FLAGS = 1004, MB_ERR_INVALID_CHARS = 8, CP_UTF8 = 65001 };

static uint32_t cp_of(uint32_t cp) { return cp == 0 || cp == 3 ? 1252 : cp == 1 || cp == 2 ? 437 : cp; }

typedef struct { uint32_t cp; uint16_t to_u[256]; uint8_t defined[256]; } SbTable;
static SbTable TABLES[4];
static pthread_once_t TABLES_ONCE = PTHREAD_ONCE_INIT;
static void build_tables(void) {
    static const struct { uint32_t cp; const char *name; } cps[] = {{1252, "CP1252"}, {437, "CP437"}, {20127, "ASCII"}, {28591, "ISO-8859-1"}};
    for (int t = 0; t < 4; t++) {
        SbTable *s = &TABLES[t];
        s->cp = cps[t].cp;
        iconv_t cd = iconv_open("UTF-16LE", cps[t].name);
        for (int b = 0; b < 256; b++) {
            char in = (char)b, *ip = &in;
            uint16_t out = 0;
            char *op = (char *)&out;
            size_t il = 1, ol = 2;
            iconv(cd, NULL, NULL, NULL, NULL);
            if (cd != (iconv_t)-1 && iconv(cd, &ip, &il, &op, &ol) != (size_t)-1 && ol == 0) s->to_u[b] = out, s->defined[b] = 1;
            // Windows maps 1252's five undefined bytes (0x81 0x8d 0x8f 0x90 0x9d) to the same C1 code points
            else s->to_u[b] = (uint16_t)b, s->defined[b] = s->cp == 1252;
        }
        if (cd != (iconv_t)-1) iconv_close(cd);
        if (s->cp == 20127) for (int b = 128; b < 256; b++) s->to_u[b] = (uint16_t)(b & 0x7f), s->defined[b] = 1;  // Windows strips bit 7
    }
}
static const SbTable *table(uint32_t cp) {
    pthread_once(&TABLES_ONCE, build_tables);
    for (int t = 0; t < 4; t++)
        if (TABLES[t].cp == cp) return &TABLES[t];
    return NULL;
}

// UTF-8 decoder, Windows 10 rules: each maximal invalid subpart becomes one U+FFFD. Returns units written/needed,
// -1 on invalid input when `strict`.
static int64_t utf8_decode(const uint8_t *s, size_t n, uint16_t *out, int strict) {
    int64_t k = 0;
    for (size_t i = 0; i < n;) {
        uint32_t b = s[i], u, need, lo = 0x80, hi = 0xbf;
        if (b < 0x80) { if (out) out[k] = (uint16_t)b; k++, i++; continue; }
        if (b >= 0xc2 && b <= 0xdf) need = 1, u = b & 0x1f;
        else if (b >= 0xe0 && b <= 0xef) need = 2, u = b & 0x0f, lo = b == 0xe0 ? 0xa0 : 0x80, hi = b == 0xed ? 0x9f : 0xbf;
        else if (b >= 0xf0 && b <= 0xf4) need = 3, u = b & 0x07, lo = b == 0xf0 ? 0x90 : 0x80, hi = b == 0xf4 ? 0x8f : 0xbf;
        else { if (strict) return -1; if (out) out[k] = 0xfffd; k++, i++; continue; }
        size_t j = i + 1;
        uint32_t got = 0;
        for (; got < need && j < n; got++, j++) {
            uint32_t cb = s[j];
            if (cb < (got ? 0x80u : lo) || cb > (got ? 0xbfu : hi)) break;
            u = u << 6 | (cb & 0x3f);
        }
        if (got < need) { if (strict) return -1; if (out) out[k] = 0xfffd; k++, i = j; continue; }
        if (u >= 0x10000) { if (out) out[k] = (uint16_t)(0xd800 + ((u - 0x10000) >> 10)), out[k + 1] = (uint16_t)(0xdc00 + (u & 0x3ff)); k += 2; }
        else { if (out) out[k] = (uint16_t)u; k++; }
        i = j;
    }
    return k;
}

// MultiByteToWideChar(codepage, flags, src, srclen (-1: with the NUL), dst, dstlen (0: size query))
HOST(kernel32, MultiByteToWideChar) {
    uint32_t cp = cp_of((uint32_t)ARG(0)), flags = (uint32_t)ARG(1);
    int32_t len = (int32_t)ARG(3), cap = (int32_t)ARG(5);
    if (!ARG(2) || len < -1 || len == 0 || cap < 0) return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
    const uint8_t *src = ARG_PTR(2);
    size_t n = len < 0 ? strlen((const char *)src) + 1 : (size_t)len;
    int64_t units;
    uint16_t *tmp = NULL;
    if (cp == CP_UTF8) {
        if (flags & ~(uint32_t)MB_ERR_INVALID_CHARS) return set_last_error(c, ERROR_INVALID_FLAGS), ret_i32(c, 0);
        units = utf8_decode(src, n, NULL, flags & MB_ERR_INVALID_CHARS);
        if (units < 0) return set_last_error(c, ERROR_NO_UNICODE_TRANSLATION), ret_i32(c, 0);
        if (cap) tmp = malloc(2 * (size_t)units + 2), utf8_decode(src, n, tmp, 0);
    } else {
        const SbTable *t = table(cp);
        if (!t) {
            char k[64];
            snprintf(k, sizeof k, "MultiByteToWideChar code page %u", cp);
            if (rt_once(k)) stub_log(k, rd64(sp));
            return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
        }
        units = (int64_t)n;
        if (flags & MB_ERR_INVALID_CHARS)
            for (size_t i = 0; i < n; i++)
                if (!t->defined[src[i]]) return set_last_error(c, ERROR_NO_UNICODE_TRANSLATION), ret_i32(c, 0);
        if (cap) {
            tmp = malloc(2 * n + 2);
            for (size_t i = 0; i < n; i++) tmp[i] = t->to_u[src[i]];
        }
    }
    if (!cap) return ret_i32(c, (uint32_t)units);
    if (units > cap) { free(tmp); return set_last_error(c, ERROR_INSUFFICIENT_BUFFER), ret_i32(c, 0); }
    memcpy(ARG_PTR(4), tmp, 2 * (size_t)units);
    free(tmp);
    ret_i32(c, (uint32_t)units);
}

// WideCharToMultiByte(codepage, flags, src, srclen, dst, dstlen, default char, &used default)
// shortcut: no best-fit mapping (Windows turns e.g. U+015F into 's' in 1252 unless WC_NO_BEST_FIT_CHARS); unmappable
// characters become the default char. Add the best-fit tables if the game converts non-Latin-1 text to the ANSI page.
HOST(kernel32, WideCharToMultiByte) {
    uint32_t cp = cp_of((uint32_t)ARG(0));
    int32_t len = (int32_t)ARG(3), cap = (int32_t)ARG(5);
    if (!ARG(2) || len < -1 || len == 0 || cap < 0) return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
    const uint16_t *src = ARG_PTR(2);
    size_t n = 0;
    if (len < 0) { while (src[n]) n++; n++; } else n = (size_t)len;
    uint8_t *out = malloc(4 * n + 4);
    size_t k = 0;
    int used = 0;
    if (cp == CP_UTF8) {
        if (ARG(6) || ARG(7)) return free(out), set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
        for (size_t i = 0; i < n; i++) {
            uint32_t u = src[i];
            if (u >= 0xd800 && u < 0xdc00 && i + 1 < n && src[i + 1] >= 0xdc00 && src[i + 1] < 0xe000)
                u = 0x10000 + ((u - 0xd800) << 10) + (src[++i] - 0xdc00u);
            else if (u >= 0xd800 && u < 0xe000) {
                if (ARG(1) & 0x80) return free(out), set_last_error(c, ERROR_NO_UNICODE_TRANSLATION), ret_i32(c, 0);  // WC_ERR_INVALID_CHARS
                u = 0xfffd;
            }
            if (u < 0x80) out[k++] = (uint8_t)u;
            else if (u < 0x800) out[k++] = (uint8_t)(0xc0 | u >> 6), out[k++] = (uint8_t)(0x80 | (u & 0x3f));
            else if (u < 0x10000) out[k++] = (uint8_t)(0xe0 | u >> 12), out[k++] = (uint8_t)(0x80 | ((u >> 6) & 0x3f)), out[k++] = (uint8_t)(0x80 | (u & 0x3f));
            else out[k++] = (uint8_t)(0xf0 | u >> 18), out[k++] = (uint8_t)(0x80 | ((u >> 12) & 0x3f)),
                 out[k++] = (uint8_t)(0x80 | ((u >> 6) & 0x3f)), out[k++] = (uint8_t)(0x80 | (u & 0x3f));
        }
    } else {
        const SbTable *t = table(cp);
        if (!t) return free(out), set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
        uint8_t def = ARG(6) ? rd8(ARG(6)) : '?';
        for (size_t i = 0; i < n; i++) {
            int b = 0;
            while (b < 256 && !(t->defined[b] && t->to_u[b] == src[i])) b++;
            if (b == 256) b = def, used = 1;
            out[k++] = (uint8_t)b;
        }
    }
    if (ARG(7)) wr32(ARG(7), (uint32_t)used);
    if (cap) {
        if (k > (size_t)cap) return free(out), set_last_error(c, ERROR_INSUFFICIENT_BUFFER), ret_i32(c, 0);
        memcpy(ARG_PTR(4), out, k);
    }
    free(out);
    ret_i32(c, (uint32_t)k);
}

// ---- case mapping and comparison (en-US). The host C library's Unicode tables, through a UTF-8 locale object (the
// process locale stays "C"): towupper/towlower and isw* in the "C" locale know ASCII only. ----
#include <xlocale.h>
#include <wctype.h>
static locale_t NLS_LOCALE;
static void nls_init(void) {
    NLS_LOCALE = newlocale(LC_CTYPE_MASK, "en_US.UTF-8", NULL);
    if (!NLS_LOCALE) { fprintf(stderr, "newlocale(en_US.UTF-8) failed\n"); exit(2); }
}
locale_t nls_locale(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, nls_init);
    return NLS_LOCALE;
}
static size_t wlen(const uint16_t *s) { size_t n = 0; while (s[n]) n++; return n; }
// LCMapString[Ex] body: (flags, src, count or -1, dst, dst count)
static uint32_t lcmap(CPU *c, uint32_t fl, const uint16_t *src, int32_t n, uint64_t dst, int32_t dn) {
    enum { LCMAP_LOWERCASE = 0x100, LCMAP_UPPERCASE = 0x200, LCMAP_SORTKEY = 0x400 };
    locale_t l = nls_locale();
    if (n < 0) n = (int32_t)wlen(src) + 1;
    if (fl & LCMAP_SORTKEY) {  // shortcut: bytes of the upper-cased string, big-endian, then a 0 (as mow4mac), not Windows' sort keys; upgrade if the game compares them
        uint32_t need = 2 * (uint32_t)n + 1;
        if (!dn) return need;
        if ((uint32_t)dn < need) return set_last_error(c, ERROR_INSUFFICIENT_BUFFER), 0;
        for (int32_t i = 0; i < n; i++) {
            uint16_t ch = (uint16_t)towupper_l(src[i], l);
            wr8(dst + 2 * (uint64_t)i, ch >> 8), wr8(dst + 2 * (uint64_t)i + 1, (uint8_t)ch);
        }
        wr8(dst + 2 * (uint64_t)n, 0);
        return need;
    }
    if (fl & ~(uint32_t)(LCMAP_LOWERCASE | LCMAP_UPPERCASE)) {
        char k[64];
        snprintf(k, sizeof k, "LCMapString flags %#x", fl);
        if (rt_once(k)) fprintf(stderr, "[as64mac] stub: %s (only upper/lower case and sort keys)\n", k);
    }
    if (!dn) return (uint32_t)n;
    if (dn < n) return set_last_error(c, ERROR_INSUFFICIENT_BUFFER), 0;
    for (int32_t i = 0; i < n; i++) {
        uint16_t ch = src[i];  // surrogates map to themselves
        wr16(dst + 2 * (uint64_t)i, ch >= 0xd800 && ch < 0xe000 ? ch : (uint16_t)(fl & LCMAP_LOWERCASE ? towlower_l(ch, l) : fl & LCMAP_UPPERCASE ? towupper_l(ch, l) : ch));
    }
    return (uint32_t)n;
}
HOST(kernel32, LCMapStringW) { ret_i32(c, lcmap(c, (uint32_t)ARG(1), ARG_PTR(2), (int32_t)ARG(3), ARG(4), (int32_t)ARG(5))); }
// LCMapStringEx(locale name, flags, src, n, dst, dn, version info, reserved, sort handle)
HOST(kernel32, LCMapStringEx) { ret_i32(c, lcmap(c, (uint32_t)ARG(1), ARG_PTR(2), (int32_t)ARG(3), ARG(4), (int32_t)ARG(5))); }
// CompareStringW(lcid, flags, s1, n1, s2, n2) -> CSTR_LESS_THAN 1 / EQUAL 2 / GREATER 3
// shortcut: code unit order (as mow4mac), NORM_IGNORECASE folds case; Windows' linguistic order differs for
// punctuation and accents. Upgrade if a sorted list in the game shows the difference.
HOST(kernel32, CompareStringW) {
    const uint16_t *a = ARG_PTR(2), *b = ARG_PTR(4);
    int32_t na = (int32_t)ARG(3), nb = (int32_t)ARG(5);
    if (na < 0) na = (int32_t)wlen(a);
    if (nb < 0) nb = (int32_t)wlen(b);
    int ic = ARG(1) & 1;
    locale_t l = nls_locale();
    for (int32_t i = 0; i < na && i < nb; i++) {
        uint32_t x = a[i], y = b[i];
        if (ic) x = (uint32_t)towlower_l(x, l), y = (uint32_t)towlower_l(y, l);
        if (x != y) return ret_i32(c, x < y ? 1 : 3);
    }
    ret_i32(c, na < nb ? 1 : na > nb ? 3 : 2);
}

// CompareStringOrdinal(s1, n1, s2, n2, ignore case) -> CSTR_LESS_THAN 1 / EQUAL 2 / GREATER 3, 0 on bad arguments.
// Code-unit order; ignore case compares the upper-case forms (Windows: RtlUpcaseUnicodeChar, one code unit at a time).
// Callers (AS64 1.2.15): Multiplayer::isPathUnder, eFilesService::eFileList::CheckPaths (shared match files).
HOST(kernel32, CompareStringOrdinal) {
    const uint16_t *a = ARG_PTR(0), *b = ARG_PTR(2);
    int32_t na = (int32_t)ARG(1), nb = (int32_t)ARG(3);
    if ((!a && na) || (!b && nb)) return set_last_error(c, 87), ret_i32(c, 0);
    if (na < 0) na = (int32_t)wlen(a);
    if (nb < 0) nb = (int32_t)wlen(b);
    int ic = (uint32_t)ARG(4) != 0;
    locale_t l = nls_locale();
    for (int32_t i = 0; i < na && i < nb; i++) {
        uint32_t x = a[i], y = b[i];
        if (ic && (x < 0xd800 || x >= 0xe000)) x = (uint32_t)towupper_l(x, l);
        if (ic && (y < 0xd800 || y >= 0xe000)) y = (uint32_t)towupper_l(y, l);
        if (x != y) return ret_i32(c, x < y ? 1 : 3);
    }
    ret_i32(c, na < nb ? 1 : na > nb ? 3 : 2);
}

// ---- FormatMessageA/W(flags, source, message id, language, buffer, size, arguments). Callers: the STL's
// system_category().message(), zlib gz_strwinerror, Lua's loadlib, dxerr (HRESULT descriptions; it has its own table
// when this fails). FROM_SYSTEM: Windows' en-US text for the codes below; HRESULT_FROM_WIN32 (0x8007xxxx) maps to the
// code. shortcut: Windows' message table has ~2,700 more system messages; an id not here fails with
// ERROR_MR_MID_NOT_FOUND, as Windows does for an unknown id (callers print the number); add the ids a log shows. ----
static const struct { uint32_t id; const char *text; } SYSTEM_MESSAGES[] = {
    {0, "The operation completed successfully."}, {1, "Incorrect function."},
    {2, "The system cannot find the file specified."}, {3, "The system cannot find the path specified."},
    {4, "The system cannot open the file."}, {5, "Access is denied."}, {6, "The handle is invalid."},
    {8, "Not enough memory resources are available to process this command."}, {12, "The access code is invalid."},
    {13, "The data is invalid."}, {14, "Not enough memory resources are available to complete this operation."},
    {15, "The system cannot find the drive specified."}, {18, "There are no more files."},
    {19, "The media is write protected."}, {21, "The device is not ready."},
    {32, "The process cannot access the file because it is being used by another process."},
    {33, "The process cannot access the file because another process has locked a portion of the file."},
    {38, "Reached the end of the file."}, {50, "The request is not supported."}, {80, "The file exists."},
    {87, "The parameter is incorrect."}, {109, "The pipe has been ended."}, {111, "The file name is too long."},
    {112, "There is not enough space on the disk."}, {120, "This function is not supported on this system."},
    {122, "The data area passed to a system call is too small."},
    {123, "The filename, directory name, or volume label syntax is incorrect."},
    {126, "The specified module could not be found."}, {127, "The specified procedure could not be found."},
    {145, "The directory is not empty."}, {183, "Cannot create a file when that file already exists."},
    {193, "%1 is not a valid Win32 application."},
    {203, "The system could not find the environment option that was entered."},
    {206, "The filename or extension is too long."}, {231, "All pipe instances are busy."},
    {232, "The pipe is being closed."}, {233, "No process is on the other end of the pipe."},
    {234, "More data is available."}, {259, "No more data is available."}, {267, "The directory name is invalid."},
    {487, "Attempt to access invalid address."}, {535, "There is a process on other end of the pipe."},
    {536, "Waiting for a process to open the other end of the pipe."},
    {995, "The I/O operation has been aborted because of either a thread exit or an application request."},
    {996, "Overlapped I/O event is not in a signaled state."}, {997, "Overlapped I/O operation is in progress."},
    {998, "Invalid access to memory location."}, {1004, "Invalid flags."},
    {1113, "No mapping for the Unicode character exists in the target multi-byte code page."},
    {1168, "Element not found."}, {1460, "This operation returned because the timeout period expired."},
    {10004, "A blocking operation was interrupted by a call to WSACancelBlockingCall."},
    {10013, "An attempt was made to access a socket in a way forbidden by its access permissions."},
    {10014, "The system detected an invalid pointer address in attempting to use a pointer argument in a call."},
    {10022, "An invalid argument was supplied."}, {10024, "Too many open sockets."},
    {10035, "A non-blocking socket operation could not be completed immediately."},
    {10036, "A blocking operation is currently executing."},
    {10038, "An operation was attempted on something that is not a socket."},
    {10040, "A message sent on a datagram socket was larger than the internal message buffer or some other network "
            "limit, or the buffer used to receive a datagram into was smaller than the datagram itself."},
    {10048, "Only one usage of each socket address (protocol/network address/port) is normally permitted."},
    {10049, "The requested address is not valid in its context."},
    {10050, "A socket operation encountered a dead network."},
    {10051, "A socket operation was attempted to an unreachable network."},
    {10053, "An established connection was aborted by the software in your host machine."},
    {10054, "An existing connection was forcibly closed by the remote host."},
    {10057, "A request to send or receive data was disallowed because the socket is not connected and (when sending on "
            "a datagram socket using a sendto call) no address was supplied."},
    {10060, "A connection attempt failed because the connected party did not properly respond after a period of time, "
            "or established connection failed because connected host has failed to respond."},
    {10061, "No connection could be made because the target machine actively refused it."},
    {10065, "A socket operation was attempted to an unreachable host."},
    {10093, "Either the application has not called WSAStartup, or WSAStartup failed."}, {11001, "No such host is known."},
    {0x80004001, "Not implemented"}, {0x80004002, "No such interface supported"}, {0x80004003, "Invalid pointer"},
    {0x80004004, "Operation aborted"}, {0x80004005, "Unspecified error"}, {0x8000ffff, "Catastrophic failure"},
    {0x80040154, "Class not registered"},
};
const char *system_message(uint32_t id) {  // NULL if not in the table
    if ((id & 0xffff0000u) == 0x80070000u) id &= 0xffff;  // HRESULT_FROM_WIN32
    for (size_t i = 0; i < sizeof SYSTEM_MESSAGES / sizeof SYSTEM_MESSAGES[0]; i++)
        if (SYSTEM_MESSAGES[i].id == id) return SYSTEM_MESSAGES[i].text;
    return NULL;
}
enum { FM_ALLOCATE_BUFFER = 0x100, FM_IGNORE_INSERTS = 0x200, FM_FROM_STRING = 0x400, FM_FROM_HMODULE = 0x800,
       FM_FROM_SYSTEM = 0x1000, FM_ARGUMENT_ARRAY = 0x2000, FM_MAX_WIDTH_MASK = 0xff, ERROR_MR_MID_NOT_FOUND = 317,
       ERROR_RESOURCE_LANG_NOT_FOUND = 15100 };
typedef struct { uint16_t *p; size_t n, cap; } U16Buf;
static void u16_put(U16Buf *b, uint16_t u) {
    if (b->n == b->cap) b->cap = b->cap ? 2 * b->cap : 256, b->p = realloc(b->p, 2 * b->cap);
    b->p[b->n++] = u;
}
static void u16_puts(U16Buf *b, const char *s) { while (*s) u16_put(b, (uint8_t)*s++); }
// One insert %k!fmt! (fmt "s" when absent). wide: the call is FormatMessageW (s = wchar_t *, S = char *; A: the reverse).
static int fm_insert(CPU *c, U16Buf *b, const char *fmt, uint64_t arg, int wide) {
    char conv = fmt[strlen(fmt) - 1], flags[32] = "";
    int big = strstr(fmt, "I64") || strstr(fmt, "ll"), wstr = conv == 'S' ? !wide : conv == 's' ? (strstr(fmt, "ls") || strstr(fmt, "ws") ? 1 : strstr(fmt, "hs") ? 0 : wide) : 0;
    size_t k = 0;
    for (const char *f = fmt; *f && strchr("-+ #0123456789.", *f) && k < sizeof flags - 1; f++) flags[k++] = *f;
    flags[k] = 0;
    if (strchr(flags, '*')) return 0;
    if (conv == 's' || conv == 'S') {
        if (flags[0]) return 0;  // width / precision on a string: not needed so far
        if (wstr && !wide) return 0;  // a wide string into FormatMessageA: needs WideCharToMultiByte; not needed so far
        if (!arg) { u16_puts(b, "(null)"); return 1; }
        if (wstr) for (const uint16_t *s = (const uint16_t *)(uintptr_t)arg; *s; s++) u16_put(b, *s);
        else if (wide) { const SbTable *t = table(1252); for (const uint8_t *s = (const uint8_t *)(uintptr_t)arg; *s; s++) u16_put(b, t->to_u[*s]); }
        else for (const uint8_t *s = (const uint8_t *)(uintptr_t)arg; *s; s++) u16_put(b, *s);  // A: bytes stay bytes
        return 1;
    }
    char hf[48], out[96];
    if (conv == 'c' || conv == 'C') { u16_put(b, (uint16_t)arg); return 1; }
    if (!strchr("diuxXo", conv)) return 0;
    snprintf(hf, sizeof hf, "%%%sll%c", flags, conv);
    if (big) snprintf(out, sizeof out, hf, (long long)arg);
    else if (conv == 'd' || conv == 'i') snprintf(out, sizeof out, hf, (long long)(int32_t)arg);
    else snprintf(out, sizeof out, hf, (long long)(uint32_t)arg);
    u16_puts(b, out);
    (void)c;
    return 1;
}
static void format_message(CPU *c, uint64_t sp, int wide) {
    uint32_t flags = (uint32_t)ARG(0), width = flags & FM_MAX_WIDTH_MASK, lang = (uint32_t)ARG(3);
    uint64_t src = ARG(1), out = ARG(4), size = (uint32_t)ARG(5), args = ARG(6);
    if ((flags & FM_FROM_HMODULE && !(flags & FM_FROM_SYSTEM && !src)) || (width && width != FM_MAX_WIDTH_MASK)) {
        fprintf(stderr, "unimplemented import kernel32.dll!FormatMessage%c(flags %#x: %s)\n", wide ? 'W' : 'A', flags,
                width && width != FM_MAX_WIDTH_MASK ? "line width" : "message table of a module");
        exit(9);
    }
    U16Buf text = {0}, res = {0};
    if (flags & FM_FROM_STRING) {
        if (!src) return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
        if (wide) for (const uint16_t *s = (const uint16_t *)(uintptr_t)src; *s; s++) u16_put(&text, *s);
        else for (const uint8_t *s = (const uint8_t *)(uintptr_t)src; *s; s++) u16_put(&text, *s);
    } else if (flags & FM_FROM_SYSTEM) {
        if (lang && lang != 0x400 && lang != 0x409 && lang != 0x800 && lang != 0xc00)
            return set_last_error(c, ERROR_RESOURCE_LANG_NOT_FOUND), ret_i32(c, 0);
        const char *m = system_message((uint32_t)ARG(2));
        if (!m) return set_last_error(c, ERROR_MR_MID_NOT_FOUND), ret_i32(c, 0);
        u16_puts(&text, m), u16_puts(&text, "\r\n");  // the message table's own line end
    } else return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
    for (size_t i = 0; i < text.n; i++) {
        uint16_t u = text.p[i];
        if (u == '\r' && i + 1 < text.n && text.p[i + 1] == '\n') {  // a line break of the text itself
            if (width) u16_put(&res, ' '); else u16_put(&res, '\r'), u16_put(&res, '\n');
            i++;
            continue;
        }
        if (u != '%' || i + 1 == text.n) { u16_put(&res, u); continue; }
        uint16_t e = text.p[++i];
        if (e == '0') break;  // end of the message, no line end
        if (e == 'n') { u16_put(&res, '\r'), u16_put(&res, '\n'); continue; }
        if (e == 'r') { u16_put(&res, '\r'); continue; }
        if (e == 't') { u16_put(&res, '\t'); continue; }
        if (e < '1' || e > '9') { u16_put(&res, e); continue; }  // %% %. %! %space: the character itself
        size_t start = i - 1;
        uint32_t k = e - '0';
        if (i + 1 < text.n && text.p[i + 1] >= '0' && text.p[i + 1] <= '9') k = k * 10 + (text.p[++i] - '0');
        char fmt[32] = "s";
        if (i + 1 < text.n && text.p[i + 1] == '!') {
            size_t j = i + 2, f = 0;
            while (j < text.n && text.p[j] != '!' && f < sizeof fmt - 1) fmt[f++] = (char)text.p[j++];
            if (j == text.n || text.p[j] != '!') { u16_put(&res, '%'), i = start; continue; }
            fmt[f] = 0, i = j;
        }
        if (flags & FM_IGNORE_INSERTS) {
            for (size_t j = start; j <= i; j++) u16_put(&res, text.p[j]);
            continue;
        }
        if (!args) return free(text.p), free(res.p), set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
        uint64_t slots = flags & FM_ARGUMENT_ARRAY ? args : rd64(args);  // x64 va_list: 8-byte slots
        if (!fm_insert(c, &res, fmt, rd64(slots + 8 * (uint64_t)(k - 1)), wide)) {
            fprintf(stderr, "unimplemented import kernel32.dll!FormatMessage%c(insert format !%s!)\n", wide ? 'W' : 'A', fmt);
            exit(9);
        }
    }
    free(text.p);
    size_t n = res.n, unit = wide ? 2 : 1;
    uint64_t dst = out;
    if (flags & FM_ALLOCATE_BUFFER) {
        if (!out) return free(res.p), set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
        dst = (uint64_t)(uintptr_t)calloc(n + 1 > size ? n + 1 : size, unit);  // LocalFree = free
        wr64(out, dst);
    } else if (!out || n + 1 > size) return free(res.p), set_last_error(c, ERROR_INSUFFICIENT_BUFFER), ret_i32(c, 0);
    for (size_t i = 0; i < n; i++)
        if (wide) wr16(dst + 2 * i, res.p[i]); else wr8(dst + i, (uint8_t)res.p[i]);  // A: system text is ASCII
    if (wide) wr16(dst + 2 * n, 0); else wr8(dst + n, 0);
    free(res.p);
    ret_i32(c, (uint32_t)n);
}
HOST(kernel32, FormatMessageA) { format_message(c, sp, 0); }
HOST(kernel32, FormatMessageW) { format_message(c, sp, 1); }
