// KERNEL32 (x64) national language support added for inspection 2 Ö4:
//  - GetDateFormatW/Ex, GetTimeFormatW/Ex: the UCRT's strftime (store_winword: %c %x %X under a non-Gregorian
//    calendar) and icuin77's Win32DateFormat (ICU "@compat=host" locales). Windows' picture syntax.
//  - GetNumberFormatEx, GetCurrencyFormatEx: icuin77's Win32NumberFormat (the same "@compat=host").
//  - LCIDToLocaleName, LocaleNameToLCID, ResolveLocaleName: icuuc77 locmap.cpp / icuin77, through macOS's own ICU
//    (libicucore: the same LCID table ICU ships).
//  - GetUserGeoID, GetGeoInfoW: icuuc77 wintz.cpp asks the user's country (GEO_ISO2) to pick the IANA zone for the
//    Windows zone name GetDynamicTimeZoneInformation gives.
// Locale: this runtime's user locale is en-US (kernel32_proc.c GetUserDefaultLCID 0x409, GetLocaleInfoW); the
// formats know en-US and the invariant locale, and stop on any other (they would need that locale's Windows data).
// Self-test: runtime/text_test.c.
#include <CoreFoundation/CoreFoundation.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "hle.h"
#include "host.h"

enum { ERROR_INSUFFICIENT_BUFFER = 122, ERROR_INVALID_PARAMETER = 87, ERROR_INVALID_FLAGS = 1004 };

// macOS's ICU (libicucore exports the C API without version suffixes; no public headers)
typedef uint16_t UChar;
int32_t uloc_getLocaleForLCID(uint32_t lcid, char *locale, int32_t cap, int *status);
uint32_t uloc_getLCID(const char *locale);
int32_t uloc_toLanguageTag(const char *locale, char *tag, int32_t cap, int8_t strict, int *status);
int32_t uloc_forLanguageTag(const char *tag, char *locale, int32_t cap, int32_t *parsed, int *status);
int32_t uloc_addLikelySubtags(const char *locale, char *out, int32_t cap, int *status);

// ---- locales ----
enum { LOC_NONE, LOC_EN_US, LOC_INVARIANT };
static int lcid_kind(uint32_t lcid) {
    if (lcid == 0x7f) return LOC_INVARIANT;
    // 0 (neutral), LOCALE_USER_DEFAULT, SYSTEM_DEFAULT, CUSTOM_DEFAULT, CUSTOM_UNSPECIFIED, CUSTOM_UI_DEFAULT, en-US
    return lcid == 0 || lcid == 0x400 || lcid == 0x800 || lcid == 0xc00 || lcid == 0x1000 || lcid == 0x1400 || lcid == 0x409 ? LOC_EN_US : LOC_NONE;
}
static int name_kind(uint64_t wname, char *name, size_t n) {
    if (!wname) return snprintf(name, n, "(user default)"), LOC_EN_US;  // LOCALE_NAME_USER_DEFAULT
    utf16_to_utf8(wname, name, n);
    if (!*name) return LOC_INVARIANT;
    return !strcasecmp(name, "en-US") || !strcmp(name, "!x-sys-default-locale") ? LOC_EN_US : LOC_NONE;
}
static void unsupported_locale(const char *fn, const char *what) {
    fprintf(stderr, "unimplemented import kernel32.dll!%s for locale %s (only en-US and the invariant locale)\n", fn, what);
    exit(9);
}
static uint32_t put_w(CPU *c, const char *s, uint64_t out, int32_t cap) {  // -> chars with the NUL, 0 if too small
    uint32_t need = 0;
    uint16_t *tmp = wstrdup_utf8(s);
    while (tmp[need]) need++;
    need++;
    if (cap == 0) return free(tmp), need;
    if ((uint32_t)cap < need || !out) return free(tmp), set_last_error(c, ERROR_INSUFFICIENT_BUFFER), 0;
    memcpy((void *)(uintptr_t)out, tmp, 2 * (size_t)need);
    free(tmp);
    return need;
}

