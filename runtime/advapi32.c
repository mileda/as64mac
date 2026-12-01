// ADVAPI32 (x64): AS64's 10 imports.
//  - Registry, read only (RegOpenKeyExA/W, RegEnumKeyExA/W, RegQueryValueExA/W, RegQueryInfoKeyW, RegCloseKey). The only reader is Xerces'
//    Win32TransService (InitXerces): HKCR\MIME\Database\Charset, each charset's Codepage and InternetEncoding, or
//    AliasForCharset. The keys here are Windows' own entries for the code pages this runtime has
//    (kernel32_proc.c IsValidCodePage: 1252, 437, 65001, 20127, 28591); Xerces drops the others anyway.
//    shortcut: only a few of Windows' aliases of these charsets, and no 437 charset (ibm437/cp437); Xerces itself
//    knows UTF-8, US-ASCII, ISO-8859-1 and windows-1252 without the registry, so only other spellings of them need it.
//    shortcut: any other key is missing (ERROR_FILE_NOT_FOUND, logged once per key); give it its Windows contents
//    when a reader turns up.
//  - The process token for ControlPipe.cpp's "only this user may open the pipe" (OpenProcessToken,
//    GetTokenInformation(TokenUser), ConvertSidToStringSidW, ConvertStringSecurityDescriptorToSecurityDescriptorW) and
//    mimalloc's large-page privilege (LookupPrivilegeValueA, AdjustTokenPrivileges: not held, as for a normal user).
// Self-test: runtime/advapi32_test.c.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "hle.h"
#include "host.h"
#include "kernel32_obj.h"

enum { ERROR_SUCCESS = 0, ERROR_FILE_NOT_FOUND = 2, ERROR_INVALID_HANDLE = 6, ERROR_INSUFFICIENT_BUFFER = 122,
       ERROR_MORE_DATA = 234, ERROR_NO_MORE_ITEMS = 259, ERROR_NOT_ALL_ASSIGNED = 1300, ERROR_NO_SUCH_PRIVILEGE = 1313 };
enum { REG_SZ = 1, REG_DWORD = 4 };
#define HKEY_CLASSES_ROOT 0xFFFFFFFF80000000ull

// ---- registry ----
typedef struct { const char *key; const char *name; int type; uint32_t dw; const char *sz; } RegValue;
#define CS "HKCR\\MIME\\Database\\Charset\\"
static const RegValue REG[] = {  // Windows 10's values for these charsets
    {CS "utf-8", "Codepage", REG_DWORD, 65001},     {CS "utf-8", "InternetEncoding", REG_DWORD, 65001},
    {CS "us-ascii", "Codepage", REG_DWORD, 1252},   {CS "us-ascii", "InternetEncoding", REG_DWORD, 20127},
    {CS "iso-8859-1", "Codepage", REG_DWORD, 1252}, {CS "iso-8859-1", "InternetEncoding", REG_DWORD, 28591},
    {CS "Windows-1252", "Codepage", REG_DWORD, 1252}, {CS "Windows-1252", "InternetEncoding", REG_DWORD, 1252},
    {CS "ascii", "AliasForCharset", REG_SZ, 0, "us-ascii"},
    {CS "latin1", "AliasForCharset", REG_SZ, 0, "iso-8859-1"},
    {CS "unicode-1-1-utf-8", "AliasForCharset", REG_SZ, 0, "utf-8"},
};
enum { NREG = sizeof REG / sizeof REG[0] };
typedef struct { char path[512]; } Key;  // an open key: malloc'd, the handle is its address

