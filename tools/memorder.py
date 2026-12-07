"""Memory-ordering audit (x86-64 port of ~/mow4mac/tools/memorder.py): find the guest instructions whose plain loads
and stores take part in lock-free synchronisation, so the lifter gives them x86 (TSO) ordering on ARM64.

x86 keeps loads in order, stores in order, and stores after earlier loads; ARM64 and the C compiler keep none of that
for plain accesses. Locked instructions are already seq_cst host atomics (cpu.h lk_*), so what can break is the plain
side of a lock-free protocol: a flag polled with `mov`, a lock released with `mov [lock], 0`. MSVC compiles
std::atomic loads and release stores (and volatile accesses) to plain `mov`, so they are found by what surrounds them:

  locked  a function with a locked instruction or `xchg mem`: all of its instructions.
  yield   a loop that calls Sleep / SwitchToThread (directly or through a register loaded from the IAT slot) or holds
          a `pause` (_mm_pause spin-waits): the loop's instructions.
  spin    a loop with no stores, no calls and no register carried between iterations that loads a non-stack address:
          only another thread can end it (clang hoists the load and compiles it to `b .`). The loop's instructions.
  global  a load or store of a global some locked instruction also operates on.
  waited  a load or store of a global whose address (`lea rcx, [rip + g]`) is passed to a function with a yield loop:
          MSVC magic statics poll the guard plainly (`cmp [guard], epoch; jg _Init_thread_header`) and then read the
          object, which needs acquire on ARM64.

The lifter (FnLifter.order) gives these instructions acquire loads / release stores for their non-rsp integer
accesses (cpu.h rd*_acq / wr*_rel: LDAPR/STLR, which allow only TSO's store->load reordering). SSE memory operands
and string ops stay plain.

shortcut: a flag on the heap polled with a plain `mov` outside a yield/spin loop, in a function with no locked
instruction, and its writer's plain stores, are not found (no rip address to follow); yield calls through a
`jmp [slot]` thunk (as64 1.2.15 0x140fb0dc0 WaitOnAddress) are not seen as yields. Checked 2026-12-01 (TODO 87): every as64
caller of the WaitOnAddress / WakeByAddressAll wrappers (24) is a `locked` function, condition-variable wakes go through
mutex-protected state, and _Init_thread_footer's guard store is published by the host SRW lock's casal. Upgrade if a
race shows up on ARM64 that x86 hides.

  python -I tools/memorder.py [module] [-v]    report; caches build/<module>/memorder.pkl
"""
import pickle
import re
import sys
from collections import defaultdict
from pathlib import Path

from capstone import x86

sys.path.insert(0, str(Path(__file__).parent))
from pe import build_dir  # noqa: E402

YIELD_IMPORTS = {"Sleep", "SleepEx", "SwitchToThread", "WaitOnAddress", "SleepConditionVariableSRW",
                 "SleepConditionVariableCS"}
MEM = re.compile(r"\[([^\]]*)\]")
RIP = re.compile(r"rip ([+-]) (0x[0-9a-f]+|\d+)$")
VERSION = 2


def is_locked(m, o):
    return m.startswith("lock ") or (m == "xchg" and "ptr" in o)


def rip_target(a, s, o):
    """The absolute address of a `[rip +- d]` operand, else None."""
    mm = MEM.search(o)
    r = mm and RIP.fullmatch(mm.group(1))
    if not r:
        return None
    d = int(r.group(2), 0)
    return a + s + (d if r.group(1) == "+" else -d)


def writes_memory(m, o):
    """Conservative: does this instruction (as text) possibly store to memory?"""
    if m in ("push", "call") or m.startswith(("stos", "movs", "rep", "lock")):
        return True
    if "ptr" not in o:
        return False
    if m in ("cmp", "test") or m.startswith(("j", "cvt", "ucomi", "comi", "prefetch")):
        return False
    return o.split(",")[0].find("ptr") >= 0  # memory destination


def successors(prog, a, bset):
    s, m, o = prog.insns[a]
    out = []
    if m == "jmp":
        if a in prog.jump_tables:
            out = list(prog.jump_tables[a][1])
        elif o.startswith("0x"):
            out = [int(o, 16)]
    elif m.startswith("ret") or m in ("int3", "ud2", "hlt") or (m == "int" and o == "0x29") or prog.is_noreturn_call(a):
        out = []
    else:
        out = [a + s]
        if (m.startswith("j") or m in ("loop", "jecxz", "jrcxz")) and o.startswith("0x"):
            out.append(int(o, 16))
    return [x for x in out if x in bset]


def loops(prog, body):
    """For every back edge a -> t (t <= a), the instructions on some path t -> ... -> a: (header, sorted list)."""
    bset = set(body)
    succ = {a: successors(prog, a, bset) for a in body}
    pred = defaultdict(list)
    for a, ss in succ.items():
        for t in ss:
            pred[t].append(a)
    for a in body:
        for t in succ[a]:
            if t > a:
                continue
            fwd, work = {t}, [t]
            while work:
                for y in succ[work.pop()]:
                    if y not in fwd:
                        fwd.add(y); work.append(y)
            if a not in fwd:
                continue
            back, work = {a, t}, [a]
            while work:
                for y in pred[work.pop()]:
                    if y not in back and y in fwd:
                        back.add(y); work.append(y)
            yield t, sorted(back)


def full(r):
    from lift import REG
    return REG[r][0] if r in REG else r


def regs(i, which):
    return {full(i.reg_name(k)) for k in i.regs_access()[which]} - {"rflags", "eflags"}