// Windows' names where ICU's LCID table differs ([MS-LCID]): Chinese without the script, Central Kurdish "ku", the
// alternate sorts' "_xxx" suffix (ICU gives "es-ES-u-co-trad" etc. or nothing). Both directions.
static const struct { uint32_t lcid; const char *name; } WIN_NAMES[] = {
    {0x404, "zh-TW"}, {0xc04, "zh-HK"}, {0x1004, "zh-SG"}, {0x1404, "zh-MO"}, {0x492, "ku-Arab-IQ"}, {0x7c92, "ku-Arab"},
    {0x40a, "es-ES_tradnl"}, {0x10407, "de-DE_phoneb"}, {0x1040e, "hu-HU_tchncl"}, {0x10437, "ka-GE_modern"},
    {0x20804, "zh-CN_stroke"}, {0x21004, "zh-SG_stroke"}, {0x21404, "zh-MO_stroke"}, {0x30404, "zh-TW_pronun"},
    {0x40404, "zh-TW_radstr"}, {0x40411, "ja-JP_radstr"}, {0x40c04, "zh-HK_radstr"}, {0x41404, "zh-MO_radstr"},
};
// LCIDToLocaleName(lcid, name, size in chars, flags)
// Names come from ICU's LCID table as BCP 47 tags (macOS's ICU: 0x804 "zh-CN", 0x241a "sr-Latn-RS", as Windows),
// Windows' own where they differ (WIN_NAMES). Only ICU's own LCID conversions call this.
HOST(kernel32, LCIDToLocaleName) {
    uint32_t lcid = (uint32_t)ARG(0);
    int32_t cap = (int32_t)ARG(2);
    char loc[160] = "", tag[160] = "";
    int k = lcid_kind(lcid), st = 0;
    for (size_t i = 0; i < sizeof WIN_NAMES / sizeof *WIN_NAMES; i++)
        if (WIN_NAMES[i].lcid == lcid) strcpy(tag, WIN_NAMES[i].name);
    if (k == LOC_INVARIANT || *tag) {}
    else if (k == LOC_EN_US) strcpy(tag, "en-US");
    else if (uloc_getLocaleForLCID(lcid, loc, sizeof loc, &st) <= 0 || st > 0 ||
             (st = 0, uloc_toLanguageTag(loc, tag, sizeof tag, 0, &st)) <= 0 || st > 0)
        return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
    if (cap < 0) return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
    ret_i32(c, put_w(c, tag, ARG(1), cap));
}
// LocaleNameToLCID(name, flags)
HOST(kernel32, LocaleNameToLCID) {
    char name[160], loc[160];
    int k = name_kind(ARG(0), name, sizeof name), st = 0;
    if (k == LOC_EN_US) return ret_i32(c, 0x409);
    if (k == LOC_INVARIANT) return ret_i32(c, 0x7f);
    for (size_t i = 0; i < sizeof WIN_NAMES / sizeof *WIN_NAMES; i++)
        if (!strcasecmp(name, WIN_NAMES[i].name)) return ret_i32(c, WIN_NAMES[i].lcid);
    uint32_t lcid = uloc_forLanguageTag(name, loc, sizeof loc, NULL, &st) > 0 && st <= 0 ? uloc_getLCID(loc) : 0;
    if (!lcid) set_last_error(c, ERROR_INVALID_PARAMETER);
    ret_i32(c, lcid);
}
// ResolveLocaleName(name, out, size in chars): the best supported locale for a name ("en" -> "en-US").
// shortcut: ICU's likely subtags with the script dropped unless the name had one; Windows keeps the script for a few
// languages (sr, uz, az, ...). Only icuin77's "@compat=host" formats call this.
HOST(kernel32, ResolveLocaleName) {
    char name[160], loc[160], max[160], tag[160];
    int k = name_kind(ARG(0), name, sizeof name), st = 0;
    int32_t cap = (int32_t)ARG(2);
    if (k == LOC_EN_US) return ret_i32(c, put_w(c, "en-US", ARG(1), cap));
    if (k == LOC_INVARIANT) return ret_i32(c, put_w(c, "", ARG(1), cap));
    if (uloc_forLanguageTag(name, loc, sizeof loc, NULL, &st) <= 0 || st > 0 || (st = 0, uloc_addLikelySubtags(loc, max, sizeof max, &st)) <= 0 ||
        st > 0)
        return ret_i32(c, 0);
    const char *u = strchr(loc, '_');  // ll_Ssss...: a script subtag is the 4-letter second one
    int had_script = u && (strlen(u + 1) == 4 || (strlen(u + 1) > 4 && u[5] == '_'));
    if (!had_script) {  // ll_Ssss_RR -> ll_RR
        char *a = strchr(max, '_'), *b = a ? strchr(a + 1, '_') : NULL;
        if (a && b && b - a == 5) memmove(a, b, strlen(b) + 1);
    }
    st = 0;
    if (uloc_toLanguageTag(max, tag, sizeof tag, 0, &st) <= 0 || st > 0) return ret_i32(c, 0);
    ret_i32(c, put_w(c, tag, ARG(1), cap));
}

