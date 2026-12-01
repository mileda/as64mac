// Guest-visible COM objects implemented on the host (DXGI, D3D11). An object is a guest heap block
// { vtable, refcount, kind-specific fields }; its vtable is a guest array of thunks "<Iface>::<Method>" in the
// object's dll, so the guest calls them like any import (stdcall, `this` first). A method with no host
// implementation exits naming itself when called (rt.c), e.g. "dxgi.dll!IDXGIOutput::GetGammaControl".
//
//   COM_METHOD(dxgi, IDXGIFactory, EnumAdapters, 12) { ... ARG(0) is this ... }
#pragma once
#include "heap.h"
#include "host.h"

#define COM_METHOD(dll, iface, method, argbytes) HOST(dll, iface##_##method, #iface "::" #method, argbytes)

// The guest vtable for `iface` with the given method names (IUnknown's three first), built once.
uint32_t com_vtable(const char *dll, const char *iface, const char *const *methods, int n);
// A new object of `size` bytes (>= 8) with refcount 1.
uint32_t com_new(uint32_t vtable, uint32_t size);
// IUnknown on any of these objects: QueryInterface answers with the object itself for IUnknown, its own interface
// and that interface's bases, and E_NOINTERFACE for other known interfaces (com.c).
uint32_t com_addref(uint32_t obj);
uint32_t com_release(uint32_t obj);  // objects are never freed (their count just reaches 0)

enum { S_OK = 0, E_NOINTERFACE = 0x80004002u, E_POINTER = 0x80004003u, E_FAIL = 0x80004005u,
       E_INVALIDARG = 0x80070057u, E_OUTOFMEMORY = 0x8007000Eu, DXGI_ERROR_NOT_FOUND = 0x887A0002u,
       DXGI_ERROR_INVALID_CALL = 0x887A0001u, DXGI_ERROR_MORE_DATA = 0x887A0003u };