def spin_loop(prog, header, region):
    """No stores, no calls, no register carried from one iteration to the next, and a non-stack load: every iteration
    is identical, so only another thread's store can end it."""
    ins = prog.insns
    if any(writes_memory(ins[x][1], ins[x][2]) for x in region):
        return False
    dec = {x: prog.decode(x) for x in region}
    w_all = set().union(*(regs(i, 1) for i in dec.values()))
    written, load = set(), False
    for x in [x for x in region if x >= header] + [x for x in region if x < header]:
        i = dec[x]
        r, w = regs(i, 0), regs(i, 1)
        ops = i.op_str.split(", ")
        if i.mnemonic.startswith(("xor", "sub", "pxor", "xorps")) and len(ops) == 2 and ops[0] == ops[1]:
            r = set()  # xor r, r
        if (r - written) & w_all:
            return False  # reads a value from the previous iteration
        written |= w
        for op in i.operands:
            if op.type == x86.X86_OP_MEM and not i.mnemonic.startswith("lea"):
                base = {i.reg_name(k) for k in (op.mem.base, op.mem.index) if k}
                if "rsp" not in base and op.mem.segment != x86.X86_REG_GS:
                    load = True
    return load


def analyse(prog):
    ins = prog.insns
    yield_slots = {s for s, (_, n) in prog.img.imports.items() if n in YIELD_IMPORTS}
    reasons, ordered, locked_globals = defaultdict(set), set(), set()
    addrs = sorted(ins)
    index = {a: k for k, a in enumerate(addrs)}
    for a, (s, m, o) in ins.items():
        if not is_locked(m, o):
            continue
        g = rip_target(a, s, o)
        if g is not None:
            locked_globals.add(g)
            continue
        mm = MEM.search(o)
        if mm and re.fullmatch(r"r\w+", mm.group(1)):  # `lea rcx, [rip + g]; lock xadd [rcx], eax`
            for b in addrs[max(0, index[a] - 6):index[a]][::-1]:
                bs, bm, bo = ins[b]
                if bo.split(", ")[0] == mm.group(1):
                    if bm == "lea" and (g := rip_target(b, bs, bo)) is not None:
                        locked_globals.add(g)
                    break
    for f in sorted(prog.all_starts):
        try:
            body = prog.function_body(f)
        except Exception:
            continue
        for a in body:
            s, m, o = ins[a]
            if is_locked(m, o):
                reasons[f].add("locked")
            if rip_target(a, s, o) in locked_globals:
                reasons[f].add("global")
                ordered.add(a)
        if "locked" in reasons[f]:
            ordered.update(body)
        # yield calls: `call [rip + slot]`, or through a register loaded from the slot
        ycall = {a for a in body if ins[a][1] == "call" and rip_target(a, *ins[a][::2]) in yield_slots}
        yregs = {ins[a][2].split(", ")[0] for a in body if ins[a][1] == "mov" and rip_target(a, *ins[a][::2]) in yield_slots}
        for t, region in loops(prog, body):
            if any(x in ycall or (ins[x][1] == "call" and ins[x][2] in yregs) or ins[x][1] == "pause" for x in region):
                reasons[f].add("yield")
                ordered.update(region)
            elif spin_loop(prog, t, region):
                reasons[f].add("spin")
                ordered.update(region)
    # waited: globals handed to a waiting function (magic-static guards for _Init_thread_header)
    waiters = {f for f, r in reasons.items() if "yield" in r}
    waited = set()
    for a, (s, m, o) in ins.items():
        if m == "call" and o.startswith("0x") and int(o, 16) in waiters:
            for b in addrs[max(0, index[a] - 6):index[a]][::-1]:
                bs, bm, bo = ins[b]
                if bo.startswith("rcx, "):
                    if bm == "lea" and (g := rip_target(b, bs, bo)) is not None:
                        waited.add(g)
                    break
    hits = {a for a, (s, m, o) in ins.items() if m != "lea" and rip_target(a, s, o) in waited}
    for f in sorted(prog.all_starts):  # attribution for the report only
        try:
            if hits & set(prog.function_body(f)):
                reasons[f].add("waited")
        except Exception:
            continue
    ordered |= hits
    return {f: r for f, r in reasons.items() if r}, ordered


def ordered_insns(prog):
    """(function -> reasons, set of instruction addresses to lift ordered), cached by discover.pkl's mtime."""
    cache = build_dir(prog.module) / "memorder.pkl"
    stamp = (build_dir(prog.module) / "discover.pkl").stat().st_mtime
    if cache.exists():
        d = pickle.load(open(cache, "rb"))
        if d.get("stamp") == stamp and d.get("version") == VERSION:
            return d["reasons"], d["ordered"]
    reasons, ordered = analyse(prog)
    pickle.dump({"stamp": stamp, "version": VERSION, "reasons": reasons, "ordered": ordered}, open(cache, "wb"))
    return reasons, ordered


def main():
    from lift import Program
    args = [a for a in sys.argv[1:] if not a.startswith("-")]
    prog = Program(args[0] if args else "as64")
    reasons, ordered = ordered_insns(prog)
    by = defaultdict(list)
    for f, r in reasons.items():
        for k in r:
            by[k].append(f)
    print(f"{prog.module}: {len(reasons)} functions, {len(ordered)} instructions ordered; "
          + ", ".join(f"{k} {len(v)}" for k, v in sorted(by.items())))
    if "-v" in sys.argv:
        for f in sorted(reasons):
            print(f"  {f:#x} {','.join(sorted(reasons[f]))}")


if __name__ == "__main__":
    main()
