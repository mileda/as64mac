// Self-test for runtime/d3d11.m + dxgi.c + com.c (x64): the device AS64 creates (dx11_device.cpp: levels 11_0, 10_1,
// 10_0), its ID3D11DeviceContext1 (QueryInterface, vtable slots of the 11.1 methods, ranged constant buffers),
// CheckFeatureSupport(D3D11_OPTIONS), a dynamic constant buffer Map/Unmap with the x64 D3D11_MAPPED_SUBRESOURCE,
// a render target cleared and read back, a deferred context's command list, then d3d11.m's own COM self-test
// (AS64MAC_COM_SELFTEST, every vtable method has a body).
//   clang -O1 -w -ffp-contract=off -Iruntime -I/opt/homebrew/include/SDL2 -D_THREAD_SAFE runtime/rt.c runtime/proc.c \
//       runtime/hle.c runtime/kernel32*.c runtime/user32.c runtime/com.c runtime/dxgi.c runtime/dxbc_msl.c \
//       -x objective-c runtime/d3d11.m runtime/gdi32.m -x none runtime/d3d_test.c -L/opt/homebrew/lib -lSDL2 -framework Cocoa \
//       -framework CoreGraphics -framework CoreFoundation -framework Metal -framework MetalFX -framework QuartzCore -framework ImageIO -framework CoreText \
//       -liconv -licucore -framework CoreFoundation -o build/d3d_test && build/d3d_test
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "host.h"
#include "proc.h"

const FnEntry FN_TABLE[] = {{0, 0}};
const int FN_COUNT = 0;

static CPU C;
static int fails;
#define CHECK(name, got, want)                                                                                         \
    do {                                                                                                               \
        uint64_t g_ = (uint64_t)(got), w_ = (uint64_t)(want);                                                          \
        if (g_ != w_) printf("FAIL %-52s got %#llx want %#llx\n", name, (unsigned long long)g_, (unsigned long long)w_); \
        else printf("ok   %s\n", name);                                                                                \
        fails += g_ != w_;                                                                                             \
    } while (0)
#define NA(...) sizeof((uint64_t[]){__VA_ARGS__}) / 8, (uint64_t[]){__VA_ARGS__}
#define P64(p) ((uint64_t)(uintptr_t)(p))
static uint64_t fn(const char *dll, const char *name, int n, const uint64_t *a) { return call_guest(&C, rt_thunk(dll, name), n, a); }
// a COM method through the object's vtable slot, as the game calls it
static uint64_t vcall(uint64_t o, int slot, int n, const uint64_t *a) { return call_guest(&C, rd64(rd64(o) + 8 * (uint64_t)slot), n, a); }
#define M(o, slot, ...) (uint32_t)vcall(o, slot, NA(o, __VA_ARGS__))
#define M0(o, slot) (uint32_t)vcall(o, slot, NA(o))
static int slot_is(uint64_t o, int slot, const char *name) { return rd64(rd64(o) + 8 * (uint64_t)slot) == rt_thunk("d3d11.dll", name); }

// vtable slots (d3d11.h / d3d11_1.h order)
enum { QI = 0, RELEASE = 2 };
enum { DEV_CreateBuffer = 3, DEV_CreateTexture2D = 5, DEV_CreateRenderTargetView = 9, DEV_CreateInputLayout = 11,
       DEV_CreateVertexShader = 12, DEV_CreatePixelShader = 15, DEV_CreateDeferredContext = 27, DEV_CheckFeatureSupport = 33 };
enum { CTX_PSSetShader = 9, CTX_VSSetShader = 11, CTX_Draw = 13, CTX_IASetInputLayout = 17, CTX_IASetVertexBuffers = 18,
       CTX_IASetPrimitiveTopology = 24, CTX_OMSetRenderTargets = 33, CTX_RSSetViewports = 44,
       CTX_PSSetConstantBuffers = 16, CTX_Map = 14, CTX_Unmap = 15, CTX_CopyResource = 47, CTX_ClearRenderTargetView = 50,
       CTX_ExecuteCommandList = 58, CTX_Flush = 111, CTX_FinishCommandList = 114,
       CTX1_VSSetConstantBuffers1 = 115 + 4, CTX1_PSSetConstantBuffers1 = 115 + 8, CTX1_PSGetConstantBuffers1 = 115 + 14,
       CTX1_DiscardView1 = 115 + 18 };

