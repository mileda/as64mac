// ole32: the COM entry points AS64 imports (CoTaskMemFree is in shell32.c).
//   - CoCreateInstance: in-proc classes we implement: the WIC imaging factory (wic.c); anything else is not registered.
//   - CoCreateGuid: a random (version 4) GUID, as Windows' UuidCreate makes them.
//   - CreateStreamOnHGlobal(NULL, ...): a memory stream (wic.c), for DirectXTex's SaveToWICMemory.
//   - PropVariantClear: the PROPVARIANTs WIC metadata hands out are scalars here; nothing to free.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "com.h"

uint32_t wic_create(uint64_t clsid, uint64_t out);
uint64_t wic_hglobal_stream(void);

HOST(ole32, CoCreateInstance) {  // (REFCLSID, outer, context, REFIID, void **)
    if (!ARG(0) || !ARG(4)) return ret_i32(c, E_INVALIDARG);
    wr64(ARG(4), 0);
    if (ARG(1)) return ret_i32(c, 0x80040110u);  // CLASS_E_NOAGGREGATION
    uint32_t hr = wic_create(ARG(0), ARG(4));
    if (hr == 0x80040154u)
        fprintf(stderr, "[ole32] CoCreateInstance({%08x-%04x-%04x-...}): class not registered here\n", rd32(ARG(0)), rd16(ARG(0) + 4), rd16(ARG(0) + 6));
    ret_i32(c, hr);
}
HOST(ole32, CoCreateGuid) {  // (GUID *)
    if (!ARG(0)) return ret_i32(c, E_INVALIDARG);
    uint8_t g[16];
    arc4random_buf(g, 16);
    g[7] = (uint8_t)((g[7] & 0x0f) | 0x40);  // Data3's top nibble: version 4 (Data3 is little-endian: byte 7)
    g[8] = (uint8_t)((g[8] & 0x3f) | 0x80);  // variant 10
    memcpy((void *)(uintptr_t)ARG(0), g, 16);
    ret_i32(c, S_OK);
}
HOST(ole32, PropVariantClear) {  // (PROPVARIANT *): 24 bytes, vt @0
    if (!ARG(0)) return ret_i32(c, S_OK);
    uint16_t vt = rd16(ARG(0));
    // the scalar types (empty, null, integers, floats, currency, date, error, bool, FILETIME) own nothing
    static const uint64_t SCALAR = 0xffull << 16 | 1u << 0 | 1u << 1 | 1u << 2 | 1u << 3 | 1u << 4 | 1u << 5 | 1u << 6 | 1u << 7 | 1u << 10 | 1u << 11 | 1u << 14;
    if (!(vt == 64 || (vt < 64 && SCALAR >> vt & 1)))  // shortcut: none with memory is made here; free them if one ever is
        fprintf(stderr, "[ole32] PropVariantClear(vt %u): its memory not freed\n", vt);
    memset((void *)(uintptr_t)ARG(0), 0, 24);
    ret_i32(c, S_OK);
}
// (HGLOBAL, fDeleteOnRelease, IStream **): a new growing memory stream (wic.c); an existing HGLOBAL is not done.
HOST(ole32, CreateStreamOnHGlobal) {
    if (!ARG(2)) return ret_i32(c, E_INVALIDARG);
    wr64(ARG(2), 0);
    if (ARG(0)) return fprintf(stderr, "[ole32] CreateStreamOnHGlobal over an HGLOBAL: not done\n"), ret_i32(c, 0x80004001u);
    uint64_t s = wic_hglobal_stream();
    if (!s) return ret_i32(c, E_OUTOFMEMORY);
    wr64(ARG(2), s);
    ret_i32(c, S_OK);
}
