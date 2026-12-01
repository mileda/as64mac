// Host implementations of imported functions (x64, adapted from ~/mow4mac/runtime/host.h), declared by dll!name:
//
//   HOST(kernel32, Sleep) { usleep(ARG(0) * 1000); }
//   HOST(ucrtbase, fabs) { ret_f64(c, fabs(ARG_F64(0))); }
//   HOST_NAMED(msvcp140, op_delete, "??3@YAXPEAX@Z") { ... }   // names that aren't C identifiers
//
// Each declaration registers itself with rt_register_import at startup (a constructor), so linking the file is enough.
// The dll token gets ".dll" appended and is matched case-insensitively. The body runs with `CPU *c` and `uint64_t sp`,
// rsp at entry ([sp] is the return address). Windows x64 has one convention (no stdcall/cdecl): the wrapper pops the
// return address after the body, so the body may call back into guest code (call_guest) freely. Registers the body
// doesn't set keep their values; rax/rcx/rdx/r8-r11, xmm0-5 are volatile anyway.
//
// Arguments: slot n is the n-th argument, each 8 bytes, whatever its type. Slots 0-3 are in registers: integers and
// pointers in rcx/rdx/r8/r9, float/double in xmm0-3 (the slot decides the register, not the count of each kind:
// f(int, double) has its double in xmm1). Slot 4 on is on the stack at [sp + 8 + 8n] (after the 32-byte shadow
// space). A struct that isn't 1/2/4/8 bytes is passed as a pointer to a copy; __m128 likewise.
// Varargs: the caller puts a float argument in both the integer register and the xmm one (as a double), so a variadic
// body reads every argument as ARG(n) (a double's bits for %f). VA_ADDR(n): guest address of the n-th argument with
// the register slots spilled to the shadow space, i.e. a guest va_list starting at argument n (for v*printf-like
// bodies that hand the arguments on).
#pragma once
#include "rt.h"

#define HOST_NAMED(dll, id, name) HOST_IN(dll, #dll ".dll", id, name)
// HOST_IN: a dll name that isn't a C identifier ("api-ms-win-crt-math-l1-1-0.dll"); tag is any identifier for it.
#define HOST_IN(dll, dllname, id, name)                                                                               \
    static void host_##dll##_##id(CPU *c, uint64_t sp);                                                               \
    static void hostcall_##dll##_##id(CPU *c) {                                                                       \
        uint64_t sp = c->rsp;                                                                                         \
        host_##dll##_##id(c, sp);                                                                                     \
        c->rsp = sp + 8;                                                                                              \
    }                                                                                                                 \
    __attribute__((constructor)) static void hostreg_##dll##_##id(void) {                                             \
        rt_register_import(dllname, name, hostcall_##dll##_##id);                                                     \
    }                                                                                                                 \
    static void host_##dll##_##id(__attribute__((unused)) CPU *c, __attribute__((unused)) uint64_t sp)
#define HOST(dll, name) HOST_NAMED(dll, name, #name)

static inline uint64_t host_arg(const CPU *c, uint64_t sp, int n) {
    switch (n) {
    case 0: return c->rcx;
    case 1: return c->rdx;
    case 2: return c->r8;
    case 3: return c->r9;
    default: return rd64(sp + 8 + 8 * (uint64_t)n);
    }
}
static inline Xmm host_arg_xmm(const CPU *c, uint64_t sp, int n) {
    Xmm x = {{0}};
    if (n < 4) return c->xmm[n];
    x.u64[0] = rd64(sp + 8 + 8 * (uint64_t)n);
    return x;
}
static inline uint64_t host_va(CPU *c, uint64_t sp, int n) {
    wr64(sp + 8, c->rcx), wr64(sp + 16, c->rdx), wr64(sp + 24, c->r8), wr64(sp + 32, c->r9);
    return sp + 8 + 8 * (uint64_t)n;
}

#define ARG(n) host_arg(c, sp, (n))                    // integer / pointer (or a vararg's raw bits)
#define ARG_F64(n) (host_arg_xmm(c, sp, (n)).f64[0])
#define ARG_F32(n) (host_arg_xmm(c, sp, (n)).f32[0])
#define ARG_PTR(n) ((void *)(uintptr_t)ARG(n))         // identity mapping: a guest pointer is a host pointer
#define ARG_STR(n) ((const char *)ARG_PTR(n))
#define ARG_WSTR(n) ((const uint16_t *)ARG_PTR(n))     // Windows wchar_t is 16 bits
#define VA_ADDR(n) host_va(c, sp, (n))

// Return values: integers and pointers in rax, float/double in xmm0. A struct that isn't 1/2/4/8 bytes is returned
// through a hidden pointer the caller passes as argument 0 (the real arguments shift by one); return that pointer.
static inline void ret_i64(CPU *c, uint64_t v) { c->rax = v; }
static inline void ret_i32(CPU *c, uint32_t v) { c->rax = v; }  // upper half zero, as a 32-bit mov leaves it
static inline void ret_f64(CPU *c, double v) { c->xmm[0] = (Xmm){.f64 = {v, 0}}; }
static inline void ret_f32(CPU *c, float v) { c->xmm[0] = (Xmm){.f32 = {v, 0, 0, 0}}; }