// A DXBC container (SM 4.0) of one code chunk and its signatures; sig: {name, system value, register} per element,
// float4 each. The checksum only has to differ between shaders (d3d11.m shares compiled shaders by it).
typedef struct { const char *name; uint32_t sv, reg; } SigE;
static uint32_t sig_chunk(uint8_t *o, const char *tag, const SigE *e, uint32_t n) {
    memcpy(o, tag, 4);
    uint8_t *c = o + 8;
    uint32_t names = 8 + 24 * n, len = names;
    memcpy(c, &n, 4), memcpy(c + 4, &(uint32_t){8}, 4);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t w[6] = {len, 0, e[i].sv, 3 /* float */, e[i].reg, 0x0f0f};
        memcpy(c + 8 + 24 * i, w, 24);
        strcpy((char *)c + len, e[i].name), len += (uint32_t)strlen(e[i].name) + 1;
    }
    len = (len + 3) & ~3u;
    memcpy(o + 4, &len, 4);
    return 8 + len;
}
static uint32_t dxbc(uint8_t *o, uint8_t id, const SigE *in, uint32_t nin, const SigE *out, uint32_t nout, const uint32_t *code, uint32_t ntok) {
    memset(o, 0, 44);
    memcpy(o, "DXBC", 4), o[4] = id, o[20] = 1, o[28] = 3;
    uint32_t at = 44;
    memcpy(o + 32, &at, 4), at += sig_chunk(o + at, "ISGN", in, nin);
    memcpy(o + 36, &at, 4), at += sig_chunk(o + at, "OSGN", out, nout);
    memcpy(o + 40, &at, 4), memcpy(o + at, "SHDR", 4), memcpy(o + at + 4, &(uint32_t){4 * ntok}, 4), memcpy(o + at + 8, code, 4 * ntok);
    at += 8 + 4 * ntok;
    memcpy(o + 24, &at, 4);
    return at;
}

