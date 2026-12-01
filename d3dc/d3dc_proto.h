// The D3DCompile helper's pipe protocol, shared by the helper (d3dc/d3dc_main.c, a 32-bit guest: mow4mac's recompiled
// d3dcompiler_47.dll) and as64mac (runtime/d3dcompiler.c). The helper reads fd 3 and writes fd 4 (its stdout goes to
// stderr: the copied runtime prints there). Little-endian u32s; a "string" is u32 present (0 = NULL) and, if present,
// u32 length + bytes (no NUL); a "blob" the same.
//   helper -> parent  READY                                      once, after DllMain
//   parent -> helper  COMPILE src-blob name entry target u32-ndefines (name def)*n u32-flags1 u32-flags2 u32-has-include
//   helper -> parent  INCLUDE u32-type name                      0..n times, while compiling (ID3DInclude::Open)
//   parent -> helper  u32-hresult data-blob                      the answer to each INCLUDE
//   helper -> parent  DONE u32-hresult code-blob errors-blob     the compile's result (blobs absent = NULL ID3DBlob)
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { D3DC_READY = 0x59444552, D3DC_COMPILE = 0x504d4f43, D3DC_INCLUDE = 0x4c434e49, D3DC_DONE = 0x454e4f44 };

static inline int d3dc_io(int fd, void *p, size_t n, int out) {  // all of it, or 0
    uint8_t *b = (uint8_t *)p;
    while (n) {
        ssize_t k = out ? write(fd, b, n) : read(fd, b, n);
        if (k <= 0) return 0;
        b += k, n -= (size_t)k;
    }
    return 1;
}
static inline int d3dc_put32(int fd, uint32_t v) { return d3dc_io(fd, &v, 4, 1); }
static inline int d3dc_get32(int fd, uint32_t *v) { return d3dc_io(fd, v, 4, 0); }
static inline int d3dc_put_blob(int fd, const void *p, uint32_t n, int present) {
    return d3dc_put32(fd, (uint32_t)present) && (!present || (d3dc_put32(fd, n) && d3dc_io(fd, (void *)p, n, 1)));
}
// *p malloc'd (n + 1 bytes, NUL-terminated for strings) or NULL when absent
static inline int d3dc_get_blob(int fd, char **p, uint32_t *n) {
    uint32_t present, len = 0;
    *p = NULL;
    if (!d3dc_get32(fd, &present)) return 0;
    if (!present) return n ? (*n = 0, 1) : 1;
    if (!d3dc_get32(fd, &len) || len > (1u << 30) || !(*p = (char *)malloc((size_t)len + 1))) return 0;
    if (!d3dc_io(fd, *p, len, 0)) return free(*p), *p = NULL, 0;
    (*p)[len] = 0;
    if (n) *n = len;
    return 1;
}
