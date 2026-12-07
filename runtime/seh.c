// x64 structured exception handling (docs/TODO.md 12): RaiseException's dispatch, RtlUnwindEx / RtlUnwind, and the
// Rtl* helpers the CRT's C++ (FH3/FH4), __except and longjmp code calls, run on the guest stack as Windows does.
//
// The guest stack is the real x64 one (lifted code keeps rsp, pushes and frames exactly), so frames are walked with the
// images' .pdata / UNWIND_INFO: RtlLookupFunctionEntry, RtlVirtualUnwind (Wine's algorithm: prolog offsets, the
// epilog check, chained entries). Language handlers (__CxxFrameHandler4, __C_specific_handler, ...) are lifted guest
// code, called with call_guest. Host code between guest frames (an import that calls back, the dispatcher itself)
// pushed a GUEST_RET return address and a HostEntry (host.h): the walk goes on at the guest call of that import, at a
// context (RtlUnwindEx's consolidation call: Windows' RcConsolidateFrames), or stops (a thread's start).
//
// Resuming a frame mid-body (the end of an unwind) can't be done by setting rip: the frame is a C function on the host
// stack. Functions that own such an address (tools/ehinfo.py) have a landing (cpu.h SehLanding): the unwind finds the
// target frame's landing by its entry rsp, loads the context into CPU and longjmps there; the lifted code reloads its
// registers and jumps to the label of the target address.
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "host.h"
#include "proc.h"

// CONTEXT (x64, 0x4d0 bytes): GPRs from 0x78 in the order rax rcx rdx rbx rsp rbp rsi rdi r8..r15 (CPU's and the
// unwind codes' numbering), Rip 0xf8, FltSave (XMM_SAVE_AREA32) 0x100 with xmm0-15 at 0x1a0
enum { CTX_SIZE = 0x4d0, CTX_FLAGS = 0x30, CTX_MXCSR = 0x34, CTX_SEG = 0x38, CTX_EFLAGS = 0x44, CTX_GPR = 0x78,
       CTX_RIP = 0xf8, CTX_FPCW = 0x100, CTX_FLT_MXCSR = 0x118, CTX_XMM = 0x1a0 };
#define GPR(x, n) ((x) + CTX_GPR + 8 * (uint64_t)(n))
#define XMM(x, n) ((x) + CTX_XMM + 16 * (uint64_t)(n))
// EXCEPTION_RECORD, DISPATCHER_CONTEXT
enum { ER_CODE = 0, ER_FLAGS = 4, ER_RECORD = 8, ER_ADDRESS = 0x10, ER_NPARAMS = 0x18, ER_INFO = 0x20, ER_SIZE = 0x98 };
enum { DC_PC = 0, DC_BASE = 8, DC_ENTRY = 0x10, DC_FRAME = 0x18, DC_TARGET = 0x20, DC_CTX = 0x28, DC_HANDLER = 0x30,
       DC_DATA = 0x38, DC_HISTORY = 0x40, DC_SCOPE = 0x48, DC_SIZE = 0x50 };
enum { NONCONTINUABLE = 1, UNWINDING = 2, EXIT_UNWIND = 4, NESTED_CALL = 0x10, TARGET_UNWIND = 0x20, COLLIDED_UNWIND = 0x40 };
enum { UNW_EHANDLER = 1, UNW_UHANDLER = 2, UNW_CHAININFO = 4 };
enum { CONTINUE_EXECUTION = 0, CONTINUE_SEARCH = 1, NESTED_EXCEPTION = 2, COLLIDED = 3 };
#define STATUS_LONGJUMP 0x80000026u
#define STATUS_UNWIND_CONSOLIDATE 0x80000029u
#define STATUS_UNWIND 0xc0000027u
#define STATUS_NONCONTINUABLE_EXCEPTION 0xc0000025u
#define STATUS_INVALID_DISPOSITION 0xc0000026u
#define STATUS_INVALID_UNWIND_TARGET 0xc0000029u
#define CXX_EXCEPTION 0xe06d7363u
#define P64(p) ((uint64_t)(uintptr_t)(p))

static int trace = -1;  // AS64MAC_SEH_TRACE=1: log every dispatch, handler call and unwind
#define TRACE(...) do { if (trace < 0) trace = getenv("AS64MAC_SEH_TRACE") != NULL; if (trace) fprintf(stderr, "[seh] " __VA_ARGS__); } while (0)

static __attribute__((noreturn)) void seh_fatal(CPU *c, const char *why, uint64_t a) {
    fprintf(stderr, "[as64mac] exception handling: %s (%#llx)\n", why, (unsigned long long)a);
    rt_fatal(c, why);
    exit(4);
}

// ---- function table and unwind info --------------------------------------------------------------------------------
// RUNTIME_FUNCTION {begin, end, unwind info} (RVAs) containing pc, by binary search of the image's .pdata; *base is the
// image's base (0 when pc is in none).
static uint64_t lookup(uint64_t pc, uint64_t *base) {
    uint64_t b = rt_image_base(pc);
    *base = b;
    if (!b) return 0;
    uint64_t opt = b + rd32(b + 0x3c) + 24;
    uint32_t rva = rd32(opt + 112 + 8 * 3), size = rd32(opt + 112 + 8 * 3 + 4), r = (uint32_t)(pc - b);
    int64_t lo = 0, hi = (int64_t)(size / 12) - 1;
    while (lo <= hi) {
        int64_t mid = (lo + hi) / 2;
        uint64_t e = b + rva + 12 * (uint64_t)mid;
        if (r < rd32(e)) hi = mid - 1;
        else if (r >= rd32(e + 4)) lo = mid + 1;
        else return e;
    }
    return 0;
}

// The unwinder's stack reads (the frame's saved registers and return address): plain loads, or, during a StackWalk64
// step (seh_walk_step), through SehReader, which fails instead of faulting (the stack may be a copy, stale or garbage).
// Code and unwind data are read directly: only inside a mapped image (lookup / rt_image_base found pc there).
static __thread SehReader *SREAD;
static void srd(uint64_t a, void *buf, uint32_t n) {
    SehReader *r = SREAD;
    if (!r) return (void)memcpy(buf, P(a), n);
    SREAD = NULL;  // the reader may be guest code: an exception it raises is dispatched with plain reads
    if (r->failed || !r->read(r, a, buf, n)) r->failed = 1, memset(buf, 0, n);
    SREAD = r;
}
static uint64_t srd64(uint64_t a) { uint64_t v; srd(a, &v, 8); return v; }
static void set_gpr(uint64_t ctx, uint64_t ptrs, int r, uint64_t from) {
    wr64(GPR(ctx, r), srd64(from));
    if (ptrs) wr64(ptrs + 0x80 + 8 * (uint64_t)r, from);  // KNONVOLATILE_CONTEXT_POINTERS.IntegerContext
}
static void set_xmm(uint64_t ctx, uint64_t ptrs, int r, uint64_t from) {
    srd(from, P(XMM(ctx, r)), 16);
    if (ptrs) wr64(ptrs + 8 * (uint64_t)r, from);  // .FloatingContext
}

