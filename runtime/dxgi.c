// DXGI for as64.exe (x64, adapted from ~/mow4mac/runtime/dxgi.c): one adapter (the Mac's GPU, through Metal later) with one output (the main display)
// and its display modes. Swap chains come with the D3D11 device (d3d11.c).
#include <CoreGraphics/CoreGraphics.h>
#include <stdio.h>
#include <string.h>

#include "com.h"

static const char *const FACTORY_M[] = {"QueryInterface", "AddRef", "Release", "SetPrivateData", "SetPrivateDataInterface",
    "GetPrivateData", "GetParent", "EnumAdapters", "MakeWindowAssociation", "GetWindowAssociation", "CreateSwapChain",
    "CreateSoftwareAdapter", "EnumAdapters1", "IsCurrent"};
static const char *const ADAPTER_M[] = {"QueryInterface", "AddRef", "Release", "SetPrivateData", "SetPrivateDataInterface",
    "GetPrivateData", "GetParent", "EnumOutputs", "GetDesc", "CheckInterfaceSupport", "GetDesc1"};
static const char *const OUTPUT_M[] = {"QueryInterface", "AddRef", "Release", "SetPrivateData", "SetPrivateDataInterface",
    "GetPrivateData", "GetParent", "GetDesc", "GetDisplayModeList", "FindClosestMatchingMode", "WaitForVBlank",
    "TakeOwnership", "ReleaseOwnership", "GetGammaControlCapabilities", "SetGammaControl", "GetGammaControl",
    "SetDisplaySurface", "GetDisplaySurfaceData", "GetFrameStatistics"};
#define N(a) ((int)(sizeof a / sizeof *a))
// A deliberate stub logs its first call (hle.c stub_log), so a run log lists the stubs the game reached.
#define STUB(what) do { static int once_; if (!__atomic_exchange_n(&once_, 1, __ATOMIC_RELAXED)) stub_log(what, rd64(sp)); } while (0)

// Objects: factory { vt, ref, adapter @16 }, adapter { vt, ref, factory @16 }, output { vt, ref, adapter @16 }.
enum { LINK = COM_FIELDS };
static uint64_t FACTORY_VT, ADAPTER_VT, OUTPUT_VT;
static uint64_t the_adapter(uint64_t factory) {
    uint64_t a = rd64(factory + LINK);
    if (!a) {
        if (!ADAPTER_VT) ADAPTER_VT = com_vtable("dxgi.dll", "IDXGIAdapter", ADAPTER_M, N(ADAPTER_M));
        a = com_new(ADAPTER_VT, 24);
        wr64(a + LINK, factory);
        wr64(factory + LINK, a);
    }
    return a;
}

static uint32_t create_factory(uint64_t out) {
    if (!out) return E_POINTER;
    if (!FACTORY_VT) FACTORY_VT = com_vtable("dxgi.dll", "IDXGIFactory", FACTORY_M, N(FACTORY_M));
    wr64(out, com_new(FACTORY_VT, 24));
    return S_OK;
}
HOST(dxgi, CreateDXGIFactory) { ret_i32(c, create_factory(ARG(1))); }   // (riid, void **)
HOST(dxgi, CreateDXGIFactory1) { ret_i32(c, create_factory(ARG(1))); }

