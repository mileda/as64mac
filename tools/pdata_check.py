"""`.pdata` cross-check (docs/TODO.md 5): the live register sync (AS64MAC_SYNC=live) trusts the Win64 ABI that a callee
returns rbx rbp rsi rdi r12-r15 unchanged. For every lifted function of a module, the callee-saved GPRs its
instructions write (capstone's register access, implicit writes included) are compared with the ones its UNWIND_INFO
saves (UWOP_PUSH_NONVOL / UWOP_SAVE_NONVOL / _FAR, chained unwind info followed; every .pdata entry the body touches).
A written register the unwind info doesn't save, and that the function doesn't restore itself (push/pop, a stack slot
or a volatile register it copied it to), is listed: a leaf without .pdata counts too.

  python -I tools/pdata_check.py [module ...]     -> build/pdata_check/<module>.txt, summary on stdout

Each listed function gets a class: `pushpop` / `stack` / `viareg` are self-restores the unwind info doesn't describe
(not an ABI break for the caller: the value comes back), `none` restores nothing (read the function: setjmp/longjmp,
hand-written asm, a value returned in a callee-saved register, or a real violation).
"""
import collections
import re
import bisect
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import lift  # noqa: E402
from pe import MILES, ROOT, build_dir  # noqa: E402

OUT = ROOT / "build" / "pdata_check"
SAVED = set(lift.SAVED)
UNW_REG = lift.GPR  # UNWIND_CODE register numbers: rax rcx rdx rbx rsp rbp rsi rdi r8-r15
NV_NAMES = {n for n, (r, _, _) in lift.REG.items() if r in SAVED}
NV_TEXT = re.compile(r"\b(" + "|".join(sorted(NV_NAMES, key=len, reverse=True)) + r")\b")
# instructions that write a callee-saved GPR without naming it
IMPLICIT = ("cpuid", "movs", "stos", "lods", "scas", "cmps", "rep", "leave", "enter", "xchg", "cmpxchg", "pop",
            "rdmsr", "xgetbv", "rdtscp", "insb", "outsb")
# slots a UNWIND_CODE takes (op -> count; ALLOC_LARGE by its info)
SLOTS = {0: 1, 2: 1, 3: 1, 4: 2, 5: 3, 6: 2, 7: 3, 8: 2, 9: 3, 10: 1}


def unwind_saves(img, uw, seen=None):
    """Callee-saved GPRs the UNWIND_INFO at VA uw (and the ones it chains to) saves; (saved, frame register or None)."""
    seen = seen or set()
    if uw in seen:
        return set(), None
    seen.add(uw)
    m, o = img.mem, uw - img.base
    ver, flags, n, fr = m[o] & 7, m[o] >> 3, m[o + 2], m[o + 3] & 15
    saved, k = set(), 0
    while k < n:
        op, info = m[o + 4 + 2 * k + 1] & 15, m[o + 4 + 2 * k + 1] >> 4
        if op in (0, 4, 5):  # PUSH_NONVOL, SAVE_NONVOL, SAVE_NONVOL_FAR
            saved.add(UNW_REG[info])
        if op == 1:
            k += 2 if info == 0 else 3
        elif op == 6 and ver == 2:  # UWOP_EPILOG (version 2): one slot
            k += 1
        else:
            k += SLOTS.get(op, 1)
    frame = UNW_REG[fr] if fr else None
    if flags & 4:  # CHAININFO: a RUNTIME_FUNCTION after the codes (their count rounded up to even)
        c = o + 4 + 2 * (n + (n & 1))
        _, _, u2 = struct.unpack_from("<III", m, c)
        s2, _ = unwind_saves(img, img.base + (u2 & ~1), seen)
        saved |= s2
    return saved, frame


def chain_root(img, uw):
    """UNWIND_INFO VA at the end of uw's CHAININFO chain."""
    for _ in range(32):
        o = uw - img.base
        if not img.mem[o] >> 3 & 4:
            return uw
        n = img.mem[o + 2]
        uw = img.base + (struct.unpack_from("<III", img.mem, o + 4 + 2 * (n + (n & 1)))[2] & ~1)
    return uw


