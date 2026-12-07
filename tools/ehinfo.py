"""Where an exception unwind can resume a function (docs/TODO.md 12): the addresses RtlUnwindEx may restore as Rip in a
frame other than by a return. The lifter gives each function owning one a landing (runtime/seh.c) and a label there.

  C++ catch (FH4, __CxxFrameHandler4 / __GSHandlerCheck_EH4): the HandlerType4 continuation addresses; a handler that
      has none in its metadata returns it from the catch funclet (`lea rax, [rip + X]` before its `ret`).
  C++ catch (FH3, __CxxFrameHandler3 / __GSHandlerCheck_EH): the funclet returns it.
  __except (__C_specific_handler[_noexcept], __GSHandlerCheck_SEH): the scope table's JumpTarget.
  setjmp: the return address of each call to __intrinsic_setjmp (longjmp -> RtlUnwind to it).

Owner: the primary .pdata entry containing the address (following chained entries), i.e. the function discover seeds.

  continuations(module) -> {address: owner function start}, cached in build/<module>/ehinfo.pkl
  python tools/ehinfo.py [module]   summary
"""
import pickle
import struct
import sys
from bisect import bisect_right
from collections import Counter
from pathlib import Path

import capstone

sys.path.insert(0, str(Path(__file__).parent))

from pe import build_dir, load

VERSION = 2  # 2: folded FuncInfo4 read for every function using it
NEG = [1, 2, 1, 3, 1, 2, 1, 4, 1, 2, 1, 3, 1, 2, 1, 5]  # FH4 ReadUnsigned: encoded length by the low 4 bits


class Reader:
    def __init__(self, img, va):
        self.img, self.va = img, va

    def u(self):  # FH4 compressed unsigned
        n = NEG[self.img.read(self.va, 1)[0] & 15]
        b = self.img.read(self.va, n)
        self.va += n
        return struct.unpack("<I", b[1:5])[0] if n == 5 else int.from_bytes(b, "little") >> n

    def i32(self):
        v = struct.unpack("<i", self.img.read(self.va, 4))[0]
        self.va += 4
        return v

    def byte(self):
        v = self.img.read(self.va, 1)[0]
        self.va += 1
        return v


def handler_data(img, uw):
    """(handler VA, handler data VA) of the UNWIND_INFO at uw, or None."""
    flags, n = img.read(uw, 1)[0] >> 3, img.read(uw + 2, 1)[0]
    if not flags & 3:
        return None
    off = uw + 4 + 2 * ((n + 1) & ~1)
    return img.base + img.u32(off), off + 4


def fh4_continuations(img, fi, fstart):
    """Continuation addresses in FuncInfo4 at fi (function-relative ones from fstart), and the catch funclets whose
    handler entry has none (they return it)."""
    r = Reader(img, fi)
    hdr = r.byte()
    if hdr & 4:
        r.u()  # bbtFlags
    if hdr & 8:
        r.i32()  # dispUnwindMap
    tbm = r.i32() if hdr & 16 else 0
    out, funclets = [], []
    if not tbm:
        return out, funclets
    t = Reader(img, img.base + tbm)
    for _ in range(t.u()):
        t.u(), t.u(), t.u()  # tryLow, tryHigh, catchHigh
        h = Reader(img, img.base + t.i32())
        for _ in range(h.u()):
            hh = h.byte()
            if hh & 1:
                h.u()  # adjectives
            if hh & 2:
                h.i32()  # dispType
            if hh & 4:
                h.u()  # dispCatchObj
            handler = img.base + h.i32()
            n = (hh >> 4) & 3
            if not n:
                funclets.append(handler)
            for _ in range(n):
                out.append(img.base + h.i32() if hh & 8 else fstart + h.u())
    return out, funclets


