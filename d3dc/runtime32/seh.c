// Structured exception handling for the guest (design: build/seh_design.md).
// RaiseException walks the guest's fs:[0] chain calling its (guest) handlers; RtlUnwind is the second pass; a guest
// jump to a catch continuation (guest_jump during a dispatch, with esp above the dispatcher) longjmps to the landing
// that the owning function's lifted code registered (seh_enter), which then runs the continuation in its own frame.
#include <stdio.h>
#include <stdlib.h>
#include "host.h"
void rt_fatal(CPU *c, const char *why);  // rt.c: registers + backtrace into the play log

enum { UNWINDING = 2, EXIT_UNWIND = 4, NONCONTINUABLE = 1 };
#define TOP seh_top
#define FLOOR seh_floor
#define NFLOOR seh_nfloor
#define MAX_FLOORS SEH_MAX_FLOORS

static void type_name(uint32_t rec, char *out, size_t n) {  // C++ throw: first catchable type of the ThrowInfo
    uint32_t ti = rd32(rec) == 0xE06D7363 && rd32(rec + 16) >= 3 ? rd32(rec + 20 + 8) : 0;
    uint32_t cta = ti ? rd32(ti + 12) : 0, ct = cta ? rd32(cta + 4) : 0, td = ct ? rd32(ct + 4) : 0;
    snprintf(out, n, "%s", td ? (const char *)P(td + 8) : "?");
}

void seh_resume(CPU *c, uint32_t target) {
    // A catch continuation comes with its frame's esp; an SEH4 __except block only with its ebp (entry esp - 4).
    uint32_t sp = !NFLOOR || c->esp > FLOOR[NFLOOR - 1] ? c->esp : c->ebp;
    while (NFLOOR && FLOOR[NFLOOR - 1] < sp) NFLOOR--;  // the dispatches whose stack this jump abandons
    SehLanding *l = TOP;
    while (l && l->esp <= sp) l = l->prev;               // the frame that contains it
    if (!l || c->ebp != l->esp - 4) {
        fprintf(stderr, "[mow4mac] SEH: jump to %#x (esp %#x ebp %#x): no landing for this frame (%s %#x)\n", target,
                c->esp, c->ebp, l ? "nearest landing esp" : "none", l ? l->esp : 0);
        fflush(NULL);
        exit(7);
    }
    if (getenv("MOW4MAC_SEH_LOG")) fprintf(stderr, "[mow4mac] SEH: continuing at %#x (esp %#x)\n", target, c->esp);
    TOP = l;
    l->target = target;
    _longjmp(l->jb, 1);
}


// Handler of the dispatcher's own registration record: never asked to do anything (handlers that are host thunks
// are skipped), but give it a meaning in case guest code calls it.
static void nested_handler(CPU *c) { c->eax = 1; c->esp += 4; }  // ExceptionContinueSearch, cdecl
static uint32_t nested_thunk(void) {
    static uint32_t t;
    if (!t) { rt_register_import("mow4mac.dll", "seh_dispatcher_frame", nested_handler); t = rt_thunk("mow4mac.dll", "seh_dispatcher_frame"); }
    return t;
}

// Context x86 offsets: Edi 0x9c Esi 0xa0 Ebx 0xa4 Edx 0xa8 Ecx 0xac Eax 0xb0 Ebp 0xb4 Eip 0xb8 Esp 0xc4.
static void fill_context(CPU *c, uint32_t ctx, uint32_t eip, uint32_t esp) {
    memset(P(ctx), 0, 0x2cc);
    wr32(ctx, 0x10007);
    wr32(ctx + 0x9c, c->edi), wr32(ctx + 0xa0, c->esi), wr32(ctx + 0xa4, c->ebx), wr32(ctx + 0xa8, c->edx);
    wr32(ctx + 0xac, c->ecx), wr32(ctx + 0xb0, c->eax), wr32(ctx + 0xb4, c->ebp), wr32(ctx + 0xb8, eip);
    wr32(ctx + 0xbc, SEL_CS), wr32(ctx + 0xc4, esp), wr32(ctx + 0xc8, SEL_DS);
}

