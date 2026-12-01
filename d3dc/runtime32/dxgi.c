// DXGI for mowas_2.exe: one adapter (the Mac's GPU, through Metal later) with one output (the main display)
// and its display modes. Swap chains come with the D3D11 device (d3d11.c).
#include <CoreGraphics/CoreGraphics.h>
#include <stdio.h>
#include <string.h>

#include "com.h"
#include "hle.h"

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
// A deliberate stub logs its first call (kernel32.c stub_log), so a run log lists the stubs the game reached.
void stub_log(const char *what, uint32_t from);
#define STUB(what) do { static int once_; if (!__atomic_exchange_n(&once_, 1, __ATOMIC_RELAXED)) stub_log(what, rd32(argp - 4)); } while (0)

// Objects: factory { vt, ref, adapter }, adapter { vt, ref, factory }, output { vt, ref, adapter }.
static uint32_t FACTORY_VT, ADAPTER_VT, OUTPUT_VT;
static uint32_t the_adapter(uint32_t factory) {
    uint32_t a = rd32(factory + 8);
    if (!a) {
        if (!ADAPTER_VT) ADAPTER_VT = com_vtable("dxgi.dll", "IDXGIAdapter", ADAPTER_M, N(ADAPTER_M));
        a = com_new(ADAPTER_VT, 16);
        wr32(a + 8, factory);
        wr32(factory + 8, a);
    }
    return a;
}

static uint32_t create_factory(uint32_t out) {
    if (!out) return E_POINTER;
    if (!FACTORY_VT) FACTORY_VT = com_vtable("dxgi.dll", "IDXGIFactory", FACTORY_M, N(FACTORY_M));
    wr32(out, com_new(FACTORY_VT, 12));
    return S_OK;
}
HOST_STDCALL(dxgi, CreateDXGIFactory, 8) { ret_i32(c, create_factory(ARG(1))); }   // (riid, void **)
HOST_STDCALL(dxgi, CreateDXGIFactory1, 8) { ret_i32(c, create_factory(ARG(1))); }

static uint32_t enum_adapters(CPU *c, uint32_t argp) {  // (this, index, IDXGIAdapter **)
    if (!ARG(2)) return DXGI_ERROR_INVALID_CALL;
    if (ARG(1) != 0) { wr32(ARG(2), 0); return DXGI_ERROR_NOT_FOUND; }
    uint32_t a = the_adapter(ARG(0));
    com_addref(a);
    wr32(ARG(2), a);
    (void)c;
    return S_OK;
}
COM_METHOD(dxgi, IDXGIFactory, EnumAdapters, 12) { ret_i32(c, enum_adapters(c, argp)); }
COM_METHOD(dxgi, IDXGIFactory, EnumAdapters1, 12) { ret_i32(c, enum_adapters(c, argp)); }
static uint32_t ASSOC_HWND;  // MakeWindowAssociation's window (one per process is all DXGI keeps in practice)
COM_METHOD(dxgi, IDXGIFactory, MakeWindowAssociation, 12) { STUB("IDXGIFactory::MakeWindowAssociation: kept, not applied (no DXGI Alt+Enter here anyway)"); ASSOC_HWND = ARG(1); ret_i32(c, S_OK); }
COM_METHOD(dxgi, IDXGIFactory, GetWindowAssociation, 8) { if (!ARG(1)) return ret_i32(c, DXGI_ERROR_INVALID_CALL); wr32(ARG(1), ASSOC_HWND); ret_i32(c, S_OK); }
COM_METHOD(dxgi, IDXGIFactory, IsCurrent, 4) { ret_i32(c, 1); }
// (Get/SetPrivateData(Interface) of the factory, adapter and output: d3d11.m, shared with the D3D11 objects.)
COM_METHOD(dxgi, IDXGIFactory, GetParent, 12) { if (ARG(2)) wr32(ARG(2), 0); ret_i32(c, E_NOINTERFACE); }  // a factory has none
COM_METHOD(dxgi, IDXGIFactory, CreateSoftwareAdapter, 12) { if (ARG(2)) wr32(ARG(2), 0); ret_i32(c, 0x887A0004u /* UNSUPPORTED */); }