// Is pc in an epilog (Wine's rules): add/lea rsp first (with REX.W), then pops, then ret or a jmp inside the function.
static int in_epilog(uint64_t pc, uint64_t base, uint64_t fe) {
    const uint8_t *p = P(pc);
    if ((p[0] & 0xf8) == 0x48) {
        switch (p[1]) {
        case 0x81: if (p[0] == 0x48 && p[2] == 0xc4) { p += 7; break; } return 0;  // add rsp, imm32
        case 0x83: if (p[0] == 0x48 && p[2] == 0xc4) { p += 4; break; } return 0;  // add rsp, imm8
        case 0x8d:                                                                     // lea rsp, [reg + disp]
            if (p[0] & 6 || ((p[2] >> 3) & 7) != 4 || (p[2] & 7) == 4) return 0;
            if (p[2] >> 6 == 1) { p += 4; break; }
            if (p[2] >> 6 == 2) { p += 7; break; }
            return 0;
        }
    }
    for (;;) {
        if ((*p & 0xf0) == 0x40) p++;
        uint64_t t;
        switch (*p) {
        case 0x58: case 0x59: case 0x5a: case 0x5b: case 0x5c: case 0x5d: case 0x5e: case 0x5f: p++; continue;
        case 0xc2: case 0xc3: return 1;
        case 0xe9: t = P64(p) + 5 + (uint64_t)(int64_t)*(const int32_t *)(p + 1); break;
        case 0xeb: t = P64(p) + 2 + (uint64_t)(int64_t)(int8_t)p[1]; break;
        case 0xf3: return p[1] == 0xc3;
        default: return 0;
        }
        if (t - base >= rd32(fe) && t - base < rd32(fe + 4)) { p = P(t); continue; }
        return 0;
    }
}

static void do_epilog(uint64_t pc, uint64_t ctx, uint64_t ptrs) {
    const uint8_t *p = P(pc);
    for (;;) {
        uint8_t rex = 0;
        if ((*p & 0xf0) == 0x40) rex = *p++ & 0x0f;
        uint64_t sp = rd64(GPR(ctx, 4));
        switch (*p) {
        case 0x58: case 0x59: case 0x5a: case 0x5b: case 0x5c: case 0x5d: case 0x5e: case 0x5f:
            set_gpr(ctx, ptrs, *p - 0x58 + (rex & 1) * 8, sp);
            wr64(GPR(ctx, 4), sp + 8);
            p++;
            continue;
        case 0x81: wr64(GPR(ctx, 4), sp + (uint64_t)(int64_t)*(const int32_t *)(p + 2)); p += 6; continue;
        case 0x83: wr64(GPR(ctx, 4), sp + (uint64_t)(int64_t)(int8_t)p[2]); p += 3; continue;
        case 0x8d: {
            uint64_t r = rd64(GPR(ctx, (p[1] & 7) + (rex & 1) * 8));
            if (p[1] >> 6 == 1) wr64(GPR(ctx, 4), r + (uint64_t)(int64_t)(int8_t)p[2]), p += 3;
            else wr64(GPR(ctx, 4), r + (uint64_t)(int64_t)*(const int32_t *)(p + 2)), p += 6;
            continue;
        }
        case 0xc2: wr64(ctx + CTX_RIP, srd64(sp)); wr64(GPR(ctx, 4), sp + 8 + *(const uint16_t *)(p + 1)); return;
        case 0xc3: case 0xf3: wr64(ctx + CTX_RIP, srd64(sp)); wr64(GPR(ctx, 4), sp + 8); return;
        case 0xe9: p += 5 + *(const int32_t *)(p + 1); continue;
        case 0xeb: p += 2 + (int8_t)p[1]; continue;
        }
        return;
    }
}

// RtlVirtualUnwind: ctx (the frame at pc) becomes its caller's; returns the language handler of `type` (0 if none, in
// the prolog or in an epilog) with its data; *frame is the establisher frame.
static uint64_t virtual_unwind(uint32_t type, uint64_t base, uint64_t pc, uint64_t fe, uint64_t ctx, uint64_t *data,
                               uint64_t *frame, uint64_t ptrs) {
    uint64_t fr = rd64(GPR(ctx, 4)), info = 0, hd = 0;
    uint32_t prolog_off = ~0u;
    int mach = 0;
    for (;;) {
        info = base + rd32(fe + 8);
        uint8_t ver = rd8(info) & 7, flags = rd8(info) >> 3, prolog = rd8(info + 1), n = rd8(info + 2), freg = rd8(info + 3);
        hd = info + 4 + 2 * (uint64_t)((n + 1) & ~1);
        if (ver != 1 && ver != 2) { fprintf(stderr, "[seh] UNWIND_INFO version %d at %#llx\n", ver, (unsigned long long)info); break; }
        if (freg & 15) fr = rd64(GPR(ctx, freg & 15)) - 16 * (uint64_t)(freg >> 4);
        // as Wine's RtlVirtualUnwind (teftiş 3 k10): each chained entry's prolog offset is against its own start (pc
        // is past a parent's prolog, so its codes all apply); only an entry that is not chain info can be in an epilog
        if (pc - base >= rd32(fe) && pc - base < rd32(fe) + prolog) prolog_off = (uint32_t)(pc - base - rd32(fe));
        else {
            prolog_off = ~0u;
            if (!(flags & UNW_CHAININFO) && n && in_epilog(pc, base, fe)) {
                do_epilog(pc, ctx, ptrs);
                *frame = fr;
                return 0;
            }
        }
        for (unsigned i = 0; i < n;) {
            uint8_t off = rd8(info + 4 + 2 * i), code = rd8(info + 5 + 2 * i) & 15, inf = rd8(info + 5 + 2 * i) >> 4;
            uint64_t a1 = info + 4 + 2 * (uint64_t)(i + 1), sp = rd64(GPR(ctx, 4));
            unsigned size = code == 1 ? 2 + (inf != 0) : code == 4 || code == 8 || code == 6 ? 2 : code == 5 || code == 9 ? 3 : 1;
            if (prolog_off == ~0u || prolog_off >= off) {
                switch (code) {
                case 0: set_gpr(ctx, ptrs, inf, sp); wr64(GPR(ctx, 4), sp + 8); break;                    // PUSH_NONVOL
                case 1: wr64(GPR(ctx, 4), sp + (inf ? rd32(a1) : 8 * (uint64_t)rd16(a1))); break;       // ALLOC_LARGE
                case 2: wr64(GPR(ctx, 4), sp + 8 * (uint64_t)(inf + 1)); break;                         // ALLOC_SMALL
                case 3: wr64(GPR(ctx, 4), fr); break;                                                   // SET_FPREG
                case 4: set_gpr(ctx, ptrs, inf, fr + 8 * (uint64_t)rd16(a1)); break;                    // SAVE_NONVOL
                case 5: set_gpr(ctx, ptrs, inf, fr + rd32(a1)); break;                                  // _FAR
                case 8: set_xmm(ctx, ptrs, inf, fr + 16 * (uint64_t)rd16(a1)); break;                   // SAVE_XMM128
                case 9: set_xmm(ctx, ptrs, inf, fr + rd32(a1)); break;                                  // _FAR
                case 10:                                                                                // PUSH_MACHFRAME
                    if (inf) sp += 8;
                    wr64(ctx + CTX_RIP, srd64(sp));
                    wr64(GPR(ctx, 4), srd64(sp + 24));
                    mach = 1;
                    break;
                case 6: break;  // EPILOG (version 2): nothing to do
                default: fprintf(stderr, "[seh] unwind code %d at %#llx\n", code, (unsigned long long)info); break;
                }
            }
            i += size;
        }
        if (!(flags & UNW_CHAININFO)) break;
        fe = hd;  // the chained RUNTIME_FUNCTION, in place of the handler
    }
    if (!mach) {
        uint64_t sp = rd64(GPR(ctx, 4));
        wr64(ctx + CTX_RIP, srd64(sp));
        wr64(GPR(ctx, 4), sp + 8);
    }
    *frame = fr;
    if (!((rd8(info) >> 3) & type) || prolog_off != ~0u) return 0;
    *data = hd + 4;
    return base + rd32(hd);
}