// ---- the user's country ----
// GetUserGeoID(GEOCLASS_NATION 16) -> GEOID. shortcut: not Windows' GEOID numbers (a table of ~300 this runtime
// doesn't have): the id carries macOS's country code ('C' << 8 | 'Z', plus GEO_BASE), which GetGeoInfoW reads back;
// its only caller (icuuc77 wintz.cpp) passes it straight to GetGeoInfoW. Upgrade to the real numbers if anything
// compares them.
enum { GEOCLASS_NATION = 16, GEO_ISO2 = 4, GEOID_NOT_AVAILABLE = -1, GEO_BASE = 0x100000 };
static uint32_t user_geoid(void) {
    CFLocaleRef l = CFLocaleCopyCurrent();
    CFStringRef cc = l ? CFLocaleGetValue(l, kCFLocaleCountryCode) : NULL;
    char s[8] = "";
    if (cc) CFStringGetCString(cc, s, sizeof s, kCFStringEncodingASCII);
    if (l) CFRelease(l);
    return strlen(s) == 2 ? GEO_BASE | (uint32_t)(uint8_t)s[0] << 8 | (uint8_t)s[1] : (uint32_t)GEOID_NOT_AVAILABLE;
}
HOST(kernel32, GetUserGeoID) {
    if ((uint32_t)ARG(0) != GEOCLASS_NATION) return ret_i32(c, (uint32_t)GEOID_NOT_AVAILABLE);  // GEOCLASS_REGION: none set
    ret_i32(c, user_geoid());
}
// GetGeoInfoW(geoid, type, data, size in chars, language)
HOST(kernel32, GetGeoInfoW) {
    uint32_t id = (uint32_t)ARG(0), type = (uint32_t)ARG(1);
    if ((id & ~0xffffu) != GEO_BASE) return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
    if (type != GEO_ISO2) {
        fprintf(stderr, "unimplemented import kernel32.dll!GetGeoInfoW(type %u)\n", type);
        exit(9);
    }
    char iso[3] = {(char)(id >> 8), (char)id, 0};
    ret_i32(c, put_w(c, iso, ARG(2), (int32_t)ARG(3)));
}