static int key_path(uint64_t h, char *out, size_t n) {  // 0 for a handle that isn't a key
    if (h == HKEY_CLASSES_ROOT) return snprintf(out, n, "HKCR"), 1;
    if (h == HKEY_CLASSES_ROOT + 1) return snprintf(out, n, "HKCU"), 1;  // ICU's wintz.cpp: HKLM's time zones
    if (h == HKEY_CLASSES_ROOT + 2) return snprintf(out, n, "HKLM"), 1;
    if (h < 0x10000 || (h >> 32) == 0xFFFFFFFF) return 0;  // another predefined key (HKLM, HKCU, ...)
    snprintf(out, n, "%s", ((Key *)(uintptr_t)h)->path);
    return 1;
}
static int key_exists(const char *p) {  // a key with values, or above one
    size_t n = strlen(p);
    for (int i = 0; i < NREG; i++)
        if (!strcasecmp(REG[i].key, p) || (!strncasecmp(REG[i].key, p, n) && REG[i].key[n] == '\\')) return 1;
    return !strcasecmp(p, "HKCR") || !strcasecmp(p, "HKCU") || !strcasecmp(p, "HKLM");
}
HOST(advapi32, RegOpenKeyExA) {  // (key, subkey, options, access, &result)
    char p[512];
    if (ARG(4)) wr64(ARG(4), 0);
    if (!key_path(ARG(0), p, sizeof p)) {
        fprintf(stderr, "unimplemented import advapi32.dll!RegOpenKeyExA(root key %#llx)\n", (unsigned long long)ARG(0));
        exit(9);
    }
    if (ARG(1) && *ARG_STR(1)) snprintf(p + strlen(p), sizeof p - strlen(p), "\\%s", ARG_STR(1));
    if (!key_exists(p)) {
        char once[600];
        snprintf(once, sizeof once, "reg %s", p);
        if (rt_once(once)) fprintf(stderr, "[as64mac] RegOpenKeyExA(%s): not in this registry (logged once per key)\n", p);
        return ret_i32(c, ERROR_FILE_NOT_FOUND);
    }
    Key *k = malloc(sizeof *k);
    snprintf(k->path, sizeof k->path, "%s", p);
    wr64(ARG(4), (uint64_t)(uintptr_t)k);
    ret_i32(c, ERROR_SUCCESS);
}
// RegEnumKeyExA(key, index, name, &name size, reserved, class, &class size, &time): the index-th subkey, in table order
HOST(advapi32, RegEnumKeyExA) {
    char p[512];
    if (!key_path(ARG(0), p, sizeof p)) return ret_i32(c, ERROR_INVALID_HANDLE);
    if (ARG(5) || ARG(7)) {
        fprintf(stderr, "unimplemented import advapi32.dll!RegEnumKeyExA(class or time asked)\n");
        exit(9);
    }
    size_t n = strlen(p);
    uint32_t want = (uint32_t)ARG(1), seen = 0;
    char last[256] = "";
    for (int i = 0; i < NREG; i++) {
        if (strncasecmp(REG[i].key, p, n) || REG[i].key[n] != '\\') continue;
        char child[256];
        const char *s = REG[i].key + n + 1, *e = strchr(s, '\\');
        snprintf(child, sizeof child, "%.*s", (int)(e ? e - s : (long)strlen(s)), s);
        if (!strcasecmp(child, last)) continue;  // the table lists a key's values together
        strcpy(last, child);
        if (seen++ != want) continue;
        uint32_t cap = rd32(ARG(3)), len = (uint32_t)strlen(child);
        if (len + 1 > cap) return ret_i32(c, ERROR_MORE_DATA);
        memcpy(ARG_PTR(2), child, len + 1);
        wr32(ARG(3), len);
        return ret_i32(c, ERROR_SUCCESS);
    }
    ret_i32(c, ERROR_NO_MORE_ITEMS);
}
// RegQueryValueExA(key, name, reserved, &type, data, &size): NULL data asks for the size
HOST(advapi32, RegQueryValueExA) {
    char p[512];
    if (!key_path(ARG(0), p, sizeof p)) return ret_i32(c, ERROR_INVALID_HANDLE);
    const char *name = ARG(1) ? ARG_STR(1) : "";
    for (int i = 0; i < NREG; i++) {
        if (strcasecmp(REG[i].key, p) || strcasecmp(REG[i].name, name)) continue;
        uint32_t size = REG[i].type == REG_DWORD ? 4 : (uint32_t)strlen(REG[i].sz) + 1;
        if (ARG(3)) wr32(ARG(3), (uint32_t)REG[i].type);
        uint32_t cap = ARG(5) ? rd32(ARG(5)) : 0;
        if (ARG(5)) wr32(ARG(5), size);
        if (!ARG(4)) return ret_i32(c, ERROR_SUCCESS);
        if (cap < size) return ret_i32(c, ERROR_MORE_DATA);
        if (REG[i].type == REG_DWORD) wr32(ARG(4), REG[i].dw);
        else memcpy(ARG_PTR(4), REG[i].sz, size);
        return ret_i32(c, ERROR_SUCCESS);
    }
    ret_i32(c, ERROR_FILE_NOT_FOUND);
}
HOST(advapi32, RegCloseKey) {
    uint64_t h = ARG(0);
    if (h >= 0x10000 && (h >> 32) != 0xFFFFFFFF) free((void *)(uintptr_t)h);
    ret_i32(c, ERROR_SUCCESS);
}