// ---- contexts ------------------------------------------------------------------------------------------------------
// The context of a host body's caller, as RtlCaptureContext gives it: the guest registers, rip the return address.
static void capture(CPU *c, uint64_t ctx, uint64_t rip, uint64_t rsp) {
    memset(P(ctx), 0, CTX_SIZE);
    wr32(ctx + CTX_FLAGS, 0x10001f);  // CONTEXT_AMD64 | CONTROL | INTEGER | SEGMENTS | FLOATING_POINT
    wr32(ctx + CTX_MXCSR, c->mxcsr), wr32(ctx + CTX_FLT_MXCSR, c->mxcsr), wr16(ctx + CTX_FPCW, c->fpu_cw);
    static const uint16_t seg[6] = {0x33, 0x2b, 0x2b, 0x53, 0x2b, 0x2b};  // cs ds es fs gs ss, as Windows user mode
    memcpy(P(ctx + CTX_SEG), seg, sizeof seg);
    // IF, the reserved bit and DF (CPU keeps it). shortcut: the status flags (CF PF AF ZF SF OF) are 0: lifted code keeps
    // them in C locals that are never stored in CPU (they're volatile across calls in the x64 ABI, and every context
    // here is taken at a call, except a hardware fault's, which is the last call's anyway); no reader found. Upgrade:
    // the lifter storing them at each call (cost on every call) if a filter or GetThreadContext user needs them.
    wr32(ctx + CTX_EFLAGS, 0x202 | (uint32_t)(c->df & 1) << 10);
    memcpy(P(GPR(ctx, 0)), &c->rax, 16 * 8);
    wr64(GPR(ctx, 4), rsp), wr64(ctx + CTX_RIP, rip);
    memcpy(P(XMM(ctx, 0)), c->xmm, 16 * 16);
}

extern void (*seh_capture)(CPU *c, uint64_t ctx, uint64_t rip, uint64_t rsp);  // kernel32_thread.c GetThreadContext
__attribute__((constructor)) static void seh_capture_hook(void) { seh_capture = capture; }

static void load(CPU *c, uint64_t ctx) {
    memcpy(&c->rax, P(GPR(ctx, 0)), 16 * 8);
    memcpy(c->xmm, P(XMM(ctx, 0)), 16 * 16);
    c->mxcsr = rd32(ctx + CTX_MXCSR);
    c->fpu_cw = rd16(ctx + CTX_FPCW);  // as RtlRestoreContext / longjmp restore FpCsr (teftiş 3 k11)
    c->df = (rd32(ctx + CTX_EFLAGS) >> 10) & 1;
}

// One frame up: ctx becomes the caller's context; the frame's handler of `type`, its data and establisher frame in
// *s. Frames of host code (GUEST_RET) go on at their HostEntry (*next: the innermost not passed yet); s->host is set
// for them (no establisher frame). Returns 0 when there is no frame above.
typedef struct { uint64_t handler, data, frame, base, entry, pc, host_sp; int host; HostEntry *boundary, *he; } Step;
static int step(CPU *c, uint64_t ctx, uint32_t type, Step *s, HostEntry **next) {
    uint64_t pc = rd64(ctx + CTX_RIP), sp = rd64(GPR(ctx, 4)), top = c->gs_base ? rd64(c->gs_base + 8) : 0;
    memset(s, 0, sizeof *s);
    s->pc = pc;
    if (pc == GUEST_RET) {
        HostEntry *e = *next;
        while (e && e->slot != sp - 8) e = e->prev;
        if (!e) return 0;
        *next = e->prev;
        s->host = 1, s->host_sp = e->resume_sp, s->he = e;
        if (e->boundary) s->boundary = e;
        if (e->ctx) memcpy(P(ctx), e->ctx, CTX_SIZE);
        else if (!e->resume_sp || (top && e->resume_sp + 8 > top)) return 0;  // a thread's start
        else wr64(ctx + CTX_RIP, rd64(e->resume_sp)), wr64(GPR(ctx, 4), e->resume_sp + 8);
        return 1;
    }
    if (!pc || !sp || sp & 7 || (top && sp >= top)) return 0;
    s->entry = lookup(pc, &s->base);
    if (!s->base) return 0;  // not guest code
    if (!s->entry) {  // a leaf: nothing pushed, the return address at rsp
        s->frame = sp;
        wr64(ctx + CTX_RIP, rd64(sp)), wr64(GPR(ctx, 4), sp + 8);
        return 1;
    }
    s->handler = virtual_unwind(type, s->base, pc, s->entry, ctx, &s->data, &s->frame, 0);
    return 1;
}

static void fill_dc(uint64_t dc, const Step *s, uint64_t target, uint64_t ctx, uint64_t history) {
    memset(P(dc), 0, DC_SIZE);
    wr64(dc + DC_PC, s->pc), wr64(dc + DC_BASE, s->base), wr64(dc + DC_ENTRY, s->entry), wr64(dc + DC_FRAME, s->frame);
    wr64(dc + DC_TARGET, target), wr64(dc + DC_CTX, ctx), wr64(dc + DC_HANDLER, s->handler), wr64(dc + DC_DATA, s->data);
    wr64(dc + DC_HISTORY, history);
}

// ---- handler calls in progress -------------------------------------------------------------------------------------
// Windows calls a language handler from a dispatcher frame of its own (RtlpExecuteHandlerForException / ForUnwind)
// whose handler tells a later walk passing it what goes on: an exception raised inside an exception handler is nested
// (RtlpExceptionHandler: ExceptionNestedException, with the establisher frame of the frame whose handler runs); an
// exception raised, or an unwind started, inside a termination handler collides with that unwind (RtlpUnwindHandler:
// ExceptionCollidedUnwind, with a copy of the unwind's DISPATCHER_CONTEXT); an unwind passes a dispatcher frame of an
// exception handler (ContinueSearch). Ours are host frames (call_guest); this list says which handler call each is, by
// rsp at the call (HostEntry.resume_sp).
typedef struct { uint64_t sp, frame, dc; int unwinding; } Active;
static __thread Active ACTIVE[32];
static __thread int NACTIVE;
static void push_active(CPU *c, uint64_t frame, uint64_t dc, int unwinding) {
    if (NACTIVE == 32) seh_fatal(c, "exception handler calls nested 32 deep", frame);
    ACTIVE[NACTIVE++] = (Active){c->rsp, frame, dc, unwinding};
    for (int p = __atomic_load_n(&rt_seh_nest_peak, __ATOMIC_RELAXED); p < NACTIVE &&
         !__atomic_compare_exchange_n(&rt_seh_nest_peak, &p, NACTIVE, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);) {}
}
static Active *active_at(uint64_t sp) {
    for (int k = NACTIVE - 1; k >= 0; k--)
        if (ACTIVE[k].sp == sp) return &ACTIVE[k];
    return NULL;
}
// A longjmp to guest rsp sp abandons the handler calls below it (an __except's or a catch's unwind never returns to the
// handler that started it).
static void drop_active(uint64_t sp) {
    while (NACTIVE && ACTIVE[NACTIVE - 1].sp < sp) NACTIVE--;
}

// ---- resuming a frame ----------------------------------------------------------------------------------------------
uint64_t seh_resumes;  // frames resumed by an unwind (runtime/seh_test.c)

static __attribute__((noreturn)) void resume(CPU *c, uint64_t ctx) {
    uint64_t ip = rd64(ctx + CTX_RIP), entry_rsp = rd64(GPR(ctx, 4)), base, fe = lookup(ip, &base);
    if (fe) {  // the frame's rsp at its entry: one more unwind step
        _Alignas(16) uint8_t up[CTX_SIZE];
        uint64_t d, f;
        memcpy(up, P(ctx), CTX_SIZE);
        virtual_unwind(0, base, ip, fe, P64(up), &d, &f, 0);
        entry_rsp = rd64(GPR(P64(up), 4)) - 8;
    }
    SehLanding *l = c->seh_landings;
    while (l && l->entry_rsp != entry_rsp) l = l->prev;
    if (!l) {
        fprintf(stderr, "[as64mac] no landing in the frame (entry rsp %#llx) to resume at %#llx\n",
                (unsigned long long)entry_rsp, (unsigned long long)ip);
        seh_fatal(c, "unwind target without a landing (tools/ehinfo.py)", ip);
    }
    TRACE("resume %#llx rsp %#llx rax %#llx\n", (unsigned long long)ip, (unsigned long long)rd64(GPR(ctx, 4)),
          (unsigned long long)rd64(GPR(ctx, 0)));
    load(c, ctx);
    __atomic_fetch_add(&seh_resumes, 1, __ATOMIC_RELAXED);
    drop_active(rd64(GPR(ctx, 4)));
    l->target = ip;
    c->seh_landings = l, c->host_top = l->host_top;
    _longjmp(l->jb, 1);
}

