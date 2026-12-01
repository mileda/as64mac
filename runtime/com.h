// Guest-visible COM objects implemented on the host (DXGI, D3D11), x64 (adapted from ~/mow4mac/runtime/com.h).
// An object is a host block (identity mapping: also the guest's) { vtable @0, refcount @8 (u32), kind-specific fields
// from @16 }; its vtable is an array of 8-byte thunks "<Iface>::<Method>" in the object's dll, so the guest calls them
// like any import (`this` is argument 0, in rcx). A method with no host implementation stops the program naming
// itself when called (rt.c), e.g. "dxgi.dll!IDXGIOutput::GetGammaControl".
//
//   COM_METHOD(dxgi, IDXGIFactory, EnumAdapters) { ... ARG(0) is this ... }
#pragma once
#include "hle.h"
#include "host.h"

#define COM_METHOD(dll, iface, method) HOST_NAMED(dll, iface##_##method, #iface "::" #method)
enum { COM_REF = 8, COM_FIELDS = 16 };  // refcount offset; the first kind-specific field

// The vtable for `iface` with the given method names (IUnknown's three first), built once per call site.
uint64_t com_vtable(const char *dll, const char *iface, const char *const *methods, int n);
// A new zeroed object of `size` bytes (>= COM_FIELDS) with refcount 1.
uint64_t com_new(uint64_t vtable, uint32_t size);
// IUnknown on any of these objects: QueryInterface answers with the object itself for IUnknown, its own interface
// and that interface's bases (plus any extra ones registered with com_also), E_NOINTERFACE for other known ones.
uint32_t com_addref(uint64_t obj);
uint32_t com_release(uint64_t obj);  // objects are never freed (their count just reaches 0)

enum { S_OK = 0, S_FALSE = 1, E_NOINTERFACE = 0x80004002u, E_POINTER = 0x80004003u, E_FAIL = 0x80004005u,
       E_INVALIDARG = 0x80070057u, E_OUTOFMEMORY = 0x8007000Eu, DXGI_ERROR_NOT_FOUND = 0x887A0002u,
       DXGI_ERROR_INVALID_CALL = 0x887A0001u, DXGI_ERROR_MORE_DATA = 0x887A0003u,
       DXGI_ERROR_UNSUPPORTED = 0x887A0004u };