// The W forms (icuuc77: wintz.cpp's fallback walk over HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Time
// Zones, taken only when GetDynamicTimeZoneInformation gives no key name; ours gives one): the same table, names in
// UTF-16.
HOST(advapi32, RegOpenKeyExW) {
    char p[512], sub[512] = "";
    if (ARG(4)) wr64(ARG(4), 0);
    if (!key_path(ARG(0), p, sizeof p)) {
        fprintf(stderr, "unimplemented import advapi32.dll!RegOpenKeyExW(root key %#llx)\n", (unsigned long long)ARG(0));
        exit(9);
    }
    if (ARG(1)) utf16_to_utf8(ARG(1), sub, sizeof sub);
    if (*sub) snprintf(p + strlen(p), sizeof p - strlen(p), "\\%s", sub);
    if (!key_exists(p)) {
        char once[600];
        snprintf(once, sizeof once, "reg %s", p);
        if (rt_once(once)) fprintf(stderr, "[as64mac] RegOpenKeyExW(%s): not in this registry (logged once per key)\n", p);
        return ret_i32(c, ERROR_FILE_NOT_FOUND);
    }
    Key *k = malloc(sizeof *k);
    snprintf(k->path, sizeof k->path, "%s", p);
    wr64(ARG(4), (uint64_t)(uintptr_t)k);
    ret_i32(c, ERROR_SUCCESS);
}
static int subkey(const char *p, uint32_t index, char *child, size_t n) {  // the index-th subkey of p, table order
    size_t len = strlen(p);
    uint32_t seen = 0;
    char last[256] = "";
    for (int i = 0; i < NREG; i++) {
        if (strncasecmp(REG[i].key, p, len) || REG[i].key[len] != '\\') continue;
        const char *s = REG[i].key + len + 1, *e = strchr(s, '\\');
        snprintf(child, n, "%.*s", (int)(e ? e - s : (long)strlen(s)), s);
        if (!strcasecmp(child, last)) continue;
        snprintf(last, sizeof last, "%s", child);
        if (seen++ == index) return 1;
    }
    return 0;
}
// RegEnumKeyExW(key, index, name, &name size in wchars, reserved, class, &class size, &time)
HOST(advapi32, RegEnumKeyExW) {
    char p[512], child[256];
    if (!key_path(ARG(0), p, sizeof p)) return ret_i32(c, ERROR_INVALID_HANDLE);
    if (ARG(5) || ARG(7)) {
        fprintf(stderr, "unimplemented import advapi32.dll!RegEnumKeyExW(class or time asked)\n");
        exit(9);
    }
    if (!subkey(p, (uint32_t)ARG(1), child, sizeof child)) return ret_i32(c, ERROR_NO_MORE_ITEMS);
    uint32_t cap = rd32(ARG(3)), len = (uint32_t)strlen(child);  // the table's names are ASCII
    if (len + 1 > cap) return ret_i32(c, ERROR_MORE_DATA);
    utf8_to_utf16(child, ARG(2), cap);
    wr32(ARG(3), len);
    ret_i32(c, ERROR_SUCCESS);
}
// RegQueryInfoKeyW(key, class, &class size, reserved, &subkeys, &longest subkey, &longest class, &values,
// &longest value name, &longest value data, &security size, &last write time)
HOST(advapi32, RegQueryInfoKeyW) {
    char p[512], child[256];
    if (!key_path(ARG(0), p, sizeof p)) return ret_i32(c, ERROR_INVALID_HANDLE);
    uint32_t subs = 0, sublen = 0, vals = 0, namelen = 0, datalen = 0;
    while (subkey(p, subs, child, sizeof child)) { if (strlen(child) > sublen) sublen = (uint32_t)strlen(child); subs++; }
    for (int i = 0; i < NREG; i++) {
        if (strcasecmp(REG[i].key, p)) continue;
        uint32_t size = REG[i].type == REG_DWORD ? 4 : 2 * ((uint32_t)strlen(REG[i].sz) + 1);
        vals++;
        if (strlen(REG[i].name) > namelen) namelen = (uint32_t)strlen(REG[i].name);
        if (size > datalen) datalen = size;
    }
    if (ARG(1) && ARG(2)) { if (rd32(ARG(2))) wr16(ARG(1), 0); wr32(ARG(2), 0); }
    uint64_t outs[] = {ARG(4), ARG(5), ARG(6), ARG(7), ARG(8), ARG(9), ARG(10)};
    uint32_t vs[] = {subs, sublen, 0, vals, namelen, datalen, 0};
    for (int i = 0; i < 7; i++) if (outs[i]) wr32(outs[i], vs[i]);
    if (ARG(11)) wr64(ARG(11), 0);
    ret_i32(c, ERROR_SUCCESS);
}
// RegQueryValueExW(key, name, reserved, &type, data, &size in bytes): REG_SZ data in UTF-16
HOST(advapi32, RegQueryValueExW) {
    char p[512], name[256] = "";
    if (!key_path(ARG(0), p, sizeof p)) return ret_i32(c, ERROR_INVALID_HANDLE);
    if (ARG(1)) utf16_to_utf8(ARG(1), name, sizeof name);
    for (int i = 0; i < NREG; i++) {
        if (strcasecmp(REG[i].key, p) || strcasecmp(REG[i].name, name)) continue;
        uint32_t size = REG[i].type == REG_DWORD ? 4 : 2 * ((uint32_t)strlen(REG[i].sz) + 1);
        if (ARG(3)) wr32(ARG(3), (uint32_t)REG[i].type);
        uint32_t cap = ARG(5) ? rd32(ARG(5)) : 0;
        if (ARG(5)) wr32(ARG(5), size);
        if (!ARG(4)) return ret_i32(c, ERROR_SUCCESS);
        if (cap < size) return ret_i32(c, ERROR_MORE_DATA);
        if (REG[i].type == REG_DWORD) wr32(ARG(4), REG[i].dw);
        else utf8_to_utf16(REG[i].sz, ARG(4), size / 2);
        return ret_i32(c, ERROR_SUCCESS);
    }
    ret_i32(c, ERROR_FILE_NOT_FOUND);
}

