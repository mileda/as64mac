"""Static recompiler: x86-64 functions of one module (as64.exe) -> C. Adapted from ~/mow4mac/tools/lift.py (x86-32).

Each guest function becomes `void F_<addr>(CPU *restrict c)`. The 16 GPRs, the XMM registers the function names and
the flags live in C locals and are synced to `c` around every call and at exit (AS64MAC_SYNC=live, the default:
only what changed; full/check: Program.sync_mode, docs/DONE.md "yazmaç senkronu"). Guest address = host address (docs/PLAN.md K1): memory operands are
plain 64-bit pointers, RIP-relative operands become constants, `gs:` is the TEB (c->gs_base).

  python -I tools/lift.py <addr> ...       print the C of these functions
"""
import os
import pickle
import re
import sys
from pathlib import Path

import capstone
from capstone import x86

sys.path.insert(0, str(Path(__file__).parent))
from pe import ALIASES, MILES, build_dir, load  # noqa: E402

GPR = ["rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"]
# capstone register name -> (64-bit local, size in bytes, bit shift)
REG = {}
for _k, _r in enumerate(GPR):
    REG[_r] = (_r, 8, 0)
for _r, _e, _w, _b in zip(GPR[:8], ["eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"],
                          ["ax", "cx", "dx", "bx", "sp", "bp", "si", "di"], ["al", "cl", "dl", "bl", "spl", "bpl", "sil", "dil"]):
    REG[_e], REG[_w], REG[_b] = (_r, 4, 0), (_r, 2, 0), (_r, 1, 0)
for _n in range(8, 16):
    REG[f"r{_n}d"], REG[f"r{_n}w"], REG[f"r{_n}b"] = (f"r{_n}", 4, 0), (f"r{_n}", 2, 0), (f"r{_n}", 1, 0)
for _h, _r in (("ah", "rax"), ("ch", "rcx"), ("dh", "rdx"), ("bh", "rbx")):
    REG[_h] = (_r, 1, 8)

UT = {1: "uint8_t", 2: "uint16_t", 4: "uint32_t", 8: "uint64_t"}
ST = {1: "int8_t", 2: "int16_t", 4: "int32_t", 8: "int64_t"}
WIDE = {1: "uint64_t", 2: "uint64_t", 4: "uint64_t", 8: "unsigned __int128"}
RD = {1: "rd8", 2: "rd16", 4: "rd32", 8: "rd64", 16: "rd128"}
WR = {1: "wr8", 2: "wr16", 4: "wr32", 8: "wr64", 16: "wr128"}
CC = {
    "o": "of", "no": "!of", "b": "cf", "ae": "!cf", "e": "zf", "ne": "!zf",
    "be": "(cf|zf)", "a": "!(cf|zf)", "s": "sf", "ns": "!sf", "p": "pf", "np": "!pf",
    "l": "(sf!=of)", "ge": "(sf==of)", "le": "(zf|(sf!=of))", "g": "(!zf&(sf==of))",
}
GOTO_RE = re.compile(r"goto L_([0-9a-f]+);")
# Imports that resolve to lifted code (other modules, CRT bound to as64.exe by build/crt_alias.c): guest_call already
# finds them in one lookup, so they are not routed through guest_imp.
GUEST_DLLS = ("icu", "vcomp140", "mss64.dll", "api-ms-win-crt-", "vcruntime140", "msvcp140", "ucrtbase")  # mss64: recompiled Miles
IMP_MODULES = ("as64", "icuuc77", "icuin77", "vcomp140", "mss64")  # runtime/rt.c imp_module order (direct import calls)
SAVED = ("rbx", "rbp", "rsi", "rdi", "r12", "r13", "r14", "r15")  # Win64 callee-saved GPRs
_R = "|".join(GPR)
# Assignments to a register local in lifted C: `r = `, `r += ` (any compound), `r++`/`r--`, or `&r` passed to a helper.
WRITE_RE = re.compile(rf"\b({_R})\s*(?:[-+*/%&|^]|<<|>>)?=(?!=)|\b({_R})\s*(?:\+\+|--)|(?:\+\+|--)\s*({_R})\b|&\s*({_R})\b")


def reg_writes(code):
    """GPR locals a lifted C line may assign (over-approximation)."""
    return {g for m in WRITE_RE.finditer(code) for g in m.groups() if g}


# TODO 85 Y1 (docs/review_perf_2026-11-30.md): XMM locals x0-x15 a lifted C line may assign: `x3 = `, `x3.f32[0] = `, `x3.u64[k_] |= `, `&x3`
XN = [f"x{n}" for n in range(16)]
XWRITE_RE = re.compile(r"\b(x1[0-5]|x[0-9])(?:\.\w+(?:\[[^\]]*\])?)?\s*(?:[-+*/%&|^]|<<|>>)?=(?!=)|&\s*(x1[0-5]|x[0-9])\b")
XSAVED = range(6, 16)  # Win64 callee-saved XMM (low 128 bits; ymm upper halves are volatile)
Y1 = os.environ.get("AS64MAC_Y1", "dirty+saved")  # off | dirty | dirty+saved (saved: trusts Win64 xmm6-15 across calls, live mode only)


def xmm_writes(code):
    return {g for m in XWRITE_RE.finditer(code) for g in m.groups() if g}


# x86 prefetch -> __builtin_prefetch(addr, write, locality): AS64 1.2.11+ prefetches in its sensor/actor/interface loops
PREFETCH = {"prefetcht0": (0, 3), "prefetcht1": (0, 2), "prefetcht2": (0, 1), "prefetchnta": (0, 0), "prefetchw": (1, 3)}

class Unsupported(Exception):
    pass


class Program:
    """Whole-image knowledge: decoded instructions, function starts, jump tables (tools/discover.py)."""

    def __init__(self, module="as64"):
        self.module = module
        # docs/TODO.md 5: "full" syncs every GPR around every call; "live" stores only the GPRs assigned since the last
        # sync and, after a call, reloads only the Win64 volatile ones (rax rcx rdx r8-r11; rsp too): the ABI says a
        # callee returns rbx rbp rdi rsi r12-r15 unchanged (call_guest_hb restores them around host callbacks; non-local
        # exits land through seh landings, which reload all). "check" = live's stores, then compares what live trusts
        # (sync_fail logs a mismatch) and reloads everything anyway. XMM is always reloaded in full (open: xmm6-15).
        self.sync_mode = os.environ.get("AS64MAC_SYNC", "live")  # live: the play build since 2026-11-25 (match5/6)
        # Miles (mss64.dll and its providers) has hand-written assembly that breaks the ABI live trusts: MSSMIXER's
        # mix routines return the source/destination pointers in rsi/rdi (0x14a0681bc calls them through a table), so
        # its modules always reload every register after a call.
        if module in ("mss64",) + MILES and "AS64MAC_SYNC" not in os.environ:
            self.sync_mode = "full"
        if self.sync_mode not in ("full", "live", "check"):
            raise ValueError(f"AS64MAC_SYNC={self.sync_mode}: full, live or check")
        # Inline caches (docs/TODO.md "inline cache"): AS64MAC_ICPROF_BUILD=1 lifts every indirect call through
        # guest_call_site (runtime/rt.c counts (site, target) when AS64MAC_ICPROF=<file> is set at run time);
        # AS64MAC_IC=<file> (default tools/icache_sites.txt if it exists, `none` for no caches) gives each listed site
        # direct calls to its profiled hot targets (tools/icache.py writes the file).
        self.ic_profile = os.environ.get("AS64MAC_ICPROF_BUILD") == "1"
        self.ic_targets = {}
        icf = os.environ.get("AS64MAC_IC", str(Path(__file__).parent / "icache_sites.txt"))
        if icf != "none" and os.path.exists(icf) and not self.ic_profile:
            for line in open(icf):
                f = line.split("#", 1)[0].split()
                if f:
                    self.ic_targets[int(f[0], 16)] = [int(t, 16) for t in f[1:]]
        self._lifted = None
        self.img = load(module)
        d = pickle.load(open(build_dir(module) / "discover.pkl", "rb"))
        if d.get("exe") != self.img.stamp():
            raise SystemExit(f"{module}: build/{module}/discover.pkl is from another build of {self.img.path.name}: "
                             f"run tools/discover.py, ehinfo.py and memorder.py {module} first")
        self.insns = d["insns"]
        self.jump_tables = d["jump_tables"]
        self.all_starts = set(d["calls"])
        self.t_lo, self.t_hi = self.img.code_span()  # pe.py: .text, or the Miles DLLs' code sections
        # Direct import calls (runtime/rt.c guest_imp): IAT slot VA -> index k = module index * 2048 + (slot - lowest
        # slot) / 8, the same numbering rt_bind_imports uses. Off in a profile build (every call is counted).
        imps = self.img.imports
        mi = IMP_MODULES.index(module) if module in IMP_MODULES else None
        self.imp_slot = {} if mi is None or not imps or self.ic_profile else \
            {s: mi * 2048 + (s - min(imps)) // 8 for s, (dll, _) in imps.items() if (s - min(imps)) // 8 < 2048
             and not dll.lower().startswith(GUEST_DLLS)}
        # RaiseException can come back with any register changed (a filter's EXCEPTION_CONTINUE_EXECUTION with an edited
        # CONTEXT: runtime/seh.c loads it into CPU), so its direct calls reload every GPR, as full mode does (teftiş k2)
        self.reload_all_imps = {k for s, k in self.imp_slot.items() if imps[s][1] == "RaiseException"}
        self.md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
        self.md.detail = True
        self.table_bytes = set()
        for tbl, tgts in self.jump_tables.values():
            self.table_bytes.update(range(tbl, tbl + 4 * len(tgts)))
        # Memory ordering (tools/memorder.py): AS64MAC_TSO=auto (default) gives the instructions it finds acquire
        # loads and release stores; all does that for every instruction; off for none.
        self.tso_mode = os.environ.get("AS64MAC_TSO", "auto")
        if self.tso_mode not in ("auto", "all", "off"):
            raise ValueError(f"AS64MAC_TSO={self.tso_mode}")
        self._ordered = None
        # where an unwind resumes a function mid-body (tools/ehinfo.py): its owner gets a landing and these labels
        from ehinfo import continuations
        self.conts_of = {}
        for a, owner in continuations(module).items():
            self.conts_of.setdefault(owner, []).append(a)

    def is_lifted(self, a):
        """a is a lifted function of any module (build/fn_table.c, tools/fn_table.py): the inline cache may call it
        directly even from another module (ICU -> as64.exe memcpy, as64.exe -> ICU)."""
        if self._lifted is None:
            fn = build_dir(self.module).parent / "fn_table.c"
            self._lifted = {int(m, 16) for m in re.findall(r"^void F_([0-9a-f]+)\(", open(fn).read(), re.M)} \
                if fn.exists() else set()
        return a in self._lifted

    def is_ordered(self, a):
        if self.tso_mode != "auto":
            return self.tso_mode == "all"
        if self._ordered is None:
            from memorder import ordered_insns
            self._ordered = ordered_insns(self)[1]
        return a in self._ordered

    def is_func(self, a):
        return a in self.all_starts

    def is_noreturn_call(self, a):
        """MSVC x64 puts int3 (or the next function) right after a call that never returns."""
        size, m, o = self.insns[a]
        if m != "call":
            return False
        r = a + size
        if r not in self.insns or self.img.read(r, 1) == b"\xcc" or r in self.all_starts or r in self.table_bytes:
            return True
        while r in self.insns and self.insns[r][1] == "nop":  # nop padding aligning a jump table (icuin77 stripNOPs)
            r += self.insns[r][0]
        return r in self.table_bytes

    def decode(self, addr):
        return next(self.md.disasm(self.img.read(addr, 16), addr, 1))

    def function_body(self, start):
        body, work = set(), [start] + self.conts_of.get(start, [])
        while work:
            a = work.pop()
            while a not in body:
                if a not in self.insns:
                    raise Unsupported(f"undecoded {a:#x}")
                body.add(a)
                size, m, o = self.insns[a]
                if m == "jmp":
                    if a in self.jump_tables:
                        work.extend(self.jump_tables[a][1])
                    elif o.startswith("0x"):
                        t = int(o, 16)
                        if not (self.is_func(t) and t != start):
                            work.append(t)
                    break
                if m.startswith("j") or m in ("loop", "jrcxz", "jecxz"):
                    t = int(o, 16)
                    if not (self.is_func(t) and t != start):
                        work.append(t)
                if m in ("ret", "int3", "ud2", "hlt") or (m == "int" and o == "0x29") or self.is_noreturn_call(a):
                    break
                a += size
        return sorted(body)


class XReg:
    """A stand-in register operand that names a C local (VEX 3-operand forms work on a temporary)."""
    type = x86.X86_OP_REG

    def __init__(self, local, size=16):
        self.local, self.size, self.reg = local, size, None


