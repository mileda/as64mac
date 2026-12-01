// Self-test for runtime/d3dcompiler.c (D3DCompile through build/d3dc_helper): a shader with a define and an include
// answered by a guest ID3DInclude (as AS64's dx11_shaders.cpp passes), the same source twice (same bytes), a broken
// shader (failure HRESULT + error text), and two threads compiling at once (two helpers). Needs build/d3dc_helper
// (tools/build_d3dc.sh) next to the test binary.
//   clang -O1 -w -ffp-contract=off -Iruntime runtime/rt.c runtime/proc.c runtime/hle.c runtime/kernel32*.c \
//       runtime/com.c runtime/d3dcompiler.c runtime/d3dcompiler_test.c -liconv -licucore -framework CoreFoundation -o build/d3dcompiler_test && build/d3dcompiler_test
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hle.h"
#include "host.h"
#include "proc.h"

const FnEntry FN_TABLE[] = {{0, 0}};
const int FN_COUNT = 0;
static int fails;
#define CHECK(name, cond) do { int ok_ = !!(cond); printf("%s %s\n", ok_ ? "ok  " : "FAIL", name); fails += !ok_; } while (0)
#define P64(p) ((uint64_t)(uintptr_t)(p))

// the guest ID3DInclude: {vtable}, vtable {Open, Close} (x64: this in rcx)
static const char COMMON[] = "float4 tint() { return float4(TINT, 1); }\n";
static int OPENS, CLOSES;
HOST_IN(t, "test.dll", open, "Open") {  // (this, type, name, parent, &data, &bytes)
    if (strcmp(ARG_STR(2), "common.hlsl")) return ret_i32(c, 1);  // S_FALSE, as AS64's handler on a miss
    char *d = malloc(sizeof COMMON);
    memcpy(d, COMMON, sizeof COMMON);
    wr64(ARG(4), P64(d)), wr32(ARG(5), sizeof COMMON - 1), __atomic_add_fetch(&OPENS, 1, __ATOMIC_SEQ_CST);
    ret_i32(c, 0);
}
HOST_IN(t, "test.dll", close, "Close") { free(ARG_PTR(1)), __atomic_add_fetch(&CLOSES, 1, __ATOMIC_SEQ_CST); ret_i32(c, 0); }

static const char SRC[] = "#include \"common.hlsl\"\nfloat4 main(float4 p : SV_Position) : SV_Target { return tint() * p; }\n";
static uint64_t VT[2], INC[1];
// D3DCompile -> hr; *code/*err as blob pointers
static uint32_t compile(CPU *c, const char *src, uint64_t *code, uint64_t *err) {
    static const char *const defs[] = {"TINT", "0.5, 0.25, 1", NULL, NULL};
    uint64_t a[11] = {P64(src), strlen(src), P64("test.hlsl"), P64(defs), P64(INC), P64("main"), P64("ps_4_0"), 0, 0, P64(code), P64(err)};
    *code = *err = 0;
    return (uint32_t)call_guest(c, rt_thunk("d3dcompiler_47.dll", "D3DCompile"), 11, a);
}
static uint64_t vcall(CPU *c, uint64_t o, int slot) { uint64_t a[1] = {o}; return call_guest(c, rd64(rd64(o) + 8 * (uint64_t)slot), 1, a); }

static uint8_t SHARED[2][65536];
static uint64_t SHARED_N[2];
static uint32_t SHARED_HR[2];
static void *worker(void *arg) {
    int k = (int)(intptr_t)arg;
    CPU c = {0};
    rt_thread_init(&c);
    uint64_t code, err;
    SHARED_HR[k] = compile(&c, SRC, &code, &err);
    if (code) SHARED_N[k] = vcall(&c, code, 4), memcpy(SHARED[k], (void *)(uintptr_t)vcall(&c, code, 3), SHARED_N[k]), vcall(&c, code, 2);
    return NULL;
}

int main(void) {
    rt_init();
    static CPU C;
    rt_thread_init(&C);
    VT[0] = rt_thunk("test.dll", "Open"), VT[1] = rt_thunk("test.dll", "Close"), INC[0] = P64(VT);
    uint64_t code, err, code2, err2;
    uint32_t hr = compile(&C, SRC, &code, &err);
    if (err) printf("     errors: %s\n", (const char *)(uintptr_t)vcall(&C, err, 3));
    CHECK("D3DCompile with a define and an include: S_OK", hr == 0 && code);
    CHECK("  the include opened and closed once", OPENS == 1 && CLOSES == 1);
    uint64_t p = code ? vcall(&C, code, 3) : 0, n = code ? vcall(&C, code, 4) : 0;
    CHECK("  a DXBC container of the blob's size", p && n > 32 && !memcmp((void *)(uintptr_t)p, "DXBC", 4) && rd32(p + 24) == n);
    printf("     %llu bytes\n", (unsigned long long)n);
    hr = compile(&C, SRC, &code2, &err2);
    CHECK("  again: the same bytes", hr == 0 && code2 && vcall(&C, code2, 4) == n && !memcmp((void *)(uintptr_t)vcall(&C, code2, 3), (void *)(uintptr_t)p, n));
    CHECK("  ID3DBlob::Release -> 0", code2 && vcall(&C, code2, 2) == 0);
    hr = compile(&C, "float4 main() : SV_Target { return undefined_thing; }", &code2, &err2);
    const char *text = err2 ? (const char *)(uintptr_t)vcall(&C, err2, 3) : "";
    printf("     %s\n", text);
    CHECK("broken shader: a failure HRESULT, no code, error text", (int32_t)hr < 0 && !code2 && strstr(text, "undefined_thing"));
    pthread_t t[2];
    for (int k = 0; k < 2; k++) pthread_create(&t[k], NULL, worker, (void *)(intptr_t)k);
    for (int k = 0; k < 2; k++) pthread_join(t[k], NULL);
    CHECK("two threads at once: both S_OK, the same bytes as before", !SHARED_HR[0] && !SHARED_HR[1] && SHARED_N[0] == n && SHARED_N[1] == n &&
          !memcmp(SHARED[0], (void *)(uintptr_t)p, n) && !memcmp(SHARED[1], (void *)(uintptr_t)p, n));
    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails != 0;
}