// RaiseException(code, flags, n, args), stdcall; c->esp at the return address.
void seh_raise(CPU *c) {
    uint32_t sp0 = c->esp, ret = rd32(sp0), code = rd32(sp0 + 4), flags = rd32(sp0 + 8), n = rd32(sp0 + 12),
             args = rd32(sp0 + 16);
    if (n > 15) n = 15;
    if (NFLOOR == MAX_FLOORS) { fprintf(stderr, "[mow4mac] SEH: too many nested exceptions\n"); exit(7); }
    FLOOR[NFLOOR++] = sp0;
    uint32_t sp = (sp0 - 0x400) & ~15u, rec = sp, ctx = sp + 0x60, dc = sp + 0x340, disp = sp + 0x350;
    memset(P(rec), 0, 0x50);
    wr32(rec, code), wr32(rec + 4, flags), wr32(rec + 12, ret), wr32(rec + 16, n);
    for (uint32_t k = 0; k < n; k++) wr32(rec + 20 + 4 * k, rd32(args + 4 * k));
    fill_context(c, ctx, ret, sp0 + 4 + 16);
    wr32(dc, 0);
    uint32_t teb = c->fs_base, top = rd32(teb);
    // The dispatcher's own record on top of the chain while a handler runs, as ntdll has it: __CxxFrameHandler3's
    // _UnwindNestedFrames re-links it above the catching frame and _JumpToContinuation pops it.
    wr32(disp, top), wr32(disp + 4, nested_thunk());
    c->esp = sp;
    for (uint32_t r = top; r && r != 0xffffffffu; r = rd32(r)) {
        uint32_t h = rd32(r + 4);
        if (h >= THUNK_BASE) continue;  // a host handler (ICU's imported EH entry points): nothing to do in this pass
        wr32(teb, disp);
        uint32_t d = call_guest(c, h, 4, (uint32_t[]){rec, r, ctx, dc});
        wr32(teb, top);
        if (d == 0) {  // ExceptionContinueExecution
            if (rd32(rec + 4) & NONCONTINUABLE) break;
            NFLOOR--;
            c->esp = sp0;  // the HOST wrapper pops the return address and the 16 argument bytes
            return;
        }
    }
    char t[128];
    type_name(rec, t, sizeof t);
    fprintf(stderr, "[mow4mac] unhandled exception %#x flags %#x (%s) raised from %#x\n", code, flags,
            code == 0xE06D7363 ? t : "not C++", ret);
    rt_fatal(c, "unhandled exception");
    exit(7);
}

// RtlUnwind(TargetFrame, TargetIp, ExceptionRecord, ReturnValue), stdcall.
void seh_unwind(CPU *c) {
    uint32_t sp0 = c->esp, ret = rd32(sp0), target = rd32(sp0 + 4), ip = rd32(sp0 + 8), rec = rd32(sp0 + 12),
             rv = rd32(sp0 + 16);
    if (ip && ip != ret) {
        static int warned;
        if (!warned++) fprintf(stderr, "[mow4mac] RtlUnwind: TargetIp %#x is not the return address %#x (ignored)\n", ip, ret);
    }
    uint32_t sp = (sp0 - 0x400) & ~15u, ctx = sp + 0x60, dc = sp + 0x340;
    if (!rec) {
        rec = sp;
        memset(P(rec), 0, 0x50);
        wr32(rec, 0xC0000027), wr32(rec + 12, ret);  // STATUS_UNWIND
    }
    wr32(rec + 4, rd32(rec + 4) | UNWINDING | (target ? 0 : EXIT_UNWIND));
    fill_context(c, ctx, ret, sp0 + 4 + 16);
    wr32(dc, 0);
    c->esp = sp;
    uint32_t teb = c->fs_base;
    for (uint32_t r = rd32(teb); r && r != 0xffffffffu && r != target; r = rd32(teb)) {
        uint32_t h = rd32(r + 4);
        if (h < THUNK_BASE) call_guest(c, h, 4, (uint32_t[]){rec, r, ctx, dc});
        wr32(teb, rd32(r));
    }
    c->esp = sp0;
    c->eax = rv;
}

// MOW4MAC_SEH_TEST=1: guest try/catch paths of the exe (and one ICU frame), driven through fake objects whose vtables
// point at guest functions or at the host thunks below. Throwers: 0xc40c70 (Xerces MemoryManagerImpl::allocate:
// OutOfMemoryException when operator new, i.e. the global memory manager at 0xfac4f0, returns NULL) and 0xbee120
// (STL: throws std::bad_array_new_length).
//  F_c9997f  try { this->vf1c(a, 0, b) } catch (...) { return 0; }
//  F_ce3827  try { p1 = this->vf5c(); p2 = this->vf5c(); r = this->vf60(p1, p2, 1); delete p2, p1 (Janitors) }
//            catch (OutOfMemoryException &) { throw; } catch (...) { return -1; }
//  F_bf56e7  wstring::_Copy: try { allocate } catch (...) { try { allocate } catch (...) { _Tidy(); throw; } }
//  F_cef875  __DestructExceptionObject: __try { pDtor(obj) } __except (fThrowing) { terminate(); }   (SEH4)
//  0x1807ad50 (icuuc56) a constructor: base ctor, vtable, arg->vf1c(); unwinding runs the base dtor (vtable 0x180ea1e4)
#define T_ALLOC 0xc40c70u
#define T_THROW 0xbee120u
static uint32_t t_made[2], t_dtors[8];
static int t_nmade, t_ndtors, t_terminated;
static jmp_buf t_jb;
static void t_null_alloc(CPU *c) { c->eax = 0; c->esp += 4 + 8; }             // thiscall allocate(size, hint)
static void t_make(CPU *c) { c->eax = t_made[t_nmade++ & 1]; c->esp += 4 + 8; }  // thiscall vf5c(a, b)
static void t_dtor(CPU *c) { if (t_ndtors < 8) t_dtors[t_ndtors++] = c->ecx; c->esp += 4 + 4; }  // deleting dtor
static void t_terminate(CPU *c) { (void)c; t_terminated = 1; _longjmp(t_jb, 1); }  // terminate handler: back to the test
static uint32_t th(const char *name, GuestFn f) { (void)f; return rt_thunk("mow4mac.dll", name); }  // registered once below