static uint32_t enum_adapters(CPU *c, uint64_t sp) {  // (this, index, IDXGIAdapter **)
    if (!ARG(2)) return DXGI_ERROR_INVALID_CALL;
    if ((uint32_t)ARG(1) != 0) { wr64(ARG(2), 0); return DXGI_ERROR_NOT_FOUND; }
    uint64_t a = the_adapter(ARG(0));
    com_addref(a);
    wr64(ARG(2), a);
    (void)c;
    return S_OK;
}
COM_METHOD(dxgi, IDXGIFactory, EnumAdapters) { ret_i32(c, enum_adapters(c, sp)); }
COM_METHOD(dxgi, IDXGIFactory, EnumAdapters1) { ret_i32(c, enum_adapters(c, sp)); }
static uint64_t ASSOC_HWND;  // MakeWindowAssociation's window (one per process is all DXGI keeps in practice)
COM_METHOD(dxgi, IDXGIFactory, MakeWindowAssociation) { STUB("IDXGIFactory::MakeWindowAssociation: kept, not applied (no DXGI Alt+Enter here anyway)"); ASSOC_HWND = ARG(1); ret_i32(c, S_OK); }
COM_METHOD(dxgi, IDXGIFactory, GetWindowAssociation) { if (!ARG(1)) return ret_i32(c, DXGI_ERROR_INVALID_CALL); wr64(ARG(1), ASSOC_HWND); ret_i32(c, S_OK); }
COM_METHOD(dxgi, IDXGIFactory, IsCurrent) { ret_i32(c, 1); }
// (Get/SetPrivateData(Interface) of the factory, adapter and output: d3d11.m, shared with the D3D11 objects.)
COM_METHOD(dxgi, IDXGIFactory, GetParent) { if (ARG(2)) wr64(ARG(2), 0); ret_i32(c, E_NOINTERFACE); }  // a factory has none
COM_METHOD(dxgi, IDXGIFactory, CreateSoftwareAdapter) { if (ARG(2)) wr64(ARG(2), 0); ret_i32(c, DXGI_ERROR_UNSUPPORTED); }

const char *d3d11_gpu_name(void);  // d3d11.m: the Metal device's name
// DXGI_ADAPTER_DESC (x64: 304 bytes; the memory sizes are SIZE_T) / DXGI_ADAPTER_DESC1 (312: + Flags @304)
static void adapter_desc(uint64_t d, int v1) {
    memset(P(d), 0, v1 ? 312 : 304);
    utf8_to_utf16(d3d11_gpu_name(), d, 128);
    wr32(d + 256, 0x106B);       // VendorId: Apple
    wr32(d + 260, 0x1001);       // DeviceId
    wr64(d + 272, 0x80000000u);  // DedicatedVideoMemory: 2 GB (unified memory; the game sizes caches from it)
    wr64(d + 288, 0x40000000u);  // SharedSystemMemory
    wr32(d + 296, 0x4d4f5734);   // AdapterLuid
}
COM_METHOD(dxgi, IDXGIAdapter, GetDesc) { adapter_desc(ARG(1), 0); ret_i32(c, S_OK); }
COM_METHOD(dxgi, IDXGIAdapter, GetDesc1) { adapter_desc(ARG(1), 1); ret_i32(c, S_OK); }
COM_METHOD(dxgi, IDXGIAdapter, GetParent) { uint64_t f = rd64(ARG(0) + LINK); com_addref(f); wr64(ARG(2), f); ret_i32(c, S_OK); }
COM_METHOD(dxgi, IDXGIAdapter, CheckInterfaceSupport) {  // (this, guid, LARGE_INTEGER *umd version)
    if (ARG(2)) wr64(ARG(2), 0x000A000000000000ull);
    ret_i32(c, S_OK);
}
// The main display's output: one object (one display), whichever adapter enumerates it; its parent is the first.
static uint64_t OUTPUT;
static uint64_t the_output(uint64_t adapter) {  // referenced
    if (!OUTPUT) {
        if (!OUTPUT_VT) OUTPUT_VT = com_vtable("dxgi.dll", "IDXGIOutput", OUTPUT_M, N(OUTPUT_M));
        OUTPUT = com_new(OUTPUT_VT, 24);
        wr64(OUTPUT + LINK, adapter);
    }
    com_addref(OUTPUT);
    return OUTPUT;
}
COM_METHOD(dxgi, IDXGIAdapter, EnumOutputs) {
    if (!ARG(2)) return ret_i32(c, DXGI_ERROR_INVALID_CALL);
    if ((uint32_t)ARG(1) != 0) { wr64(ARG(2), 0); return ret_i32(c, DXGI_ERROR_NOT_FOUND); }
    wr64(ARG(2), the_output(ARG(0)));
    ret_i32(c, S_OK);
}
// IDXGISwapChain::GetContainingOutput / GetFullscreenState (d3d11.m): the output, referenced (through a factory of
// our own if the game never enumerated it).
uint64_t dxgi_output(void);
uint64_t dxgi_factory(void) {  // IDXGISwapChain::GetParent (d3d11.m): the adapter's factory, referenced
    uint64_t o = dxgi_output(), a = rd64(o + LINK), f = a ? rd64(a + LINK) : 0;
    com_release(o);
    if (f) com_addref(f);
    return f;
}
uint64_t dxgi_output(void) {
    if (!OUTPUT) {
        if (!FACTORY_VT) FACTORY_VT = com_vtable("dxgi.dll", "IDXGIFactory", FACTORY_M, N(FACTORY_M));
        return the_output(the_adapter(com_new(FACTORY_VT, 24)));
    }
    return the_output(0);
}