// ---- unwinding -----------------------------------------------------------------------------------------------------
static __attribute__((noreturn)) void raise_status(CPU *c, uint32_t code, uint64_t inner, uint64_t at);

// ExceptionCollidedUnwind: the DISPATCHER_CONTEXT at src (RtlpUnwindHandler's copy of an unwind's, or what a handler
// returning it wrote) names the frame that unwind was at; the walk goes on there, as RtlUnwindEx / RtlDispatchException
// do: fctx gets its context (as its handler got it), nctx its caller's, *s its handler, dc a copy of src (the scope
// index kept: __C_specific_handler goes on after the termination handlers already run). Host entries below it are
// passed.
static void collide(uint64_t src, uint64_t fctx, uint64_t nctx, Step *s, uint64_t dc, HostEntry **next) {
    _Alignas(16) uint8_t d[DC_SIZE];
    memcpy(d, P(src), DC_SIZE);
    memcpy(P(fctx), P(rd64(P64(d) + DC_CTX)), CTX_SIZE);
    memset(s, 0, sizeof *s);
    s->pc = rd64(P64(d) + DC_PC), s->base = rd64(P64(d) + DC_BASE), s->entry = rd64(P64(d) + DC_ENTRY);
    s->frame = rd64(P64(d) + DC_FRAME), s->handler = rd64(P64(d) + DC_HANDLER), s->data = rd64(P64(d) + DC_DATA);
    memcpy(P(nctx), P(fctx), CTX_SIZE);
    uint64_t hd, fr;
    if (s->entry) virtual_unwind(0, s->base, s->pc, s->entry, nctx, &hd, &fr, 0);
    else wr64(nctx + CTX_RIP, rd64(rd64(GPR(nctx, 4)))), wr64(GPR(nctx, 4), rd64(GPR(nctx, 4)) + 8);
    memcpy(P(dc), d, DC_SIZE);
    while (*next && (*next)->slot < rd64(GPR(fctx, 4))) *next = (*next)->prev;
    TRACE("  collided unwind: on at frame %#llx pc %#llx, scope %u\n", (unsigned long long)s->frame,
          (unsigned long long)s->pc, rd32(dc + DC_SCOPE));
}

// The walk of an unwind (RtlUnwindEx; a callback boundary hb): from the frame whose context is in ctx up, each frame's
// termination handler (the record's flags `flags`) and each host frame's cleanup (host.h call_guest_cleanup), up to
// target_frame (0: every frame), ctx ending as its context, or up to hb's host frame. start: the unwind's own context,
// where an invalid disposition is raised (Windows raises it inside RtlUnwindEx).
static void unwind_walk(CPU *c, uint64_t rec, uint32_t flags, uint64_t ctx, uint64_t start, uint64_t target_frame,
                        uint64_t target_ip, uint64_t history, HostEntry *hb) {
    _Alignas(16) uint8_t nxt[CTX_SIZE], dc[DC_SIZE];
    HostEntry *next = c->host_top;
    for (;;) {
        memcpy(nxt, P(ctx), CTX_SIZE);
        Step s;
        int collided = 0;
        if (!step(c, P64(nxt), UNW_UHANDLER, &s, &next))
            seh_fatal(c, hb ? "callback boundary not on the stack" : "unwind passed the top of the stack", target_frame);
        if (s.host) {
            if (hb && s.boundary == hb) return;
            if (s.he->cleanup) {
                void (*f)(void *) = s.he->cleanup;
                s.he->cleanup = NULL;
                TRACE("  host frame cleanup\n");
                f(s.he->arg);
            }
            Active *a = active_at(s.host_sp);
            if (!a || !a->unwinding) {  // not a handler call, or an exception handler's (ContinueSearch)
                memcpy(P(ctx), nxt, CTX_SIZE);
                continue;
            }
            collide(a->dc, ctx, P64(nxt), &s, P64(dc), &next);  // started inside a termination handler
            collided = 1;
        }
        for (;;) {  // the frame's handler; again with the frame a collided unwind names
            if (target_frame && s.frame > target_frame) raise_status(c, STATUS_INVALID_UNWIND_TARGET, 0, start);  // as RtlUnwindEx
            if (target_frame && s.frame == target_frame) flags |= TARGET_UNWIND;
            if (!s.handler) break;
            if (collided) wr64(P64(dc) + DC_TARGET, target_ip), wr64(P64(dc) + DC_CTX, ctx);
            else fill_dc(P64(dc), &s, target_ip, ctx, history);
            wr32(rec + ER_FLAGS, flags | (collided ? COLLIDED_UNWIND : 0));
            TRACE("  unwind handler %#llx frame %#llx pc %#llx\n", (unsigned long long)s.handler,
                  (unsigned long long)s.frame, (unsigned long long)s.pc);
            uint64_t a[4] = {rec, s.frame, ctx, P64(dc)};
            push_active(c, s.frame, P64(dc), 1);
            int32_t d = (int32_t)call_guest(c, s.handler, 4, a);
            NACTIVE--;
            if (d == CONTINUE_SEARCH) break;
            if (d != COLLIDED) raise_status(c, STATUS_INVALID_DISPOSITION, 0, start);  // RtlUnwindEx: RtlRaiseStatus
            collide(P64(dc), ctx, P64(nxt), &s, P64(dc), &next);
            collided = 1;
        }
        if (target_frame && s.frame == target_frame) break;
        memcpy(P(ctx), nxt, CTX_SIZE);
    }
}

// RtlUnwindEx from a host body entered at sp: calls each frame's termination handler up to target_frame (all frames
// if 0), then resumes it at target_ip (rax = retval), after the longjmp restore or the consolidation callback the
// exception code asks for. ctx is the caller's CONTEXT buffer; it ends as the target's context.
static __attribute__((noreturn)) void unwind(CPU *c, uint64_t sp, uint64_t target_frame, uint64_t target_ip,
                                             uint64_t rec, uint64_t retval, uint64_t ctx, uint64_t history) {
    _Alignas(16) uint8_t own_rec[ER_SIZE] = {0}, start[CTX_SIZE];
    if (!rec) {
        rec = P64(own_rec);
        wr32(rec + ER_CODE, STATUS_UNWIND), wr64(rec + ER_ADDRESS, rd64(sp));
    }
    TRACE("unwind to frame %#llx ip %#llx, code %#x, from %#llx\n", (unsigned long long)target_frame,
          (unsigned long long)target_ip, rd32(rec + ER_CODE), (unsigned long long)rd64(sp));
    capture(c, ctx, rd64(sp), sp + 8);
    memcpy(start, P(ctx), CTX_SIZE);
    unwind_walk(c, rec, UNWINDING | (target_frame ? 0 : EXIT_UNWIND), ctx, P64(start), target_frame, target_ip, history, NULL);
    wr64(GPR(ctx, 0), retval), wr64(ctx + CTX_RIP, target_ip);
    uint32_t code = rd32(rec + ER_CODE), np = rd32(rec + ER_NPARAMS);
    if (code == STATUS_LONGJUMP && np >= 1) {  // _JUMP_BUFFER: Frame, rbx, rsp, rbp, rsi, rdi, r12-r15, rip, mxcsr...
        uint64_t jb = rd64(rec + ER_INFO);
        static const int regs[10] = {3, 4, 5, 6, 7, 12, 13, 14, 15, -1};
        for (int k = 0; regs[k] >= 0; k++) wr64(GPR(ctx, regs[k]), rd64(jb + 8 + 8 * (uint64_t)k));
        wr64(ctx + CTX_RIP, rd64(jb + 0x50));
        wr32(ctx + CTX_MXCSR, rd32(jb + 0x58)), wr32(ctx + CTX_FLT_MXCSR, rd32(jb + 0x58)), wr16(ctx + CTX_FPCW, rd16(jb + 0x5c));
        memcpy(P(XMM(ctx, 6)), P(jb + 0x60), 10 * 16);
    } else if (code == STATUS_UNWIND_CONSOLIDATE && np >= 1) {
        // the callback (the C++ catch block) runs here, below every frame still on the stack; unwinding out of it
        // reaches the target context (RcConsolidateFrames)
        uint64_t a[1] = {rec};
        TRACE("  consolidate %#llx\n", (unsigned long long)rd64(rec + ER_INFO));
        wr64(ctx + CTX_RIP, call_guest_ex(c, rd64(rec + ER_INFO), 1, a, P(ctx)));
    }
    resume(c, ctx);
}

