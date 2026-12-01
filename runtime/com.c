#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "com.h"


static void vt_register(uint64_t vt, const char *iface);

// x64 COM: the vtable of a host-implemented object (com.h), objects and vtables in host memory (identity mapping).
uint64_t com_vtable(const char *dll, const char *iface, const char *const *methods, int n) {
    uint64_t vt = (uint64_t)(uintptr_t)calloc((size_t)n, 8);
    for (int i = 0; i < n; i++) {
        char name[256];
        snprintf(name, sizeof name, "%s::%s", iface, methods[i]);
        // IUnknown: shared implementations, registered under each dll as "COM::<method>"
        if (i < 3) snprintf(name, sizeof name, "COM::%s", methods[i]);
        wr64(vt + 8 * (uint64_t)i, rt_thunk(i < 3 ? "com.dll" : dll, name));
    }
    vt_register(vt, iface);
    return vt;
}

uint64_t com_new(uint64_t vtable, uint32_t size) {
    uint64_t o = (uint64_t)(uintptr_t)calloc(1, size < COM_FIELDS ? COM_FIELDS : size);
    wr64(o, vtable);
    wr32(o + COM_REF, 1);
    return o;
}

uint32_t com_addref(uint64_t o) { return __atomic_add_fetch((uint32_t *)P(o + COM_REF), 1, __ATOMIC_ACQ_REL); }
uint32_t com_release(uint64_t o) {
    uint32_t *rc = (uint32_t *)P(o + COM_REF), n = __atomic_load_n(rc, __ATOMIC_ACQUIRE);
    // never below 0, even when two threads release the last reference together
    while (n && !__atomic_compare_exchange_n(rc, &n, n - 1, 1, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {}
    return n ? n - 1 : 0;
}

// QueryInterface. Each object answers for IUnknown, its own interface and that interface's bases, and fails for
// the other interfaces we know (newer versions such as ID3D11DeviceContext1, or IDXGISurface on a texture): the
// object has only its own vtable, so a yes there makes the caller's next call run past it. An IID we don't know
// fails too (we implement nothing outside the table); an object whose vtable didn't come from com_vtable keeps the
// old answer (yes) for known IIDs. Each distinct
// (interface, IID) asked is logged once. IIDs are matched on Data1..Data3, which already tells these apart.
static const struct { uint32_t d1; uint16_t d2, d3; const char *name; } IIDS[] = {
    {0x00000000, 0x0000, 0x0000, "IUnknown"},
    {0xaec22fb8, 0x76f3, 0x4639, "IDXGIObject"},
    {0x3d3e0379, 0xf9de, 0x4d58, "IDXGIDeviceSubObject"},
    {0x035f3ab4, 0x482e, 0x4e50, "IDXGIResource"},
    {0x9d8e1289, 0xd7b3, 0x465f, "IDXGIKeyedMutex"},
    {0xcafcb56c, 0x6ac3, 0x4889, "IDXGISurface"},
    {0x4ae63092, 0x6327, 0x4c1b, "IDXGISurface1"},
    {0x2411e7e1, 0x12ac, 0x4ccf, "IDXGIAdapter"},
    {0xae02eedb, 0xc735, 0x4690, "IDXGIOutput"},
    {0x310d36a0, 0xd2e7, 0x4c0a, "IDXGISwapChain"},
    {0x7b7166ec, 0x21c7, 0x44ae, "IDXGIFactory"},
    {0x54ec77fa, 0x1377, 0x44e6, "IDXGIDevice"},
    {0x770aae78, 0xf26f, 0x4dba, "IDXGIFactory1"},
    {0x29038f61, 0x3839, 0x4626, "IDXGIAdapter1"},
    {0x77db970f, 0x6276, 0x48ba, "IDXGIDevice1"},
    {0x50c83a1c, 0xe072, 0x4c48, "IDXGIFactory2"},
    {0x790a45f7, 0x0d42, 0x4876, "IDXGISwapChain1"},
    {0x00cddea8, 0x939b, 0x4b83, "IDXGIOutput1"},
    {0x0aa1ae0a, 0xfa0e, 0x4b84, "IDXGIAdapter2"},
    {0x05008617, 0xfbfd, 0x4051, "IDXGIDevice2"},
    {0xa8be2ac4, 0x199f, 0x4946, "IDXGISwapChain2"},
    {0x25483823, 0xcd46, 0x4c7d, "IDXGIFactory3"},
    {0x595e39d1, 0x2724, 0x4663, "IDXGIOutput2"},
    {0x6007896c, 0x3244, 0x4afd, "IDXGIDevice3"},
    {0x94d99bdb, 0xf1f8, 0x4ab0, "IDXGISwapChain3"},
    {0x8a6bb301, 0x7e7e, 0x41f4, "IDXGIOutput3"},
    {0x1bc6ea02, 0xef36, 0x464f, "IDXGIFactory4"},
    {0x645967a4, 0x1392, 0x4310, "IDXGIAdapter3"},
    {0xdc7dca35, 0x2196, 0x414d, "IDXGIOutput4"},
    {0x7632e1f5, 0xee65, 0x4dca, "IDXGIFactory5"},
    {0x1841e5c8, 0x16b0, 0x489b, "ID3D11DeviceChild"},
    {0x03823efb, 0x8d8f, 0x4e1c, "ID3D11DepthStencilState"},
    {0x75b68faa, 0x347d, 0x4159, "ID3D11BlendState"},
    {0x9bb4ab81, 0xab1a, 0x4d8f, "ID3D11RasterizerState"},
    {0xdc8e63f3, 0xd12b, 0x4952, "ID3D11Resource"},
    {0x48570b85, 0xd1ee, 0x4fcd, "ID3D11Buffer"},
    {0xf8fb5c27, 0xc6b3, 0x4f75, "ID3D11Texture1D"},
    {0x6f15aaf2, 0xd208, 0x4e89, "ID3D11Texture2D"},
    {0x037e866e, 0xf56d, 0x4357, "ID3D11Texture3D"},
    {0x839d1216, 0xbb2e, 0x412b, "ID3D11View"},
    {0xb0e06fe0, 0x8192, 0x4e1a, "ID3D11ShaderResourceView"},
    {0xdfdba067, 0x0b8d, 0x4865, "ID3D11RenderTargetView"},
    {0x9fdac92a, 0x1876, 0x48c3, "ID3D11DepthStencilView"},
    {0x28acf509, 0x7f5c, 0x48f6, "ID3D11UnorderedAccessView"},
    {0x3b301d64, 0xd678, 0x4289, "ID3D11VertexShader"},
    {0x8e5c6061, 0x628a, 0x4c8e, "ID3D11HullShader"},
    {0xf582c508, 0x0f36, 0x490c, "ID3D11DomainShader"},
    {0x38325b96, 0xeffb, 0x4022, "ID3D11GeometryShader"},
    {0xea82e40d, 0x51dc, 0x4f33, "ID3D11PixelShader"},
    {0x4f5b196e, 0xc2bd, 0x495e, "ID3D11ComputeShader"},
    {0xe4819ddc, 0x4cf0, 0x4025, "ID3D11InputLayout"},
    {0xda6fea51, 0x564c, 0x4487, "ID3D11SamplerState"},
    {0x4b35d0cd, 0x1e15, 0x4258, "ID3D11Asynchronous"},
    {0xd6c00747, 0x87b7, 0x425e, "ID3D11Query"},
    {0x9eb576dd, 0x9f77, 0x4d86, "ID3D11Predicate"},
    {0x6e8c49fb, 0xa371, 0x4770, "ID3D11Counter"},
    {0xa6cd7faa, 0xb0b7, 0x4a2f, "ID3D11ClassInstance"},
    {0xddf57cba, 0x9543, 0x46e4, "ID3D11ClassLinkage"},
    {0xa24bc4d1, 0x769e, 0x43f7, "ID3D11CommandList"},
    {0xc0bfa96c, 0xe089, 0x44fb, "ID3D11DeviceContext"},
    {0xdb6f6ddb, 0xac77, 0x4e88, "ID3D11Device"},
    {0x79cf2233, 0x7536, 0x4948, "ID3D11Debug"},
    {0x6543dbb6, 0x1b48, 0x42f5, "ID3D11InfoQueue"},
    {0xbb2c6faa, 0xb5fb, 0x4082, "ID3D11DeviceContext1"},
    {0xa04bfb29, 0x08ef, 0x43d6, "ID3D11Device1"},
    {0xb2daad8b, 0x03d4, 0x4dbf, "ID3DUserDefinedAnnotation"},
    {0x420d5b32, 0xb90c, 0x4da4, "ID3D11DeviceContext2"},
    {0xb4e3c01d, 0xe79e, 0x4637, "ID3D11DeviceContext3"},
    {0x9b7e4e00, 0x342c, 0x4106, "ID3D11Multithread"},
    {0x51218251, 0x1e33, 0x4617, "ID3D11Texture2D1"},
    {0xb859ee5a, 0xd838, 0x4b5b, "IDWriteFactory"},
    {0x739d886a, 0xcef5, 0x47dc, "IDWriteFontFile"},
    {0x5f49804d, 0x7024, 0x4d43, "IDWriteFontFace"},
    {0xec5ec8a9, 0xc395, 0x4314, "IWICImagingFactory"},
    {0x7b816b45, 0x1996, 0x4476, "IWICImagingFactory2"},
    {0x00000120, 0xa8f2, 0x4877, "IWICBitmapSource"},
    {0x3b16811b, 0x6a43, 0x4ec9, "IWICBitmapFrameDecode"},
    {0x00000301, 0xa8f2, 0x4877, "IWICFormatConverter"},
    {0x9edde9e7, 0x8dee, 0x47ea, "IWICBitmapDecoder"},
    {0x135ff860, 0x22b7, 0x4ddf, "IWICStream"},
    {0x0000000c, 0x0000, 0x0000, "IStream"},
    {0x0c733a30, 0x2a1c, 0x11ce, "ISequentialStream"},
    {0xa71efdb4, 0x9fdb, 0x4838, "IDWriteFontFace1"},
    {0xd8b768ff, 0x64bc, 0x4e66, "IDWriteFontFace2"},
    {0x2f0da53a, 0x2add, 0x47cd, "IDWriteRenderingParams"},
    {0x7d97dbf7, 0xe085, 0x42d4, "IDWriteGlyphRunAnalysis"},
};
// Interface -> the bases it also answers for, besides IUnknown and itself. The dxgi.c factory and adapter vtables
// include the ...1 methods, so they are IDXGIFactory1 and IDXGIAdapter1.
static const char *const BASES[][2] = {
    {"IDXGIFactory", " IDXGIObject IDXGIFactory1 "},
    {"IDXGIAdapter", " IDXGIObject IDXGIAdapter1 "},
    {"IDXGIOutput", " IDXGIObject "},
    {"IDXGISwapChain", " IDXGIObject IDXGIDeviceSubObject "},
    {"ID3D11Texture2D", " ID3D11DeviceChild ID3D11Resource "},
    {"ID3D11Buffer", " ID3D11DeviceChild ID3D11Resource "},
    {"ID3D11RenderTargetView", " ID3D11DeviceChild ID3D11View "},
    {"ID3D11ShaderResourceView", " ID3D11DeviceChild ID3D11View "},
    {"ID3D11DepthStencilView", " ID3D11DeviceChild ID3D11View "},
    {"ID3D11Query", " ID3D11DeviceChild ID3D11Asynchronous "},
    {"ID3D11DeviceContext", " ID3D11DeviceChild ID3D11DeviceContext1 "},
    {"IDWriteFontFace", " IDWriteFontFace1 "},
    {"IWICImagingFactory", " IWICImagingFactory2 "},  // wic.c: FACTORY_M ends with IWICImagingFactory2's method
    {"IWICBitmapFrameDecode", " IWICBitmapSource "},
    {"IWICFormatConverter", " IWICBitmapSource "},
    {"IWICStream", " IStream ISequentialStream "},  // dwrite.c: FACE_M has the IDWriteFontFace1 methods  // d3d11.m: CONTEXT_M has the 11.1 methods
};
enum { MAX_VTS = 64, MAX_SEEN = 256 };
static struct { uint64_t vt; const char *iface; } VTS[MAX_VTS];
static uint32_t NVTS;
static void vt_register(uint64_t vt, const char *iface) {
    uint32_t i = __atomic_fetch_add(&NVTS, 1, __ATOMIC_RELAXED);
    if (i < MAX_VTS) VTS[i].iface = iface, __atomic_store_n(&VTS[i].vt, vt, __ATOMIC_RELEASE);
}
static const char *iface_of(uint64_t obj) {
    uint64_t vt = rd64(obj);
    uint32_t n = __atomic_load_n(&NVTS, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < n && i < MAX_VTS; i++)
        if (__atomic_load_n(&VTS[i].vt, __ATOMIC_ACQUIRE) == vt) return VTS[i].iface;
    return NULL;
}
// 1 yes, 0 no, -1 don't know.
static int answers(const char *iface, const char *iid) {
    if (!iid) return 0;
    if (!iface) return -1;
    if (!strcmp(iid, "IUnknown") || !strcmp(iid, iface)) return 1;
    char word[80];
    snprintf(word, sizeof word, " %s ", iid);
    for (size_t i = 0; i < sizeof BASES / sizeof *BASES; i++)
        if (!strcmp(BASES[i][0], iface)) return strstr(BASES[i][1], word) != NULL;
    // the rest of the ID3D11 objects (states, shaders, input layouts, command lists, the context) are device children
    return !strcmp(iid, "ID3D11DeviceChild") && !strncmp(iface, "ID3D11", 6) && strcmp(iface, "ID3D11Device");
}

HOST_IN(com, "com.dll", QueryInterface, "COM::QueryInterface") {  // (this, riid, void **out)
    if (!ARG(2)) return ret_i32(c, E_POINTER);
    uint64_t g = ARG(1);
    uint32_t d1 = rd32(g);
    uint16_t d2 = rd16(g + 4), d3 = rd16(g + 6);
    const char *iid = NULL, *iface = iface_of(ARG(0));
    for (size_t i = 0; i < sizeof IIDS / sizeof *IIDS && !iid; i++)
        if (IIDS[i].d1 == d1 && IIDS[i].d2 == d2 && IIDS[i].d3 == d3) iid = IIDS[i].name;
    int yes = answers(iface, iid);
    static struct { uint32_t d1; uint16_t d2, d3; const char *iface; } SEEN[MAX_SEEN];
    static int NSEEN;
    static pthread_mutex_t SEEN_LOCK = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&SEEN_LOCK);
    int seen = 0;
    for (int i = 0; i < NSEEN && !seen; i++)
        seen = SEEN[i].d1 == d1 && SEEN[i].d2 == d2 && SEEN[i].d3 == d3 && SEEN[i].iface == iface;
    if (!seen && NSEEN < MAX_SEEN) SEEN[NSEEN].d1 = d1, SEEN[NSEEN].d2 = d2, SEEN[NSEEN].d3 = d3, SEEN[NSEEN++].iface = iface;
    pthread_mutex_unlock(&SEEN_LOCK);
    if (!seen || rt_trace)
        fprintf(stderr, "[com] QueryInterface(%s %#llx, {%08x-%04x-%04x-%02x%02x-...} %s): %s\n", iface ? iface : "?", (unsigned long long)ARG(0),
                d1, d2, d3, rd8(g + 8), rd8(g + 9), iid ? iid : "unknown IID",
                yes ? (yes < 0 ? "S_OK (object not in the tables)" : "S_OK") : "E_NOINTERFACE");
    if (!yes) {
        wr64(ARG(2), 0);
        return ret_i32(c, E_NOINTERFACE);
    }
    com_addref(ARG(0));
    wr64(ARG(2), ARG(0));
    ret_i32(c, S_OK);
}
HOST_IN(com, "com.dll", AddRef, "COM::AddRef") { ret_i32(c, com_addref(ARG(0))); }
HOST_IN(com, "com.dll", Release, "COM::Release") { ret_i32(c, com_release(ARG(0))); }