// RegGetValueW(key, subkey, value, flags, &type, data, &size in bytes) (AS64 1.1.0 Diagnostics: the AppCompatFlags
// layer of as64.exe, absent on a plain Windows install). The flags' RRF_RT_* type filter (low 16 bits) is checked;
// REG_SZ comes NUL-terminated as RegQueryValueExW gives it.
HOST(advapi32, RegGetValueW) {
    char p[512], sub[512] = "", name[256] = "";
    if (!key_path(ARG(0), p, sizeof p)) return ret_i32(c, ERROR_INVALID_HANDLE);
    if (ARG(1)) utf16_to_utf8(ARG(1), sub, sizeof sub);
    if (*sub) snprintf(p + strlen(p), sizeof p - strlen(p), "\\%s", sub);
    if (ARG(2)) utf16_to_utf8(ARG(2), name, sizeof name);
    uint64_t size_p = ARG(6), type_p = ARG(4), data = ARG(5);
    for (int i = 0; i < NREG; i++) {
        if (strcasecmp(REG[i].key, p) || strcasecmp(REG[i].name, name)) continue;
        uint32_t allowed = (uint32_t)ARG(3) & 0xffff;  // RRF_RT_REG_SZ 2, RRF_RT_REG_DWORD 0x10, RRF_RT_ANY 0xffff
        if (allowed && !(allowed & (1u << REG[i].type))) return ret_i32(c, 1630);  // ERROR_UNSUPPORTED_TYPE
        uint32_t size = REG[i].type == REG_DWORD ? 4 : 2 * ((uint32_t)strlen(REG[i].sz) + 1);
        if (type_p) wr32(type_p, (uint32_t)REG[i].type);
        uint32_t cap = size_p ? rd32(size_p) : 0;
        if (size_p) wr32(size_p, size);
        if (!data) return ret_i32(c, ERROR_SUCCESS);
        if (cap < size) return ret_i32(c, ERROR_MORE_DATA);
        if (REG[i].type == REG_DWORD) wr32(data, REG[i].dw);
        else utf8_to_utf16(REG[i].sz, data, size / 2);
        return ret_i32(c, ERROR_SUCCESS);
    }
    char once[800];
    snprintf(once, sizeof once, "regget %s\\%s", p, name);
    if (rt_once(once)) fprintf(stderr, "[as64mac] RegGetValueW(%s, %s): not in this registry (logged once)\n", p, name);
    ret_i32(c, ERROR_FILE_NOT_FOUND);
}