// The main display, in pixels (Retina: the native panel size).
static void display_size(uint32_t *w, uint32_t *h) {
    CGDirectDisplayID d = CGMainDisplayID();
    CGDisplayModeRef m = CGDisplayCopyDisplayMode(d);
    *w = m ? (uint32_t)CGDisplayModeGetPixelWidth(m) : (uint32_t)CGDisplayPixelsWide(d);
    *h = m ? (uint32_t)CGDisplayModeGetPixelHeight(m) : (uint32_t)CGDisplayPixelsHigh(d);
    if (m) CGDisplayModeRelease(m);
    if (!*w || !*h) *w = 1920, *h = 1080;
}

COM_METHOD(dxgi, IDXGIOutput, GetDesc) {  // DXGI_OUTPUT_DESC (x64: 96 bytes, HMONITOR @88 is 8)
    uint64_t d = ARG(1);
    uint32_t w, h;
    display_size(&w, &h);
    memset(P(d), 0, 96);
    utf8_to_utf16("\\\\.\\DISPLAY1", d, 32);
    wr32(d + 72, w), wr32(d + 76, h);  // DesktopCoordinates right, bottom
    wr32(d + 80, 1);                   // AttachedToDesktop
    wr32(d + 84, 1);                   // DXGI_MODE_ROTATION_IDENTITY
    wr64(d + 88, 0x10001);             // HMONITOR (user32.c MonitorFromWindow)
    ret_i32(c, S_OK);
}

