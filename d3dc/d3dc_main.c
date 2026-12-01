// The D3DCompile helper (TODO 17, decision K4 (b)): a separate process running mow4mac's recompiled 32-bit
// d3dcompiler_47.dll (the vanilla game's Microsoft DLL, statically translated in ~/mow4mac; d3dc/gen is a copy of that
// translation, d3dc/runtime32 of mow4mac's 32-bit runtime, both from 2026-11-23 19:22). as64mac (64-bit) can't call
// 32-bit guest code, so it starts helpers and talks to them over pipes (d3dc/d3dc_proto.h).
//   d3dc_helper <d3dcompiler_47.dll>                 serve D3DCompile requests on fd 3/4
//   d3dc_helper <d3dcompiler_47.dll> --selftest <list>   mow4mac's selftest (recompile shipped shaders, compare)
// Built by tools/build_d3dc.sh -> build/d3dc_helper.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "d3dc_proto.h"
#include "heap.h"
#include "hle.h"
#include "host.h"
#include "msvcr120.h"
#include "proc.h"
#include "rt.h"

enum { BASE = 0x17000000, ENTRY = 0x1730e737, IN = 3, OUT = 4 };
void d3dc_selftest(CPU *c, uint32_t base, const char *list);  // runtime32/d3dcompiler.c

// ID3DInclude::Open(this, type, name, parent data, &data, &bytes) / Close(this, data): asked of as64mac, which asks the
// game's own handler (its virtual file system)
HOST_STDCALL(d3dchelper, Open, 24) {
    uint32_t hr;
    char *data;
    uint32_t n;
    const char *name = ARG(2) ? ARG_STR(2) : "";
    if (!d3dc_put32(OUT, D3DC_INCLUDE) || !d3dc_put32(OUT, ARG(1)) || !d3dc_put_blob(OUT, name, (uint32_t)strlen(name), ARG(2) != 0) ||
        !d3dc_get32(IN, &hr) || !d3dc_get_blob(IN, &data, &n))
        exit(3);  // the parent is gone
    if (!data) return ret_i32(c, hr ? hr : 0x80004005u);
    uint32_t g = heap_alloc(n + 1);
    memcpy(P(g), data, n), wr8(g + n, 0), free(data);
    wr32(ARG(4), g), wr32(ARG(5), n);
    ret_i32(c, hr);
}
HOST_STDCALL(d3dchelper, Close, 8) { heap_free(ARG(1)); ret_i32(c, 0); }

// The copied runtime's links to the game's window and OpenGL layers, which the helper doesn't have: no windows (Sleep's
// main-thread jobs, a thread slot's message queue), no OpenGL (GetProcAddress on opengl32.dll: NULL, as for a missing
// function).
void user32_main_jobs(void) {}
void user32_thread_reset(int slot) { (void)slot; }
uint32_t gl_proc_address(const char *name) { (void)name; return 0; }

static uint32_t blob_call(CPU *c, uint32_t blob, int slot) {  // ID3DBlob: 2 Release, 3 GetBufferPointer, 4 GetBufferSize
    uint32_t a[1] = {blob};
    return call_guest(c, rd32(rd32(blob) + 4 * (uint32_t)slot), 1, a);
}
static int send_blob(CPU *c, uint32_t blob) {
    if (!blob) return d3dc_put_blob(OUT, NULL, 0, 0);
    uint32_t p = blob_call(c, blob, 3), n = blob_call(c, blob, 4);
    int ok = d3dc_put_blob(OUT, P(p), n, 1);
    blob_call(c, blob, 2);
    return ok;
}
static uint32_t gstr(const char *s) { return s ? guest_strdup(s) : 0; }