def fh3_funclets(img, fi):
    """Catch funclets of FuncInfo (FH3, magic 0x1993052x) at fi."""
    ntry, tbm = img.u32(fi + 12), img.u32(fi + 16)
    out = []
    for k in range(ntry):
        e = img.base + tbm + 20 * k  # tryLow, tryHigh, catchHigh, nCatches, dispHandlerArray
        nc, ha = img.u32(e + 12), img.u32(e + 16)
        for j in range(nc):
            out.append(img.base + img.u32(img.base + ha + 20 * j + 12))  # HandlerType.dispOfHandler
    return out


def returned_addresses(img, md, funclet, end):
    """Code addresses a catch funclet loads into rax with `lea rax, [rip + X]` (its return value)."""
    out = []
    for i in md.disasm(img.read(funclet, end - funclet), funclet):
        if i.mnemonic == "lea" and i.op_str.startswith("rax, [rip"):
            out.append(i.address + i.size + i.disp)
        if i.mnemonic == "ret":
            break
    return out


def analyse(module, with_setjmp=True):
    img = load(module)
    names = {}
    if module == "as64":
        for ln in open(build_dir(module).parent / "syms.tsv"):
            p = ln.rstrip("\n").split("\t")
            if len(p) >= 4:
                names[img.base + int(p[0], 16)] = p[3]
    pdata = img.pdata
    begins = [b for b, e, u in pdata]

    def entry(a):
        k = bisect_right(begins, a) - 1
        return pdata[k] if k >= 0 and pdata[k][0] <= a < pdata[k][1] else None

    def owner(a):
        e = entry(a)
        while e:
            uw = e[2]
            if not (img.read(uw, 1)[0] >> 3) & 4:
                return e[0]
            n = img.read(uw + 2, 1)[0]
            cb = uw + 4 + 2 * ((n + 1) & ~1)  # chained RUNTIME_FUNCTION
            e = entry(img.base + img.u32(cb))
        return None

    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    md.detail = True
    # language handlers by what they are: the PDB names them in as64.exe; elsewhere (ICU) the handler is an import stub
    # (jmp [IAT]) whose import name says it
    imps = img.imports

    def stub(h):  # import name of a `jmp [IAT]` stub at h
        i = next(md.disasm(img.read(h, 6), h), None)
        if i and i.mnemonic == "jmp" and i.op_str.startswith("qword ptr [rip"):
            return imps.get(i.address + i.size + i.disp, ("", None))[1]
        return None

    def kind(h):
        nm = names.get(h) or stub(h)
        if nm is None:
            # the ICU DLLs' own __GSHandlerCheck / __GSHandlerCheck_EH4 (no PDB): the cookie check, then (EH4) a call
            # to the __CxxFrameHandler4 import
            calls = [stub(i.operands[0].imm) for i in md.disasm(img.read(h, 0x80), h)
                     if i.mnemonic == "call" and i.operands[0].type == capstone.x86.X86_OP_IMM]
            nm = "__GSHandlerCheck_EH4" if "__CxxFrameHandler4" in calls else \
                "__GSHandlerCheck" if img.read(h, 8) == bytes.fromhex("4883ec284d8b4138") else hex(h)
        return nm

    # A module with a static CRT and no PDB (the Miles DLLs): its own handlers are neither named nor import stubs, so
    # they are told by what every function using one passes as handler data: an FH3 FuncInfo (magic 0x1993052x) or a
    # C scope table (count, then {begin, end, filter, target} RVAs with begin/end inside that function).
    users = {}
    for b, e, uw in pdata:
        hd = handler_data(img, uw)
        if hd:
            users.setdefault(hd[0], []).append((b, e, hd[1]))

    def fh3(data):
        r = img.u32(data)
        return 0 < r < img.size - 4 and img.u32(img.base + r) in (0x19930520, 0x19930521, 0x19930522)

    def scope_table(b, e, data):
        n = img.u32(data)
        if not 0 < n < 64:
            return False
        for k in range(n):
            beg, end, flt, jt = (img.u32(data + 4 + 16 * k + 4 * j) for j in range(4))
            if not (b <= img.base + beg < img.base + end <= e and (flt == 1 or 0 < flt < img.size)
                    and (jt == 0 or b <= img.base + jt < e)):
                return False
        return True

    def structural(h):
        us = users.get(h, [])
        if us and all(fh3(d) for b, e, d in us):
            return "__CxxFrameHandler3"
        if us and all(scope_table(b, e, d) for b, e, d in us):
            return "__C_specific_handler"
        return None

    conts, stats, skipped = {}, Counter(), Counter()
    seen_fi, fh4_users = set(), {}
    for b, e, uw in pdata:
        hd = handler_data(img, uw)
        if not hd:
            continue
        h, data = hd
        nm = kind(h)
        if nm.startswith("0x"):
            nm = structural(h) or nm
        found, funclets = [], []
        if nm in ("__CxxFrameHandler4", "__GSHandlerCheck_EH4"):
            # keyed by function too: the linker folds identical FuncInfo4 of look-alike functions (xerces'
            # SG/IG/DGXMLScanner::scanDocument share one), and its continuations are offsets from each one's start
            fi = img.base + img.u32(data)
            if (fi, b) in seen_fi:
                continue
            seen_fi.add((fi, b))
            found, funclets = fh4_continuations(img, fi, b)
            stats["fh4 metadata"] += len(found)
            if fh4_users.setdefault(fi, set()).add(b) is None and len(fh4_users[fi]) > 1:
                stats["fh4 folded FuncInfo, another function"] += len(found)
        elif nm in ("__CxxFrameHandler3", "__GSHandlerCheck_EH"):
            fi = img.base + img.u32(data)
            if fi not in seen_fi:
                seen_fi.add(fi)
                funclets = fh3_funclets(img, fi)
        elif nm in ("__C_specific_handler", "__C_specific_handler_noexcept", "__GSHandlerCheck_SEH"):
            for k in range(img.u32(data)):
                jt = img.u32(data + 4 + 16 * k + 12)
                if jt:
                    found.append(img.base + jt)
            stats["__except"] += len(found)
        else:
            skipped[nm] += 1
            continue
        for f in funclets:
            fe = entry(f)
            got = returned_addresses(img, md, f, fe[1] if fe else f + 0x200)
            stats["funclet-returned"] += len(got)
            if not got:
                end = fe[1] if fe else f + 0x200
                if any(i.mnemonic == "ret" for i in md.disasm(img.read(f, end - f), f)):
                    stats["funclet returning nothing found"] += 1
                    print(f"  catch funclet {f:#x} returns, no continuation found", file=sys.stderr)
            found += got
        for a in found:
            o = owner(a)
            if o is None:
                stats["no owner"] += 1
                continue
            conts[a] = o
    setjmp = [a for a, nm in names.items() if nm == "__intrinsic_setjmp"]
    if setjmp and with_setjmp:  # returns of a call: discover reaches them anyway
        sj = setjmp[0]
        d = pickle.load(open(build_dir(module) / "discover.pkl", "rb"))
        for a, (size, m, o) in d["insns"].items():
            if m == "call" and o == hex(sj):
                o2 = owner(a)
                if o2 is not None:
                    conts[a + size] = o2
                    stats["setjmp"] += 1
    return conts, stats, skipped


def continuations(module="as64"):
    path = build_dir(module) / "ehinfo.pkl"
    try:
        v, conts = pickle.load(open(path, "rb"))
        # stale once discover.pkl (a new exe) is newer: a new AS64 version reused the old continuations (1.2.13 port)
        if v == VERSION and path.stat().st_mtime >= (build_dir(module) / "discover.pkl").stat().st_mtime:
            return conts
    except (OSError, EOFError, pickle.UnpicklingError, ValueError):
        pass
    conts = analyse(module)[0]
    pickle.dump((VERSION, conts), open(path, "wb"))
    return conts


if __name__ == "__main__":
    mod = sys.argv[1] if len(sys.argv) > 1 else "as64"
    conts, stats, skipped = analyse(mod)
    print(f"{mod}: {len(conts)} continuation addresses in {len(set(conts.values()))} functions")
    for k, v in stats.items():
        print(f"  {k}: {v}")
    for k, v in skipped.most_common():
        print(f"  handler without continuations: {k} x{v}")