// Call guest function `fn` from a host body with `n` 8-byte arguments: args[0..3] go to rcx/rdx/r8/r9 and to the low
// 64 bits of xmm0-3 (so an argument's bits serve an integer, double or float parameter alike, and varargs too), the
// rest on the stack after 32 bytes of shadow space; rsp is 16-aligned at the call and the return address is a dummy.
// rsp, the nonvolatile registers (rbx, rbp, rsi, rdi, r12-r15, xmm6-15) and the caller's argument registers (rcx, rdx,
// r8, r9, xmm1-3) are restored afterwards. Returns rax; a
// float result is in c->xmm[0].
#define GUEST_RET 0x0badc0de0badc0deull
// The exception dispatcher walks guest frames through host code with these (runtime/seh.c): the call's return
// address slot (holding GUEST_RET), and where the guest stack goes on above it: the guest's call of the host body
// (resume_sp: rsp at the body's entry; at a thread's start no guest code is there and the walk stops) or a context
// (ctx: RtlUnwindEx's consolidation call).
typedef struct HostEntry {
    struct HostEntry *prev;
    uint64_t slot, resume_sp;
    const void *ctx;
    jmp_buf *boundary;  // call_guest_boundary: where seh.c's dispatch swallows an exception
    void (*cleanup)(void *);  // call_guest_cleanup: run (once) when an unwind passes this host frame
    void *arg;
} HostEntry;
static inline uint64_t call_guest_hb(CPU *c, uint64_t fn, int n, const uint64_t *args, const void *ctx, jmp_buf *boundary,
                                     void (*cleanup)(void *), void *arg) {
    uint64_t sp = c->rsp, rbx = c->rbx, rbp = c->rbp, rsi = c->rsi, rdi = c->rdi;
    uint64_t r12 = c->r12, r13 = c->r13, r14 = c->r14, r15 = c->r15;
    uint64_t rcx = c->rcx, rdx = c->rdx, r8 = c->r8, r9 = c->r9;  // the calling body's ARG(0-3), read after the call too
    Xmm keep[10], xa[3];
    memcpy(keep, &c->xmm[6], sizeof keep);
    memcpy(xa, &c->xmm[1], sizeof xa);
    uint64_t frame = (8 * (uint64_t)(n > 4 ? n : 4) + 15) & ~0xfull, top = ((sp - 0x80) & ~0xfull) - frame;  // below the red zone
    for (int i = 4; i < n; i++) wr64(top + 8 * (uint64_t)i, args[i]);
    uint64_t *reg[4] = {&c->rcx, &c->rdx, &c->r8, &c->r9};
    for (int i = 0; i < n && i < 4; i++) *reg[i] = args[i], c->xmm[i] = (Xmm){.u64 = {args[i], 0}};
    c->rsp = top - 8;
    wr64(c->rsp, GUEST_RET);
    HostEntry e = {(HostEntry *)c->host_top, c->rsp, sp, ctx, boundary, cleanup, arg};
    c->host_top = &e;
    guest_call(c, fn);
    c->host_top = e.prev;
    c->rsp = sp, c->rbx = rbx, c->rbp = rbp, c->rsi = rsi, c->rdi = rdi;
    c->r12 = r12, c->r13 = r13, c->r14 = r14, c->r15 = r15;
    memcpy(&c->xmm[6], keep, sizeof keep);
    c->rcx = rcx, c->rdx = rdx, c->r8 = r8, c->r9 = r9;
    memcpy(&c->xmm[1], xa, sizeof xa);  // xmm0 keeps a float result: ARG_F*(0) is not valid after a call_guest
    return c->rax;
}
static inline uint64_t call_guest_ex(CPU *c, uint64_t fn, int n, const uint64_t *args, const void *ctx) {
    return call_guest_hb(c, fn, n, args, ctx, NULL, NULL, NULL);
}
static inline uint64_t call_guest(CPU *c, uint64_t fn, int n, const uint64_t *args) { return call_guest_ex(c, fn, n, args, NULL); }
// A guest call at a Windows kernel callback boundary (a message another thread sent, run inside GetMessage): an
// exception the guest code doesn't handle stops here, as Windows x64's callback filter swallows it (seh.c dispatch
// runs the frames' termination handlers, then longjmps back); the call returns 0, the CPU as before it (teftiş 3 k13).
__attribute__((unused)) static uint64_t call_guest_boundary(CPU *c, uint64_t fn, int n, const uint64_t *args) {
    CPU save;
    memcpy(&save, c, sizeof save);
    jmp_buf jb;
    if (_setjmp(jb)) {
        memcpy(c, &save, sizeof save);
        c->rax = 0;
        return 0;
    }
    return call_guest_hb(c, fn, n, args, NULL, &jb, NULL, NULL);
}
// A guest call whose host caller holds state the guest code may leave by an exception (teftiş 3 k13: a helper process
// mid-protocol, heap buffers): an unwind passing this host frame calls cleanup(arg) first, as Windows' unwind runs a
// native frame's destructors; the host body never resumes after that. A normal return doesn't call it.
static inline uint64_t call_guest_cleanup(CPU *c, uint64_t fn, int n, const uint64_t *args, void (*cleanup)(void *), void *arg) {
    return call_guest_hb(c, fn, n, args, NULL, NULL, cleanup, arg);
}