HOST(kernel32, RtlUnwindEx) { unwind(c, sp, ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5)); }
HOST(kernel32, RtlUnwind) {
    _Alignas(16) uint8_t ctx[CTX_SIZE];
    unwind(c, sp, ARG(0), ARG(1), ARG(2), ARG(3), P64(ctx), 0);
}

// ---- dispatch ------------------------------------------------------------------------------------------------------
extern uint64_t k32_unhandled_filter;  // SetUnhandledExceptionFilter (kernel32_proc.c)

// Windows' UnhandledExceptionFilter without a debugger or error reporting: the top-level filter decides, else
// EXCEPTION_EXECUTE_HANDLER (the caller ends the process).
static int32_t unhandled_filter(CPU *c, uint64_t pointers) {
    if (k32_unhandled_filter) {
        int32_t r = (int32_t)call_guest(c, k32_unhandled_filter, 1, &pointers);
        if (r) return r;
    }
    return 1;
}
HOST(kernel32, UnhandledExceptionFilter) { ret_i32(c, (uint32_t)unhandled_filter(c, ARG(0))); }

static __attribute__((noreturn)) void unhandled(CPU *c, uint64_t rec, uint64_t ctx) {
    uint32_t code = rd32(rec + ER_CODE);
    fprintf(stderr, "[as64mac] unhandled exception %#x at %#llx\n", code, (unsigned long long)rd64(rec + ER_ADDRESS));
    uint64_t info = rec + ER_INFO;
    if (code == CXX_EXCEPTION && rd32(rec + ER_NPARAMS) >= 4 && rd64(info + 16) && rd64(info + 24)) {
        // ThrowInfo -> CatchableTypeArray -> the first CatchableType's TypeDescriptor name
        uint64_t ib = rd64(info + 24), cta = ib + rd32(rd64(info + 16) + 12), ct = ib + rd32(cta + 4);
        fprintf(stderr, "  C++ exception of type %s\n", (const char *)P(ib + rd32(ct + 4) + 16));
    }
    if (code == 0x0bad0001 && rd32(rec + ER_NPARAMS) == 4) {
        // AS64's fatal error (gem/core/eExceptionHandler.cpp RaiseAppError): the parameters are file, line, message, 0
        fprintf(stderr, "  AS64 error at %s:%d: %s\n", rd64(info) ? (const char *)P(rd64(info)) : "?", (int)rd64(info + 8),
                rd64(info + 16) ? (const char *)P(rd64(info + 16)) : "?");
    }
    uint64_t ptrs[2] = {rec, ctx};
    unhandled_filter(c, P64(ptrs));
    rt_crash_event(code, rd64(rec + ER_ADDRESS));  // what Windows Error Reporting logs as it ends the process
    rt_fatal(c, "unhandled exception");
    exit(4);
}

// An exception no guest frame below a callback boundary (host.h call_guest_boundary) handled: as Windows' callback
// filter, an unwind to it (termination handlers run, UNWINDING), then back into the host call, which returns 0.
static __attribute__((noreturn)) void to_boundary(CPU *c, uint64_t rec, uint64_t ctx, HostEntry *hb) {
    _Alignas(16) uint8_t cur[CTX_SIZE];
    fprintf(stderr, "[as64mac] exception %#x from %#llx not handled inside a callback: swallowed at its boundary (as Windows)\n",
            rd32(rec + ER_CODE), (unsigned long long)rd64(rec + ER_ADDRESS));
    memcpy(cur, P(ctx), CTX_SIZE);
    unwind_walk(c, rec, rd32(rec + ER_FLAGS) | UNWINDING, P64(cur), ctx, 0, 0, 0, hb);
    drop_active(hb->resume_sp);
    _longjmp(*hb->boundary, 1);
}

// RtlDispatchException: each frame's exception handler, innermost first, until one continues execution (returns 1) or
// an unwind takes over (no return). 0 when no frame handles it.
// Dispositions as Windows': an exception raised while a handler runs (teftiş 3 k12) passes that handler's dispatcher
// frame (a host frame here, the ACTIVE list), which is ExceptionNestedException: the record is EXCEPTION_NESTED_CALL
// until the handler of that handler's establisher frame has been called (the frames in between are searched again, as
// on Windows); a handler may return it itself, with DispatcherContext->EstablisherFrame the end of the region. One
// raised inside a termination handler is ExceptionCollidedUnwind: the search goes on at the frame that unwind was at
// (its handler called again, with its scope index), the frames it had unwound skipped.
static int dispatch(CPU *c, uint64_t rec, uint64_t ctx) {
    _Alignas(16) uint8_t cur[CTX_SIZE], fr[CTX_SIZE], dc[DC_SIZE];
    memcpy(cur, P(ctx), CTX_SIZE);
    HostEntry *next = c->host_top;
    Step s;
    uint64_t nested = 0;
    while (step(c, P64(cur), UNW_EHANDLER, &s, &next)) {
        int collided = 0;
        if (s.boundary) to_boundary(c, rec, ctx, s.boundary);
        if (s.host) {
            Active *a = active_at(s.host_sp);
            if (!a) continue;
            if (!a->unwinding) {
                wr32(rec + ER_FLAGS, rd32(rec + ER_FLAGS) | NESTED_CALL);
                if (nested < a->frame) nested = a->frame;
                continue;
            }
            collide(a->dc, P64(fr), P64(cur), &s, P64(dc), &next);
            collided = 1;
        }
        while (s.handler) {
            if (collided) wr64(P64(dc) + DC_TARGET, 0), wr64(P64(dc) + DC_CTX, P64(cur));
            else fill_dc(P64(dc), &s, 0, P64(cur), 0);
            TRACE("  handler %#llx frame %#llx pc %#llx flags %#x\n", (unsigned long long)s.handler,
                  (unsigned long long)s.frame, (unsigned long long)s.pc, rd32(rec + ER_FLAGS));
            uint64_t a[4] = {rec, s.frame, ctx, P64(dc)};
            push_active(c, s.frame, P64(dc), 0);
            int32_t d = (int32_t)call_guest(c, s.handler, 4, a);
            NACTIVE--;
            if (nested && nested == s.frame) wr32(rec + ER_FLAGS, rd32(rec + ER_FLAGS) & ~(uint32_t)NESTED_CALL), nested = 0;
            if (d == CONTINUE_EXECUTION) {
                if (rd32(rec + ER_FLAGS) & NONCONTINUABLE) raise_status(c, STATUS_NONCONTINUABLE_EXCEPTION, rec, ctx);
                return 1;
            }
            if (d == CONTINUE_SEARCH) break;
            if (d == NESTED_EXCEPTION) {
                wr32(rec + ER_FLAGS, rd32(rec + ER_FLAGS) | NESTED_CALL);
                if (nested < rd64(P64(dc) + DC_FRAME)) nested = rd64(P64(dc) + DC_FRAME);
                break;
            }
            if (d != COLLIDED) raise_status(c, STATUS_INVALID_DISPOSITION, rec, ctx);
            collide(P64(dc), P64(fr), P64(cur), &s, P64(dc), &next);
            collided = 1;
        }
    }
    return 0;
}