// DXGI_ADAPTER_DESC (292 bytes) / DXGI_ADAPTER_DESC1 (296: + Flags)
static void adapter_desc(uint32_t d, int v1) {
    memset(P(d), 0, v1 ? 296 : 292);
    utf8_to_utf16("Apple GPU (mow4mac Metal)", d, 128);
    wr32(d + 256, 0x106B);       // VendorId: Apple
    wr32(d + 260, 0x1001);       // DeviceId
    wr32(d + 272, 0x80000000u);  // DedicatedVideoMemory: 2 GB (unified memory; the game sizes caches from it)
    wr32(d + 280, 0x40000000u);  // SharedSystemMemory
    wr32(d + 284, 0x4d4f5734);   // AdapterLuid
}
COM_METHOD(dxgi, IDXGIAdapter, GetDesc, 8) { adapter_desc(ARG(1), 0); ret_i32(c, S_OK); }
COM_METHOD(dxgi, IDXGIAdapter, GetDesc1, 8) { adapter_desc(ARG(1), 1); ret_i32(c, S_OK); }
COM_METHOD(dxgi, IDXGIAdapter, GetParent, 12) { uint32_t f = rd32(ARG(0) + 8); com_addref(f); wr32(ARG(2), f); ret_i32(c, S_OK); }
COM_METHOD(dxgi, IDXGIAdapter, CheckInterfaceSupport, 12) {  // (this, guid, LARGE_INTEGER *umd version)
    if (ARG(2)) wr64(ARG(2), 0x000A000000000000ull);
    ret_i32(c, S_OK);
}
// The main display's output: one object (one display), whichever adapter enumerates it; its parent is the first.
static uint32_t OUTPUT;
static uint32_t the_output(uint32_t adapter) {  // referenced
    if (!OUTPUT) {
        if (!OUTPUT_VT) OUTPUT_VT = com_vtable("dxgi.dll", "IDXGIOutput", OUTPUT_M, N(OUTPUT_M));
        OUTPUT = com_new(OUTPUT_VT, 12);
        wr32(OUTPUT + 8, adapter);
    }
    com_addref(OUTPUT);
    return OUTPUT;
}
COM_METHOD(dxgi, IDXGIAdapter, EnumOutputs, 12) {
    if (!ARG(2)) return ret_i32(c, DXGI_ERROR_INVALID_CALL);
    if (ARG(1) != 0) { wr32(ARG(2), 0); return ret_i32(c, DXGI_ERROR_NOT_FOUND); }
    wr32(ARG(2), the_output(ARG(0)));
    ret_i32(c, S_OK);
}
// IDXGISwapChain::GetContainingOutput / GetFullscreenState (d3d11.m): the output, referenced (through a factory of
// our own if the game never enumerated it).
uint32_t dxgi_output(void);
uint32_t dxgi_factory(void) {  // IDXGISwapChain::GetParent (d3d11.m): the adapter's factory, referenced
    uint32_t o = dxgi_output(), a = rd32(o + 8), f = a ? rd32(a + 8) : 0;
    com_release(o);
    if (f) com_addref(f);
    return f;
}
uint32_t dxgi_output(void) {
    if (!OUTPUT) {
        if (!FACTORY_VT) FACTORY_VT = com_vtable("dxgi.dll", "IDXGIFactory", FACTORY_M, N(FACTORY_M));
        return the_output(the_adapter(com_new(FACTORY_VT, 12)));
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

COM_METHOD(dxgi, IDXGIOutput, GetDesc, 8) {  // DXGI_OUTPUT_DESC (92 bytes)
    uint32_t d = ARG(1), w, h;
    display_size(&w, &h);
    memset(P(d), 0, 92);
    utf8_to_utf16("\\\\.\\DISPLAY1", d, 32);
    wr32(d + 72, w), wr32(d + 76, h);  // DesktopCoordinates right, bottom
    wr32(d + 80, 1);                   // AttachedToDesktop
    wr32(d + 84, 1);                   // DXGI_MODE_ROTATION_IDENTITY
    wr32(d + 88, 0x10001);             // HMONITOR
    ret_i32(c, S_OK);
}

// Display modes: the common 16:9 / 16:10 / 4:3 sizes up to the display's own, then the display's own, at 60 Hz.
// Plus the display's shape at 1/2 and 2/3 (Retina 3456x2234: 1728x1117, 2304x1489): a fullscreen chain of that size is
// shown stretched over the whole display (user32_set_fullscreen), so the HUD is twice / 1.5x as big.
static int modes(uint32_t *ws, uint32_t *hs, int max) {
    static const uint32_t STD[][2] = {{800, 600}, {1024, 768}, {1280, 720}, {1280, 800}, {1366, 768}, {1440, 900},
        {1600, 900}, {1680, 1050}, {1920, 1080}, {1920, 1200}, {2560, 1440}, {2560, 1600}, {2880, 1800}, {3024, 1964},
        {3456, 2234}, {3840, 2160}};
    uint32_t w, h;
    display_size(&w, &h);
    int n = 0;
    for (int i = 0; i < (int)(sizeof STD / sizeof *STD) && n < max - 1; i++)
        if (STD[i][0] <= w && STD[i][1] <= h && !(STD[i][0] == w && STD[i][1] == h)) ws[n] = STD[i][0], hs[n++] = STD[i][1];
    uint32_t sw[2] = {w / 2, w * 2 / 3}, sh[2] = {h / 2, h * 2 / 3};
    for (int k = 0; k < 2 && n < max - 1; k++) {  // insert by width, unless already listed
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
static void mode_desc(uint32_t d, uint32_t w, uint32_t h, uint32_t format) {  // DXGI_MODE_DESC (28 bytes)
    wr32(d, w), wr32(d + 4, h), wr32(d + 8, 60), wr32(d + 12, 1), wr32(d + 16, format), wr32(d + 20, 0), wr32(d + 24, 0);
}
// GetDisplayModeList(this, format, flags, UINT *count, DXGI_MODE_DESC *descs or NULL)
COM_METHOD(dxgi, IDXGIOutput, GetDisplayModeList, 20) {
    uint32_t ws[32], hs[32];
    int n = modes(ws, hs, 32);
    if (!ARG(3)) return ret_i32(c, DXGI_ERROR_INVALID_CALL);
    if (!ARG(4)) { wr32(ARG(3), n); return ret_i32(c, S_OK); }
    uint32_t cap = rd32(ARG(3)), k = (uint32_t)n < cap ? (uint32_t)n : cap;
    for (uint32_t i = 0; i < k; i++) mode_desc(ARG(4) + 28 * i, ws[i], hs[i], ARG(1));
    wr32(ARG(3), k);
    ret_i32(c, k < (uint32_t)n ? DXGI_ERROR_MORE_DATA : S_OK);
}
// FindClosestMatchingMode(this, const DXGI_MODE_DESC *want, DXGI_MODE_DESC *closest, IUnknown *device)
COM_METHOD(dxgi, IDXGIOutput, FindClosestMatchingMode, 16) {
    uint32_t ws[32], hs[32], want = ARG(1);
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
COM_METHOD(dxgi, IDXGIOutput, TakeOwnership, 12) { STUB("IDXGIOutput::TakeOwnership: no exclusive display, S_OK"); ret_i32(c, S_OK); }
COM_METHOD(dxgi, IDXGIOutput, ReleaseOwnership, 4) {}
// DXGI_GAMMA_CONTROL_CAPABILITIES { BOOL ScaleAndOffsetSupported, float MaxConvertedValue, MinConvertedValue,
// UINT NumGammaControlPoints, float ControlPointPositions[1025] }
COM_METHOD(dxgi, IDXGIOutput, GetGammaControlCapabilities, 8) {
    if (!ARG(1)) return ret_i32(c, E_INVALIDARG);
    memset(P(ARG(1)), 0, 16 + 4 * 1025);
    wrf32(ARG(1) + 4, 1), wr32(ARG(1) + 12, 1025);
    for (int i = 0; i < 1025; i++) wrf32(ARG(1) + 16 + 4 * i, i / 1024.0f);
    ret_i32(c, S_OK);
}
COM_METHOD(dxgi, IDXGIOutput, SetGammaControl, 8) {
    if (!ARG(1)) return ret_i32(c, E_INVALIDARG);
    STUB("IDXGIOutput::SetGammaControl: kept, not applied to the display");
    memcpy(GAMMA, P(ARG(1)), sizeof GAMMA), GAMMA_SET = 1;
    ret_i32(c, S_OK);
}
COM_METHOD(dxgi, IDXGIOutput, GetGammaControl, 8) {
    if (!ARG(1)) return ret_i32(c, E_INVALIDARG);
    if (!GAMMA_SET) {  // identity
        for (int i = 0; i < 3; i++) GAMMA[i] = 1, GAMMA[3 + i] = 0;
        for (int k = 0; k < 1025; k++) for (int i = 0; i < 3; i++) GAMMA[6 + 3 * k + i] = k / 1024.0f;
    }
    memcpy(P(ARG(1)), GAMMA, sizeof GAMMA);
    ret_i32(c, S_OK);
}
COM_METHOD(dxgi, IDXGIOutput, SetDisplaySurface, 8) { STUB("IDXGIOutput::SetDisplaySurface: unsupported"); ret_i32(c, 0x887A0004u); }
COM_METHOD(dxgi, IDXGIOutput, GetDisplaySurfaceData, 8) { STUB("IDXGIOutput::GetDisplaySurfaceData: unsupported"); ret_i32(c, 0x887A0004u); }
int pt_presents(void);  // d3d11.m: Presents so far
COM_METHOD(dxgi, IDXGIOutput, GetFrameStatistics, 8) {  // DXGI_FRAME_STATISTICS (32 bytes): counts only, no vblank times
    if (!ARG(1)) return ret_i32(c, E_INVALIDARG);
    memset(P(ARG(1)), 0, 32);
    for (int i = 0; i < 3; i++) wr32(ARG(1) + 4 * i, (uint32_t)pt_presents());
    ret_i32(c, S_OK);
}
COM_METHOD(dxgi, IDXGIOutput, WaitForVBlank, 4) { STUB("IDXGIOutput::WaitForVBlank: returns at once"); ret_i32(c, S_OK); }
COM_METHOD(dxgi, IDXGIOutput, GetParent, 12) { uint32_t a = rd32(ARG(0) + 8); com_addref(a); wr32(ARG(2), a); ret_i32(c, S_OK); }

// The DXGI vtables' method names, for d3d11.m's COM self-test (MOW4MAC_COM_SELFTEST): index 0..2, else NULL.
const char *const *dxgi_methods(int i, const char **iface, int *n) {
    static const char *const *const M[] = {FACTORY_M, ADAPTER_M, OUTPUT_M};
    static const char *const NAMES[] = {"IDXGIFactory", "IDXGIAdapter", "IDXGIOutput"};
    static const int NM[] = {N(FACTORY_M), N(ADAPTER_M), N(OUTPUT_M)};
    if (i < 0 || i > 2) return NULL;
    *iface = NAMES[i], *n = NM[i];
    return M[i];
}