// Display modes: the common 16:9 / 16:10 / 4:3 sizes up to the display's own, then the display's own, at 60 Hz.
// Plus the display's shape at 1/2, 2/3 and 3/4 (Retina 3456x2234: 1728x1117, 2304x1489, 2592x1675): a fullscreen chain
// of that size is shown scaled over the whole display (user32_set_fullscreen; other shapes aspect-kept, black bars), so
// the HUD is twice / 1.5x / 1.33x as big; the scaling is MetalFX's (d3d11.m fx_target) unless the app menu's
// "MetalFX Upscaling" is off or AS64MAC_METALFX=0.
static int modes(uint32_t *ws, uint32_t *hs, int max) {
    static const uint32_t STD[][2] = {{800, 600}, {1024, 768}, {1280, 720}, {1280, 800}, {1366, 768}, {1440, 900},
        {1600, 900}, {1680, 1050}, {1920, 1080}, {1920, 1200}, {2560, 1440}, {2560, 1600}, {2880, 1800}, {3024, 1964},
        {3456, 2234}, {3840, 2160}};
    uint32_t w, h;
    display_size(&w, &h);
    int n = 0;
    for (int i = 0; i < (int)(sizeof STD / sizeof *STD) && n < max - 1; i++)
        if (STD[i][0] <= w && STD[i][1] <= h && !(STD[i][0] == w && STD[i][1] == h)) ws[n] = STD[i][0], hs[n++] = STD[i][1];
    uint32_t sw[3] = {w / 2, w * 2 / 3, w * 3 / 4}, sh[3] = {h / 2, h * 2 / 3, h * 3 / 4};
    for (int k = 0; k < 3 && n < max - 1; k++) {  // insert by width, unless already listed
        int i = 0, dup = 0;
        for (int j = 0; j < n; j++) dup |= ws[j] == sw[k] && hs[j] == sh[k];
        if (dup || sw[k] < 640) continue;
        while (i < n && (ws[i] < sw[k] || (ws[i] == sw[k] && hs[i] < sh[k]))) i++;
        memmove(ws + i + 1, ws + i, (n - i) * sizeof *ws), memmove(hs + i + 1, hs + i, (n - i) * sizeof *hs);
        ws[i] = sw[k], hs[i] = sh[k], n++;
    }
    ws[n] = w, hs[n++] = h;
    return n;
}
static void mode_desc(uint64_t d, uint32_t w, uint32_t h, uint32_t format) {  // DXGI_MODE_DESC (28 bytes)
    wr32(d, w), wr32(d + 4, h), wr32(d + 8, 60), wr32(d + 12, 1), wr32(d + 16, format), wr32(d + 20, 0), wr32(d + 24, 0);
}
// GetDisplayModeList(this, format, flags, UINT *count, DXGI_MODE_DESC *descs or NULL)
COM_METHOD(dxgi, IDXGIOutput, GetDisplayModeList) {
    uint32_t ws[32], hs[32];
    int n = modes(ws, hs, 32);
    if (!ARG(3)) return ret_i32(c, DXGI_ERROR_INVALID_CALL);
    if (!ARG(4)) { wr32(ARG(3), (uint32_t)n); return ret_i32(c, S_OK); }
    uint32_t cap = rd32(ARG(3)), k = (uint32_t)n < cap ? (uint32_t)n : cap;
    for (uint32_t i = 0; i < k; i++) mode_desc(ARG(4) + 28 * (uint64_t)i, ws[i], hs[i], (uint32_t)ARG(1));
    wr32(ARG(3), k);
    ret_i32(c, k < (uint32_t)n ? DXGI_ERROR_MORE_DATA : S_OK);
}
// FindClosestMatchingMode(this, const DXGI_MODE_DESC *want, DXGI_MODE_DESC *closest, IUnknown *device)
COM_METHOD(dxgi, IDXGIOutput, FindClosestMatchingMode) {
    uint32_t ws[32], hs[32];
    uint64_t want = ARG(1);
    int n = modes(ws, hs, 32), best = n - 1;
    uint64_t bd = ~0ull;
    for (int i = 0; i < n; i++) {
        int64_t dw = (int64_t)ws[i] - rd32(want), dh = (int64_t)hs[i] - rd32(want + 4);
        uint64_t dd = (uint64_t)(dw * dw + dh * dh);
        if (dd < bd) bd = dd, best = i;
    }
    mode_desc(ARG(2), ws[best], hs[best], rd32(want + 16) ? rd32(want + 16) : 28);
    ret_i32(c, S_OK);
}
// The display belongs to the window server: ownership, gamma ramps and display surfaces are kept or refused, never
// applied (a gamma ramp would change the Mac's display for every app).
static float GAMMA[3 + 3 + 1025 * 3];  // DXGI_GAMMA_CONTROL { Scale, Offset, GammaCurve[1025] } (RGB floats)
static int GAMMA_SET;
COM_METHOD(dxgi, IDXGIOutput, TakeOwnership) { STUB("IDXGIOutput::TakeOwnership: no exclusive display, S_OK"); ret_i32(c, S_OK); }
COM_METHOD(dxgi, IDXGIOutput, ReleaseOwnership) {}
// DXGI_GAMMA_CONTROL_CAPABILITIES { BOOL ScaleAndOffsetSupported, float MaxConvertedValue, MinConvertedValue,
// UINT NumGammaControlPoints, float ControlPointPositions[1025] }
COM_METHOD(dxgi, IDXGIOutput, GetGammaControlCapabilities) {
    if (!ARG(1)) return ret_i32(c, E_INVALIDARG);
    memset(P(ARG(1)), 0, 16 + 4 * 1025);
    wrf32(ARG(1) + 4, 1), wr32(ARG(1) + 12, 1025);
    for (int i = 0; i < 1025; i++) wrf32(ARG(1) + 16 + 4 * (uint64_t)i, i / 1024.0f);
    ret_i32(c, S_OK);
}
COM_METHOD(dxgi, IDXGIOutput, SetGammaControl) {
    if (!ARG(1)) return ret_i32(c, E_INVALIDARG);
    STUB("IDXGIOutput::SetGammaControl: kept, not applied to the display");
    memcpy(GAMMA, P(ARG(1)), sizeof GAMMA), GAMMA_SET = 1;
    ret_i32(c, S_OK);
}
COM_METHOD(dxgi, IDXGIOutput, GetGammaControl) {
    if (!ARG(1)) return ret_i32(c, E_INVALIDARG);
    if (!GAMMA_SET) {  // identity
        for (int i = 0; i < 3; i++) GAMMA[i] = 1, GAMMA[3 + i] = 0;
        for (int k = 0; k < 1025; k++) for (int i = 0; i < 3; i++) GAMMA[6 + 3 * k + i] = k / 1024.0f;
    }
    memcpy(P(ARG(1)), GAMMA, sizeof GAMMA);
    ret_i32(c, S_OK);
}
COM_METHOD(dxgi, IDXGIOutput, SetDisplaySurface) { STUB("IDXGIOutput::SetDisplaySurface: unsupported"); ret_i32(c, DXGI_ERROR_UNSUPPORTED); }
COM_METHOD(dxgi, IDXGIOutput, GetDisplaySurfaceData) { STUB("IDXGIOutput::GetDisplaySurfaceData: unsupported"); ret_i32(c, DXGI_ERROR_UNSUPPORTED); }
int pt_presents(void);  // d3d11.m: Presents so far
COM_METHOD(dxgi, IDXGIOutput, GetFrameStatistics) {  // DXGI_FRAME_STATISTICS (32 bytes): counts only, no vblank times
    if (!ARG(1)) return ret_i32(c, E_INVALIDARG);
    memset(P(ARG(1)), 0, 32);
    for (int i = 0; i < 3; i++) wr32(ARG(1) + 4 * i, (uint32_t)pt_presents());
    ret_i32(c, S_OK);
}
COM_METHOD(dxgi, IDXGIOutput, WaitForVBlank) { STUB("IDXGIOutput::WaitForVBlank: returns at once"); ret_i32(c, S_OK); }
COM_METHOD(dxgi, IDXGIOutput, GetParent) { uint64_t a = rd64(ARG(0) + LINK); com_addref(a); wr64(ARG(2), a); ret_i32(c, S_OK); }

// The DXGI vtables' method names, for d3d11.m's COM self-test (MOW4MAC_COM_SELFTEST): index 0..2, else NULL.
const char *const *dxgi_methods(int i, const char **iface, int *n) {
    static const char *const *const M[] = {FACTORY_M, ADAPTER_M, OUTPUT_M};
    static const char *const NAMES[] = {"IDXGIFactory", "IDXGIAdapter", "IDXGIOutput"};
    static const int NM[] = {N(FACTORY_M), N(ADAPTER_M), N(OUTPUT_M)};
    if (i < 0 || i > 2) return NULL;
    *iface = NAMES[i], *n = NM[i];
    return M[i];
}