static int t_check(const char *where, const char *what, int ok, uint32_t got) {
    fprintf(stderr, "[mow4mac] SEH test [%s] %s: %s (%#x)\n", where, what, ok ? "ok" : "FAILED", got);
    return !ok;
}

// The cases on the calling thread; returns the number of failures. c is restored after each.
static int seh_cases(CPU *c, const char *where, int all) {
    int fails = 0;
    uint32_t B = (c->esp - 0x2000) & ~0xfu, obj = B, vt = B + 0x100, mmo = B + 0x200, mmvt = B + 0x210, p1 = B + 0x300,
             p2 = B + 0x310, pvt = B + 0x320, tob = B + 0x400, tvt = B + 0x410, rec = B + 0x500, ti = B + 0x580,
             xob = B + 0x5c0, mm = 0xfac4f0, saved_mm = rd32(mm), chain = rd32(c->fs_base);
    SehLanding *top = seh_top;
    int nfloor = seh_nfloor;
    memset(P(B), 0, 0x600);
    wr32(mmo, mmvt), wr32(mmvt + 0x10, th("seh_test_null_alloc", t_null_alloc));
    wr32(p1, pvt), wr32(p2, pvt), wr32(pvt, th("seh_test_dtor", t_dtor));
    wr32(tob, tvt), wr32(tvt + 0x1c, T_THROW);
    // a C++ exception record for __DestructExceptionObject: object xob, ThrowInfo ti whose destructor throws
    wr32(rec, 0xE06D7363), wr32(rec + 0x10, 3), wr32(rec + 0x14, 0x19930520), wr32(rec + 0x18, xob), wr32(rec + 0x1c, ti);
    wr32(ti + 4, T_THROW);
    CPU s = *c;
#define CALL(fn, n, ...) (*c = s, c->esp = B - 0x1000, c->ecx = obj, call_guest(c, fn, n, (uint32_t[]){__VA_ARGS__}))
#define SETUP() (wr32(obj, vt), t_nmade = t_ndtors = 0, t_made[0] = p1, t_made[1] = p2, wr32(mm, mmo))
    uint32_t r;

    SETUP(), wr32(vt + 0x1c, T_ALLOC);
    r = CALL(0xc9997f, 3, 16, 1, 1);
    fails += t_check(where, "catch(...) around a Xerces OOM throw: F_c9997f returns 0", r == 0, r);

    SETUP(), wr32(vt + 0x1c, 0xce3827), wr32(vt + 0x5c, th("seh_test_make", t_make)), wr32(vt + 0x60, T_ALLOC);
    r = CALL(0xc9997f, 3, 16, 1, 1);
    fails += t_check(where, "catch(OutOfMemoryException&) { throw; } in F_ce3827, rethrow caught by F_c9997f: returns 0",
                     r == 0, r);
    fails += t_check(where, "  unwinding F_ce3827 ran both Janitor destructors, p2 then p1",
                     t_ndtors == 2 && t_dtors[0] == p2 && t_dtors[1] == p1, t_ndtors);

    SETUP(), wr32(vt + 0x60, T_THROW);
    r = CALL(0xce3827, 3, 1, 2, 3);
    fails += t_check(where, "bad_array_new_length skips catch(OutOfMemoryException&), catch(...) returns -1",
                     r == 0xffffffffu, r);
    fails += t_check(where, "  and ran both destructors", t_ndtors == 2 && t_dtors[0] == p2 && t_dtors[1] == p1, t_ndtors);

    SETUP(), wr32(vt + 0x1c, 0xbf56e7), wr32(obj + 0x10, 5), wr32(obj + 0x14, 7);
    r = CALL(0xc9997f, 3, 0xfffffff0u, 1, 1);
    fails += t_check(where, "throw inside catch(...), nested try in it, inner catch(...) rethrows (F_bf56e7): returns 0",
                     r == 0, r);
    fails += t_check(where, "  the inner catch block ran (_Tidy: size 0, capacity 7)",
                     rd32(obj + 0x10) == 0 && rd32(obj + 0x14) == 7, rd32(obj + 0x10));

    if (all && !getenv("MOW4MAC_SEH_TEST_NOSEH4")) {  // the SEH4 cases need the MOW4MAC_SEH2 landings
        SETUP(), wr32(vt + 0x1c, 0xcef875);
        r = CALL(0xc9997f, 3, rec, 1, 1);  // fThrowing = 0: the filter says EXCEPTION_CONTINUE_SEARCH
        fails += t_check(where, "SEH4 __except filter CONTINUE_SEARCH, then catch(...) in F_c9997f: returns 0", r == 0, r);

        SETUP();
        uint32_t ptd = CALL(0xd3951e, 0, 0), h = rd32(ptd + 0xc);  // __acrt_getptd()->_terminate
        wr32(ptd + 0xc, th("seh_test_terminate", t_terminate));
        t_terminated = 0;
        if (!_setjmp(t_jb)) CALL(0xcef875, 2, rec, 1);  // fThrowing = 1: EXECUTE_HANDLER, the block calls terminate()
        wr32(ptd + 0xc, h);
        seh_top = top, seh_nfloor = nfloor, wr32(c->fs_base, chain);  // the longjmp skipped the guest frames' exits
        fails += t_check(where, "SEH4 __except block of F_cef875 reached (it called terminate)", t_terminated, t_terminated);
    }
    if (all) {
        SETUP(), wr32(vt + 0x1c, 0x1807ad50);
        r = CALL(0xc9997f, 3, tob, 1, 1);
        fails += t_check(where, "throw through an ICU constructor frame, caught by F_c9997f: returns 0", r == 0, r);
        fails += t_check(where, "  ICU's unwind ran the base destructor (vtable 0x180ea1e4)", rd32(obj) == 0x180ea1e4, rd32(obj));
    }
#undef CALL
#undef SETUP
    wr32(mm, saved_mm);
    fails += t_check(where, "fs:[0], landings and dispatch floors restored",
                     rd32(c->fs_base) == chain && seh_top == top && seh_nfloor == nfloor, seh_nfloor);
    *c = s;
    return fails;
}