// ---- the process token ----
// The user's SID: S-1-5-21-0-0-0-<uid>. shortcut: Windows' machine part (three random numbers) is 0-0-0 and the RID
// is the Unix uid; only this process ever sees it (AS64 turns it into its pipe's security descriptor).
static const uint8_t SID_HDR[8] = {1, 5, 0, 0, 0, 0, 0, 5};  // revision 1, 5 subauthorities, authority NT (5)
static void user_sid(uint8_t sid[28]) {
    uint32_t sub[5] = {21, 0, 0, 0, (uint32_t)getuid()};
    memcpy(sid, SID_HDR, 8), memcpy(sid + 8, sub, 20);
}
HOST(advapi32, OpenProcessToken) {  // (process, access, &token): this process only
    Obj *o;
    uint64_t h = ARG(0) == H_CURRENT_PROCESS ? obj_new(OBJ_TOKEN, &o) : 0;
    if (ARG(0) != H_CURRENT_PROCESS) {
        fprintf(stderr, "unimplemented import advapi32.dll!OpenProcessToken(process %#llx)\n", (unsigned long long)ARG(0));
        exit(9);
    }
    if (ARG(2)) wr64(ARG(2), h);
    ret_i32(c, h != 0);
}
// GetTokenInformation(token, class, buf, size, &needed): TokenUser (1) = TOKEN_USER {PSID Sid @0, DWORD Attributes @8},
// the SID after it (44 bytes in all)
HOST(advapi32, GetTokenInformation) {
    if (!obj_exists(ARG(0), OBJ_TOKEN)) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    if (ARG(1) != 1) {
        fprintf(stderr, "unimplemented import advapi32.dll!GetTokenInformation(class %llu)\n", (unsigned long long)ARG(1));
        exit(9);
    }
    uint32_t need = 16 + 28;
    if (ARG(4)) wr32(ARG(4), need);
    if (!ARG(2) || (uint32_t)ARG(3) < need) return set_last_error(c, ERROR_INSUFFICIENT_BUFFER), ret_i32(c, 0);
    uint8_t sid[28];
    user_sid(sid);
    wr64(ARG(2), ARG(2) + 16), wr32(ARG(2) + 8, 0), wr32(ARG(2) + 12, 0);
    memcpy((uint8_t *)ARG_PTR(2) + 16, sid, 28);
    ret_i32(c, 1);
}
HOST(advapi32, ConvertSidToStringSidW) {  // (sid, &string): LocalFree'd
    const uint8_t *s = ARG_PTR(0);
    if (!s || s[0] != 1 || s[1] > 15) return set_last_error(c, 1337 /* ERROR_INVALID_SID */), ret_i32(c, 0);
    char t[256];
    uint64_t auth = 0;
    for (int i = 2; i < 8; i++) auth = auth << 8 | s[i];
    int n = snprintf(t, sizeof t, "S-1-%llu", (unsigned long long)auth);
    for (int i = 0; i < s[1]; i++) n += snprintf(t + n, sizeof t - (size_t)n, "-%u", rd32((uint64_t)(uintptr_t)s + 8 + 4 * (uint64_t)i));
    wr64(ARG(1), (uint64_t)(uintptr_t)wstrdup_utf8(t));  // malloc: LocalFree is free
    ret_i32(c, 1);
}
// ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, revision, &descriptor, &size). shortcut: the descriptor
// is the SDDL text behind a marker ("SDDL", then UTF-16), not Windows' binary self-relative SECURITY_DESCRIPTOR;
// AS64 only hands it to CreateNamedPipeW (SECURITY_ATTRIBUTES), which reads it back from here. Upgrade if a caller
// reads its fields.
HOST(advapi32, ConvertStringSecurityDescriptorToSecurityDescriptorW) {
    const uint16_t *w = ARG_PTR(0);
    if (!w || ARG(1) != 1) return set_last_error(c, 87 /* ERROR_INVALID_PARAMETER */), ret_i32(c, 0);
    size_t n = 0;
    while (w[n]) n++;
    uint8_t *d = malloc(4 + 2 * (n + 1));
    memcpy(d, "SDDL", 4), memcpy(d + 4, w, 2 * (n + 1));
    wr64(ARG(2), (uint64_t)(uintptr_t)d);
    if (ARG(3)) wr32(ARG(3), (uint32_t)(4 + 2 * (n + 1)));
    ret_i32(c, 1);
}
// mimalloc (prim.c, large OS pages) asks for SeLockMemoryPrivilege: a normal Windows user doesn't hold it, so
// AdjustTokenPrivileges succeeds with ERROR_NOT_ALL_ASSIGNED and mimalloc goes on without large pages.
HOST(advapi32, LookupPrivilegeValueA) {  // (system, name, LUID *)
    if (!ARG(1) || strcasecmp(ARG_STR(1), "SeLockMemoryPrivilege")) {
        fprintf(stderr, "unimplemented import advapi32.dll!LookupPrivilegeValueA(%s)\n", ARG(1) ? ARG_STR(1) : "NULL");
        exit(9);
    }
    wr32(ARG(2), 4), wr32(ARG(2) + 4, 0);  // Windows' LUID of SE_LOCK_MEMORY_PRIVILEGE
    ret_i32(c, 1);
}
HOST(advapi32, AdjustTokenPrivileges) {  // (token, disable all, new state, size, previous, &size)
    if (!obj_exists(ARG(0), OBJ_TOKEN)) return set_last_error(c, ERROR_INVALID_HANDLE), ret_i32(c, 0);
    set_last_error(c, ERROR_NOT_ALL_ASSIGNED);
    ret_i32(c, 1);
}

// BCryptGenRandom(hAlgorithm, buffer, size, flags): mimalloc's heap randomisation seed (mi_random_init_ex, through
// LoadLibrary + GetProcAddress) calls it with (NULL, buf, 32, BCRYPT_USE_SYSTEM_PREFERRED_RNG). No algorithm handle
// can exist (BCryptOpenAlgorithmProvider isn't provided), so only the system RNG form succeeds, as on Windows.
HOST(bcrypt, BCryptGenRandom) {
    uint64_t alg = ARG(0), buf = ARG(1);
    uint32_t n = (uint32_t)ARG(2), flags = (uint32_t)ARG(3);
    if (flags & ~3u || (n && !buf)) return ret_i32(c, 0xC000000Du);  // STATUS_INVALID_PARAMETER
    if (!(flags & 2) || alg) return ret_i32(c, flags & 2 ? 0xC000000Du : 0xC0000008u);  // STATUS_INVALID_HANDLE
    arc4random_buf((void *)(uintptr_t)buf, n);  // flag 1 (entropy in buffer) is ignored on Windows 8+ too
    ret_i32(c, 0);
}