int main(void) {
    rt_init();
    rt_thread_init(&C);
    uint8_t *mem = calloc(1, 1 << 16);
    uint64_t m = P64(mem), out = m, out2 = m + 8, out3 = m + 16, levels = m + 64, desc = m + 128, data = m + 512;

    // D3D11CreateDevice(adapter, HARDWARE, 0, flags, levels, n, SDK, &dev, &level, &ctx) as dx11_device.cpp asks
    wr32(levels, 0xb000), wr32(levels + 4, 0xa100), wr32(levels + 8, 0xa000);
    uint32_t hr = (uint32_t)fn("d3d11.dll", "D3D11CreateDevice", NA(0, 1, 0, 0, levels, 3, 7, out, out2, out3));
    uint64_t dev = rd64(out), ctx = rd64(out3);
    CHECK("D3D11CreateDevice", hr, 0);
    CHECK("feature level 11_0", rd32(out2), 0xb000);
    if (hr || !dev || !ctx) return printf("no device\n"), 1;

    // the adapter's name is the Metal device's (Windows reports the real GPU; the game stores it in options.set):
    // CreateDXGIFactory1(IID, &factory), IDXGIFactory1::EnumAdapters1 (slot 12), IDXGIAdapter1::GetDesc1 (slot 10)
    {
        static const uint8_t IID_F1[16] = {0x78, 0xae, 0x0a, 0x77, 0x6f, 0xf2, 0xba, 0x4d, 0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87};
        uint64_t f = 0, a = 0;
        uint8_t d1[312];
        char name[128];
        CHECK("CreateDXGIFactory1", (uint32_t)fn("dxgi.dll", "CreateDXGIFactory1", NA(P64(IID_F1), P64(&f))), 0);
        CHECK("  EnumAdapters1(0)", f ? M(f, 12, 0, P64(&a)) : 1, 0);
        CHECK("  GetDesc1", a ? M(a, 10, P64(d1)) : 1, 0);
        int k = 0;
        for (; k < 127 && d1[2 * k]; k++) name[k] = (char)d1[2 * k];
        name[k] = 0;
        printf("     adapter \"%s\"\n", name);
        CHECK("  the GPU's name (Apple ...)", !strncmp(name, "Apple ", 6) && !strstr(name, "as64mac"), 1);
    }

    // IDXGIDevice1 from the device {77db970f-6276-48ba-ba28-070143b4392c}: AS64 sets its frame latency at Present
    {
        static const uint8_t IID_DXGIDEV1[16] = {0x0f, 0x97, 0xdb, 0x77, 0x76, 0x62, 0xba, 0x48, 0xba, 0x28, 0x07, 0x01, 0x43, 0xb4, 0x39, 0x2c};
        memcpy(mem + 256, IID_DXGIDEV1, 16);
        wr64(out, 0);
        CHECK("QueryInterface(IDXGIDevice1)", M(dev, QI, m + 256, out), 0);
        uint64_t d1 = rd64(out);
        CHECK("  SetMaximumFrameLatency(1)", d1 ? M(d1, 12, 1) : 1, 0);
        wr32(out + 8, 0);
        CHECK("  GetMaximumFrameLatency -> 1", d1 && !M(d1, 13, out + 8) ? rd32(out + 8) : 0, 1);
        CHECK("  SetMaximumFrameLatency(17) fails", d1 ? M(d1, 12, 17) : 0, 0x80070057u);
        CHECK("  SetMaximumFrameLatency(0) -> default 3", d1 && !M(d1, 12, 0) && !M(d1, 13, out + 8) ? rd32(out + 8) : 0, 3);
        if (d1) M0(d1, RELEASE);
    }
    // ID3D11DeviceContext1: {bb2c6faa-b5fb-4082-8e6b-388b8cfa90e1}
    static const uint8_t IID_CTX1[16] = {0xaa, 0x6f, 0x2c, 0xbb, 0xfb, 0xb5, 0x82, 0x40, 0x8e, 0x6b, 0x38, 0x8b, 0x8c, 0xfa, 0x90, 0xe1};
    memcpy(mem + 256, IID_CTX1, 16);
    wr64(out, 0);
    CHECK("QueryInterface(ID3D11DeviceContext1)", M(ctx, QI, m + 256, out), 0);
    CHECK("  same object", rd64(out), ctx);
    M0(ctx, RELEASE);
    CHECK("slot VSSetConstantBuffers1", slot_is(ctx, CTX1_VSSetConstantBuffers1, "ID3D11DeviceContext::VSSetConstantBuffers1"), 1);
    CHECK("slot PSSetConstantBuffers1", slot_is(ctx, CTX1_PSSetConstantBuffers1, "ID3D11DeviceContext::PSSetConstantBuffers1"), 1);
    CHECK("slot DiscardView1 (last)", slot_is(ctx, CTX1_DiscardView1, "ID3D11DeviceContext::DiscardView1"), 1);
    CHECK("slot FinishCommandList", slot_is(ctx, CTX_FinishCommandList, "ID3D11DeviceContext::FinishCommandList"), 1);

    // CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS = 5, 56 bytes)
    CHECK("CheckFeatureSupport(D3D11_OPTIONS)", M(dev, DEV_CheckFeatureSupport, 5, data, 56), 0);
    CHECK("  ConstantBufferPartialUpdate", rd32(data + 24), 1);
    CHECK("  ConstantBufferOffsetting", rd32(data + 28), 1);
    CHECK("  MapNoOverwriteOnDynamicConstantBuffer", rd32(data + 32), 1);

    // a dynamic constant buffer: D3D11_BUFFER_DESC { ByteWidth, Usage DYNAMIC, Bind CONSTANT, CPU WRITE, Misc, Stride }
    wr32(desc, 256), wr32(desc + 4, 2), wr32(desc + 8, 4), wr32(desc + 12, 0x10000), wr32(desc + 16, 0), wr32(desc + 20, 0);
    CHECK("CreateBuffer (dynamic constant)", M(dev, DEV_CreateBuffer, desc, 0, out), 0);
    uint64_t cb = rd64(out);
    // Map(res, sub, WRITE_DISCARD, flags, D3D11_MAPPED_SUBRESOURCE { pData @0, RowPitch @8, DepthPitch @12 })
    memset(mem + 1024, 0xee, 16);
    CHECK("Map WRITE_DISCARD", M(ctx, CTX_Map, cb, 0, 4, 0, m + 1024), 0);
    uint64_t p = rd64(m + 1024);
    CHECK("  pData set (64-bit)", p != 0 && p != 0xeeeeeeeeeeeeeeeeull, 1);
    CHECK("  RowPitch @8", rd32(m + 1024 + 8), 256);
    for (int i = 0; i < 64; i++) wr32(p + 4 * (uint64_t)i, (uint32_t)i);
    M(ctx, CTX_Unmap, cb, 0);
    // NO_OVERWRITE (5) maps keep the data (the constant ring writes behind what earlier draws read)
    CHECK("Map NO_OVERWRITE", M(ctx, CTX_Map, cb, 0, 5, 0, m + 1024), 0);
    CHECK("  data kept", rd32(rd64(m + 1024) + 4 * 63), 63);
    // a DYNAMIC buffer is its own shadow (teftiş 3 Ö4): NO_OVERWRITE returns the same memory, the GPU sees what is
    // written there with no upload at Unmap, and WRITE_DISCARD moves to a fresh version that keeps the bytes
    uint64_t p2 = rd64(m + 1024);
    CHECK("  the same memory as the DISCARD map", p2, p);
    wr32(p2 + 4 * 10, 0xabcd);
    M(ctx, CTX_Unmap, cb, 0);
    {
        uint64_t sd = m + 2560;  // a STAGING buffer (Usage 3, CPU READ) the GPU copies the constant buffer into
        wr32(sd, 256), wr32(sd + 4, 3), wr32(sd + 8, 0), wr32(sd + 12, 0x20000), wr32(sd + 16, 0), wr32(sd + 20, 0);
        CHECK("CreateBuffer (staging)", M(dev, DEV_CreateBuffer, sd, 0, out), 0);
        uint64_t sb = rd64(out);
        M(ctx, CTX_CopyResource, sb, cb);
        CHECK("  GPU copy of the dynamic buffer: Map READ", M(ctx, CTX_Map, sb, 0, 1, 0, m + 1024), 0);
        CHECK("  sees the NO_OVERWRITE write and the earlier bytes",
              rd32(rd64(m + 1024) + 4 * 10) == 0xabcd && rd32(rd64(m + 1024) + 4 * 63) == 63, 1);
        M(ctx, CTX_Unmap, sb, 0);
        M0(sb, RELEASE);
    }
    CHECK("Map WRITE_DISCARD again", M(ctx, CTX_Map, cb, 0, 4, 0, m + 1024), 0);
    CHECK("  a fresh version (other memory) with the bytes kept",
          rd64(m + 1024) != p2 && rd32(rd64(m + 1024) + 4 * 10) == 0xabcd && rd32(rd64(m + 1024) + 4 * 63) == 63, 1);
    M(ctx, CTX_Unmap, cb, 0);

    // PSSetConstantBuffers1(slot 2, 1, &cb, &first 4, &count 8), read back with the Get1 form, then the 11.0 Set resets
    wr64(m + 2048, cb), wr32(m + 2056, 4), wr32(m + 2060, 8);
    M(ctx, CTX1_PSSetConstantBuffers1, 2, 1, m + 2048, m + 2056, m + 2060);
    wr64(out, 0), wr32(out2, 0xffff), wr32(out3, 0xffff);
    M(ctx, CTX1_PSGetConstantBuffers1, 2, 1, out, out2, out3);
    CHECK("PSGetConstantBuffers1 buffer", rd64(out), cb);
    CHECK("PSGetConstantBuffers1 first constant", rd32(out2), 4);
    CHECK("PSGetConstantBuffers1 count (as set, TODO 16)", rd32(out3), 8);
    M0(cb, RELEASE);  // Get's reference
    M(ctx, CTX_PSSetConstantBuffers, 2, 1, m + 2048);
    M(ctx, CTX1_PSGetConstantBuffers1, 2, 1, out, out2, out3);
    CHECK("PSSetConstantBuffers resets the offset", rd32(out2), 0);
    M0(cb, RELEASE);

    // a 4x4 RGBA8 render target, cleared and copied to a staging texture to read back
    uint64_t td = m + 3072;  // D3D11_TEXTURE2D_DESC: W, H, Mips, Array, Format, Sample{Count, Quality}, Usage, Bind, CPU, Misc
    memset(mem + 3072, 0, 44);
    wr32(td, 4), wr32(td + 4, 4), wr32(td + 8, 1), wr32(td + 12, 1), wr32(td + 16, 28), wr32(td + 20, 1), wr32(td + 32, 0x20);
    CHECK("CreateTexture2D (RT)", M(dev, DEV_CreateTexture2D, td, 0, out), 0);
    uint64_t tex = rd64(out);
    CHECK("CreateRenderTargetView", M(dev, DEV_CreateRenderTargetView, tex, 0, out), 0);
    uint64_t rtv = rd64(out);
    wr32(td + 28, 3), wr32(td + 32, 0), wr32(td + 36, 0x20000);  // STAGING, no bind, CPU READ
    CHECK("CreateTexture2D (staging)", M(dev, DEV_CreateTexture2D, td, 0, out), 0);
    uint64_t st = rd64(out);
    float col[4] = {1, 0.5f, 0, 1};
    memcpy(mem + 4000, col, 16);
    M(ctx, CTX_ClearRenderTargetView, rtv, m + 4000);
    M(ctx, CTX_CopyResource, st, tex);
    CHECK("Map staging READ", M(ctx, CTX_Map, st, 0, 1, 0, m + 1024), 0);
    uint64_t px = rd64(m + 1024);
    CHECK("  cleared pixel RGBA8", px ? rd32(px) : 0, 0xff0080ffu);
    CHECK("  RowPitch", rd32(m + 1024 + 8) >= 16, 1);
    M(ctx, CTX_Unmap, st, 0);

    // deferred context: clear to another colour, FinishCommandList, ExecuteCommandList on the immediate context
    CHECK("CreateDeferredContext", M(dev, DEV_CreateDeferredContext, 0, out), 0);
    uint64_t dctx = rd64(out);
    float col2[4] = {0, 0, 1, 1};
    memcpy(mem + 4000, col2, 16);
    M(dctx, CTX_ClearRenderTargetView, rtv, m + 4000);
    CHECK("FinishCommandList", M(dctx, CTX_FinishCommandList, 0, out), 0);
    uint64_t list = rd64(out);
    M(ctx, CTX_ExecuteCommandList, list, 0);
    M(ctx, CTX_CopyResource, st, tex);
    M(ctx, CTX_Map, st, 0, 1, 0, m + 1024);
    px = rd64(m + 1024);
    CHECK("  replayed clear", px ? rd32(px) : 0, 0xffff0000u);
    M(ctx, CTX_Unmap, st, 0);

    // TODO 16: a constant buffer range shorter than the shader's declaration reads zeros past it, as in D3D. The PS
    // declares cb0[18] and outputs cb0[17]; the VS passes a full-target triangle through.
    {
        static const uint32_t vs_code[] = {0x00010040, 15, 0x0300005f, 0x001010f2, 0, 0x04000067, 0x001020f2, 0, 1,
                                           0x05000036, 0x001020f2, 0, 0x00101e46, 0, 0x0100003e};
        static const uint32_t ps_code[] = {0x00000040, 16, 0x04000059, 0x00208e46, 0, 18, 0x03000065, 0x001020f2, 0,
                                           0x06000036, 0x001020f2, 0, 0x00208e46, 0, 17, 0x0100003e};
        static const SigE pos_in = {"POSITION", 0, 0}, pos_out = {"SV_Position", 1, 0}, target = {"SV_Target", 0, 0};
        uint8_t *vsb = mem + 8192, *psb = mem + 9216;
        uint32_t vsl = dxbc(vsb, 0xa1, &pos_in, 1, &pos_out, 1, vs_code, 15), psl = dxbc(psb, 0xa2, NULL, 0, &target, 1, ps_code, 16);
        CHECK("CreateVertexShader (hand-made DXBC)", M(dev, DEV_CreateVertexShader, P64(vsb), vsl, 0, out), 0);
        uint64_t vs = rd64(out);
        CHECK("CreatePixelShader (hand-made DXBC)", M(dev, DEV_CreatePixelShader, P64(psb), psl, 0, out), 0);
        uint64_t ps = rd64(out);
        uint64_t ie = m + 10240;  // D3D11_INPUT_ELEMENT_DESC { name, index, R32G32B32A32_FLOAT, slot, offset, class, step }
        strcpy((char *)mem + 10300, "POSITION");
        memset(mem + 10240, 0, 32), wr64(ie, m + 10300), wr32(ie + 12, 2);
        CHECK("CreateInputLayout", M(dev, DEV_CreateInputLayout, ie, 1, P64(vsb), vsl, out), 0);
        uint64_t il = rd64(out);
        static const float tri[12] = {-1, -1, 0, 1, -1, 3, 0, 1, 3, -1, 0, 1};
        uint64_t bd = m + 10400, sd = m + 10432;  // D3D11_BUFFER_DESC, D3D11_SUBRESOURCE_DATA { pSysMem, pitch, slice }
        memset(mem + 10400, 0, 64), wr32(bd, sizeof tri), wr32(bd + 8, 1 /* VERTEX */), wr64(sd, P64(tri));
        CHECK("CreateBuffer (vertices)", M(dev, DEV_CreateBuffer, bd, sd, out), 0);
        uint64_t vb = rd64(out);
        // constant buffers of 32 and 16 constants; constant k = (k / 64, 0.5, 0, 1), 17 -> RGBA8 ff0080xx
        float cbd[48][4];  // 48 for cb48 below: constant 33 = (0, 1, 0, 1) -> ff00ff00
        for (int k = 0; k < 48; k++) cbd[k][0] = k == 17 ? 1 : k == 33 ? 0 : k / 64.0f, cbd[k][1] = k == 33 ? 1 : 0.5f, cbd[k][2] = 0, cbd[k][3] = 1;
        wr32(bd, 512), wr32(bd + 8, 4 /* CONSTANT */), wr64(sd, P64(cbd));
        CHECK("CreateBuffer (512-byte constants)", M(dev, DEV_CreateBuffer, bd, sd, out), 0);
        uint64_t cb32 = rd64(out);
        wr32(bd, 256);
        CHECK("CreateBuffer (256-byte constants)", M(dev, DEV_CreateBuffer, bd, sd, out), 0);
        uint64_t cb16 = rd64(out);
        wr32(bd, 768);
        CHECK("CreateBuffer (768-byte constants)", M(dev, DEV_CreateBuffer, bd, sd, out), 0);
        uint64_t cb48 = rd64(out);
        uint64_t a = m + 10500;
        M(ctx, CTX_IASetInputLayout, il);
        wr64(a, vb), wr32(a + 8, 16), wr32(a + 12, 0);
        M(ctx, CTX_IASetVertexBuffers, 0, 1, a, a + 8, a + 12);
        M(ctx, CTX_IASetPrimitiveTopology, 4 /* TRIANGLELIST */);
        M(ctx, CTX_VSSetShader, vs, 0, 0), M(ctx, CTX_PSSetShader, ps, 0, 0);
        wr64(a + 16, rtv);
        M(ctx, CTX_OMSetRenderTargets, 1, a + 16, 0);
        float vp[6] = {0, 0, 4, 4, 0, 1};
        memcpy(mem + 10600, vp, 24);
        M(ctx, CTX_RSSetViewports, 1, m + 10600);
        // (buffer, first constant, count; count 0: the 11.0 PSSetConstantBuffers) -> the pixel's RGBA8
        struct { uint64_t cb; uint32_t first, count, want; const char *what; } cases[] = {
            {0, 0, 32, 0xff0080ffu, "  range 0+32 reads constant 17"},
            {0, 0, 16, 0, "  range 0+16: constant 17 past it reads 0"},
            {0, 16, 16, 0, "  range 16+16: constant 33 past it reads 0"},
            {0, 0, 0, 0xff0080ffu, "  whole 32-constant buffer reads constant 17"},
            {1, 0, 0, 0, "  whole 16-constant buffer: constant 17 past its end reads 0"},
        };
        for (int k = 0; k < 5; k++) {
            wr64(a + 24, cases[k].cb ? cb16 : cb32), wr32(a + 32, cases[k].first), wr32(a + 36, cases[k].count);
            if (cases[k].count) M(ctx, CTX1_PSSetConstantBuffers1, 0, 1, a + 24, a + 32, a + 36);
            else M(ctx, CTX_PSSetConstantBuffers, 0, 1, a + 24);
            M(ctx, CTX_ClearRenderTargetView, rtv, m + 4000);  // blue: a skipped draw shows
            M(ctx, CTX_Draw, 3, 0);
            M(ctx, CTX_CopyResource, st, tex);
            M(ctx, CTX_Map, st, 0, 1, 0, m + 1024);
            px = rd64(m + 1024);
            CHECK(cases[k].what, px ? rd32(px) : 1, cases[k].want);
            M(ctx, CTX_Unmap, st, 0);
        }
        // the same buffer at a new offset between two draws in one encoder: draw() sets only the offset (F5(2)); the
        // second draw must read constant 16 + 17 = 33
        wr64(a + 24, cb48), wr32(a + 32, 0), wr32(a + 36, 32);
        M(ctx, CTX1_PSSetConstantBuffers1, 0, 1, a + 24, a + 32, a + 36);
        M(ctx, CTX_ClearRenderTargetView, rtv, m + 4000);
        M(ctx, CTX_Draw, 3, 0);
        wr32(a + 32, 16);
        M(ctx, CTX1_PSSetConstantBuffers1, 0, 1, a + 24, a + 32, a + 36);
        M(ctx, CTX_Draw, 3, 0);
        M(ctx, CTX_CopyResource, st, tex);
        M(ctx, CTX_Map, st, 0, 1, 0, m + 1024);
        px = rd64(m + 1024);
        CHECK("  same buffer, offset 0 then 16 constants: the second draw reads constant 33", px ? rd32(px) : 1, 0xff00ff00u);
        M(ctx, CTX_Unmap, st, 0);
        wr32(a + 32, 0), wr32(a + 36, 16), wr64(a + 24, cb32);
        M(ctx, CTX1_PSSetConstantBuffers1, 0, 1, a + 24, a + 32, a + 36);
        M(ctx, CTX1_PSGetConstantBuffers1, 0, 1, out, out2, out3);
        CHECK("PSGetConstantBuffers1 count (as set)", rd32(out3), 16);
        M0(rd64(out), RELEASE);
        M(ctx, CTX_PSSetConstantBuffers, 0, 1, m + 12000), M(ctx, CTX_IASetVertexBuffers, 0, 1, m + 12000, m + 12000, m + 12000);  // zeros
        M0(cb32, RELEASE), M0(cb16, RELEASE), M0(cb48, RELEASE), M0(vb, RELEASE), M0(il, RELEASE), M0(vs, RELEASE), M0(ps, RELEASE);
    }
    M0(ctx, CTX_Flush);
    M0(list, RELEASE), M0(dctx, RELEASE), M0(st, RELEASE), M0(rtv, RELEASE), M0(tex, RELEASE);

    printf("%d failure(s)\n", fails);
    // d3d11.m's own self-test (every vtable method has a body, private data, getters): at the next device creation; exits
    setenv("AS64MAC_COM_SELFTEST", "1", 1);
    fn("d3d11.dll", "D3D11CreateDevice", NA(0, 1, 0, 0, levels, 3, 7, out, out2, out3));
    return 1;  // not reached
}