// A status raised by exception handling: a noncontinuable exception whose ExceptionRecord is the one at `inner`, raised at
// the context `at` (where the walk started). As the Windows x64 RTL (WRK amd64 exdsptch.c): RtlDispatchException chains
// the record it was dispatching (an invalid disposition, a continued noncontinuable exception); RtlUnwindEx uses
// RtlRaiseStatus, which chains none (inner 0: an invalid disposition or an invalid unwind target; teftiş k4).
static __attribute__((noreturn)) void raise_status(CPU *c, uint32_t code, uint64_t inner, uint64_t at) {
    _Alignas(16) uint8_t rec[ER_SIZE] = {0}, ctx[CTX_SIZE];
    memcpy(ctx, P(at), CTX_SIZE);
    wr32(P64(rec) + ER_CODE, code), wr32(P64(rec) + ER_FLAGS, NONCONTINUABLE), wr64(P64(rec) + ER_RECORD, inner);
    wr64(P64(rec) + ER_ADDRESS, rd64(P64(ctx) + CTX_RIP));
    fprintf(stderr, "[as64mac] exception handling raises %#x (for exception %#x)\n", code, inner ? rd32(inner) : 0);
    if (!dispatch(c, P64(rec), P64(ctx))) unhandled(c, P64(rec), P64(ctx));
    seh_fatal(c, "dispatch returned for a noncontinuable exception", code);  // not reached: it raises instead
}

// RaiseException(code, flags, count, arguments): the record (at most 15 arguments) and the caller's context, then the
// dispatch; returns when a handler continues execution. ExceptionAddress is the caller's return address (Windows:
// RaiseException's own code).
HOST(kernel32, RaiseException) {
    _Alignas(16) uint8_t rec[ER_SIZE] = {0}, ctx[CTX_SIZE];
    uint32_t n = (uint32_t)ARG(2) > 15 ? 15 : (uint32_t)ARG(2);
    wr32(P64(rec) + ER_CODE, (uint32_t)ARG(0)), wr32(P64(rec) + ER_FLAGS, (uint32_t)ARG(1) & NONCONTINUABLE);
    wr64(P64(rec) + ER_ADDRESS, rd64(sp)), wr32(P64(rec) + ER_NPARAMS, ARG(3) ? n : 0);
    if (ARG(3)) memcpy(rec + ER_INFO, ARG_PTR(3), 8 * (size_t)n);
    capture(c, P64(ctx), rd64(sp), sp + 8);
    TRACE("RaiseException %#x from %#llx\n", (uint32_t)ARG(0), (unsigned long long)rd64(sp));
    if (!dispatch(c, P64(rec), P64(ctx))) unhandled(c, P64(rec), P64(ctx));
    // EXCEPTION_CONTINUE_EXECUTION: as NtContinue(ctx), the handler's context is where execution goes on (teftiş 3
    // k12). At the same place (the usual case) RaiseException returns with its registers: load() puts all of them in
    // CPU, and tools/lift.py reloads every GPR after a direct `call [__imp_RaiseException]` (live sync otherwise keeps
    // its own rbx rbp rsi rdi r12-r15 across a call; teftiş k2). Elsewhere the frame that owns that place resumes at its
    // landing (seh_fatal if it has none).
    // shortcut: a RaiseException reached another way (a tail `jmp [IAT]`, a call through a register or GetProcAddress)
    // keeps the caller's callee-saved registers in live sync, so a filter's change to those is lost there (AS64 has
    // only the direct calls; full sync or a landing at that return address would apply it). Upgrade if one appears.
    if (rd64(P64(ctx) + CTX_RIP) == rd64(sp) && rd64(GPR(P64(ctx), 4)) == sp + 8) {
        load(c, P64(ctx));
        c->rsp = sp;  // the HOST wrapper pops the return address
    } else
        resume(c, P64(ctx));
}

// ---- hardware exceptions ------------------------------------------------------------------------------------------
// An access violation (SIGSEGV / SIGBUS) or an integer divide fault in guest code goes through the same dispatch, as
// Windows raises it (teftiş 3 Ö3): AS64's __except blocks (Steam::eSteamCloudArchive::TryUnpackInto, ...) catch it,
// and the top-level filter (AS64's crash reporter) sees an unhandled one.
//
// The context: lifted code keeps the registers in C locals and stores them in CPU at every call and return, so CPU
// holds the guest state of the last one of those, which is a consistent (rip, rsp) pair:
//  - in host code (an import, a callback's host side): CPU is that of the import's call; the fault is put at its
//    return address, rsp past it (as if the import had returned);
//  - in a lifted function g that has returned from a call: rsp is g's body rsp, rip that call's return address (still
//    at [rsp - 8]: the ret only moved rsp);
//  - in g before its first call: g's entry, rsp at its return address.
// shortcut: the context is that of the last call or return, not the faulting instruction (lifted code has no exact
// rip, and registers changed since then are not in CPU): a filter reading the faulting context, or one frame's landing
// using a register it changed since its last call, sees older values; ExceptionAddress is that rip (a divide fault
// has the exact address). Upgrade: the lifter recording the rip and registers at each faulting instruction.
static uint64_t primary(uint64_t pc) {  // start of the function whose .pdata entry holds pc (chains followed), or 0
    uint64_t base, fe = lookup(pc, &base);
    for (int k = 0; fe && k < 32; k++) {
        uint64_t info = base + rd32(fe + 8);
        uint8_t n = rd8(info + 2);
        if (!((rd8(info) >> 3) & UNW_CHAININFO)) return base + rd32(fe);
        fe = info + 4 + 2 * (uint64_t)((n + 1) & ~1);
    }
    return 0;
}
static void hw_context(CPU *c, uint64_t g, uint64_t *rip, uint64_t *rsp) {
    uint64_t sp = c->rsp;
    if (!g) *rip = rd64(sp), *rsp = sp + 8;
    else if (primary(rd64(sp - 8)) == g) *rip = rd64(sp - 8), *rsp = sp;
    else *rip = g, *rsp = sp;
}
static __attribute__((noreturn)) void hw_raise(CPU *c, uint32_t code, uint64_t g, uint64_t addr, uint32_t n,
                                               uint64_t p0, uint64_t p1, int sig) {
    _Alignas(16) uint8_t rec[ER_SIZE] = {0}, ctx[CTX_SIZE];
    uint64_t rip, rsp;
    hw_context(c, g, &rip, &rsp);
    wr32(P64(rec) + ER_CODE, code), wr64(P64(rec) + ER_ADDRESS, addr ? addr : rip), wr32(P64(rec) + ER_NPARAMS, n);
    wr64(P64(rec) + ER_INFO, p0), wr64(P64(rec) + ER_INFO + 8, p1);
    capture(c, P64(ctx), rip, rsp);
    TRACE("hardware exception %#x at %#llx (context rip %#llx rsp %#llx)\n", code,
          (unsigned long long)rd64(P64(rec) + ER_ADDRESS), (unsigned long long)rip, (unsigned long long)rsp);
    // shortcut: a filter returning EXCEPTION_CONTINUE_EXECUTION can't re-run the faulting instruction (no exact
    // context to return to): the process ends there
    if (dispatch(c, P64(rec), P64(ctx))) seh_fatal(c, "execution continued after a hardware exception", code);
    if (!sig) unhandled(c, P64(rec), P64(ctx));
    fprintf(stderr, "[as64mac] unhandled exception %#x at %#llx (address %#llx)\n", code,
            (unsigned long long)rd64(P64(rec) + ER_ADDRESS), (unsigned long long)p1);
    uint64_t ptrs[2] = {P64(rec), P64(ctx)};
    unhandled_filter(c, P64(ptrs));
    rt_crash_event(code, rd64(P64(rec) + ER_ADDRESS));
    rt_fatal(c, "access violation");
    signal(sig, SIG_DFL);  // the system's crash report, from here (the faulting frames are below: lr is their pc)
    raise(sig);
    exit(4);
}

