// D3D11 on Metal for as64.exe (x64, ported from ~/mow4mac/runtime/d3d11.m; the Metal side is unchanged).
// x64 differences: guest addresses are 64 bits (identity mapping: also host pointers), so the objects' header fields
// (device, host slot, resource...) are 8 bytes each; COM vtable slots are 8 bytes; the deferred-context record stream
// is in 64-bit words; the game's structs with pointers are laid out for x64 (D3D11_SUBRESOURCE_DATA 16 bytes,
// D3D11_MAPPED_SUBRESOURCE 16, D3D11_INPUT_ELEMENT_DESC 32, DXGI_SWAP_CHAIN_DESC 72); arguments come in
// rcx/rdx/r8/r9 + stack (host.h), a UINT argument's upper 32 bits are undefined (U(n)) and a FLOAT one is in xmm (F(n)).
// AS64 needs D3D 11.1 constant buffer offsetting (ID3D11DeviceContext1::*SetConstantBuffers1): the context's vtable
// carries the ID3D11DeviceContext1 methods, and draws bind constant buffers at their offsets (Ctx.cboff).
// Manual retain/release; Metal objects live as long as the process, per-frame ones go in an autorelease pool.
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/QuartzCore.h>
#import <MetalFX/MetalFX.h>
#import <AppKit/AppKit.h>
#include <mach/mach.h>
#include <time.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <dlfcn.h>
#import <ImageIO/ImageIO.h>

#include "com.h"
#include "dxbc_msl.h"
#include "user32.h"
#include "gdi.h"
typedef uint64_t G;  // a guest address (an object, a desc, an out pointer)
#define U(n) ((uint32_t)ARG(n))  // a UINT / INT argument: the upper half of its register is undefined
#define F(n) ARG_F32(n)          // a FLOAT argument (xmm0-3, or its stack slot)
#define heap_alloc(n) ((G)(uintptr_t)malloc(n))
#define heap_calloc(a, n) ((G)(uintptr_t)calloc((a), (n)))
#define heap_free(p) free((void *)(uintptr_t)(p))
#define host_ptr(p) ((void *)(uintptr_t)(p))
void SDL_GetWindowSizeInPixels(struct SDL_Window *, int *, int *);  // SDL.h isn't on this file's include path

static const char *const DEVICE_M[] = {"QueryInterface", "AddRef", "Release", "CreateBuffer", "CreateTexture1D",
    "CreateTexture2D", "CreateTexture3D", "CreateShaderResourceView", "CreateUnorderedAccessView",
    "CreateRenderTargetView", "CreateDepthStencilView", "CreateInputLayout", "CreateVertexShader",
    "CreateGeometryShader", "CreateGeometryShaderWithStreamOutput", "CreatePixelShader", "CreateHullShader",
    "CreateDomainShader", "CreateComputeShader", "CreateClassLinkage", "CreateBlendState", "CreateDepthStencilState",
    "CreateRasterizerState", "CreateSamplerState", "CreateQuery", "CreatePredicate", "CreateCounter",
    "CreateDeferredContext", "OpenSharedResource", "CheckFormatSupport", "CheckMultisampleQualityLevels",
    "CheckCounterInfo", "CheckCounter", "CheckFeatureSupport", "GetPrivateData", "SetPrivateData",
    "SetPrivateDataInterface", "GetFeatureLevel", "GetCreationFlags", "GetDeviceRemovedReason", "GetImmediateContext",
    "SetExceptionMode", "GetExceptionMode"};
static const char *const CONTEXT_M[] = {"QueryInterface", "AddRef", "Release", "GetDevice", "GetPrivateData",
    "SetPrivateData", "SetPrivateDataInterface", "VSSetConstantBuffers", "PSSetShaderResources", "PSSetShader",
    "PSSetSamplers", "VSSetShader", "DrawIndexed", "Draw", "Map", "Unmap", "PSSetConstantBuffers", "IASetInputLayout",
    "IASetVertexBuffers", "IASetIndexBuffer", "DrawIndexedInstanced", "DrawInstanced", "GSSetConstantBuffers",
    "GSSetShader", "IASetPrimitiveTopology", "VSSetShaderResources", "VSSetSamplers", "Begin", "End", "GetData",
    "SetPredication", "GSSetShaderResources", "GSSetSamplers", "OMSetRenderTargets",
    "OMSetRenderTargetsAndUnorderedAccessViews", "OMSetBlendState", "OMSetDepthStencilState", "SOSetTargets",
    "DrawAuto", "DrawIndexedInstancedIndirect", "DrawInstancedIndirect", "Dispatch", "DispatchIndirect", "RSSetState",
    "RSSetViewports", "RSSetScissorRects", "CopySubresourceRegion", "CopyResource", "UpdateSubresource",
    "CopyStructureCount", "ClearRenderTargetView", "ClearUnorderedAccessViewUint", "ClearUnorderedAccessViewFloat",
    "ClearDepthStencilView", "GenerateMips", "SetResourceMinLOD", "GetResourceMinLOD", "ResolveSubresource",
    "ExecuteCommandList", "HSSetShaderResources", "HSSetShader", "HSSetSamplers", "HSSetConstantBuffers",
    "DSSetShaderResources", "DSSetShader", "DSSetSamplers", "DSSetConstantBuffers", "CSSetShaderResources",
    "CSSetUnorderedAccessViews", "CSSetShader", "CSSetSamplers", "CSSetConstantBuffers", "VSGetConstantBuffers",
    "PSGetShaderResources", "PSGetShader", "PSGetSamplers", "VSGetShader", "PSGetConstantBuffers", "IAGetInputLayout",
    "IAGetVertexBuffers", "IAGetIndexBuffer", "GSGetConstantBuffers", "GSGetShader", "IAGetPrimitiveTopology",
    "VSGetShaderResources", "VSGetSamplers", "GetPredication", "GSGetShaderResources", "GSGetSamplers",
    "OMGetRenderTargets", "OMGetRenderTargetsAndUnorderedAccessViews", "OMGetBlendState", "OMGetDepthStencilState",
    "SOGetTargets", "RSGetState", "RSGetViewports", "RSGetScissorRects", "HSGetShaderResources", "HSGetShader",
    "HSGetSamplers", "HSGetConstantBuffers", "DSGetShaderResources", "DSGetShader", "DSGetSamplers",
    "DSGetConstantBuffers", "CSGetShaderResources", "CSGetUnorderedAccessViews", "CSGetShader", "CSGetSamplers",
    "CSGetConstantBuffers", "ClearState", "Flush", "GetType", "GetContextFlags", "FinishCommandList",
    // ID3D11DeviceContext1
    "CopySubresourceRegion1", "UpdateSubresource1", "DiscardResource", "DiscardView", "VSSetConstantBuffers1",
    "HSSetConstantBuffers1", "DSSetConstantBuffers1", "GSSetConstantBuffers1", "PSSetConstantBuffers1",
    "CSSetConstantBuffers1", "VSGetConstantBuffers1", "HSGetConstantBuffers1", "DSGetConstantBuffers1",
    "GSGetConstantBuffers1", "PSGetConstantBuffers1", "CSGetConstantBuffers1", "SwapDeviceContextState", "ClearView",
    "DiscardView1"};
static const char *const SWAPCHAIN_M[] = {"QueryInterface", "AddRef", "Release", "SetPrivateData",
    "SetPrivateDataInterface", "GetPrivateData", "GetParent", "GetDevice", "Present", "GetBuffer",
    "SetFullscreenState", "GetFullscreenState", "GetDesc", "ResizeBuffers", "ResizeTarget", "GetContainingOutput",
    "GetFrameStatistics", "GetLastPresentCount"};
// ID3D11Texture2D and ID3D11Buffer share this shape, as do the three view interfaces.
static const char *const RESOURCE_M[] = {"QueryInterface", "AddRef", "Release", "GetDevice", "GetPrivateData",
    "SetPrivateData", "SetPrivateDataInterface", "GetType", "SetEvictionPriority", "GetEvictionPriority", "GetDesc"};
static const char *const COMMANDLIST_M[] = {"QueryInterface", "AddRef", "Release", "GetDevice", "GetPrivateData",
    "SetPrivateData", "SetPrivateDataInterface", "GetContextFlags"};
static const char *const VIEW_M[] = {"QueryInterface", "AddRef", "Release", "GetDevice", "GetPrivateData",
    "SetPrivateData", "SetPrivateDataInterface", "GetResource", "GetDesc"};
#define N(a) ((int)(sizeof a / sizeof *a))
_Static_assert(N(DEVICE_M) == 43 && N(CONTEXT_M) == 115 + 19 && N(SWAPCHAIN_M) == 18, "d3d11.h / d3d11_1.h vtable sizes");

// DXGI_SWAP_CHAIN_DESC (x64, 72 bytes): BufferDesc @0 (Width, Height, RefreshRate, Format @16, ...), SampleDesc @28,
// BufferUsage @36, BufferCount @40, OutputWindow @48 (8 bytes), Windowed @56, SwapEffect @60, Flags @64.
enum { SCD_HWND = 48, SCD_WINDOWED = 56, SCD_FLAGS = 64 };
enum { FL_11_0 = 0xb000, FL_11_1 = 0xb100, SC_DESC_SIZE = 72, TEX2D_DESC_SIZE = 44, BUF_DESC_SIZE = 24 };
enum { BIND_RT = 0x20, BIND_DS = 0x40, BIND_UAV = 0x80, MISC_CUBE = 4 };
enum { USAGE_DYNAMIC = 2, USAGE_STAGING = 3 };

// Object layouts (all start { vt @0, ref @8 (com.h), device @16 }, then 8-byte fields):
//   device { .., context @16 }    context { .., device, Ctx index @24 }
//   swap chain { .., device, back buffer @24, DXGI_SWAP_CHAIN_DESC @32, layer @104 }
//   texture { .., device, host @24, D3D11_TEXTURE2D_DESC @32, Map shadow @80, last Map type @88, 1D/3D desc @96 }
//   buffer { .., device, host @24, D3D11_BUFFER_DESC @32, Map shadow @56, last Map type @64 }
//   view { .., device, resource @24, D3D11_*_VIEW_DESC @32 (Format first), cached Metal view @56, its type @64 }
// `host` indexes HOBJ, which holds the Metal object (+1 retained, released when the object is freed, see "freeing").
enum { O_DEV = 16, O_HOST = 24, O_DESC = 32, V_RES = 24, V_FMT = 32, V_VIEW = V_FMT + 24 /* SRV: Metal view, its type @+8 */ };
enum { D_CTX = 16, SC_DEV = 16, SC_BB = 24, SC_D = 32, SC_LAYER = SC_D + SC_DESC_SIZE };
enum { B_SHADOW = O_DESC + BUF_DESC_SIZE, B_MAPTYPE = B_SHADOW + 8, MAP_READ = 1, MAP_WRITE_DISCARD = 4, MAP_WRITE_NO_OVERWRITE = 5 };  // buffers: see Map
enum { T_SHADOW = O_DESC + 48, T_MAPTYPE = T_SHADOW + 8, T_ND = T_MAPTYPE + 8 };  // textures: see Map; T_ND: 1D/3D desc
static G DEVICE_VT, CONTEXT_VT, SWAPCHAIN_VT, TEXTURE2D_VT, BUFFER_VT, RTV_VT, SRV_VT, DSV_VT;
static G TEXTURE1D_VT, TEXTURE3D_VT, UAV_VT;  // 1D/3D textures keep a 2D desc at O_DESC (see CreateTexture1D)
static int is_tex(G o) { G vt = rd64(o); return vt == TEXTURE2D_VT || (vt && (vt == TEXTURE1D_VT || vt == TEXTURE3D_VT)); }
static id<MTLDevice> MDEV;
static uint32_t FEATURE_LEVEL = 0xb000;  // the device's (create_device)
static id<MTLCommandQueue> QUEUE;
// The immediate context records into its command buffer; a deferred context records on the CPU (Rec, see "deferred
// contexts") and ExecuteCommandList replays that on the immediate context. Per-context state lives in
// CTXS[context + C_CTX]. Draws go into one render encoder kept open while the render targets stay the same; anything else
// that records into the command buffer (cb()) ends it first.
// The D3D state holds guest object pointers without references (freeing waits until no context or record holds one).
typedef struct Ctx {
    id<MTLCommandBuffer> cb;
    id<MTLRenderCommandEncoder> enc;
    struct Rec *rec;   // deferred: the command list being recorded (NULL until the first command)
    struct Ctx *base;  // deferred: the state as the recorded commands leave it (what rec_state diffs against)
    G enc_rtv[8], enc_dsv;
    uint32_t enc_w, enc_h, enc_samples;  // what enc renders to
    uint32_t spec;  // enc's colour attachments with a guessed resolve target (storeAction decided at end_enc, see "resolves")
    // What draw() last set on enc, so unchanged state is not set again; all 0xff (matches nothing) for a new encoder.
    // Only draw() sets state on enc. Pointers compare safely: the encoder retains what it was given.
    struct EncState {
        void *pipe, *dss, *vb[31], *fb[31], *vt[128], *ft[128], *vsm[16], *fsm[16];
        NSUInteger vboff[31], fboff[31];
        uint32_t cull, wind, fill, clip, sref, nvp;
        float bias[3], blendc[4], fix[8];
        MTLScissorRect sr;
        MTLViewport vp[16];
    } es;
    // Clears not yet encoded (immediate context, see "clears"): the next pass that renders to the view loads with them.
    struct Pend { G view; uint32_t dsv, fl, stencil; float c[4]; } pend[8];
    uint32_t npend;
    // Bound but never executed (no GS/HS/DS/CS, UAVs, stream out or predication here): kept for the Get* methods.
    // Not recorded by deferred contexts. [0..3] = GS, HS, DS, CS.
    struct Ext { struct { G sh, cbuf[14], srv[128], samp[16]; } st[4]; G cs_uav[8], om_uav[8], so[4], pred; uint32_t so_off[4], pred_value, sample_mask; } ext;
    G q_active;  // the occlusion query between Begin and End (its draws count samples), or 0
    // D3D state from here on (ClearState zeroes it)
    G vs, ps, il, ib, blend, dss, rs;  // (8-aligned 64-bit words from here: rec_state diffs words)
    uint32_t topo, ib_fmt, ib_off, stencil_ref, nvp, nsc;
    float blend_factor[4];
    G vb[16];
    uint32_t vb_stride[16], vb_off[16];
    G cbuf[2][14], srv[2][128], samp[2][16];  // [0] vertex, [1] pixel stage
    uint32_t cboff[2][14];  // the bound constant buffer's offset in bytes (D3D 11.1 *SetConstantBuffers1)
    uint32_t cbcnt[2][14];  // its range in bytes (NumConstants * 16); 0: the whole buffer (*SetConstantBuffers)
    G rtv[8], dsv;
    float vp[16][6];
    int32_t sc[16][4];
} Ctx;
#define CTX_STATE offsetof(Ctx, vs)
static Ctx CTXS[64];
static uint32_t NCTX;
enum { C_CTX = 24 };
static G COMMANDLIST_VT;
static int PRESENTS, DLOG_AT = -1;  // DEBUG draw log: DLOG_AT, the present AS64MAC_DRAW_LOG_SECONDS picked

enum { PIPE_N = 1 << 17 };  // pipeline cache slots (exits at 3/4 full)
static uint32_t NPIPE;
static id HOBJ[1 << 20];  // an 8v8 mission holds ~105k after loading (2026-11-17); 1<<18 left 2.5x headroom
static uint32_t NHOBJ = 1, HFREE[1 << 20], NHFREE;  // 0 = none; HFREE: slots given back by hfree
static pthread_mutex_t HLOCK = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t OBJ_LOCK = PTHREAD_MUTEX_INITIALIZER;  // view caches in views, QCB: shared by all contexts
// What each slot holds, for [perf]'s live counts and bytes per kind (TODO 65/75: runtime leak or the game's own objects).
// Bytes: allocatedSize when made (textures, buffers; a renamed buffer's versions have its size), the length of a host
// shadow; views share their texture's memory (0).
enum { HK_OTHER, HK_TEX, HK_RT, HK_BUF, HK_VIEW, HK_SHADOW, HK_NKIND };
static const char *const HK_NAME[HK_NKIND] = {"other", "textures", "render targets", "buffers", "views", "host shadows"};
static uint8_t HKIND[1 << 20];
static uint64_t HBYTES[1 << 20];
static _Atomic int64_t HK_COUNT[HK_NKIND], HK_BYTES[HK_NKIND];
static uint32_t hput_k(id o, int kind, uint64_t bytes) {
    pthread_mutex_lock(&HLOCK);
    uint32_t i = NHFREE ? HFREE[--NHFREE] : NHOBJ++;
    pthread_mutex_unlock(&HLOCK);
    if (i >= N(HOBJ)) { fprintf(stderr, "[d3d11] host object table full\n"); exit(9); }
    HOBJ[i] = o, HKIND[i] = (uint8_t)kind, HBYTES[i] = bytes;
    HK_COUNT[kind]++, HK_BYTES[kind] += (int64_t)bytes;
    return i;
}
static uint32_t hput(id o) { return hput_k(o, HK_OTHER, 0); }
static void hfree(uint32_t i) {  // releases the slot's object; command buffers using it keep their own reference
    if (!i) return;
    id o = HOBJ[i];
    HOBJ[i] = nil;
    [o release];
    HK_COUNT[HKIND[i]]--, HK_BYTES[HKIND[i]] -= (int64_t)HBYTES[i];
    HKIND[i] = HK_OTHER, HBYTES[i] = 0;
    pthread_mutex_lock(&HLOCK);
    HFREE[NHFREE++] = i;
    pthread_mutex_unlock(&HLOCK);
}
static void own_release(G vt);  // see "freeing"
static void sweep_dead(void);
static void make_defaults(void);
static void com_selftest(CPU *c, G dev, G ctx);
static id<MTLTexture> tex_of(G res) { return res ? HOBJ[rd64(res + O_HOST)] : nil; }
static Ctx *ctx_of(G ctx) { return &CTXS[rd64(ctx + C_CTX)]; }
static __thread int PT_OPEN = -1;  // DEBUG AS64MAC_PASS_TIMING: this thread's open timed pass (PT_SEQ index)
static void end_enc(Ctx *x) {
    if (!x->enc) return;
    for (int i = 0; i < 8; i++)  // no resolve came for the guessed attachments: plain store
        if (x->spec >> i & 1) [x->enc setColorStoreAction:MTLStoreActionStore atIndex:i];
    x->spec = 0;
    [x->enc endEncoding]; [x->enc release]; x->enc = nil;
    PT_OPEN = -1;
}
static id<MTLCommandBuffer> raw_cb(Ctx *x) {
    if (!x->cb) @autoreleasepool { x->cb = [[QUEUE commandBuffer] retain]; }  // callers outside a pool (End, Map) would leak it
    return x->cb;
}
// The context's command buffer for a new encoder of the caller's own (the open render encoder is ended).
// Per-present counters for the log line in Present (perf): draw passes opened, draw passes broken by another encoder
// (uploads, copies, clears), command buffers committed, and their summed GPU time.
static _Atomic uint32_t ST_PASS, ST_BREAK, ST_CB, ST_DRAWS, ST_PASS_ALL;  // (ST_DRAWS, ST_PASS_ALL: never reset, [perf]; ST_PASS is
// reset every 900 presents by the Present log, so [perf]'s 10 s difference of it was wrong: 1..29 passes/frame)
static _Atomic uint32_t ST_SHOWN, ST_DROPPED;  // drawables shown / dropped, [perf]
static _Atomic uint32_t ST_TMAP, ST_TDIFF, ST_TMAP_W, ST_TMAP_H;  // texture writes >= 512 wide, Map or UpdateSubresource (video frames, TODO 77) and the last size, [perf]
static _Atomic uint32_t DRAW_THREAD;  // Mach port of the thread that draws (sampled; [perf] marks it "(draws)")
static double PIPE_MS, PIPE_WORST, SH_WAIT_MS;  // SH_WAIT_MS: draws waiting for shader compiles; pipeline creation time so far (the [d3d11] tables line; under PIPE_LOCK)
static _Atomic uint64_t ST_GPU_US, ST_GPU_BUSY_US, GPU_BUSY_TOTAL_US;  // summed command buffer GPU time; union of their intervals (TOTAL: never reset, FPS counter and [perf])
static _Atomic uint32_t FRAME_LATENCY = 3;  // IDXGIDevice1::SetMaximumFrameLatency (Windows' default 3; AS64 sets r_maxFrameLatency, 1)
static _Atomic uint32_t GPU_DONE;  // the last Present whose command buffer completed (buffer pool, see buf_rename)
static void commit_cb(id<MTLCommandBuffer> b) {
    ST_CB++;
    [b addCompletedHandler:^(id<MTLCommandBuffer> d) {
        static double last_end;  // completion handlers run in commit order on one queue
        if (d.GPUEndTime > d.GPUStartTime) {
            ST_GPU_US += (uint64_t)((d.GPUEndTime - d.GPUStartTime) * 1e6);
            double s0 = d.GPUStartTime > last_end ? d.GPUStartTime : last_end;
            if (d.GPUEndTime > s0) ST_GPU_BUSY_US += (uint64_t)((d.GPUEndTime - s0) * 1e6), GPU_BUSY_TOTAL_US += (uint64_t)((d.GPUEndTime - s0) * 1e6), last_end = d.GPUEndTime;
        }
    }];
    [b commit];
}
// Why a render pass was ended (per-present counts in the Present log): cbw(ctx, WHY_x) instead of cb(ctx).
enum { WHY_OTHER, WHY_CLEAR, WHY_PRESENT, WHY_UPD_BUF, WHY_UPD_TEX, WHY_COPY, WHY_RESOLVE, WHY_MAPREAD, WHY_UNMAP_TEX,
       WHY_UNMAP_BUF, WHY_FOLD, NWHY };
static const char *const WHY_NAME[NWHY] = {"other", "clear", "present", "UpdateSubresource buffer", "UpdateSubresource texture",
                                            "copy", "resolve", "Map read", "Unmap texture", "Unmap buffer", "resolve folded"};
// DEBUG AS64MAC_PASS_TIMING=<present>: GPU time of every draw pass in the 10 presents from that one (stage-boundary
// counters, start of vertex .. end of fragment), printed per render-target shape 30 presents later.
enum { PT_FRAMES = 10, PT_MAX = 2048 };
static id<MTLCounterSampleBuffer> PT_BUF;
static _Atomic uint32_t PT_N;
static struct { uint32_t w, h, samples, fmt, nrt, depth; } PT_PASS[PT_MAX];
static struct { uint32_t present, tex, cload, dload, cstore, dstore, why, dtex, rtv, dsv; } PT_SEQ[PT_MAX];  // the passes in order (printed for the first present)
int pt_presents(void);
static int pt_from(void) { static int at = -1; if (at < 0) at = getenv("AS64MAC_PASS_TIMING") ? atoi(getenv("AS64MAC_PASS_TIMING")) : 0; return at; }
static void pt_attach(MTLRenderPassDescriptor *rp, uint64_t rtv, uint64_t dsv) {
    int at = pt_from(), p = pt_presents();
    if (!at || p < at || p >= at + PT_FRAMES) return;
    if (!PT_BUF) {
        static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
        pthread_mutex_lock(&m);
        if (!PT_BUF && [MDEV supportsCounterSampling:MTLCounterSamplingPointAtStageBoundary])
            for (id<MTLCounterSet> cs in MDEV.counterSets)
                if ([cs.name isEqualToString:MTLCommonCounterSetTimestamp]) {
                    MTLCounterSampleBufferDescriptor *d = [MTLCounterSampleBufferDescriptor new];
                    d.counterSet = cs, d.storageMode = MTLStorageModeShared, d.sampleCount = PT_MAX * 2;
                    PT_BUF = [MDEV newCounterSampleBufferWithDescriptor:d error:nil];
                }
        pthread_mutex_unlock(&m);
        if (!PT_BUF) return;
    }
    uint32_t i = PT_N++;
    if (i >= PT_MAX) return;
    MTLRenderPassAttachmentDescriptor *a = rp.colorAttachments[0].texture ? rp.colorAttachments[0] : rp.depthAttachment;
    PT_PASS[i].w = (uint32_t)a.texture.width >> a.level, PT_PASS[i].h = (uint32_t)a.texture.height >> a.level;
    PT_PASS[i].samples = (uint32_t)a.texture.sampleCount, PT_PASS[i].fmt = (uint32_t)a.texture.pixelFormat;
    for (int k = 0; k < 8; k++) PT_PASS[i].nrt += rp.colorAttachments[k].texture != nil;
    PT_PASS[i].depth = rp.depthAttachment.texture != nil;
    PT_SEQ[i].present = (uint32_t)p, PT_SEQ[i].tex = (uint32_t)((uintptr_t)a.texture >> 4), PT_SEQ[i].why = ~0u;
    PT_SEQ[i].cload = rp.colorAttachments[0].texture ? (uint32_t)rp.colorAttachments[0].loadAction : 9;
    PT_SEQ[i].dload = rp.depthAttachment.texture ? (uint32_t)rp.depthAttachment.loadAction : 9;
    PT_SEQ[i].cstore = rp.colorAttachments[0].texture ? (uint32_t)rp.colorAttachments[0].storeAction : 9;
    PT_SEQ[i].dstore = rp.depthAttachment.texture ? (uint32_t)rp.depthAttachment.storeAction : 9;
    PT_SEQ[i].dtex = (uint32_t)((uintptr_t)rp.depthAttachment.texture >> 4), PT_SEQ[i].rtv = (uint32_t)rtv, PT_SEQ[i].dsv = (uint32_t)dsv;
    PT_OPEN = (int)i;
    MTLRenderPassSampleBufferAttachmentDescriptor *s = rp.sampleBufferAttachments[0];
    s.sampleBuffer = PT_BUF;
    s.startOfVertexSampleIndex = i * 2, s.endOfVertexSampleIndex = MTLCounterDontSample;
    s.startOfFragmentSampleIndex = MTLCounterDontSample, s.endOfFragmentSampleIndex = i * 2 + 1;
}
static void pt_report(int presents) {
    int at = pt_from();
    if (!at || presents != at + PT_FRAMES + 30 || !PT_BUF) return;
    uint32_t n = PT_N < PT_MAX ? PT_N : PT_MAX;
    NSData *d = [PT_BUF resolveCounterRange:NSMakeRange(0, n * 2)];
    if (!d) { fprintf(stderr, "[d3d11] pass timing: resolve failed\n"); return; }
    const MTLCounterResultTimestamp *t = d.bytes;
    struct { uint32_t w, h, samples, fmt, nrt, depth, count; double ms; } g[64]; int ng = 0; double total = 0;
    // Passes overlap on the GPU (and a started pass may wait for the one before), so each pass is charged only the
    // part of its span past the latest end seen so far, in start order: the charges sum to the GPU's busy time.
    static uint32_t ord[PT_MAX];
    for (uint32_t i = 0; i < n; i++) ord[i] = i;
    for (uint32_t i = 1; i < n; i++)  // insertion sort by start; n <= 2048, once
        for (uint32_t j = i; j > 0 && t[ord[j] * 2].timestamp < t[ord[j - 1] * 2].timestamp; j--) { uint32_t o = ord[j]; ord[j] = ord[j - 1], ord[j - 1] = o; }
    uint64_t latest = 0;
    double span = 0;
    for (uint32_t k = 0; k < n; k++) {
        uint32_t i = ord[k];
        if (t[i * 2].timestamp == MTLCounterErrorValue || t[i * 2 + 1].timestamp == MTLCounterErrorValue || t[i * 2 + 1].timestamp < t[i * 2].timestamp) continue;
        uint64_t s0 = t[i * 2].timestamp > latest ? t[i * 2].timestamp : latest;
        double ms = t[i * 2 + 1].timestamp > s0 ? (t[i * 2 + 1].timestamp - s0) / 1e6 : 0;  // Apple GPUs: timestamps in ns
        if (t[i * 2 + 1].timestamp > latest) latest = t[i * 2 + 1].timestamp;
        span += (t[i * 2 + 1].timestamp - t[i * 2].timestamp) / 1e6;
        int j = 0;
        while (j < ng && memcmp(&g[j], &PT_PASS[i], sizeof PT_PASS[i])) j++;
        if (j == ng) { if (ng == 64) continue; memcpy(&g[ng], &PT_PASS[i], sizeof PT_PASS[i]); g[ng].count = 0, g[ng].ms = 0; ng++; }
        g[j].count++, g[j].ms += ms, total += ms;
    }
    fprintf(stderr, "[d3d11] pass timing over %d presents: %u passes, %.2f ms busy per present (raw spans %.2f ms)\n", PT_FRAMES, n, total / PT_FRAMES, span / PT_FRAMES);
    for (int j = 0; j < ng; j++)
        fprintf(stderr, "[d3d11]   %ux%u x%u fmt %u rts %u depth %u: %.1f passes, %.2f ms per present\n", g[j].w, g[j].h, g[j].samples, g[j].fmt, g[j].nrt, g[j].depth, g[j].count / (double)PT_FRAMES, g[j].ms / PT_FRAMES);
    // load: 0 DontCare 1 Load 2 Clear; store: 0 DontCare 1 Store 2 MultisampleResolve 3 StoreAndMultisampleResolve 4 Unknown
    // (decided when the pass ends: fold_resolve); dtex: depth target id; rtv/dsv: the guest views (low 32 bits)
    // (9: no attachment); ended by: the WHY_NAME of the encoder that broke it, "-" for a target switch / present
    fprintf(stderr, "[d3d11] pass order in present %d (tex: target id; c/d: colour/depth load>store):\n", at);
    for (uint32_t i = 0; i < n; i++) {
        if (PT_SEQ[i].present != (uint32_t)at) continue;
        uint64_t a0 = t[i * 2].timestamp, a1 = t[i * 2 + 1].timestamp;
        fprintf(stderr, "[d3d11]   #%u %ux%u x%u fmt %u rts %u tex %05x c %u>%u d %u>%u dtex %05x rtv %08x dsv %08x ended by %s, %.2f ms span\n", i, PT_PASS[i].w,
                PT_PASS[i].h, PT_PASS[i].samples, PT_PASS[i].fmt, PT_PASS[i].nrt, PT_SEQ[i].tex & 0xfffff, PT_SEQ[i].cload,
                PT_SEQ[i].cstore, PT_SEQ[i].dload, PT_SEQ[i].dstore, PT_SEQ[i].dtex & 0xfffff, PT_SEQ[i].rtv, PT_SEQ[i].dsv,
                PT_SEQ[i].why < NWHY ? WHY_NAME[PT_SEQ[i].why] : "-",
                a1 > a0 && a0 != MTLCounterErrorValue ? (a1 - a0) / 1e6 : 0.0);
    }
}
static _Atomic uint32_t ST_WHY[NWHY];
static __thread int BREAK_WHY;
#define cbw(ctx, why) (BREAK_WHY = (why), cb(ctx))
static void flush_clears(Ctx *x, MTLRenderPassDescriptor *rp);
static int fold_resolve(Ctx *x, id<MTLTexture> src, id<MTLTexture> d, uint32_t lvl, uint32_t sl, G dres);
static void spec_new_frame(void);
static void dc_pass(MTLRenderPassDescriptor *rp, int guess), dc_touch(id<MTLTexture> t), dc_new_frame(void);  // see "depth not stored"
static id<MTLCommandBuffer> cb(G ctx) {
    Ctx *x = ctx_of(ctx);
    if (x->enc) ST_BREAK++, ST_WHY[BREAK_WHY]++, PT_OPEN >= 0 && PT_OPEN < PT_MAX ? (void)(PT_SEQ[PT_OPEN].why = (uint32_t)BREAK_WHY) : (void)0;
    BREAK_WHY = WHY_OTHER;
    end_enc(x);
    flush_clears(x, nil);  // the caller's encoder may read what they clear
    return raw_cb(x);
}
static void flush(G ctx) {
    Ctx *x = ctx_of(ctx);
    end_enc(x);
    flush_clears(x, nil);
    if (x->cb) { commit_cb(x->cb); [x->cb release]; x->cb = nil; }
}
static void reset_state(Ctx *x) {  // D3D's defaults (ClearState)
    memset((char *)x + CTX_STATE, 0, sizeof *x - CTX_STATE);
    memset(&x->ext, 0, sizeof x->ext), x->ext.sample_mask = 0xffffffffu;
    for (int i = 0; i < 4; i++) x->blend_factor[i] = 1;
}
static G new_context(G dev) {
    uint32_t i = __atomic_fetch_add(&NCTX, 1, __ATOMIC_SEQ_CST);  // deferred contexts can be made on any thread
    if (i >= N(CTXS)) { fprintf(stderr, "[d3d11] too many contexts\n"); exit(9); }
    G ctx = com_new(CONTEXT_VT, 32);
    wr64(ctx + O_DEV, dev), wr64(ctx + C_CTX, i);
    reset_state(&CTXS[i]);
    return ctx;
}

// ---- deferred contexts ---------------------------------------------------------------------------------------
// A deferred context records its commands on the CPU into a Rec, a stream of 64-bit words: before each draw the
// state words of its Ctx that changed since the last recorded draw (OP_STATE: index, value pairs), then each command
// with its arguments, data the game passes by pointer (upload bytes, boxes, clear colours) copied in. FinishCommandList
// hands the Rec to the command list; ExecuteCommandList replays it on the immediate context through the same
// functions (replay), so resources resolve to their versions at execution (D3D semantics: buffers can be renamed)
// and the draws join the immediate context's open render pass. A Rec holds a reference on every resource, view, query
// and command list it names (rec_hold), dropped when it is freed: what it replays stays alive as long as it does.
enum { OP_STATE, OP_DRAW, OP_CLEAR_RTV, OP_CLEAR_DSV, OP_UPDATE, OP_BUFWRITE, OP_COPY, OP_COPYRES, OP_RESOLVE,
       OP_BEGIN, OP_END, OP_EXEC, OP_GENMIPS };
typedef struct Rec {
    uint64_t *w;
    uint32_t n, cap;  // words
    struct { G res, blk; } *map;  // buffers Mapped while recording: their guest blocks (see Map)
    uint32_t nmap;
    G *held;
    uint32_t nheld, capheld;  // objects referenced (rec_hold)
} Rec;
static int deferred(G ctx) { return rd64(ctx + C_CTX) != 0; }
static Rec *rec_of(Ctx *x) {
    if (!x->rec) x->rec = calloc(1, sizeof *x->rec);
    return x->rec;
}
static G Query_VT, Predicate_VT;
static void release_obj(G o);
static int own_vt(G o) {  // objects with D3D11::Release (freed when unreferenced, see "freeing")
    G vt = rd64(o);
    return is_tex(o) || vt == BUFFER_VT || vt == RTV_VT || vt == SRV_VT || vt == DSV_VT || vt == COMMANDLIST_VT || (vt && (vt == Query_VT || vt == UAV_VT || vt == Predicate_VT));
}
static void rec_hold(Ctx *x, G o) {
    if (!o || !own_vt(o)) return;  // state objects and shaders are never freed
    Rec *r = rec_of(x);
    if (r->nheld && r->held[r->nheld - 1] == o) return;
    if (r->nheld == r->capheld) r->held = realloc(r->held, (r->capheld = r->capheld ? 2 * r->capheld : 64) * sizeof *r->held);
    com_addref(o);
    r->held[r->nheld++] = o;
}
// Appends command op with nargs argument words and nbytes of data after them; returns the argument words.
static uint64_t *rec_op(Ctx *x, uint32_t op, uint32_t nargs, uint32_t nbytes) {
    Rec *r = rec_of(x);
    uint32_t need = r->n + 1 + nargs + (nbytes + 7) / 8;
    if (need > r->cap) r->w = realloc(r->w, (r->cap = need * 2 > 4096 ? need * 2 : 4096) * 8);
    uint64_t *p = r->w + r->n;
    r->n = need;
    *p = op;
    return p + 1;
}
static int obj_word(uint32_t i) {  // state word i holds a resource or view pointer
#define IN(f) (i >= offsetof(Ctx, f) / 8 && i < (offsetof(Ctx, f) + sizeof ((Ctx *)0)->f) / 8)
    return IN(ib) || IN(vb) || IN(cbuf) || IN(srv) || IN(rtv) || IN(dsv);
#undef IN
}
static void rec_state(Ctx *x) {  // OP_STATE with the state words that differ from x->base
    if (!x->base) reset_state(x->base = malloc(sizeof *x->base));
    uint64_t *a = (uint64_t *)x, *b = (uint64_t *)x->base;
    uint32_t n = 0;
    for (uint32_t i = CTX_STATE / 8; i < sizeof *x / 8; i++) n += a[i] != b[i];
    if (!n) return;
    uint64_t *p = rec_op(x, OP_STATE, 1 + 2 * n, 0);
    *p++ = n;
    for (uint32_t i = CTX_STATE / 8; i < sizeof *x / 8; i++)
        if (a[i] != b[i]) {
            *p++ = i, *p++ = b[i] = a[i];
            if (obj_word(i)) rec_hold(x, a[i]);
        }
}
static void rec_unmaps(Rec *r) {  // the Map blocks: their data is in the record by now
    for (uint32_t i = 0; r && i < r->nmap; i++) heap_free(r->map[i].blk);
    if (r) free(r->map), r->map = NULL, r->nmap = 0;
}
static void rec_free(Rec *r) {
    if (!r) return;
    rec_unmaps(r);
    for (uint32_t i = 0; i < r->nheld; i++) release_obj(r->held[i]);
    free(r->held), free(r->w), free(r);
}

static void out_obj(G out, G o) { if (out) { com_addref(o); wr64(out, o); } }

// DXGI_FORMAT -> Metal. Typeless depth formats (the game's depth textures that are also sampled) become the
// depth format when bound as depth-stencil. Invalid (logged once per format) for formats not mapped: creating a
// texture or view with one fails with E_INVALIDARG.
static MTLPixelFormat mtl_format(uint32_t f, uint32_t bind) {
    int ds = (bind & BIND_DS) != 0;
    switch (f) {
    case 1: case 2: return MTLPixelFormatRGBA32Float;
    case 3: return MTLPixelFormatRGBA32Uint;
    case 4: return MTLPixelFormatRGBA32Sint;
    case 9: case 10: return MTLPixelFormatRGBA16Float;
    case 11: return MTLPixelFormatRGBA16Unorm;
    case 12: return MTLPixelFormatRGBA16Uint;
    case 13: return MTLPixelFormatRGBA16Snorm;
    case 14: return MTLPixelFormatRGBA16Sint;
    case 15: case 16: return MTLPixelFormatRG32Float;
    case 17: return MTLPixelFormatRG32Uint;
    case 18: return MTLPixelFormatRG32Sint;
    case 19: case 20: case 21: return MTLPixelFormatDepth32Float_Stencil8;  // R32G8X24 family
    case 22: case 47: return MTLPixelFormatX32_Stencil8;  // the stencil of a depth-stencil texture, as an SRV
    case 23: case 24: return MTLPixelFormatRGB10A2Unorm;
    case 25: return MTLPixelFormatRGB10A2Uint;
    case 26: return MTLPixelFormatRG11B10Float;
    case 27: case 28: return MTLPixelFormatRGBA8Unorm;
    case 29: return MTLPixelFormatRGBA8Unorm_sRGB;
    case 30: return MTLPixelFormatRGBA8Uint;
    case 31: return MTLPixelFormatRGBA8Snorm;
    case 32: return MTLPixelFormatRGBA8Sint;
    case 33: case 34: return MTLPixelFormatRG16Float;
    case 35: return MTLPixelFormatRG16Unorm;
    case 36: return MTLPixelFormatRG16Uint;
    case 37: return MTLPixelFormatRG16Snorm;
    case 38: return MTLPixelFormatRG16Sint;
    case 39: return ds ? MTLPixelFormatDepth32Float : MTLPixelFormatR32Float;  // R32_TYPELESS
    case 40: return MTLPixelFormatDepth32Float;
    case 41: return MTLPixelFormatR32Float;
    case 42: return MTLPixelFormatR32Uint;
    case 43: return MTLPixelFormatR32Sint;
    case 44: case 45: case 46: return MTLPixelFormatDepth32Float_Stencil8;  // no D24S8 on Apple GPUs
    case 48: case 49: return MTLPixelFormatRG8Unorm;
    case 50: return MTLPixelFormatRG8Uint;
    case 51: return MTLPixelFormatRG8Snorm;
    case 52: return MTLPixelFormatRG8Sint;
    case 53: return ds ? MTLPixelFormatDepth16Unorm : MTLPixelFormatR16Unorm;  // R16_TYPELESS
    case 54: return MTLPixelFormatR16Float;
    case 55: return MTLPixelFormatDepth16Unorm;
    case 56: return MTLPixelFormatR16Unorm;
    case 57: return MTLPixelFormatR16Uint;
    case 58: return MTLPixelFormatR16Snorm;
    case 59: return MTLPixelFormatR16Sint;
    case 60: case 61: return MTLPixelFormatR8Unorm;
    case 62: return MTLPixelFormatR8Uint;
    case 63: return MTLPixelFormatR8Snorm;
    case 64: return MTLPixelFormatR8Sint;
    case 65: return MTLPixelFormatA8Unorm;
    case 67: return MTLPixelFormatRGB9E5Float;
    case 70: case 71: return MTLPixelFormatBC1_RGBA;
    case 72: return MTLPixelFormatBC1_RGBA_sRGB;
    case 73: case 74: return MTLPixelFormatBC2_RGBA;
    case 75: return MTLPixelFormatBC2_RGBA_sRGB;
    case 76: case 77: return MTLPixelFormatBC3_RGBA;
    case 78: return MTLPixelFormatBC3_RGBA_sRGB;
    case 79: case 80: return MTLPixelFormatBC4_RUnorm;
    case 82: case 83: return MTLPixelFormatBC5_RGUnorm;
    case 85: return MTLPixelFormatB5G6R5Unorm;
    case 86: return MTLPixelFormatBGR5A1Unorm;
    case 87: case 88: case 90: return MTLPixelFormatBGRA8Unorm;  // B8G8R8X8: alpha reads back as stored
    case 91: case 93: return MTLPixelFormatBGRA8Unorm_sRGB;
    case 94: case 95: return MTLPixelFormatBC6H_RGBUfloat;
    case 96: return MTLPixelFormatBC6H_RGBFloat;
    case 97: case 98: return MTLPixelFormatBC7_RGBAUnorm;
    case 99: return MTLPixelFormatBC7_RGBAUnorm_sRGB;
    }
    static uint8_t logged[256];
    if (!logged[f & 255]++) fprintf(stderr, "[d3d11] DXGI_FORMAT %u: no Metal format yet, creation fails\n", f);
    return MTLPixelFormatInvalid;
}
static int is_bc(MTLPixelFormat f) { return f >= MTLPixelFormatBC1_RGBA && f <= MTLPixelFormatBC7_RGBAUnorm_sRGB; }
static int has_stencil(MTLPixelFormat f) { return f == MTLPixelFormatDepth32Float_Stencil8; }
static int is_depth(MTLPixelFormat f) {
    return f == MTLPixelFormatDepth32Float || f == MTLPixelFormatDepth16Unorm || has_stencil(f);
}

// D3D11_TEXTURE2D_DESC: Width @0, Height @4, MipLevels @8, ArraySize @12, Format @16, SampleDesc{Count, Quality}
// @20, Usage @28, BindFlags @32, CPUAccessFlags @36, MiscFlags @40.
// DEBUG: AS64MAC_DRAW_LOG file (see dlog_draw)
static FILE *dbgf(void) {
    static FILE *f; static int tried;
    if (!tried++ && getenv("AS64MAC_DRAW_LOG")) f = fopen(getenv("AS64MAC_DRAW_LOG"), "w");
    return f;
}
// depth > 1: a 3D texture (desc is the 2D form, see CreateTexture3D); vt: the object's interface.
static G new_texture(G dev, G desc, G init, uint32_t depth, G vt) {
    uint32_t w = rd32(desc), h = rd32(desc + 4), mips = rd32(desc + 8), arr = rd32(desc + 12), fmt = rd32(desc + 16);
    uint32_t samples = rd32(desc + 20), usage = rd32(desc + 28), bind = rd32(desc + 32), misc = rd32(desc + 40);
    if (!mips) { mips = 1; for (uint32_t s = w > h ? (w > depth ? w : depth) : (h > depth ? h : depth); s > 1; s >>= 1) mips++; }
    if (!arr) arr = 1;
    MTLPixelFormat pf = mtl_format(fmt, bind);
    if (pf == MTLPixelFormatInvalid) return 0;
    MTLTextureDescriptor *td = [[MTLTextureDescriptor new] autorelease];
    td.pixelFormat = pf, td.width = w, td.height = h, td.mipmapLevelCount = mips;
    if (samples > 1) td.textureType = MTLTextureType2DMultisample, td.sampleCount = samples;
    else if (misc & MISC_CUBE) td.textureType = arr > 6 ? MTLTextureTypeCubeArray : MTLTextureTypeCube, td.arrayLength = arr / 6;
    else if (arr > 1) td.textureType = MTLTextureType2DArray, td.arrayLength = arr;
    if (depth > 1) td.textureType = MTLTextureType3D, td.depth = depth;
    // Views in another pixel format (or swizzled) need PixelFormatView, which can cost lossless compression: only
    // typeless and sRGB formats get them (D3D11 views of a typed resource have its format), depth-stencil (stencil
    // SRVs), and B8G8R8X8 (alpha-one swizzle, srv_tex).
    static const uint8_t VIEWED[] = {1, 9, 15, 19, 20, 21, 22, 23, 27, 29, 33, 39, 44, 45, 46, 47, 48, 53, 60, 70, 72, 73,
                                     75, 76, 78, 79, 82, 88, 90, 91, 92, 93, 94, 97, 99};
    int viewed = is_depth(pf);
    for (int i = 0; i < N(VIEWED); i++) viewed |= fmt == VIEWED[i];
    td.usage = MTLTextureUsageShaderRead | (viewed ? MTLTextureUsagePixelFormatView : 0);
    if (bind & (BIND_RT | BIND_DS)) td.usage |= MTLTextureUsageRenderTarget;
    if (bind & BIND_UAV) td.usage |= MTLTextureUsageShaderWrite;
    // Render targets live in Private memory (P8: Shared costs Apple GPUs lossless compression; D3D can't Map them).
    // shortcut: other textures are Shared so replaceRegion works (initial data, Map); blit uploads if those show up.
    td.storageMode = is_depth(pf) || samples > 1 || ((bind & BIND_RT) && !init) ? MTLStorageModePrivate : MTLStorageModeShared;
    id<MTLTexture> t = [MDEV newTextureWithDescriptor:td];
    if (!t) { fprintf(stderr, "[d3d11] newTexture %ux%ux%u fmt %u failed\n", w, h, depth, fmt); return 0; }
    if (init) {  // D3D11_SUBRESOURCE_DATA (x64, 16 bytes) { pSysMem, SysMemPitch @8, SysMemSlicePitch @12 } per (slice, mip)
        if (td.storageMode != MTLStorageModeShared) { fprintf(stderr, "[d3d11] initial data for a Private texture\n"); exit(9); }
        for (uint32_t a = 0; a < arr; a++)
            for (uint32_t m = 0; m < mips; m++) {
                G sd = init + 16 * (uint64_t)(a * mips + m);
                uint32_t mw = w >> m ? w >> m : 1, mh = h >> m ? h >> m : 1, md = depth >> m ? depth >> m : 1;
                if (!rd64(sd)) continue;
                [t replaceRegion:MTLRegionMake3D(0, 0, 0, mw, mh, md) mipmapLevel:m slice:a withBytes:P(rd64(sd))
                      bytesPerRow:is_bc(pf) || rd32(sd + 8) ? rd32(sd + 8) : 0 bytesPerImage:depth > 1 ? rd32(sd + 12) : 0];
            }
    }
    (void)usage;
    G o = com_new(vt, T_ND + 40);  // + Map shadow, last Map type (see Map), 1D/3D desc
    wr64(o + O_DEV, dev), wr64(o + O_HOST, hput_k(t, (t.usage & MTLTextureUsageRenderTarget) ? HK_RT : HK_TEX, t.allocatedSize));
    memcpy(P(o + O_DESC), P(desc), TEX2D_DESC_SIZE);
    wr32(o + O_DESC + 8, mips), wr32(o + O_DESC + 12, arr);
    return o;
}
static G new_texture2d(G dev, G desc, G init) { return new_texture(dev, desc, init, 1, TEXTURE2D_VT); }

// The client size of the window under a swap chain's layer, in backing pixels (= guest pixels, see user32_scale()).
// The layer fills the SDL window's Metal view, so it follows SetWindowPos.
static void client_px(CAMetalLayer *l, uint32_t *w, uint32_t *h) {
    CGSize s = l.bounds.size;
    *w = (uint32_t)(s.width * l.contentsScale + 0.5), *h = (uint32_t)(s.height * l.contentsScale + 0.5);
    if (!*w || !*h) *w = 1280, *h = 720;
}
// swap chain { vt, ref, device, back buffer, DXGI_SWAP_CHAIN_DESC, layer (HOBJ) }. One CAMetalLayer per window, shared
// by the swap chains made for it (the game makes a second one through IDXGIFactory::CreateSwapChain).
// The back buffer has the game's format, in Metal too: the game copies it into its own textures (CopyResource),
// and a BGRA buffer behind an RGBA desc swapped red and blue there. Present converts to the BGRA drawable.
// It has the desc's sample count: with antialiasing on the game's depth buffer is MSAA too, and a pass with a
// single-sampled colour and a multisampled depth attachment tests depth against garbage (water over near trees).
static G back_buffer(G dev, G sc_desc) {
    G td = heap_calloc(1, TEX2D_DESC_SIZE);
    uint32_t samples = rd32(sc_desc + 28);
    wr32(td, rd32(sc_desc)), wr32(td + 4, rd32(sc_desc + 4)), wr32(td + 8, 1), wr32(td + 12, 1), wr32(td + 16, rd32(sc_desc + 16));
    wr32(td + 20, samples ? samples : 1), wr32(td + 32, BIND_RT | 8);
    G t = new_texture2d(dev, td, 0);
    heap_free(td);
    return t;
}
// One Metal layer per window; SC_HIDDEN[i]: layer i's window is covered by other windows (written on the main thread
// from AppKit's occlusion notifications, read by Present: AppKit objects aren't read off the main thread).
static G SC_HWNDS[8];
static uint32_t SC_LAYERS[8];
static volatile int SC_HIDDEN[8];
static void watch_occlusion(void) {
    static int once;
    if (once++) return;
    [[NSNotificationCenter defaultCenter] addObserverForName:NSWindowDidChangeOcclusionStateNotification object:nil queue:nil
                                                  usingBlock:^(NSNotification *n) {
        NSWindow *w = n.object;
        for (int i = 0; i < 8 && SC_LAYERS[i]; i++) {
            CAMetalLayer *l = HOBJ[SC_LAYERS[i]];
            if (![l.delegate isKindOfClass:NSView.class] || ((NSView *)l.delegate).window != w) continue;
            SC_HIDDEN[i] = !(w.occlusionState & NSWindowOcclusionStateVisible);
            fprintf(stderr, "[d3d11] up %.2f window of layer %d %s\n", CACurrentMediaTime(), i, SC_HIDDEN[i] ? "covered" : "visible");
        }
    }];
}
static G new_swapchain(G dev, G desc) {
    G *hwnds = SC_HWNDS;
    uint32_t *layers = SC_LAYERS;
    G hwnd = rd64(desc + SCD_HWND);
    uint32_t li = 0;
    for (int i = 0; i < 8 && hwnds[i]; i++) if (hwnds[i] == hwnd) li = layers[i];
    if (!li) {
        watch_occlusion();
        CAMetalLayer *l = (CAMetalLayer *)user32_metal_layer(hwnd);
        if (!l) { fprintf(stderr, "[d3d11] no Metal layer for hwnd %#llx\n", (unsigned long long)hwnd); return 0; }
        l.device = MDEV;
        l.pixelFormat = MTLPixelFormatBGRA8Unorm;  // CAMetalLayer has no RGBA8: Present blits from a BGRA back buffer
        l.framebufferOnly = NO;
        // A fullscreen back buffer of another shape than the display (1920x1080 on 16:10) keeps its aspect, black bars
        // around it, as a Windows GPU scaler does by default; user32.c maps the mouse through the same rectangle.
        l.contentsGravity = kCAGravityResizeAspect;
        l.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
        li = hput(l);
        for (int i = 0; i < 8; i++) if (!hwnds[i]) { hwnds[i] = hwnd, layers[i] = li; break; }
    }
    G sc = com_new(SWAPCHAIN_VT, SC_LAYER + 8), d = sc + SC_D;
    memcpy(P(d), P(desc), SC_DESC_SIZE);
    uint32_t w = rd32(d), h = rd32(d + 4);
    if (!w || !h) client_px(HOBJ[li], &w, &h);  // 0: the window's client size
    wr32(d, w), wr32(d + 4, h);
    ((CAMetalLayer *)HOBJ[li]).drawableSize = CGSizeMake(w, h);
    wr64(sc + SC_DEV, dev), wr64(sc + SC_LAYER, li);
    wr64(sc + SC_BB, back_buffer(dev, d));
    if (!rd64(sc + SC_BB)) { heap_free(sc); return 0; }  // format without a Metal one (logged)
    fprintf(stderr, "[d3d11] swap chain %ux%u format %u on hwnd %#llx, %s\n", w, h, rd32(d + 16), (unsigned long long)hwnd, MDEV.name.UTF8String);
    return sc;
}
// IDXGIFactory::CreateSwapChain(this, device, desc, IDXGISwapChain **): the factory is dxgi.c's, the chain is ours.
COM_METHOD(dxgi, IDXGIFactory, CreateSwapChain) {
    if (!ARG(1) || !ARG(2) || !ARG(3)) return ret_i32(c, DXGI_ERROR_INVALID_CALL);
    G sc = new_swapchain(ARG(1), ARG(2));
    wr64(ARG(3), sc);
    ret_i32(c, sc ? S_OK : DXGI_ERROR_INVALID_CALL);
}

// The GPU's name for DXGI_ADAPTER_DESC (dxgi.c), as Windows reports the real adapter ("Apple M5 Pro").
const char *d3d11_gpu_name(void) {
    static char name[128];
    if (!name[0]) {
        id<MTLDevice> d = MDEV ? MDEV : MTLCreateSystemDefaultDevice();
        snprintf(name, sizeof name, "%s", d ? [[d name] UTF8String] : "Apple GPU");
        if (d && d != MDEV) [d release];
    }
    return name;
}

// The device, its immediate context and (desc given) a swap chain. Feature level: the highest the game asks for of
// 11_1 and 11_0 (NULL list: 11_0, as D3D), E_INVALIDARG if it asks only for others.
static uint32_t create_device(CPU *c, G levels, uint32_t nlevels, G desc, G sc_out, G dev_out, G fl_out, G ctx_out) {
    uint32_t fl = levels ? 0 : FL_11_0;
    for (uint32_t i = 0; i < nlevels && levels && !fl; i++)
        if (rd32(levels + 4 * (uint64_t)i) == FL_11_1 || rd32(levels + 4 * (uint64_t)i) == FL_11_0) fl = rd32(levels + 4 * (uint64_t)i);
    if (!fl) { fprintf(stderr, "[d3d11] none of the %u feature levels asked for is 11_0 or 11_1\n", nlevels); return E_INVALIDARG; }
    FEATURE_LEVEL = fl;
    if (!MDEV) {
        MDEV = MTLCreateSystemDefaultDevice();
        if (!MDEV) { fprintf(stderr, "[d3d11] no Metal device\n"); return E_FAIL; }
        QUEUE = [MDEV newCommandQueue];
        DEVICE_VT = com_vtable("d3d11.dll", "ID3D11Device", DEVICE_M, N(DEVICE_M));
        wr64(DEVICE_VT, rt_thunk("d3d11.dll", "ID3D11Device::QueryInterface"));  // see that method
        CONTEXT_VT = com_vtable("d3d11.dll", "ID3D11DeviceContext", CONTEXT_M, N(CONTEXT_M));
        SWAPCHAIN_VT = com_vtable("d3d11.dll", "IDXGISwapChain", SWAPCHAIN_M, N(SWAPCHAIN_M));
        TEXTURE2D_VT = com_vtable("d3d11.dll", "ID3D11Texture2D", RESOURCE_M, N(RESOURCE_M));
        BUFFER_VT = com_vtable("d3d11.dll", "ID3D11Buffer", RESOURCE_M, N(RESOURCE_M));
        RTV_VT = com_vtable("d3d11.dll", "ID3D11RenderTargetView", VIEW_M, N(VIEW_M));
        SRV_VT = com_vtable("d3d11.dll", "ID3D11ShaderResourceView", VIEW_M, N(VIEW_M));
        DSV_VT = com_vtable("d3d11.dll", "ID3D11DepthStencilView", VIEW_M, N(VIEW_M));
        COMMANDLIST_VT = com_vtable("d3d11.dll", "ID3D11CommandList", COMMANDLIST_M, N(COMMANDLIST_M));
        TEXTURE1D_VT = com_vtable("d3d11.dll", "ID3D11Texture1D", RESOURCE_M, N(RESOURCE_M));
        TEXTURE3D_VT = com_vtable("d3d11.dll", "ID3D11Texture3D", RESOURCE_M, N(RESOURCE_M));
        UAV_VT = com_vtable("d3d11.dll", "ID3D11UnorderedAccessView", VIEW_M, N(VIEW_M));
        G own[] = {TEXTURE2D_VT, BUFFER_VT, RTV_VT, SRV_VT, DSV_VT, COMMANDLIST_VT, TEXTURE1D_VT, TEXTURE3D_VT, UAV_VT};
        for (int i = 0; i < N(own); i++) own_release(own[i]);
        @autoreleasepool { make_defaults(); }
    }
    G dev = com_new(DEVICE_VT, 24), ctx = new_context(dev);
    wr64(dev + D_CTX, ctx);
    if (desc && sc_out) {
        G sc = new_swapchain(dev, desc);
        if (!sc) return E_INVALIDARG;
        wr64(sc_out, sc);
    }
    if (dev_out) wr64(dev_out, dev); else com_release(dev);
    if (fl_out) wr32(fl_out, fl);
    if (ctx_out) { com_addref(ctx); wr64(ctx_out, ctx); }
    if (getenv("AS64MAC_COM_SELFTEST")) com_selftest(c, dev, ctx);
    return S_OK;
}
// (adapter, driver type, software, flags, feature levels, n, SDK version, swap chain desc, IDXGISwapChain **,
//  ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext **)
HOST(d3d11, D3D11CreateDeviceAndSwapChain) { ret_i32(c, create_device(c, ARG(4), U(5), ARG(7), ARG(8), ARG(9), ARG(10), ARG(11))); }
// (adapter, driver type, software, flags, feature levels, n, SDK version, ID3D11Device **, D3D_FEATURE_LEVEL *,
//  ID3D11DeviceContext **)
HOST(d3d11, D3D11CreateDevice) { ret_i32(c, create_device(c, ARG(4), U(5), 0, 0, ARG(7), ARG(8), ARG(9))); }

// ---- ID3D11Device --------------------------------------------------------------------------------------------
// The shared COM::QueryInterface answers with the object itself for every IID: wrong for the device, which the
// game may ask for IDXGIDevice (a different vtable). Unknown IIDs fail loudly here instead of calling the wrong slot.
COM_METHOD(d3d11, ID3D11Device, QueryInterface) {
    G g = ARG(1);
    int unk = rd32(g) == 0 && rd32(g + 4) == 0 && rd32(g + 8) == 0xC0 && rd32(g + 12) == 0x46000000;
    int d3d = rd32(g) == 0xdb6f6ddb && rd16(g + 4) == 0xac77 && rd16(g + 6) == 0x4e88;
    if (!ARG(2)) return ret_i32(c, E_POINTER);
    // IDXGIDevice1 {77db970f-6276-48ba-...}: AS64's eDx11Device::Present sets its frame latency through it
    if (rd32(g) == 0x77db970f && rd16(g + 4) == 0x6276 && rd16(g + 6) == 0x48ba) {
        static const char *const M[] = {"QueryInterface", "AddRef", "Release", "SetPrivateData", "SetPrivateDataInterface",
            "GetPrivateData", "GetParent", "GetAdapter", "CreateSurface", "QueryResourceResidency", "SetGPUThreadPriority",
            "GetGPUThreadPriority", "SetMaximumFrameLatency", "GetMaximumFrameLatency"};
        static uint64_t VT;
        if (!VT) VT = com_vtable("d3d11.dll", "IDXGIDevice1", M, N(M));
        wr64(ARG(2), com_new(VT, COM_FIELDS));
        return ret_i32(c, S_OK);
    }
    if (!unk && !d3d) {
        fprintf(stderr, "[d3d11] ID3D11Device::QueryInterface {%08x-%04x-%04x-...}: not implemented\n", rd32(g), rd16(g + 4), rd16(g + 6));
        wr64(ARG(2), 0);
        return ret_i32(c, E_NOINTERFACE);
    }
    out_obj(ARG(2), ARG(0));
    ret_i32(c, S_OK);
}
COM_METHOD(d3d11, ID3D11Device, GetFeatureLevel) { ret_i32(c, FEATURE_LEVEL); }
COM_METHOD(d3d11, ID3D11Device, GetCreationFlags) { ret_i32(c, 0); }
// IDXGIDevice1::SetMaximumFrameLatency(this, n): Present waits while more than n frames are queued on the GPU (DXGI:
// 1..16, 0 resets to the default 3).
COM_METHOD(d3d11, IDXGIDevice1, SetMaximumFrameLatency) {
    uint32_t n = (uint32_t)ARG(1);
    if (n > 16) return ret_i32(c, E_INVALIDARG);
    if (FRAME_LATENCY != (n ? n : 3)) fprintf(stderr, "[d3d11] maximum frame latency %u\n", n ? n : 3);
    FRAME_LATENCY = n ? n : 3;
    ret_i32(c, S_OK);
}
COM_METHOD(d3d11, IDXGIDevice1, GetMaximumFrameLatency) { if (!ARG(1)) return ret_i32(c, E_INVALIDARG); wr32(ARG(1), FRAME_LATENCY); ret_i32(c, S_OK); }
COM_METHOD(d3d11, ID3D11Device, GetImmediateContext) { out_obj(ARG(1), rd64(ARG(0) + D_CTX)); }
COM_METHOD(d3d11, ID3D11Device, GetDeviceRemovedReason) { ret_i32(c, S_OK); }
// (this, format, sample count, UINT *quality levels): one level wherever Metal has that sample count
COM_METHOD(d3d11, ID3D11Device, CheckMultisampleQualityLevels) {
    if (!ARG(3)) return ret_i32(c, E_INVALIDARG);
    wr32(ARG(3), [MDEV supportsTextureSampleCount:U(2)] ? 1 : 0);
    ret_i32(c, S_OK);
}

COM_METHOD(d3d11, ID3D11Device, CreateTexture2D) {  // (this, desc, initial data, ID3D11Texture2D **)
    if (!ARG(1)) return ret_i32(c, E_INVALIDARG);
    if (!ARG(3)) return ret_i32(c, 1 /* S_FALSE */);  // a NULL out pointer only validates the desc
    if (mtl_format(rd32(ARG(1) + 16), rd32(ARG(1) + 32)) == MTLPixelFormatInvalid) return wr64(ARG(3), 0), ret_i32(c, E_INVALIDARG);
    @autoreleasepool {
        G t = new_texture2d(ARG(0), ARG(1), ARG(2));
        wr64(ARG(3), t);
        ret_i32(c, t ? S_OK : E_OUTOFMEMORY);
    }
}

// D3D11_BUFFER_DESC: ByteWidth @0, Usage @4, BindFlags @8, CPUAccessFlags @12, MiscFlags @16, StructureByteStride @20
COM_METHOD(d3d11, ID3D11Device, CreateBuffer) {  // (this, desc, initial data, ID3D11Buffer **)
    G desc = ARG(1);
    uint32_t size = desc ? rd32(desc) : 0;
    if (!size) return ret_i32(c, E_INVALIDARG);
    if (!ARG(3)) return ret_i32(c, 1 /* S_FALSE */);
    id<MTLBuffer> b = ARG(2) && rd64(ARG(2)) ? [MDEV newBufferWithBytes:P(rd64(ARG(2))) length:size options:MTLResourceStorageModeShared]
                                             : [MDEV newBufferWithLength:size options:MTLResourceStorageModeShared];
    if (!b) return ret_i32(c, E_OUTOFMEMORY);
    G o = com_new(BUFFER_VT, B_MAPTYPE + 8);  // + guest shadow for Map, last Map type (B_SHADOW, B_MAPTYPE)
    wr64(o + O_DEV, ARG(0)), wr64(o + O_HOST, hput_k(b, HK_BUF, b.allocatedSize));
    memcpy(P(o + O_DESC), P(desc), BUF_DESC_SIZE);
    wr64(ARG(3), o);
    ret_i32(c, S_OK);
}

// Views: (this, resource, desc or NULL, out). view { vt, ref, device, resource, D3D11_*_VIEW_DESC (Format first) }.
// A NULL desc means the whole resource; it's filled in here so GetDesc can return it.
// SRV mip/slice ranges are applied in srv_tex, RTV/DSV mip and first slice in attach (the game uses SRVs of one mip of
// a mipped texture and DSVs of single slices of its 3-slice 2048x2048 shadow cascade array). shortcut: an RTV/DSV of
// several slices (layered rendering) draws to its first slice only; no game shader writes SV_RenderTargetArrayIndex.
// DSV Flags (read-only depth/stencil) are not applied; the game's DSVs have none. Both are logged if they appear.
enum { VK_RTV, VK_SRV, VK_DSV, VK_UAV };  // UAVs: kept for Get*/Clear*, nothing writes through them (no CS)
static const uint32_t VIEW_DESC_SIZE[] = {20, 24, 24, 20};
static G new_view(int kind, G dev, G res, G desc) {
    static G *const VTS[] = {&RTV_VT, &SRV_VT, &DSV_VT, &UAV_VT};
    G v = com_new(*VTS[kind], V_VIEW + 16), d = v + V_FMT;
    wr64(v + O_DEV, dev), wr64(v + V_RES, res);
    com_addref(res);
    if (desc) {
        memcpy(P(d), P(desc), VIEW_DESC_SIZE[kind]);
        if (!rd32(d) && is_tex(res)) wr32(d, rd32(res + O_DESC + 16));  // UNKNOWN: the texture's format
        uint32_t dim = rd32(d + 4), arr = kind == VK_DSV ? 4 : 5;  // TEXTURE2DARRAY
        G u = d + (kind == VK_DSV ? 12 : 8);
        if ((kind == VK_RTV || kind == VK_DSV) && ((dim == arr && rd32(u + 8) > 1) || (dim == arr + 2 && rd32(u + 4) > 1) || (kind == VK_DSV && rd32(d + 8)))) {
            static int logged;
            if (!logged++) fprintf(stderr, "[d3d11] %s with several slices or DSV flags %#x: first slice only, flags ignored\n", kind == VK_DSV ? "DSV" : "RTV", kind == VK_DSV ? rd32(d + 8) : 0);
        }
        return v;
    }
    if (rd64(res) == BUFFER_VT) {  // SRV of a structured buffer: { FirstElement, NumElements }
        uint32_t stride = rd32(res + O_DESC + 20);
        wr32(d + 4, 1), wr32(d + 12, rd32(res + O_DESC) / (stride ? stride : 4));
        return v;
    }
    G t = res + O_DESC;
    uint32_t mips = rd32(t + 8), arr = rd32(t + 12), ms = rd32(t + 20) > 1, cube = rd32(t + 40) & MISC_CUBE;
    wr32(d, rd32(t + 16));
    if (rd64(res) == TEXTURE3D_VT) {  // TEXTURE3D: SRV 8 { MostDetailedMip, MipLevels }, RTV 8 / UAV 8 { MipSlice, FirstWSlice, WSize }
        wr32(d + 4, 8);
        if (kind == VK_SRV) wr32(d + 12, mips); else wr32(d + 16, (uint32_t)tex_of(res).depth);
        return v;
    }
    if (rd64(res) == TEXTURE1D_VT) {  // 1D (2) / 1D array (3); DSV 1D is 1 / 2. Fields as the 2D ones.
        wr32(d + 4, (kind == VK_DSV ? 1 : 2) + (arr > 1));
        G u1 = d + (kind == VK_DSV ? 12 : 8);
        if (kind == VK_SRV) { wr32(u1 + 4, mips); if (arr > 1) wr32(u1 + 12, arr); }
        else if (arr > 1) wr32(u1 + 8, arr);
        return v;
    }
    G u = d + (kind == VK_DSV ? 12 : 8);  // the dimension's fields (DSV has Flags first)
    if (kind == VK_SRV) {
        wr32(d + 4, ms ? (arr > 1 ? 7 : 6) : cube ? (arr > 6 ? 10 : 9) : arr > 1 ? 5 : 4);
        wr32(u + 4, mips);                                    // MostDetailedMip 0, MipLevels
        if (!ms && arr > 1) wr32(u + 12, cube ? arr / 6 : arr);  // First 0, ArraySize / NumCubes
    } else {
        uint32_t base = kind == VK_DSV ? 3 : 4;  // TEXTURE2D
        wr32(d + 4, base + (ms ? (arr > 1 ? 3 : 2) : arr > 1 ? 1 : 0));
        if (arr > 1) wr32(u + (ms ? 4 : 8), arr);  // MipSlice 0, FirstArraySlice 0, ArraySize
    }
    return v;
}
#define VIEW_CREATOR(NAME, KIND)                                                                            \
    COM_METHOD(d3d11, ID3D11Device, NAME) {                                                                \
        if (!ARG(1)) return ret_i32(c, E_INVALIDARG);                                                      \
        if (ARG(2) && rd32(ARG(2)) && mtl_format(rd32(ARG(2)), 0) == MTLPixelFormatInvalid) return ret_i32(c, E_INVALIDARG); \
        if (ARG(3)) wr64(ARG(3), new_view(KIND, ARG(0), ARG(1), ARG(2)));                                  \
        ret_i32(c, ARG(3) ? S_OK : 1 /* S_FALSE */);                                                       \
    }
VIEW_CREATOR(CreateRenderTargetView, VK_RTV)
VIEW_CREATOR(CreateShaderResourceView, VK_SRV)
VIEW_CREATOR(CreateDepthStencilView, VK_DSV)
VIEW_CREATOR(CreateUnorderedAccessView, VK_UAV)
COM_METHOD(d3d11, ID3D11UnorderedAccessView, GetDesc) { memcpy(P(ARG(1)), P(ARG(0) + V_FMT), 20); }
COM_METHOD(d3d11, ID3D11UnorderedAccessView, GetResource) { out_obj(ARG(1), rd64(ARG(0) + V_RES)); }
COM_METHOD(d3d11, ID3D11RenderTargetView, GetDesc) { memcpy(P(ARG(1)), P(ARG(0) + V_FMT), 20); }
COM_METHOD(d3d11, ID3D11ShaderResourceView, GetDesc) { memcpy(P(ARG(1)), P(ARG(0) + V_FMT), 24); }
COM_METHOD(d3d11, ID3D11DepthStencilView, GetDesc) { memcpy(P(ARG(1)), P(ARG(0) + V_FMT), 24); }

// ---- ID3D11DeviceContext -------------------------------------------------------------------------------------
COM_METHOD(d3d11, ID3D11DeviceContext, GetDevice) { out_obj(ARG(1), rd64(ARG(0) + O_DEV)); }
COM_METHOD(d3d11, ID3D11DeviceContext, GetType) { ret_i32(c, rd64(ARG(0) + C_CTX) ? 1 : 0); }  // IMMEDIATE / DEFERRED
COM_METHOD(d3d11, ID3D11DeviceContext, GetContextFlags) { ret_i32(c, 0); }
COM_METHOD(d3d11, ID3D11DeviceContext, Flush) { flush(ARG(0)); }
COM_METHOD(d3d11, ID3D11CommandList, GetContextFlags) { ret_i32(c, 0); }
COM_METHOD(d3d11, ID3D11Device, CreateDeferredContext) {  // (this, flags, ID3D11DeviceContext **)
    if (!ARG(2)) return ret_i32(c, E_INVALIDARG);
    wr64(ARG(2), new_context(ARG(0)));
    ret_i32(c, S_OK);
}

// The texture an RTV renders to: the resource's, or a view of it in the RTV's format (sRGB / typeless), kept in the RTV.
// A DSV's format isn't needed: depth textures are made with their depth format (R24G8_TYPELESS -> D24S8 etc.).
static id<MTLTexture> rtv_tex(G v) {
    id<MTLTexture> t = tex_of(rd64(v + V_RES)), r;
    MTLPixelFormat pf = mtl_format(rd32(v + V_FMT), BIND_RT);
    if (pf == t.pixelFormat) return t;
    pthread_mutex_lock(&OBJ_LOCK);
    r = rd64(v + V_VIEW) ? HOBJ[rd64(v + V_VIEW)] : nil;
    if (r.parentTexture != t) {  // none yet, or ResizeBuffers swapped the texture
        if (!(t.usage & MTLTextureUsagePixelFormatView)) { static int logged; if (!logged++) fprintf(stderr, "[d3d11] RTV format %u of a texture made without PixelFormatView (format %u)\n", rd32(v + V_FMT), rd32(rd64(v + V_RES) + O_DESC + 16)); }
        hfree((uint32_t)rd64(v + V_VIEW));
        r = [t newTextureViewWithPixelFormat:pf];
        if (!r) { fprintf(stderr, "[d3d11] RTV %#llx: no format %u view of Metal format %d\n", (unsigned long long)v, rd32(v + V_FMT), (int)t.pixelFormat); exit(9); }
        wr64(v + V_VIEW, hput_k(r, HK_VIEW, 0));
    }
    r = [[r retain] autorelease];
    pthread_mutex_unlock(&OBJ_LOCK);
    return r;
}
// Points a render pass attachment at the mip level / array slice an RTV or DSV names, contents loaded and stored.
static void attach(MTLRenderPassAttachmentDescriptor *a, G view, int dsv) {
    G d = view + V_FMT, u = d + (dsv ? 12 : 8);
    uint32_t dim = rd32(d + 4), t2d = dsv ? 3 : 4;  // TEXTURE2D, +1 ARRAY, +3 MS ARRAY
    a.texture = dsv ? tex_of(rd64(view + V_RES)) : rtv_tex(view);
    a.level = dim == t2d || dim == t2d + 1 ? rd32(u) : 0;
    a.slice = dim == t2d + 1 ? rd32(u + 4) : dim == t2d + 3 ? rd32(u) : 0;
    a.loadAction = MTLLoadActionLoad;
    a.storeAction = MTLStoreActionStore;
}

// ---- clears ---------------------------------------------------------------------------------------------------
// A clear on the immediate context is kept pending (Ctx.pend) instead of getting a pass of its own: the next pass that
// renders to the same view starts with loadAction Clear (P7: a separate clear pass stored the full 3456x2234 MSAA
// target, which the next pass loaded again). Pending clears that pass doesn't take are encoded as their own passes
// before it, and all of them before any other encoder (cb) or a commit, so they stay in stream order. The open render
// pass is ended only if it renders to the cleared resource.
// shortcut: draws still going into the open pass that sample a resource cleared meanwhile see its old contents (D3D:
// cleared); sampling a just-cleared target is pointless and not seen in the game.
static _Atomic uint32_t ST_CLEARPASS, ST_CLEARMERGED;
static void set_clear(MTLRenderPassDescriptor *rp, const struct Pend *c, int i) {  // i: colour index, or -1 depth/stencil
    if (i >= 0) {
        rp.colorAttachments[i].loadAction = MTLLoadActionClear;
        rp.colorAttachments[i].clearColor = MTLClearColorMake(c->c[0], c->c[1], c->c[2], c->c[3]);
        return;
    }
    if (c->fl & 1) rp.depthAttachment.loadAction = MTLLoadActionClear, rp.depthAttachment.clearDepth = c->c[0];
    if ((c->fl & 2) && rp.stencilAttachment.texture)
        rp.stencilAttachment.loadAction = MTLLoadActionClear, rp.stencilAttachment.clearStencil = c->stencil & 0xff;
}
static void attach(MTLRenderPassAttachmentDescriptor *a, G view, int dsv);
static void flush_clears(Ctx *x, MTLRenderPassDescriptor *rp) {  // rp: the pass about to open (x->rtv / x->dsv), or nil
    uint32_t n = x->npend;
    if (!n) return;
    x->npend = 0;
    struct Pend p[8];
    memcpy(p, x->pend, sizeof p);
    memset(x->pend, 0, sizeof x->pend);  // bound() scans these words: no stale views
    for (uint32_t k = 0; k < n; k++) {
        int at = -2;
        if (rp && p[k].dsv && p[k].view == x->dsv) at = -1;
        for (int i = 0; rp && !p[k].dsv && i < 8; i++) if (x->rtv[i] == p[k].view) at = i;
        if (at > -2) { set_clear(rp, &p[k], at); ST_CLEARMERGED++; continue; }
        @autoreleasepool {
            MTLRenderPassDescriptor *c = [MTLRenderPassDescriptor renderPassDescriptor];
            if (p[k].dsv) {
                attach(c.depthAttachment, p[k].view, 1);
                if (has_stencil(c.depthAttachment.texture.pixelFormat)) attach(c.stencilAttachment, p[k].view, 1);
            } else attach(c.colorAttachments[0], p[k].view, 0);
            set_clear(c, &p[k], p[k].dsv ? -1 : 0);
            dc_pass(c, 0);
            [[raw_cb(x) renderCommandEncoderWithDescriptor:c] endEncoding];
            ST_CLEARPASS++;
        }
    }
}
static void pend_clear(G ctx, struct Pend c) {
    Ctx *x = ctx_of(ctx);
    G res = rd64(c.view + V_RES);
    int hit = x->enc && x->enc_dsv && rd64(x->enc_dsv + V_RES) == res;
    for (int i = 0; x->enc && i < 8; i++) hit |= x->enc_rtv[i] && rd64(x->enc_rtv[i] + V_RES) == res;
    if (hit) cbw(ctx, WHY_CLEAR);  // its contents so far are drawn first (and pending clears encoded)
    uint32_t k = 0;
    while (k < x->npend && !(x->pend[k].view == c.view && x->pend[k].dsv == c.dsv)) k++;
    if (k == x->npend) {
        if (k == N(x->pend)) { end_enc(x); flush_clears(x, nil); k = 0; }  // (the open pass draws before them)
        x->npend = k + 1;
    } else if (c.dsv && (x->pend[k].fl & ~c.fl & 3)) {  // a depth-only clear after a stencil one (or so): both stay
        if (!(c.fl & 1)) c.c[0] = x->pend[k].c[0];
        if (!(c.fl & 2)) c.stencil = x->pend[k].stencil;
        c.fl |= x->pend[k].fl;
    }
    x->pend[k] = c;
}
static void clear_rtv(G ctx, G rtv, const float *f) {
    if (!rtv) return;
    if (deferred(ctx)) {
        uint64_t *p = rec_op(ctx_of(ctx), OP_CLEAR_RTV, 3, 0);
        p[0] = rtv, memcpy(p + 1, f, 16);
        rec_hold(ctx_of(ctx), rtv);
        return;
    }
    struct Pend c = {rtv, 0, 0, 0, {f[0], f[1], f[2], f[3]}};
    pend_clear(ctx, c);
}
static void clear_dsv(G ctx, G dsv, uint32_t fl, uint32_t depth_bits, uint32_t stencil) {
    if (!dsv || !(fl & 3)) return;
    if (deferred(ctx)) {
        uint64_t *p = rec_op(ctx_of(ctx), OP_CLEAR_DSV, 4, 0);
        p[0] = dsv, p[1] = fl, p[2] = depth_bits, p[3] = stencil;
        rec_hold(ctx_of(ctx), dsv);
        return;
    }
    struct Pend c = {dsv, 1, fl & 3, stencil};
    memcpy(&c.c[0], &depth_bits, 4);
    pend_clear(ctx, c);
}
COM_METHOD(d3d11, ID3D11DeviceContext, ClearRenderTargetView) {  // (this, rtv, const FLOAT[4])
    clear_rtv(ARG(0), ARG(1), (const float *)P(ARG(2)));
}
COM_METHOD(d3d11, ID3D11DeviceContext, ClearDepthStencilView) {  // (this, dsv, flags, FLOAT depth, UINT8 stencil)
    float depth = F(3);
    uint32_t bits;
    memcpy(&bits, &depth, 4);
    clear_dsv(ARG(0), ARG(1), U(2), bits, (uint8_t)ARG(4));
}

// ---- IDXGISwapChain ------------------------------------------------------------------------------------------
COM_METHOD(d3d11, IDXGISwapChain, GetBuffer) {  // (this, index, riid, void **)
    if (!ARG(3)) return ret_i32(c, E_POINTER);
    out_obj(ARG(3), rd64(ARG(0) + SC_BB));
    ret_i32(c, S_OK);
}
static void sync_windowed(G sc);
COM_METHOD(d3d11, IDXGISwapChain, GetDesc) {
    if (!ARG(1)) return ret_i32(c, E_POINTER);
    sync_windowed(ARG(0));
    memcpy(P(ARG(1)), P(ARG(0) + SC_D), SC_DESC_SIZE);
    ret_i32(c, S_OK);
}
// (this, BOOL, output): no display mode change; the window covers the display and the layer scales a smaller back
// buffer over it, aspect kept (Present sets drawableSize to the back buffer's), so a 1728x1117 mode is a
// half-resolution fullscreen. Option+Enter toggles it too (user32.c, DXGI's Alt+Enter): user32 holds the state.
COM_METHOD(d3d11, IDXGISwapChain, SetFullscreenState) {
    wr32(ARG(0) + SC_D + SCD_WINDOWED, !U(1));
    user32_set_fullscreen(rd64(ARG(0) + SC_D + SCD_HWND), (int)U(1));
    ret_i32(c, S_OK);
}
uint64_t dxgi_output(void);  // dxgi.c: the display's IDXGIOutput, referenced
static void sync_windowed(G sc) {  // Option+Enter changes the window's state behind the game's back, as on Windows
    int cw, ch;
    wr32(sc + SC_D + SCD_WINDOWED, !user32_fullscreen_client(rd64(sc + SC_D + SCD_HWND), &cw, &ch));
}
COM_METHOD(d3d11, IDXGISwapChain, GetFullscreenState) {  // (this, BOOL *, IDXGIOutput **: the target when fullscreen)
    sync_windowed(ARG(0));
    int full = !rd32(ARG(0) + SC_D + SCD_WINDOWED);
    if (ARG(1)) wr32(ARG(1), full);
    if (ARG(2)) wr64(ARG(2), full ? dxgi_output() : 0);
    ret_i32(c, S_OK);
}
COM_METHOD(d3d11, IDXGISwapChain, GetContainingOutput) {  // (this, IDXGIOutput **): there is one display
    if (!ARG(1)) return ret_i32(c, E_POINTER);
    wr64(ARG(1), dxgi_output());
    ret_i32(c, S_OK);
}
// shortcut: the window isn't resized to the requested mode (the game sizes its window itself, and ResizeBuffers
// follows); move the SDL window here if a mode change ever leaves the window and back buffer apart.
// (this, const DXGI_MODE_DESC *): windowed, DXGI sizes the output window's client area to the mode (the game goes
// "windowed fullscreen" this way: ResizeTarget(desktop size)); the window proc gets WM_SIZE and the game answers
// with ResizeBuffers. shortcut: a fullscreen chain is treated the same, without a display mode change (the baseline "fullscreen" setting works this way; exclusive mode untested, TODO 68).
COM_METHOD(d3d11, IDXGISwapChain, ResizeTarget) {
    G sc = ARG(0), m = ARG(1);
    uint32_t w = m ? rd32(m) : 0, h = m ? rd32(m + 4) : 0;
    if (!m) return ret_i32(c, DXGI_ERROR_INVALID_CALL);
    if (w && h) user32_set_client_size(c, rd64(sc + SC_D + SCD_HWND), (int)w, (int)h);
    ret_i32(c, S_OK);
}
// (this, buffer count, width, height, format, flags): 0 size: the client size; 0 count / format keep theirs. A new back buffer; the old one
// stays valid for views the game still holds (D3D requires them released first anyway).
COM_METHOD(d3d11, IDXGISwapChain, ResizeBuffers) {
    // (D3D: a 0 width or height means the window's client size, not the current one)
    G sc = ARG(0), d = sc + SC_D;
    uint32_t w = U(2), h = U(3);
    struct SDL_Window *win = user32_sdl_window(rd64(d + SCD_HWND));
    int pw = 0, ph = 0;
    if ((!w || !h) && user32_fullscreen_client(rd64(d + SCD_HWND), &pw, &ph)) w = pw, h = ph;  // the window is the display's size
    else if ((!w || !h) && win) SDL_GetWindowSizeInPixels(win, &pw, &ph), w = pw, h = ph;  // not the layer: it may lag
    if (!w || !h) client_px(HOBJ[rd64(sc + SC_LAYER)], &w, &h);
    fprintf(stderr, "[d3d11] ResizeBuffers(%u, %u) -> %ux%u sc %#llx old bb %#llx refs %u\n", U(2), U(3), w, h, (unsigned long long)sc,
            (unsigned long long)rd64(sc + SC_BB), rd32(rd64(sc + SC_BB) + COM_REF));
    if (U(1)) wr32(d + 40, U(1));
    if (U(4)) wr32(d + 16, U(4));
    wr32(d, w), wr32(d + 4, h), wr32(d + SCD_FLAGS, U(5));
    // The back buffer object stays and gets the new Metal texture: views the game still holds (D3D would fail the
    // call then; the game's WM_SIZE path resizes with its RTV alive) keep pointing at what is presented.
    @autoreleasepool {
        ((CAMetalLayer *)HOBJ[rd64(sc + SC_LAYER)]).drawableSize = CGSizeMake(w, h);
        G bb = rd64(sc + SC_BB), nb = back_buffer(rd64(sc + SC_DEV), d);
        end_enc(ctx_of(rd64(rd64(sc + SC_DEV) + D_CTX)));  // an open pass on the old texture (same guest RTV)
        id old = HOBJ[rd64(bb + O_HOST)];
        HOBJ[rd64(bb + O_HOST)] = HOBJ[rd64(nb + O_HOST)], HOBJ[rd64(nb + O_HOST)] = nil;
        [old release];  // command buffers that used it keep their own reference
        uint64_t ob = HBYTES[rd64(bb + O_HOST)];  // the old texture's bytes go with the stand-in's slot (hfree below)
        HBYTES[rd64(bb + O_HOST)] = HBYTES[rd64(nb + O_HOST)], HBYTES[rd64(nb + O_HOST)] = ob;
        memcpy(P(bb + O_DESC), P(nb + O_DESC), TEX2D_DESC_SIZE);
        hfree((uint32_t)rd64(nb + O_HOST)), heap_free(nb);  // the stand-in object only carried the new texture
    }
    ret_i32(c, S_OK);
}
COM_METHOD(d3d11, IDXGISwapChain, GetDevice) { out_obj(ARG(2), rd64(ARG(0) + SC_DEV)); ret_i32(c, S_OK); }
// AS64MAC_HUD_FPS=1: frames per second in the top-left corner (drawn by present_copy's pass; the frame dumps and the
// suite's image gate never see it). Every 10 s a "[perf]" line to stderr (the log; AS64MAC_PERF_LOG=0: none). The
// app menu's FPS counter is fps_overlay.
static int HUD_ON = -1, PERF_ON;
// [perf]'s busiest threads: CPU % of each thread over the last interval (100 = one core), top 4, by name (SetThreadDescription /
// the runtime's names) or Mach thread port. Shows whether a slow game waits on one thread (simulation, rendering) or none.
static void perf_threads(char *out, size_t n, double dt) {
    static struct { thread_act_t t; double cpu; } prev[256];
    static int nprev;
    thread_act_array_t th;
    mach_msg_type_number_t nt;
    *out = 0;
    if (task_threads(mach_task_self(), &th, &nt) != KERN_SUCCESS) return;
    struct { double pct; char name[32]; } top[4] = {0};
    int ncur = 0;
    static struct { thread_act_t t; double cpu; } cur[256];
    for (mach_msg_type_number_t i = 0; i < nt; i++) {
        thread_extended_info_data_t x;
        thread_basic_info_data_t bi;  // the times: extended info's pth_*_time are Mach ticks on Apple silicon, not ns
        mach_msg_type_number_t c = THREAD_EXTENDED_INFO_COUNT, cb = THREAD_BASIC_INFO_COUNT;
        if (thread_info(th[i], THREAD_EXTENDED_INFO, (thread_info_t)&x, &c) == KERN_SUCCESS &&
            thread_info(th[i], THREAD_BASIC_INFO, (thread_info_t)&bi, &cb) == KERN_SUCCESS && ncur < 256) {
            double cpu = bi.user_time.seconds + bi.user_time.microseconds * 1e-6 + bi.system_time.seconds +
                         bi.system_time.microseconds * 1e-6, was = -1;
            for (int k = 0; k < nprev; k++) if (prev[k].t == th[i]) { was = prev[k].cpu; break; }
            cur[ncur].t = th[i], cur[ncur++].cpu = cpu;
            double pct = was >= 0 ? (cpu - was) / dt * 100 : 0;
            for (int k = 0; k < 4; k++)
                if (pct > top[k].pct) {
                    memmove(&top[k + 1], &top[k], (3 - k) * sizeof *top);
                    top[k].pct = pct;
                    if (x.pth_name[0]) snprintf(top[k].name, sizeof top[k].name, "%.15s", x.pth_name);
                    else snprintf(top[k].name, sizeof top[k].name, "#%u", th[i]);
                    if (th[i] == DRAW_THREAD) strcat(top[k].name, " (draws)");
                    break;
                }
        } else mach_port_deallocate(mach_task_self(), th[i]);  // not kept in cur: release its port now (teftiş 2026-11-25)
    }
    for (int k = 0; k < nprev; k++) mach_port_deallocate(mach_task_self(), prev[k].t);
    memcpy(prev, cur, ncur * sizeof *cur), nprev = ncur;  // (the ports of this round are kept until the next)
    vm_deallocate(mach_task_self(), (vm_address_t)th, nt * sizeof *th);
    size_t used = (size_t)snprintf(out, n, "%u threads, busiest", nt);
    for (int k = 0; k < 4 && top[k].pct >= 1 && used < n; k++)
        used += (size_t)snprintf(out + used, n - used, "%s %s %.0f%%", k ? "," : "", top[k].name, top[k].pct);
}
static uint32_t HUD[12];  // scale, glyph count, -, -, glyphs (0-9, 10 F, 11 P, 12 S, 15 blank)
static void pool_stats(uint32_t *nbuf, uint64_t *bytes, uint32_t *retiring);
static _Atomic uint32_t NSTATE;  // state objects and input layouts made (never freed, see "freeing")
static _Atomic uint32_t ST_DC_DROP, ST_DC_PASS, ST_DC_DEPTH, ST_DC_DEAD, ST_DC_READ;  // + passes with any depth, MSAA depth
// contents found dead / read after a pass (TODO 86: 0% dropped could not tell "no candidate" from "always read")
extern uint64_t rt_heapalloc_live(void);
static uint32_t NDEAD, NSH;  // (defined below: "freeing", "shaders")
// [perf]'s memory part: live host objects per kind and their bytes, the buffer pool, objects waiting to be freed, and
// how much of Metal's allocation these account for. Runtime leak: a kind (or "Metal not in these") grows while the
// game's own resources don't; the game's objects: textures/buffers it holds (refcount > 0), the same on Windows.
static void perf_mem(char *out, size_t n) {
    uint32_t pn, pr;
    uint64_t pb, tracked = 0;
    pool_stats(&pn, &pb, &pr);
    size_t u = (size_t)snprintf(out, n, "host objects:");
    for (int k = 0; k < HK_NKIND && u < n; k++) {
        int64_t c = HK_COUNT[k], b = HK_BYTES[k];
        if (k != HK_SHADOW) tracked += (uint64_t)b;
        u += (size_t)snprintf(out + u, n - u, "%s %s %lld", k ? "," : "", HK_NAME[k], (long long)c);
        if (b) u += (size_t)snprintf(out + u, n - u, " (%lld MB)", (long long)(b >> 20));
    }
    tracked += pb;
    uint64_t mtl = MDEV.currentAllocatedSize;
    if (u < n) snprintf(out + u, n - u, "; buffer pool %u (%llu MB), retiring %u; dead waiting %u; states %u, shaders %u, pipelines %u; "
                        "Metal not in these %lld MB; guest HeapAlloc %llu MB; depth DontCare: dropped %u of %u MSAA depth passes (%u depth passes; after a pass dead %u, read %u)",
                        pn, (unsigned long long)(pb >> 20), pr, NDEAD, (uint32_t)NSTATE, NSH - 1, NPIPE,
                        (long long)(((int64_t)mtl - (int64_t)tracked) / (1 << 20)), (unsigned long long)(rt_heapalloc_live() >> 20),
                        (uint32_t)ST_DC_DROP, (uint32_t)ST_DC_PASS, (uint32_t)ST_DC_DEPTH, (uint32_t)ST_DC_DEAD, (uint32_t)ST_DC_READ);
}
static void perf_tick(void) {
    if (HUD_ON < 0) {
        const char *a = getenv("AS64MAC_HUD_FPS"), *b = getenv("AS64MAC_PERF_LOG");
        HUD_ON = a && *a == '1', PERF_ON = !(b && *b == '0');  // on by default (2026-11-25: logs of played matches)
    }
    if (!HUD_ON && !PERF_ON) return;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    double now = ts.tv_sec + ts.tv_nsec * 1e-9;
    static double last, h0, p0, start, worst;
    static uint32_t hn, pn, slow, pass0;
    static uint64_t gpu0;
    static uint32_t draws0;
    if (!last) { last = h0 = p0 = start = now, pass0 = ST_PASS_ALL; return; }
    double dt = now - last;
    last = now, hn++, pn++;
    if (dt > worst) worst = dt;
    if (dt > 1 / 30.0) slow++;
    if (now - h0 >= 0.5) {
        uint32_t fps = (uint32_t)lrint(hn / (now - h0)), n = 0;
        char d[8];
        int k = snprintf(d, sizeof d, "%u", fps > 999 ? 999 : fps);
        for (int i = 0; i < k; i++) HUD[4 + n++] = (uint32_t)(d[i] - '0');
        HUD[4 + n++] = 15, HUD[4 + n++] = 10, HUD[4 + n++] = 11, HUD[4 + n++] = 12;
        HUD[1] = n, h0 = now, hn = 0;
    }
    if (PERF_ON && now - p0 >= 10) {
        task_vm_info_data_t vi;
        mach_msg_type_number_t cnt = TASK_VM_INFO_COUNT;
        uint64_t mem = task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vi, &cnt) == KERN_SUCCESS ? vi.phys_footprint >> 20 : 0;
        uint64_t g = GPU_BUSY_TOTAL_US;
        static uint32_t draws0, tmap0, tdiff0, shown0, dropped0;
        uint32_t dr = ST_DRAWS;
        char thr[256], tab[200], heap[200], memk[600];
        perf_threads(thr, sizeof thr, now - p0);
        rt_tables(tab, sizeof tab), rt_heap_stats(heap, sizeof heap), perf_mem(memk, sizeof memk);  // (d3d11's own tables: the [d3d11] tables line)
        // GPU ms/frame near the frame time (1000/fps): the GPU is the limit; well below: the CPU (game or runtime)
        fprintf(stderr, "[perf] t %.0f s: %.1f fps (on screen %.1f, dropped %.1f), worst frame %.1f ms, %u of %u frames over 33 ms, GPU %.1f ms/frame, %.0f passes/frame, "
                "%.0f draws/frame, %.1f big texture writes/s, %.1f changed (last %ux%u), mem %llu MB (Metal %llu MB); %s; %s; %s; %s\n",
                now - start, pn / (now - p0), (ST_SHOWN - shown0) / (now - p0), (ST_DROPPED - dropped0) / (now - p0), worst * 1e3, slow, pn, (double)(g - gpu0) / 1000 / pn,
                (double)(ST_PASS_ALL - pass0) / pn, (double)(dr - draws0) / pn, (ST_TMAP - tmap0) / (now - p0), (ST_TDIFF - tdiff0) / (now - p0), (uint32_t)ST_TMAP_W, (uint32_t)ST_TMAP_H, (unsigned long long)mem, (unsigned long long)(MDEV.currentAllocatedSize >> 20), thr, tab, heap, memk);
        p0 = now, pn = 0, slow = 0, worst = 0, pass0 = ST_PASS_ALL, gpu0 = g, draws0 = dr, tmap0 = ST_TMAP, tdiff0 = ST_TDIFF, shown0 = ST_SHOWN, dropped0 = ST_DROPPED;
    }
}
// Back buffer -> drawable (BGRA8Unorm): a blit when the formats match, else a full-screen pass that reads the raw
// texels (an sRGB buffer is read through its linear view, so no conversion happens on the way).
static void present_copy(id<MTLCommandBuffer> b, id<MTLTexture> src, id<MTLTexture> dst) {
    if (src.pixelFormat == dst.pixelFormat && !HUD_ON) {
        id<MTLBlitCommandEncoder> e = [b blitCommandEncoder];
        [e copyFromTexture:src toTexture:dst];
        [e endEncoding];
        return;
    }
    static id<MTLRenderPipelineState> pipe;
    if (!pipe) {
        NSString *msl = @"#include <metal_stdlib>\nusing namespace metal;\n"
            "vertex float4 v(uint i [[vertex_id]]) { return float4(float2((i << 1) & 2, i & 2) * 2.0f - 1.0f, 0, 1); }\n"
            "constant ushort FONT[13] = {31599, 11415, 29671, 29647, 23497, 31183, 31215, 29257, 31727, 31695, 31204, 31716, 31183};\n"
            "fragment float4 f(float4 p [[position]], texture2d<float> t [[texture(0)]], constant uint4 *h [[buffer(0)]]) {\n"
            "    float4 c = t.read(uint2(p.xy));\n"
            "    uint s = h[0].x, n = h[0].y;\n"
            "    if (!s) return c;\n"
            "    uint2 q = uint2(p.xy) / s;\n"
            "    if (q.x >= 4 * n + 3 || q.y >= 9) return c;\n"
            "    c.rgb *= 0.25;\n"
            "    int gx = int(q.x) - 2, gy = int(q.y) - 2;\n"
            "    if (gx < 0 || gy < 0 || gy >= 5 || gx % 4 == 3) return c;\n"
            "    uint i = uint(gx) / 4, g = i < n ? h[1 + i / 4][i % 4] : 15;\n"
            "    if (g < 13 && (FONT[g] >> (14 - (gy * 3 + gx % 4)) & 1)) c.rgb = float3(1, 1, 0);\n"
            "    return c;\n"
            "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [MDEV newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [[MTLRenderPipelineDescriptor new] autorelease];
        pd.vertexFunction = [[lib newFunctionWithName:@"v"] autorelease], pd.fragmentFunction = [[lib newFunctionWithName:@"f"] autorelease];
        pd.colorAttachments[0].pixelFormat = dst.pixelFormat;
        pipe = [MDEV newRenderPipelineStateWithDescriptor:pd error:&err];
        [lib release];
        if (!pipe) { fprintf(stderr, "[d3d11] present pipeline: %s\n", err.localizedDescription.UTF8String); exit(9); }
    }
    MTLPixelFormat lin = src.pixelFormat == MTLPixelFormatRGBA8Unorm_sRGB ? MTLPixelFormatRGBA8Unorm
                       : src.pixelFormat == MTLPixelFormatBGRA8Unorm_sRGB ? MTLPixelFormatBGRA8Unorm : src.pixelFormat;
    id<MTLTexture> s = lin == src.pixelFormat ? src : [[src newTextureViewWithPixelFormat:lin] autorelease];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = dst, rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [b renderCommandEncoderWithDescriptor:rp];
    [e setRenderPipelineState:pipe];
    [e setFragmentTexture:s atIndex:0];
    HUD[0] = HUD_ON ? (uint32_t)(dst.height / 360 > 2 ? dst.height / 360 : 2) : 0;
    [e setFragmentBytes:HUD length:sizeof HUD atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
}
// MetalFX upscaling (user's decision 2026-11-25; on by default, AS64MAC_METALFX=0 turns it off): a back buffer smaller
// than the window (a lower resolution picked in the game's options, e.g. 2592x1675 on a 3456x2234 display) is scaled to
// the window's pixel size, aspect kept, by MetalFX's spatial scaler (sharper than the layer's own bilinear scaling, which
// stays the fallback when it is off or unsupported). The HUD is scaled with the rest. Up to 2x per axis.
// The FPS counter (app menu "FPS Counter", gdi32.m; on by default): a text layer over the game's top-left corner,
// updated twice a second from Present with the frames per second, the mean frame time and the GPU's busy time per
// frame. A Core Animation layer, not drawn into the game's image: screenshots don't show it. Present's thread
// (explicit transactions).
static void fps_overlay(CAMetalLayer *l) {
    static CATextLayer *t;
    static double t0;
    static uint32_t frames;
    static uint64_t gpu0;
    double now = CACurrentMediaTime();
    frames++;
    int want = mac_fps_wanted();
    if (!want && !t) return;
    if (!t0 || now - t0 > 2) { t0 = now, frames = 0, gpu0 = GPU_BUSY_TOTAL_US; return; }  // first, or after a pause (window covered): no average across it
    if (now - t0 < 0.5 && (want ? t.superlayer == l : t.hidden)) return;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    if (!t) {
        t = [CATextLayer new];
        t.font = (__bridge CFTypeRef)@"Menlo-Bold", t.fontSize = 13;
        t.foregroundColor = CGColorGetConstantColor(kCGColorWhite);
        t.backgroundColor = [NSColor colorWithWhite:0 alpha:0.55].CGColor;
        t.cornerRadius = 4, t.alignmentMode = kCAAlignmentCenter, t.zPosition = 1;
        t.string = @"";
    }
    if (t.superlayer != l) [t removeFromSuperlayer], [l addSublayer:t];  // the swap chain's layer can be new
    t.hidden = !want;
    t.contentsScale = l.contentsScale;
    // Wide enough for "120 FPS   8.3 ms  GPU 12.3" (27 Menlo-Bold 13 pt characters, ~7.9 pt each): at 188 pt the
    // centred text lost a character on each side, "120 FPS" read as "20 FPS" (the user's photos, TODO 77).
    t.frame = CGRectMake(6, l.bounds.size.height - 6 - 20, 236, 20);  // (layer y grows upwards)
    if (now - t0 >= 0.5) {
        uint64_t g = GPU_BUSY_TOTAL_US;
        double dt = now - t0;
        t.string = [NSString stringWithFormat:@"%3.0f FPS  %4.1f ms  GPU %4.1f", frames / dt, dt * 1000 / frames,
                                              (double)(g - gpu0) / 1000 / frames];
        t0 = now, frames = 0, gpu0 = g;
    }
    [CATransaction commit];
}
static int fx_target(CAMetalLayer *l, id<MTLTexture> bb, uint32_t *ow, uint32_t *oh) {  // 1: upscale to *ow x *oh
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("AS64MAC_METALFX");
        on = !(e && !strcmp(e, "0")) && [MTLFXSpatialScalerDescriptor supportsDevice:MDEV];
        fprintf(stderr, "[d3d11] MetalFX upscaling %s\n", on ? "on" : e && !strcmp(e, "0") ? "off (AS64MAC_METALFX=0)" : "unsupported on this GPU");
    }
    double pw = l.bounds.size.width * l.contentsScale, ph = l.bounds.size.height * l.contentsScale;
    double sc = pw / bb.width < ph / bb.height ? pw / bb.width : ph / bb.height;
    int want = mac_metalfx_wanted();  // the app menu's switch (gdi32.m)
    static int logged = -1;
    if (on && want != logged) fprintf(stderr, "[d3d11] MetalFX %s by the app menu\n", want ? "allowed" : "off"), logged = want;
    if (!on || !want || sc < 1.02 || sc > 2.0) return 0;
    *ow = (uint32_t)(bb.width * sc + 0.5), *oh = (uint32_t)(bb.height * sc + 0.5);
    return 1;
}
static id<MTLTexture> fx_upscale(id<MTLCommandBuffer> b, id<MTLTexture> bb, uint32_t ow, uint32_t oh) {  // bb if it can't
    static id<MTLFXSpatialScaler> sc;
    static id<MTLTexture> out;
    MTLPixelFormat lin = bb.pixelFormat == MTLPixelFormatRGBA8Unorm_sRGB ? MTLPixelFormatRGBA8Unorm
                       : bb.pixelFormat == MTLPixelFormatBGRA8Unorm_sRGB ? MTLPixelFormatBGRA8Unorm : bb.pixelFormat;
    if (!sc || sc.inputWidth != bb.width || sc.inputHeight != bb.height || sc.outputWidth != ow || sc.outputHeight != oh ||
        sc.colorTextureFormat != lin) {
        [sc release], [out release], sc = nil, out = nil;  // command buffers that used them keep their own references
        MTLFXSpatialScalerDescriptor *d = [[MTLFXSpatialScalerDescriptor new] autorelease];
        d.colorTextureFormat = lin, d.outputTextureFormat = lin;
        d.inputWidth = bb.width, d.inputHeight = bb.height, d.outputWidth = ow, d.outputHeight = oh;
        d.colorProcessingMode = MTLFXSpatialScalerColorProcessingModePerceptual;  // the game's 8-bit display-ready colours
        sc = [d newSpatialScalerWithDevice:MDEV];
        if (sc) {
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:lin width:ow height:oh mipmapped:NO];
            td.usage = sc.outputTextureUsage | MTLTextureUsageShaderRead, td.storageMode = MTLStorageModePrivate;
            out = [MDEV newTextureWithDescriptor:td];
        }
        fprintf(stderr, "[d3d11] MetalFX: %lux%lu -> %ux%u %s\n", (unsigned long)bb.width, (unsigned long)bb.height, ow, oh,
                sc && out ? "" : "FAILED (the layer scales it instead)");
    }
    if (!sc || !out) return bb;
    sc.colorTexture = lin == bb.pixelFormat ? bb : [[bb newTextureViewWithPixelFormat:lin] autorelease];
    sc.outputTexture = out, sc.inputContentWidth = bb.width, sc.inputContentHeight = bb.height;
    [sc encodeToCommandBuffer:b];
    return out;
}
// An MSAA back buffer resolved (in stream order) into a single-sampled texture of its format, for the drawable and the
// frame dump; a single-sampled one as it is.
static id<MTLTexture> resolved(G ctx, id<MTLTexture> bb) {
    static id<MTLTexture> r;
    if (bb.sampleCount <= 1) return bb;
    if (!r || r.width != bb.width || r.height != bb.height || r.pixelFormat != bb.pixelFormat) {
        [r release];  // command buffers that used it keep their own reference
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:bb.pixelFormat width:bb.width height:bb.height mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        td.storageMode = MTLStorageModePrivate;
        r = [MDEV newTextureWithDescriptor:td];
    }
    if (fold_resolve(ctx_of(ctx), bb, r, 0, 0, 0)) return r;  // the last pass on the back buffer resolved it
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = bb, rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
    rp.colorAttachments[0].storeAction = MTLStoreActionStoreAndMultisampleResolve, rp.colorAttachments[0].resolveTexture = r;
    [[cbw(ctx, WHY_PRESENT) renderCommandEncoderWithDescriptor:rp] endEncoding];
    return r;
}
int pt_presents(void) { return PRESENTS; }
// ---- stall sampler: where the game is when it has not presented for STALL_AT s (two 0.6-0.7 s freezes in the
// 2026-12-07 match had no explanation in any log). A thread started at the first Present wakes every 50 ms; during a
// gap it suspends each thread of the process in turn, walks its frame-pointer chain and maps the host return
// addresses to lifted functions (seh.c guest_fn_at). When the gap ends, every thread with lifted frames is printed:
// its distinct guest stacks (innermost first, at most 12 functions) and how many samples each had. Names: build/syms.tsv.
// shortcut: always on, and only the first STALL_THREADS threads, the first STALL_SAMPLES samples of a gap and
// STALL_DEPTH frames are kept (the rest is dropped unlogged); upgrade if a freeze's culprit falls outside them.
__attribute__((weak)) uint64_t guest_fn_at(uint64_t pc) { (void)pc; return 0; }  // seh.c's (tests without it: none)
enum { STALL_SAMPLES = 16, STALL_DEPTH = 12, STALL_THREADS = 96 };
#define STALL_AT 0.3
static _Atomic double STALL_PRESENT_END;  // when the last Present returned
typedef struct { uint64_t tid; int n; uint64_t fn[STALL_DEPTH]; } StallStack;
// t suspended: no allocation and no lock here (its stack bounds were read before it was suspended)
static int stall_walk(thread_act_t t, uint64_t bottom, uint64_t top, uint64_t *out) {
    arm_thread_state64_t st;
    mach_msg_type_number_t cnt = ARM_THREAD_STATE64_COUNT;
    if (thread_get_state(t, ARM_THREAD_STATE64, (thread_state_t)&st, &cnt) != KERN_SUCCESS) return 0;
    uint64_t fp = __darwin_arm_thread_state64_get_fp(st), pc = __darwin_arm_thread_state64_get_pc(st);
    // a leaf (a syscall wrapper) keeps its caller's return address in lr only, not in a frame
    uint64_t lr = (uint64_t)(uintptr_t)__darwin_arm_thread_state64_get_lr_fptr(st) & 0x0000ffffffffffffull;
    int n = 0;
    uint64_t g = guest_fn_at(pc & 0x0000ffffffffffffull);
    if (g) out[n++] = g;
    // return addresses are looked up one byte back: a call that ends its function (noreturn) returns to the next one
    if ((g = guest_fn_at(lr - 1)) && (!n || out[n - 1] != g)) out[n++] = g;
    for (int k = 0; k < 4096 && n < STALL_DEPTH; k++) {
        if (k && (g = guest_fn_at(pc - 1)) && (!n || out[n - 1] != g)) out[n++] = g;
        if (fp < bottom || fp + 16 > top || fp & 7) break;
        uint64_t next = *(uint64_t *)(uintptr_t)fp;
        pc = *(uint64_t *)(uintptr_t)(fp + 8) & 0x0000ffffffffffffull;  // lr, pointer-auth bits stripped
        if (next <= fp) break;
        fp = next;
    }
    return n;
}
static void *stall_watch(void *arg) {
    (void)arg;
    static StallStack seen[STALL_THREADS * 4];
    static int count[STALL_THREADS * 4];
    int nseen = 0, samples = 0;
    double began = 0;
    thread_act_t self = mach_thread_self();
    guest_fn_at(0);  // builds seh.c's table here, before any thread is suspended
    for (;;) {
        usleep(50000);
        double now = CACurrentMediaTime(), gap = now - STALL_PRESENT_END;
        if (gap < STALL_AT) {
            if (samples) {
                fprintf(stderr, "[stall] no Present for %.2f s (up %.2f), %d samples every 50 ms; guest stacks, innermost first:\n",
                        now - began, began, samples);
                for (int i = 0; i < nseen; i++) {
                    fprintf(stderr, "[stall]   thread %llu x%d:", (unsigned long long)seen[i].tid, count[i]);
                    for (int k = 0; k < seen[i].n; k++) fprintf(stderr, " %#llx", (unsigned long long)seen[i].fn[k]);
                    fprintf(stderr, "\n");
                }
            }
            samples = nseen = 0;
            continue;
        }
        if (samples >= STALL_SAMPLES) continue;
        if (!samples) began = STALL_PRESENT_END;
        samples++;
        thread_act_array_t list;
        mach_msg_type_number_t nt;
        if (task_threads(mach_task_self(), &list, &nt) != KERN_SUCCESS) continue;
        for (mach_msg_type_number_t i = 0; i < nt; i++) {
            StallStack s = {0};
            pthread_t pt = i < STALL_THREADS && list[i] != self ? pthread_from_mach_thread_np(list[i]) : NULL;
            if (pt) {
                uint64_t top = (uint64_t)(uintptr_t)pthread_get_stackaddr_np(pt), bottom = top - pthread_get_stacksize_np(pt);
                pthread_threadid_np(pt, &s.tid);
                if (thread_suspend(list[i]) == KERN_SUCCESS) {
                    s.n = stall_walk(list[i], bottom, top, s.fn);
                    thread_resume(list[i]);
                }
            }
            if (s.n) {
                int j = 0;
                while (j < nseen && !(seen[j].tid == s.tid && seen[j].n == s.n && !memcmp(seen[j].fn, s.fn, sizeof s.fn))) j++;
                if (j == nseen && nseen < (int)(sizeof seen / sizeof *seen)) seen[nseen] = s, count[nseen++] = 0;
                if (j < nseen) count[j]++;
            }
            mach_port_deallocate(mach_task_self(), list[i]);
        }
        vm_deallocate(mach_task_self(), (vm_address_t)list, nt * sizeof *list);
    }
    return NULL;
}
static void stall_watch_start(void) {
    pthread_t t;
    if (!pthread_create(&t, NULL, stall_watch, NULL)) pthread_detach(t);
}

// A minimized swap chain window (USER32_MINIMIZED, user32.c) and a covered one (SC_HIDDEN) are paced at 30 Hz below.
COM_METHOD(d3d11, IDXGISwapChain, Present) {  // (this, sync interval, flags)
    PRESENTS++;
    perf_tick();
    pt_report(PRESENTS);
    static double t0;  // AS64MAC_DRAW_LOG_SECONDS=<s>: log the frame after s seconds from the first Present
    static const char *dlog_s, *dump, *cap;  // read once (another thread may setenv: inspection 17.11 #5)
    if (!t0) t0 = CACurrentMediaTime(), dlog_s = getenv("AS64MAC_DRAW_LOG_SECONDS"), dump = getenv("AS64MAC_FRAME_DUMP"), cap = getenv("AS64MAC_SCREEN_CAPTURE");
    if (DLOG_AT < 0 && dlog_s && CACurrentMediaTime() - t0 >= atof(dlog_s)) DLOG_AT = PRESENTS + 1;
    if (dbgf()) fprintf(dbgf(), "p%d present sc %#llx bb %#llx\n", PRESENTS, (unsigned long long)ARG(0), (unsigned long long)rd64(ARG(0) + SC_BB));
    G ctx = rd64(rd64(ARG(0) + SC_DEV) + D_CTX);  // the device's immediate context
    // Stall diagnosis (background/occluded freeze, 2026-11-17): a gap > 1 s between Presents (the game itself did not
    // present) or a Present slower than 0.5 s is logged with where the time went and the window state.
    static double prev_end;
    double pt0 = CACurrentMediaTime(), pt_res = 0, pt_draw = 0;
    if (prev_end && pt0 - prev_end > 1.0) fprintf(stderr, "[d3d11] stall: %.1f s since the last Present returned (game did not present), up %.2f\n", pt0 - prev_end, pt0);
    // The game's own multiplayer quality drop (mp_quantjob.cpp ReduceVideoQuality, docs/TODO.md 93) only shows a chat
    // notice: log when its two first steps change. FrameCopied<int32> live value at +0x10 (build/syms.tsv, AS64 1.2.15).
    static int32_t q_light = -1, q_water = -1;
    int mapped = rt_image_base(0x14137c8b0ull) == 0x140000000ull;  // not in a test without as64.exe
    int32_t ql = mapped ? *(volatile int32_t *)(uintptr_t)(0x14137c8b0ull + 0x10) : -1;
    int32_t qw = mapped ? *(volatile int32_t *)(uintptr_t)(0x141383648ull + 0x10) : -1;
    if (mapped && (ql != q_light || qw != q_water) && q_light >= 0)
        fprintf(stderr, "[d3d11] quality changed: lighting %d -> %d, water %d -> %d at present %d (up %.2f)\n", q_light, ql, q_water, qw, PRESENTS, pt0);
    q_light = ql, q_water = qw;
    int pt_hidden = 0;
    @autoreleasepool {
        CAMetalLayer *l = HOBJ[rd64(ARG(0) + SC_LAYER)];
        id<MTLTexture> bb = resolved(ctx, tex_of(rd64(ARG(0) + SC_BB)));
        pt_res = CACurrentMediaTime();
        spec_new_frame(), dc_new_frame();
        fps_overlay(l);
        CGSize size = CGSizeMake(bb.width, bb.height);
        uint32_t fx_w = 0, fx_h = 0;
        if (fx_target(l, bb, &fx_w, &fx_h)) size = CGSizeMake(fx_w, fx_h);  // MetalFX: the drawable at the window's size
        if (!CGSizeEqualToSize(l.drawableSize, size)) l.drawableSize = size;  // SDL's view resets it when the window changes
        // Sync interval 0 (the game's "vertical sync" off): present at once, not at the next refresh.
        // shortcut: intervals 2-4 (every 2nd-4th refresh) present at every refresh like 1; AS64 passes only 0 or 1
        // (dx11_device.cpp Present), upgrade if a caller passes more.
        BOOL vsync = (uint32_t)ARG(1) != 0;
        if (l.displaySyncEnabled != vsync) {
            l.displaySyncEnabled = vsync;
            fprintf(stderr, "[d3d11] Present %d: sync interval %u, vsync %s\n", PRESENTS, (uint32_t)ARG(1), vsync ? "on" : "off");
        }
        // Minimized: nextDrawable would block ~1 s (no display), the game would measure ~1 fps and lower its video
        // settings ("video settings reduced", 2026-11-17). Windows returns at once: pace at 30 Hz (the frame is still
        // rendered: later frames may use its targets and queries) and skip the drawable.
        static double last_hidden;
        id<CAMetalDrawable> d = nil;
        // Covered by other windows (occlusionState not Visible) the layer gets no drawables either: same treatment.
        int li = (int)rd64(ARG(0) + SC_LAYER), covered = 0, ci = -1;
        for (int i = 0; i < 8; i++) if (SC_LAYERS[i] == (uint32_t)li) covered = SC_HIDDEN[i], ci = i;
        // Only a minimized window answers DXGI_STATUS_OCCLUDED, as on Windows (a windowed / borderless window covered
        // by others still gets S_OK there). AS64 1.2.x stops drawing after OCCLUDED until ResizeBuffers
        // (eDx11Device::Present keeps the flag at +0xd8, CanRender reads it), so a covered window answering OCCLUDED
        // froze the picture for 46-145 s (TODO 75). Covered: S_OK, paced at 30 Hz, no drawable.
        pt_hidden = USER32_MINIMIZED;
        if (USER32_MINIMIZED || covered) {
            static double last_check;
            double now = CACurrentMediaTime(), wait = last_hidden + 1.0 / 30 - now;
            // AppKit's occlusion state can stay "covered" after a burst of notifications (covered/visible/covered in
            // the same microsecond after ResizeBuffers): read it again on the main thread twice a second while covered.
            if (covered && now - last_check > 0.5) {
                last_check = now;
                int i = ci;
                dispatch_async(dispatch_get_main_queue(), ^{
                    CAMetalLayer *ml = HOBJ[SC_LAYERS[i]];
                    if (![ml.delegate isKindOfClass:NSView.class]) return;
                    NSWindow *w = ((NSView *)ml.delegate).window;
                    int h = w && !(w.occlusionState & NSWindowOcclusionStateVisible);
                    if (h != SC_HIDDEN[i]) fprintf(stderr, "[d3d11] up %.2f window of layer %d %s (checked again)\n",
                                                   CACurrentMediaTime(), i, h ? "covered" : "visible");
                    SC_HIDDEN[i] = h;
                });
            }
            if (wait > 0 && wait < 0.1) usleep((useconds_t)(wait * 1e6));
            last_hidden = CACurrentMediaTime();
        } else if (!((uint32_t)ARG(2) & 1)) d = [l nextDrawable];
        pt_draw = CACurrentMediaTime();
        if (d && size.width == d.texture.width && size.height == d.texture.height) {  // a drawable from before the resize: skip
            present_copy(cb(ctx), fx_w ? fx_upscale(cb(ctx), bb, fx_w, fx_h) : bb, d.texture);
            // Which drawables reach the screen (presentedTime 0: dropped by the compositor), for [perf] (TODO 77)
            [d addPresentedHandler:^(id<MTLDrawable> dr) { if (dr.presentedTime > 0) ST_SHOWN++; else ST_DROPPED++; }];
            [cb(ctx) presentDrawable:d];
        }
        uint32_t this_present = (uint32_t)PRESENTS;  // buffer pool: everything committed before this is done when it is
        [cb(ctx) addCompletedHandler:^(id<MTLCommandBuffer> b) { (void)b; if ((int32_t)(this_present - GPU_DONE) > 0) GPU_DONE = this_present; }];
        // AS64MAC_FRAME_DUMP=<absolute path prefix>: every 120th presented back buffer as <prefix><n>.bmp (BGRA),
        // to check rendering where the screen can't be captured.
        static int frame;
        if (dump && frame++ % 120 == 60) {  // copied out in stream order, so any storage mode works
            uint32_t w = (uint32_t)bb.width, h = (uint32_t)bb.height, hdr[13] = {54 + w * h * 4, 0, 54, 40, w, -h, 1 | 32 << 16, 0, w * h * 4, 2835, 2835, 0, 0};
            id<MTLBuffer> out = [MDEV newBufferWithLength:(NSUInteger)w * h * 4 options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> last = [cb(ctx) retain];
            id<MTLBlitCommandEncoder> b = [last blitCommandEncoder];
            [b copyFromTexture:bb sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
                      toBuffer:out destinationOffset:0 destinationBytesPerRow:w * 4 destinationBytesPerImage:(NSUInteger)w * h * 4];
            [b endEncoding];
            flush(ctx);
            [last waitUntilCompleted];
            [last release];
            char path[1024];
            snprintf(path, sizeof path, "%s%d.bmp", dump, frame / 120);
            uint8_t *px = out.contents;  // BMP is BGRA
            if (bb.pixelFormat == MTLPixelFormatRGBA8Unorm || bb.pixelFormat == MTLPixelFormatRGBA8Unorm_sRGB)
                for (size_t i = 0; i < (size_t)w * h * 4; i += 4) { uint8_t t = px[i]; px[i] = px[i + 2], px[i + 2] = t; }
            FILE *f = fopen(path, "wb");
            if (f) fwrite("BM", 1, 2, f), fwrite(hdr, 4, 13, f), fwrite(px, 4, (size_t)w * h, f), fclose(f);
            [out release];
        }
        // AS64MAC_FRAME_BURST=<prefix>: presents 2400..2639 (AS64MAC_FRAME_BURST_AT=<first present>: from there, TODO 83 briefing), an 800x400 crop at (400, 1000) of each, raw BGRA as
        // <prefix><n>_<ms>.raw, to count how many distinct video frames reach the screen (TODO 77). Waits for the GPU each.
        static const char *burst;
        static int bn, binit, b0 = 2400;
        if (!binit++) burst = getenv("AS64MAC_FRAME_BURST"), b0 = getenv("AS64MAC_FRAME_BURST_AT") ? atoi(getenv("AS64MAC_FRAME_BURST_AT")) : 2400;
        // AS64MAC_POKE32=<guest addr>=<value>: diagnostic only, writes a 32-bit value at present 600 (e.g. the r_overlap
        // console variable's int value, 0x142434298 in 1.2.15 (XmlUtils.cpp function-local static, set to 3 where its name
        // string 0x1410bcc60 is stored), which registers lazily after startup.at runs; TODO 77).
        static int pokes;
        if (pokes++ == 600) {
            const char *p = getenv("AS64MAC_POKE32");
            unsigned long long a; int v;
            if (p && sscanf(p, "%llx=%d", &a, &v) == 2)
                fprintf(stderr, "[d3d11] poke %#llx: %d -> %d\n", a, *(volatile int32_t *)(uintptr_t)a, v),
                *(volatile int32_t *)(uintptr_t)a = v;
        }
        if (pokes == 1200 && getenv("AS64MAC_PEEK32")) {  // AS64MAC_PEEK32=<guest addr>: prints it at present 1200
            unsigned long long a = strtoull(getenv("AS64MAC_PEEK32"), 0, 16);
            fprintf(stderr, "[d3d11] peek %#llx: %d\n", a, *(volatile int32_t *)(uintptr_t)a);
        }
        if (burst && bn++ >= b0 && bn <= b0 + 240 && bb.width >= 1200 && bb.height >= 1400) {
            id<MTLBuffer> out = [MDEV newBufferWithLength:800 * 400 * 4 options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> last = [cb(ctx) retain];
            id<MTLBlitCommandEncoder> b = [last blitCommandEncoder];
            [b copyFromTexture:bb sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(400, 1000, 0) sourceSize:MTLSizeMake(800, 400, 1)
                      toBuffer:out destinationOffset:0 destinationBytesPerRow:800 * 4 destinationBytesPerImage:800 * 400 * 4];
            [b endEncoding];
            flush(ctx);
            [last waitUntilCompleted];
            [last release];
            char path[1024];
            snprintf(path, sizeof path, "%s%03d_%.0f.raw", burst, bn - 2401, CACurrentMediaTime() * 1000);
            FILE *f = fopen(path, "wb");
            if (f) fwrite(out.contents, 800 * 400 * 4, 1, f), fclose(f);
            [out release];
        }
        // AS64MAC_SCREEN_CAPTURE=<absolute path prefix>: every 120th present, the whole display as the window server
        // composes it (<prefix><n>.png; previous frame). Needs no screen-recording permission: other apps' windows
        // are left out, our own window is shown as it reaches the screen (layer scaling included).
        static int shot;
        if (cap && shot++ % 120 == 60) {
            static CGImageRef (*grab)(CGRect, uint32_t, uint32_t, uint32_t);  // unavailable in the SDK headers, still exported
            if (!grab) grab = dlsym(RTLD_DEFAULT, "CGWindowListCreateImage");
            CGImageRef im = grab ? grab(CGRectInfinite, 1 /* on screen only */, 0, 0) : NULL;
            char path[1024];
            snprintf(path, sizeof path, "%s%d.png", cap, shot / 120);
            CFURLRef u = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
            CGImageDestinationRef dst = im ? CGImageDestinationCreateWithURL(u, CFSTR("public.png"), 1, NULL) : NULL;
            if (dst) CGImageDestinationAddImage(dst, im, NULL), CGImageDestinationFinalize(dst), CFRelease(dst);
            fprintf(stderr, "[d3d11] screen capture %s: %zux%zu, layer %.0fx%.0f x%.0f drawable %.0fx%.0f\n", path,
                    im ? CGImageGetWidth(im) : 0, im ? CGImageGetHeight(im) : 0, l.bounds.size.width, l.bounds.size.height,
                    l.contentsScale, l.drawableSize.width, l.drawableSize.height);
            if (im) CFRelease(im);
            CFRelease(u);
        }
        flush(ctx);
        // the frame latency (IDXGIDevice1): at most FRAME_LATENCY presents still running on the GPU, as DXGI blocks
        // Present; at most 1 s, should a completion never come
        for (int i = 0; i < 5000 && (int32_t)(this_present - GPU_DONE) > (int32_t)FRAME_LATENCY; i++) usleep(200);
    }
    sweep_dead();
    prev_end = CACurrentMediaTime();
    STALL_PRESENT_END = prev_end;
    static pthread_once_t stall_once = PTHREAD_ONCE_INIT;
    pthread_once(&stall_once, stall_watch_start);
    if (prev_end - pt0 > 0.5)
        fprintf(stderr, "[d3d11] stall: Present %d took %.2f s (resolve %.2f, drawable %.2f, rest %.2f); minimized %d hidden %d, up %.2f\n", PRESENTS,
                prev_end - pt0, pt_res - pt0, pt_draw - pt_res, prev_end - pt_draw, USER32_MINIMIZED, pt_hidden, pt0);
    static int was_hidden;
    if (pt_hidden != was_hidden) fprintf(stderr, "[d3d11] Present %d: %s\n", PRESENTS, pt_hidden ? "DXGI_STATUS_OCCLUDED" : "S_OK again"), was_hidden = pt_hidden;
    ret_i32(c, pt_hidden ? 0x087A0001 /* DXGI_STATUS_OCCLUDED */ : S_OK);
}

// ---- resources and views -------------------------------------------------------------------------------------
COM_METHOD(d3d11, ID3D11Texture2D, GetDesc) { memcpy(P(ARG(1)), P(ARG(0) + O_DESC), TEX2D_DESC_SIZE); }
COM_METHOD(d3d11, ID3D11Texture2D, GetDevice) { out_obj(ARG(1), rd64(ARG(0) + O_DEV)); }
COM_METHOD(d3d11, ID3D11Buffer, GetDesc) { memcpy(P(ARG(1)), P(ARG(0) + O_DESC), BUF_DESC_SIZE); }
// ID3D11Resource::GetType(this, D3D11_RESOURCE_DIMENSION *): BUFFER 1, TEXTURE2D 3 (the save game's preview.jpg asks).
COM_METHOD(d3d11, ID3D11Texture2D, GetType) { if (ARG(1)) wr32(ARG(1), 3); }
COM_METHOD(d3d11, ID3D11Buffer, GetType) { if (ARG(1)) wr32(ARG(1), 1); }
COM_METHOD(d3d11, ID3D11RenderTargetView, GetResource) { out_obj(ARG(1), rd64(ARG(0) + V_RES)); }
COM_METHOD(d3d11, ID3D11ShaderResourceView, GetResource) { out_obj(ARG(1), rd64(ARG(0) + V_RES)); }
COM_METHOD(d3d11, ID3D11DepthStencilView, GetResource) { out_obj(ARG(1), rd64(ARG(0) + V_RES)); }

// ---- uploads -------------------------------------------------------------------------------------------------
// UpdateSubresource(this, resource, subresource, const D3D11_BOX *{left, top, front, right, bottom, back} or NULL,
// src, row pitch, depth pitch). The data is copied now and blitted in the context's command buffer, so it lands in
// stream order (draws recorded before it still see the old contents).
// Buffer writes on the immediate context swap in a new MTLBuffer holding the whole shadow ("renaming") instead of a
// blit into the old one: a blit ends the open render pass, and a mission broke ~1800 passes per frame that way (each
// reloading and storing the 3456x2234 MSAA targets; build/pfc_run.txt). Command buffers keep the versions they bound.
// Old versions go to a pool per size and are reused once the GPU has finished the frame after the one that retired
// them (GPU_DONE, set by the Present command buffer's completion): allocating and freeing ~1900 MTLBuffers per frame
// cost a kernel call each, ~40% of the render thread plus 12% of the main thread (build/pfc_sample.txt 2026-11-16).
// Deferred contexts' writes are renames too: their command lists replay on the immediate context (see "deferred
// contexts"), and bind each buffer's version at execution as D3D reads it.
// Every write renames, up to VERSION_MAX bytes (the game's > 256 KB buffers broke 4-5 passes per present as blits,
// build/play_1955.txt); a pool keeps at most POOL_BYTES per size class (and always 4), so big buffers don't pile up.
// shortcut: larger buffers still blit (logged once per size); a rename copies the whole shadow, so a small update to
// a huge buffer costs a full copy on the CPU.
enum { VERSION_MAX = 16 << 20, POOL_BYTES = 64 << 20 };
static _Atomic uint32_t ST_RENAME, ST_BLITUP;
static struct OldBuf { id b; uint32_t present, size; } *OLDB;
static uint32_t NOLDB, CAPOLDB;
static pthread_mutex_t OLDB_LOCK = PTHREAD_MUTEX_INITIALIZER;  // OLDB and POOL
// A size class nothing took a buffer from for POOL_IDLE presents gives its buffers back (release_old_buffers): pools
// never shrank, so a match's dynamic buffer sizes kept up to POOL_BYTES each after it (TODO 75, menu after a match).
enum { NPOOL = 1024, POOL_MAX = 8192, POOL_IDLE = 1200 };  // size classes (open addressing), buffers kept per size
static struct Pool { uint32_t size, n, cap, used; id *v; } POOL[NPOOL];  // used: PRESENTS when last taken from
static struct Pool *pool_of(uint32_t size) {  // OLDB_LOCK held; NULL if the table is full
    for (uint32_t i = 0, h = size * 2654435761u % NPOOL; i < NPOOL; i++, h = (h + 1) % NPOOL)
        if (POOL[h].size == size || !POOL[h].size) { POOL[h].size = size; return &POOL[h]; }
    return NULL;
}
// The guest shadow of a buffer, created from the buffer's current bytes (initial data), so whole-shadow uploads
// and renames never replace bytes the game did not write with zeros.
// DEFAULT/IMMUTABLE buffers (Usage <= 1) can't be mapped, so the game never sees their shadow: it lives in host memory
// (an NSMutableData in HOBJ; B_SHADOW holds the slot, < 1<<18). Only DYNAMIC/STAGING shadows take guest heap
// (a mission's geometry shadowed in the 3 GB guest heap ran it out: "Failed to allocate memory", 2026-11-17).
static int shadow_host(G sh) { return sh && sh < (1u << 20); }  // a HOBJ slot (heap addresses are far above it)
static uint8_t *shadow_ptr(G sh) {
    return !sh ? NULL : shadow_host(sh) ? (uint8_t *)[(NSMutableData *)HOBJ[sh] mutableBytes] : (uint8_t *)P(sh);
}
// DYNAMIC buffers up to VERSION_MAX (teftiş 3 Ö4): the shadow is the current MTLBuffer's own memory (shared storage,
// and a host address is a guest address), so a NO_OVERWRITE Map/Unmap copies nothing: the game writes the buffer the
// GPU reads, as a Windows driver lets it (it promises not to touch bytes in flight). A WRITE_DISCARD, or any other
// write that may touch bytes in flight (a deferred context's replay), first moves the buffer to a fresh version
// holding the same bytes (alias_rename), and the shadow follows it. Before: the shadow was guest heap and every
// NO_OVERWRITE Unmap copied all of it (~60 x 4 MB a frame in the menu).
static int buf_alias(G res) { return rd32(res + O_DESC + 4) == 2 && rd32(res + O_DESC) <= VERSION_MAX; }
static void alias_rename(G res);
static uint8_t *buf_shadow(G res) {
    G sh = rd64(res + B_SHADOW);
    uint32_t size = rd32(res + O_DESC);
    if (!sh && buf_alias(res)) {
        sh = (G)(uintptr_t)[(id<MTLBuffer>)HOBJ[rd64(res + O_HOST)] contents];
        wr64(res + B_SHADOW, sh);
    }
    if (!sh) {
        id<MTLBuffer> b = HOBJ[rd64(res + O_HOST)];
        sh = rd32(res + O_DESC + 4) <= 1 ? hput_k([[NSMutableData alloc] initWithLength:size], HK_SHADOW, size) : heap_alloc(size);  // hput owns it
        wr64(res + B_SHADOW, sh);
        if (b.storageMode == MTLStorageModeShared) memcpy(shadow_ptr(sh), b.contents, size); else memset(shadow_ptr(sh), 0, size);
    }
    return shadow_ptr(sh);
}
static int buf_rename(G res) {
    uint32_t size = rd32(res + O_DESC);
    G sh = rd64(res + B_SHADOW);
    if (buf_alias(res)) { alias_rename(res); return 1; }
    if (size > VERSION_MAX || !sh) {
        static uint32_t logged[16];  // which sizes still blit
        for (int i = 0; i < 16; i++) if (logged[i] == size || (!logged[i] && (logged[i] = size, fprintf(stderr, "[d3d11] buffer of %u bytes (shadow %#llx): blit upload, not renamed\n", size, (unsigned long long)sh), 1))) break;
        return 0;
    }
    pthread_mutex_lock(&OLDB_LOCK);
    struct Pool *pl = pool_of(size);
    id<MTLBuffer> nb = pl && pl->n ? pl->v[--pl->n] : nil;
    if (pl) pl->used = (uint32_t)PRESENTS;
    pthread_mutex_unlock(&OLDB_LOCK);
    if (nb) memcpy(nb.contents, shadow_ptr(sh), size);
    else nb = [MDEV newBufferWithBytes:shadow_ptr(sh) length:size options:MTLResourceStorageModeShared];
    id old = (id)__atomic_exchange_n((void **)&HOBJ[rd64(res + O_HOST)], (void *)nb, __ATOMIC_ACQ_REL);
    pthread_mutex_lock(&OLDB_LOCK);
    if (NOLDB == CAPOLDB) OLDB = realloc(OLDB, (CAPOLDB = CAPOLDB ? 2 * CAPOLDB : 4096) * sizeof *OLDB);
    OLDB[NOLDB++] = (struct OldBuf){old, (uint32_t)PRESENTS, size};
    pthread_mutex_unlock(&OLDB_LOCK);
    ST_RENAME++;
    return 1;
}
static void alias_rename(G res) {
    uint32_t size = rd32(res + O_DESC);
    id<MTLBuffer> cur = HOBJ[rd64(res + O_HOST)];
    pthread_mutex_lock(&OLDB_LOCK);
    struct Pool *pl = pool_of(size);
    id<MTLBuffer> nb = pl && pl->n ? pl->v[--pl->n] : nil;
    if (pl) pl->used = (uint32_t)PRESENTS;
    pthread_mutex_unlock(&OLDB_LOCK);
    if (nb) memcpy(nb.contents, cur.contents, size);
    else nb = [MDEV newBufferWithBytes:cur.contents length:size options:MTLResourceStorageModeShared];
    id old = (id)__atomic_exchange_n((void **)&HOBJ[rd64(res + O_HOST)], (void *)nb, __ATOMIC_ACQ_REL);
    wr64(res + B_SHADOW, (G)(uintptr_t)nb.contents);
    pthread_mutex_lock(&OLDB_LOCK);
    if (NOLDB == CAPOLDB) OLDB = realloc(OLDB, (CAPOLDB = CAPOLDB ? 2 * CAPOLDB : 4096) * sizeof *OLDB);
    OLDB[NOLDB++] = (struct OldBuf){old, (uint32_t)PRESENTS, size};
    pthread_mutex_unlock(&OLDB_LOCK);
    ST_RENAME++;
}
static void release_old_buffers(void) {  // at Present: retired versions the GPU is done with go back to their pool
    pthread_mutex_lock(&OLDB_LOCK);
    uint32_t n = 0, done = GPU_DONE;
    for (uint32_t i = 0; i < NOLDB; i++) {
        if ((int32_t)(done - OLDB[i].present) < 2) { OLDB[n++] = OLDB[i]; continue; }
        struct Pool *pl = pool_of(OLDB[i].size);
        if (pl && pl->n < POOL_MAX && (pl->n < 4 || (uint64_t)(pl->n + 1) * OLDB[i].size <= POOL_BYTES)) {
            if (pl->n == pl->cap) pl->v = realloc(pl->v, (pl->cap = pl->cap ? 2 * pl->cap : 64) * sizeof *pl->v);
            pl->v[pl->n++] = OLDB[i].b;
        } else [OLDB[i].b release];
    }
    NOLDB = n;
    if (PRESENTS % 128 == 0)  // idle size classes: their buffers are the GPU's no longer (pooled after GPU_DONE)
        for (uint32_t i = 0; i < NPOOL; i++)
            if (POOL[i].n && (uint32_t)PRESENTS - POOL[i].used > POOL_IDLE) {
                for (uint32_t k = 0; k < POOL[i].n; k++) [POOL[i].v[k] release];
                POOL[i].n = 0;
            }
    pthread_mutex_unlock(&OLDB_LOCK);
}
static void pool_stats(uint32_t *nbuf, uint64_t *bytes, uint32_t *retiring) {  // [perf]
    *nbuf = 0, *bytes = 0;
    pthread_mutex_lock(&OLDB_LOCK);
    for (uint32_t i = 0; i < NPOOL; i++) *nbuf += POOL[i].n, *bytes += (uint64_t)POOL[i].n * POOL[i].size;
    *retiring = NOLDB;
    pthread_mutex_unlock(&OLDB_LOCK);
}
// The region of subresource sub a box (host pointer, or NULL: all of it) names, and its rows of texels / BC blocks.
static uint32_t tex_box(G res, uint32_t sub, const uint32_t *box, uint32_t *x, uint32_t *y, uint32_t *w, uint32_t *h) {
    id<MTLTexture> t = tex_of(res);
    uint32_t m = sub % rd32(res + O_DESC + 8);
    *x = 0, *y = 0, *w = t.width >> m ? (uint32_t)t.width >> m : 1, *h = t.height >> m ? (uint32_t)t.height >> m : 1;
    if (box) *x = box[0], *y = box[1], *w = box[3] - *x, *h = box[4] - *y;
    return is_bc(t.pixelFormat) ? (*h + 3) / 4 : *h;
}
static void tex_upload(id<MTLBlitCommandEncoder> b, G res, uint32_t sub, const uint32_t *box, const void *src, uint32_t pitch) {
    id<MTLTexture> t = tex_of(res);
    uint32_t mips = rd32(res + O_DESC + 8), m = sub % mips, slice = sub / mips, x, y, w, h;
    uint32_t rows = tex_box(res, sub, box, &x, &y, &w, &h);
    if (dbgf()) fprintf(dbgf(), "p%d update tex %#llx %ux%u pf %u sub %u box %u,%u %ux%u pitch %u\n", PRESENTS, (unsigned long long)res, (unsigned)t.width, (unsigned)t.height, (unsigned)t.pixelFormat, sub, x, y, w, h, pitch);
    id<MTLBuffer> st = [MDEV newBufferWithBytes:src length:(NSUInteger)pitch * rows options:MTLResourceStorageModeShared];
    [b copyFromBuffer:st sourceOffset:0 sourceBytesPerRow:pitch sourceBytesPerImage:(NSUInteger)pitch * rows
           sourceSize:MTLSizeMake(w, h, 1) toTexture:t destinationSlice:slice destinationLevel:m
    destinationOrigin:MTLOriginMake(x, y, 0)];
    [st release];
}
// box and src are host pointers (the game's memory, or a command list's copy of it).
static void update_sub(G ctx, G res, uint32_t sub, const uint32_t *box, const void *src, uint32_t pitch) {
    int isbuf = rd64(res) == BUFFER_VT;
    if (!isbuf && !box && sub == 0) {  // a whole big texture: a video frame (TODO 77); count those that differ from the last
        id<MTLTexture> t = tex_of(res);
        if (t.width >= 512) {
            static uint64_t last;
            uint64_t hsh = 1469598103934665603ull;
            for (uint32_t r = 0; r < t.height; r += 7)
                for (uint32_t k = 0; k < pitch; k += 64) hsh = (hsh ^ ((const uint8_t *)src)[(size_t)r * pitch + k]) * 1099511628211ull;
            ST_TMAP++, ST_TMAP_W = (uint32_t)t.width, ST_TMAP_H = (uint32_t)t.height;
            if (hsh != last) ST_TDIFF++, last = hsh;
            static const char *dump;  // AS64MAC_VIDEO_DUMP=<prefix>: the first 240 frames raw (<prefix><n>.raw, pitch x height)
            static int dn, init, dw;  // AS64MAC_VIDEO_DUMP_WIDTH: only textures this wide
            if (!init++) dump = getenv("AS64MAC_VIDEO_DUMP"), dw = getenv("AS64MAC_VIDEO_DUMP_WIDTH") ? atoi(getenv("AS64MAC_VIDEO_DUMP_WIDTH")) : 0;
            if (dump && dn < 240 && (!dw || t.width == (NSUInteger)dw)) {
                char fn[512];
                snprintf(fn, sizeof fn, "%s%03d_%u.raw", dump, dn++, pitch);
                FILE *f = fopen(fn, "wb");
                if (f) fwrite(src, pitch, t.height, f), fclose(f);
            }
        }
    }
    uint32_t off = isbuf && box ? box[0] : 0, len = isbuf ? (box ? box[3] - off : rd32(res + O_DESC)) : 0, x, y, w, h;
    if (deferred(ctx)) {  // res, sub, box given, box[6] (3 words), pitch, data length, data
        if (!isbuf) len = pitch * tex_box(res, sub, box, &x, &y, &w, &h);
        uint64_t *p = rec_op(ctx_of(ctx), OP_UPDATE, 8, len);
        p[0] = res, p[1] = sub, p[2] = box != NULL, p[6] = pitch, p[7] = len;
        if (box) memcpy(p + 3, box, 24);
        memcpy(p + 8, src, len);
        rec_hold(ctx_of(ctx), res);
        return;
    }
    if (isbuf && buf_alias(res)) {  // a fresh version first: the bytes may be in flight
        buf_shadow(res), alias_rename(res);
        memcpy(buf_shadow(res) + off, src, len);
        return;
    }
    if (isbuf) {  // the Map shadow follows, or a later partial Map would upload stale bytes over this (and the draw log reads it)
        memcpy(buf_shadow(res) + off, src, len);
        if (buf_rename(res)) return;
    }
    @autoreleasepool {
        id<MTLBlitCommandEncoder> b = [cbw(ctx, isbuf ? WHY_UPD_BUF : WHY_UPD_TEX) blitCommandEncoder];
        if (isbuf) {
            id<MTLBuffer> st = [MDEV newBufferWithBytes:src length:len options:MTLResourceStorageModeShared];
            [b copyFromBuffer:st sourceOffset:0 toBuffer:HOBJ[rd64(res + O_HOST)] destinationOffset:off size:len];
            [st release];
        } else tex_upload(b, res, sub, box, src, pitch);
        [b endEncoding];
    }
}
COM_METHOD(d3d11, ID3D11DeviceContext, UpdateSubresource) {
    if (ARG(1) && ARG(4)) update_sub(ARG(0), ARG(1), U(2), (const uint32_t *)host_ptr(ARG(3)), P(ARG(4)), U(5));
}
// ID3D11DeviceContext1::UpdateSubresource1(this, resource, subresource, box, src, row pitch, depth pitch, flags):
// D3D11_COPY_NO_OVERWRITE / DISCARD only promise what the game won't touch; the update is the same.
COM_METHOD(d3d11, ID3D11DeviceContext, UpdateSubresource1) {
    if (ARG(1) && ARG(4)) update_sub(ARG(0), ARG(1), U(2), (const uint32_t *)host_ptr(ARG(3)), P(ARG(4)), U(5));
}

// Copies, recorded as blits. Textures: (dst, dst subresource, x, y, z, src, src subresource, box (host pointer) or NULL).
static void copy_region(G ctx, G dst, uint32_t dsub, uint32_t dx, uint32_t dy, G src, uint32_t ssub, const uint32_t *box) {
    if (deferred(ctx)) {  // dst, dsub, dx, dy, src, ssub, box given, box[6] (3 words)
        uint64_t *p = rec_op(ctx_of(ctx), OP_COPY, 10, 0);
        p[0] = dst, p[1] = dsub, p[2] = dx, p[3] = dy, p[4] = src, p[5] = ssub, p[6] = box != NULL;
        if (box) memcpy(p + 7, box, 24);
        rec_hold(ctx_of(ctx), dst), rec_hold(ctx_of(ctx), src);
        return;
    }
    if (rd64(dst) != BUFFER_VT) dc_touch(tex_of(src)), dc_touch(tex_of(dst));  // (a copy into it counts as a read: kept)
    @autoreleasepool {
        id<MTLBlitCommandEncoder> b = [cbw(ctx, WHY_COPY) blitCommandEncoder];
        if (rd64(dst) == BUFFER_VT) {
            uint32_t off = box ? box[0] : 0, len = box ? box[3] - off : rd32(src + O_DESC);
            [b copyFromBuffer:HOBJ[rd64(src + O_HOST)] sourceOffset:off toBuffer:HOBJ[rd64(dst + O_HOST)] destinationOffset:dx size:len];
        } else {
            id<MTLTexture> s = tex_of(src), d = tex_of(dst);
            uint32_t sm = rd32(src + O_DESC + 8), dm = rd32(dst + O_DESC + 8), m = ssub % sm;
            uint32_t x = 0, y = 0, w = s.width >> m ? (uint32_t)s.width >> m : 1, h = s.height >> m ? (uint32_t)s.height >> m : 1;
            if (box) x = box[0], y = box[1], w = box[3] - x, h = box[4] - y;
            if (s.sampleCount != d.sampleCount) {  // D3D forbids it; Metal's blit would be undefined
                static int logged;
                if (!logged++) fprintf(stderr, "[d3d11] copy between %u- and %u-sample textures: skipped\n", (unsigned)s.sampleCount, (unsigned)d.sampleCount);
                [b endEncoding];
                return;
            }
            if (dbgf()) fprintf(dbgf(), "p%d copy %#llx -> %#llx thread %u: %ux%u pf %u (%u,%u %ux%u) -> %ux%u pf %u at %u,%u\n", PRESENTS, (unsigned long long)src, (unsigned long long)dst, pthread_mach_thread_np(pthread_self()), (unsigned)s.width, (unsigned)s.height, (unsigned)s.pixelFormat, x, y, w, h, (unsigned)d.width, (unsigned)d.height, (unsigned)d.pixelFormat, dx, dy);
            [b copyFromTexture:s sourceSlice:ssub / sm sourceLevel:m sourceOrigin:MTLOriginMake(x, y, 0) sourceSize:MTLSizeMake(w, h, 1)
                     toTexture:d destinationSlice:dsub / dm destinationLevel:dsub % dm destinationOrigin:MTLOriginMake(dx, dy, 0)];
        }
        [b endEncoding];
    }
}
COM_METHOD(d3d11, ID3D11DeviceContext, CopySubresourceRegion) {  // (this, dst, dst sub, x, y, z, src, src sub, box)
    if (ARG(1) && ARG(6)) copy_region(ARG(0), ARG(1), U(2), U(3), U(4), ARG(6), U(7), (const uint32_t *)host_ptr(ARG(8)));
}
COM_METHOD(d3d11, ID3D11DeviceContext, CopySubresourceRegion1) {  // (... , copy flags): the flags only promise
    if (ARG(1) && ARG(6)) copy_region(ARG(0), ARG(1), U(2), U(3), U(4), ARG(6), U(7), (const uint32_t *)host_ptr(ARG(8)));
}
// ---- depth not stored (TODO 58; AS64MAC_DEPTH_DONTCARE=1, off by default: the user decides) --------------------------
// Every pass stores its depth (attach). An MSAA depth texture's contents after a pass are dead when the next thing done
// to it overwrites it without reading it: a pass that clears depth (and stencil). The game's frames repeat, so a pass
// whose depth was dead after it in each of the last DC_STREAK frames (same position among that texture's passes in the
// frame, same first colour target) opens with storeAction DontCare for depth and stencil, saving the 8x MSAA depth
// write. Wrong guess (the next thing reads it: a pass that loads it, an SRV of it, a copy or resolve from it): that use
// sees undefined depth for one frame, and the guess turns itself off for the rest of the run (logged).
// shortcut: MSAA depth textures of one slice and one mip, immediate context only (a deferred context turns it off: its
// replayed passes and recorded copies are not in one order here); widen it if other depth targets turn out to matter.
enum { DC_PASSES = 64, DC_STREAK = 8 };
static struct DcTex { id tex; uint32_t pos, last; int guessed; void *col[DC_PASSES]; uint8_t streak[DC_PASSES]; } DCT[8];
static int DC_ON = -1;
static uint32_t NDCT;
static pthread_mutex_t DC_LOCK = PTHREAD_MUTEX_INITIALIZER;
static int dc_candidate(id<MTLTexture> t) {
    return t && t.sampleCount > 1 && t.arrayLength == 1 && t.mipmapLevelCount == 1 && is_depth(t.pixelFormat);
}
static struct DcTex *dc_of(id t, int make) {  // DC_LOCK held
    for (uint32_t i = 0; i < NDCT; i++) if (DCT[i].tex == t) return &DCT[i];
    if (!make) return NULL;
    static uint32_t next;
    struct DcTex *d = NDCT < N(DCT) ? &DCT[NDCT++] : &DCT[next++ % N(DCT)];
    [d->tex release];
    memset(d, 0, sizeof *d);
    d->tex = [t retain];  // retained: a new texture at the same address isn't taken for it
    return d;
}
static void dc_event(struct DcTex *d, int reads) {  // DC_LOCK held: something reads d->tex (1) or overwrites it (0)
    if (!d->last) return;  // settles the fate of its last pass
    uint32_t k = d->last - 1;
    if (reads && d->guessed && DC_ON > 0) {
        id<MTLTexture> t = d->tex;
        fprintf(stderr, "[d3d11] depth DontCare guess wrong: pass %u on a %lux%lu MSAA depth texture was read after it (present %d); off for this run\n",
                k, (unsigned long)t.width, (unsigned long)t.height, PRESENTS);
        DC_ON = 0;
    }
    reads ? ST_DC_READ++ : ST_DC_DEAD++;
    if (k < DC_PASSES) d->streak[k] = reads ? 0 : d->streak[k] < 255 ? d->streak[k] + 1 : 255;
    d->last = 0, d->guessed = 0;
}
static void dc_pass(MTLRenderPassDescriptor *rp, int guess) {  // a pass opens with rp (its clears already set)
    if (DC_ON < 0) {
        const char *e = getenv("AS64MAC_DEPTH_DONTCARE");
        DC_ON = e && *e == '1';
        if (DC_ON) fprintf(stderr, "[d3d11] depth DontCare guess on (AS64MAC_DEPTH_DONTCARE=1)\n");
    }
    if (DC_ON <= 0) return;
    id<MTLTexture> t = rp.depthAttachment.texture;
    if (t) ST_DC_DEPTH++;
    if (!dc_candidate(t)) return;
    if (NCTX > 1) { DC_ON = 0; fprintf(stderr, "[d3d11] depth DontCare guess off: a deferred context exists\n"); return; }
    int st = has_stencil(t.pixelFormat), sat = rp.stencilAttachment.texture != nil;
    int reads = rp.depthAttachment.loadAction == MTLLoadActionLoad || (st && sat && rp.stencilAttachment.loadAction == MTLLoadActionLoad);
    void *col = (void *)rp.colorAttachments[0].texture;
    pthread_mutex_lock(&DC_LOCK);
    struct DcTex *d = dc_of(t, 1);
    dc_event(d, reads);
    uint32_t k = d->pos++;
    int g = 0;
    if (k < DC_PASSES) {
        if (d->col[k] != col) d->streak[k] = 0, d->col[k] = col;  // another pass in this position: learn it again
        g = guess && DC_ON > 0 && d->streak[k] >= DC_STREAK && (!st || sat);
    }
    if (g) {
        rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        if (st) rp.stencilAttachment.storeAction = MTLStoreActionDontCare;
        ST_DC_DROP++;
    }
    ST_DC_PASS++;
    d->last = k + 1, d->guessed = g;
    pthread_mutex_unlock(&DC_LOCK);
}
static void dc_touch(id<MTLTexture> t) {  // t is read outside a pass rendering to it (SRV, copy, resolve)
    if (DC_ON <= 0 || !dc_candidate(t)) return;
    pthread_mutex_lock(&DC_LOCK);
    struct DcTex *d = dc_of(t, 0);
    if (d) dc_event(d, 1);
    pthread_mutex_unlock(&DC_LOCK);
}
static void dc_new_frame(void) {
    if (DC_ON <= 0) return;
    pthread_mutex_lock(&DC_LOCK);
    for (uint32_t i = 0; i < NDCT; i++) DCT[i].pos = 0;
    pthread_mutex_unlock(&DC_LOCK);
}

// ---- resolves --------------------------------------------------------------------------------------------------
// P7b: an MSAA resolve of the colour attachment of the open render pass is folded into that pass (storeAction
// StoreAndMultisampleResolve) instead of a pass of its own that loads and stores the whole MSAA target again. The
// resolve target must be in the pass descriptor when the pass opens, so it is guessed: per MSAA texture, the
// sequence of targets it was resolved into during the last frame (the game's frames repeat). The guessed attachment
// gets storeAction Unknown; end_enc stores it plainly unless the resolve that comes next is the guessed one.
static struct Spec { id src; id dst[8]; uint32_t lvl[8], sl[8], n, pos; } SPEC[16];
static uint32_t NSPEC;
static _Atomic uint32_t ST_FOLD;
static struct Spec *spec_of(id src, int make) {  // immediate context only (D3D: one thread at a time)
    for (uint32_t i = 0; i < NSPEC; i++) if (SPEC[i].src == src) return &SPEC[i];
    if (!make) return NULL;
    static uint32_t next;
    struct Spec *s = NSPEC < N(SPEC) ? &SPEC[NSPEC++] : &SPEC[next++ % N(SPEC)];
    [s->src release];
    for (uint32_t i = 0; i < s->n; i++) [s->dst[i] release];
    memset(s, 0, sizeof *s);
    s->src = [src retain];  // retained so a new texture at the same address isn't taken for it
    return s;
}
static void spec_new_frame(void) { for (uint32_t i = 0; i < NSPEC; i++) SPEC[i].pos = 0; }
static uint32_t guess_resolve(MTLRenderPassColorAttachmentDescriptor *a, id<MTLTexture> base) {
    struct Spec *s = base.sampleCount > 1 ? spec_of(base, 0) : NULL;
    if (!s || s->pos >= s->n || a.texture != base || ((id<MTLTexture>)s->dst[s->pos]).pixelFormat != base.pixelFormat) return 0;
    a.resolveTexture = s->dst[s->pos], a.resolveLevel = s->lvl[s->pos], a.resolveSlice = s->sl[s->pos];
    a.storeAction = MTLStoreActionUnknown;
    return 1;
}
// The resolve src (MSAA, base texture) -> d (level, slice) happens now: folded into x's open pass if it guessed it
// (returns 1), else learned for the next frame (0: the caller resolves). dres: d's guest resource (pending clears).
static int fold_resolve(Ctx *x, id<MTLTexture> src, id<MTLTexture> d, uint32_t lvl, uint32_t sl, G dres) {
    struct Spec *s = spec_of(src, 1);
    int hit = s->pos < s->n && s->dst[s->pos] == d && s->lvl[s->pos] == lvl && s->sl[s->pos] == sl;
    for (uint32_t k = 0; hit && k < x->npend; k++) hit = rd64(x->pend[k].view + V_RES) != dres;  // that clear goes first
    int i = 0;
    while (hit && i < 8 && !(x->spec >> i & 1 && x->enc_rtv[i] && tex_of(rd64(x->enc_rtv[i] + V_RES)) == src)) i++;
    if (hit && i < 8) {
        [x->enc setColorStoreAction:MTLStoreActionStoreAndMultisampleResolve atIndex:i];
        x->spec &= ~(1u << i);
        if (PT_OPEN >= 0 && PT_OPEN < PT_MAX) PT_SEQ[PT_OPEN].why = WHY_FOLD;  // pass order log: "resolve folded"
        end_enc(x);
        ST_FOLD++;
    } else if (!hit && s->pos < N(s->dst)) {
        if (s->pos < s->n) [s->dst[s->pos] release]; else s->n = s->pos + 1;
        s->dst[s->pos] = [d retain], s->lvl[s->pos] = lvl, s->sl[s->pos] = sl;
    }
    s->pos++;
    return hit && i < 8;
}

// (this, dst, dst subresource, src, src subresource, format): the MSAA resolve of a render pass with nothing drawn,
// in stream order (or folded into the open pass, above). A single-sampled source is a plain copy. shortcut: the
// format argument is not applied (the resolve uses the textures' own formats; logged if it differs from the source's).
static void resolve(G ctx, G dst, uint32_t dsub, G src, uint32_t ssub, uint32_t fmt) {
    if (!dst || !src) return;
    if (deferred(ctx)) {
        uint64_t *p = rec_op(ctx_of(ctx), OP_RESOLVE, 5, 0);
        p[0] = dst, p[1] = dsub, p[2] = src, p[3] = ssub, p[4] = fmt;
        rec_hold(ctx_of(ctx), dst), rec_hold(ctx_of(ctx), src);
        return;
    }
    id<MTLTexture> s = tex_of(src), d = tex_of(dst);
    dc_touch(s);
    if (fmt != rd32(src + O_DESC + 16)) {
        static int logged;
        if (!logged++) fprintf(stderr, "[d3d11] ResolveSubresource format %u, source format %u: source's used\n", fmt, rd32(src + O_DESC + 16));
    }
    if (s.sampleCount <= 1) return copy_region(ctx, dst, dsub, 0, 0, src, ssub, NULL);
    uint32_t dm = rd32(dst + O_DESC + 8);
    if (is_depth(s.pixelFormat)) {  // (D3D11 itself allows no depth formats here; done as Metal can: sample 0's depth)
        if (d.pixelFormat != s.pixelFormat || !(d.usage & MTLTextureUsageRenderTarget)) {
            static int logged;
            if (!logged++) fprintf(stderr, "[d3d11] ResolveSubresource of a depth texture into format %u (Metal %d): skipped\n", rd32(dst + O_DESC + 16), (int)d.pixelFormat);
            return;
        }
        @autoreleasepool {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            MTLRenderPassDepthAttachmentDescriptor *a = rp.depthAttachment;
            a.texture = s, a.slice = ssub, a.loadAction = MTLLoadActionLoad, a.storeAction = MTLStoreActionStoreAndMultisampleResolve;
            a.resolveTexture = d, a.resolveLevel = dsub % dm, a.resolveSlice = dsub / dm, a.depthResolveFilter = MTLMultisampleDepthResolveFilterSample0;
            [[cbw(ctx, WHY_RESOLVE) renderCommandEncoderWithDescriptor:rp] endEncoding];
        }
        return;
    }
    if (fold_resolve(ctx_of(ctx), s, d, dsub % dm, dsub / dm, dst)) return;
    @autoreleasepool {
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        MTLRenderPassColorAttachmentDescriptor *a = rp.colorAttachments[0];
        a.texture = s, a.slice = ssub, a.loadAction = MTLLoadActionLoad, a.storeAction = MTLStoreActionStoreAndMultisampleResolve;  // the source is drawn on after
        a.resolveTexture = d, a.resolveLevel = dsub % dm, a.resolveSlice = dsub / dm;
        [[cbw(ctx, WHY_RESOLVE) renderCommandEncoderWithDescriptor:rp] endEncoding];
    }
}
COM_METHOD(d3d11, ID3D11DeviceContext, ResolveSubresource) { resolve(ARG(0), ARG(1), U(2), ARG(3), U(4), U(5)); }
static void copy_resource(G ctx, G dst, G src) {  // every subresource
    if (!dst || !src) return;
    if (deferred(ctx)) {  // the subresource count is the source's at execution
        uint64_t *p = rec_op(ctx_of(ctx), OP_COPYRES, 2, 0);
        p[0] = dst, p[1] = src;
        rec_hold(ctx_of(ctx), dst), rec_hold(ctx_of(ctx), src);
        return;
    }
    if (rd64(dst) == BUFFER_VT) return copy_region(ctx, dst, 0, 0, 0, src, 0, NULL);
    uint32_t n = rd32(src + O_DESC + 8) * rd32(src + O_DESC + 12);
    for (uint32_t i = 0; i < n; i++) copy_region(ctx, dst, i, 0, 0, src, i, NULL);
}
COM_METHOD(d3d11, ID3D11DeviceContext, CopyResource) {  // (this, dst, src)
    if (dbgf() && ARG(1) && rd64(ARG(1)) != BUFFER_VT && tex_of(ARG(1)).width == 960) {  // TODO 77: who copies the video frame
        static int n;
        if (n++ < 4) {
            fprintf(dbgf(), "p%d CopyResource video, stack code:", PRESENTS);
            for (int i = 0, k = 0; i < 400 && k < 12; i++) { uint64_t v = rd64(c->rsp + 8 * (uint64_t)i); if (rt_image_base(v) == 0x140000000ull) fprintf(dbgf(), " %#llx", (unsigned long long)v), k++; }
            fprintf(dbgf(), "\n");
        }
    }
    copy_resource(ARG(0), ARG(1), ARG(2));
}

// ---- state objects: { vt, ref, device, desc, host } ------------------------------------------------------------
// The descs are kept as given; depth-stencil and sampler states also get their Metal object now (host, in HOBJ).
// Blend and rasterizer descs go into pipelines / encoder state at draw time.
static const char *const STATE_M[] = {"QueryInterface", "AddRef", "Release", "GetDevice", "GetPrivateData",
    "SetPrivateData", "SetPrivateDataInterface", "GetDesc"};
// D3D11_DEPTH_STENCIL_DESC: DepthEnable @0, DepthWriteMask @4, DepthFunc @8, StencilEnable @12, StencilReadMask @16
// (byte), StencilWriteMask @17, FrontFace @20 / BackFace @36 {FailOp, DepthFailOp, PassOp, Func}. D3D11 comparison and
// stencil-op enums are Metal's plus one.
// State objects: { vt, ref, device, desc @ST_DESC, host slot after the desc (8-aligned) }.
enum { ST_DESC = 24 };
#define ST_HOST(SIZE) (ST_DESC + (((SIZE) + 7) & ~7))
static uint32_t make_DepthStencilState(G d) {
    MTLDepthStencilDescriptor *dd = [[MTLDepthStencilDescriptor new] autorelease];
    if (rd32(d)) dd.depthCompareFunction = rd32(d + 8) - 1, dd.depthWriteEnabled = rd32(d + 4) != 0;
    for (int i = 0; i < 2 && rd32(d + 12); i++) {
        G f = d + 20 + 16 * (uint64_t)i;
        MTLStencilDescriptor *sd = [[MTLStencilDescriptor new] autorelease];
        sd.stencilFailureOperation = rd32(f) - 1, sd.depthFailureOperation = rd32(f + 4) - 1;
        sd.depthStencilPassOperation = rd32(f + 8) - 1, sd.stencilCompareFunction = rd32(f + 12) - 1;
        sd.readMask = rd8(d + 16), sd.writeMask = rd8(d + 17);
        if (i) dd.backFaceStencil = sd; else dd.frontFaceStencil = sd;
    }
    return hput([MDEV newDepthStencilStateWithDescriptor:dd]);
}
// D3D11_SAMPLER_DESC: Filter @0, AddressU/V/W @4, MipLODBias @16, MaxAnisotropy @20, ComparisonFunc @24,
// BorderColor @28, MinLOD @44, MaxLOD @48. Filter bits: mip linear 1, mag linear 4, min linear 0x10,
// anisotropic 0x40, comparison 0x80.
static uint32_t make_SamplerState(G d) {
    static const MTLSamplerAddressMode ADDR[] = {MTLSamplerAddressModeRepeat, MTLSamplerAddressModeRepeat,
        MTLSamplerAddressModeMirrorRepeat, MTLSamplerAddressModeClampToEdge, MTLSamplerAddressModeClampToBorderColor,
        MTLSamplerAddressModeMirrorClampToEdge};
    uint32_t f = rd32(d);
    MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor new] autorelease];
    sd.minFilter = f & 0x10 ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    sd.magFilter = f & 4 ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    sd.mipFilter = f & 1 ? MTLSamplerMipFilterLinear : MTLSamplerMipFilterNearest;
    if (f & 0x40) {
        sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear, sd.mipFilter = MTLSamplerMipFilterLinear;
        uint32_t a = rd32(d + 20);
        sd.maxAnisotropy = a < 1 ? 1 : a > 16 ? 16 : a;
    }
    sd.sAddressMode = ADDR[rd32(d + 4) % 6], sd.tAddressMode = ADDR[rd32(d + 8) % 6], sd.rAddressMode = ADDR[rd32(d + 12) % 6];
    if (f & 0x80) sd.compareFunction = rd32(d + 24) - 1;
    // shortcut: Metal has three border colours; nearest of them (transparent black, opaque black / white by alpha, red).
    // The game uses no border addressing (none of its samplers, menu and Arsenal); another colour is logged.
    if ((rd32(d + 4) == 4 || rd32(d + 8) == 4 || rd32(d + 12) == 4)) {
        float r = rdf32(d + 28), g = rdf32(d + 32), b = rdf32(d + 36), a = rdf32(d + 40);
        if (!(r == g && g == b && (r == 0 || r == 1) && (a == 1 || (a == 0 && r == 0))))
            fprintf(stderr, "[d3d11] sampler border colour %g %g %g %g: nearest of Metal's three used\n", r, g, b, a);
    }
    sd.borderColor = rdf32(d + 40) < 0.5f ? MTLSamplerBorderColorTransparentBlack
                   : rdf32(d + 28) < 0.5f ? MTLSamplerBorderColorOpaqueBlack : MTLSamplerBorderColorOpaqueWhite;
    sd.lodMinClamp = rdf32(d + 44) > 0 ? rdf32(d + 44) : 0;
    sd.lodMaxClamp = rdf32(d + 48);
    sd.lodBias = rdf32(d + 16);
    return hput([MDEV newSamplerStateWithDescriptor:sd]);
}
// D3D11_BLEND_DESC 264, D3D11_DEPTH_STENCIL_DESC 52, D3D11_RASTERIZER_DESC 40, D3D11_SAMPLER_DESC 52
#define STATE(IFACE, SIZE, MAKE)                                                                            \
    static G IFACE##_VT;                                                                                   \
    COM_METHOD(d3d11, ID3D11Device, Create##IFACE) {  /* (this, desc, out) */                               \
        if (!ARG(1)) return ret_i32(c, E_INVALIDARG);                                                      \
        if (!ARG(2)) return ret_i32(c, 1 /* S_FALSE */);                                                   \
        if (!IFACE##_VT) IFACE##_VT = com_vtable("d3d11.dll", "ID3D11" #IFACE, STATE_M, N(STATE_M));       \
        G o = com_new(IFACE##_VT, ST_HOST(SIZE) + 8);                                                      \
        NSTATE++;                                                                                          \
        wr64(o + O_DEV, ARG(0));                                                                           \
        memcpy(P(o + ST_DESC), P(ARG(1)), SIZE);                                                           \
        uint32_t (*make)(G) = MAKE;                                                                        \
        @autoreleasepool { if (make) wr64(o + ST_HOST(SIZE), make(o + ST_DESC)); }                         \
        wr64(ARG(2), o);                                                                                   \
        ret_i32(c, S_OK);                                                                                  \
    }                                                                                                      \
    COM_METHOD(d3d11, ID3D11##IFACE, GetDesc) { memcpy(P(ARG(1)), P(ARG(0) + ST_DESC), SIZE); }           \
    COM_METHOD(d3d11, ID3D11##IFACE, GetDevice) { out_obj(ARG(1), rd64(ARG(0) + O_DEV)); }
STATE(BlendState, 264, NULL)
STATE(DepthStencilState, 52, make_DepthStencilState)
STATE(RasterizerState, 40, NULL)
STATE(SamplerState, 52, make_SamplerState)
enum { DSS_HOST = ST_HOST(52), SAMP_HOST = ST_HOST(52) };

// ---- shaders: { vt, ref, device, bytecode copy @24, length @32, host shader @40 } -----------------------------------
// Vertex and pixel shaders are translated to MSL now (dxbc_msl.c) and compiled by Metal in the background; a draw
// waits for its shaders. Identical bytecode (same DXBC checksum) shares one compiled function. A shader that doesn't
// translate or compile is logged once and draws using it are skipped. AS64MAC_SHADER_DUMP=<dir> writes each one to
// <dir>/<kind>_<n>.dxbc for offline work on the translator.
static const char *const SHADER_M[] = {"QueryInterface", "AddRef", "Release", "GetDevice", "GetPrivateData",
    "SetPrivateData", "SetPrivateDataInterface"};
typedef struct {
    int state;  // 0 compiling, 1 ready, -1 failed
    id<MTLFunction> fn;
    DxbcInfo info;
    uint8_t sum[20];  // DXBC checksum + length
    char name[16];
    uint16_t cbs;       // constant buffer slots the MSL declares
    uint8_t tex[128];   // texture slots it declares: TT index
    uint8_t ntex, texs[128];  // the slots with tex[i] != 0, ascending: draw() walks only these
    uint8_t sb[6];      // structured buffers: t slot + 1 of the one at Metal buffer 24 + k (dxbc_msl.c SB_SLOT)
    uint8_t dummied[16];  // slots already logged as bound by the game but replaced by a dummy
} Shader;
// MSL texture declarations -> the Metal texture type (and depth-ness) the bound texture must have.
static const struct { const char *msl; MTLTextureType type; int depth; } TT[] = {{""},
    {"texture2d", MTLTextureType2D}, {"texture2d_array", MTLTextureType2DArray}, {"texturecube", MTLTextureTypeCube},
    {"texture2d_ms", MTLTextureType2DMultisample}, {"depth2d", MTLTextureType2D, 1},
    {"depth2d_array", MTLTextureType2DArray, 1}, {"depthcube", MTLTextureTypeCube, 1}};
// Reads the resource declarations of main0's signature ("    texture2d<float> t0 [[texture(0)]]," etc.).
static int parse_decls(Shader *s, const char *msl) {
    for (const char *l = msl; l; l = strchr(l, '\n'), l = l ? l + 1 : NULL) {
        char ty[32];
        int r, k;
        if (sscanf(l, " constant float4 *cb%d [[buffer", &r) == 1 && r >= 0 && r < 14) s->cbs |= 1u << r;
        else if (sscanf(l, " device const uint *sb%d [[buffer(%d)", &r, &k) == 2 && r >= 0 && r < 128 && k >= 24 && k < 30) s->sb[k - 24] = (uint8_t)(r + 1);
        else if (sscanf(l, " %31[a-z0-9_]<float> t%d [[texture", ty, &r) == 2 && r >= 0 && r < 128) {
            for (k = 1; k < N(TT) && strcmp(TT[k].msl, ty); k++) {}
            if (k == N(TT)) { fprintf(stderr, "[d3d11] shader %s: texture type %s not bound yet\n", s->name, ty); return 0; }
            s->tex[r] = k;
        }
    }
    s->ntex = 0;
    for (int i = 0; i < 128; i++) if (s->tex[i]) s->texs[s->ntex++] = (uint8_t)i;
    return 1;
}
static Shader *SH[1 << 16];
static uint32_t NSH = 1, SH_HASH[1 << 17];
static pthread_mutex_t SH_LOCK = PTHREAD_MUTEX_INITIALIZER;
enum { S_CODE = 24, S_LEN = 32, S_HOST = 40 };
static uint32_t compile_shader(const uint8_t *code, uint32_t len, const char *name) {
    uint8_t sum[20];
    memcpy(sum, code + 4, 16), memcpy(sum + 16, &len, 4);
    uint32_t h;
    memcpy(&h, sum, 4);
    for (h %= N(SH_HASH); SH_HASH[h]; h = (h + 1) % N(SH_HASH))
        if (!memcmp(SH[SH_HASH[h]]->sum, sum, 20)) return SH_HASH[h];
    if (NSH >= N(SH)) { fprintf(stderr, "[d3d11] shader table full\n"); exit(9); }
    Shader *s = calloc(1, sizeof *s);
    memcpy(s->sum, sum, 20);
    snprintf(s->name, sizeof s->name, "%s", name);
    SH[NSH] = s, SH_HASH[h] = NSH;
    char err[256];
    char *msl = dxbc_to_msl(code, len, &s->info, err, sizeof err);
    if (!msl) {
        fprintf(stderr, "[d3d11] shader %s: not translated: %s\n", name, err);
        s->state = -1;
        return NSH++;
    }
    if (!parse_decls(s, msl)) { free(msl); s->state = -1; return NSH++; }
    static MTLCompileOptions *opts;
    static int fast;
    if (!opts) {
        // D3D math is IEEE: shaders rely on log2(0) = -inf (pow via exp2(log2(x) * n)), NaN-free fmin/fmax, rsqrt(0) =
        // inf. Plain Fast math broke that in mow4mac (white water, no palm trunks). Fast here (user decision
        // 2026-11-25) keeps those five functions IEEE through their precise:: versions (below); the rest (arithmetic,
        // sqrt, sin/cos) is Fast. AS64MAC_MATH=relaxed: Relaxed for all (before 2026-11-25); =safe: IEEE.
        opts = [MTLCompileOptions new];
        const char *mm = getenv("AS64MAC_MATH");
        fast = !mm || (strcmp(mm, "relaxed") && strcmp(mm, "safe"));
        opts.fastMathEnabled = NO;
        if (@available(macOS 15.0, *)) {
            if (fast) opts.mathMode = MTLMathModeFast;
            else if (strcmp(mm, "safe")) opts.mathMode = MTLMathModeRelaxed;
        } else fast = 0;
        fprintf(stderr, "[d3d11] shader math: %s\n", fast ? "Fast (log2/exp2/fmin/fmax/rsqrt precise)" : mm);
    }
    NSString *src = [NSString stringWithUTF8String:msl];
    if (fast)
        for (NSString *f in @[@"log2(", @"exp2(", @"fmin(", @"fmax(", @"rsqrt("])  // dxbc_msl.c emits these bare
            src = [src stringByReplacingOccurrencesOfString:f withString:[@"precise::" stringByAppendingString:f]];
    MTLCompileOptions *o = opts;
    [MDEV newLibraryWithSource:src options:o
             completionHandler:^(id<MTLLibrary> lib, NSError *e) {
        if (lib) s->fn = [[lib retain] newFunctionWithName:@"main0"];  // both kept for the process
        if (!s->fn) fprintf(stderr, "[d3d11] shader %s: Metal compile failed: %.400s\n", s->name, e.localizedDescription.UTF8String);
        __atomic_store_n(&s->state, s->fn ? 1 : -1, __ATOMIC_RELEASE);
    }];
    free(msl);
    return NSH++;
}
// The ready shader of a shader object (waits for its compile), or NULL if it failed.
static Shader *shader_of(G o) {
    Shader *s = SH[rd64(o + S_HOST)];
    int st = __atomic_load_n(&s->state, __ATOMIC_ACQUIRE);
    if (!st) {
        double t0 = CACurrentMediaTime();
        while (!(st = __atomic_load_n(&s->state, __ATOMIC_ACQUIRE))) usleep(200);
        SH_WAIT_MS += (CACurrentMediaTime() - t0) * 1000;  // a draw waited for its shader's compile
    }
    return st > 0 ? s : NULL;
}
static G new_shader(G *vt, const char *iface, const char *kind, G dev, G code, uint32_t len) {
    static int n;
    if (!*vt) *vt = com_vtable("d3d11.dll", iface, SHADER_M, N(SHADER_M));
    G o = com_new(*vt, S_HOST + 8), copy = heap_alloc(len);
    memcpy(P(copy), P(code), len);
    wr64(o + O_DEV, dev), wr64(o + S_CODE, copy), wr64(o + S_LEN, len);
    pthread_mutex_lock(&SH_LOCK);
    char name[16];
    snprintf(name, sizeof name, "%s_%04d", kind, n++);
    if (kind[0] == 'v' || kind[0] == 'p') @autoreleasepool { wr64(o + S_HOST, compile_shader(P(copy), len, name)); }
    pthread_mutex_unlock(&SH_LOCK);
    const char *dir = getenv("AS64MAC_SHADER_DUMP");
    if (dir) {
        char path[1024];
        snprintf(path, sizeof path, "%s/%s.dxbc", dir, name);
        FILE *f = fopen(path, "wb");
        if (f) fwrite(P(code), 1, len, f), fclose(f);
    }
    return o;
}
#define SHADER(KIND, kind)                                                                                  \
    static G KIND##Shader_VT;                                                                              \
    COM_METHOD(d3d11, ID3D11Device, Create##KIND##Shader) {  /* (this, bytecode, length (SIZE_T), linkage, out) */ \
        if (!ARG(1) || ARG(2) < 32 || ARG(2) > 0xffffffffu) return ret_i32(c, E_INVALIDARG);               \
        if (!ARG(4)) return ret_i32(c, 1 /* S_FALSE */);                                                   \
        wr64(ARG(4), new_shader(&KIND##Shader_VT, "ID3D11" #KIND "Shader", kind, ARG(0), ARG(1), (uint32_t)ARG(2))); \
        ret_i32(c, S_OK);                                                                                  \
    }
SHADER(Vertex, "vs")
SHADER(Pixel, "ps")
SHADER(Geometry, "gs")
SHADER(Hull, "hs")
SHADER(Domain, "ds")
SHADER(Compute, "cs")

// CreateInputLayout(this, D3D11_INPUT_ELEMENT_DESC[n], n, vs bytecode, length, out). layout { vt, ref, device, n @24,
// elements @32 }: each element (x64, 32 bytes: SemanticName @0 (8), SemanticIndex @8, Format @12, InputSlot @16,
// AlignedByteOffset @20, InputSlotClass @24, InstanceDataStepRate @28) with its name copied, since the game's string
// may not outlive the call.
enum { IL_N = 24, IL_E = 32, IE_SIZE = 32 };
static G InputLayout_VT;
COM_METHOD(d3d11, ID3D11Device, CreateInputLayout) {
    uint32_t n = U(2);
    if (!ARG(1) && n) return ret_i32(c, E_INVALIDARG);
    if (!ARG(5)) return ret_i32(c, 1 /* S_FALSE */);
    if (!InputLayout_VT) InputLayout_VT = com_vtable("d3d11.dll", "ID3D11InputLayout", SHADER_M, N(SHADER_M));
    G o = com_new(InputLayout_VT, IL_E + IE_SIZE * n);
    NSTATE++;
    wr64(o + O_DEV, ARG(0)), wr64(o + IL_N, n);
    memcpy(P(o + IL_E), P(ARG(1)), IE_SIZE * (size_t)n);
    for (uint32_t i = 0; i < n; i++) {
        const char *s = (const char *)P(rd64(ARG(1) + IE_SIZE * (uint64_t)i));
        G copy = heap_alloc(strlen(s) + 1);
        strcpy((char *)P(copy), s);
        wr64(o + IL_E + IE_SIZE * (uint64_t)i, copy);
    }
    wr64(ARG(5), o);
    ret_i32(c, S_OK);
}

// ---- Map / Unmap ---------------------------------------------------------------------------------------------
// A mapped buffer is a guest shadow of it (kept between maps, so NO_OVERWRITE and partial writes keep the rest). A
// DYNAMIC buffer up to VERSION_MAX is its own shadow (buf_alias: Map(DISCARD) moves it to a fresh version, Unmap does
// nothing). Other buffers: Unmap after a write uploads the shadow (a rename, or in stream order like
// UpdateSubresource for the larger ones); a read waits for the GPU and copies the buffer into the shadow first.
// shortcut: whole-buffer upload per Unmap, as a blit that also ends the open render pass (a dynamic buffer per draw
// splits every draw into its own pass); rename the MTLBuffer on DISCARD / upload only the written range when the
// copies or pass breaks show up in profiles.
// Textures work the same way, one subresource at a time, with a shadow the size of mip 0 (tightly packed rows).
// shortcut: one mapped subresource per texture at a time (D3D allows several); a shadow per subresource if needed.
// A deferred context (D3D allows it WRITE_DISCARD / NO_OVERWRITE only) maps a buffer to a guest block of its own,
// kept for the command list being recorded (so NO_OVERWRITE after DISCARD sees what was written); Unmap records the
// whole block, and the replay writes it to the shadow and uploads it like an immediate Unmap.
// shortcut: whole-buffer copies per deferred Unmap (the game maps no buffer on deferred contexts: 0 blit uploads in
// build/perf_heavydump/run.txt); a deferred texture Map uses the shared texture shadow, recorded at Unmap.
static void wait_gpu(G ctx) {  // everything recorded so far has run
    @autoreleasepool {
        id<MTLCommandBuffer> last = [cbw(ctx, WHY_MAPREAD) retain];
        flush(ctx);
        [last waitUntilCompleted];
        [last release];
    }
}
// Row pitch of mip m of a colour texture (Metal numbers its formats by texel size), and its rows.
static uint32_t tex_pitch(id<MTLTexture> t, uint32_t m, uint32_t *rows) {
    MTLPixelFormat f = t.pixelFormat;
    uint32_t w = t.width >> m ? (uint32_t)t.width >> m : 1, h = t.height >> m ? (uint32_t)t.height >> m : 1;
    *rows = is_bc(f) ? (h + 3) / 4 : h;
    if (is_bc(f)) return (w + 3) / 4 * (f <= MTLPixelFormatBC1_RGBA_sRGB || f == MTLPixelFormatBC4_RUnorm || f == MTLPixelFormatBC4_RSnorm ? 8 : 16);
    return w * (f < 20 ? 1 : f < 50 ? 2 : f < 100 ? 4 : f < 120 ? 8 : 16);
}
// D3D11_MAPPED_SUBRESOURCE (x64, 16 bytes): pData @0, RowPitch @8, DepthPitch @12.
COM_METHOD(d3d11, ID3D11DeviceContext, Map) {  // (this, resource, subresource, type, flags, D3D11_MAPPED_SUBRESOURCE *)
    G res = ARG(1), out = ARG(5);
    uint32_t sub = U(2), type = U(3);
    if (!res || !out) return ret_i32(c, E_INVALIDARG);
    if (rd64(res) != BUFFER_VT) {
        id<MTLTexture> t = tex_of(res);
        if (t.storageMode != MTLStorageModeShared || (t.pixelFormat >= MTLPixelFormatBC1_RGBA && !is_bc(t.pixelFormat))) {  // MSAA, depth
            fprintf(stderr, "[d3d11] Map of a texture (fmt %u, usage %u, Metal %d): not supported, E_FAIL\n", rd32(res + O_DESC + 16), rd32(res + O_DESC + 28), (int)t.pixelFormat);
            return ret_i32(c, E_FAIL);
        }
        uint32_t mips = rd32(res + O_DESC + 8), m = sub % mips, rows, rows0, pitch = tex_pitch(t, m, &rows);
        G sh = rd64(res + T_SHADOW);
        if (!sh) wr64(res + T_SHADOW, sh = heap_calloc(1, (size_t)tex_pitch(t, 0, &rows0) * rows0));
        if (type == MAP_READ || type == 3) {
            wait_gpu(ARG(0));
            [t getBytes:P(sh) bytesPerRow:pitch bytesPerImage:pitch * rows  // (the selector without bytesPerImage has no slice)
                 fromRegion:MTLRegionMake2D(0, 0, t.width >> m ? t.width >> m : 1, t.height >> m ? t.height >> m : 1) mipmapLevel:m slice:sub / mips];
        }
        if (type != MAP_READ) ST_TMAP++, ST_TMAP_W = (uint32_t)t.width, ST_TMAP_H = (uint32_t)t.height;
        wr64(res + T_MAPTYPE, type);
        wr64(out, sh), wr32(out + 8, pitch), wr32(out + 12, pitch * rows);
        return ret_i32(c, S_OK);
    }
    uint32_t size = rd32(res + O_DESC);
    G sh;
    if (rd32(res + O_DESC + 4) <= 1) {  // D3D11 refuses to map a DEFAULT/IMMUTABLE buffer too
        static int logged;
        if (!logged++) fprintf(stderr, "[d3d11] Map of a DEFAULT/IMMUTABLE buffer: E_INVALIDARG (as D3D11)\n");
        return ret_i32(c, 0x80070057u);
    }
    buf_shadow(res), sh = rd64(res + B_SHADOW);
    if (deferred(ARG(0))) {
        Rec *r = rec_of(ctx_of(ARG(0)));
        uint32_t i = 0;
        while (i < r->nmap && r->map[i].res != res) i++;
        if (i == r->nmap) {
            r->map = realloc(r->map, (r->nmap + 1) * sizeof *r->map);
            r->map[r->nmap].res = res, r->map[r->nmap++].blk = heap_alloc(size);
            memcpy(P(r->map[i].blk), P(sh), size);
        }
        wr64(out, r->map[i].blk), wr32(out + 8, size), wr32(out + 12, size);
        return ret_i32(c, S_OK);
    }
    if (buf_alias(res)) {
        if (type == MAP_WRITE_DISCARD) alias_rename(res), sh = rd64(res + B_SHADOW);
        wr64(res + B_MAPTYPE, type);
        wr64(out, sh), wr32(out + 8, size), wr32(out + 12, size);
        return ret_i32(c, S_OK);
    }
    id<MTLBuffer> b = HOBJ[rd64(res + O_HOST)];
    if (type == MAP_READ || type == 3) {
        wait_gpu(ARG(0));
        memcpy(P(sh), b.contents, size);
    }
    wr64(res + B_MAPTYPE, type);
    wr64(out, sh), wr32(out + 8, size), wr32(out + 12, size);
    ret_i32(c, S_OK);
}
static void buf_upload(G ctx, G res) {  // the whole shadow, after a write
    if (buf_rename(res)) return;
    ST_BLITUP++;
    uint32_t size = rd32(res + O_DESC);
    @autoreleasepool {
        id<MTLBuffer> st = [MDEV newBufferWithBytes:shadow_ptr(rd64(res + B_SHADOW)) length:size options:MTLResourceStorageModeShared];
        id<MTLBlitCommandEncoder> b = [cbw(ctx, WHY_UNMAP_BUF) blitCommandEncoder];
        [b copyFromBuffer:st sourceOffset:0 toBuffer:HOBJ[rd64(res + O_HOST)] destinationOffset:0 size:size];
        [b endEncoding];
        [st release];
    }
}
COM_METHOD(d3d11, ID3D11DeviceContext, Unmap) {  // (this, resource, subresource)
    G res = ARG(1);
    uint32_t sub = U(2);
    if (!res) return;
    if (rd64(res) != BUFFER_VT) {
        if (rd64(res + T_MAPTYPE) == MAP_READ || !rd64(res + T_SHADOW)) return;
        uint32_t rows;
        if (deferred(ARG(0)))
            return update_sub(ARG(0), res, sub, NULL, P(rd64(res + T_SHADOW)), tex_pitch(tex_of(res), sub % rd32(res + O_DESC + 8), &rows));
        @autoreleasepool {
            id<MTLBlitCommandEncoder> b = [cbw(ARG(0), WHY_UNMAP_TEX) blitCommandEncoder];
            tex_upload(b, res, sub, NULL, P(rd64(res + T_SHADOW)), tex_pitch(tex_of(res), sub % rd32(res + O_DESC + 8), &rows));
            [b endEncoding];
        }
        return;
    }
    if (deferred(ARG(0))) {  // res, size, data
        Rec *r = rec_of(ctx_of(ARG(0)));
        uint32_t i = 0, size = rd32(res + O_DESC);
        while (i < r->nmap && r->map[i].res != res) i++;
        if (i == r->nmap) return;  // not mapped
        uint64_t *p = rec_op(ctx_of(ARG(0)), OP_BUFWRITE, 2, size);
        p[0] = res, p[1] = size;
        memcpy(p + 2, P(r->map[i].blk), size);
        rec_hold(ctx_of(ARG(0)), res);
        return;
    }
    if (rd64(res + B_MAPTYPE) == MAP_READ || buf_alias(res)) return;  // aliased: the game wrote the buffer itself
    buf_upload(ARG(0), res);
}

// ---- queries: { vt, ref, device, D3D11_QUERY_DESC {Query @24, MiscFlags @28}, slot @32 } -----------------------------
// End remembers the context's command buffer; the query is done when that buffer has completed on the GPU.
// Occlusion queries count samples with Metal's visibility results: every render pass gets the VIS buffer, and each
// encoder a query's draws land in counts into a fresh 8-byte slot of it (a "segment"; a query spans several encoders
// when its draws are split across passes). GetData sums the segments. The game decides headlight/lamp flare
// visibility this way: answering "visible" always made flares shine through the vehicle's own body.
// shortcut: pipeline/stream-out statistics report zeros.
static const char *const QUERY_M[] = {"QueryInterface", "AddRef", "Release", "GetDevice", "GetPrivateData",
    "SetPrivateData", "SetPrivateDataInterface", "GetDataSize", "GetDesc"};
static uint32_t NQUERY, QFREE[1 << 14], NQFREE;  // QFREE: slots of freed queries (under OBJ_LOCK)
static id<MTLCommandBuffer> QCB[1 << 14];
enum { Q_TYPE = 24, Q_MISC = 28, Q_SLOT = 32, Q_OCCLUSION = 1, Q_OCCLUSION_PREDICATE = 5, QSEGS = 8, NVIS = 1 << 16 };
static uint32_t QSEG[1 << 14][QSEGS], QNSEG[1 << 14];  // a query's segments (VIS slots), under OBJ_LOCK
static id<MTLBuffer> VIS;                              // NVIS uint64 sample counts, a ring of segments
static uint32_t NEXT_VIS;
static void make_vis(void) { VIS = [MDEV newBufferWithLength:8 * NVIS options:MTLResourceStorageModeShared]; }
static id<MTLBuffer> vis_buf(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, make_vis);
    return VIS;
}
// Count x's active query's samples in x's (new) encoder. shortcut: the ring reuses a slot after NVIS segments, so a
// query read back that late reads another's count; a query split over more than QSEGS encoders counts only into the
// last one's slot from then on (both far beyond what a frame does).
static void start_seg(Ctx *x) {
    uint32_t slot = rd32(x->q_active + Q_SLOT), v = __atomic_fetch_add(&NEXT_VIS, 1, __ATOMIC_RELAXED) % NVIS;
    ((uint64_t *)vis_buf().contents)[v] = 0;
    pthread_mutex_lock(&OBJ_LOCK);
    if (QNSEG[slot] < QSEGS) QSEG[slot][QNSEG[slot]++] = v;
    else v = QSEG[slot][QSEGS - 1];
    pthread_mutex_unlock(&OBJ_LOCK);
    [x->enc setVisibilityResultMode:MTLVisibilityResultModeCounting offset:8 * v];
}
static uint32_t query_size(uint32_t type) {
    static const uint32_t SIZE[] = {4, 8, 8, 16, 88, 4, 16, 4};  // EVENT .. SO_OVERFLOW_PREDICATE
    return type < 8 ? SIZE[type] : type < 12 ? 16 : 4;            // per-stream SO statistics / overflow predicates
}
static G new_query(G dev, G desc, G vt) {
    pthread_mutex_lock(&OBJ_LOCK);
    uint32_t slot = NQFREE ? QFREE[--NQFREE] : NQUERY++;
    pthread_mutex_unlock(&OBJ_LOCK);
    if (slot >= N(QCB)) { fprintf(stderr, "[d3d11] too many queries\n"); exit(9); }
    static uint32_t seen;  // which query types the game uses, logged once each
    uint32_t type = rd32(desc);
    if (type < 32 && !(__atomic_fetch_or(&seen, 1u << type, __ATOMIC_RELAXED) & 1u << type)) fprintf(stderr, "[d3d11] first query of type %u\n", type);
    G o = com_new(vt, Q_SLOT + 8);
    wr64(o + O_DEV, dev), wr32(o + Q_TYPE, rd32(desc)), wr32(o + Q_MISC, rd32(desc + 4)), wr32(o + Q_SLOT, slot);
    return o;
}
COM_METHOD(d3d11, ID3D11Device, CreateQuery) {  // (this, desc, ID3D11Query **)
    if (!ARG(1)) return ret_i32(c, E_INVALIDARG);
    if (!ARG(2)) return ret_i32(c, 1 /* S_FALSE */);
    if (!Query_VT) Query_VT = com_vtable("d3d11.dll", "ID3D11Query", QUERY_M, N(QUERY_M)), own_release(Query_VT);
    wr64(ARG(2), new_query(ARG(0), ARG(1), Query_VT));
    ret_i32(c, S_OK);
}
COM_METHOD(d3d11, ID3D11Query, GetDesc) { wr32(ARG(1), rd32(ARG(0) + Q_TYPE)), wr32(ARG(1) + 4, rd32(ARG(0) + Q_MISC)); }
COM_METHOD(d3d11, ID3D11Query, GetDataSize) { ret_i32(c, query_size(rd32(ARG(0) + Q_TYPE))); }
COM_METHOD(d3d11, ID3D11Query, GetDevice) { out_obj(ARG(1), rd64(ARG(0) + O_DEV)); }
static void begin_query(G ctx, G q) {  // only occlusion queries count from Begin on
    uint32_t type = rd32(q + Q_TYPE);
    Ctx *x = ctx_of(ctx);
    if (deferred(ctx)) { *rec_op(x, OP_BEGIN, 1, 0) = q; rec_hold(x, q); return; }
    if (type != Q_OCCLUSION && type != Q_OCCLUSION_PREDICATE) return;
    pthread_mutex_lock(&OBJ_LOCK);
    QNSEG[rd32(q + Q_SLOT)] = 0;
    pthread_mutex_unlock(&OBJ_LOCK);
    x->q_active = q;
    if (x->enc) start_seg(x);  // else the next encoder starts it (encoder())
}
static void end_query(G ctx, G q) {  // a deferred context's query ends where its list is executed
    uint32_t slot = rd32(q + Q_SLOT);
    Ctx *x = ctx_of(ctx);
    if (deferred(ctx)) { *rec_op(x, OP_END, 1, 0) = q; rec_hold(x, q); return; }
    if (x->q_active == q) {
        if (x->enc) [x->enc setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
        x->q_active = 0;
    }
    id<MTLCommandBuffer> b = [raw_cb(x) retain];
    pthread_mutex_lock(&OBJ_LOCK);
    id<MTLCommandBuffer> old = QCB[slot];
    QCB[slot] = b;
    pthread_mutex_unlock(&OBJ_LOCK);
    [old release];
}
COM_METHOD(d3d11, ID3D11DeviceContext, Begin) { begin_query(ARG(0), ARG(1)); }  // (this, query)
COM_METHOD(d3d11, ID3D11DeviceContext, End) { end_query(ARG(0), ARG(1)); }
COM_METHOD(d3d11, ID3D11DeviceContext, GetData) {  // (this, query, data, size, flags)
    G q = ARG(1);
    uint32_t type = rd32(q + Q_TYPE), slot = rd32(q + Q_SLOT);
    pthread_mutex_lock(&OBJ_LOCK);
    id<MTLCommandBuffer> b = [QCB[slot] retain];  // End on another context may replace it meanwhile
    pthread_mutex_unlock(&OBJ_LOCK);
    MTLCommandBufferStatus st = b ? b.status : MTLCommandBufferStatusCompleted;
    double end = b ? b.GPUEndTime : CACurrentMediaTime();
    int mine = b && b == ctx_of(ARG(0))->cb;
    [b release];
    if (st == MTLCommandBufferStatusNotEnqueued) {
        if (!(U(4) & 1 /* DONOTFLUSH */) && mine) flush(ARG(0));
        return ret_i32(c, 1 /* S_FALSE */);
    }
    if (st < MTLCommandBufferStatusCompleted) return ret_i32(c, 1);
    uint8_t d[88] = {0};
    uint64_t v = 1;
    if (type == Q_OCCLUSION || type == Q_OCCLUSION_PREDICATE) {  // the command buffer is complete: its counts are in
        v = 0;
        pthread_mutex_lock(&OBJ_LOCK);
        for (uint32_t i = 0; i < QNSEG[slot]; i++) v += ((uint64_t *)vis_buf().contents)[QSEG[slot][i]];
        pthread_mutex_unlock(&OBJ_LOCK);
        if (type == Q_OCCLUSION_PREDICATE) v = v != 0;
    }
    if (type == 2) v = (uint64_t)(end * 1e9);  // TIMESTAMP in ns
    if (type == 3) v = 1000000000;                                                     // TIMESTAMP_DISJOINT: ns, not disjoint
    if (type < 4 || type == 5) memcpy(d, &v, query_size(type) < 8 ? 4 : 8);
    if (ARG(2)) memcpy(P(ARG(2)), d, U(3) < query_size(type) ? U(3) : query_size(type));
    ret_i32(c, S_OK);
}

// ---- freeing ---------------------------------------------------------------------------------------------------
// Resources, views, command lists and queries get their own Release (own_release), which frees the Metal side and
// the guest block once the count reaches 0. D3D keeps an object alive while a context has it bound, and the contexts
// hold plain guest pointers (also enc_rtv/enc_dsv, compared to reuse an encoder; pending clears), so a dead object
// waits in DEAD until no context refers to it and two Presents have passed since its last release (sweep_dead, at
// Present). Command lists being recorded or not yet released hold references on what they name (rec_hold).
// shortcut: state objects, shaders and input layouts are never freed (few, made at load; pipeline keys hold their
// guest pointers, B9); free them too, keyed by a serial number, if a game creates them per frame.
static struct Dead { G o; uint32_t present; } *DEAD;
static uint32_t NDEAD, CAPDEAD;
static pthread_mutex_t DEAD_LOCK = PTHREAD_MUTEX_INITIALIZER;
enum { CL_REC = 24 };  // command list: its Rec (host pointer)
static void release_obj(G o) {
    if (!rd32(o + COM_REF)) { fprintf(stderr, "[d3d11] Release of %#llx at count 0 ignored\n", (unsigned long long)o); return; }
    if (com_release(o)) return;
    if (rd64(o) == COMMANDLIST_VT) {  // its Rec goes now (nothing replays it any more), with the references it holds
        Rec *r = NULL;
        memcpy(&r, P(o + CL_REC), sizeof r), rec_free(r);
        memset(P(o + CL_REC), 0, sizeof r);
    }
    pthread_mutex_lock(&DEAD_LOCK);
    if (NDEAD == CAPDEAD) DEAD = realloc(DEAD, (CAPDEAD = CAPDEAD ? 2 * CAPDEAD : 1024) * sizeof *DEAD);
    DEAD[NDEAD++] = (struct Dead){o, (uint32_t)PRESENTS};
    pthread_mutex_unlock(&DEAD_LOCK);
}
HOST_NAMED(d3d11, D3D11_Release, "D3D11::Release") {
    release_obj(ARG(0));
    ret_i32(c, rd32(ARG(0) + COM_REF));  // read before a sweep can free it: sweeps wait two Presents
}
static void own_release(G vt) { wr64(vt + 16, rt_thunk("d3d11.dll", "D3D11::Release")); }
static void priv_drop(G o);  // see "the rest of the COM surface"
static void free_obj(G o) {
    G vt = rd64(o);
    priv_drop(o);
    if (is_tex(o) || vt == BUFFER_VT) hfree((uint32_t)rd64(o + O_HOST));
    if (vt == BUFFER_VT && !buf_alias(o)) { G sh = rd64(o + B_SHADOW); if (shadow_host(sh)) hfree((uint32_t)sh); else heap_free(sh); }  // aliased: the MTLBuffer's own memory
    if (is_tex(o)) heap_free(rd64(o + T_SHADOW));
    if (vt == RTV_VT || vt == SRV_VT || vt == DSV_VT || vt == UAV_VT) hfree((uint32_t)rd64(o + V_VIEW)), release_obj(rd64(o + V_RES));
    if (vt == Query_VT || vt == Predicate_VT) {
        uint32_t slot = rd32(o + Q_SLOT);
        pthread_mutex_lock(&OBJ_LOCK);
        id old = QCB[slot];
        QCB[slot] = nil, QNSEG[slot] = 0, QFREE[NQFREE++] = slot;
        pthread_mutex_unlock(&OBJ_LOCK);
        [old release];
    }
    heap_free(o);
}
static int bound(G o) {  // any context's state (or open encoder) refers to o
    for (uint32_t i = 0; i < NCTX; i++) {
        const uint64_t *w = (const uint64_t *)CTXS[i].enc_rtv, *e = (const uint64_t *)(&CTXS[i] + 1);
        for (; w < e; w++) if (*w == o) return 1;
    }
    return 0;
}
static int dead_cmp(const void *a, const void *b) {  // by object, latest release last
    const struct Dead *x = a, *y = b;
    return x->o != y->o ? (x->o < y->o ? -1 : 1) : (x->present > y->present) - (x->present < y->present);
}
static void sweep_dead(void) {
    release_old_buffers();
    pthread_mutex_lock(&DEAD_LOCK);
    uint32_t n = 0, nfree = 0;
    G *fr = NULL;
    if (NDEAD) {
        // an object can die twice (a Get* method revived it), so entries are grouped by object
        qsort(DEAD, NDEAD, sizeof *DEAD, dead_cmp);
        fr = malloc(NDEAD * sizeof *fr);
        for (uint32_t i = 0; i < NDEAD; i++) {
            if (i + 1 < NDEAD && DEAD[i + 1].o == DEAD[i].o) continue;  // keep the latest entry of each object
            G o = DEAD[i].o;
            if (rd32(o + COM_REF)) continue;  // revived: its next release queues it again
            if ((uint32_t)PRESENTS - DEAD[i].present < 2 || bound(o)) DEAD[n++] = DEAD[i];
            else fr[nfree++] = o;
        }
        NDEAD = n;
    }
    pthread_mutex_unlock(&DEAD_LOCK);
    for (uint32_t i = 0; i < nfree; i++) free_obj(fr[i]);  // outside the lock: a view's release queues its resource
    free(fr);
    static uint32_t freed;
    freed += nfree;
    static double last;
    if (PRESENTS % 900 == 0) {  // to watch for leaks in long sessions, and the frame rate
        double now = CACurrentMediaTime();
        fprintf(stderr, "[d3d11] present %d: host objects %u in use (of %u made), %u freed, %u waiting; %.1f presents/s; "
                "per present: %.0f draw passes, %.0f broken by uploads/copies, %.1f command buffers, GPU %.1f ms (busy %.1f ms), "
                "%.0f buffer renames, %.0f buffer blit uploads, clears %.1f merged / %.1f own pass, %.1f resolves folded\n",
                PRESENTS, NHOBJ - 1 - NHFREE, NHOBJ - 1, freed, NDEAD, last ? 900 / (now - last) : 0,
                ST_PASS / 900.0, ST_BREAK / 900.0, ST_CB / 900.0, ST_GPU_US / 900.0 / 1000, ST_GPU_BUSY_US / 900.0 / 1000, ST_RENAME / 900.0, ST_BLITUP / 900.0,
                ST_CLEARMERGED / 900.0, ST_CLEARPASS / 900.0, ST_FOLD / 900.0);
        fprintf(stderr, "[d3d11]   tables: host objects %u/%u, contexts %u/%u, shaders %u/%u, pipelines %u/%u (made in %.0f ms, worst %.1f ms; shader compile waits %.0f ms), queries %u (%u free)/%u\n",
                NHOBJ - 1 - NHFREE, (unsigned)N(HOBJ), NCTX, (unsigned)N(CTXS), NSH - 1, (unsigned)N(SH), NPIPE, (unsigned)(PIPE_N * 3 / 4), PIPE_MS, PIPE_WORST, SH_WAIT_MS, NQUERY, NQFREE, (unsigned)N(QCB));
        char why[512] = "";
        for (int i = 0; i < NWHY; i++)
            if (ST_WHY[i]) snprintf(why + strlen(why), sizeof why - strlen(why), "%s%s %.0f", *why ? ", " : "", WHY_NAME[i], ST_WHY[i] / 900.0);
        if (*why) fprintf(stderr, "[d3d11]   passes ended per present by: %s\n", why);
        for (int i = 0; i < NWHY; i++) ST_WHY[i] = 0;
        ST_PASS = ST_BREAK = ST_CB = ST_RENAME = ST_BLITUP = ST_CLEARMERGED = ST_CLEARPASS = ST_FOLD = 0, ST_GPU_US = ST_GPU_BUSY_US = 0;
        last = now;
    }
}

// ---- pipeline state setters ------------------------------------------------------------------------------------
// Slot arrays of the game are arrays of 8-byte interface pointers.
static void set_slots(G *dst, uint32_t cap, uint32_t start, uint32_t n, G arr) {
    for (uint32_t i = 0; i < n && start + i < cap; i++) dst[start + i] = arr ? rd64(arr + 8 * (uint64_t)i) : 0;
}
static void get_slots(const G *src, uint32_t cap, uint32_t start, uint32_t n, G out) {
    for (uint32_t i = 0; i < n && out; i++) {
        G o = start + i < cap ? src[start + i] : 0;
        if (o) com_addref(o);
        wr64(out + 8 * (uint64_t)i, o);
    }
}
// D3D 11.1 ranged constant buffers: (this, start, n, buffers, const UINT *first constant, const UINT *count), in
// 16-byte constants; NULL arrays bind whole buffers. The count is kept: a draw whose shader declares more than the range
// (or than the buffer holds) reads zeros past it (cb_padded).
static void set_cbufs(Ctx *x, int s, uint32_t start, uint32_t n, G arr, G first, G count) {
    set_slots(x->cbuf[s], 14, start, n, arr);
    for (uint32_t i = 0; i < n && start + i < 14; i++) {
        x->cboff[s][start + i] = first ? 16 * rd32(first + 4 * (uint64_t)i) : 0;
        x->cbcnt[s][start + i] = first && count ? 16 * rd32(count + 4 * (uint64_t)i) : 0;
    }
}
static void get_cbufs(Ctx *x, int s, uint32_t start, uint32_t n, G out, G first, G count) {
    get_slots(x->cbuf[s], 14, start, n, out);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t k = start + i, b = k < 14 ? x->cboff[s][k] : 0;
        G buf = k < 14 ? x->cbuf[s][k] : 0;
        if (first) wr32(first + 4 * (uint64_t)i, b / 16);
        uint32_t n = k < 14 ? x->cbcnt[s][k] : 0;
        if (count) wr32(count + 4 * (uint64_t)i, n ? n / 16 : buf ? (rd32(buf + O_DESC) - b) / 16 : 0);
    }
}
// (this, start slot, count, array)
#define STAGE(S, i)                                                                                         \
    COM_METHOD(d3d11, ID3D11DeviceContext, S##SetConstantBuffers) { set_cbufs(ctx_of(ARG(0)), i, U(1), U(2), ARG(3), 0, 0); } \
    COM_METHOD(d3d11, ID3D11DeviceContext, S##SetConstantBuffers1) { set_cbufs(ctx_of(ARG(0)), i, U(1), U(2), ARG(3), ARG(4), ARG(5)); } \
    COM_METHOD(d3d11, ID3D11DeviceContext, S##SetShaderResources) { set_slots(ctx_of(ARG(0))->srv[i], 128, U(1), U(2), ARG(3)); } \
    COM_METHOD(d3d11, ID3D11DeviceContext, S##SetSamplers) { set_slots(ctx_of(ARG(0))->samp[i], 16, U(1), U(2), ARG(3)); }       \
    COM_METHOD(d3d11, ID3D11DeviceContext, S##GetConstantBuffers) { get_cbufs(ctx_of(ARG(0)), i, U(1), U(2), ARG(3), 0, 0); } \
    COM_METHOD(d3d11, ID3D11DeviceContext, S##GetConstantBuffers1) { get_cbufs(ctx_of(ARG(0)), i, U(1), U(2), ARG(3), ARG(4), ARG(5)); } \
    COM_METHOD(d3d11, ID3D11DeviceContext, S##GetShaderResources) { get_slots(ctx_of(ARG(0))->srv[i], 128, U(1), U(2), ARG(3)); } \
    COM_METHOD(d3d11, ID3D11DeviceContext, S##GetSamplers) { get_slots(ctx_of(ARG(0))->samp[i], 16, U(1), U(2), ARG(3)); }
STAGE(VS, 0)
STAGE(PS, 1)
// (this, shader, class instances, count); Get: (this, shader *, class instances *, count *)
COM_METHOD(d3d11, ID3D11DeviceContext, VSSetShader) { ctx_of(ARG(0))->vs = ARG(1); }
COM_METHOD(d3d11, ID3D11DeviceContext, PSSetShader) { ctx_of(ARG(0))->ps = ARG(1); }
COM_METHOD(d3d11, ID3D11DeviceContext, VSGetShader) { get_slots(&ctx_of(ARG(0))->vs, 1, 0, 1, ARG(1)); if (ARG(3)) wr32(ARG(3), 0); }
COM_METHOD(d3d11, ID3D11DeviceContext, PSGetShader) { get_slots(&ctx_of(ARG(0))->ps, 1, 0, 1, ARG(1)); if (ARG(3)) wr32(ARG(3), 0); }
COM_METHOD(d3d11, ID3D11DeviceContext, IASetInputLayout) { ctx_of(ARG(0))->il = ARG(1); }
COM_METHOD(d3d11, ID3D11DeviceContext, IASetPrimitiveTopology) { ctx_of(ARG(0))->topo = U(1); }
COM_METHOD(d3d11, ID3D11DeviceContext, IASetIndexBuffer) {  // (this, buffer, format, offset)
    Ctx *x = ctx_of(ARG(0));
    x->ib = ARG(1), x->ib_fmt = U(2), x->ib_off = U(3);
}
COM_METHOD(d3d11, ID3D11DeviceContext, IASetVertexBuffers) {  // (this, start, n, buffers, UINT strides, UINT offsets)
    Ctx *x = ctx_of(ARG(0));
    for (uint32_t i = 0, s = U(1); i < U(2) && s + i < 16; i++) {
        x->vb[s + i] = ARG(3) ? rd64(ARG(3) + 8 * (uint64_t)i) : 0;
        x->vb_stride[s + i] = ARG(4) ? rd32(ARG(4) + 4 * (uint64_t)i) : 0;
        x->vb_off[s + i] = ARG(5) ? rd32(ARG(5) + 4 * (uint64_t)i) : 0;
    }
}
COM_METHOD(d3d11, ID3D11DeviceContext, OMSetRenderTargets) {  // (this, n, RTVs, DSV)
    Ctx *x = ctx_of(ARG(0));
    memset(x->rtv, 0, sizeof x->rtv);
    set_slots(x->rtv, 8, 0, U(1), ARG(2));
    x->dsv = ARG(3);
}
// shortcut: the sample mask is ignored (Metal has it only in shaders); the game always passes 0xffffffff, else logged.
COM_METHOD(d3d11, ID3D11DeviceContext, OMSetBlendState) {  // (this, blend state, const FLOAT[4] or NULL, sample mask)
    Ctx *x = ctx_of(ARG(0));
    x->blend = ARG(1), x->ext.sample_mask = U(3);
    if (U(3) != 0xffffffffu) { static int logged; if (!logged++) fprintf(stderr, "[d3d11] sample mask %#x ignored\n", U(3)); }
    for (int i = 0; i < 4; i++) x->blend_factor[i] = ARG(2) ? rdf32(ARG(2) + 4 * i) : 1;
}
COM_METHOD(d3d11, ID3D11DeviceContext, OMSetDepthStencilState) { ctx_of(ARG(0))->dss = ARG(1), ctx_of(ARG(0))->stencil_ref = U(2); }
COM_METHOD(d3d11, ID3D11DeviceContext, RSSetState) { ctx_of(ARG(0))->rs = ARG(1); }
COM_METHOD(d3d11, ID3D11DeviceContext, RSSetViewports) {  // (this, n, D3D11_VIEWPORT[n] {x, y, w, h, min z, max z})
    Ctx *x = ctx_of(ARG(0));
    x->nvp = U(1) < 16 ? U(1) : 16;
    if (ARG(2)) memcpy(x->vp, P(ARG(2)), 24 * x->nvp);
}
COM_METHOD(d3d11, ID3D11DeviceContext, RSSetScissorRects) {  // (this, n, D3D11_RECT[n] {left, top, right, bottom})
    Ctx *x = ctx_of(ARG(0));
    x->nsc = U(1) < 16 ? U(1) : 16;
    if (ARG(2)) memcpy(x->sc, P(ARG(2)), 16 * x->nsc);
}
COM_METHOD(d3d11, ID3D11DeviceContext, ClearState) { reset_state(ctx_of(ARG(0))); }

// ---- render pipelines ------------------------------------------------------------------------------------------
// One MTLRenderPipelineState per (VS, PS, input layout, blend state, attachment formats, sample count). Vertex
// buffers use dynamic strides (IASetVertexBuffers' strides are set per draw), so strides aren't part of the key.
typedef struct { uint32_t vs, ps; G il, blend; uint32_t fmt[8], ds, samples; } PKey;  // no padding: hashed as words
enum { ZERO_SLOT = 15 };  // vertex buffer index of the zeros for VS inputs without a layout element (cbs 0-13, VBs 16+)
static struct { PKey k; int st; id<MTLRenderPipelineState> p; } PIPE[PIPE_N];
static pthread_mutex_t PIPE_LOCK = PTHREAD_MUTEX_INITIALIZER;

static MTLVertexFormat vtx_format(uint32_t f, uint32_t *size) {
    static const struct { uint8_t dxgi, size; MTLVertexFormat m; } T[] = {{2, 16, MTLVertexFormatFloat4},
        {3, 16, MTLVertexFormatUInt4}, {4, 16, MTLVertexFormatInt4}, {6, 12, MTLVertexFormatFloat3},
        {7, 12, MTLVertexFormatUInt3}, {8, 12, MTLVertexFormatInt3}, {10, 8, MTLVertexFormatHalf4},
        {11, 8, MTLVertexFormatUShort4Normalized}, {12, 8, MTLVertexFormatUShort4}, {13, 8, MTLVertexFormatShort4Normalized},
        {14, 8, MTLVertexFormatShort4}, {16, 8, MTLVertexFormatFloat2}, {17, 8, MTLVertexFormatUInt2},
        {18, 8, MTLVertexFormatInt2}, {24, 4, MTLVertexFormatUInt1010102Normalized}, {26, 4, MTLVertexFormatFloatRG11B10},
        {28, 4, MTLVertexFormatUChar4Normalized}, {30, 4, MTLVertexFormatUChar4}, {31, 4, MTLVertexFormatChar4Normalized},
        {32, 4, MTLVertexFormatChar4}, {34, 4, MTLVertexFormatHalf2}, {35, 4, MTLVertexFormatUShort2Normalized},
        {36, 4, MTLVertexFormatUShort2}, {37, 4, MTLVertexFormatShort2Normalized}, {38, 4, MTLVertexFormatShort2},
        {41, 4, MTLVertexFormatFloat}, {42, 4, MTLVertexFormatUInt}, {43, 4, MTLVertexFormatInt},
        {49, 2, MTLVertexFormatUChar2Normalized}, {50, 2, MTLVertexFormatUChar2}, {51, 2, MTLVertexFormatChar2Normalized},
        {52, 2, MTLVertexFormatChar2}, {54, 2, MTLVertexFormatHalf}, {56, 2, MTLVertexFormatUShortNormalized},
        {57, 2, MTLVertexFormatUShort}, {58, 2, MTLVertexFormatShortNormalized}, {59, 2, MTLVertexFormatShort},
        {61, 1, MTLVertexFormatUCharNormalized}, {62, 1, MTLVertexFormatUChar}, {63, 1, MTLVertexFormatCharNormalized},
        {64, 1, MTLVertexFormatChar}, {87, 4, MTLVertexFormatUChar4Normalized_BGRA}};
    for (int i = 0; i < N(T); i++)
        if (T[i].dxgi == f) { *size = T[i].size; return T[i].m; }
    *size = 0;
    return MTLVertexFormatInvalid;
}

// D3D11_BLEND_DESC: AlphaToCoverageEnable @0, IndependentBlendEnable @4, RenderTarget[8] @8 (32 bytes each: BlendEnable,
// SrcBlend, DestBlend, BlendOp, SrcBlendAlpha, DestBlendAlpha, BlendOpAlpha, RenderTargetWriteMask (byte)).
// D3D11_INPUT_ELEMENT_DESC: see CreateInputLayout. The layout's elements are matched to the VS inputs by semantic.
static id<MTLRenderPipelineState> make_pipeline(const PKey *k, char *why, int whylen) {
    static const MTLBlendFactor BF[20] = {MTLBlendFactorZero, MTLBlendFactorZero, MTLBlendFactorOne,
        MTLBlendFactorSourceColor, MTLBlendFactorOneMinusSourceColor, MTLBlendFactorSourceAlpha,
        MTLBlendFactorOneMinusSourceAlpha, MTLBlendFactorDestinationAlpha, MTLBlendFactorOneMinusDestinationAlpha,
        MTLBlendFactorDestinationColor, MTLBlendFactorOneMinusDestinationColor, MTLBlendFactorSourceAlphaSaturated,
        MTLBlendFactorZero, MTLBlendFactorZero, MTLBlendFactorBlendColor, MTLBlendFactorOneMinusBlendColor,
        MTLBlendFactorSource1Color, MTLBlendFactorOneMinusSource1Color, MTLBlendFactorSource1Alpha,
        MTLBlendFactorOneMinusSource1Alpha};
    Shader *vs = SH[k->vs], *ps = k->ps ? SH[k->ps] : NULL;  // both compiled: the draw waited for them
    MTLRenderPipelineDescriptor *d = [[MTLRenderPipelineDescriptor new] autorelease];
    d.vertexFunction = vs->fn, d.fragmentFunction = ps ? ps->fn : nil;
    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    G il = k->il;
    uint32_t n = il ? (uint32_t)rd64(il + IL_N) : 0, end[16] = {0}, have = 0;
    for (uint32_t i = 0; i < n; i++) {
        G e = il + IL_E + IE_SIZE * (uint64_t)i;
        uint32_t slot = rd32(e + 16) & 15, off = rd32(e + 20), size;
        MTLVertexFormat f = vtx_format(rd32(e + 12), &size);
        if (off == 0xffffffffu) off = end[slot];  // D3D11_APPEND_ALIGNED_ELEMENT
        end[slot] = off + size;
        const DxbcSig *in = NULL;
        for (int j = 0; j < vs->info.nin; j++)
            if (vs->info.in[j].index == rd32(e + 8) && !strcasecmp(vs->info.in[j].name, (const char *)P(rd64(e)))) in = &vs->info.in[j];
        if (!in) continue;
        if (!f) { snprintf(why, whylen, "vertex format %u", rd32(e + 12)); return nil; }
        // shortcut: Metal has buffer indices 0..30: cbs 0-13, vpfix 14, ZERO 15, VBs 16-23, structured buffers 24-29,
        // their element counts 30;
        // a game using VB slot 8 or more needs a new split
        if (slot >= 8) { snprintf(why, whylen, "vertex buffer slot %u", slot); return nil; }
        vd.attributes[in->reg].format = f, vd.attributes[in->reg].offset = off, vd.attributes[in->reg].bufferIndex = 16 + slot;
        have |= 1u << in->reg;
        MTLVertexBufferLayoutDescriptor *l = vd.layouts[16 + slot];
        l.stride = MTLBufferLayoutStrideDynamic;
        if (rd32(e + 24)) {  // D3D11_INPUT_PER_INSTANCE_DATA
            uint32_t r = rd32(e + 28);
            l.stepFunction = r ? MTLVertexStepFunctionPerInstance : MTLVertexStepFunctionConstant, l.stepRate = r;
        }
    }
    for (int j = 0; j < vs->info.nin; j++) {  // inputs the layout doesn't feed read zeros (the ZERO buffer)
        const DxbcSig *in = &vs->info.in[j];
        if (have >> in->reg & 1) continue;
        if (strncasecmp(in->name, "SV_", 3))  // once per pipeline: a semantic the layout may have spelled differently
            fprintf(stderr, "[d3d11] %s: input %s%d has no layout element, reads zeros\n", vs->name, in->name, in->index);
        vd.attributes[in->reg].format = in->type == 1 ? MTLVertexFormatUInt4 : in->type == 2 ? MTLVertexFormatInt4 : MTLVertexFormatFloat4;
        vd.attributes[in->reg].offset = 0, vd.attributes[in->reg].bufferIndex = ZERO_SLOT;
        vd.layouts[ZERO_SLOT].stride = 16, vd.layouts[ZERO_SLOT].stepFunction = MTLVertexStepFunctionConstant;
        vd.layouts[ZERO_SLOT].stepRate = 0;
    }
    d.vertexDescriptor = vd;
    G b = k->blend ? k->blend + ST_DESC : 0;
    for (int i = 0; i < 8; i++) {
        if (!k->fmt[i]) continue;
        MTLRenderPipelineColorAttachmentDescriptor *ca = d.colorAttachments[i];
        ca.pixelFormat = k->fmt[i];
        if (!b) continue;  // default: no blending, all channels written
        G r = b + 8 + 32 * (uint64_t)(rd32(b + 4) ? i : 0);
        uint32_t m = rd8(r + 28);
        ca.writeMask = (m & 1 ? MTLColorWriteMaskRed : 0) | (m & 2 ? MTLColorWriteMaskGreen : 0) |
                       (m & 4 ? MTLColorWriteMaskBlue : 0) | (m & 8 ? MTLColorWriteMaskAlpha : 0);
        if (!rd32(r)) continue;
        ca.blendingEnabled = YES;  // D3D11_BLEND_OP is Metal's plus one
        ca.sourceRGBBlendFactor = BF[rd32(r + 4) % 20], ca.destinationRGBBlendFactor = BF[rd32(r + 8) % 20];
        ca.rgbBlendOperation = rd32(r + 12) - 1;
        ca.sourceAlphaBlendFactor = BF[rd32(r + 16) % 20], ca.destinationAlphaBlendFactor = BF[rd32(r + 20) % 20];
        ca.alphaBlendOperation = rd32(r + 24) - 1;
    }
    if (b) d.alphaToCoverageEnabled = rd32(b) != 0;
    if (d.alphaToCoverageEnabled) {  // which draws use it, once per pipeline layout (MSAA alpha edges: foliage)
        static int n;
        if (n++ < 8) fprintf(stderr, "[d3d11] alpha-to-coverage pipeline: %s + %s, %u samples\n", SH[k->vs]->name, k->ps ? SH[k->ps]->name : "no PS", k->samples);
    }
    d.depthAttachmentPixelFormat = k->ds;
    if (has_stencil(k->ds)) d.stencilAttachmentPixelFormat = k->ds;
    d.rasterSampleCount = k->samples;
    NSError *e = nil;
    id<MTLRenderPipelineState> p = [MDEV newRenderPipelineStateWithDescriptor:d error:&e];
    if (!p) snprintf(why, whylen, "%.400s", e.localizedDescription.UTF8String);
    return p;
}
static double PROC_T0;  // CACurrentMediaTime at load: the Y4 log's "up" times are process seconds
__attribute__((constructor)) static void proc_t0(void) { PROC_T0 = CACurrentMediaTime(); }
static id<MTLRenderPipelineState> pipeline(const PKey *k) {
    // F5(3): most draws reuse the previous draw's pipeline; PIPE entries are never removed, so the last hit stays valid
    static __thread PKey last;
    static __thread id<MTLRenderPipelineState> last_p;
    if (last_p && !memcmp(&last, k, sizeof *k)) return last_p;
    uint32_t h = 2166136261u;
    for (int i = 0; i < (int)(sizeof *k / 4); i++) h = (h ^ ((const uint32_t *)k)[i]) * 16777619u;
    pthread_mutex_lock(&PIPE_LOCK);
    for (h %= N(PIPE); PIPE[h].st; h = (h + 1) % N(PIPE))
        if (!memcmp(&PIPE[h].k, k, sizeof *k)) break;
    if (!PIPE[h].st) {
        // shortcut: a fixed table (draws on other threads use their pipeline unretained); grow it if this exits
        if (++NPIPE > N(PIPE) * 3 / 4) { fprintf(stderr, "[d3d11] pipeline cache full (%u)\n", NPIPE); exit(9); }
        char why[512];
        PIPE[h].k = *k;
        double t0 = CACurrentMediaTime();
        PIPE[h].p = make_pipeline(k, why, sizeof why);
        double ms = (CACurrentMediaTime() - t0) * 1000;  // made on the draw thread: a frame waits for it
        PIPE_MS += ms;
        if (ms > PIPE_WORST) PIPE_WORST = ms;
        // TODO 85 Y4: which pipelines stall a frame, and when (loading or in play): every one over 5 ms; "up" is seconds
        // since the process started (PROC_T0), not the Mac's uptime (CACurrentMediaTime alone; teftiş 2026-12-01 D2)
        static unsigned nslow;
        if (ms > 5 && (++nslow <= 200 || !(nslow & (nslow - 1))))
            fprintf(stderr, "[d3d11] slow pipeline #%u: %.1f ms at present %d (up %.1f s): %s + %s, %u samples\n", nslow, ms,
                    (int)PRESENTS, CACurrentMediaTime() - PROC_T0, SH[k->vs]->name, k->ps ? SH[k->ps]->name : "no PS", k->samples);
        PIPE[h].st = PIPE[h].p ? 1 : -1;
        if (!PIPE[h].p) fprintf(stderr, "[d3d11] pipeline %s + %s skipped: %s\n", SH[k->vs]->name, k->ps ? SH[k->ps]->name : "no PS", why);
    }
    id<MTLRenderPipelineState> p = PIPE[h].p;
    pthread_mutex_unlock(&PIPE_LOCK);
    if (p) last = *k, last_p = p;
    return p;
}

// ---- draws -----------------------------------------------------------------------------------------------------
// The context's render encoder for its current render targets (a new one if they changed), or nil without any.
static id<MTLRenderCommandEncoder> encoder(Ctx *x) {
    if (x->enc && !memcmp(x->enc_rtv, x->rtv, sizeof x->rtv) && x->enc_dsv == x->dsv) return x->enc;
    end_enc(x);
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    MTLRenderPassAttachmentDescriptor *first = nil;
    for (int i = 0; i < 8; i++)
        if (x->rtv[i]) {
            attach(rp.colorAttachments[i], x->rtv[i], 0);
            if (!first) first = rp.colorAttachments[i];
        }
    if (x->dsv) {
        attach(rp.depthAttachment, x->dsv, 1);
        if (has_stencil(rp.depthAttachment.texture.pixelFormat)) attach(rp.stencilAttachment, x->dsv, 1);
        if (!first) first = rp.depthAttachment;
    }
    if (!first) return nil;
    flush_clears(x, rp);
    dc_pass(rp, 1);
    for (int i = 0; i < 8; i++) if (x->rtv[i]) x->spec |= guess_resolve(rp.colorAttachments[i], tex_of(rd64(x->rtv[i] + V_RES))) << i;
    rp.visibilityResultBuffer = vis_buf();
    pt_attach(rp, x->rtv[0], x->dsv);
    x->enc = [[raw_cb(x) renderCommandEncoderWithDescriptor:rp] retain];
    memset(&x->es, 0xff, sizeof x->es);
    if (x->q_active) start_seg(x);
    ST_PASS++, ST_PASS_ALL++;
    memcpy(x->enc_rtv, x->rtv, sizeof x->rtv), x->enc_dsv = x->dsv;
    x->enc_w = (uint32_t)first.texture.width >> first.level, x->enc_h = (uint32_t)first.texture.height >> first.level;
    if (!x->enc_w) x->enc_w = 1;
    if (!x->enc_h) x->enc_h = 1;
    x->enc_samples = (uint32_t)first.texture.sampleCount;
    return x->enc;
}

static id<MTLDepthStencilState> DSS_OFF, DSS_DEFAULT;  // no depth buffer / D3D's default (depth LESS, written)
static id<MTLSamplerState> SAMP_DEFAULT;                 // D3D's default sampler (trilinear, clamp)
// Stand-ins for what a shader declares but the game left unbound: zeros (64 KB, D3D's largest constant buffer;
// also the vertex input fallback at buffer ZERO_SLOT) and a 1x1 texture of each declared type.
static id<MTLBuffer> ZERO;
static id<MTLTexture> DUMMY[N(TT)];
static void make_defaults(void) {
    MTLDepthStencilDescriptor *dd = [[MTLDepthStencilDescriptor new] autorelease];
    DSS_OFF = [MDEV newDepthStencilStateWithDescriptor:dd];
    dd.depthCompareFunction = MTLCompareFunctionLess, dd.depthWriteEnabled = YES;
    DSS_DEFAULT = [MDEV newDepthStencilStateWithDescriptor:dd];
    MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor new] autorelease];
    sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear, sd.mipFilter = MTLSamplerMipFilterLinear;
    SAMP_DEFAULT = [MDEV newSamplerStateWithDescriptor:sd];
    ZERO = [MDEV newBufferWithLength:65536 options:MTLResourceStorageModePrivate];  // new GPU memory is zeroed
    for (int i = 1; i < N(TT); i++) {
        MTLTextureDescriptor *td = [[MTLTextureDescriptor new] autorelease];
        td.textureType = TT[i].type, td.width = td.height = 1, td.storageMode = MTLStorageModePrivate;
        td.pixelFormat = TT[i].depth ? MTLPixelFormatDepth32Float : MTLPixelFormatRGBA8Unorm;
        if (TT[i].type == MTLTextureType2DMultisample) td.sampleCount = 4;
        DUMMY[i] = [MDEV newTextureWithDescriptor:td];
    }
}
// The Metal texture for SRV v as a shader declares it (type tt): the resource itself, or a view of it for the SRV's
// mip / slice range and the declared type (a 2D array of one slice, a 2D slice of an array, ...). Kept in the SRV.
// D3D11_SHADER_RESOURCE_VIEW_DESC: Format, ViewDimension (4 2D, 5 2D array, 6 MS, 7 MS array, 9 cube, 10 cube array),
// then { MostDetailedMip, MipLevels, FirstArraySlice / First2DArrayFace, ArraySize / NumCubes } (MS array: first, size).
// The view also takes the SRV's format (sRGB / typeless reinterpretation; X8 formats read alpha as 1).
static id<MTLTexture> srv_tex(G v, int tt) {
    id<MTLTexture> t = tex_of(rd64(v + V_RES)), r = t;
    dc_touch(t);  // sampled: its depth is read
    pthread_mutex_lock(&OBJ_LOCK);  // deferred contexts on other threads bind the same SRVs
    if (rd64(v + V_VIEW) && rd64(v + V_VIEW + 8) == (uint64_t)tt) {
        r = HOBJ[rd64(v + V_VIEW)];
        if (r == t || r.parentTexture == t || (r == DUMMY[tt] && t)) {  // else ResizeBuffers swapped the texture
            r = [[r retain] autorelease];  // another thread may replace the cached view while this draw binds it
            pthread_mutex_unlock(&OBJ_LOCK);
            return r;
        }
        r = t;
    }
    uint32_t vfmt = rd32(v + V_FMT);
    MTLPixelFormat pf = vfmt == 22 || vfmt == 47 ? MTLPixelFormatX32_Stencil8  // the stencil of a depth texture
                      : is_depth(t.pixelFormat) ? t.pixelFormat : mtl_format(vfmt, 0);  // no depth -> colour views
    int x8 = vfmt == 88 || vfmt == 93;
    G u = v + V_FMT + 8;
    uint32_t dim = rd32(v + V_FMT + 4), mip = 0, nmip = (uint32_t)t.mipmapLevelCount;
    int cube = t.textureType == MTLTextureTypeCube || t.textureType == MTLTextureTypeCubeArray;
    uint32_t slice = 0, nslice = (uint32_t)t.arrayLength * (cube ? 6 : 1);
    if (dim == 2 || dim == 3 || dim == 4 || dim == 5 || dim == 8 || dim == 9 || dim == 10) mip = rd32(u), nmip = rd32(u + 4) == 0xffffffffu ? nmip - mip : rd32(u + 4);
    if (dim == 3 || dim == 5) slice = rd32(u + 8), nslice = rd32(u + 12);
    if (dim == 10) slice = rd32(u + 8), nslice = rd32(u + 12) * 6;
    if (dim == 7) slice = rd32(u), nslice = rd32(u + 4);
    MTLTextureType want = TT[tt].type;
    if (want == MTLTextureType2D || want == MTLTextureType2DMultisample) nslice = 1;
    if (want == MTLTextureTypeCube) nslice = 6;
    if (want != t.textureType || mip || nmip != t.mipmapLevelCount || slice || nslice != t.arrayLength * (cube ? 6 : 1) ||
        pf != t.pixelFormat || x8) {
        if ((pf != t.pixelFormat || x8) && !(t.usage & MTLTextureUsagePixelFormatView)) { static int logged; if (!logged++) fprintf(stderr, "[d3d11] SRV format %u of a texture made without PixelFormatView (format %u)\n", vfmt, rd32(rd64(v + V_RES) + O_DESC + 16)); }
        MTLTextureSwizzleChannels sw = {MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue,
                                        x8 ? MTLTextureSwizzleOne : MTLTextureSwizzleAlpha};
        r = [t newTextureViewWithPixelFormat:pf textureType:want levels:NSMakeRange(mip, nmip) slices:NSMakeRange(slice, nslice) swizzle:sw];
        if (!r) {
            fprintf(stderr, "[d3d11] SRV %#llx: no %s view of texture type %d\n", (unsigned long long)v, TT[tt].msl, (int)t.textureType);
            r = DUMMY[tt];
        } else [r autorelease];
    }
    if (TT[tt].depth && !is_depth(r.pixelFormat)) r = DUMMY[tt];  // a shadow-map slot holding a colour texture
    // the old view stays alive while command buffers use it (they retain what they bind)
    if (!rd64(v + V_VIEW)) wr64(v + V_VIEW, hput_k([r retain], HK_VIEW, 0));
    else { id old = HOBJ[rd64(v + V_VIEW)]; HOBJ[rd64(v + V_VIEW)] = [r retain]; [old release]; }
    wr64(v + V_VIEW + 8, (uint64_t)tt);
    pthread_mutex_unlock(&OBJ_LOCK);
    return r;
}
// DEBUG draw log: AS64MAC_DRAW_LOG=<file> logs every draw of present number AS64MAC_DRAW_LOG_FRAME (default 300).
static void dlog_buf(FILE *f, const char *what, G buf, uint32_t off, uint32_t stride, uint32_t n) {
    if (!buf) return;
    uint32_t size = rd32(buf + O_DESC);
    G sh = rd64(buf + B_SHADOW);
    const uint8_t *p = sh ? shadow_ptr(sh) : (const uint8_t *)[(id<MTLBuffer>)HOBJ[rd64(buf + O_HOST)] contents];
    fprintf(f, "    %s size %u off %u stride %u%s:", what, size, off, stride, sh ? " (shadow)" : "");
    for (uint32_t i = 0; i < n && off + 4 * i + 4 <= size; i++) {
        float v; uint32_t u; memcpy(&v, p + off + 4 * i, 4); memcpy(&u, p + off + 4 * i, 4);
        if (stride && i % (stride / 4 ? stride / 4 : 1) == 0) fprintf(f, " |");
        fprintf(f, " %g(%08x)", v, u);
    }
    fprintf(f, "\n");
}
static void dlog_draw(Ctx *x, Shader *vs, Shader *ps, uint32_t count, uint32_t inst, uint32_t start, int32_t base, int indexed) {
    FILE *f = dbgf();
    if (!f) return;  // before the getenvs: they cost ~4% of the render thread when called on every draw
    const char *path = getenv("AS64MAC_DRAW_LOG"), *fr = getenv("AS64MAC_DRAW_LOG_FRAME");
    int want = getenv("AS64MAC_DRAW_LOG_SECONDS") ? (DLOG_AT < 0 ? -2 : DLOG_AT) : fr ? atoi(fr) : 300;  // -1: every draw into a target other than 1280x720, any frame
    if (want == -3) {  // -3: one line per draw that samples a 960-wide texture (the menu video, TODO 77), any frame
        for (int i = 0; ps && i < 128; i++) {
            G v = ps->tex[i] ? x->srv[1][i] : 0, rr = v ? rd64(v + V_RES) : 0;
            if (rr && rd64(rr) != BUFFER_VT && tex_of(rr).width == 960)
                fprintf(f, "p%d draw samples pt%d res %#llx count %u thread %u\n", PRESENTS, i, (unsigned long long)rr, count, pthread_mach_thread_np(pthread_self()));
        }
        return;
    }
    if (!path || want == -2 || (want >= 0 ? PRESENTS != want : x->enc_w == 1280 && x->enc_h == 720)) return;
    if (!f) return;
    fprintf(f, "p%d draw %s %s topo %u count %u inst %u start %u base %d idx %d rt %ux%u vp", PRESENTS, vs->name,
            ps ? ps->name : "-", x->topo, count, inst, start, base, indexed, x->enc_w, x->enc_h);
    for (uint32_t i = 0; i < x->nvp; i++) fprintf(f, " [%g %g %g %g]", x->vp[i][0], x->vp[i][1], x->vp[i][2], x->vp[i][3]);
    G rs = x->rs ? x->rs + ST_DESC : 0, bl = x->blend ? x->blend + ST_DESC : 0;
    fprintf(f, " rtv0 res %#llx", x->rtv[0] ? (unsigned long long)rd64(x->rtv[0] + V_RES) : 0ull);
    if (bl) fprintf(f, " rt0blend %u %u %u %u %u %u %u mask %u", rd32(bl + 8), rd32(bl + 12), rd32(bl + 16), rd32(bl + 20), rd32(bl + 24), rd32(bl + 28), rd32(bl + 32), rd8(bl + 36));
    fprintf(f, " scissor %d [%d %d %d %d] blend %#llx a2c %u cull %u ccw %u dss %#llx depth %u/%u/%u\n", rs ? rd32(rs + 28) : 0, x->sc[0][0],
            x->sc[0][1], x->sc[0][2], x->sc[0][3], (unsigned long long)x->blend, bl ? rd32(bl) : 0, rs ? rd32(rs + 4) : 3,
            rs ? rd32(rs + 8) : 0, (unsigned long long)x->dss, x->dss ? rd32(x->dss + ST_DESC) : 1, x->dss ? rd32(x->dss + ST_DESC + 4) : 1, x->dss ? rd32(x->dss + ST_DESC + 8) : 2);
    for (uint32_t i = 0, n = x->il ? (uint32_t)rd64(x->il + IL_N) : 0; i < n; i++) {
        G e = x->il + IL_E + IE_SIZE * (uint64_t)i;
        fprintf(f, "    il %s%u fmt %u slot %u off %d inst %u/%u\n", (const char *)P(rd64(e)), rd32(e + 8), rd32(e + 12), rd32(e + 16),
                (int)rd32(e + 20), rd32(e + 24), rd32(e + 28));
    }
    uint32_t first = start;
    if (indexed && x->ib) {  // the first index of the draw
        G sh = rd64(x->ib + B_SHADOW);
        uint32_t o = x->ib_off + start * (x->ib_fmt == 57 ? 2 : 4);
        const uint8_t *ip = sh ? shadow_ptr(sh) : (const uint8_t *)[(id<MTLBuffer>)HOBJ[rd64(x->ib + O_HOST)] contents];
        first = (x->ib_fmt == 57 ? *(const uint16_t *)(ip + o) : *(const uint32_t *)(ip + o)) + base;
    }
    for (int i = 0; i < 2; i++) if (x->vb[i]) dlog_buf(f, "vb", x->vb[i], x->vb_off[i] + first * x->vb_stride[i], x->vb_stride[i], 4 * x->vb_stride[i] / 4);
    if (indexed && x->ib) fprintf(f, "    ib fmt %u off %u\n", x->ib_fmt, x->ib_off);
    for (int s = 0; s < 2; s++) {
        Shader *sh = s ? ps : vs;
        if (!sh) continue;
        for (int i = 0; i < 14; i++) if (sh->cbs >> i & 1) { char w[16]; snprintf(w, 16, "%ccb%d", "vp"[s], i); dlog_buf(f, w, x->cbuf[s][i], x->cboff[s][i], 16, 80); }
        for (int i = 0; i < 128; i++) {
            if (!sh->tex[i]) continue;
            G v = x->srv[s][i], r = v ? rd64(v + V_RES) : 0;
            id<MTLTexture> t = r && rd64(r) != BUFFER_VT ? tex_of(r) : nil;
            fprintf(f, "    %ct%d %s srvfmt %u dim %u tex %ux%u mips %u pf %u\n", "vp"[s], i, TT[sh->tex[i]].msl, v ? rd32(v + V_FMT) : 0,
                    v ? rd32(v + V_FMT + 4) : 0, (unsigned)t.width, (unsigned)t.height, (unsigned)t.mipmapLevelCount, (unsigned)t.pixelFormat);
        }
    }
    fflush(f);
}
// A constant buffer range shorter than what the shader declares (rare: AS64 binds the shader's size): the bytes the GPU
// would see now, zero-padded to the declared size, as D3D reads 0 past NumConstants and past the buffer's end.
// shortcut: copies the CPU-visible bytes (shadow or shared contents), so a GPU copy into that buffer still in flight
// (CopySubresourceRegion, a blit upload of a buffer > VERSION_MAX) is not seen; upgrade if the log line shows up with such a buffer.
static void cb_padded(id<MTLRenderCommandEncoder> e, int s, int i, G buf, uint32_t off, uint32_t have, uint32_t need) {
    static int logged;
    if (!logged++) fprintf(stderr, "[d3d11] constant buffer range of %u bytes, the shader reads %u: zero-padded copy\n", have, need);
    G sh = rd64(buf + B_SHADOW);
    const uint8_t *p = sh ? shadow_ptr(sh) : (const uint8_t *)[(id<MTLBuffer>)HOBJ[rd64(buf + O_HOST)] contents];
    uint8_t *t = calloc(1, need);
    memcpy(t, p + off, have);
    if (need <= 4096) {
        if (s) [e setFragmentBytes:t length:need atIndex:i]; else [e setVertexBytes:t length:need atIndex:i];
    } else {
        id<MTLBuffer> b = [MDEV newBufferWithBytes:t length:need options:MTLResourceStorageModeShared];  // the command buffer retains it
        if (s) [e setFragmentBuffer:b offset:0 atIndex:i]; else [e setVertexBuffer:b offset:0 atIndex:i];
        [b release];
    }
    free(t);
}
static void draw(G ctx, uint32_t count, uint32_t inst, uint32_t start, int32_t base, uint32_t start_inst, int indexed) {
    Ctx *x = ctx_of(ctx);
    if (!count || !inst) return;
    if (deferred(ctx)) {
        rec_state(x);
        uint64_t *p = rec_op(x, OP_DRAW, 6, 0);
        p[0] = count, p[1] = inst, p[2] = start, p[3] = (uint32_t)base, p[4] = start_inst, p[5] = indexed;
        return;
    }
    if (!(ST_DRAWS++ & 4095)) DRAW_THREAD = pthread_mach_thread_np(pthread_self());
    if (!x->vs || (indexed && !x->ib)) {
        static int logged;
        if (!logged++) fprintf(stderr, "[d3d11] draw without %s: skipped\n", x->vs ? "an index buffer" : "a vertex shader");
        return;
    }
    if (x->topo < 1 || x->topo > 5) {  // point/line/triangle lists and strips
        static int logged;
        if (!logged++) fprintf(stderr, "[d3d11] primitive topology %u: draws skipped\n", x->topo);
        return;
    }
    Shader *vs = shader_of(x->vs), *ps = x->ps ? shader_of(x->ps) : NULL;
    if (!vs || (x->ps && !ps)) return;  // logged when created
    @autoreleasepool {
        id<MTLRenderCommandEncoder> e = encoder(x);
        if (!e) {
            static int logged;
            if (!logged++) fprintf(stderr, "[d3d11] draw with no render target or depth buffer: skipped\n");
            return;
        }
        PKey k = {(uint32_t)rd64(x->vs + S_HOST), x->ps ? (uint32_t)rd64(x->ps + S_HOST) : 0, x->il, x->blend, {0}, 0, x->enc_samples};
        for (int i = 0; i < 8; i++) if (x->rtv[i]) k.fmt[i] = (uint32_t)mtl_format(rd32(x->rtv[i] + V_FMT), BIND_RT);  // = rtv_tex()'s
        if (x->dsv) k.ds = (uint32_t)tex_of(rd64(x->dsv + V_RES)).pixelFormat;
        id<MTLRenderPipelineState> p = pipeline(&k);
        if (!p) return;
        dlog_draw(x, vs, ps, count, inst, start, base, indexed);
        // D3D11_RASTERIZER_DESC: FillMode @0, CullMode @4, FrontCounterClockwise @8, DepthBias @12, DepthBiasClamp @16,
        // SlopeScaledDepthBias @20, DepthClipEnable @24, ScissorEnable @28. NULL: solid, cull back, clip, no scissor.
        G rs = x->rs ? x->rs + ST_DESC : 0;
        uint32_t cull = rs ? rd32(rs + 4) : 3;
        MTLScissorRect sr = {0, 0, x->enc_w, x->enc_h};
        if (rs && rd32(rs + 28) && x->nsc) {
            int32_t l = x->sc[0][0] > 0 ? x->sc[0][0] : 0, t = x->sc[0][1] > 0 ? x->sc[0][1] : 0;
            int32_t r = x->sc[0][2] < (int32_t)x->enc_w ? x->sc[0][2] : (int32_t)x->enc_w;
            int32_t b = x->sc[0][3] < (int32_t)x->enc_h ? x->sc[0][3] : (int32_t)x->enc_h;
            if (r <= l || b <= t) return;  // nothing inside the scissor rect
            sr = (MTLScissorRect){l, t, r - l, b - t};
        }
        struct EncState *es = &x->es;
#define CH(field, val) (es->field != (val) ? (es->field = (val), 1) : 0)
#define CHM(field, val) (memcmp(&es->field, &(val), sizeof es->field) ? (memcpy(&es->field, &(val), sizeof es->field), 1) : 0)
        if (CH(pipe, (void *)p)) [e setRenderPipelineState:p];
        if (CH(cull, cull)) [e setCullMode:cull == 2 ? MTLCullModeFront : cull == 3 ? MTLCullModeBack : MTLCullModeNone];
        if (CH(wind, rs && rd32(rs + 8))) [e setFrontFacingWinding:es->wind ? MTLWindingCounterClockwise : MTLWindingClockwise];
        if (CH(fill, rs && rd32(rs) == 2)) [e setTriangleFillMode:es->fill ? MTLTriangleFillModeLines : MTLTriangleFillModeFill];
        // DepthBias on D24 (audit S4): D3D adds DepthBias * 2^-24; on Depth32Float Metal adds DepthBias * 2^(e - 23), e the
        // exponent of the primitive's max z: the same for z in [0.5, 1) (most of a perspective depth range), less nearer.
        // shortcut: not compensated; logged once per DSV format so it shows whether the game biases D24 targets at all.
        if (rs && rd32(rs + 12) && x->dsv) {
            static uint8_t seen[128];
            uint32_t f = rd32(rd64(x->dsv + V_RES) + O_DESC + 16) & 127;
            if (!seen[f]++) fprintf(stderr, "[d3d11] DepthBias %d slope %g on a DSV of format %u\n", (int32_t)rd32(rs + 12), rdf32(rs + 20), f);
        }
        float bias[3] = {rs ? (float)(int32_t)rd32(rs + 12) : 0, rs ? rdf32(rs + 20) : 0, rs ? rdf32(rs + 16) : 0};
        if (CHM(bias, bias)) [e setDepthBias:bias[0] slopeScale:bias[1] clamp:bias[2]];
        if (CH(clip, !rs || rd32(rs + 24))) [e setDepthClipMode:es->clip ? MTLDepthClipModeClip : MTLDepthClipModeClamp];
        if (CHM(sr, sr)) [e setScissorRect:sr];
        MTLViewport vp[16] = {{0, 0, x->enc_w, x->enc_h, 0, 1}};
        for (uint32_t i = 0; i < x->nvp; i++) vp[i] = (MTLViewport){x->vp[i][0], x->vp[i][1], x->vp[i][2], x->vp[i][3], x->vp[i][4], x->vp[i][5]};
        // Metal clamps a viewport to the render target where D3D only clips (the game draws its text cache, 800x288, with
        // a 1280x720 viewport): draw into the part inside the target and remap clip space (vpfix, see dxbc_msl.c) so
        // every pixel lands where D3D puts it. Only viewport 0 needs it: D3D, too, uses
        // the others only for SV_ViewportArrayIndex, which no game shader writes (and the game sets one viewport).
        // fix[4]: the draw's first vertex (BaseVertexLocation, or StartVertexLocation for Draw) as a uint; D3D's
        // SV_VertexID leaves it out, Metal's vertex_id doesn't (dxbc_msl.c subtracts it)
        float fix[8] = {1, 1, 0, 0};
        { uint32_t vb = indexed ? (uint32_t)base : start; memcpy(&fix[4], &vb, 4); }
        {
            double X = vp[0].originX, Y = vp[0].originY, W = vp[0].width, H = vp[0].height;
            double X2 = X > 0 ? X : 0, Y2 = Y > 0 ? Y : 0;
            double W2 = (X + W < x->enc_w ? X + W : x->enc_w) - X2, H2 = (Y + H < x->enc_h ? Y + H : x->enc_h) - Y2;
            if (W2 <= 0 || H2 <= 0) return;  // the viewport misses the target
            if (X2 != X || Y2 != Y || W2 != W || H2 != H) {
                fix[0] = W / W2, fix[1] = H / H2, fix[2] = (2 * (X - X2) + W - W2) / W2, fix[3] = (H2 - H - 2 * (Y - Y2)) / H2;
                vp[0].originX = X2, vp[0].originY = Y2, vp[0].width = W2, vp[0].height = H2;
            }
        }
        if (CHM(fix, fix)) [e setVertexBytes:fix length:sizeof fix atIndex:14];
        uint32_t nvp = x->nvp ? x->nvp : 1;
        if (CH(nvp, nvp) | (memcmp(es->vp, vp, nvp * sizeof *vp) ? (memcpy(es->vp, vp, nvp * sizeof *vp), 1) : 0)) [e setViewports:vp count:nvp];
        id<MTLDepthStencilState> dss = !x->dsv ? DSS_OFF : x->dss ? HOBJ[rd64(x->dss + DSS_HOST)] : DSS_DEFAULT;
        if (CH(dss, (void *)dss)) [e setDepthStencilState:dss];
        if (CH(sref, x->stencil_ref)) [e setStencilReferenceValue:x->stencil_ref];
        if (CHM(blendc, x->blend_factor)) [e setBlendColorRed:x->blend_factor[0] green:x->blend_factor[1] blue:x->blend_factor[2] alpha:x->blend_factor[3]];
        // vertex buffers: a changed stride with the same buffer and offset is set again too (es->vboff holds offset ^ stride << 40)
        for (int i = 0; i < 8; i++)  // slots 8-15: no pipeline reads them (make_pipeline)
            if (x->vb[i]) {
                id<MTLBuffer> b = HOBJ[rd64(x->vb[i] + O_HOST)];
                NSUInteger key = x->vb_off[i] ^ (NSUInteger)x->vb_stride[i] << 40;
                int bc = CH(vb[16 + i], (void *)b), oc = CH(vboff[16 + i], key);  // same buffer: only the offset is set (F5(2))
                if (bc) [e setVertexBuffer:b offset:x->vb_off[i] attributeStride:x->vb_stride[i] atIndex:16 + i];
                else if (oc) [e setVertexBufferOffset:x->vb_off[i] attributeStride:x->vb_stride[i] atIndex:16 + i];
            }
        if (CH(vb[ZERO_SLOT], (void *)ZERO)) [e setVertexBuffer:ZERO offset:0 atIndex:ZERO_SLOT];
        for (int s = 0; s < 2; s++) {
            Shader *sh = s ? ps : vs;
            if (!sh) continue;
            for (int i = 0; i < 14; i++) {
                if (!(sh->cbs >> i & 1)) continue;
                G cb = x->cbuf[s][i];
                if (cb) {  // D3D reads 0 past the bound range and past the buffer's end: a shorter one is padded
                    uint32_t size = rd32(cb + O_DESC), off = x->cboff[s][i], n = x->cbcnt[s][i];
                    uint32_t have = off < size ? size - off : 0, need = 16 * sh->info.cb_size[i];
                    if (n && n < have) have = n;
                    if (have < need) {
                        cb_padded(e, s, i, cb, off, have, need);
                        if (s) es->fb[i] = NULL; else es->vb[i] = NULL;  // the next draw binds its buffer again
                        continue;
                    }
                }
                id<MTLBuffer> b = cb ? HOBJ[rd64(cb + O_HOST)] : ZERO;
                NSUInteger off = cb ? x->cboff[s][i] : 0;  // *SetConstantBuffers1 ranges
                int bc = s ? CH(fb[i], (void *)b) : CH(vb[i], (void *)b), oc = s ? CH(fboff[i], off) : CH(vboff[i], off);
                if (bc) { if (s) [e setFragmentBuffer:b offset:off atIndex:i]; else [e setVertexBuffer:b offset:off atIndex:i]; }
                else if (oc) { if (s) [e setFragmentBufferOffset:off atIndex:i]; else [e setVertexBufferOffset:off atIndex:i]; }
            }
            // structured buffer SRVs: D3D11_BUFFER_SRV { FirstElement, NumElements } at view desc + 8; the counts
            // (0 for an unbound slot: every read gives 0) go to buffer 30 for the shader's range test
            uint32_t sbn[6] = {0};
            for (int k = 0; k < 6; k++) {
                if (!sh->sb[k]) continue;
                G v = x->srv[s][sh->sb[k] - 1], r = v ? rd64(v + V_RES) : 0;
                int buf = r && rd64(r) == BUFFER_VT;
                if (buf) sbn[k] = rd32(v + V_FMT + 12);
                id<MTLBuffer> b = buf ? HOBJ[rd64(r + O_HOST)] : ZERO;
                NSUInteger off = buf ? (NSUInteger)rd32(v + V_FMT + 8) * rd32(r + O_DESC + 20) : 0;
                if (s ? CH(fb[24 + k], (void *)b) | CH(fboff[24 + k], off) : CH(vb[24 + k], (void *)b) | CH(vboff[24 + k], off)) {
                    if (s) [e setFragmentBuffer:b offset:off atIndex:24 + k]; else [e setVertexBuffer:b offset:off atIndex:24 + k];
                }
            }
            if (sh->sb[0]) { if (s) [e setFragmentBytes:sbn length:sizeof sbn atIndex:30]; else [e setVertexBytes:sbn length:sizeof sbn atIndex:30]; }
            for (int j = 0; j < sh->ntex; j++) {
                int i = sh->texs[j];
                G v = x->srv[s][i], r = v ? rd64(v + V_RES) : 0;
                // buffer SRVs belong to structured slots (above): one in a texture slot is a game/translator mismatch
                id<MTLTexture> t = r && rd64(r) != BUFFER_VT ? srv_tex(v, sh->tex[i]) : DUMMY[sh->tex[i]];
                if (v && t == DUMMY[sh->tex[i]] && !(sh->dummied[i / 8] >> i % 8 & 1)) {
                    sh->dummied[i / 8] |= 1 << i % 8;
                    fprintf(stderr, "[d3d11] %s t%d (%s): the game's SRV (%s, format %u) replaced by a dummy\n", sh->name, i,
                            TT[sh->tex[i]].msl, rd64(r) == BUFFER_VT ? "a buffer" : "texture", rd32(v + V_FMT));
                }
                if (s ? CH(ft[i], (void *)t) : CH(vt[i], (void *)t)) {
                    if (s) [e setFragmentTexture:t atIndex:i]; else [e setVertexTexture:t atIndex:i];
                }
            }
            for (int i = 0; i < 16; i++) {
                id<MTLSamplerState> sm = x->samp[s][i] ? HOBJ[rd64(x->samp[s][i] + SAMP_HOST)] : SAMP_DEFAULT;
                if (s ? CH(fsm[i], (void *)sm) : CH(vsm[i], (void *)sm)) {
                    if (s) [e setFragmentSamplerState:sm atIndex:i]; else [e setVertexSamplerState:sm atIndex:i];
                }
            }
        }
#undef CH
#undef CHM
        MTLPrimitiveType pt = x->topo - 1;  // D3D11_PRIMITIVE_TOPOLOGY 1..5 = Metal's plus one
        if (indexed) {
            int i16 = x->ib_fmt == 57;  // DXGI_FORMAT_R16_UINT, else R32_UINT
            [e drawIndexedPrimitives:pt indexCount:count indexType:i16 ? MTLIndexTypeUInt16 : MTLIndexTypeUInt32
                         indexBuffer:HOBJ[rd64(x->ib + O_HOST)] indexBufferOffset:x->ib_off + start * (i16 ? 2 : 4)
                       instanceCount:inst baseVertex:base baseInstance:start_inst];
        } else {
            [e drawPrimitives:pt vertexStart:start vertexCount:count instanceCount:inst baseInstance:start_inst];
        }
    }
}
// Draw(count, start vertex), DrawIndexed(count, start index, base vertex),
// DrawInstanced(count, instances, start vertex, start instance), DrawIndexedInstanced(count, instances, start index,
// base vertex, start instance)
COM_METHOD(d3d11, ID3D11DeviceContext, Draw) { draw(ARG(0), U(1), 1, U(2), 0, 0, 0); }
COM_METHOD(d3d11, ID3D11DeviceContext, DrawIndexed) { draw(ARG(0), U(1), 1, U(2), (int32_t)U(3), 0, 1); }
COM_METHOD(d3d11, ID3D11DeviceContext, DrawInstanced) { draw(ARG(0), U(1), U(2), U(3), 0, U(4), 0); }
COM_METHOD(d3d11, ID3D11DeviceContext, DrawIndexedInstanced) { draw(ARG(0), U(1), U(2), U(3), (int32_t)U(4), U(5), 1); }

// ---- the rest of the COM surface ----------------------------------------------------------------------------------
// Every method of the vtables above has a host body: what Metal can do is done, what this port has no stage for (GS, HS,
// DS, CS, UAVs, stream out, predication) is kept for the Get* methods and logged once when it would matter.
#define ONCE(...) do { static int once_; if (!__atomic_exchange_n(&once_, 1, __ATOMIC_RELAXED)) fprintf(stderr, "[d3d11] " __VA_ARGS__); } while (0)

// Private data (ID3D11DeviceChild / IDXGIObject Get/SetPrivateData(Interface)): per (object, GUID), bytes or an
// interface the store holds a reference on (AddRef on set, Release on replace / removal, AddRef on Get, per D3D).
// shortcut: when an object is freed, interfaces that are the guest's own objects keep the store's reference (releasing
// them needs a guest call outside one); ours are released.
typedef struct Priv { G o; uint8_t guid[16]; uint32_t size; G iface; uint8_t *data; struct Priv *next; } Priv;
static Priv *PRIV[1024];
static pthread_mutex_t PRIV_LOCK = PTHREAD_MUTEX_INITIALIZER;
static Priv **priv_find(G o, G guid) {  // PRIV_LOCK held
    Priv **p = &PRIV[(o >> 3) % N(PRIV)];
    while (*p && !((*p)->o == o && !memcmp((*p)->guid, P(guid), 16))) p = &(*p)->next;
    return p;
}
static void com_call1(CPU *c, G o, int slot) { uint64_t a = o; call_guest(c, rd64(rd64(o) + 8 * (uint64_t)slot), 1, &a); }
static void priv_release_iface(CPU *c, G i) {
    if (!i) return;
    if (own_vt(i)) release_obj(i);
    else if (c) com_call1(c, i, 2);
}
static void priv_drop(G o) {
    pthread_mutex_lock(&PRIV_LOCK);
    Priv *gone = NULL;
    for (Priv **p = &PRIV[(o >> 3) % N(PRIV)]; *p;)
        if ((*p)->o == o) { Priv *e = *p; *p = e->next; e->next = gone, gone = e; } else p = &(*p)->next;
    pthread_mutex_unlock(&PRIV_LOCK);
    while (gone) { Priv *e = gone; gone = e->next; priv_release_iface(NULL, e->iface); free(e->data), free(e); }
}
// (this, guid, size, data) and (this, guid, IUnknown *): data NULL / size 0 / NULL interface removes the entry.
static uint32_t priv_set(CPU *c, G o, G guid, uint32_t size, G data, G iface) {
    if (!guid) return E_INVALIDARG;
    Priv *e = NULL;
    if (iface) com_call1(c, iface, 1);  // AddRef before the lock (it may run guest code)
    else if (data && size) {
        e = calloc(1, sizeof *e);
        e->data = malloc(size), memcpy(e->data, P(data), size), e->size = size;
    }
    if (iface) e = calloc(1, sizeof *e), e->iface = iface, e->size = 8;
    if (e) e->o = o, memcpy(e->guid, P(guid), 16);
    pthread_mutex_lock(&PRIV_LOCK);
    Priv **p = priv_find(o, guid), *old = *p;
    if (old) *p = old->next;
    if (e) e->next = PRIV[(o >> 3) % N(PRIV)], PRIV[(o >> 3) % N(PRIV)] = e;
    pthread_mutex_unlock(&PRIV_LOCK);
    if (old) { priv_release_iface(c, old->iface); free(old->data), free(old); }
    return S_OK;
}
static uint32_t priv_get(CPU *c, G o, G guid, G psize, G data) {  // (this, guid, UINT *size, data)
    if (!guid || !psize) return E_INVALIDARG;
    pthread_mutex_lock(&PRIV_LOCK);
    Priv *e = *priv_find(o, guid);
    uint32_t size = e ? e->size : 0, r = S_OK;
    G iface = e ? e->iface : 0;
    uint8_t buf[256], *copy = e && e->data ? (e->size <= sizeof buf ? buf : malloc(e->size)) : NULL;
    if (copy) memcpy(copy, e->data, e->size);
    pthread_mutex_unlock(&PRIV_LOCK);
    if (!e) r = DXGI_ERROR_NOT_FOUND, size = 0;
    else if (data && rd32(psize) < size) r = DXGI_ERROR_MORE_DATA;
    else if (data && iface) com_call1(c, iface, 1), wr64(data, iface);
    else if (data) memcpy(P(data), copy, size);
    wr32(psize, size);
    if (copy && copy != buf) free(copy);
    return r;
}
// Bodies registered under many names (rt_register_import directly): HOST's entry and return by hand.
#define RAW_IN uint64_t sp = c->rsp
#define RAW_OUT c->rsp = sp + 8
static void pd_get(CPU *c) { RAW_IN; ret_i32(c, priv_get(c, ARG(0), ARG(1), ARG(2), ARG(3))); RAW_OUT; }
static void pd_set(CPU *c) { RAW_IN; ret_i32(c, priv_set(c, ARG(0), ARG(1), U(2), ARG(3), 0)); RAW_OUT; }
static void pd_seti(CPU *c) { RAW_IN; ret_i32(c, priv_set(c, ARG(0), ARG(1), 0, 0, ARG(2))); RAW_OUT; }
static void child_device(CPU *c) { RAW_IN; out_obj(ARG(1), rd64(ARG(0) + O_DEV)); RAW_OUT; }
// Eviction priority: stored as private data under a GUID of our own.
static const uint8_t EVICT_GUID[16] = "as64mac-evict-pr";
static void evict_set(CPU *c) {
    RAW_IN;
    G g = heap_alloc(20), v = g + 16;
    memcpy(P(g), EVICT_GUID, 16), wr32(v, U(1));
    priv_set(c, ARG(0), g, 4, v, 0);
    heap_free(g);
    RAW_OUT;
}
static void evict_get(CPU *c) {
    RAW_IN;
    G g = heap_alloc(24), v = g + 16, n = g + 20;
    memcpy(P(g), EVICT_GUID, 16), wr32(v, 0x50000000 /* NORMAL */), wr32(n, 4);
    priv_get(c, ARG(0), g, n, v);
    ret_i32(c, rd32(v));
    heap_free(g);
    RAW_OUT;
}
__attribute__((constructor)) static void register_common(void) {
    static const char *const D3D[] = {"ID3D11Device", "ID3D11DeviceContext", "IDXGISwapChain", "ID3D11Texture1D",
        "ID3D11Texture2D", "ID3D11Texture3D", "ID3D11Buffer", "ID3D11RenderTargetView", "ID3D11ShaderResourceView",
        "ID3D11DepthStencilView", "ID3D11UnorderedAccessView", "ID3D11CommandList", "ID3D11BlendState",
        "ID3D11DepthStencilState", "ID3D11RasterizerState", "ID3D11SamplerState", "ID3D11VertexShader", "ID3D11PixelShader",
        "ID3D11GeometryShader", "ID3D11HullShader", "ID3D11DomainShader", "ID3D11ComputeShader", "ID3D11InputLayout",
        "ID3D11Query", "ID3D11Predicate", "ID3D11ClassLinkage"};
    static const char *const DXGI[] = {"IDXGIFactory", "IDXGIAdapter", "IDXGIOutput"};
    // children without a GetDevice of their own above
    static const char *const DEV[] = {"ID3D11Texture1D", "ID3D11Texture3D", "ID3D11Buffer", "ID3D11RenderTargetView",
        "ID3D11ShaderResourceView", "ID3D11DepthStencilView", "ID3D11UnorderedAccessView", "ID3D11CommandList",
        "ID3D11VertexShader", "ID3D11PixelShader", "ID3D11GeometryShader", "ID3D11HullShader", "ID3D11DomainShader",
        "ID3D11ComputeShader", "ID3D11InputLayout", "ID3D11Predicate", "ID3D11ClassLinkage"};
    static const char *const RES[] = {"ID3D11Texture1D", "ID3D11Texture2D", "ID3D11Texture3D", "ID3D11Buffer"};
    static char names[256][64];
    int k = 0;
#define REG_ALL(dll, list, method, fn)                                                                  \
    for (int i = 0; i < N(list); i++, k++) {                                                            \
        snprintf(names[k], sizeof names[k], "%s::%s", list[i], method);                                 \
        rt_register_import(dll, names[k], fn);                                                          \
    }
    REG_ALL("d3d11.dll", D3D, "GetPrivateData", pd_get)
    REG_ALL("d3d11.dll", D3D, "SetPrivateData", pd_set)
    REG_ALL("d3d11.dll", D3D, "SetPrivateDataInterface", pd_seti)
    REG_ALL("dxgi.dll", DXGI, "GetPrivateData", pd_get)
    REG_ALL("dxgi.dll", DXGI, "SetPrivateData", pd_set)
    REG_ALL("dxgi.dll", DXGI, "SetPrivateDataInterface", pd_seti)
    REG_ALL("d3d11.dll", DEV, "GetDevice", child_device)
    REG_ALL("d3d11.dll", RES, "SetEvictionPriority", evict_set)
    REG_ALL("d3d11.dll", RES, "GetEvictionPriority", evict_get)
#undef REG_ALL
}

// ---- ID3D11Device: the remaining methods ----
// D3D11_TEXTURE1D_DESC { Width, MipLevels, ArraySize, Format, Usage, BindFlags, CPUAccessFlags, MiscFlags } and
// D3D11_TEXTURE3D_DESC { Width, Height, Depth, MipLevels, Format, Usage, BindFlags, CPUAccessFlags, MiscFlags }: made as
// 2D (height 1) / 3D Metal textures, with the 2D form of the desc at O_DESC (what the shared texture paths read) and
// the caller's desc after the Map fields (GetDesc). shortcut: Map/UpdateSubresource of a 3D texture reach its first
// depth slice only (logged); no game shader declares 1D/3D textures (the translator has none), so they are bound as dummies.
static uint32_t new_texture_nd(G dev, G desc, G init, int three, G out) {
    if (!desc) return E_INVALIDARG;
    G d2 = heap_calloc(1, TEX2D_DESC_SIZE);
    uint32_t depth = 1;
    if (three) {
        wr32(d2, rd32(desc)), wr32(d2 + 4, rd32(desc + 4)), depth = rd32(desc + 8), wr32(d2 + 8, rd32(desc + 12)), wr32(d2 + 12, 1);
        memcpy(P(d2 + 16), P(desc + 16), 4), memcpy(P(d2 + 28), P(desc + 20), 16);
    } else {
        wr32(d2, rd32(desc)), wr32(d2 + 4, 1), wr32(d2 + 8, rd32(desc + 4)), wr32(d2 + 12, rd32(desc + 8)), wr32(d2 + 16, rd32(desc + 12));
        memcpy(P(d2 + 28), P(desc + 16), 16);
    }
    wr32(d2 + 20, 1);
    uint32_t r = E_INVALIDARG;
    if (mtl_format(rd32(d2 + 16), rd32(d2 + 32)) != MTLPixelFormatInvalid) {
        r = 1;  // S_FALSE: a NULL out only validates
        if (out) @autoreleasepool {
            G t = new_texture(dev, d2, init, depth ? depth : 1, three ? TEXTURE3D_VT : TEXTURE1D_VT);
            if (t) memcpy(P(t + T_ND), P(desc), three ? 36 : 32);
            wr64(out, t);
            r = t ? S_OK : E_OUTOFMEMORY;
        }
    } else if (out) wr64(out, 0);
    heap_free(d2);
    return r;
}
COM_METHOD(d3d11, ID3D11Device, CreateTexture1D) { ret_i32(c, new_texture_nd(ARG(0), ARG(1), ARG(2), 0, ARG(3))); }
COM_METHOD(d3d11, ID3D11Device, CreateTexture3D) { ret_i32(c, new_texture_nd(ARG(0), ARG(1), ARG(2), 1, ARG(3))); }
COM_METHOD(d3d11, ID3D11Texture1D, GetDesc) { memcpy(P(ARG(1)), P(ARG(0) + T_ND), 32); }
COM_METHOD(d3d11, ID3D11Texture3D, GetDesc) { memcpy(P(ARG(1)), P(ARG(0) + T_ND), 36); }
COM_METHOD(d3d11, ID3D11Texture1D, GetType) { if (ARG(1)) wr32(ARG(1), 2); }
COM_METHOD(d3d11, ID3D11Texture3D, GetType) { if (ARG(1)) wr32(ARG(1), 4); }
// (this, code, length, SO declaration, n, strides, n strides, rasterized stream, linkage, out): a geometry shader
// object (GS are never run here, see SHADER).
COM_METHOD(d3d11, ID3D11Device, CreateGeometryShaderWithStreamOutput) {
    if (!ARG(1) || ARG(2) < 32) return ret_i32(c, E_INVALIDARG);
    if (!ARG(9)) return ret_i32(c, 1);
    ONCE("CreateGeometryShaderWithStreamOutput: made, never run (no GS / stream out)\n");
    wr64(ARG(9), new_shader(&GeometryShader_VT, "ID3D11GeometryShader", "gs", ARG(0), ARG(1), (uint32_t)ARG(2)));
    ret_i32(c, S_OK);
}
static const char *const LINKAGE_M[] = {"QueryInterface", "AddRef", "Release", "GetDevice", "GetPrivateData",
    "SetPrivateData", "SetPrivateDataInterface", "GetClassInstance", "CreateClassInstance"};
COM_METHOD(d3d11, ID3D11Device, CreateClassLinkage) {  // (this, out): a linkage without class instances
    static G vt;
    if (!ARG(1)) return ret_i32(c, E_INVALIDARG);
    if (!vt) vt = com_vtable("d3d11.dll", "ID3D11ClassLinkage", LINKAGE_M, N(LINKAGE_M));
    G o = com_new(vt, O_DEV + 8);
    wr64(o + O_DEV, ARG(0)), wr64(ARG(1), o);
    ret_i32(c, S_OK);
}
// GetClassInstance(this, name, index, out) / CreateClassInstance(this, type name, cb offset, cv offset, tex, sampler, out)
COM_METHOD(d3d11, ID3D11ClassLinkage, GetClassInstance) { ONCE("class instances: none\n"); if (ARG(3)) wr64(ARG(3), 0); ret_i32(c, E_INVALIDARG); }
COM_METHOD(d3d11, ID3D11ClassLinkage, CreateClassInstance) { ONCE("class instances: none\n"); if (ARG(6)) wr64(ARG(6), 0); ret_i32(c, E_INVALIDARG); }
// Predicates are queries with their own interface (OCCLUSION_PREDICATE counts like an occlusion query).
static const char *const PREDICATE_M[] = {"QueryInterface", "AddRef", "Release", "GetDevice", "GetPrivateData",
    "SetPrivateData", "SetPrivateDataInterface", "GetDataSize", "GetDesc"};
COM_METHOD(d3d11, ID3D11Device, CreatePredicate) {
    if (!ARG(1)) return ret_i32(c, E_INVALIDARG);
    if (!ARG(2)) return ret_i32(c, 1);
    if (!Predicate_VT) Predicate_VT = com_vtable("d3d11.dll", "ID3D11Predicate", PREDICATE_M, N(PREDICATE_M)), own_release(Predicate_VT);
    G q = new_query(ARG(0), ARG(1), Predicate_VT);
    wr64(ARG(2), q);
    ret_i32(c, q ? S_OK : E_OUTOFMEMORY);
}
COM_METHOD(d3d11, ID3D11Predicate, GetDesc) { wr32(ARG(1), rd32(ARG(0) + Q_TYPE)), wr32(ARG(1) + 4, rd32(ARG(0) + Q_MISC)); }
COM_METHOD(d3d11, ID3D11Predicate, GetDataSize) { ret_i32(c, query_size(rd32(ARG(0) + Q_TYPE))); }
// Performance counters: none (D3D: a driver may expose none).
COM_METHOD(d3d11, ID3D11Device, CreateCounter) { if (ARG(2)) wr64(ARG(2), 0); ret_i32(c, DXGI_ERROR_UNSUPPORTED); }
COM_METHOD(d3d11, ID3D11Device, CheckCounterInfo) {  // D3D11_COUNTER_INFO { LastDeviceDependentCounter, NumSimultaneousCounters, NumDetectableParallelUnits (UINT8) }
    if (ARG(1)) memset(P(ARG(1)), 0, 12), wr8(ARG(1) + 8, 1);
}
COM_METHOD(d3d11, ID3D11Device, CheckCounter) { ret_i32(c, E_INVALIDARG); }
COM_METHOD(d3d11, ID3D11Device, OpenSharedResource) { ONCE("OpenSharedResource: no shared resources\n"); if (ARG(3)) wr64(ARG(3), 0); ret_i32(c, E_INVALIDARG); }
// D3D11_FORMAT_SUPPORT bits for a DXGI format, from what this port does with its Metal format.
static uint32_t format_support(uint32_t f) {
    MTLPixelFormat pf = mtl_format(f, 0), pd = mtl_format(f, BIND_DS);
    uint32_t vs;
    if (pf == MTLPixelFormatInvalid) return 0;
    uint32_t s = 0x20 | 0x80 | 0x100 | 0x1000 | 0x20000 | 0x10;  // 2D, cube, load, mip, CPU lockable, 1D
    if (vtx_format(f, &vs) != MTLVertexFormatInvalid) s |= 0x1 | 0x2;  // buffer, vertex buffer
    if (f == 42 || f == 57) s |= 0x4;                                // index buffer
    if (is_depth(pd)) return s | 0x10000 | 0x400 | 0x200000 | (pd == pf ? 0 : 0x200);  // depth-stencil, comparison, MSAA
    int integer = (pf >= MTLPixelFormatR8Uint && pf <= MTLPixelFormatR8Sint) || (pf >= MTLPixelFormatR16Uint && pf <= MTLPixelFormatR16Sint) ||
                  (pf >= MTLPixelFormatRG8Uint && pf <= MTLPixelFormatRG8Sint) || (pf >= MTLPixelFormatR32Uint && pf <= MTLPixelFormatR32Sint) ||
                  (pf >= MTLPixelFormatRG16Uint && pf <= MTLPixelFormatRG16Sint) || (pf >= MTLPixelFormatRGBA8Uint && pf <= MTLPixelFormatRGBA8Sint) ||
                  pf == MTLPixelFormatRGB10A2Uint || (pf >= MTLPixelFormatRG32Uint && pf <= MTLPixelFormatRG32Sint) ||
                  (pf >= MTLPixelFormatRGBA16Uint && pf <= MTLPixelFormatRGBA16Sint) || (pf >= MTLPixelFormatRGBA32Uint && pf <= MTLPixelFormatRGBA32Sint);
    s |= 0x40;  // 3D
    if (is_bc(pf)) return s | 0x200;  // sample
    s |= 0x4000 | 0x200000 | 0x400000 | 0x2000000;  // render target, MSAA render target / load, typed UAV
    if (!integer) s |= 0x200 | 0x800 | 0x8000 | 0x2000 | 0x40000 | 0x800000;  // sample, mono text, blend, mip autogen, resolve, gather
    if (pf == MTLPixelFormatRGBA8Unorm || pf == MTLPixelFormatBGRA8Unorm || pf == MTLPixelFormatRGBA8Unorm_sRGB ||
        pf == MTLPixelFormatBGRA8Unorm_sRGB || pf == MTLPixelFormatRGBA16Float || pf == MTLPixelFormatRGB10A2Unorm) s |= 0x80000;  // display
    return s;
}
COM_METHOD(d3d11, ID3D11Device, CheckFormatSupport) {  // (this, format, UINT *support)
    if (!ARG(2)) return ret_i32(c, E_INVALIDARG);
    uint32_t s = format_support(U(1));
    wr32(ARG(2), s);
    ret_i32(c, s ? S_OK : E_FAIL);
}
// (this, D3D11_FEATURE, data, size)
COM_METHOD(d3d11, ID3D11Device, CheckFeatureSupport) {
    uint32_t f = U(1), n = U(3);
    G d = ARG(2);
    static const uint8_t SIZE[] = {8, 4, 8, 8, 4, 56, 4, 4, 8, 4};
    if (f >= sizeof SIZE || !d || n != SIZE[f]) { ONCE("CheckFeatureSupport(%u, size %u): E_INVALIDARG\n", f, n); return ret_i32(c, E_INVALIDARG); }
    if (f == 2 || f == 3) {  // FORMAT_SUPPORT(2) { InFormat, OutFormatSupport }
        uint32_t s = f == 2 ? format_support(rd32(d)) : 0;
        wr32(d + 4, s);
        return ret_i32(c, f == 2 && !s ? E_FAIL : S_OK);
    }
    memset(P(d), 0, n);
    if (f == 0) wr32(d, 1), wr32(d + 4, 1);  // THREADING: concurrent creates; command lists (replayed natively, see "deferred contexts")
    if (f == 6) wr32(d, 1);                   // ARCHITECTURE_INFO: tile-based deferred renderer
    if (f == 7 || f == 9) wr32(d, 1);         // D3D9 options: non-pow2 textures; D3D9 shadow: depth as texture with comparison
    // D3D11_OPTIONS (D3D 11.1): AS64's constant ring needs ConstantBufferOffsetting (@28, *SetConstantBuffers1 ranges) and
    // MapNoOverwriteOnDynamicConstantBuffer (@32); ConstantBufferPartialUpdate (@24, UpdateSubresource1 with a box) too.
    if (f == 5) wr32(d + 24, 1), wr32(d + 28, 1), wr32(d + 32, 1);
    ret_i32(c, S_OK);
}
static uint32_t EXCEPTION_MODE;
COM_METHOD(d3d11, ID3D11Device, SetExceptionMode) { EXCEPTION_MODE = U(1); ret_i32(c, S_OK); }
COM_METHOD(d3d11, ID3D11Device, GetExceptionMode) { ret_i32(c, EXCEPTION_MODE); }

// ---- ID3D11DeviceContext: the remaining methods ----
// GS / HS / DS / CS stages: bindings kept (ext.st), shaders never run (logged once each kind when one is set).
#define XSTAGE(S, i)                                                                                        \
    COM_METHOD(d3d11, ID3D11DeviceContext, S##SetConstantBuffers) { set_slots(ctx_of(ARG(0))->ext.st[i].cbuf, 14, U(1), U(2), ARG(3)); } \
    COM_METHOD(d3d11, ID3D11DeviceContext, S##SetConstantBuffers1) {                                    \
        if (ARG(4)) ONCE(#S "SetConstantBuffers1: ranges kept as whole buffers (no " #S " stage)\n");         \
        set_slots(ctx_of(ARG(0))->ext.st[i].cbuf, 14, U(1), U(2), ARG(3));                                  \
    }                                                                                                       \
    COM_METHOD(d3d11, ID3D11DeviceContext, S##SetShaderResources) { set_slots(ctx_of(ARG(0))->ext.st[i].srv, 128, U(1), U(2), ARG(3)); } \
    COM_METHOD(d3d11, ID3D11DeviceContext, S##SetSamplers) { set_slots(ctx_of(ARG(0))->ext.st[i].samp, 16, U(1), U(2), ARG(3)); }       \
    COM_METHOD(d3d11, ID3D11DeviceContext, S##GetConstantBuffers) { get_slots(ctx_of(ARG(0))->ext.st[i].cbuf, 14, U(1), U(2), ARG(3)); } \
    COM_METHOD(d3d11, ID3D11DeviceContext, S##GetConstantBuffers1) {                                    \
        get_slots(ctx_of(ARG(0))->ext.st[i].cbuf, 14, U(1), U(2), ARG(3));                                  \
        for (uint32_t k = 0; k < U(2); k++) {                                                               \
            G b = U(1) + k < 14 ? ctx_of(ARG(0))->ext.st[i].cbuf[U(1) + k] : 0;                             \
            if (ARG(4)) wr32(ARG(4) + 4 * (uint64_t)k, 0);                                                  \
            if (ARG(5)) wr32(ARG(5) + 4 * (uint64_t)k, b ? rd32(b + O_DESC) / 16 : 0);                      \
        }                                                                                                   \
    }                                                                                                       \
    COM_METHOD(d3d11, ID3D11DeviceContext, S##GetShaderResources) { get_slots(ctx_of(ARG(0))->ext.st[i].srv, 128, U(1), U(2), ARG(3)); } \
    COM_METHOD(d3d11, ID3D11DeviceContext, S##GetSamplers) { get_slots(ctx_of(ARG(0))->ext.st[i].samp, 16, U(1), U(2), ARG(3)); }       \
    COM_METHOD(d3d11, ID3D11DeviceContext, S##SetShader) {                                              \
        if (ARG(1)) ONCE(#S "SetShader: bound, never run (no " #S " stage)\n");                             \
        ctx_of(ARG(0))->ext.st[i].sh = ARG(1);                                                              \
    }                                                                                                       \
    COM_METHOD(d3d11, ID3D11DeviceContext, S##GetShader) { get_slots(&ctx_of(ARG(0))->ext.st[i].sh, 1, 0, 1, ARG(1)); if (ARG(3)) wr32(ARG(3), 0); }
XSTAGE(GS, 0)
XSTAGE(HS, 1)
XSTAGE(DS, 2)
XSTAGE(CS, 3)
COM_METHOD(d3d11, ID3D11DeviceContext, CSSetUnorderedAccessViews) {  // (this, start, n, UAVs, initial counts)
    set_slots(ctx_of(ARG(0))->ext.cs_uav, 8, U(1), U(2), ARG(3));
}
COM_METHOD(d3d11, ID3D11DeviceContext, CSGetUnorderedAccessViews) { get_slots(ctx_of(ARG(0))->ext.cs_uav, 8, U(1), U(2), ARG(3)); }
COM_METHOD(d3d11, ID3D11DeviceContext, Dispatch) { ONCE("Dispatch: skipped (no compute)\n"); }
COM_METHOD(d3d11, ID3D11DeviceContext, DispatchIndirect) { ONCE("DispatchIndirect: skipped (no compute)\n"); }
// (this, n RTVs or KEEP (~0), RTVs, DSV, UAV start, n UAVs or KEEP, UAVs, initial counts)
COM_METHOD(d3d11, ID3D11DeviceContext, OMSetRenderTargetsAndUnorderedAccessViews) {
    Ctx *x = ctx_of(ARG(0));
    if (U(1) != 0xffffffffu) {
        memset(x->rtv, 0, sizeof x->rtv);
        set_slots(x->rtv, 8, 0, U(1), ARG(2));
        x->dsv = ARG(3);
    }
    if (U(5) != 0xffffffffu) {
        memset(x->ext.om_uav, 0, sizeof x->ext.om_uav);
        set_slots(x->ext.om_uav, 8, U(4), U(5), ARG(6));
        for (uint32_t i = 0; i < U(5) && ARG(6); i++) if (rd64(ARG(6) + 8 * (uint64_t)i)) ONCE("pixel shader UAVs: bound, not written\n");
    }
}
COM_METHOD(d3d11, ID3D11DeviceContext, OMGetRenderTargets) {  // (this, n, RTVs out, DSV out)
    Ctx *x = ctx_of(ARG(0));
    get_slots(x->rtv, 8, 0, U(1), ARG(2));
    get_slots(&x->dsv, 1, 0, 1, ARG(3));
}
// (this, n RTVs, RTVs, DSV, UAV start, n UAVs, UAVs)
COM_METHOD(d3d11, ID3D11DeviceContext, OMGetRenderTargetsAndUnorderedAccessViews) {
    Ctx *x = ctx_of(ARG(0));
    get_slots(x->rtv, 8, 0, U(1), ARG(2));
    get_slots(&x->dsv, 1, 0, 1, ARG(3));
    get_slots(x->ext.om_uav, 8, U(4), U(5), ARG(6));
}
COM_METHOD(d3d11, ID3D11DeviceContext, OMGetBlendState) {  // (this, blend state out, FLOAT[4] out, UINT *sample mask)
    Ctx *x = ctx_of(ARG(0));
    get_slots(&x->blend, 1, 0, 1, ARG(1));
    if (ARG(2)) memcpy(P(ARG(2)), x->blend_factor, 16);
    if (ARG(3)) wr32(ARG(3), x->ext.sample_mask);
}
COM_METHOD(d3d11, ID3D11DeviceContext, OMGetDepthStencilState) {  // (this, state out, UINT *stencil ref)
    Ctx *x = ctx_of(ARG(0));
    get_slots(&x->dss, 1, 0, 1, ARG(1));
    if (ARG(2)) wr32(ARG(2), x->stencil_ref);
}
COM_METHOD(d3d11, ID3D11DeviceContext, RSGetState) { get_slots(&ctx_of(ARG(0))->rs, 1, 0, 1, ARG(1)); }
// (this, UINT *n, array or NULL): NULL asks for the count; else up to *n are copied, the rest of *n zeroed, *n = count
static void get_rects(G pn, G out, const void *src, uint32_t have, uint32_t size) {
    if (!pn) return;
    if (out) {
        uint32_t want = rd32(pn), k = have < want ? have : want;
        memcpy(P(out), src, k * size);
        if (want > k) memset(P(out + k * size), 0, (want - k) * size);
    }
    wr32(pn, have);
}
COM_METHOD(d3d11, ID3D11DeviceContext, RSGetViewports) { Ctx *x = ctx_of(ARG(0)); get_rects(ARG(1), ARG(2), x->vp, x->nvp, 24); }
COM_METHOD(d3d11, ID3D11DeviceContext, RSGetScissorRects) { Ctx *x = ctx_of(ARG(0)); get_rects(ARG(1), ARG(2), x->sc, x->nsc, 16); }
COM_METHOD(d3d11, ID3D11DeviceContext, IAGetInputLayout) { get_slots(&ctx_of(ARG(0))->il, 1, 0, 1, ARG(1)); }
COM_METHOD(d3d11, ID3D11DeviceContext, IAGetPrimitiveTopology) { if (ARG(1)) wr32(ARG(1), ctx_of(ARG(0))->topo); }
COM_METHOD(d3d11, ID3D11DeviceContext, IAGetIndexBuffer) {  // (this, buffer out, format out, offset out)
    Ctx *x = ctx_of(ARG(0));
    get_slots(&x->ib, 1, 0, 1, ARG(1));
    if (ARG(2)) wr32(ARG(2), x->ib_fmt);
    if (ARG(3)) wr32(ARG(3), x->ib_off);
}
COM_METHOD(d3d11, ID3D11DeviceContext, IAGetVertexBuffers) {  // (this, start, n, buffers out, strides out, offsets out)
    Ctx *x = ctx_of(ARG(0));
    get_slots(x->vb, 16, U(1), U(2), ARG(3));
    for (uint32_t i = 0; i < U(2); i++) {
        uint32_t s = U(1) + i;
        if (ARG(4)) wr32(ARG(4) + 4 * (uint64_t)i, s < 16 ? x->vb_stride[s] : 0);
        if (ARG(5)) wr32(ARG(5) + 4 * (uint64_t)i, s < 16 ? x->vb_off[s] : 0);
    }
}
COM_METHOD(d3d11, ID3D11DeviceContext, SOSetTargets) {  // (this, n, buffers, offsets): kept, nothing streams out
    Ctx *x = ctx_of(ARG(0));
    memset(x->ext.so, 0, sizeof x->ext.so);
    set_slots(x->ext.so, 4, 0, U(1), ARG(2));
    for (uint32_t i = 0; i < U(1) && i < 4; i++) x->ext.so_off[i] = ARG(3) ? rd32(ARG(3) + 4 * (uint64_t)i) : 0;
    for (uint32_t i = 0; i < U(1) && i < 4; i++) if (x->ext.so[i]) ONCE("SOSetTargets: bound, nothing streams out\n");
}
COM_METHOD(d3d11, ID3D11DeviceContext, SOGetTargets) { get_slots(ctx_of(ARG(0))->ext.so, 4, 0, U(1), ARG(2)); }
COM_METHOD(d3d11, ID3D11DeviceContext, DrawAuto) { ONCE("DrawAuto: skipped (no stream out)\n"); }
// Predicated rendering is not applied (every draw runs, as if the predicate always passed).
COM_METHOD(d3d11, ID3D11DeviceContext, SetPredication) {
    Ctx *x = ctx_of(ARG(0));
    if (ARG(1)) ONCE("SetPredication: kept, not applied (draws always run)\n");
    x->ext.pred = ARG(1), x->ext.pred_value = U(2);
}
COM_METHOD(d3d11, ID3D11DeviceContext, GetPredication) {
    Ctx *x = ctx_of(ARG(0));
    get_slots(&x->ext.pred, 1, 0, 1, ARG(1));
    if (ARG(2)) wr32(ARG(2), x->ext.pred_value);
}
// Indirect draws read their arguments from the buffer's CPU copy (what the game last wrote; GPU-written arguments
// need stream out or compute, which don't run here).
static void draw_indirect(G ctx, G buf, uint32_t off, int indexed) {
    if (!buf || off + (indexed ? 20 : 16) > rd32(buf + O_DESC)) return;
    uint32_t a[5];
    memcpy(a, buf_shadow(buf) + off, indexed ? 20 : 16);
    if (indexed) draw(ctx, a[0], a[1], a[2], (int32_t)a[3], a[4], 1);
    else draw(ctx, a[0], a[1], a[2], 0, a[3], 0);
}
COM_METHOD(d3d11, ID3D11DeviceContext, DrawIndexedInstancedIndirect) { draw_indirect(ARG(0), ARG(1), U(2), 1); }
COM_METHOD(d3d11, ID3D11DeviceContext, DrawInstancedIndirect) { draw_indirect(ARG(0), ARG(1), U(2), 0); }
COM_METHOD(d3d11, ID3D11DeviceContext, CopyStructureCount) { ONCE("CopyStructureCount: skipped (no append buffers)\n"); }
// UAV clears: a buffer UAV's range is filled (as 32-bit values of the first component); texture UAVs are skipped
// (nothing reads what a UAV would write here).
static void clear_uav(G ctx, G uav, uint32_t v) {
    G res = uav ? rd64(uav + V_RES) : 0;
    if (!res) return;
    if (rd64(res) != BUFFER_VT) { ONCE("ClearUnorderedAccessView* on a texture: skipped\n"); return; }
    uint32_t size = rd32(res + O_DESC), stride = rd32(res + O_DESC + 20), es = stride ? stride : 4;
    uint32_t first = rd32(uav + V_FMT + 8) * es, n = rd32(uav + V_FMT + 12) * es;
    if (first >= size) return;
    if (n > size - first) n = size - first;
    uint32_t *fill = malloc(n + 4), box[6] = {first, 0, 0, first + n, 1, 1};
    for (uint32_t i = 0; i < n / 4 + 1; i++) fill[i] = v;
    update_sub(ctx, res, 0, box, fill, 0);  // in stream order (recorded on a deferred context)
    free(fill);
}
COM_METHOD(d3d11, ID3D11DeviceContext, ClearUnorderedAccessViewUint) { clear_uav(ARG(0), ARG(1), ARG(2) ? rd32(ARG(2)) : 0); }
COM_METHOD(d3d11, ID3D11DeviceContext, ClearUnorderedAccessViewFloat) { clear_uav(ARG(0), ARG(1), ARG(2) ? rd32(ARG(2)) : 0); }
// GenerateMips(this, SRV): Metal's mipmap generation, in stream order (recorded on deferred contexts).
static void gen_mips(G ctx, G srv) {
    G res = srv ? rd64(srv + V_RES) : 0;
    if (!res || !is_tex(res)) return;
    if (deferred(ctx)) { *rec_op(ctx_of(ctx), OP_GENMIPS, 1, 0) = srv; rec_hold(ctx_of(ctx), srv); return; }
    id<MTLTexture> t = tex_of(res);
    if (t.mipmapLevelCount < 2) return;
    if (is_bc(t.pixelFormat) || is_depth(t.pixelFormat) || t.sampleCount > 1 || !(format_support(rd32(res + O_DESC + 16)) & 0x2000)) {
        ONCE("GenerateMips of a texture of format %u: not supported, skipped\n", rd32(res + O_DESC + 16));
        return;
    }
    @autoreleasepool {
        id<MTLBlitCommandEncoder> b = [cbw(ctx, WHY_OTHER) blitCommandEncoder];
        [b generateMipmapsForTexture:t];
        [b endEncoding];
    }
}
COM_METHOD(d3d11, ID3D11DeviceContext, GenerateMips) { gen_mips(ARG(0), ARG(1)); }
// Resource min LOD: kept per resource (private data under a GUID of our own), not applied to sampling.
static const uint8_t MINLOD_GUID[16] = "as64mac-min-lod.";
COM_METHOD(d3d11, ID3D11DeviceContext, SetResourceMinLOD) {  // (this, resource, FLOAT)
    if (!ARG(1)) return;
    float lod = F(2);
    if (lod != 0) ONCE("SetResourceMinLOD %g: kept, not applied\n", lod);
    G g = heap_alloc(20);
    memcpy(P(g), MINLOD_GUID, 16), wrf32(g + 16, lod);
    priv_set(c, ARG(1), g, 4, g + 16, 0);
    heap_free(g);
}
COM_METHOD(d3d11, ID3D11DeviceContext, GetResourceMinLOD) {
    float f = 0;
    if (ARG(1)) {
        G g = heap_alloc(24);
        memcpy(P(g), MINLOD_GUID, 16), wr32(g + 16, 0), wr32(g + 20, 4);
        priv_get(c, ARG(1), g, g + 20, g + 16);
        f = rdf32(g + 16);
        heap_free(g);
    }
    ret_f32(c, f);
}

// ---- IDXGISwapChain: the remaining methods ----
uint64_t dxgi_factory(void);  // dxgi.c: the factory of the device's adapter, referenced
COM_METHOD(d3d11, IDXGISwapChain, GetParent) {  // (this, riid, void **): the factory (it answers QueryInterface itself)
    if (!ARG(2)) return ret_i32(c, E_POINTER);
    wr64(ARG(2), dxgi_factory());
    ret_i32(c, S_OK);
}
// DXGI_FRAME_STATISTICS { PresentCount, PresentRefreshCount, SyncRefreshCount, LARGE_INTEGER SyncQPCTime, SyncGPUTime }
// (32 bytes): counts of Presents; times 0. shortcut: no vblank timing.
COM_METHOD(d3d11, IDXGISwapChain, GetFrameStatistics) {
    if (!ARG(1)) return ret_i32(c, E_INVALIDARG);
    memset(P(ARG(1)), 0, 32);
    wr32(ARG(1), PRESENTS), wr32(ARG(1) + 4, PRESENTS), wr32(ARG(1) + 8, PRESENTS);
    ret_i32(c, S_OK);
}
// ID3D11DeviceContext1 methods AS64 doesn't call (AS64 source: dx11_device.cpp uses only *SetConstantBuffers1). Discard*:
// D3D leaves the contents undefined afterwards, so keeping them is a valid discard. The other two stop with their name,
// like a missing import, until a caller turns up.
COM_METHOD(d3d11, ID3D11DeviceContext, DiscardResource) {}
COM_METHOD(d3d11, ID3D11DeviceContext, DiscardView) {}
COM_METHOD(d3d11, ID3D11DeviceContext, DiscardView1) {}
COM_METHOD(d3d11, ID3D11DeviceContext, ClearView) { fprintf(stderr, "unimplemented import d3d11.dll!ID3D11DeviceContext1::ClearView\n"); exit(9); }
COM_METHOD(d3d11, ID3D11DeviceContext, SwapDeviceContextState) { fprintf(stderr, "unimplemented import d3d11.dll!ID3D11DeviceContext1::SwapDeviceContextState\n"); exit(9); }
COM_METHOD(d3d11, IDXGISwapChain, GetLastPresentCount) { if (ARG(1)) wr32(ARG(1), PRESENTS); ret_i32(c, ARG(1) ? S_OK : E_INVALIDARG); }
#undef ONCE

// ---- command lists: { vt, ref, device, Rec * (host pointer, 8 bytes) } -------------------------------------------
static void exec_list(G ctx, G list, uint32_t restore);
static void gen_mips(G ctx, G srv);
static void replay(G ctx, const Rec *r) {  // see "deferred contexts"; 64-bit words (rec_op)
    Ctx *x = ctx_of(ctx);
#define W32(k) ((uint32_t)w[k])
    for (const uint64_t *w = r ? r->w : NULL, *e = r ? r->w + r->n : NULL; w < e;) {
        switch (*w++) {
        case OP_STATE: for (uint64_t n = *w++; n--; w += 2) ((uint64_t *)x)[w[0]] = w[1]; break;
        case OP_DRAW: draw(ctx, W32(0), W32(1), W32(2), (int32_t)W32(3), W32(4), (int)w[5]); w += 6; break;
        case OP_CLEAR_RTV: clear_rtv(ctx, w[0], (const float *)(w + 1)); w += 3; break;
        case OP_CLEAR_DSV: clear_dsv(ctx, w[0], W32(1), W32(2), W32(3)); w += 4; break;
        case OP_UPDATE: update_sub(ctx, w[0], W32(1), w[2] ? (const uint32_t *)(w + 3) : NULL, w + 8, W32(6)); w += 8 + (w[7] + 7) / 8; break;
        case OP_BUFWRITE:
            if (buf_alias(w[0])) buf_shadow(w[0]), alias_rename(w[0]), memcpy(buf_shadow(w[0]), w + 2, w[1]);
            else memcpy(buf_shadow(w[0]), w + 2, w[1]), buf_upload(ctx, w[0]);
            w += 2 + (w[1] + 7) / 8;
            break;
        case OP_COPY: copy_region(ctx, w[0], W32(1), W32(2), W32(3), w[4], W32(5), w[6] ? (const uint32_t *)(w + 7) : NULL); w += 10; break;
        case OP_COPYRES: copy_resource(ctx, w[0], w[1]); w += 2; break;
        case OP_RESOLVE: resolve(ctx, w[0], W32(1), w[2], W32(3), W32(4)); w += 5; break;
        case OP_BEGIN: begin_query(ctx, *w++); break;
        case OP_END: end_query(ctx, *w++); break;
        case OP_EXEC: exec_list(ctx, w[0], W32(1)); w += 2; break;
        case OP_GENMIPS: gen_mips(ctx, *w++); break;
        default: fprintf(stderr, "[d3d11] command list: bad op %llu\n", (unsigned long long)w[-1]); exit(9);
        }
    }
#undef W32
}
COM_METHOD(d3d11, ID3D11DeviceContext, FinishCommandList) {  // (this, restore deferred state, ID3D11CommandList **)
    if (!ARG(2)) return ret_i32(c, E_POINTER);
    Ctx *x = ctx_of(ARG(0));
    Rec *r = x->rec;
    x->rec = NULL;
    rec_unmaps(r);
    if (x->base) reset_state(x->base);  // the next list replays from the default state too
    G l = com_new(COMMANDLIST_VT, CL_REC + sizeof r);
    wr64(l + O_DEV, rd64(ARG(0) + O_DEV));
    memcpy(P(l + CL_REC), &r, sizeof r);
    if (!U(1)) reset_state(x);
    wr64(ARG(2), l);
    ret_i32(c, S_OK);
}
// (this, list, restore state): D3D clears the state before the list and, after it, restores it or clears it. On a
// deferred context the list is recorded (OP_EXEC) and runs where the outer list is executed.
static void exec_list(G ctx, G list, uint32_t restore) {
    Ctx *x = ctx_of(ctx), saved;
    if (deferred(ctx)) {
        uint64_t *p = rec_op(x, OP_EXEC, 2, 0);
        p[0] = list, p[1] = restore;
        rec_hold(x, list);
        if (!restore) reset_state(x);
        if (!restore && x->base) reset_state(x->base);  // the replay clears it too
        return;
    }
    Rec *r;
    memcpy(&r, P(list + CL_REC), sizeof r);
    if (restore) memcpy((char *)&saved + CTX_STATE, (char *)x + CTX_STATE, sizeof *x - CTX_STATE);
    reset_state(x);
    replay(ctx, r);
    if (restore) memcpy((char *)x + CTX_STATE, (char *)&saved + CTX_STATE, sizeof *x - CTX_STATE);
    else reset_state(x);
}
COM_METHOD(d3d11, ID3D11DeviceContext, ExecuteCommandList) { if (ARG(1)) exec_list(ARG(0), ARG(1), U(2)); }

// ---- COM self-test (AS64MAC_COM_SELFTEST=1): at device creation, checks that every vtable method has a host body and
// exercises the methods added for completeness (private data, getters, 1D/3D textures, format support); prints
// "[d3d11] COM self-test: N failure(s)" and exits 0 (build/suite/t_com.sh).
const char *const *dxgi_methods(int i, const char **iface, int *n);
static int ST_FAIL;
static void st_check(const char *what, int ok) { if (!ok) ST_FAIL++, fprintf(stderr, "[d3d11] self-test FAIL: %s\n", what); }
// CALLM: a method body called directly, its arguments in rcx/rdx/r8/r9 and a scratch stack (args) for the rest.
static void callm(CPU *c, void (*fn)(CPU *, uint64_t), G stack, int n, const uint64_t *a) {
    uint64_t *reg[4] = {&c->rcx, &c->rdx, &c->r8, &c->r9};
    for (int i = 0; i < n; i++) if (i < 4) *reg[i] = a[i]; else wr64(stack + 8 + 8 * (uint64_t)i, a[i]);
    fn(c, stack);
}
#define CALLM(fn, ...) do { const uint64_t a_[] = {__VA_ARGS__}; callm(c, fn, args, N(a_), a_); } while (0)
static void com_selftest(CPU *c, G dev, G ctx) {
    static const struct { const char *iface; const char *const *m; int n; } VT[] = {
        {"ID3D11Device", DEVICE_M, N(DEVICE_M)}, {"ID3D11DeviceContext", CONTEXT_M, N(CONTEXT_M)},
        {"IDXGISwapChain", SWAPCHAIN_M, N(SWAPCHAIN_M)}, {"ID3D11Texture1D", RESOURCE_M, N(RESOURCE_M)},
        {"ID3D11Texture2D", RESOURCE_M, N(RESOURCE_M)}, {"ID3D11Texture3D", RESOURCE_M, N(RESOURCE_M)},
        {"ID3D11Buffer", RESOURCE_M, N(RESOURCE_M)}, {"ID3D11RenderTargetView", VIEW_M, N(VIEW_M)},
        {"ID3D11ShaderResourceView", VIEW_M, N(VIEW_M)}, {"ID3D11DepthStencilView", VIEW_M, N(VIEW_M)},
        {"ID3D11UnorderedAccessView", VIEW_M, N(VIEW_M)}, {"ID3D11CommandList", COMMANDLIST_M, N(COMMANDLIST_M)},
        {"ID3D11BlendState", STATE_M, N(STATE_M)}, {"ID3D11DepthStencilState", STATE_M, N(STATE_M)},
        {"ID3D11RasterizerState", STATE_M, N(STATE_M)}, {"ID3D11SamplerState", STATE_M, N(STATE_M)},
        {"ID3D11VertexShader", SHADER_M, N(SHADER_M)}, {"ID3D11PixelShader", SHADER_M, N(SHADER_M)},
        {"ID3D11GeometryShader", SHADER_M, N(SHADER_M)}, {"ID3D11HullShader", SHADER_M, N(SHADER_M)},
        {"ID3D11DomainShader", SHADER_M, N(SHADER_M)}, {"ID3D11ComputeShader", SHADER_M, N(SHADER_M)},
        {"ID3D11InputLayout", SHADER_M, N(SHADER_M)}, {"ID3D11Query", QUERY_M, N(QUERY_M)},
        {"ID3D11Predicate", PREDICATE_M, N(PREDICATE_M)}, {"ID3D11ClassLinkage", LINKAGE_M, N(LINKAGE_M)}};
    char name[128];
    int total = 0;
    for (int v = 0; v < N(VT) + 3; v++) {
        const char *iface = v < N(VT) ? VT[v].iface : NULL, *dll = v < N(VT) ? "d3d11.dll" : "dxgi.dll";
        int n = v < N(VT) ? VT[v].n : 0;
        const char *const *m = v < N(VT) ? VT[v].m : dxgi_methods(v - N(VT), &iface, &n);
        for (int i = 3; i < n; i++, total++) {
            snprintf(name, sizeof name, "%s::%s", iface, m[i]);
            if (!rt_has_import(dll, name)) st_check(name, 0);
        }
    }
    G args = heap_calloc(1, 4096), g = args + 256, buf = args + 512, out = args + 1024;
    memcpy(P(g), "0123456789abcdef", 16);
    // private data: set, size query, too small, read, replace, remove
    CALLM(host_d3d11_ID3D11Device_GetFeatureLevel, dev);  // (warm-up: a plain method)
    wr32(buf, 0x11223344), wr32(buf + 4, 0x55667788);
    st_check("SetPrivateData", priv_set(c, dev, g, 8, buf, 0) == S_OK);
    wr32(out, 0); st_check("GetPrivateData size", priv_get(c, dev, g, out, 0) == S_OK && rd32(out) == 8);
    wr32(out, 4); st_check("GetPrivateData MORE_DATA", priv_get(c, dev, g, out, out + 8) == DXGI_ERROR_MORE_DATA && rd32(out) == 8);
    wr32(out, 8); st_check("GetPrivateData data", priv_get(c, dev, g, out, out + 8) == S_OK && rd32(out + 12) == 0x55667788);
    st_check("SetPrivateData remove", priv_set(c, dev, g, 0, 0, 0) == S_OK);
    wr32(out, 8); st_check("GetPrivateData NOT_FOUND", priv_get(c, dev, g, out, out + 8) == DXGI_ERROR_NOT_FOUND && rd32(out) == 0);
    // a texture: private interface (AddRef'd by the store), RT getters with references, viewports
    G td = args + 1536;
    memset(P(td), 0, TEX2D_DESC_SIZE);
    wr32(td, 64), wr32(td + 4, 64), wr32(td + 8, 1), wr32(td + 12, 1), wr32(td + 16, 28), wr32(td + 20, 1), wr32(td + 32, BIND_RT | 8);
    G tex = new_texture2d(dev, td, 0), rtv = new_view(VK_RTV, dev, tex, 0);
    uint32_t r0 = rd32(rtv + COM_REF);
    st_check("SetPrivateDataInterface", priv_set(c, tex, g, 0, 0, rtv) == S_OK && rd32(rtv + COM_REF) == r0 + 1);
    wr32(out, 8); st_check("GetPrivateData interface", priv_get(c, tex, g, out, out + 8) == S_OK && rd64(out + 8) == rtv && rd32(rtv + COM_REF) == r0 + 2);
    release_obj(rtv);
    priv_set(c, tex, g, 0, 0, 0);
    st_check("private interface released", rd32(rtv + COM_REF) == r0);
    wr64(buf, rtv);
    CALLM(host_d3d11_ID3D11DeviceContext_OMSetRenderTargets, ctx, 1, buf, 0);
    wr64(out, 0), wr64(out + 8, 1);
    CALLM(host_d3d11_ID3D11DeviceContext_OMGetRenderTargets, ctx, 1, out, out + 8);
    st_check("OMGetRenderTargets", rd64(out) == rtv && rd64(out + 8) == 0 && rd32(rtv + COM_REF) == r0 + 1);
    release_obj(rtv);
    float vp[6] = {1, 2, 3, 4, 0, 1};
    memcpy(P(buf), vp, 24);
    CALLM(host_d3d11_ID3D11DeviceContext_RSSetViewports, ctx, 1, buf);
    wr32(out, 0);
    CALLM(host_d3d11_ID3D11DeviceContext_RSGetViewports, ctx, out, 0);
    st_check("RSGetViewports count", rd32(out) == 1);
    CALLM(host_d3d11_ID3D11DeviceContext_RSGetViewports, ctx, out, out + 8);
    st_check("RSGetViewports", !memcmp(P(out + 8), vp, 24));
    CALLM(host_d3d11_ID3D11DeviceContext_GSSetShader, ctx, rtv, 0, 0);  // any object: the stage only keeps it
    wr32(out + 8, 1);
    CALLM(host_d3d11_ID3D11DeviceContext_GSGetShader, ctx, out, 0, out + 8);
    st_check("GSGetShader", rd64(out) == rtv && rd32(out + 8) == 0);
    release_obj(rtv);
    CALLM(host_d3d11_ID3D11DeviceContext_ClearState, ctx);
    // 3D texture desc round trip, format support
    G d3 = args + 1600;
    memset(P(d3), 0, 36);
    wr32(d3, 16), wr32(d3 + 4, 8), wr32(d3 + 8, 4), wr32(d3 + 12, 1), wr32(d3 + 16, 28), wr32(d3 + 24, 8);
    CALLM(host_d3d11_ID3D11Device_CreateTexture3D, dev, d3, 0, out);
    G t3 = rd64(out);
    st_check("CreateTexture3D", (uint32_t)c->rax == S_OK && t3 && tex_of(t3).depth == 4 && tex_of(t3).textureType == MTLTextureType3D);
    if (t3) { CALLM(host_d3d11_ID3D11Texture3D_GetDesc, t3, out + 8); st_check("Texture3D GetDesc", !memcmp(P(out + 8), P(d3), 36)); release_obj(t3); }
    CALLM(host_d3d11_ID3D11Device_CheckFormatSupport, dev, 28, out);
    st_check("CheckFormatSupport RGBA8", (uint32_t)c->rax == S_OK && (rd32(out) & 0x4020) == 0x4020);
    CALLM(host_d3d11_ID3D11Device_CheckFormatSupport, dev, 44, out);
    st_check("CheckFormatSupport D24S8 depth", (uint32_t)c->rax == S_OK && (rd32(out) & 0x10000));
    {  // [perf] memory accounting: a slot's kind and bytes come and go with it
        int64_t c0 = HK_COUNT[HK_BUF], b0 = HK_BYTES[HK_BUF];
        id<MTLBuffer> mb = [MDEV newBufferWithLength:65536 options:MTLResourceStorageModeShared];
        uint32_t i = hput_k(mb, HK_BUF, mb.allocatedSize);
        st_check("host object kinds: a buffer counted", HK_COUNT[HK_BUF] == c0 + 1 && HK_BYTES[HK_BUF] >= b0 + 65536);
        hfree(i);
        st_check("host object kinds: freed, back", HK_COUNT[HK_BUF] == c0 && HK_BYTES[HK_BUF] == b0);
    }
    {  // buffer pool: an idle size class gives its buffers back, a used one keeps them
        int saved = PRESENTS;
        pthread_mutex_lock(&OLDB_LOCK);
        struct Pool *idle = pool_of(123457), *busy = pool_of(123459);
        idle->v = realloc(idle->v, 4 * sizeof *idle->v), busy->v = realloc(busy->v, 4 * sizeof *busy->v), idle->cap = busy->cap = 4;
        idle->v[idle->n++] = [MDEV newBufferWithLength:123457 options:MTLResourceStorageModeShared];
        busy->v[busy->n++] = [MDEV newBufferWithLength:123459 options:MTLResourceStorageModeShared];
        PRESENTS = 128 * 1000, idle->used = (uint32_t)PRESENTS - POOL_IDLE - 1, busy->used = (uint32_t)PRESENTS - 5;
        pthread_mutex_unlock(&OLDB_LOCK);
        uint32_t pn; uint64_t pb; uint32_t pr;
        pool_stats(&pn, &pb, &pr);
        st_check("pool_stats counts pooled buffers", pn >= 2 && pb >= 123457 + 123459);
        release_old_buffers();
        st_check("idle pool emptied, used pool kept", idle->n == 0 && busy->n == 1);
        pthread_mutex_lock(&OLDB_LOCK);
        while (busy->n) [busy->v[--busy->n] release];
        pthread_mutex_unlock(&OLDB_LOCK);
        PRESENTS = saved;
    }
    {  // depth DontCare guess: learns that pass B's depth is dead (the next frame's pass A clears it), drops B's store
       // after DC_STREAK frames, and turns itself off when a read follows a dropped store
        int saved_on = DC_ON;
        uint32_t saved_nctx = NCTX;
        DC_ON = 1, NCTX = 1;
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8 width:64 height:64 mipmapped:NO];
        td.textureType = MTLTextureType2DMultisample, td.sampleCount = 4, td.usage = MTLTextureUsageRenderTarget, td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dt = [[MDEV newTextureWithDescriptor:td] autorelease];
        int dropped_b = 0, dropped_a = 0;
        for (int f = 0; f < DC_STREAK + 3; f++) {
            for (int k = 0; k < 2; k++) {
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.depthAttachment.texture = dt, rp.stencilAttachment.texture = dt;
                rp.depthAttachment.loadAction = rp.stencilAttachment.loadAction = k ? MTLLoadActionLoad : MTLLoadActionClear;
                rp.depthAttachment.storeAction = rp.stencilAttachment.storeAction = MTLStoreActionStore;
                dc_pass(rp, 1);
                if (rp.depthAttachment.storeAction == MTLStoreActionDontCare) k ? dropped_b++ : dropped_a++;
                st_check("depth DontCare: stencil follows depth", rp.depthAttachment.storeAction == rp.stencilAttachment.storeAction);
            }
            dc_new_frame();
        }
        st_check("depth DontCare: pass B dropped once learned, pass A (read by B) never", dropped_b >= 2 && dropped_b <= 4 && !dropped_a);
        dc_touch(dt);  // the last pass B was dropped, and now its depth is read
        st_check("depth DontCare: a read after a dropped store turns it off", DC_ON == 0);
        pthread_mutex_lock(&DC_LOCK);
        struct DcTex *d = dc_of(dt, 0);
        if (d) [d->tex release], *d = DCT[--NDCT], memset(&DCT[NDCT], 0, sizeof DCT[NDCT]);
        pthread_mutex_unlock(&DC_LOCK);
        DC_ON = saved_on, NCTX = saved_nctx;
    }
    release_obj(rtv), release_obj(tex);
    heap_free(args);
    fprintf(stderr, "[d3d11] COM self-test: %d methods checked, %d failure(s)\n", total, ST_FAIL);
    exit(0);
}
#undef CALLM