static void t_noop_thread(CPU *c) { c->eax = 0; c->esp += 4 + 4; }  // unsigned __stdcall start(void *)
static int t_thread_fails = -1;
static void t_thread(CPU *c) {  // unsigned __stdcall start(void *)
    t_thread_fails = seh_cases(c, "thread", 0);
    c->eax = 0;
    c->esp += 4 + 4;
}

void seh_selftest(CPU *c) {
    static int done;
    if (done++ || !getenv("MOW4MAC_SEH_TEST")) return;
    GuestFn fs[] = {t_null_alloc, t_make, t_dtor, t_terminate, t_thread, t_noop_thread};
    const char *ns[] = {"seh_test_null_alloc", "seh_test_make", "seh_test_dtor", "seh_test_terminate", "seh_test_thread",
                        "seh_test_noop_thread"};
    for (int k = 0; k < 6; k++) rt_register_import("mow4mac.dll", ns[k], fs[k]);
    fprintf(stderr, "[mow4mac] SEH test on thread %#x, __isa_available = %u\n", rd32(c->fs_base + 0x24), rd32(0xfedc80));
    int fails = seh_cases(c, "main", 1);
    CPU s = *c;
    c->esp -= 0x100;
    uint32_t idp = s.esp - 0x20, ct = rt_thunk("kernel32.dll", "CreateThread"), wt = rt_thunk("kernel32.dll", "WaitForSingleObject");
    uint32_t h = call_guest(c, ct, 6, (uint32_t[]){0, 0, th("seh_test_thread", t_thread), 0, 0, idp}), id1 = rd32(idp);
    call_guest(c, wt, 2, (uint32_t[]){h, 0xffffffffu});
    fails += t_check("thread", "cases on a second guest thread", t_thread_fails == 0, t_thread_fails);
    // not SEH: thread slots are reused (thread.c) once a thread has exited and its last handle is closed; slots are
    // taken lowest first, so the next thread's id is at most the freed one's
    call_guest(c, rt_thunk("kernel32.dll", "CloseHandle"), 1, (uint32_t[]){h});
    h = call_guest(c, ct, 6, (uint32_t[]){0, 0, th("seh_test_noop_thread", t_noop_thread), 0, 0, idp});
    call_guest(c, wt, 2, (uint32_t[]){h, 0xffffffffu});
    call_guest(c, rt_thunk("kernel32.dll", "CloseHandle"), 1, (uint32_t[]){h});
    fails += t_check("thread", "an exited, closed thread's slot is reused", rd32(idp) <= id1, rd32(idp));
    *c = s;
    fprintf(stderr, "[mow4mac] SEH test: %d failure(s)\n", fails);
}