int main(int argc, char **argv) {
    if (argc < 2) return fprintf(stderr, "usage: d3dc_helper <d3dcompiler_47.dll> [--selftest <list>]\n"), 2;
    int serve = argc == 2;
    if (serve) dup2(2, 1);  // the runtime's own prints must not reach the pipes
    rt_init();
    if (rt_map_pe(argv[1], BASE) != ENTRY) return fprintf(stderr, "d3dc_helper: %s: not the expected d3dcompiler_47.dll build\n", argv[1]), 2;
    rt_register_module("d3dcompiler_47.dll", BASE);
    rt_process_init(BASE);
    CPU c = {.fpu_cw = 0x27f};  // Windows default: 53-bit precision, round-to-nearest, all masked
    rt_thread_init(&c);
    rt_bind_imports(BASE);
    crt_init(argc, argv);
    uint32_t dllmain[] = {BASE, 1 /* DLL_PROCESS_ATTACH */, 1};
    if (!call_guest(&c, ENTRY, 3, dllmain)) return fprintf(stderr, "d3dc_helper: DllMain failed\n"), 2;
    if (!serve) {
        if (argc == 4 && !strcmp(argv[2], "--selftest")) d3dc_selftest(&c, BASE, argv[3]);  // exits
        return 2;
    }
    uint32_t compile = rt_export(BASE, "D3DCompile");
    uint32_t inc = heap_alloc(8), vt = heap_alloc(8);
    wr32(vt, rt_thunk("d3dchelper.dll", "Open")), wr32(vt + 4, rt_thunk("d3dchelper.dll", "Close")), wr32(inc, vt);
    if (!compile || !d3dc_put32(OUT, D3DC_READY)) return 2;
    for (;;) {
        uint32_t magic, srcn, ndef, f1, f2, has_inc;
        char *src, *name, *entry, *target;
        if (!d3dc_get32(IN, &magic)) return 0;  // the parent closed the pipe: done
        if (magic != D3DC_COMPILE || !d3dc_get_blob(IN, &src, &srcn) || !d3dc_get_blob(IN, &name, NULL) ||
            !d3dc_get_blob(IN, &entry, NULL) || !d3dc_get_blob(IN, &target, NULL) || !d3dc_get32(IN, &ndef) || ndef > 4096)
            return fprintf(stderr, "d3dc_helper: bad request\n"), 3;
        uint32_t macros = 0;
        if (ndef) {
            macros = heap_calloc(ndef + 1, 8);
            for (uint32_t i = 0; i < ndef; i++) {
                char *mn, *md;
                if (!d3dc_get_blob(IN, &mn, NULL) || !d3dc_get_blob(IN, &md, NULL)) return 3;
                wr32(macros + 8 * i, gstr(mn)), wr32(macros + 8 * i + 4, gstr(md));
                free(mn), free(md);
            }
        }
        if (!d3dc_get32(IN, &f1) || !d3dc_get32(IN, &f2) || !d3dc_get32(IN, &has_inc)) return 3;
        uint32_t gsrc = src ? heap_alloc(srcn + 1) : 0, out = heap_calloc(1, 8);
        if (src) memcpy(P(gsrc), src, srcn), wr8(gsrc + srcn, 0);
        uint32_t gname = gstr(name), gentry = gstr(entry), gtarget = gstr(target);
        uint32_t args[11] = {gsrc, srcn, gname, macros, has_inc ? inc : 0, gentry, gtarget, f1, f2, out, out + 4};
        uint32_t hr = call_guest(&c, compile, 11, args);
        if (!d3dc_put32(OUT, D3DC_DONE) || !d3dc_put32(OUT, hr) || !send_blob(&c, rd32(out)) || !send_blob(&c, rd32(out + 4))) return 3;
        for (uint32_t i = 0; macros && i < ndef; i++) heap_free(rd32(macros + 8 * i)), heap_free(rd32(macros + 8 * i + 4));
        heap_free(macros), heap_free(gsrc), heap_free(out), heap_free(gname), heap_free(gentry), heap_free(gtarget);
        free(src), free(name), free(entry), free(target);
    }
}