// ---- dates and times: Windows' pictures (d dd ddd dddd, M MM MMM MMMM, y yy yyyy, g gg; h hh H HH m mm s ss t tt;
// 'quoted text'). ----
static const char *DAYS[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
static const char *MONTHS[] = {"January", "February", "March", "April", "May", "June", "July", "August", "September",
                               "October", "November", "December"};
typedef struct { char *p; size_t n, cap; } SBuf;
static void sb_put(SBuf *b, const char *s, size_t n) {
    if (b->n + n + 1 > b->cap) b->cap = 2 * (b->n + n + 1) + 64, b->p = realloc(b->p, b->cap);
    memcpy(b->p + b->n, s, n), b->n += n, b->p[b->n] = 0;
}
static void sb_fmt(SBuf *b, const char *fmt, int v) { char t[32]; sb_put(b, t, (size_t)snprintf(t, sizeof t, fmt, v)); }
typedef struct { int year, month, day, dow, hour, minute, second; } Stamp;
// One picture. date: date tokens are fields (time letters are text), else time tokens are; skip: TIME_* flags.
// A skipped field also drops the text since the last field (the separator before it), as Windows does.
static int picture(SBuf *b, const char *f, const Stamp *t, int date, uint32_t skip) {
    enum { NO_MS = 1, NO_S = 2, NO_MARKER = 4, FORCE24 = 8 };
    size_t after_field = 0;
    for (const char *p = f; *p;) {
        char ch = *p;
        if (ch == '\'') {  // quoted text; '' inside is a quote
            for (p++; *p; p++) {
                if (*p == '\'' && p[1] == '\'') { sb_put(b, "'", 1), p++; continue; }
                if (*p == '\'') { p++; break; }
                sb_put(b, p, 1);
            }
            continue;
        }
        int n = 1;
        while (p[n] == ch) n++;
        int field = date ? strchr("dMyg", ch) != NULL : strchr("hHmst", ch) != NULL;
        if (!field) { sb_put(b, p, 1), p++; continue; }
        p += n;
        if (!date && ((ch == 'm' && skip & NO_MS) || (ch == 's' && skip & (NO_MS | NO_S)) || (ch == 't' && skip & NO_MARKER))) {
            b->n = after_field, b->p[b->n] = 0;
            continue;
        }
        switch (ch) {
        case 'd':
            if (n <= 2) sb_fmt(b, n == 1 ? "%d" : "%02d", t->day);
            else sb_put(b, DAYS[t->dow], n == 3 ? 3 : strlen(DAYS[t->dow]));
            break;
        case 'M':
            if (n <= 2) sb_fmt(b, n == 1 ? "%d" : "%02d", t->month);
            else sb_put(b, MONTHS[t->month - 1], n == 3 ? 3 : strlen(MONTHS[t->month - 1]));
            break;
        case 'y': sb_fmt(b, n == 1 ? "%d" : n == 2 ? "%02d" : "%d", n <= 2 ? t->year % 100 : t->year); break;
        case 'g': sb_put(b, "A.D.", 4); break;
        case 'h': case 'H': {
            int h = ch == 'H' || skip & FORCE24 ? t->hour : (t->hour + 11) % 12 + 1;
            sb_fmt(b, n == 1 ? "%d" : "%02d", h);
            break;
        }
        case 'm': sb_fmt(b, n == 1 ? "%d" : "%02d", t->minute); break;
        case 's': sb_fmt(b, n == 1 ? "%d" : "%02d", t->second); break;
        case 't':
            if (skip & FORCE24) { b->n = after_field, b->p[b->n] = 0; continue; }
            sb_put(b, t->hour < 12 ? "AM" : "PM", n == 1 ? 1 : 2);
            break;
        }
        after_field = b->n;
    }
    return 1;
}
static int stamp_of(CPU *c, uint64_t st, Stamp *t, int date) {  // SYSTEMTIME (NULL: now, local) -> 0 if invalid
    if (!st) {
        time_t now = time(NULL);
        struct tm l;
        localtime_r(&now, &l);
        *t = (Stamp){l.tm_year + 1900, l.tm_mon + 1, l.tm_mday, l.tm_wday, l.tm_hour, l.tm_min, l.tm_sec};
        return 1;
    }
    *t = (Stamp){rd16(st), rd16(st + 2), rd16(st + 6), 0, rd16(st + 8), rd16(st + 10), rd16(st + 12)};
    if (date) {
        static const int md[] = {31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
        int leap = (t->year % 4 == 0 && t->year % 100) || t->year % 400 == 0;
        if (t->year < 1601 || t->year > 30827 || t->month < 1 || t->month > 12 || t->day < 1 ||
            t->day > md[t->month - 1] - (t->month == 2 && !leap))
            return 0;
        struct tm g = {.tm_mday = t->day, .tm_mon = t->month - 1, .tm_year = t->year - 1900, .tm_hour = 12};
        time_t s = timegm(&g);
        gmtime_r(&s, &g);
        t->dow = g.tm_wday;  // Windows computes it; wDayOfWeek is ignored
    } else if (t->hour > 23 || t->minute > 59 || t->second > 59 || rd16(st + 14) > 999)
        return 0;
    (void)c;
    return 1;
}
// kind: LOC_EN_US / LOC_INVARIANT; date: GetDateFormat (1) or GetTimeFormat (0)
static void format_stamp(CPU *c, int kind, uint32_t flags, uint64_t st, uint64_t wfmt, uint64_t out, int32_t cap, int date) {
    enum { SHORT = 1, LONG = 2, ALT_CAL = 4, YEARMONTH = 8, MONTHDAY = 0x80, LAYOUT = 0x70, NOUSEROVERRIDE = 0x80000000u };
    Stamp t;
    if (cap < 0 || (cap && !out)) return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
    if (!stamp_of(c, st, &t, date)) return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
    char f[256];
    flags &= ~NOUSEROVERRIDE;
    if (date) {
        uint32_t which = flags & (SHORT | LONG | YEARMONTH | MONTHDAY);
        if (flags & ALT_CAL || flags & ~(uint32_t)(SHORT | LONG | YEARMONTH | MONTHDAY | LAYOUT) || (wfmt && which) ||
            (which & (which - 1)))
            return set_last_error(c, ERROR_INVALID_FLAGS), ret_i32(c, 0);
        if (wfmt) utf16_to_utf8(wfmt, f, sizeof f);
        else if (kind == LOC_INVARIANT)
            strcpy(f, which == LONG ? "dddd, dd MMMM yyyy" : which == YEARMONTH ? "yyyy MMMM" : which == MONTHDAY ? "MMMM dd" : "MM/dd/yyyy");
        else strcpy(f, which == LONG ? "dddd, MMMM d, yyyy" : which == YEARMONTH ? "MMMM yyyy" : which == MONTHDAY ? "MMMM d" : "M/d/yyyy");
    } else {
        if (flags & ~0xfu) return set_last_error(c, ERROR_INVALID_FLAGS), ret_i32(c, 0);
        if (wfmt) utf16_to_utf8(wfmt, f, sizeof f);
        else strcpy(f, kind == LOC_INVARIANT ? "HH:mm:ss" : "h:mm:ss tt");
    }
    SBuf b = {0};
    sb_put(&b, "", 0);
    picture(&b, f, &t, date, date ? 0 : flags);
    uint32_t n = put_w(c, b.p, out, cap);
    free(b.p);
    ret_i32(c, n);
}
// GetDateFormatW(lcid, flags, &date, picture, out, size in chars) / GetDateFormatEx(name, ..., calendar)
HOST(kernel32, GetDateFormatW) {
    int k = lcid_kind((uint32_t)ARG(0));
    if (!k) { char s[16]; snprintf(s, sizeof s, "%#x", (uint32_t)ARG(0)); unsupported_locale("GetDateFormatW", s); }
    format_stamp(c, k, (uint32_t)ARG(1), ARG(2), ARG(3), ARG(4), (int32_t)ARG(5), 1);
}
HOST(kernel32, GetDateFormatEx) {
    char name[160];
    int k = name_kind(ARG(0), name, sizeof name);
    if (!k) unsupported_locale("GetDateFormatEx", name);
    if (ARG(6)) return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);  // lpCalendar: reserved, NULL
    format_stamp(c, k, (uint32_t)ARG(1), ARG(2), ARG(3), ARG(4), (int32_t)ARG(5), 1);
}
// GetTimeFormatW(lcid, flags, &time, picture, out, size in chars) / GetTimeFormatEx(name, ...)
HOST(kernel32, GetTimeFormatW) {
    int k = lcid_kind((uint32_t)ARG(0));
    if (!k) { char s[16]; snprintf(s, sizeof s, "%#x", (uint32_t)ARG(0)); unsupported_locale("GetTimeFormatW", s); }
    format_stamp(c, k, (uint32_t)ARG(1), ARG(2), ARG(3), ARG(4), (int32_t)ARG(5), 0);
}
HOST(kernel32, GetTimeFormatEx) {
    char name[160];
    int k = name_kind(ARG(0), name, sizeof name);
    if (!k) unsupported_locale("GetTimeFormatEx", name);
    format_stamp(c, k, (uint32_t)ARG(1), ARG(2), ARG(3), ARG(4), (int32_t)ARG(5), 0);
}

// ---- numbers: GetNumberFormatEx(name, flags, value, NUMBERFMTW (NULL: the locale's), out, size) and
// GetCurrencyFormatEx(name, flags, value, CURRENCYFMTW, out, size). The value is a string: [-]digits[.digits].
// NUMBERFMTW: NumDigits @0, LeadingZero @4, Grouping @8, lpDecimalSep @16, lpThousandSep @24, NegativeOrder @32;
// CURRENCYFMTW adds PositiveOrder @36, lpCurrencySymbol @40. Grouping 3 = "3;0", 32 = "3;2;0", 320 = "3;2". ----
typedef struct { uint32_t digits, lead, grouping, neg, pos; char dec[16], thou[16], sym[16]; } NumFmt;
static int num_body(SBuf *b, const char *v, const NumFmt *f, int *negative) {  // 0 if v isn't a number
    const char *p = v;
    *negative = *p == '-';
    if (*negative) p++;
    const char *ip = p;
    while (*p >= '0' && *p <= '9') p++;
    size_t il = (size_t)(p - ip);
    const char *fp = "";
    size_t fl = 0;
    if (*p == '.') { fp = ++p; while (*p >= '0' && *p <= '9') p++; fl = (size_t)(p - fp); }
    if (*p || (!il && !fl)) return 0;
    // digits: integer part, then fraction padded / rounded half up to f->digits
    size_t nd = il + f->digits;
    char *d = calloc(nd + 2, 1);
    memcpy(d + 1, ip, il);
    d[0] = '0';
    for (size_t i = 0; i < f->digits; i++) d[1 + il + i] = i < fl ? fp[i] : '0';
    if (fl > f->digits && fp[f->digits] >= '5')
        for (size_t i = nd; ; i--) { if (d[i] == '9') { d[i] = '0'; continue; } d[i]++; break; }
    char *s = d[0] == '0' ? d + 1 : d;  // a carry may have added a digit
    size_t ilen = (size_t)(d + 1 + il - s);
    while (ilen > 1 && *s == '0') s++, ilen--;  // no leading zeros
    int zero = 1;
    for (size_t i = 0; i < ilen + f->digits; i++) zero &= s[i] == '0';
    if (zero) *negative = 0;  // Windows prints "-0" as "0"
    if (!(ilen == 1 && *s == '0' && !f->lead && f->digits)) {
        // group sizes from the right: the grouping's digits; a final 0 means "no more", else the last repeats
        int sizes[10], ns = 0, repeat = 1;
        char gs[16];
        snprintf(gs, sizeof gs, "%u", f->grouping);
        for (char *q = gs; *q; q++) sizes[ns++] = *q - '0';
        if (ns > 1 && sizes[ns - 1] == 0) ns--, repeat = 0;
        char *mark = calloc(ilen + 1, 1);
        size_t pos = ilen;
        for (int k = 0; ns && sizes[0]; k++) {
            if (k >= ns && !repeat) break;
            int sz = sizes[k < ns ? k : ns - 1];
            if (sz <= 0 || (size_t)sz >= pos) break;
            pos -= (size_t)sz;
            mark[pos] = 1;
        }
        for (size_t i = 0; i < ilen; i++) {
            if (mark[i]) sb_put(b, f->thou, strlen(f->thou));
            sb_put(b, s + i, 1);
        }
        free(mark);
    }
    if (f->digits) sb_put(b, f->dec, strlen(f->dec)), sb_put(b, s + ilen, f->digits);
    free(d);
    return 1;
}
static void num_fmt(uint64_t p, NumFmt *f, int currency) {
    f->digits = rd32(p), f->lead = rd32(p + 4), f->grouping = rd32(p + 8), f->neg = rd32(p + 32);
    utf16_to_utf8(rd64(p + 16), f->dec, sizeof f->dec), utf16_to_utf8(rd64(p + 24), f->thou, sizeof f->thou);
    if (currency) f->pos = rd32(p + 36), utf16_to_utf8(rd64(p + 40), f->sym, sizeof f->sym);
}
static int num_args(CPU *c, uint64_t sp, const char *fn, char *value, size_t n) {  // -> locale kind, 0 on error set
    char name[160];
    int k = name_kind(ARG(0), name, sizeof name);
    if (!k) unsupported_locale(fn, name);
    if (!ARG(2) || (int32_t)ARG(5) < 0 || ((int32_t)ARG(5) && !ARG(4))) return set_last_error(c, ERROR_INVALID_PARAMETER), 0;
    if ((uint32_t)ARG(1) & ~0x80000000u) return set_last_error(c, ERROR_INVALID_FLAGS), 0;  // only LOCALE_NOUSEROVERRIDE
    utf16_to_utf8(ARG(2), value, n);
    return k;
}
HOST(kernel32, GetNumberFormatEx) {
    char v[256];
    int k = num_args(c, sp, "GetNumberFormatEx", v, sizeof v);
    if (!k) return ret_i32(c, 0);
    // en-US and invariant: 2 digits, leading zero, "3;0", ".", ",", "-1.1"
    NumFmt f = {2, 1, 3, 1, 0, ".", ",", ""};
    if (ARG(3)) {
        num_fmt(ARG(3), &f, 0);
        if (f.digits > 9 || f.neg > 4 || f.grouping > 999) return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
    }
    SBuf b = {0}, r = {0};
    int neg;
    sb_put(&b, "", 0), sb_put(&r, "", 0);
    if (!num_body(&b, v, &f, &neg)) return free(b.p), free(r.p), set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
    static const char *NEG[] = {"(#)", "-#", "- #", "#-", "# -"};
    const char *pat = neg ? NEG[f.neg] : "#";
    for (const char *q = pat; *q; q++) *q == '#' ? sb_put(&r, b.p, b.n) : sb_put(&r, q, 1);
    uint32_t n = put_w(c, r.p, ARG(4), (int32_t)ARG(5));
    free(b.p), free(r.p);
    ret_i32(c, n);
}
HOST(kernel32, GetCurrencyFormatEx) {
    char v[256];
    int k = num_args(c, sp, "GetCurrencyFormatEx", v, sizeof v);
    if (!k) return ret_i32(c, 0);
    if (!ARG(3)) {  // the locale's own currency format: Windows' en-US negative order isn't known here
        fprintf(stderr, "unimplemented import kernel32.dll!GetCurrencyFormatEx without a CURRENCYFMTW\n");
        exit(9);
    }
    NumFmt f;
    num_fmt(ARG(3), &f, 1);
    if (f.digits > 9 || f.neg > 15 || f.pos > 3 || f.grouping > 999) return set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
    SBuf b = {0}, r = {0};
    int neg;
    sb_put(&b, "", 0), sb_put(&r, "", 0);
    if (!num_body(&b, v, &f, &neg)) return free(b.p), free(r.p), set_last_error(c, ERROR_INVALID_PARAMETER), ret_i32(c, 0);
    static const char *POS[] = {"$#", "#$", "$ #", "# $"};
    static const char *NEG[] = {"($#)", "-$#", "$-#", "$#-", "(#$)", "-#$", "#-$", "#$-",
                                "-# $", "-$ #", "# $-", "$ #-", "$ -#", "#- $", "($ #)", "(# $)"};
    const char *pat = neg ? NEG[f.neg] : POS[f.pos];
    for (const char *q = pat; *q; q++)
        *q == '#' ? sb_put(&r, b.p, b.n) : *q == '$' ? sb_put(&r, f.sym, strlen(f.sym)) : sb_put(&r, q, 1);
    uint32_t n = put_w(c, r.p, ARG(4), (int32_t)ARG(5));
    free(b.p), free(r.p);
    ret_i32(c, n);
}