// #DE from lifted div / idiv (rt.c guest_div_fault). shortcut: always EXCEPTION_INT_DIVIDE_BY_ZERO; a quotient
// overflow is EXCEPTION_INT_OVERFLOW (0xC0000095) on Windows, but the lifted check doesn't say which (upgrade: pass it
// from tools/lift.py on the next re-lift).
static void seh_div_fault(CPU *c, uint64_t addr) {
    uint64_t g = primary(addr);
    hw_raise(c, 0xc0000094u, g ? g : addr, addr, 0, 0, 0, 0);  // no .pdata: a leaf, entered state (rip addr, rsp ret)
}

// The lifted function whose host code holds pc: FN_TABLE sorted by host address, bounded by the main image's text.
// shortcut: a host helper outside the lifted functions but between them in the text (none today: cpu.h's helpers are
// inlined) would be taken for the preceding function.
static struct { uint64_t host, guest; } *HOSTS;
static int NHOSTS;
static uint64_t TEXT_END;
static int by_host(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}
static void hosts_init(void) {
    HOSTS = malloc(sizeof *HOSTS * (size_t)FN_COUNT);
    for (int i = 0; i < FN_COUNT; i++) HOSTS[i].host = P64(FN_TABLE[i].fn), HOSTS[i].guest = FN_TABLE[i].addr;
    qsort(HOSTS, (size_t)FN_COUNT, sizeof *HOSTS, by_host);
    NHOSTS = FN_COUNT;
    unsigned long size = 0;
    uint8_t *text = getsectiondata(&_mh_execute_header, "__TEXT", "__text", &size);
    TEXT_END = P64(text) + size;
}
// Also the stall sampler's (d3d11.m), from its own thread: the table is built once (pthread_once).
uint64_t guest_fn_at(uint64_t pc) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, hosts_init);
    if (!NHOSTS || pc < HOSTS[0].host || pc >= TEXT_END) return 0;
    int lo = 0, hi = NHOSTS - 1;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        if (HOSTS[mid].host <= pc) lo = mid; else hi = mid - 1;
    }
    return HOSTS[lo].guest;
}

// The signal handler only sends the thread to hw_fault, on its own stack below the faulting frame, after the handler
// returns (so the signal mask and alternate-stack state are the system's again); a fault on a thread with no guest CPU
// (SDL, Metal, ...) or inside hw_fault before its dispatch goes to the previous handler.
static struct sigaction OLD_SEGV, OLD_BUS;
static __thread struct { uint64_t pc, addr, esr; int sig, busy, host_overflow; } HW;
// Host stack overflow (A-Z 2026-12-07 K4): lifted code keeps a C frame on the host stack for each guest frame, so deep
// guest recursion can end the host stack (8 MB main, 64 MB others) before the guest one. That fault can't be handled
// on the stack it ended: each guest thread has a signal stack, the handler runs there and so does hw_fault (once the
// handler has returned the region is free), which raises EXCEPTION_STACK_OVERFLOW as for the guest stack's guard.
// shortcut: the guest frames below the fault keep their host frames (a guest handler that catches the overflow
// resumes on the ended host stack, which faults again: fatal, as a second overflow on Windows); 1 MB is enough for
// AS64's report filter (it reports from a new thread), upgrade if a filter needs more.
enum { SIG_STACK = 1 << 20 };
static __thread uint8_t *SIGSTK;
static __thread uint64_t HOST_LO;  // the host stack's lowest address (its guard is below)
void seh_thread_signal_stack(void) {
    if (SIGSTK) return;
    uint8_t *m = mmap(NULL, SIG_STACK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    stack_t ss = {.ss_sp = m, .ss_size = SIG_STACK, .ss_flags = 0};
    if (m == MAP_FAILED || sigaltstack(&ss, NULL)) {
        if (m != MAP_FAILED) munmap(m, SIG_STACK);
        fprintf(stderr, "[as64mac] no signal stack for this thread: a host stack overflow will end the process unreported\n");
        return;
    }
    pthread_t t = pthread_self();
    SIGSTK = m, HOST_LO = (uint64_t)(uintptr_t)pthread_get_stackaddr_np(t) - pthread_get_stacksize_np(t);
}
void seh_thread_signal_stack_free(void) {
    if (!SIGSTK) return;
    stack_t ss = {.ss_flags = SS_DISABLE};
    sigaltstack(&ss, NULL);
    munmap(SIGSTK, SIG_STACK);
    SIGSTK = NULL;
}
static __attribute__((noreturn)) void hw_fault(void) {
    CPU *c = rt_thread_cpu;
    uint64_t pc = HW.pc, addr = HW.addr, esr = HW.esr;
    int sig = HW.sig, host_overflow = HW.host_overflow;
    uint64_t g = guest_fn_at(pc);
    HW.busy = 0;
    // ExceptionInformation[0]: 0 read, 1 write, 8 execute (ESR: instruction abort EC 0x20/0x21, data abort WnR bit 6)
    uint32_t ec = (uint32_t)(esr >> 26) & 0x3f;
    uint64_t kind = ec == 0x20 || ec == 0x21 ? 8 : (esr >> 6) & 1;
    TRACE("signal %d at host pc %#llx (guest function %#llx), address %#llx\n", sig, (unsigned long long)pc,
          (unsigned long long)g, (unsigned long long)addr);
    // A fault in this thread's guard below its stack (proc.c: STACK_GUARD under TEB StackLimit) is a stack overflow,
    // EXCEPTION_STACK_OVERFLOW as on Windows. As Windows gives the handler the thread's stack guarantee (AS64 1.2.15
    // asks 32 KB, ReserveCrashStack, and reports from a fresh thread), the guard's upper half becomes stack and the
    // limit moves down; the lower half stays a guard, so a second overflow (Windows: the process ends) is fatal here.
    if (host_overflow) {  // on the signal stack (hw_signal)
        static __thread int host_overflowed;
        if (host_overflowed++) rt_fatal(c, "host stack overflow again");
        hw_raise(c, 0xc00000fdu, g, 0, 2, kind, addr, sig);
    }
    uint64_t limit = rd64(c->gs_base + TEB_STACK_LIMIT);
    if (addr < limit && addr >= limit - STACK_GUARD) {
        static __thread int overflowed;
        if (overflowed++) rt_fatal(c, "stack overflow again (the guarantee was used up)");
        uint64_t nl = limit - STACK_GUARD / 2;
        if (mprotect((void *)(uintptr_t)nl, STACK_GUARD / 2, PROT_READ | PROT_WRITE)) rt_fatal(c, "stack overflow: mprotect");
        wr64(c->gs_base + TEB_STACK_LIMIT, nl);
        hw_raise(c, 0xc00000fdu, g, 0, 2, kind, addr, sig);
    }
    hw_raise(c, 0xc0000005u, g, 0, 2, kind, addr, sig);
}
static void hw_signal(int sig, siginfo_t *si, void *uc_) {
    ucontext_t *uc = uc_;
    struct sigaction *old = sig == SIGBUS ? &OLD_BUS : &OLD_SEGV;
    if (!rt_thread_cpu || HW.busy) {
        sigaction(sig, old, NULL);  // the instruction faults again, now under the previous handler
        return;
    }
    HW.pc = __darwin_arm_thread_state64_get_pc(uc->uc_mcontext->__ss);
    HW.addr = (uint64_t)(uintptr_t)si->si_addr, HW.esr = uc->uc_mcontext->__es.__esr, HW.sig = sig, HW.busy = 1;
    uint64_t sp = (__darwin_arm_thread_state64_get_sp(uc->uc_mcontext->__ss) - 512) & ~15ull;
    // the host stack's guard (or a frame reaching past it): no room below sp, hw_fault runs on the signal stack
    HW.host_overflow = SIGSTK && HW.addr < HOST_LO && HW.addr >= HOST_LO - SIG_STACK;
    if (HW.host_overflow) {
        sp = ((uint64_t)(uintptr_t)SIGSTK + SIG_STACK - 64) & ~15ull;
        uc->uc_onstack = 1;  // sigreturn keeps the thread marked on its signal stack: a later signal goes below hw_fault
    }
    __darwin_arm_thread_state64_set_lr_fptr(uc->uc_mcontext->__ss, (void *)(uintptr_t)HW.pc);
    __darwin_arm_thread_state64_set_sp(uc->uc_mcontext->__ss, sp);
    __darwin_arm_thread_state64_set_pc_fptr(uc->uc_mcontext->__ss, (void *)hw_fault);
}
extern void (*rt_div_fault)(CPU *c, uint64_t addr);
__attribute__((constructor)) static void hw_install(void) {
    rt_div_fault = seh_div_fault;
    struct sigaction sa = {0};
    sa.sa_sigaction = hw_signal, sa.sa_flags = SA_SIGINFO | SA_ONSTACK;  // threads without a signal stack: their own
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, &OLD_SEGV);
    sigaction(SIGBUS, &sa, &OLD_BUS);
}