class FnLifter:
    def __init__(self, prog, start):
        self.p = prog
        self.start = start
        self.lines = []
        self.labels = set()
        self.xmm_used = set()
        self.ymm_used = False
        self.callees = set()

    # ---- operands -------------------------------------------------------------------------
    def reg_name(self, r):
        return self.cur.reg_name(r)

    def addr(self, mem):
        parts = []
        if mem.base == x86.X86_REG_RIP:
            if mem.index:
                raise Unsupported("rip + index")
            v = (self.cur.address + self.cur.size + mem.disp) & 0xFFFFFFFFFFFFFFFF
            e = f"{v:#x}ull"
        else:
            a32 = False  # 0x67 address-size prefix: 32-bit registers, the address wraps at 4 GB
            for r in (mem.base, mem.index):
                if r:
                    n = self.reg_name(r)
                    if n not in REG or REG[n][1] not in (4, 8) or REG[n][2]:
                        raise Unsupported(f"address register {n}")
                    a32 |= REG[n][1] == 4
            if mem.base:
                parts.append(REG[self.reg_name(mem.base)][0])
            if mem.index:
                ix = REG[self.reg_name(mem.index)][0]
                parts.append(f"{ix}*{mem.scale}" if mem.scale != 1 else ix)
            if mem.disp or not parts:
                parts.append(f"{mem.disp & 0xFFFFFFFFFFFFFFFF:#x}ull")
            e = "+".join(parts)
            if a32:
                e = f"(uint32_t)({e})"
        if mem.segment == x86.X86_REG_GS:
            return f"(uint64_t)(c->gs_base+{e})"
        if mem.segment not in (0, x86.X86_REG_DS, x86.X86_REG_SS, x86.X86_REG_ES, x86.X86_REG_CS):
            raise Unsupported("segment")
        return f"(uint64_t)({e})"

    def rd(self, op, size=None):
        size = size or op.size
        if op.type == x86.X86_OP_REG:
            if isinstance(op, XReg):
                raise Unsupported("xreg as gpr")
            n = self.reg_name(op.reg)
            if n not in REG:
                raise Unsupported(f"reg {n}")
            r, sz, sh = REG[n]
            if sh:
                return f"(uint8_t)({r}>>8)"
            return r if size == 8 else f"({UT[size]}){r}"
        if op.type == x86.X86_OP_IMM:
            return f"({UT[size]}){op.imm & ((1 << (8 * size)) - 1):#x}ull"
        if op.type == x86.X86_OP_MEM:
            return f"{RD[size]}{self.order(op, '_acq', size)}({self.addr(op.mem)})"
        raise Unsupported("operand")

    def order(self, op, suffix, size):
        """`suffix` if this integer access needs x86 ordering (Program.is_ordered), else "". rsp-based accesses are
        stack locals and stay plain (rbp is a general register in x64 MSVC code, so it is not exempt)."""
        if size not in (1, 2, 4, 8) or op.mem.base == x86.X86_REG_RSP and op.mem.segment != x86.X86_REG_GS:
            return ""
        return suffix if self.p.is_ordered(self.cur.address) else ""

    def wr(self, op, val, size=None):
        size = size or op.size
        if op.type == x86.X86_OP_REG:
            n = self.reg_name(op.reg)
            if n not in REG:
                raise Unsupported(f"reg {n}")
            r, sz, sh = REG[n]
            if sz == 8:
                self.emit(f"{r} = (uint64_t)({val});")
            elif sz == 4:  # a 32-bit write zeroes the upper half
                self.emit(f"{r} = (uint32_t)({val});")
            elif sz == 2:
                self.emit(f"{r} = ({r} & ~0xffffull) | (uint16_t)({val});")
            else:
                self.emit(f"{r} = ({r} & ~(0xffull<<{sh})) | ((uint64_t)(uint8_t)({val})<<{sh});")
        elif op.type == x86.X86_OP_MEM:
            self.emit(f"{WR[size]}{self.order(op, '_rel', size)}({self.addr(op.mem)}, ({UT[size]})({val}));")
        else:
            raise Unsupported("write operand")

    def emit(self, s):
        self.lines.append("  " + s)

    # ---- flags ----------------------------------------------------------------------------
    def flags_zsp(self, r, size):
        self.emit(f"zf = ({UT[size]}){r} == 0; sf = ((uint64_t)({UT[size]}){r} >> {8 * size - 1}) & 1; pf = parity8({r});")

    def flags_logic(self, r, size):
        self.flags_zsp(r, size)
        self.emit("cf = 0; of = 0;")

    def flags_add(self, a, b, r, size, cin="0"):
        bits = 8 * size
        self.flags_zsp(r, size)
        self.emit(f"cf = (uint8_t)((({WIDE[size]})({UT[size]}){a} + ({UT[size]}){b} + {cin}) >> {bits}); "
                  f"of = (uint8_t)((((uint64_t)~({a} ^ {b}) & (uint64_t)({a} ^ {r})) >> {bits - 1}) & 1);")

    def flags_sub(self, a, b, r, size, bin_="0"):
        bits = 8 * size
        self.flags_zsp(r, size)
        if bin_ == "0":
            self.emit(f"cf = ({UT[size]}){a} < ({UT[size]}){b};")
        else:
            self.emit(f"cf = ({WIDE[size]})({UT[size]}){a} < ({WIDE[size]})({UT[size]}){b} + {bin_};")
        self.emit(f"of = (uint8_t)((((uint64_t)({a} ^ {b}) & (uint64_t)({a} ^ {r})) >> {bits - 1}) & 1);")

    # ---- control flow ---------------------------------------------------------------------
    def sync_out(self):
        self.lines.append(("out",))

    def sync_in(self, call=False):  # call: after a call that returned (the ABI holds), else every register may change
        self.lines.append(("in", call, self.cur.address if call else 0))

    def call_direct(self, target, ret_addr, tail=False):
        if not self.p.t_lo <= target < self.p.t_hi:
            raise Unsupported(f"call outside the module {target:#x}")
        if not tail:
            self.emit(f"rsp -= 8; wr64(rsp, {ret_addr:#x}ull);")
        self.sync_out()
        self.emit(f"F_{target:x}(c);")
        if tail:
            self.emit("return;")
        else:
            self.sync_in(call=True)
        self.callees.add(target)

    def iat_slot(self, op):
        """rt.c IMP index of `call/jmp [rip+disp]` reading an IAT slot, else None."""
        m = op.mem if op.type == x86.X86_OP_MEM else None
        if m is None or m.base != x86.X86_REG_RIP or m.index != x86.X86_REG_INVALID or m.segment != x86.X86_REG_INVALID:
            return None
        return self.p.imp_slot.get((self.cur.address + self.cur.size + m.disp) & 0xFFFFFFFFFFFFFFFF)

    def call_indirect(self, target_expr, ret_addr, tail=False, imp=None):
        self.emit(f"{{ uint64_t t_ = {target_expr};")
        if not tail:
            self.emit(f"rsp -= 8; wr64(rsp, {ret_addr:#x}ull);")
        self.sync_out()
        site = self.cur.address
        # inline cache: direct calls to the site's profiled hot targets (lifted functions of any module: another module's
        # gets a declaration); the rest, and targets that are no longer what the profile saw, go through guest_call. Each
        # branch has its own reload.
        for t in self.p.ic_targets.get(site, ()):
            if not self.p.is_lifted(t):
                continue
            decl = "" if self.p.t_lo <= t < self.p.t_hi else f"void F_{t:x}(CPU *restrict c); "  # another module's
            self.emit(f"if (t_ == {t:#x}ull) {{ {decl}F_{t:x}(c);")
            if not tail:
                self.sync_in(call=True)
            self.emit("} else")
            self.callees.add(t)
        self.emit("{ " + (f"guest_call_site(c, t_, {site:#x}ull);" if self.p.ic_profile else
                          f"guest_imp(c, t_, {imp}u);" if imp is not None else "guest_call(c, t_);"))
        if not tail:
            self.sync_in(call=imp is None or imp not in self.p.reload_all_imps)
        self.emit("} }")
        if tail:
            self.emit("return;")

    def goto(self, t):
        if t not in self.body_set:
            raise Unsupported(f"jump outside body {t:#x}")
        self.labels.add(t)
        return f"goto L_{t:x};"

    # ---- instructions ---------------------------------------------------------------------
    def lift_insn(self, i):
        m = ALIASES.get(i.mnemonic, i.mnemonic)
        ops = i.operands
        prefix = ""
        if m.startswith(("rep ", "repe ", "repne ")):
            prefix, m = m.split(" ", 1)
        if m.startswith("notrack "):
            m = m.split(" ", 1)[1]
        if m.startswith("lock "):
            return self.lift_locked(m.split(" ", 1)[1], ops)
        if m == "xchg" and any(o.type == x86.X86_OP_MEM for o in ops):
            return self.lift_locked(m, ops)

        if m == "pause":  # a spin-wait hint: ARM's yield; the clobber keeps the loop's loads in the loop
            self.emit('__asm__ volatile("yield" ::: "memory");')
            return
        if m in PREFETCH and ops and ops[0].type == x86.X86_OP_MEM:  # ARM's PRFM: a hint, never faults
            try:
                a = self.addr(ops[0].mem)
            except Unsupported:
                return
            rw, loc = PREFETCH[m]
            self.emit(f"__builtin_prefetch((const void *)(uintptr_t)({a}), {rw}, {loc});")
            return
        if m in ("nop", "prefetcht0", "prefetcht1", "prefetcht2", "prefetchnta", "prefetchw", "rdsspq",
                 "endbr64"):
            return  # rdsspq: no CET shadow stack, so it is a NOP and leaves its operand alone
        if m in ("sfence", "lfence", "mfence"):
            self.emit("__atomic_thread_fence(__ATOMIC_SEQ_CST);")
            return
        if m in ("cld", "std"):
            self.emit(f"c->df = {int(m == 'std')};")
            return
        if m in ("movsb", "movsw", "movsd", "movsq", "stosb", "stosw", "stosd", "stosq") and "[rdi]" in i.op_str and "xmm" not in i.op_str:  # SSE movsd shares the name
            return self.string_op(m, prefix)
        if m in ("scasb", "scasw", "scasd", "scasq", "cmpsb", "cmpsw", "cmpsd", "cmpsq") and "[rdi]" in i.op_str and "xmm" not in i.op_str:  # SSE cmpsd too
            return self.scas_op(m, prefix)
        if prefix:
            raise Unsupported(f"{prefix} {m}")
        if m in ("mov", "movabs"):
            self.wr(ops[0], self.rd(ops[1], ops[0].size))
        elif m in ("movzx", "movsx", "movsxd"):
            src = self.rd(ops[1])
            if m != "movzx":
                src = f"(int64_t)({ST[ops[1].size]}){src}"
            self.wr(ops[0], src)
        elif m == "lea":
            self.wr(ops[0], self.addr(ops[1].mem))
        elif m == "push":
            v = self.rd(ops[0], 8) if ops[0].type != x86.X86_OP_IMM else f"{ops[0].imm & 0xFFFFFFFFFFFFFFFF:#x}ull"
            self.emit(f"{{ uint64_t v_ = {v}; rsp -= 8; wr64(rsp, v_); }}")
        elif m == "pop":
            self.emit("{ uint64_t v_ = rd64(rsp); rsp += 8;")
            self.wr(ops[0], "v_")
            self.emit("}")
        elif m in ("add", "sub", "adc", "sbb", "cmp"):
            sz = ops[0].size
            self.emit(f"{{ {UT[sz]} a_ = {self.rd(ops[0])}, b_ = {self.rd(ops[1], sz)};")
            if m in ("add", "adc"):
                cin = "cf" if m == "adc" else "0"
                self.emit(f"{UT[sz]} r_ = a_ + b_ + {cin};")
                self.flags_add("a_", "b_", "r_", sz, cin)
            else:
                bi = "cf" if m == "sbb" else "0"
                self.emit(f"{UT[sz]} r_ = a_ - b_ - {bi};")
                self.flags_sub("a_", "b_", "r_", sz, bi)
            if m != "cmp":
                self.wr(ops[0], "r_")
            self.emit("}")
        elif m in ("and", "or", "xor", "test"):
            sz = ops[0].size
            o = {"and": "&", "test": "&", "or": "|", "xor": "^"}[m]
            if m == "xor" and ops[0].type == ops[1].type == x86.X86_OP_REG and ops[0].reg == ops[1].reg:
                self.emit(f"{{ {UT[sz]} r_ = 0;")
            else:
                self.emit(f"{{ {UT[sz]} r_ = {self.rd(ops[0])} {o} {self.rd(ops[1], sz)};")
            self.flags_logic("r_", sz)
            if m != "test":
                self.wr(ops[0], "r_")
            self.emit("}")
        elif m in ("inc", "dec"):
            sz = ops[0].size
            self.emit(f"{{ {UT[sz]} a_ = {self.rd(ops[0])}, b_ = 1, r_ = a_ {'+' if m == 'inc' else '-'} 1; uint8_t scf_ = cf;")
            (self.flags_add if m == "inc" else self.flags_sub)("a_", "b_", "r_", sz)
            self.emit("cf = scf_;")
            self.wr(ops[0], "r_")
            self.emit("}")
        elif m == "neg":
            sz = ops[0].size
            self.emit(f"{{ {UT[sz]} a_ = 0, b_ = {self.rd(ops[0])}, r_ = a_ - b_;")
            self.flags_sub("a_", "b_", "r_", sz)
            self.wr(ops[0], "r_")
            self.emit("}")
        elif m == "not":
            self.wr(ops[0], f"~{self.rd(ops[0])}")
        elif m in ("shl", "sal", "shr", "sar", "rol", "ror"):
            self.lift_shift(m, ops)
        elif m in ("rcl", "rcr"):
            sz = ops[0].size
            bits = 8 * sz
            cnt = self.rd(ops[1], 1) if len(ops) > 1 else "1"
            mask = 63 if sz == 8 else 31
            if sz == 4 and ops[0].type == x86.X86_OP_REG:  # a 32-bit destination register is zero-extended even for count 0
                self.wr(ops[0], self.rd(ops[0]))
            self.emit(f"{{ unsigned k_ = (({cnt}) & {mask}) % {bits + 1}; if (k_) {{ unsigned __int128 a_ = {self.rd(ops[0])}, "
                      f"t_ = ((unsigned __int128)cf << {bits}) | a_, w_ = ((unsigned __int128)1 << {bits + 1}) - 1;")
            if m == "rcl":
                self.emit(f"t_ = ((t_ << k_) | (t_ >> ({bits + 1} - k_))) & w_; cf = (t_ >> {bits}) & 1; of = ((t_ >> {bits - 1}) & 1) ^ cf;")
            else:
                self.emit(f"of = ((a_ >> {bits - 1}) & 1) ^ cf; t_ = ((t_ >> k_) | (t_ << ({bits + 1} - k_))) & w_; cf = (t_ >> {bits}) & 1;")
            self.wr(ops[0], f"({UT[sz]})t_")
            self.emit("} }")
        elif m in ("shld", "shrd"):
            sz = ops[0].size
            bits = 8 * sz
            if sz == 2:
                raise Unsupported("shld/shrd 16")
            cnt = self.rd(ops[2], 1) if ops[2].type != x86.X86_OP_REG or self.reg_name(ops[2].reg) != "cl" else "(uint8_t)rcx"
            if sz == 4 and ops[0].type == x86.X86_OP_REG:  # a 32-bit destination register is zero-extended even for count 0
                self.wr(ops[0], self.rd(ops[0]))
            self.emit(f"{{ unsigned n_ = ({cnt}) & {63 if sz == 8 else 31}; if (n_) {{ {UT[sz]} a_ = {self.rd(ops[0])}, b_ = {self.rd(ops[1])}, r_;")
            if m == "shld":
                self.emit(f"r_ = (a_ << n_) | (b_ >> ({bits} - n_)); cf = (a_ >> ({bits} - n_)) & 1;")
            else:
                self.emit(f"r_ = (a_ >> n_) | (b_ << ({bits} - n_)); cf = (a_ >> (n_ - 1)) & 1;")
            self.flags_zsp("r_", sz)
            self.emit(f"of = ((r_ ^ a_) >> {bits - 1}) & 1;")
            self.wr(ops[0], "r_")
            self.emit("} }")
        elif m == "imul":
            if len(ops) == 1:
                sz = ops[0].size
                if sz == 8:
                    self.emit(f"{{ __int128 r_ = (__int128)(int64_t)rax * (int64_t){self.rd(ops[0])}; rax = (uint64_t)r_; rdx = (uint64_t)(r_ >> 64); cf = of = r_ != (int64_t)r_; sf = rax >> 63; }}")
                elif sz == 4:
                    self.emit(f"{{ int64_t r_ = (int64_t)(int32_t)rax * (int32_t){self.rd(ops[0])}; rax = (uint32_t)r_; rdx = (uint32_t)((uint64_t)r_ >> 32); cf = of = r_ != (int32_t)r_; sf = (rax >> 31) & 1; }}")
                else:
                    raise Unsupported("imul r/m8/16")
            else:
                a, b = (ops[0], ops[1]) if len(ops) == 2 else (ops[1], ops[2])
                sz = ops[0].size
                self.emit(f"{{ __int128 r_ = (__int128)({ST[sz]}){self.rd(a, sz)} * ({ST[sz]}){self.rd(b, sz)}; cf = of = r_ != ({ST[sz]})r_; sf = ({ST[sz]})r_ < 0;")  # SF: undefined in the SDM, the sign of the result on real CPUs
                self.wr(ops[0], "r_")
                self.emit("}")
        elif m == "mul":
            sz = ops[0].size
            if sz == 8:
                self.emit(f"{{ unsigned __int128 r_ = (unsigned __int128)rax * {self.rd(ops[0])}; rax = (uint64_t)r_; rdx = (uint64_t)(r_ >> 64); cf = of = rdx != 0; }}")
            elif sz == 4:
                self.emit(f"{{ uint64_t r_ = (uint64_t)(uint32_t)rax * {self.rd(ops[0])}; rax = (uint32_t)r_; rdx = (uint32_t)(r_ >> 32); cf = of = rdx != 0; }}")
            else:
                raise Unsupported("mul r/m8/16")
        elif m in ("div", "idiv"):
            sz = ops[0].size
            if sz == 8:
                if m == "div":
                    self.emit(f"{{ unsigned __int128 n_ = ((unsigned __int128)rdx << 64) | rax; uint64_t d_ = {self.rd(ops[0])}; if (!d_ || (n_ / d_) >> 64) guest_div_fault(c, {i.address:#x}ull); rax = (uint64_t)(n_ / d_); rdx = (uint64_t)(n_ % d_); }}")
                else:
                    self.emit(f"{{ __int128 n_ = (__int128)(((unsigned __int128)rdx << 64) | rax); int64_t d_ = (int64_t){self.rd(ops[0])}; if (!d_ || (d_ == -1 && n_ == ((__int128)INT64_MIN))) guest_div_fault(c, {i.address:#x}ull); __int128 q_ = n_ / d_; if (q_ != (int64_t)q_) guest_div_fault(c, {i.address:#x}ull); rax = (uint64_t)(int64_t)q_; rdx = (uint64_t)(int64_t)(n_ % d_); }}")
            elif sz == 4:
                if m == "div":
                    self.emit(f"{{ uint64_t n_ = ((uint64_t)(uint32_t)rdx << 32) | (uint32_t)rax; uint32_t d_ = {self.rd(ops[0])}; if (!d_ || (n_ / d_) >> 32) guest_div_fault(c, {i.address:#x}ull); rax = (uint32_t)(n_ / d_); rdx = (uint32_t)(n_ % d_); }}")
                else:
                    self.emit(f"{{ int64_t n_ = (int64_t)(((uint64_t)(uint32_t)rdx << 32) | (uint32_t)rax); int32_t d_ = (int32_t){self.rd(ops[0])}; if (!d_ || (d_ == -1 && n_ == INT64_MIN)) guest_div_fault(c, {i.address:#x}ull); int64_t q_ = n_ / d_; if (q_ != (int32_t)q_) guest_div_fault(c, {i.address:#x}ull); rax = (uint32_t)(int32_t)q_; rdx = (uint32_t)(int32_t)(n_ % d_); }}")
            else:
                raise Unsupported("div r/m8/16")
        elif m == "cdq":
            self.emit("rdx = (uint32_t)((int32_t)rax >> 31);")
        elif m == "cqo":
            self.emit("rdx = (uint64_t)((int64_t)rax >> 63);")
        elif m == "cdqe":
            self.emit("rax = (uint64_t)(int64_t)(int32_t)rax;")
        elif m == "cwde":
            self.emit("rax = (uint32_t)(int32_t)(int16_t)rax;")
        elif m == "cbw":
            self.emit("rax = (rax & ~0xffffull) | (uint16_t)(int16_t)(int8_t)rax;")
        elif m == "cwd":
            self.emit("rdx = (rdx & ~0xffffull) | (uint16_t)((int16_t)rax >> 15);")
        elif m == "xchg":
            self.emit(f"{{ {UT[ops[0].size]} a_ = {self.rd(ops[0])}, b_ = {self.rd(ops[1])};")
            self.wr(ops[0], "b_")
            self.wr(ops[1], "a_")
            self.emit("}")
        elif m == "xadd":
            sz = ops[0].size
            self.emit(f"{{ {UT[sz]} a_ = {self.rd(ops[0])}, b_ = {self.rd(ops[1])}, r_ = a_ + b_;")
            self.flags_add("a_", "b_", "r_", sz)
            self.wr(ops[1], "a_")
            self.wr(ops[0], "r_")
            self.emit("}")
        elif m == "cmpxchg":
            sz = ops[0].size
            self.emit(f"{{ {UT[sz]} a_ = ({UT[sz]})rax, b_ = {self.rd(ops[0])}, r_ = a_ - b_;")
            self.flags_sub("a_", "b_", "r_", sz)
            self.emit("if (zf) {")
            self.wr(ops[0], self.rd(ops[1]))
            self.emit("} else {")
            self.wr(gpr_op(self, "rax", sz), "b_")
            self.emit("} }")
        elif m == "xgetbv":  # XCR0 = x87 | SSE | AVX state (docs/PLAN.md K7: the CPU we report has AVX2 and FMA3)
            self.emit("rax = 7; rdx = 0;")
        elif m == "cpuid":
            self.emit("{ uint32_t a_, b_, c_, d_; cpuid_fixed((uint32_t)rax, (uint32_t)rcx, &a_, &b_, &c_, &d_); rax = a_; rbx = b_; rcx = c_; rdx = d_; }")
        elif m == "rdtsc":
            # shortcut: a 1 GHz counter (the arm64 generic timer scaled to ns), not the CPU's real TSC rate; vcomp140
            # (spin-wait timing, TODO 62) and as64's eSlowScope copies use it, and AS64 calibrates those against QPC
            # (calibrateSlowScopes); upgrade if code ever assumes a TSC rate without measuring it
            self.emit("{ uint64_t t_, f_; __asm__ volatile(\"mrs %0, cntvct_el0\\n mrs %1, cntfrq_el0\" : \"=r\"(t_), \"=r\"(f_)); "
                      "t_ = (uint64_t)((unsigned __int128)t_ * 1000000000u / f_); rax = (uint32_t)t_; rdx = t_ >> 32; }")
        elif m == "bswap":
            self.wr(ops[0], f"__builtin_bswap{8 * ops[0].size}({self.rd(ops[0])})")
        elif m in ("bsr", "bsf"):
            sz = ops[1].size
            self.emit(f"{{ uint64_t s_ = {self.rd(ops[1])}; zf = s_ == 0; if (s_) {{")
            self.wr(ops[0], f"{8 * sz - 1} - __builtin_clzll(s_) + {64 - 8 * sz}" if m == "bsr" else "__builtin_ctzll(s_)")
            self.emit("} }")
        elif m in ("tzcnt", "lzcnt", "popcnt"):
            sz = ops[1].size
            bits = 8 * sz
            self.emit(f"{{ uint64_t s_ = {self.rd(ops[1])}; uint64_t r_ = ")
            if m == "tzcnt":
                self.emit(f"s_ ? (uint64_t)__builtin_ctzll(s_) : {bits}; cf = s_ == 0;")
            elif m == "lzcnt":
                self.emit(f"s_ ? (uint64_t)(__builtin_clzll(s_) - {64 - bits}) : {bits}; cf = s_ == 0;")
            else:
                self.emit("(uint64_t)__builtin_popcountll(s_); cf = 0; of = 0; sf = 0; pf = 0;")
            self.emit("zf = r_ == 0;" if m != "popcnt" else "zf = s_ == 0;")
            self.wr(ops[0], "r_")
            self.emit("}")
        elif m in ("bt", "btr", "bts", "btc"):
            sz = ops[0].size
            bits = 8 * sz
            upd = {"btr": "v_ & ~(1ull << b_)", "bts": "v_ | (1ull << b_)", "btc": "v_ ^ (1ull << b_)"}.get(m)
            if ops[0].type == x86.X86_OP_REG or ops[1].type == x86.X86_OP_IMM:
                if ops[0].type == x86.X86_OP_MEM:
                    a = self.addr(ops[0].mem)
                    self.emit(f"{{ uint64_t p_ = {a}; unsigned b_ = {ops[1].imm % bits}; {UT[sz]} v_ = {RD[sz]}(p_); cf = (v_ >> b_) & 1;"
                              + (f" {WR[sz]}(p_, ({UT[sz]})({upd}));" if upd else "") + " }")
                else:
                    self.emit(f"{{ unsigned b_ = {self.rd(ops[1], 1)} & {bits - 1}; {UT[sz]} v_ = {self.rd(ops[0])}; cf = (v_ >> b_) & 1;")
                    if upd:
                        self.wr(ops[0], upd)
                    self.emit("}")
            else:  # bit string in memory: the register index may address past the operand
                a = self.addr(ops[0].mem)
                self.emit(f"{{ int64_t i_ = ({ST[sz]}){self.rd(ops[1])}; uint64_t p_ = {a} + (uint64_t)((i_ >> {bits.bit_length() - 1}) * {sz}); unsigned b_ = i_ & {bits - 1};")
                self.emit(f"{UT[sz]} v_ = {RD[sz]}(p_); cf = (v_ >> b_) & 1;" + (f" {WR[sz]}(p_, ({UT[sz]})({upd}));" if upd else "") + " }")
        elif m.startswith("set") and m[3:] in CC:
            self.wr(ops[0], CC[m[3:]])
        elif m.startswith("cmov") and m[4:] in CC:
            if ops[0].size == 4:  # a 32-bit cmov zero-extends its destination even when the condition is false
                r = REG[self.reg_name(ops[0].reg)][0]
                self.emit(f"{r} = (uint32_t)({CC[m[4:]]} ? {self.rd(ops[1])} : (uint32_t){r});")
            else:
                self.emit(f"if ({CC[m[4:]]}) {{")
                self.wr(ops[0], self.rd(ops[1]))
                self.emit("}")
        elif m == "pushfq":
            self.emit("{ uint64_t v_ = cf | 2 | (pf<<2) | (zf<<6) | (sf<<7) | 0x200 | ((uint64_t)c->df<<10) | (of<<11); rsp -= 8; wr64(rsp, v_); }")
        elif m == "popfq":
            self.emit("{ uint64_t v_ = rd64(rsp); rsp += 8; cf = v_ & 1; pf = (v_>>2)&1; zf = (v_>>6)&1; sf = (v_>>7)&1; c->df = (v_>>10)&1; of = (v_>>11)&1; }")
        elif m == "lahf":
            self.emit("rax = (rax & ~0xff00ull) | ((uint64_t)((sf<<7)|(zf<<6)|(pf<<2)|2|cf) << 8);")
        elif m == "sahf":
            self.emit("{ uint64_t h_ = rax >> 8; sf = (h_>>7)&1; zf = (h_>>6)&1; pf = (h_>>2)&1; cf = h_&1; }")
        elif m == "leave":
            self.emit("rsp = rbp; rbp = rd64(rsp); rsp += 8;")
        elif m in ("shlx", "shrx", "sarx"):
            sz = ops[0].size
            n = f"({self.rd(ops[2])} & {8 * sz - 1})"
            v = {"shlx": f"{self.rd(ops[1])} << {n}", "shrx": f"{self.rd(ops[1])} >> {n}",
                 "sarx": f"({ST[sz]}){self.rd(ops[1])} >> {n}"}[m]
            self.wr(ops[0], v)
        elif m == "bzhi":  # dst = src with bits [index..] cleared, index = src2[7:0]; CF: index past the operand (AS64 1.2.2 libdeflate)
            sz = ops[0].size
            bits = 8 * sz
            self.emit(f"{{ unsigned n_ = {self.rd(ops[2])} & 0xff; uint64_t s_ = {self.rd(ops[1])}; uint64_t r_ = n_ < {bits} ? s_ & ((1ull << n_) - 1) : s_;")
            self.emit(f"cf = n_ > {bits - 1}; of = 0; zf = ({UT[sz]})r_ == 0; sf = (r_ >> {bits - 1}) & 1;")
            self.wr(ops[0], "r_")
            self.emit("}")
        elif m == "jmp":
            self.lift_jmp(i)
        elif m.startswith("j") and m[1:] in CC:
            t = ops[0].imm
            if self.p.is_func(t) and t != self.start:  # conditional tail call
                self.emit(f"if ({CC[m[1:]]}) {{")
                self.call_direct(t, 0, tail=True)
                self.emit("}")
            else:
                self.emit(f"if ({CC[m[1:]]}) {self.goto(t)}")
        elif m in ("jrcxz", "jecxz"):
            self.emit(f"if (({'rcx' if m == 'jrcxz' else '(uint32_t)rcx'}) == 0) {self.goto(ops[0].imm)}")
        elif m == "call":
            op = ops[0]
            ret = i.address + i.size
            if op.type == x86.X86_OP_IMM:
                self.call_direct(op.imm, ret)
            else:
                self.call_indirect(self.rd(op, 8), ret, imp=self.iat_slot(op))
        elif m == "ret":
            n = ops[0].imm if ops else 0
            self.emit(f"rsp += {8 + n};")
            self.sync_out()
            self.emit("return;")
        elif m == "int" and i.op_str == "0x29":
            self.sync_out()
            self.emit(f"guest_fastfail(c, {i.address:#x}ull); return;")
        elif m in ("int3", "ud2", "hlt", "int"):
            self.sync_out()
            self.emit(f"guest_unimpl(c, {i.address:#x}ull, \"{m}\"); return;")
        elif m.startswith("f") or m == "wait":
            self.lift_x87(i, m, ops)
        elif m == "emms" or any(o.type == x86.X86_OP_REG and self.reg_name(o.reg).startswith("mm") for o in ops):
            self.lift_mmx(i, m, ops)
        else:
            self.lift_sse(i, m, ops)

    def lift_shift(self, m, ops):
        sz = ops[0].size
        bits = 8 * sz
        cnt = self.rd(ops[1], 1) if len(ops) > 1 else "1"
        if sz == 4 and ops[0].type == x86.X86_OP_REG:  # a 32-bit destination register is zero-extended even for count 0
            self.wr(ops[0], self.rd(ops[0]))
        self.emit(f"{{ unsigned n_ = ({cnt}) & {63 if sz == 8 else 31}; if (n_) {{ {UT[sz]} a_ = {self.rd(ops[0])}, r_;")
        if m in ("shl", "sal"):
            self.emit(f"r_ = ({UT[sz]})((uint64_t)a_ << n_); cf = n_ <= {bits} ? (uint8_t)(((uint64_t)a_ >> ({bits} - n_)) & 1) : 0;"
                      f" of = (uint8_t)(((r_ >> {bits - 1}) & 1) ^ cf);") if sz < 8 else \
                self.emit("r_ = a_ << n_; cf = (a_ >> (64 - n_)) & 1; of = (uint8_t)(((r_ >> 63) & 1) ^ cf);")
        elif m == "shr":
            self.emit(f"r_ = ({UT[sz]})((uint64_t)a_ >> n_); cf = ((uint64_t)a_ >> (n_ - 1)) & 1; of = (a_ >> {bits - 1}) & 1;")
        elif m == "sar":
            self.emit(f"r_ = ({UT[sz]})(({ST[sz]})a_ >> (n_ > {bits - 1} ? {bits - 1} : n_)); "
                      f"cf = ((int64_t)({ST[sz]})a_ >> (n_ > 63 ? 63 : n_ - 1)) & 1; of = 0;")
        elif m == "rol":
            self.emit(f"unsigned k_ = n_ % {bits}; r_ = ({UT[sz]})((a_ << k_) | (a_ >> (({bits} - k_) % {bits}))); cf = r_ & 1; of = (uint8_t)(((r_ >> {bits - 1}) & 1) ^ cf);")
        elif m == "ror":
            self.emit(f"unsigned k_ = n_ % {bits}; r_ = ({UT[sz]})((a_ >> k_) | (a_ << (({bits} - k_) % {bits}))); cf = (r_ >> {bits - 1}) & 1; of = (uint8_t)(cf ^ ((r_ >> {bits - 2}) & 1));")
        if m in ("shl", "sal", "shr", "sar"):
            self.flags_zsp("r_", sz)
        self.wr(ops[0], "r_")
        self.emit("} }")

    def lift_locked(self, m, ops):
        """Locked read-modify-write on memory (cpu.h lk_* helpers)."""
        mem = ops[0] if ops[0].type == x86.X86_OP_MEM else ops[1]
        sz = mem.size
        a = self.addr(mem.mem)
        n = 8 * sz
        if m == "xchg":
            reg = ops[1] if mem is ops[0] else ops[0]
            self.wr(reg, f"lk_xchg{n}({a}, {self.rd(reg)})")
        elif m == "xadd":
            self.emit(f"{{ {UT[sz]} b_ = {self.rd(ops[1])}, a_ = lk_add{n}({a}, b_), r_ = a_ + b_;")
            self.flags_add("a_", "b_", "r_", sz)
            self.wr(ops[1], "a_")
            self.emit("}")
        elif m == "cmpxchg":
            self.emit(f"{{ {UT[sz]} a_ = ({UT[sz]})rax, b_ = lk_cas{n}({a}, a_, {self.rd(ops[1])}), r_ = a_ - b_;")
            self.flags_sub("a_", "b_", "r_", sz)
            self.emit("if (!zf) {")
            self.wr(gpr_op(self, "rax", sz), "b_")
            self.emit("} }")
        elif m == "cmpxchg16b":
            self.emit(f"{{ unsigned __int128 e_ = ((unsigned __int128)rdx << 64) | rax, m_ = lk_cas128({a}, e_, ((unsigned __int128)rcx << 64) | rbx);"
                      " zf = m_ == e_; rax = (uint64_t)m_; rdx = (uint64_t)(m_ >> 64); }")
        elif m in ("add", "sub", "inc", "dec", "and", "or", "xor"):
            b = "1" if m in ("inc", "dec") else self.rd(ops[1], sz)
            fn = {"inc": "add", "dec": "sub"}.get(m, m)
            o = {"add": "+", "sub": "-", "and": "&", "or": "|", "xor": "^"}[fn]
            self.emit(f"{{ {UT[sz]} b_ = {b}, a_ = lk_{fn}{n}({a}, b_), r_ = a_ {o} b_; uint8_t scf_ = cf;")
            if fn in ("and", "or", "xor"):
                self.flags_logic("r_", sz)
            else:
                (self.flags_add if fn == "add" else self.flags_sub)("a_", "b_", "r_", sz)
            if m in ("inc", "dec"):
                self.emit("cf = scf_;")
            self.emit("}")
        elif m in ("bts", "btr", "btc"):
            if ops[1].type != x86.X86_OP_IMM:
                raise Unsupported(f"lock {m} reg")
            bit = ops[1].imm % n
            fn = {"bts": "or", "btr": "and", "btc": "xor"}[m]
            mask = f"(({UT[sz]})1 << {bit})"
            self.emit(f"cf = (lk_{fn}{n}({a}, {'~' if m == 'btr' else ''}{mask}) >> {bit}) & 1;")
        else:
            raise Unsupported(f"lock {m}")

    def string_op(self, m, prefix):
        sz = {"b": 1, "w": 2, "d": 4, "q": 8}[m[-1]]
        kind = m[:-1]
        if prefix == "rep":
            self.emit({"movs": f"rep_movs(&rsi, &rdi, &rcx, {sz}, c->df);",
                       "stos": f"rep_stos(&rdi, &rcx, rax, {sz}, c->df);"}[kind])
        elif prefix:
            raise Unsupported(prefix + " " + m)
        else:
            st = f"(c->df ? -{sz}ll : {sz}ll)"
            self.emit({"movs": f"{WR[sz]}(rdi, {RD[sz]}(rsi)); rsi += {st}; rdi += {st};",
                       "stos": f"{WR[sz]}(rdi, ({UT[sz]})rax); rdi += {st};"}[kind])

    def scas_op(self, m, prefix):
        sz = {"b": 1, "w": 2, "d": 4, "q": 8}[m[-1]]
        cmps = m.startswith("cmps")
        a = f"{RD[sz]}(rsi)" if cmps else f"({UT[sz]})rax"
        step = f"(c->df ? -{sz}ll : {sz}ll)"
        one = (f"{{ {UT[sz]} a_ = {a}, b_ = {RD[sz]}(rdi), r_ = a_ - b_;", ("rsi += " + step + "; " if cmps else "") + f"rdi += {step}; }}")
        if not prefix:
            self.emit(one[0]); self.flags_sub("a_", "b_", "r_", sz); self.emit(one[1])
            return
        stop = "zf" if prefix == "repne" else "!zf"
        self.emit("while (rcx) { rcx--;")
        self.emit(one[0]); self.flags_sub("a_", "b_", "r_", sz); self.emit(one[1])
        self.emit(f"if ({stop}) break; }}")

    def lift_jmp(self, i):
        op = i.operands[0]
        if op.type == x86.X86_OP_IMM:
            t = op.imm
            if self.p.is_func(t) and t != self.start:
                self.call_direct(t, 0, tail=True)
            else:
                self.emit(self.goto(t))
        elif i.address in self.p.jump_tables:
            tbl, tgts = self.p.jump_tables[i.address]
            r = self.rd(op, 8)
            self.emit(f"switch ({r}) {{")
            for t in sorted(set(tgts)):
                self.emit(f"case {t:#x}ull: {self.goto(t)}")
            self.emit(f"default: break; }} guest_unimpl(c, {i.address:#x}ull, \"switch target\"); return;")
        else:
            self.call_indirect(self.rd(op, 8), 0, tail=True, imp=self.iat_slot(op))

    # ---- x87: fmod's fprem and setjmp/longjmp's control word in as64.exe; the Miles MP3 decoder's hand-written
    # synthesis/IMDCT (mss64mp3.asi). The stack is doubles: Windows x64 runs the x87 at 53-bit precision (control word
    # 0x27F, runtime/proc.h START_FPU_CW), so each operation rounds as a double operation does.
    # shortcut: no 15-bit exponent range (an intermediate beyond double's range is inf/denormal here, finite on x87) and
    # no precision/rounding control changes (fldcw is stored, not applied); upgrade if a lifted function sets the
    # control word before arithmetic or works near double's range (the MP3 decoder does neither)
    X87_ARITH = {0: "{a} + {b}", 1: "{a} * {b}", 4: "{a} - {b}", 5: "{b} - {a}", 6: "{a} / {b}", 7: "{b} / {a}"}

    def x87_opcode(self, i):
        """(opcode byte D8-DF, modrm) of an x87 instruction, past its prefixes."""
        b = bytes(i.bytes)
        k = next(n for n, x in enumerate(b) if 0xD8 <= x <= 0xDF)
        return b[k], b[k + 1]

    def x87_arith(self, i):
        """D8/DC/DE arithmetic by encoding (Intel SDM): D8 st0 op= m32/st(k); DC st0 op= m64, or st(k) op= st0 with
        fsub/fsubr and fdiv/fdivr swapped in the register form; DE that, then pop. True if handled."""
        op, rm = self.x87_opcode(i)
        reg, k = (rm >> 3) & 7, rm & 7
        if op not in (0xD8, 0xDC, 0xDE) or reg not in self.X87_ARITH or (op == 0xDE and rm < 0xC0):
            return False
        if rm < 0xC0:  # st0 op= memory
            mem = f"(double)rdf32({self.addr(i.operands[0].mem)})" if op == 0xD8 else f"rdf64({self.addr(i.operands[0].mem)})"
            self.emit(f"ST(0) = {self.X87_ARITH[reg].format(a='ST(0)', b=mem)};")
        elif op == 0xD8:
            self.emit(f"ST(0) = {self.X87_ARITH[reg].format(a='ST(0)', b=f'ST({k})')};")
        else:  # DC/DE register form: destination st(k); /4 is fsubr (st0 - stk), /5 fsub, /6 fdivr, /7 fdiv
            r = {0: 0, 1: 1, 4: 5, 5: 4, 6: 7, 7: 6}[reg]
            self.emit(f"ST({k}) = {self.X87_ARITH[r].format(a=f'ST({k})', b='ST(0)')};" + (" st_pop(c);" if op == 0xDE else ""))
        return True

    # ---- MMX: the Miles MP3 decoder's float -> 16-bit PCM output (cvtps2pi, packssdw, movd, emms).
    # shortcut: mm0-7 are their own registers (c->mm), not aliased to the x87 stack's mantissas, and MMX instructions
    # don't touch the x87 tag/TOP; upgrade if lifted code mixes x87 values and MMX in one register (the decoder empties
    # with emms between them)
    def lift_mmx(self, i, m, ops):
        def mm(o):
            return f"c->mm[{self.reg_name(o.reg)[2:]}]"
        if m == "emms":
            return
        if m == "cvtps2pi" and ops[1].type == x86.X86_OP_REG:  # two low floats -> int32 by MXCSR rounding
            x = self.xmm(ops[1])
            self.emit(f"{mm(ops[0])} = (uint64_t)cvt_f32_i32({x}.f32[0], c->mxcsr) | (uint64_t)cvt_f32_i32({x}.f32[1], c->mxcsr) << 32;")
        elif m == "packssdw" and all(o.type == x86.X86_OP_REG for o in ops):  # dst, src: 2 + 2 int32 -> 4 saturated int16
            d, src = mm(ops[0]), mm(ops[1])
            self.emit(f"{{ uint64_t a_ = {d}, b_ = {src}; {d} = (uint64_t)(uint16_t)sat16((int32_t)a_) | (uint64_t)(uint16_t)sat16((int32_t)(a_ >> 32)) << 16"
                      f" | (uint64_t)(uint16_t)sat16((int32_t)b_) << 32 | (uint64_t)(uint16_t)sat16((int32_t)(b_ >> 32)) << 48; }}")
        elif m == "movd" and ops[1].type == x86.X86_OP_REG and self.reg_name(ops[1].reg).startswith("mm"):  # r/m32 <- mm
            self.wr(ops[0], f"(uint32_t){mm(ops[1])}", 4)
        elif m == "movd":  # mm <- r/m32, zero-extended
            self.emit(f"{mm(ops[0])} = (uint32_t){self.rd(ops[1], 4)};")
        elif m == "movq" and ops[0].type == x86.X86_OP_REG and self.reg_name(ops[0].reg).startswith("mm"):  # mm <- mm/m64
            self.emit(f"{mm(ops[0])} = {mm(ops[1]) if ops[1].type == x86.X86_OP_REG else self.rd(ops[1], 8)};")
        elif m == "movq" and ops[0].type == x86.X86_OP_MEM:  # m64 <- mm
            self.wr(ops[0], mm(ops[1]), 8)
        elif m in ("psrad", "psraw") and ops[1].type == x86.X86_OP_IMM:  # arithmetic shift of each dword / word (count >
            # the lane width fills with the sign: clamp to width - 1)
            w = 32 if m == "psrad" else 16
            n, d = min(ops[1].imm & 0xFF, w - 1), mm(ops[0])
            t = f"int{w}_t"
            self.emit(f"{{ uint64_t a_ = {d}, r_ = 0; for (int k_ = 0; k_ < {64 // w}; k_++) r_ |= (uint64_t)(uint{w}_t)"
                      f"(({t})(a_ >> {w} * k_) >> {n}) << {w} * k_; {d} = r_; }}")
        elif m == "packsswb" and all(o.type == x86.X86_OP_REG for o in ops):  # 4 + 4 int16 -> 8 saturated int8
            d, src = mm(ops[0]), mm(ops[1])
            self.emit(f"{{ uint64_t a_ = {d}, b_ = {src}, r_ = 0; for (int k_ = 0; k_ < 4; k_++) r_ |= (uint64_t)(uint8_t)sat8((int16_t)(a_ >> 16 * k_)) << 8 * k_"
                      f" | (uint64_t)(uint8_t)sat8((int16_t)(b_ >> 16 * k_)) << (32 + 8 * k_); {d} = r_; }}")
        elif m == "pxor" and all(o.type == x86.X86_OP_REG for o in ops):
            self.emit(f"{mm(ops[0])} ^= {mm(ops[1])};")
        else:
            raise Unsupported(f"{m} {i.op_str}")

    def lift_x87(self, i, m, ops):
        if m not in ("fprem", "fprem1", "fnstsw", "fnclex", "fclex", "fnstcw", "fldcw", "wait", "fwait") and self.x87_arith(i):
            return
        op, rm = self.x87_opcode(i) if m not in ("wait", "fwait") else (0, 0)
        mem = ops[0].type == x86.X86_OP_MEM if ops else False
        if op in (0xD9, 0xDD) and mem and (rm >> 3) & 7 in (0, 2, 3):  # fld / fst / fstp m32 (D9) or m64 (DD)
            a, r = self.addr(ops[0].mem), (rm >> 3) & 7
            f32 = op == 0xD9
            if r == 0:
                self.emit(f"st_push(c, {'(double)rdf32' if f32 else 'rdf64'}({a}));")
            else:
                self.emit(f"{'wrf32' if f32 else 'wrf64'}({a}, {'(float)' if f32 else ''}ST(0));" + (" st_pop(c);" if r == 3 else ""))
        elif op == 0xD9 and 0xC0 <= rm <= 0xC7:  # fld st(k): push a copy
            self.emit(f"st_push(c, ST({rm & 7}));")
        elif op == 0xD9 and 0xC8 <= rm <= 0xCF:  # fxch st(k)
            self.emit(f"{{ double t_ = ST(0); ST(0) = ST({rm & 7}); ST({rm & 7}) = t_; }}")
        elif op == 0xD9 and rm in (0xE0, 0xE1, 0xE8, 0xEE):  # fchs, fabs, fld1, fldz
            self.emit({0xE0: "ST(0) = -ST(0);", 0xE1: "ST(0) = __builtin_fabs(ST(0));", 0xE8: "st_push(c, 1.0);",
                       0xEE: "st_push(c, 0.0);"}[rm])
        elif op == 0xDD and 0xD0 <= rm <= 0xDF:  # fst / fstp st(k)
            self.emit(f"ST({rm & 7}) = ST(0);" + (" st_pop(c);" if rm >= 0xD8 else ""))
        elif m in ("fld",) and ops[0].type == x86.X86_OP_MEM and ops[0].size == 8:
            self.emit(f"st_push(c, rdf64({self.addr(ops[0].mem)}));")
        elif m == "fstp" and ops[0].type == x86.X86_OP_MEM and ops[0].size == 8:
            self.emit(f"wrf64({self.addr(ops[0].mem)}, ST(0)); st_pop(c);")
        elif m in ("fprem", "fprem1"):
            self.emit(f"ST(0) = fprem_sw(ST(0), ST(1), {int(m == 'fprem1')}, &c->fpu_sw);")
        elif m == "fnstsw":
            self.wr(ops[0], "c->fpu_sw", 2)
        elif m in ("fnclex", "fclex"):
            self.emit("c->fpu_sw &= 0x7f00u;")
        elif m == "fnstcw":
            self.emit(f"wr16({self.addr(ops[0].mem)}, c->fpu_cw);")
        elif m == "fldcw":
            self.emit(f"c->fpu_cw = rd16({self.addr(ops[0].mem)});")
        elif m in ("wait", "fwait"):
            pass
        else:
            raise Unsupported(m)

    # ---- SSE / AVX ------------------------------------------------------------------------
    def xmm(self, op):
        if isinstance(op, XReg):
            return op.local
        n = self.reg_name(op.reg) if op.type == x86.X86_OP_REG else None
        if not n or not (n.startswith("xmm") or n.startswith("ymm")):
            raise Unsupported(f"xmm operand {n}")
        self.xmm_used.add(int(n[3:]))
        return f"x{n[3:]}"

    def is_ymm(self, op):
        return not isinstance(op, XReg) and op.type == x86.X86_OP_REG and self.reg_name(op.reg).startswith("ymm")

    def hi(self, op):
        """The upper 128 bits of a ymm register operand (local y<n>)."""
        self.ymm_used = True
        n = self.reg_name(op.reg)
        self.xmm_used.add(int(n[3:]))
        return f"y{n[3:]}"

    def lift_sse(self, i, m, ops):
        if m.startswith("v") and m not in ("vzeroupper", "vzeroall"):
            return self.lift_vex(i, m, ops)
        if m == "vzeroupper":  # c->ymmh for registers this function doesn't name, the y<n> locals for the rest
            self.ymm_used = True
            self.emit("vzeroupper(c);")
            self.lines.append(("vzu",))
            return
        self.sse_op(m, ops, i)

    def sse_op(self, m, ops, i, vex=False):
        """Legacy-encoded SSE semantics on dst ops[0] (a register or an XReg local) and source ops[1:]."""
        X = self.xmm
        isx = lambda o: isinstance(o, XReg) or (o.type == x86.X86_OP_REG and self.reg_name(o.reg)[:3] in ("xmm", "ymm"))  # noqa: E731

        def s32(o):
            return f"{X(o)}.f32[0]" if isx(o) else f"rdf32({self.addr(o.mem)})"

        def s64(o):
            return f"{X(o)}.f64[0]" if isx(o) else f"rdf64({self.addr(o.mem)})"

        def s128(o):
            return X(o) if isx(o) else f"rd128({self.addr(o.mem)})"

        def lanes(n, f, expr, src=None):
            self.emit(f"{{ Xmm a_ = {X(ops[0])}, b_ = {s128(src or ops[1])};"
                      f" for (int k_ = 0; k_ < {n}; k_++) {X(ops[0])}.{f}[k_] = {expr}; }}")

        d = X(ops[0]) if ops and isx(ops[0]) else None
        cmp_pred = {"eq": "a_ == b_", "lt": "a_ < b_", "le": "a_ <= b_", "unord": "(a_ != a_ || b_ != b_)",
                    "neq": "!(a_ == b_)", "nlt": "!(a_ < b_)", "nle": "!(a_ <= b_)", "ord": "!(a_ != a_ || b_ != b_)",
                    "ge": "a_ >= b_", "gt": "a_ > b_",  # VEX GE_OS / GT_OS (1.2.13 Slerp): false on NaN, signalling not modelled
                    "gt_oq": "a_ > b_"}
        mc = re.fullmatch(r"cmp(\w+?)(ps|pd|ss|sd)", m)
        if mc and mc.group(1) in cmp_pred:
            pred, kind = cmp_pred[mc.group(1)], mc.group(2)
            f, ui, n, ft = {"ps": ("f32", "u32", 4, "float"), "pd": ("f64", "u64", 2, "double"),
                            "ss": ("f32", "u32", 1, "float"), "sd": ("f64", "u64", 1, "double")}[kind]
            src = s128(ops[1]) if kind in ("ps", "pd") else (f"(Xmm){{.{f} = {{{s32(ops[1]) if kind == 'ss' else s64(ops[1])}}}}}")
            self.emit(f"{{ Xmm s_ = {src}; for (int k_ = 0; k_ < {n}; k_++) {{ {ft} a_ = {d}.{f}[k_], b_ = s_.{f}[k_];"
                      f" {d}.{ui}[k_] = ({pred}) ? ~({UT[4 if ft == 'float' else 8]})0 : 0; }} }}")
            return
        packed_int = {
            "paddb": (16, "b", "a_.b[k_] + b_.b[k_]"), "paddw": (8, "u16", "a_.u16[k_] + b_.u16[k_]"),
            "paddd": (4, "u32", "a_.u32[k_] + b_.u32[k_]"), "paddq": (2, "u64", "a_.u64[k_] + b_.u64[k_]"),
            "psubb": (16, "b", "a_.b[k_] - b_.b[k_]"), "psubw": (8, "u16", "a_.u16[k_] - b_.u16[k_]"),
            "psubd": (4, "u32", "a_.u32[k_] - b_.u32[k_]"), "psubq": (2, "u64", "a_.u64[k_] - b_.u64[k_]"),
            "pcmpgtd": (4, "u32", "a_.i32[k_] > b_.i32[k_] ? 0xffffffffu : 0"),
            "pcmpeqb": (16, "b", "a_.b[k_] == b_.b[k_] ? 0xff : 0"),
            "pcmpeqw": (8, "u16", "a_.u16[k_] == b_.u16[k_] ? 0xffff : 0"),
            "pcmpeqd": (4, "u32", "a_.u32[k_] == b_.u32[k_] ? 0xffffffffu : 0"),
            "pcmpeqq": (2, "u64", "a_.u64[k_] == b_.u64[k_] ? ~0ull : 0"),
            "pabsd": (4, "u32", "b_.i32[k_] < 0 ? -b_.u32[k_] : b_.u32[k_]"),
            "pmulhw": (8, "u16", "(uint16_t)(((int32_t)a_.i16[k_] * b_.i16[k_]) >> 16)"),
            "pmulld": (4, "u32", "a_.u32[k_] * b_.u32[k_]"),
            "pmullw": (8, "u16", "(uint16_t)((uint32_t)a_.u16[k_] * b_.u16[k_])"),  # low 16 bits: same signed or not (Miles)
            # EVEX-only (vpmullq xmm, AVX512DQ+VL): Miles' pool allocator uses it with no CPU check
            "pmullq": (2, "u64", "a_.u64[k_] * b_.u64[k_]"),
            "pmuludq": (2, "u64", "(uint64_t)a_.u32[2*k_] * b_.u32[2*k_]"),
            "pmaddwd": (4, "u32", "(uint32_t)((int32_t)a_.i16[2*k_] * b_.i16[2*k_]) + (uint32_t)((int32_t)a_.i16[2*k_+1] * b_.i16[2*k_+1])"),
            "packssdw": (8, "i16", "sat16(k_ < 4 ? a_.i32[k_] : b_.i32[k_ - 4])"),
            "packuswb": (16, "b", "usat8(k_ < 8 ? a_.i16[k_] : b_.i16[k_ - 8])"),
            "pminud": (4, "u32", "a_.u32[k_] < b_.u32[k_] ? a_.u32[k_] : b_.u32[k_]"),
            "pmaxsd": (4, "i32", "a_.i32[k_] > b_.i32[k_] ? a_.i32[k_] : b_.i32[k_]"),
            "pmaxsw": (8, "i16", "a_.i16[k_] > b_.i16[k_] ? a_.i16[k_] : b_.i16[k_]"),
            # SSE2/SSE4.1 min/max/compare (ICU's AVX2-dispatched loops)
            "pminsb": (16, "i8", "a_.i8[k_] < b_.i8[k_] ? a_.i8[k_] : b_.i8[k_]"),
            "pmaxsb": (16, "i8", "a_.i8[k_] > b_.i8[k_] ? a_.i8[k_] : b_.i8[k_]"),
            "pminub": (16, "b", "a_.b[k_] < b_.b[k_] ? a_.b[k_] : b_.b[k_]"),
            "pmaxub": (16, "b", "a_.b[k_] > b_.b[k_] ? a_.b[k_] : b_.b[k_]"),
            "pminsw": (8, "i16", "a_.i16[k_] < b_.i16[k_] ? a_.i16[k_] : b_.i16[k_]"),
            "pminuw": (8, "u16", "a_.u16[k_] < b_.u16[k_] ? a_.u16[k_] : b_.u16[k_]"),
            "pmaxuw": (8, "u16", "a_.u16[k_] > b_.u16[k_] ? a_.u16[k_] : b_.u16[k_]"),
            "pminsd": (4, "i32", "a_.i32[k_] < b_.i32[k_] ? a_.i32[k_] : b_.i32[k_]"),
            "pmaxud": (4, "u32", "a_.u32[k_] > b_.u32[k_] ? a_.u32[k_] : b_.u32[k_]"),
            "pcmpgtb": (16, "b", "a_.i8[k_] > b_.i8[k_] ? 0xff : 0"),
            "pcmpgtw": (8, "u16", "a_.i16[k_] > b_.i16[k_] ? 0xffff : 0"),
            "pcmpgtq": (2, "u64", "a_.i64[k_] > b_.i64[k_] ? ~0ull : 0"),
            "packsswb": (16, "i8", "sat8(k_ < 8 ? a_.i16[k_] : b_.i16[k_ - 8])"),
            "phaddw": (8, "u16", "k_ < 4 ? (uint16_t)(a_.u16[2*k_] + a_.u16[2*k_+1]) : (uint16_t)(b_.u16[2*k_-8] + b_.u16[2*k_-7])"),
            "phaddd": (4, "u32", "k_ < 2 ? a_.u32[2*k_] + a_.u32[2*k_+1] : b_.u32[2*k_-4] + b_.u32[2*k_-3]"),
            "minpd": (2, "f64", "a_.f64[k_] < b_.f64[k_] ? a_.f64[k_] : b_.f64[k_]"),
            "maxpd": (2, "f64", "a_.f64[k_] > b_.f64[k_] ? a_.f64[k_] : b_.f64[k_]"),
            "pand": (2, "u64", "a_.u64[k_] & b_.u64[k_]"), "por": (2, "u64", "a_.u64[k_] | b_.u64[k_]"),
            "pxor": (2, "u64", "a_.u64[k_] ^ b_.u64[k_]"), "pandn": (2, "u64", "~a_.u64[k_] & b_.u64[k_]"),
            "andps": (2, "u64", "a_.u64[k_] & b_.u64[k_]"), "andpd": (2, "u64", "a_.u64[k_] & b_.u64[k_]"),
            "orps": (2, "u64", "a_.u64[k_] | b_.u64[k_]"), "orpd": (2, "u64", "a_.u64[k_] | b_.u64[k_]"),
            "xorps": (2, "u64", "a_.u64[k_] ^ b_.u64[k_]"), "xorpd": (2, "u64", "a_.u64[k_] ^ b_.u64[k_]"),
            "andnps": (2, "u64", "~a_.u64[k_] & b_.u64[k_]"), "andnpd": (2, "u64", "~a_.u64[k_] & b_.u64[k_]"),
            # float lanes; min/max: x86 returns the second operand when either is NaN or both are zero
            "addps": (4, "f32", "xnan2_f32(a_.f32[k_] + b_.f32[k_], a_.f32[k_], b_.f32[k_])"), "subps": (4, "f32", "xnan2_f32(a_.f32[k_] - b_.f32[k_], a_.f32[k_], b_.f32[k_])"),
            "mulps": (4, "f32", "xnan2_f32(a_.f32[k_] * b_.f32[k_], a_.f32[k_], b_.f32[k_])"), "divps": (4, "f32", "xnan2_f32(a_.f32[k_] / b_.f32[k_], a_.f32[k_], b_.f32[k_])"),
            "minps": (4, "f32", "a_.f32[k_] < b_.f32[k_] ? a_.f32[k_] : b_.f32[k_]"),
            "maxps": (4, "f32", "a_.f32[k_] > b_.f32[k_] ? a_.f32[k_] : b_.f32[k_]"),
            "addpd": (2, "f64", "xnan2_f64(a_.f64[k_] + b_.f64[k_], a_.f64[k_], b_.f64[k_])"), "subpd": (2, "f64", "xnan2_f64(a_.f64[k_] - b_.f64[k_], a_.f64[k_], b_.f64[k_])"),
            "mulpd": (2, "f64", "xnan2_f64(a_.f64[k_] * b_.f64[k_], a_.f64[k_], b_.f64[k_])"), "divpd": (2, "f64", "xnan2_f64(a_.f64[k_] / b_.f64[k_], a_.f64[k_], b_.f64[k_])"),
            "sqrtps": (4, "f32", "xnan1_f32(__builtin_sqrtf(b_.f32[k_]), b_.f32[k_])"),
            "sqrtpd": (2, "f64", "xnan1_f64(__builtin_sqrt(b_.f64[k_]), b_.f64[k_])"),
            "rcpps": (4, "f32", "rcpss_intel(b_.f32[k_])"),
            "cvtdq2ps": (4, "f32", "(float)b_.i32[k_]"),
            "cvttps2dq": (4, "u32", "cvtt_f32_i32(b_.f32[k_])"), "cvtps2dq": (4, "u32", "cvt_f32_i32(b_.f32[k_], c->mxcsr)"),
            "pshufb": (16, "b", "(b_.b[k_] & 0x80) ? 0 : a_.b[b_.b[k_] & 15]"),
            "psadbw": (2, "u64", "psadbw_lane(a_, b_, k_)"),
        }
        if m in packed_int and d is not None:
            lanes(*packed_int[m])
            return
        shifts = {"psllw": (8, "u16", "<<", 16), "psrlw": (8, "u16", ">>", 16), "psraw": (8, "i16", ">>", 16),
                  "pslld": (4, "u32", "<<", 32), "psrld": (4, "u32", ">>", 32), "psrad": (4, "i32", ">>", 32),
                  "psllq": (2, "u64", "<<", 64), "psrlq": (2, "u64", ">>", 64)}
        if m in shifts:
            n, f, o, bits = shifts[m]
            src = ops[1]
            cnt = f"{src.imm & 0xff}ull" if src.type == x86.X86_OP_IMM else (f"{X(src)}.u64[0]" if isx(src) else f"rd64({self.addr(src.mem)})")
            v = f"{d}.{f}[k_] >> (n_ > {bits - 1} ? {bits - 1} : n_)" if f.startswith("i") else f"n_ > {bits - 1} ? 0 : {d}.{f}[k_] {o} n_"
            self.emit(f"{{ uint64_t n_ = {cnt}; for (int k_ = 0; k_ < {n}; k_++) {d}.{f}[k_] = {v}; }}")
            return
        arith = {"add": "+", "sub": "-", "mul": "*", "div": "/"}
        if m[:3] in arith and m[3:] in ("ss", "sd") and len(m) == 5:
            f, s = ("f32", s32(ops[1])) if m.endswith("ss") else ("f64", s64(ops[1]))
            self.emit(f"{{ __typeof__({d}.{f}[0]) a_ = {d}.{f}[0], b_ = {s}; {d}.{f}[0] = xnan2_{f}(a_ {arith[m[:3]]} b_, a_, b_); }}")
            return
        if m in ("minss", "maxss", "minsd", "maxsd", "sqrtss", "sqrtsd"):
            f, s = ("f32", s32(ops[1])) if m.endswith("ss") else ("f64", s64(ops[1]))
            e = {"min": f"({d}.{f}[0] < b_ ? {d}.{f}[0] : b_)", "max": f"({d}.{f}[0] > b_ ? {d}.{f}[0] : b_)",
                 "sqr": f"xnan1_{f}(__builtin_sqrt{'f' if f == 'f32' else ''}(b_), b_)"}[m[:3]]
            self.emit(f"{{ __typeof__({d}.{f}[0]) b_ = {s}; {d}.{f}[0] = {e}; }}")
            return
        if m in ("movss", "movsd"):
            f, sz = ("u32", 4) if m == "movss" else ("u64", 8)
            if isx(ops[0]) and isx(ops[1]):
                self.emit(f"{d}.{f}[0] = {X(ops[1])}.{f}[0];")
            elif isx(ops[0]):
                self.emit(f"{d} = (Xmm){{0}}; {d}.{f}[0] = {RD[sz]}({self.addr(ops[1].mem)});")
            else:
                self.emit(f"{WR[sz]}({self.addr(ops[0].mem)}, {X(ops[1])}.{f}[0]);")
        elif m in ("movaps", "movups", "movdqu", "movdqa", "movapd", "movupd", "movntdq", "movntps", "lddqu"):
            if isx(ops[0]):
                self.emit(f"{d} = {s128(ops[1])};")
            else:
                self.emit(f"wr128({self.addr(ops[0].mem)}, {X(ops[1])});")
        elif m == "movd":
            if isx(ops[0]):
                self.emit(f"{d} = (Xmm){{0}}; {d}.u32[0] = {self.rd(ops[1], 4)};")
            else:
                self.wr(ops[0], f"{X(ops[1])}.u32[0]", 4)
        elif m == "movq":
            if isx(ops[0]):
                s = f"{X(ops[1])}.u64[0]" if isx(ops[1]) else self.rd(ops[1], 8)
                self.emit(f"{{ uint64_t v_ = {s}; {d} = (Xmm){{0}}; {d}.u64[0] = v_; }}")
            else:
                self.wr(ops[0], f"{X(ops[1])}.u64[0]", 8)
        elif m in ("movlpd", "movlps", "movhpd", "movhps"):
            k = 1 if m[3] == "h" else 0
            if isx(ops[0]):
                self.emit(f"{d}.u64[{k}] = rd64({self.addr(ops[1].mem)});")
            else:
                self.emit(f"wr64({self.addr(ops[0].mem)}, {X(ops[1])}.u64[{k}]);")
        elif m == "movlhps":
            self.emit(f"{d}.u64[1] = {X(ops[1])}.u64[0];")
        elif m == "movhlps":
            self.emit(f"{d}.u64[0] = {X(ops[1])}.u64[1];")
        elif m == "movddup":
            self.emit(f"{{ uint64_t v_ = {s64(ops[1]).replace('rdf64', 'rd64').replace('.f64', '.u64')}; {d}.u64[0] = v_; {d}.u64[1] = v_; }}")
        elif m in ("comiss", "ucomiss", "comisd", "ucomisd"):
            a, b = (f"{d}.f32[0]", s32(ops[1])) if m.endswith("ss") else (f"{d}.f64[0]", s64(ops[1]))
            self.emit(f"{{ __typeof__({a}) a_ = {a}, b_ = {b}; int un_ = a_ != a_ || b_ != b_;"
                      f" zf = un_ || a_ == b_; pf = un_; cf = un_ || a_ < b_; of = 0; sf = 0; }}")
        elif m in ("cvttss2si", "cvtss2si", "cvttsd2si", "cvtsd2si"):
            sz = ops[0].size
            src = s32(ops[1]) if "ss" in m else s64(ops[1])
            t = "f32" if "ss" in m else "f64"
            fn = f"cvt{'t' if m.startswith('cvtt') else ''}_{t}_i{8 * sz}"
            self.wr(ops[0], f"{fn}({src}" + (", c->mxcsr)" if not m.startswith("cvtt") else ")"))
        elif m in ("cvtsi2ss", "cvtsi2sd"):
            sz = ops[1].size
            v = f"({ST[sz]}){self.rd(ops[1])}"
            self.emit(f"{d}.f32[0] = cvt_i64_f32({v}, c->mxcsr);" if m.endswith("ss") else f"{d}.f64[0] = cvt_i64_f64({v}, c->mxcsr);")
        elif m == "cvtss2sd":
            self.emit(f"{d}.f64[0] = (double){s32(ops[1])};")
        elif m == "cvtsd2ss":
            self.emit(f"{d}.f32[0] = cvt_f64_f32({s64(ops[1])}, c->mxcsr);")
        elif m in ("cvtdq2pd", "cvtps2pd"):
            s = X(ops[1]) if isx(ops[1]) else f"(Xmm){{.u64 = {{rd64({self.addr(ops[1].mem)}), 0}}}}"
            e = "(double)s_.i32[k_]" if m == "cvtdq2pd" else "(double)s_.f32[k_]"
            self.emit(f"{{ Xmm s_ = {s}; {d}.f64[0] = {e.replace('k_', '0')}; {d}.f64[1] = {e.replace('k_', '1')}; }}")
        elif m in ("cvtpd2ps", "cvtpd2dq", "cvttpd2dq"):
            e = {"cvtpd2ps": "u32", "cvtpd2dq": "u32", "cvttpd2dq": "u32"}[m]
            conv = {"cvtpd2ps": "f32_bits(cvt_f64_f32(s_.f64[{k}], c->mxcsr))", "cvtpd2dq": "cvt_f64_i32(s_.f64[{k}], c->mxcsr)",
                    "cvttpd2dq": "cvtt_f64_i32(s_.f64[{k}])"}[m]
            self.emit(f"{{ Xmm s_ = {s128(ops[1])}; {d}.u64[1] = 0; {d}.{e}[0] = {conv.format(k=0)}; {d}.{e}[1] = {conv.format(k=1)}; }}")
        elif m in ("unpcklps", "unpcklpd", "unpckhpd", "unpckhps"):
            self.emit(f"{{ Xmm a_ = {d}, b_ = {s128(ops[1])};")
            if m == "unpcklps":
                self.emit(f"{d}.u32[0] = a_.u32[0]; {d}.u32[1] = b_.u32[0]; {d}.u32[2] = a_.u32[1]; {d}.u32[3] = b_.u32[1]; }}")
            elif m == "unpckhps":
                self.emit(f"{d}.u32[0] = a_.u32[2]; {d}.u32[1] = b_.u32[2]; {d}.u32[2] = a_.u32[3]; {d}.u32[3] = b_.u32[3]; }}")
            elif m == "unpcklpd":
                self.emit(f"{d}.u64[0] = a_.u64[0]; {d}.u64[1] = b_.u64[0]; }}")
            else:
                self.emit(f"{d}.u64[0] = a_.u64[1]; {d}.u64[1] = b_.u64[1]; }}")
        elif m in ("punpcklbw", "punpcklwd", "punpckldq", "punpcklqdq", "punpckhbw", "punpckhwd", "punpckhdq", "punpckhqdq"):
            esz = {"bw": 1, "wd": 2, "dq": 4, "qdq": 8}[m[7:]]
            self.emit(f"{d} = xmm_unpack({d}, {s128(ops[1])}, {esz}, {int(m[6] == 'h')});")
        elif m == "shufps":
            imm = ops[2].imm
            self.emit(f"{{ Xmm a_ = {d}, b_ = {s128(ops[1])}; {d}.u32[0] = a_.u32[{imm & 3}]; {d}.u32[1] = a_.u32[{(imm >> 2) & 3}]; "
                      f"{d}.u32[2] = b_.u32[{(imm >> 4) & 3}]; {d}.u32[3] = b_.u32[{(imm >> 6) & 3}]; }}")
        elif m == "shufpd":
            imm = ops[2].imm
            self.emit(f"{{ Xmm a_ = {d}, b_ = {s128(ops[1])}; {d}.u64[0] = a_.u64[{imm & 1}]; {d}.u64[1] = b_.u64[{(imm >> 1) & 1}]; }}")
        elif m == "pshufd":
            imm = ops[2].imm
            self.emit(f"{{ Xmm s_ = {s128(ops[1])};" + "".join(f" {d}.u32[{k}] = s_.u32[{(imm >> (2 * k)) & 3}];" for k in range(4)) + " }")
        elif m == "pshuflw":
            imm = ops[2].imm
            self.emit(f"{{ Xmm s_ = {s128(ops[1])}; {d} = s_;" + "".join(f" {d}.u16[{k}] = s_.u16[{(imm >> (2 * k)) & 3}];" for k in range(4)) + " }")
        elif m == "pshufhw":
            imm = ops[2].imm
            self.emit(f"{{ Xmm s_ = {s128(ops[1])}; {d} = s_;" + "".join(f" {d}.u16[{k + 4}] = s_.u16[{4 + ((imm >> (2 * k)) & 3)}];" for k in range(4)) + " }")
        elif m in ("psrldq", "pslldq"):
            n = ops[1].imm
            if m == "psrldq":
                self.emit(f"{{ Xmm a_ = {d}, r_ = {{0}}; for (int k_ = 0; k_ + {n} < 16; k_++) r_.b[k_] = a_.b[k_ + {n}]; {d} = r_; }}")
            else:
                self.emit(f"{{ Xmm a_ = {d}, r_ = {{0}}; for (int k_ = {n}; k_ < 16; k_++) r_.b[k_] = a_.b[k_ - {n}]; {d} = r_; }}")
        elif m == "pclmulqdq":  # imm bit 0 picks dst's qword, bit 4 the source's (AS64 1.2.2 libdeflate CRC32)
            n = ops[2].imm
            self.emit(f"{{ Xmm s_ = {s128(ops[1])}; {d} = clmul64({d}.u64[{n & 1}], s_.u64[{(n >> 4) & 1}]); }}")
        elif m == "palignr":
            n = ops[2].imm
            self.emit(f"{{ uint8_t t_[32]; Xmm s_ = {s128(ops[1])}, r_ = {{0}}; memcpy(t_, &s_, 16); memcpy(t_ + 16, &{d}, 16);"
                      f" for (int k_ = 0; k_ < 16 && k_ + {n} < 32; k_++) r_.b[k_] = t_[k_ + {n}]; {d} = r_; }}")
        elif m in ("pextrb", "pextrw", "pextrd", "pextrq", "extractps"):
            sz = {"pextrb": 1, "pextrw": 2, "pextrd": 4, "pextrq": 8, "extractps": 4}[m]
            f = {1: "b", 2: "u16", 4: "u32", 8: "u64"}[sz]
            v = f"{X(ops[1])}.{f}[{ops[2].imm % (16 // sz)}]"
            if ops[0].type == x86.X86_OP_MEM:
                self.emit(f"{WR[sz]}({self.addr(ops[0].mem)}, {v});")
            else:
                self.wr(ops[0], v, ops[0].size)  # to a 32/64-bit register: zero-extended
        elif m in ("pinsrb", "pinsrw", "pinsrd", "pinsrq"):
            sz = {"pinsrb": 1, "pinsrw": 2, "pinsrd": 4, "pinsrq": 8}[m]
            f = {1: "b", 2: "u16", 4: "u32", 8: "u64"}[sz]
            self.emit(f"{d}.{f}[{ops[2].imm % (16 // sz)}] = {self.rd(ops[1], sz)};")
        elif m == "insertps":
            imm = ops[2].imm
            s = f"{X(ops[1])}.u32[{(imm >> 6) & 3}]" if isx(ops[1]) else f"rd32({self.addr(ops[1].mem)})"
            self.emit(f"{{ uint32_t v_ = {s}; {d}.u32[{(imm >> 4) & 3}] = v_;" + "".join(f" {d}.u32[{k}] = 0;" for k in range(4) if imm >> k & 1) + " }")
        elif m in ("blendvps", "pblendvb", "blendvpd"):
            n, f, sign = {"blendvps": (4, "u32", "i32"), "pblendvb": (16, "b", "i8"), "blendvpd": (2, "u64", "i64")}[m]
            mask = X(ops[2]) if len(ops) > 2 else "x0"  # legacy form: implicit xmm0
            if len(ops) <= 2:
                self.xmm_used.add(0)
            self.emit(f"{{ Xmm s_ = {s128(ops[1])}, m_ = {mask}; for (int k_ = 0; k_ < {n}; k_++) if (m_.{sign}[k_] < 0) {d}.{f}[k_] = s_.{f}[k_]; }}")
        elif m in ("pmovzxbd", "pmovzxwd", "pmovsxwd", "pmovsxdq", "pmovsxbd", "pmovzxbw", "pmovzxdq"):
            se, de = {"b": ("b", "i8"), "w": ("u16", "i16"), "d": ("u32", "i32")}[m[6]], m[7]
            n = {"d": 4, "q": 2, "w": 8}[de]
            dsz = {"d": "u32", "q": "u64", "w": "u16"}[de]
            src = se[1] if m.startswith("pmovsx") else se[0]
            ssz = {"b": 1, "w": 2, "d": 4}[m[6]]
            s = X(ops[1]) if isx(ops[1]) else f"(Xmm){{.u64 = {{rd64({self.addr(ops[1].mem)}), 0}}}}"
            if not isx(ops[1]) and ssz * n < 8:
                s = f"(Xmm){{.u32 = {{rd32({self.addr(ops[1].mem)}), 0, 0, 0}}}}"
            self.emit(f"{{ Xmm s_ = {s}; for (int k_ = {n - 1}; k_ >= 0; k_--) {d}.{dsz}[k_] = ({UT[{'u32': 4, 'u64': 8, 'u16': 2}[dsz]]})s_.{src}[k_]; }}")
        elif m == "ptest":
            self.emit(f"{{ Xmm a_ = {d}, b_ = {s128(ops[1])}; zf = ((a_.u64[0] & b_.u64[0]) | (a_.u64[1] & b_.u64[1])) == 0;"
                      f" cf = ((~a_.u64[0] & b_.u64[0]) | (~a_.u64[1] & b_.u64[1])) == 0; of = sf = pf = 0; }}")
        elif m in ("pmovmskb", "movmskps", "movmskpd"):
            n, f, sh = {"pmovmskb": (16, "b", 7), "movmskps": (4, "u32", 31), "movmskpd": (2, "u64", 63)}[m]
            self.wr(ops[0], f"({{ uint32_t r_ = 0; for (int k_ = 0; k_ < {n}; k_++) r_ |= (uint32_t)(({X(ops[1])}.{f}[k_] >> {sh}) & 1) << k_; r_; }})", 4)
        elif m == "dpps":  # SSE4.1 (1.2.13 eMeshSwitch::ApplyBlend): products by imm[7:4], sum (0+1)+(2+3), to imm[3:0]
            imm = ops[2].imm
            # x86 NaN rule at each step (first NaN operand, quieted; else the default NaN), as mulps/addps
            prod = " ".join(f"float p{k}_ = {'xnan2_f32(a_.f32[%d] * b_.f32[%d], a_.f32[%d], b_.f32[%d])' % (k, k, k, k) if imm >> (4 + k) & 1 else '0.0f'};" for k in range(4))
            self.emit(f"{{ Xmm a_ = {d}, b_ = {s128(ops[1])}; {prod} float t0_ = xnan2_f32(p0_ + p1_, p0_, p1_),"
                      f" t1_ = xnan2_f32(p2_ + p3_, p2_, p3_), s_ = xnan2_f32(t0_ + t1_, t0_, t1_);"
                      f" for (int k_ = 0; k_ < 4; k_++) {d}.f32[k_] = ({imm} >> k_) & 1 ? s_ : 0.0f; }}")
        elif m in ("roundss", "roundsd", "roundps", "roundpd"):
            imm = ops[2].imm
            f, n = {"ss": ("f32", 1), "sd": ("f64", 1), "ps": ("f32", 4), "pd": ("f64", 2)}[m[5:]]
            src = s128(ops[1]) if m[5] == "p" or isx(ops[1]) else (f"(Xmm){{.{f} = {{{s32(ops[1]) if f == 'f32' else s64(ops[1])}}}}}")
            self.emit(f"{{ Xmm s_ = {src}; for (int k_ = 0; k_ < {n}; k_++) {d}.{f}[k_] = round_{f}(s_.{f}[k_], {imm}, c->mxcsr); }}")
        elif m in ("pcmpestri", "pcmpestrm", "pcmpistri", "pcmpistrm"):
            imm = ops[2].imm & 0xFF
            if m[4] == "e":  # lengths are eax/edx (signed) unless REX.W
                lens = "(int64_t)rax, (int64_t)rdx" if i.rex & 8 else "(int32_t)rax, (int32_t)rdx"
            else:
                lens, imm = "0, 0", imm | 0x100
            if m.endswith("i"):
                self.emit(f"rcx = pcmpstr_index({d}, {s128(ops[1])}, {lens}, {imm}, &cf, &zf, &sf, &of); pf = 0;")
            else:
                self.xmm_used.add(0)
                self.emit(f"x0 = pcmpstr_mask({d}, {s128(ops[1])}, {lens}, {imm}, &cf, &zf, &sf, &of); pf = 0;")
        elif m == "rcpss":
            self.emit(f"{d}.f32[0] = rcpss_intel({s32(ops[1])});")
        elif m == "stmxcsr":
            self.emit(f"wr32({self.addr(ops[0].mem)}, c->mxcsr);")
        elif m == "ldmxcsr":
            self.emit(f"c->mxcsr = rd32({self.addr(ops[0].mem)});")
        else:
            raise Unsupported(m)

    def lift_vex(self, i, m, ops):
        base = m[1:]
        if "{" in i.op_str:  # EVEX masking/broadcast/rounding: not modelled (a plain EVEX.128 op runs as VEX.128)
            raise Unsupported(f"{m} {i.op_str}")
        ymm = any(self.is_ymm(o) for o in ops if o.type == x86.X86_OP_REG)
        fma = re.fullmatch(r"f(n?)m(add|sub)(132|213|231)(ss|sd|ps|pd)", base)
        if fma:
            if ymm:
                raise Unsupported(f"{m} ymm")
            neg, op, order, kind = fma.groups()
            f, n, ft = {"ss": ("f32", 1, "f"), "sd": ("f64", 1, ""), "ps": ("f32", 4, "f"), "pd": ("f64", 2, "")}[kind]
            d, b = self.xmm(ops[0]), self.xmm(ops[1])
            if ops[2].type == x86.X86_OP_MEM:
                a3 = self.addr(ops[2].mem)
                c3 = f"rd128({a3})" if n > 1 else f"(Xmm){{.{f} = {{{'rdf32' if f == 'f32' else 'rdf64'}({a3})}}}}"
            else:
                c3 = self.xmm(ops[2])
            # x86 operand roles: 132: d*s3 + s2, 213: s2*d + s3, 231: s2*s3 + d
            mul1, mul2, add = {"132": ("a_", "c_", "b_"), "213": ("b_", "a_", "c_"), "231": ("b_", "c_", "a_")}[order]
            prod = f"{mul1}.{f}[k_]"
            e = f"__builtin_fma{ft}({'-' if neg else ''}{prod}, {mul2}.{f}[k_], {'-' if op == 'sub' else ''}{add}.{f}[k_])"
            # NaN result: the first NaN of (multiplicand 1, multiplicand 2, addend), quieted, no SNaN priority, signs not
            # applied (measured under Rosetta 2: 132 -> d,s3,s2; 213 -> s2,d,s3; 231 -> s2,s3,d)
            e = f"xnan3_{f}({e}, {mul1}.{f}[k_], {mul2}.{f}[k_], {add}.{f}[k_])"
            self.emit(f"{{ Xmm a_ = {d}, b_ = {b}, c_ = {c3}; for (int k_ = 0; k_ < {n}; k_++) {d}.{f}[k_] = {e}; }}")
            self.zero_upper(ops[0])
            return
        if ymm:
            return self.lift_ymm(i, m, ops)
        if base in ("psllvd", "psrlvd", "psllvq", "psrlvq"):  # xmm forms; ymm in lift_ymm
            o = "<<" if base.startswith("psll") else ">>"
            f, n, bits = ("u32", 4, 31) if base.endswith("d") else ("u64", 2, 63)
            b = self.xmm(ops[2]) if ops[2].type == x86.X86_OP_REG else f"rd128({self.addr(ops[2].mem)})"
            self.emit(f"{{ Xmm a_ = {self.xmm(ops[1])}, b_ = {b}; for (int k_ = 0; k_ < {n}; k_++) {self.xmm(ops[0])}.{f}[k_] = b_.{f}[k_] > {bits} ? 0 : a_.{f}[k_] {o} b_.{f}[k_]; }}")
            self.zero_upper(ops[0])
            return
        if base in ("movss", "movsd") and len(ops) == 3:  # register merge form: low from src2, rest from src1
            f = "u32" if base == "movss" else "u64"
            d = self.xmm(ops[0])
            self.emit(f"{{ Xmm t_ = {self.xmm(ops[1])}; t_.{f}[0] = {self.xmm(ops[2])}.{f}[0]; {d} = t_; }}")
            self.zero_upper(ops[0])
            return
        if base in ("pbroadcastb", "pbroadcastw", "pbroadcastd", "pbroadcastq"):
            f, sz = {"b": ("b", 1), "w": ("u16", 2), "d": ("u32", 4), "q": ("u64", 8)}[base[-1]]
            s = f"{self.xmm(ops[1])}.{f}[0]" if ops[1].type == x86.X86_OP_REG else f"{RD[sz]}({self.addr(ops[1].mem)})"
            d = self.xmm(ops[0])
            self.emit(f"{{ {UT[sz]} v_ = {s}; for (int k_ = 0; k_ < {16 // sz}; k_++) {d}.{f}[k_] = v_; }}")
            self.zero_upper(ops[0])
            return
        if base in ("blendvps", "blendvpd", "pblendvb") and len(ops) == 4:
            t = XReg("t_")
            self.emit(f"{{ Xmm t_ = {self.xmm(ops[1])};")
            self.sse_op(base, [t, ops[2], ops[3]], i)
            self.emit(f"{self.xmm(ops[0])} = t_; }}")
            self.zero_upper(ops[0])
            return
        # Generic: the legacy semantics on a copy of src1, then into dst (VEX.128 zeroes bits 255:128).
        dst_x = ops and ops[0].type == x86.X86_OP_REG and self.reg_name(ops[0].reg).startswith("xmm")
        two_op = {"movaps", "movups", "movdqu", "movdqa", "movapd", "movupd", "movd", "movq", "movss", "movsd",
                  "movntdq", "movntps", "movmskps", "movmskpd", "pmovmskb", "comiss", "comisd", "ucomiss", "ucomisd",
                  "cvttsd2si", "cvtsd2si", "cvttss2si", "cvtss2si", "cvtdq2pd", "cvtps2pd", "cvtdq2ps", "cvttps2dq",
                  "cvtps2dq", "cvtpd2ps", "cvtpd2dq", "cvttpd2dq", "pshufd", "pextrq", "pextrd", "pextrb", "pextrw",
                  "extractps", "ptest", "pmovzxbd", "pmovzxwd", "pmovsxdq", "pmovsxwd", "pmovsxbd", "movddup",
                  "sqrtps", "sqrtpd", "rcpps", "lddqu", "movlps", "movhps", "movlpd", "movhpd"}
        if base in two_op and not (base in ("movlps", "movhps", "movlpd", "movhpd") and len(ops) == 3):
            self.sse_op(base, ops, i, vex=True)
            if dst_x and base not in ("comiss", "comisd", "ucomiss", "ucomisd", "ptest"):
                if base in ("movd", "movq") or ops[0].type == x86.X86_OP_REG and base not in ("pextrq", "pextrd", "pextrb", "pextrw", "extractps", "movmskps", "movmskpd", "pmovmskb", "cvttsd2si", "cvtsd2si", "cvttss2si", "cvtss2si"):
                    self.zero_upper(ops[0])
            return
        if len(ops) >= 3:
            t = XReg("t_")
            d = self.xmm(ops[0])
            self.emit(f"{{ Xmm t_ = {self.xmm(ops[1])};")
            self.sse_op(base, [t] + list(ops[2:]), i, vex=True)
            self.emit(f"{d} = t_; }}")
            self.zero_upper(ops[0])
            return
        raise Unsupported(m)

    def zero_upper(self, op):
        """VEX.128 writes zero bits 255:128 of the destination. Tracked only in functions that use ymm (see lift())."""
        self.lines.append(("zu", self.reg_name(op.reg)[3:]))

    def lift_ymm(self, i, m, ops):
        """256-bit VEX: the low and high 128-bit lanes are locals x<n> and y<n>. Lane-wise ops reuse sse_op per lane."""
        base = m[1:]
        X, H = self.xmm, self.hi

        def lo_hi_src(o):
            if o.type == x86.X86_OP_REG:
                return X(o), H(o)
            a = self.addr(o.mem)
            return f"rd128({a})", f"rd128({a}+16)"

        if base == "broadcasti128":  # vbroadcasti128 ymm, m128
            self.emit(f"{{ Xmm v_ = rd128({self.addr(ops[1].mem)}); {X(ops[0])} = v_; {H(ops[0])} = v_; }}")
            return
        if base in ("movdqu", "movdqa", "movups", "movaps", "movupd", "movapd", "movntdq", "lddqu"):
            if ops[0].type == x86.X86_OP_REG:
                lo, hi = lo_hi_src(ops[1])
                self.emit(f"{{ Xmm l_ = {lo}, h_ = {hi}; {X(ops[0])} = l_; {H(ops[0])} = h_; }}")
            else:
                a = self.addr(ops[0].mem)
                self.emit(f"wr128({a}, {X(ops[1])}); wr128({a}+16, {H(ops[1])});")
            return
        if base in ("pmovmskb", "movmskps", "movmskpd"):
            n, f, sh = {"pmovmskb": (16, "b", 7), "movmskps": (4, "u32", 31), "movmskpd": (2, "u64", 63)}[base]
            lo, hi = X(ops[1]), H(ops[1])
            self.wr(ops[0], f"({{ uint32_t r_ = 0; for (int k_ = 0; k_ < {n}; k_++) r_ |= ((uint32_t)(({lo}.{f}[k_] >> {sh}) & 1) << k_) | ((uint32_t)(({hi}.{f}[k_] >> {sh}) & 1) << (k_ + {n})); r_; }})", 4)
            return
        if base == "ptest":
            lo, hi = lo_hi_src(ops[1])
            a0, a1 = X(ops[0]), H(ops[0])
            self.emit(f"{{ Xmm b0_ = {lo}, b1_ = {hi}; zf = ((({a0}.u64[0] & b0_.u64[0]) | ({a0}.u64[1] & b0_.u64[1]) | ({a1}.u64[0] & b1_.u64[0]) | ({a1}.u64[1] & b1_.u64[1]))) == 0;"
                      f" cf = (((~{a0}.u64[0] & b0_.u64[0]) | (~{a0}.u64[1] & b0_.u64[1]) | (~{a1}.u64[0] & b1_.u64[0]) | (~{a1}.u64[1] & b1_.u64[1]))) == 0; of = sf = pf = 0; }}")
            return
        if base in ("insertf128", "inserti128"):
            lo, hi = X(ops[1]), H(ops[1])
            s = X(ops[2]) if ops[2].type == x86.X86_OP_REG else f"rd128({self.addr(ops[2].mem)})"
            k = ops[3].imm & 1
            self.emit(f"{{ Xmm l_ = {lo}, h_ = {hi}, s_ = {s}; {X(ops[0])} = {'l_' if k else 's_'}; {H(ops[0])} = {'s_' if k else 'h_'}; }}")
            return
        if base in ("extracti128", "extractf128"):
            k = ops[2].imm & 1
            v = H(ops[1]) if k else X(ops[1])
            if ops[0].type == x86.X86_OP_REG:
                self.emit(f"{X(ops[0])} = {v};")
                self.zero_upper(ops[0])
            else:
                self.emit(f"wr128({self.addr(ops[0].mem)}, {v});")
            return
        if base in ("perm2f128", "perm2i128"):
            imm = ops[3].imm
            a0, a1 = X(ops[1]), H(ops[1])
            b0, b1 = lo_hi_src(ops[2])
            sel = lambda k: "(Xmm){0}" if k & 8 else ["a0_", "a1_", "b0_", "b1_"][k & 3]  # noqa: E731
            self.emit(f"{{ Xmm a0_ = {a0}, a1_ = {a1}, b0_ = {b0}, b1_ = {b1}; {X(ops[0])} = {sel(imm & 15)}; {H(ops[0])} = {sel(imm >> 4)}; }}")
            return
        if base in ("permd", "permq", "permpd"):
            if base == "permd":  # vpermd ymm1, ymm2 (indices), ymm3/m256
                i0, i1 = X(ops[1]), H(ops[1])
                s0, s1 = lo_hi_src(ops[2])
                self.emit(f"{{ uint32_t t_[8], ix_[8]; Xmm s0_ = {s0}, s1_ = {s1}, i0_ = {i0}, i1_ = {i1}; memcpy(t_, &s0_, 16); memcpy(t_ + 4, &s1_, 16);"
                          f" memcpy(ix_, &i0_, 16); memcpy(ix_ + 4, &i1_, 16); for (int k_ = 0; k_ < 4; k_++) {{ {X(ops[0])}.u32[k_] = t_[ix_[k_] & 7]; {H(ops[0])}.u32[k_] = t_[ix_[k_ + 4] & 7]; }} }}")
            else:
                imm = ops[2].imm
                s0, s1 = lo_hi_src(ops[1])
                self.emit(f"{{ uint64_t t_[4]; Xmm s0_ = {s0}, s1_ = {s1}; memcpy(t_, &s0_, 16); memcpy(t_ + 2, &s1_, 16);"
                          f" {X(ops[0])}.u64[0] = t_[{imm & 3}]; {X(ops[0])}.u64[1] = t_[{(imm >> 2) & 3}]; {H(ops[0])}.u64[0] = t_[{(imm >> 4) & 3}]; {H(ops[0])}.u64[1] = t_[{(imm >> 6) & 3}]; }}")
            return
        if base in ("pbroadcastb", "pbroadcastw", "pbroadcastd", "pbroadcastq", "broadcastss"):
            f, sz = {"b": ("b", 1), "w": ("u16", 2), "d": ("u32", 4), "q": ("u64", 8), "s": ("u32", 4)}[base[-1]]
            s = f"{X(ops[1])}.{f}[0]" if ops[1].type == x86.X86_OP_REG else f"{RD[sz]}({self.addr(ops[1].mem)})"
            self.emit(f"{{ {UT[sz]} v_ = {s}; for (int k_ = 0; k_ < {16 // sz}; k_++) {X(ops[0])}.{f}[k_] = {H(ops[0])}.{f}[k_] = v_; }}")
            return
        if base in ("pmovzxbd", "pmovzxwd"):  # ymm from the low 8 elements of an xmm/m64/m128
            se, ssz = ("b", 1) if base == "pmovzxbd" else ("u16", 2)
            s = X(ops[1]) if ops[1].type == x86.X86_OP_REG else f"rd128({self.addr(ops[1].mem)})"
            if ops[1].type == x86.X86_OP_MEM and ssz == 1:
                s = f"(Xmm){{.u64 = {{rd64({self.addr(ops[1].mem)}), 0}}}}"
            self.emit(f"{{ Xmm s_ = {s}; for (int k_ = 0; k_ < 4; k_++) {{ {X(ops[0])}.u32[k_] = s_.{se}[k_]; {H(ops[0])}.u32[k_] = s_.{se}[k_ + 4]; }} }}")
            return
        if base in ("pmaskmovq", "maskmovpd"):
            if ops[0].type == x86.X86_OP_MEM:  # store: mask ops[1], data ops[2]
                a = self.addr(ops[0].mem)
                mk0, mk1, d0, d1 = X(ops[1]), H(ops[1]), X(ops[2]), H(ops[2])
                self.emit(f"for (int k_ = 0; k_ < 2; k_++) {{ if ({mk0}.i64[k_] < 0) wr64({a} + 8*k_, {d0}.u64[k_]); if ({mk1}.i64[k_] < 0) wr64({a} + 16 + 8*k_, {d1}.u64[k_]); }}")
            else:
                a = self.addr(ops[2].mem)
                mk0, mk1 = X(ops[1]), H(ops[1])
                self.emit(f"{{ Xmm m0_ = {mk0}, m1_ = {mk1}; for (int k_ = 0; k_ < 2; k_++) {{ {X(ops[0])}.u64[k_] = m0_.i64[k_] < 0 ? rd64({a} + 8*k_) : 0; {H(ops[0])}.u64[k_] = m1_.i64[k_] < 0 ? rd64({a} + 16 + 8*k_) : 0; }} }}")
            return
        if base in ("pmaskmovd", "maskmovps"):
            if ops[0].type == x86.X86_OP_MEM:  # store: mask ops[1], data ops[2]
                a = self.addr(ops[0].mem)
                mk0, mk1, d0, d1 = X(ops[1]), H(ops[1]), X(ops[2]), H(ops[2])
                self.emit(f"for (int k_ = 0; k_ < 4; k_++) {{ if ({mk0}.i32[k_] < 0) wr32({a} + 4*k_, {d0}.u32[k_]); if ({mk1}.i32[k_] < 0) wr32({a} + 16 + 4*k_, {d1}.u32[k_]); }}")
            else:
                a = self.addr(ops[2].mem)
                mk0, mk1 = X(ops[1]), H(ops[1])
                self.emit(f"{{ Xmm m0_ = {mk0}, m1_ = {mk1}; for (int k_ = 0; k_ < 4; k_++) {{ {X(ops[0])}.u32[k_] = m0_.i32[k_] < 0 ? rd32({a} + 4*k_) : 0; {H(ops[0])}.u32[k_] = m1_.i32[k_] < 0 ? rd32({a} + 16 + 4*k_) : 0; }} }}")
            return
        if base in ("psllvd", "psrlvd"):
            o = "<<" if base == "psllvd" else ">>"
            a0, a1 = X(ops[1]), H(ops[1])
            b0, b1 = lo_hi_src(ops[2])
            self.emit(f"{{ Xmm a0_ = {a0}, a1_ = {a1}, b0_ = {b0}, b1_ = {b1}; for (int k_ = 0; k_ < 4; k_++) {{"
                      f" {X(ops[0])}.u32[k_] = b0_.u32[k_] > 31 ? 0 : a0_.u32[k_] {o} b0_.u32[k_]; {H(ops[0])}.u32[k_] = b1_.u32[k_] > 31 ? 0 : a1_.u32[k_] {o} b1_.u32[k_]; }} }}")
            return
        # Lane-wise: run the legacy semantics on each 128-bit lane (src1 copied into a temporary first).
        lanewise = {"pcmpeqb", "pcmpeqw", "pcmpeqd", "pcmpeqq", "pcmpgtd", "pand", "pandn", "por", "pxor", "paddd",
                    "paddq", "psubb", "psubd", "psubq", "pminud", "pmaxsd", "maxps", "minps", "addps", "subps", "mulps",
                    "andps", "orps", "xorps", "andnps", "pshufb", "pshufd", "shufps", "psrld", "pslld", "psrlq",
                    "psllq", "psrad", "psadbw", "blendvps", "pblendvb", "blendvpd", "cmpeqps", "cmpgt_oqps",
                    "cmpltps", "cmpleps", "unpcklps", "punpcklqdq", "punpckldq", "punpcklwd",
                    "pminsb", "pmaxsb", "pminub", "pmaxub", "pminsw", "pmaxsw", "pminuw", "pmaxuw", "pminsd", "pmaxud",
                    "pcmpgtb", "pcmpgtw", "pcmpgtq", "paddb", "paddw", "psubw", "minpd", "maxpd", "shufpd", "phaddw",
                    "phaddd", "packsswb", "packuswb", "packssdw", "pshufhw", "pshuflw", "cmpgt_oqpd", "cmpeqpd",
                    "andpd", "orpd", "xorpd", "andnpd", "addpd", "subpd", "mulpd",
                    # 1.2.13 animation sampling (SamplePoseLanes, Slerp)
                    "unpckhps", "divps", "sqrtps", "roundps", "cmpgeps", "cmpgtps"}
        if base not in lanewise:
            raise Unsupported(f"{m} ymm")
        imm_ops = [o for o in ops[1:] if o.type == x86.X86_OP_IMM]
        reg_ops = [o for o in ops[1:] if o.type != x86.X86_OP_IMM]
        # pshufd keeps its source operand; a shift by imm runs as legacy "psrld t, imm" on the copy (a second register
        # operand would make it the shift-by-xmm form)
        unary = base in ("pshufd", "pshufhw", "pshuflw", "sqrtps", "roundps")
        srcs = [lo_hi_src(o) if o.type != x86.X86_OP_REG or self.is_ymm(o) else (X(o), X(o)) for o in reg_ops]
        if base in ("psrld", "pslld", "psrlq", "psllq", "psrad") and reg_ops[-1].type == x86.X86_OP_MEM:
            srcs[-1] = (srcs[-1][0],) * 2  # the m128 count applies to both lanes (not [a+16] for the upper one)
        self.emit("{")
        for lane in (0, 1):
            self.emit(f"Xmm l{lane}t_ = {srcs[0][lane]};")
        for lane in (0, 1):
            t = XReg(f"l{lane}t_")
            rest = [XReg(f"(({s[lane]}))") for s in srcs[1:]]
            if unary:
                self.sse_op(base, [t, XReg(f"(({srcs[0][lane]}))")] + imm_ops, i, vex=True)
            else:
                self.sse_op(base, [t] + rest + imm_ops, i, vex=True)
        self.emit(f"{X(ops[0])} = l0t_; {H(ops[0])} = l1t_; }}")

    # ---- register sync (docs/TODO.md 5) -------------------------------------------------------
    def dirty_stores(self, body, first, falls):
        """{store marker line: GPRs that may differ from c->r there}. A forward may-analysis over the instructions:
        a register gets dirty when a line assigns its local, and every reload marker makes all clean again (after a
        call, live mode trusts the callee-saved ones: c->r was stored before the call and the callee returns it).
        Seeds: the entry and every seh landing target (the landing reloads all GPRs from CPU) start clean; an
        instruction still unreached after that (no path the gotos show) starts all-dirty, and the fixpoint reruns
        (seh_test: TryUnpackInto's `xor al, al`, reached only through its landing, must reach the ret's store)."""
        ranges = {a: (first[a], first[body[k + 1]] if k + 1 < len(body) else len(self.lines)) for k, a in enumerate(body)}
        succs = {}
        for a in body:
            lo, hi = ranges[a]
            ss = {int(g, 16) for ln in self.lines[lo:hi] if isinstance(ln, str) for g in GOTO_RE.findall(ln)}
            if falls.get(a) in self.body_set:
                ss.add(falls[a])
            succs[a] = ss & self.body_set
        seeds = [self.start] + [a for a in self.p.conts_of.get(self.start, ()) if a in self.body_set]
        dirty_at, dirty_in, work = {}, {a: frozenset() for a in seeds}, list(seeds)
        while True:
            if not work:
                rest = [a for a in body if a not in dirty_in]
                if not rest:
                    break
                dirty_in[rest[0]] = frozenset(GPR + XN)
                work.append(rest[0])
                continue
            a = work.pop()
            d = set(dirty_in[a])
            lo, hi = ranges[a]
            for k in range(lo, hi):
                ln = self.lines[k]
                if isinstance(ln, str):
                    d |= reg_writes(ln.split("//", 1)[0]) | xmm_writes(ln.split("//", 1)[0])
                elif ln[0] == "out":
                    dirty_at[k] = dirty_at.get(k, frozenset()) | d
                elif ln[0] == "in":
                    d = set()
            for b in succs[a]:
                old = dirty_in.get(b)
                new = frozenset(d) if old is None else old | d
                if new != old:
                    dirty_in[b] = new
                    work.append(b)
        return dirty_at

    # ---- function --------------------------------------------------------------------------
    def lift(self):
        body = self.p.function_body(self.start)
        self.body_set = set(body)
        prev_falls_to = None
        unsupported = []
        first, falls = {}, {}  # instruction -> its label line; -> the instruction it falls through to
        for a in body:
            i = self.p.decode(a)
            self.cur = i
            if prev_falls_to is not None and prev_falls_to != a:
                self.emit(self.goto(prev_falls_to))
            first[a] = len(self.lines)
            self.lines.append(f"L_{a:x}: ;  // {i.mnemonic} {i.op_str}")
            n_lines = len(self.lines)
            bad = False
            try:
                self.lift_insn(i)
            except Unsupported as e:
                msg = str(e)
                if any(k in msg for k in ("outside body", "undecoded", "outside the module")):
                    raise Unsupported(f"{a:#x} {i.mnemonic} {i.op_str}: {e}")
                del self.lines[n_lines:]
                txt = f"{i.mnemonic} {i.op_str}".replace('"', "").replace("\\", "")
                self.sync_out()
                self.emit(f'guest_unimpl(c, {a:#x}ull, "{txt}"); return;')
                unsupported.append(f"{i.mnemonic}")
                bad = True
            m = ALIASES.get(i.mnemonic, i.mnemonic)
            ends = bad or m in ("jmp", "ret", "int3", "ud2", "hlt") or (m == "int" and i.op_str == "0x29") \
                or m.startswith("notrack jmp")
            if self.p.is_noreturn_call(a) and not ends:
                self.sync_out()
                self.emit(f"guest_unimpl(c, {a:#x}ull, \"noreturn call returned\"); return;")
                ends = True
            prev_falls_to = falls[a] = None if ends else a + i.size
        if prev_falls_to is not None:
            if self.p.is_func(prev_falls_to):
                self.call_direct(prev_falls_to, 0, tail=True)
            else:
                raise Unsupported(f"falls off end at {prev_falls_to:#x}")
        self.unsupported = unsupported
        dirty_at = self.dirty_stores(body, first, falls) if self.p.sync_mode != "full" else {}
        self.labels.add(self.start)
        self.labels.update(self.p.conts_of.get(self.start, ()))
        xs = sorted(self.xmm_used)
        out = [f"void F_{self.start:x}(CPU *restrict c) {{"]
        out.append("  uint64_t " + ", ".join(f"{r}=c->{r}" for r in GPR) + ";")
        out.append("  uint8_t cf=0, zf=0, sf=0, of=0, pf=0; (void)cf; (void)zf; (void)sf; (void)of; (void)pf;")
        if xs:
            out.append("  Xmm " + ", ".join(f"x{n}=c->xmm[{n}]" for n in xs) + ";")
        if self.ymm_used and xs:
            out.append("  Xmm " + ", ".join(f"y{n}=c->ymmh[{n}]" for n in xs) + ";")
        lands = sorted(self.p.conts_of.get(self.start, ()))
        if lands:  # runtime/seh.c resume(): the registers of the target context are in CPU
            out.append("  SehLanding sl_ __attribute__((cleanup(seh_leave)));")
            out.append("  seh_enter(c, &sl_, rsp);")
            out.append("  if (__builtin_expect(_setjmp(sl_.jb), 0)) {")
            out.append("    " + " ".join(f"{r}=c->{r};" for r in GPR) + "".join(f" x{n}=c->xmm[{n}];" for n in xs)
                       + ("".join(f" y{n}=c->ymmh[{n}];" for n in xs) if self.ymm_used else ""))
            out.append("    switch (sl_.target) {")
            for a in lands:
                out.append(f"    case {a:#x}ull: goto L_{a:x};")
            out.append("    }")
            out.append('    guest_unimpl(c, sl_.target, "landing target");')
            out.append("  }")
        if body[0] != self.start:
            out.append(f"  goto L_{self.start:x};")
        for k, ln in enumerate(self.lines):
            if isinstance(ln, tuple):
                if ln[0] == "out":
                    regs = [r for r in GPR if r in dirty_at.get(k, GPR)]
                    xo = [n for n in xs if f"x{n}" in dirty_at.get(k, XN)] if Y1 != "off" and self.p.sync_mode != "full" else xs
                    chk = ""
                    if self.p.sync_mode == "check":  # verify the skipped stores, then store all (behaves as full)
                        chk = " ".join(f'if (c->{r} != {r}) sync_fail({self.start:#x}ull, "{r} store", c->{r}, {r});'
                                       for r in GPR if r not in regs) + " "
                        chk += "".join(f'if (c->xmm[{n}].u64[0] != x{n}.u64[0] || c->xmm[{n}].u64[1] != x{n}.u64[1]) '
                                       f'sync_fail({self.start:#x}ull, "x{n} store", c->xmm[{n}].u64[0], x{n}.u64[0]); '
                                       for n in xs if n not in xo)
                        regs, xo = GPR, xs
                    out.append("  " + chk + " ".join(f"c->{r}={r};" for r in regs) + "".join(f" c->xmm[{n}]=x{n};" for n in xo)
                               + ("".join(f" c->ymmh[{n}]=y{n};" for n in xs) if self.ymm_used else ""))
                elif ln[0] == "in":
                    mode, regs, chk, xi = self.p.sync_mode if ln[1] else "full", GPR, "", xs
                    if mode == "live":
                        regs = [r for r in GPR if r not in SAVED]
                        if Y1 == "dirty+saved":
                            xi = [n for n in xs if n not in XSAVED]
                    elif mode == "check":
                        chk = " ".join(f'if (c->{r} != {r}) sync_fail({ln[2]:#x}ull, "{r}", c->{r}, {r});' for r in SAVED) + " "
                        if Y1 == "dirty+saved":
                            chk += "".join(f'if (c->xmm[{n}].u64[0] != x{n}.u64[0] || c->xmm[{n}].u64[1] != x{n}.u64[1]) '
                                           f'sync_fail({ln[2]:#x}ull, "x{n}", c->xmm[{n}].u64[0], x{n}.u64[0]); '
                                           for n in xs if n in XSAVED)
                    out.append("  " + chk + " ".join(f"{r}=c->{r};" for r in regs) + "".join(f" x{n}=c->xmm[{n}];" for n in xi)
                               + ("".join(f" y{n}=c->ymmh[{n}];" for n in xs) if self.ymm_used else ""))
                elif ln[0] == "vzu":
                    out.append("  " + " ".join(f"y{n} = (Xmm){{0}};" for n in xs))
                elif ln[0] == "zu":
                    # shortcut: VEX.128 zeroing of bits 255:128 is kept only in functions that use ymm; elsewhere the
                    # upper halves are not modelled (MSVC treats them as volatile, nothing reads them across a call)
                    if self.ymm_used:
                        out.append(f"  y{ln[1]} = (Xmm){{0}};")
                continue
            mm = re.match(r"L_([0-9a-f]+): ;", ln)
            if mm and int(mm.group(1), 16) not in self.labels:
                out.append("  /* " + ln.split("// ", 1)[1].replace("*/", "* /") + " */")
            else:
                out.append(ln)
        out.append("}")
        return "\n".join(out)


def gpr_op(lifter, name, size):
    """A fake register operand for writing rax/eax/ax/al (cmpxchg)."""
    class Op:
        type = x86.X86_OP_REG
        reg = {8: x86.X86_REG_RAX, 4: x86.X86_REG_EAX, 2: x86.X86_REG_AX, 1: x86.X86_REG_AL}[size]
    Op.size = size
    return Op


def lift_one(prog, addr):
    return FnLifter(prog, addr).lift()


if __name__ == "__main__":
    prog = Program()
    for a in sys.argv[1:]:
        print(lift_one(prog, int(a, 16)))