def main():
    mods = sys.argv[1:] or ["as64", "icuuc77", "icuin77", "vcomp140", *MILES]
    OUT.mkdir(parents=True, exist_ok=True)
    syms = {}
    for line in open(ROOT / "build" / "syms.tsv"):
        f = line.rstrip("\n").split("\t")
        if len(f) >= 4 and f[2] == "func":
            syms[0x140000000 + int(f[0], 16)] = f[3]
    total = collections.Counter()
    for mod in mods:
        prog = lift.Program(mod)
        img = prog.img
        names = dict(syms) if mod == "as64" else {a: n[0] for a, n in img.exports.items()}
        pd = img.pdata
        begins = [b for b, _, _ in pd]
        def entry_at(a):
            i = bisect.bisect_right(begins, a) - 1
            return pd[i] if i >= 0 and pd[i][0] <= a < pd[i][1] else None

        starts = sorted(s for s in prog.all_starts if prog.t_lo <= s < prog.t_hi)
        cls = collections.Counter()
        rows = []
        nleaf = skipped = checked = 0
        parser_bad = []  # self-check of unwind_saves: a function's leading pushes of callee-saved GPRs must be saved
        for s in starts:
            e0 = entry_at(s)
            if e0 and e0[0] == s:
                pushed, a = set(), s
                while a in prog.insns and prog.insns[a][1] == "push" and prog.insns[a][2] in SAVED:
                    pushed.add(prog.insns[a][2])
                    a += prog.insns[a][0]
                checked += bool(pushed)
                if pushed - unwind_saves(img, e0[2])[0]:
                    parser_bad.append(s)
            try:
                body = prog.function_body(s)
            except lift.Unsupported:
                skipped += 1
                continue
            wrote = collections.defaultdict(list)  # reg -> addresses
            texts = []
            for a in body:
                _, mnem, ops = prog.insns[a]
                texts.append((a, mnem, ops))
                if not (NV_TEXT.search(ops) or mnem.split(" ")[-1].startswith(IMPLICIT) or mnem.startswith("rep")):
                    continue
                i = prog.decode(a)
                _, w = i.regs_access()
                for r in w:
                    n = i.reg_name(r)
                    if n in lift.REG and lift.REG[n][0] in SAVED:
                        wrote[lift.REG[n][0]].append(a)
            if not wrote:
                continue
            # the pdata entries of this function: the one at its start and the fragments chained to it (an entry that
            # belongs to another function, a shared tail, doesn't add its saves)
            own = entry_at(s)
            ents = {e for e in (entry_at(a) for a in body) if e and (e == own or chain_root(img, e[2]) == (own and own[2]))}
            saved, frames = set(), set()
            for e in ents:
                sv, fr = unwind_saves(img, e[2])
                saved |= sv
                if fr:
                    frames.add(fr)
            if not ents:
                nleaf += 1
            bad = sorted(set(wrote) - saved)
            if not bad:
                continue
            kinds = {}
            for r in bad:
                pushes = any(m == "push" and o == r for _, m, o in texts)
                pops = any(m == "pop" and o == r for _, m, o in texts)
                st_save = {o.split(",")[0] for _, m, o in texts if m == "mov" and re.fullmatch(rf"qword ptr \[rsp[^\]]*\], {r}", o)}
                st_load = {o.split(", ", 1)[1] for _, m, o in texts if m == "mov" and re.fullmatch(rf"{r}, qword ptr \[rsp[^\]]*\]", o)}
                vr_save = {o.split(",")[0] for _, m, o in texts if m == "mov" and re.fullmatch(rf"(rax|rcx|rdx|r8|r9|r10|r11), {r}", o)}
                vr_load = {o.split(", ")[1] for _, m, o in texts if m == "mov" and re.fullmatch(rf"{r}, (rax|rcx|rdx|r8|r9|r10|r11)", o)}
                if pushes and pops:
                    kinds[r] = "pushpop"
                elif st_save & st_load:
                    kinds[r] = "stack"
                elif vr_save & vr_load:
                    kinds[r] = "viareg"
                else:
                    kinds[r] = "none"
            worst = "none" if "none" in kinds.values() else sorted(set(kinds.values()))[0]
            cls[worst] += 1
            first = {r: wrote[r][0] for r in bad}
            rows.append((worst, s, names.get(s, ""), "leaf" if not ents else f"{len(ents)} pdata", saved, frames, kinds, first, len(body)))
        rows.sort(key=lambda r: (r[0] != "none", r[1]))
        with open(OUT / f"{mod}.txt", "w") as f:
            f.write(f"{mod}: unwind parser self-check: {checked} functions start with pushes of callee-saved GPRs, "
                    f"{len(parser_bad)} of them not in their unwind saves {[hex(a) for a in parser_bad[:10]]}; "
                    f"{skipped} functions skipped (body not decodable)\n")
            f.write(f"{mod}: {len(starts)} functions ({nleaf} without .pdata that write a callee-saved GPR); "
                    f"{len(rows)} write a callee-saved GPR their unwind info doesn't save: "
                    + ", ".join(f"{k} {v}" for k, v in sorted(cls.items())) + "\n")
            f.write("class   function            name / pdata / unwind-saved / frame reg / unsaved writes (reg:class@first write) / insns\n")
            for worst, s, nm, pdn, saved, frames, kinds, first, nb in rows:
                f.write(f"{worst:7} {s:#x} {nm[:70]!r} {pdn} saved={','.join(sorted(saved)) or '-'} frame={','.join(frames) or '-'} "
                        + " ".join(f"{r}:{kinds[r]}@{first[r]:#x}" for r in sorted(kinds)) + f" n={nb}\n")
        assert not parser_bad, f"{mod}: unwind_saves misses leading pushes at {[hex(a) for a in parser_bad[:10]]}"
        print(f"{mod}: parser self-check {checked} prologues ok, {skipped} skipped; {len(rows)} functions write an unsaved callee-saved GPR: " + ", ".join(f"{k} {v}" for k, v in sorted(cls.items())))
        total.update(cls)
    print("total:", dict(total))


if __name__ == "__main__":
    main()