// ---- Rtl helpers ---------------------------------------------------------------------------------------------------
HOST(kernel32, RtlCaptureContext) { capture(c, ARG(0), rd64(sp), sp + 8); }

// RtlCaptureStackBackTrace(frames to skip, frames to capture, PVOID *trace, ULONG *hash) -> frames written (USHORT).
// Frame 0 is the caller's return address; the walk is seh_walk_step's on this thread's own stack (host frames passed).
// hash: the sum of the written addresses (as Windows). Callers (AS64 1.2.15): Core::Memory::Census::OnAlloc,
// eSurface NewPixels (the 1.2.15 source's eSkeleton ModelDeaths::Record is AS2_DEV only, not in as64.exe).
static int live_read(SehReader *r, uint64_t a, void *buf, uint32_t n) { (void)r; return rt_read_memory(a, buf, n); }
HOST(kernel32, RtlCaptureStackBackTrace) {
    uint32_t skip = (uint32_t)ARG(0), want = (uint32_t)ARG(1);
    uint64_t out = ARG(2), hash = ARG(3), fe;
    _Alignas(16) uint8_t ctx[CTX_SIZE];
    capture(c, P64(ctx), rd64(sp), sp + 8);
    SehReader r = {live_read, 0, c, 0, 0};
    uint32_t n = 0, sum = 0;
    for (uint32_t k = 0; n < want && n < 0xffff && out; k++) {
        uint64_t pc = rd64(P64(ctx) + CTX_RIP), s0 = rd64(GPR(P64(ctx), 4));
        if (!pc || pc == GUEST_RET) break;
        if (k >= skip) wr64(out + 8 * (uint64_t)n++, pc), sum += (uint32_t)pc;
        if (!seh_walk_step(c, P64(ctx), &r, 1, &fe) || rd64(GPR(P64(ctx), 4)) <= s0) break;
    }
    if (hash) wr32(hash, sum);
    ret_i32(c, (uint16_t)n);
}

HOST(kernel32, RtlLookupFunctionEntry) {  // (pc, *image base, history)
    uint64_t base, fe = lookup(ARG(0), &base);
    if (base && ARG(1)) wr64(ARG(1), base);
    ret_i64(c, fe);
}

HOST(kernel32, RtlPcToFileHeader) {  // (pc, *base) -> base
    uint64_t base = rt_image_base(ARG(0));
    wr64(ARG(1), base);
    ret_i64(c, base);
}

// One StackWalk64 step (runtime/dbghelp.c), AMD64: the CONTEXT at ctx becomes its caller's, every stack read through r.
// self: the walking thread's own stack, whose host frames (GUEST_RET: a callback from host code) are passed by its
// HostEntry list as the exception walk does; on another thread's stack a host frame ends the walk.
// shortcut: another thread's walk stops at its first host frame (a window procedure called from DispatchMessage, a
// callback): the frames below it are host code whose guest caller only that thread's HostEntry list knows, and it runs
// on. Windows' dbghelp walks on through user32 into the caller. Upgrade: record the list with the suspended context.
// Returns 0 when there is no caller (or a read failed); *fe: the frame's RUNTIME_FUNCTION (0: a leaf or a host frame).
int seh_walk_step(CPU *c, uint64_t ctx, SehReader *r, int self, uint64_t *fe) {
    uint64_t pc = rd64(ctx + CTX_RIP), sp = rd64(GPR(ctx, 4)), base, d, f;
    *fe = 0;
    if (!pc || !sp || sp & 7) return 0;
    r->failed = 0;
    if (pc != GUEST_RET) {
        *fe = lookup(pc, &base);
        if (!base) return 0;  // not in a guest image: nothing tells where its frame is
        SREAD = r;
        if (*fe) virtual_unwind(0, base, pc, *fe, ctx, &d, &f, 0);
        else wr64(ctx + CTX_RIP, srd64(sp)), wr64(GPR(ctx, 4), sp + 8);  // a leaf: the return address at rsp
        SREAD = NULL;
        if (r->failed) return 0;
    }
    // a host frame (GUEST_RET, never a frame of its own): on to the guest call of that host code
    HostEntry *next = self ? c->host_top : NULL;
    uint64_t top = c->gs_base ? rd64(c->gs_base + 8) : 0;
    for (int k = 0; k < 64 && rd64(ctx + CTX_RIP) == GUEST_RET; k++) {
        HostEntry *e = next;
        sp = rd64(GPR(ctx, 4));
        while (e && e->slot != sp - 8) e = e->prev;
        if (!e) return 0;
        next = e->prev;
        if (e->ctx) { memcpy(P(ctx), e->ctx, CTX_SIZE); continue; }
        if (!e->resume_sp || (top && e->resume_sp + 8 > top)) return 0;  // a thread's start
        uint64_t ra;
        if (!r->read(r, e->resume_sp, &ra, 8)) return 0;
        wr64(ctx + CTX_RIP, ra), wr64(GPR(ctx, 4), e->resume_sp + 8);
    }
    return rd64(ctx + CTX_RIP) != GUEST_RET;
}
// SymFunctionTableAccess64 / SymGetModuleBase64 (dbghelp.c): the RUNTIME_FUNCTION containing pc, and its image's base
uint64_t seh_function_entry(uint64_t pc) { uint64_t base; return lookup(pc, &base); }

HOST(kernel32, RtlVirtualUnwind) {  // (type, base, pc, entry, context, *handler data, *establisher frame, pointers)
    uint64_t data = 0, frame = 0;
    uint64_t h = virtual_unwind((uint32_t)ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), &data, &frame, ARG(7));
    if (ARG(5)) wr64(ARG(5), data);
    if (ARG(6)) wr64(ARG(6), frame);
    ret_i64(c, h);
}
