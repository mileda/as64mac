"""Code coverage check: what discover.py did NOT decode. "0 stops, 0 failures" counts only the code that was found; a
function no seed reaches is never lifted (vcomp140 lacked 55 instructions until the 1.2.13 relocation seeds). Every
run of executable-section bytes that is neither a decoded instruction, an in-code jump table nor padding (0xcc / 0x90
/ 0, MSVC's multi-byte nops) is listed and judged:

  ref    a stored address points into it (a DIR64 relocation target, a qword in data, a rel32 call/jmp or a
         [rip + d] operand of decoded code, an export, a primary .pdata entry, an exception continuation): reachable code discovery missed.
         Always an error (exit 1).
  chain  holds a chained .pdata part's begin and nothing else points at it: a split-off tail nothing jumps to, or
         table data such an entry covers (discover.py does not seed chained parts for that reason)
  index  a switch's byte index table (`movzx r, byte ptr [base + idx + table rva]` in decoded code reads it): data
         MSVC puts after the jump table, which happens to decode
  code   decodes straight to ret/jmp/int3 (>= 3 instructions) but no stored address reaches it: dead code as far as
         the module itself says. A computed jump into it would stop by name ("no function at"), not silently.
  data   the rest (constants, strings)

  python -I tools/coverage_check.py [module ...]   -> build/coverage/<module>.txt, one line per module
"""
import pickle
import re
import struct
import sys
from pathlib import Path

import capstone

sys.path.insert(0, str(Path(__file__).parent))
from discover import ENDS, JUNK  # noqa: E402
from pe import ALIASES, MODULES, ROOT, build_dir, load  # noqa: E402

OUT = ROOT / "build" / "coverage"
PAD = (0xCC, 0x90, 0x00)
RIP = re.compile(r"\[rip ([+-]) (0x[0-9a-f]+)\]")
IDX = re.compile(r"^\w+, byte ptr \[\w+ \+ \w+ \+ (0x[0-9a-f]+)\]$")
md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)


def straight(img, text, t_lo, a, limit=64):
    """Number of instructions a straight-line decode from a takes to a ret/jmp/int3, or 0 if it hits junk first."""
    n = 0
    while n < limit and img.in_code(a):
        i = next(md.disasm(text[a - t_lo:a - t_lo + 16], a, 1), None)
        if i is None or i.mnemonic in JUNK or i.bytes[:2] == b"\0\0":
            return 0
        n += 1
        m = ALIASES.get(i.mnemonic, i.mnemonic)
        if m in ENDS or m == "jmp":
            return n
        a += i.size
    return 0


def only_nops(text, t_lo, a, b):
    """The run [a, b) decodes exactly into nop instructions (MSVC's multi-byte alignment)."""
    n = 0
    for i in md.disasm(text[a - t_lo:b - t_lo], a):
        if i.mnemonic != "nop":
            return False
        n += i.size
    return n == b - a


def check(module):
    img = load(module)
    d = pickle.load(open(build_dir(module) / "discover.pkl", "rb"))
    insns = d["insns"]
    t_lo, t_hi = img.code_span()
    text = img.read(t_lo, t_hi - t_lo)
    cov = bytearray(t_hi - t_lo)
    for a, (s, _, _) in insns.items():
        cov[a - t_lo:a - t_lo + s] = b"\1" * s
    for tbl, tgts in d["jump_tables"].values():
        if img.in_code(tbl):
            cov[tbl - t_lo:tbl - t_lo + 4 * len(tgts)] = b"\1" * (4 * len(tgts))
    for i in range(len(cov)):  # the gaps between code sections inside the span are not code
        if not cov[i] and not img.in_code(t_lo + i):
            cov[i] = 1

    # stored addresses: relocations, aligned qwords in data sections, rel32 branch targets of decoded code
    refs, index = {img.u64(r) for r in img.relocs}, set()
    for name, lo, hi, s in img.sections:
        if name in (".pdata", ".rsrc") or s.Characteristics & 0x20000000 or not s.SizeOfRawData:
            continue
        raw = img.read(lo, min(hi - lo, s.SizeOfRawData) & ~7)
        refs.update(struct.unpack_from(f"<{len(raw) // 8}Q", raw))
    for a, (s, m, op) in insns.items():
        if op.startswith("0x") and (m.startswith("j") or m == "call"):
            try:
                refs.add(int(op, 16))
            except ValueError:
                pass
        if m == "movzx":
            r = IDX.match(op)
            if r and img.in_code(img.base + int(r.group(1), 16)):
                index.add(img.base + int(r.group(1), 16))
        r = RIP.search(op)  # lea rcx, [rip + d] / mov [rip - d]: an address taken
        if r:
            refs.add(a + s + (int(r.group(2), 16) if r.group(1) == "+" else -int(r.group(2), 16)))
    refs.update(img.exports)
    refs.update(b for b, _, u in img.pdata if not img.unwind_flags(u) & 4)
    from ehinfo import analyse as eh_analyse  # where an unwind resumes: __except bodies, catch continuations
    refs.update(eh_analyse(module, with_setjmp=False)[0])
    chained = set(d["chained"])

    runs, i = [], 0
    while i < len(cov):
        if cov[i] or text[i] in PAD:
            i += 1
            continue
        j = i
        while j < len(cov) and not cov[j]:
            j += 1
        # trim trailing padding
        k = j
        while k > i and text[k - 1] in PAD:
            k -= 1
        a, b = t_lo + i, t_lo + k
        if only_nops(text, t_lo, a, t_lo + j):  # multi-byte nop alignment between functions (its 0 bytes untrimmed)
            i = j
            continue
        hit = sorted(r for r in refs if a <= r < b)
        starts = [a] + [x for x in range((a + 15) & ~15, b, 16)]
        code = max((straight(img, text, t_lo, x), x) for x in starts)
        kind = "ref" if hit else "chain" if any(a <= c < b for c in chained) else \
            "index" if any(t <= a < t + 256 and all(text[x - t_lo] in PAD for x in range(t, a)) for t in index) \
            else "code" if code[0] >= 3 else "data"  # a table's leading 0 entries are trimmed as padding
        runs.append((kind, a, b - a, hit[:4], code))
        i = j
    return runs


def main():
    mods = sys.argv[1:] or [m for m in MODULES if m != "icudt77"]
    OUT.mkdir(parents=True, exist_ok=True)
    bad = 0
    for m in mods:
        runs = check(m)
        with open(OUT / f"{m}.txt", "w") as f:
            for kind, a, n, hit, (ni, at) in runs:
                f.write(f"{kind:5} {a:#x} {n:6} bytes  refs {[hex(h) for h in hit]}  straight {ni} insns at {at:#x}\n")
        by = {k: [r for r in runs if r[0] == k] for k in ("ref", "chain", "index", "code", "data")}
        bad += len(by["ref"])
        print(f"{m:10} unexplained {sum(r[2] for r in runs):>7,} B: " +
              ", ".join(f"{k} {len(v)} ({sum(r[2] for r in v):,} B)" for k, v in by.items()))
        for r in by["ref"][:8]:
            print(f"    MISSING {r[1]:#x} {r[2]} bytes, referenced from {[hex(h) for h in r[3]]}")
    print("ok: no referenced code left undecoded" if not bad else f"FAIL: {bad} referenced runs undecoded")
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
