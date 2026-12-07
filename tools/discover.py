"""Recursive-descent code discovery over one x86-64 module (default as64.exe).

as64.exe has no relocations, so seeds come from: the entry point, exports, every .pdata RUNTIME_FUNCTION (primary
entries are functions and EH funclets, chained ones are split-off parts of a function), the PDB functions
(build/syms.tsv from tools/pdb.py: adds the ~7.5k leaf functions that have no .pdata), the .gem initializer table,
TLS callbacks, aligned qwords in data sections that point into .text (vtables, callbacks) and RIP-relative `lea`
targets in .text. Jump tables follow MSVC x64's pattern (32-bit RVA entries, optional byte index table).

Output: build/<module>/discover.pkl with
  insns: addr -> (size, mnemonic, op_str)   calls: sorted function starts
  jump_tables: `jmp reg` addr -> (table VA, [targets])   unresolved: other `jmp reg` / `jmp [mem]` sites
  import_calls: Counter((dll, name))   chained: sorted begins of chained .pdata entries

  python -I tools/discover.py [module]
"""
import argparse
import collections
import pickle
import re
import struct
import sys
import time
from pathlib import Path

import capstone
from capstone import x86

sys.path.insert(0, str(Path(__file__).parent))
from pe import ALIASES, MODULES, ROOT, build_dir, load  # noqa: E402

# Mnemonics that compiled 64-bit user code never contains (most are invalid in long mode anyway).
JUNK = {"in", "out", "insb", "insw", "insd", "outsb", "outsw", "outsd", "retf", "iretd", "iretq", "hlt", "int1",
        "cli", "sti", "xlatb", "loope", "loopne", "sldt", "str", "lsl", "lar", "lcall", "ljmp", "enter", "sysret",
        "sysexit", "wait", "fwait"}
ENDS = {"ret", "hlt", "ud2", "int3"}
MEM_DWORD = re.compile(r"dword ptr \[(\w+) \+ (\w+)\*4 \+ (0x[0-9a-f]+)\]")
MEM_BYTE = re.compile(r"byte ptr \[(\w+) \+ (\w+) \+ (0x[0-9a-f]+)\]")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("module", nargs="?", default="as64", choices=MODULES)
    args = ap.parse_args()
    img = load(args.module)
    t_lo, t_hi = img.code_span()  # one .text, or the Miles DLLs' several code sections (pe.py code_sections)
    text = img.read(t_lo, t_hi - t_lo)
    in_text = img.in_code

    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    md.detail = True

    insns = {}  # addr -> (size, mnemonic, op_str)
    call_targets, chained = set(), set()
    jump_tables, unresolved = {}, []
    import_calls = collections.Counter()
    lea_targets = set()
    bad_branches = []  # direct branches leaving .text: data decoded as code

    def plausible(addr, limit=48):
        """Straight-line decode from addr reaches ret/jmp without junk that compilers never emit."""
        for _ in range(limit):
            if not in_text(addr):
                return False
            if addr in insns:
                return True
            off = addr - t_lo
            i = next(md.disasm(text[off:off + 16], addr, 1), None)
            if i is None or i.mnemonic in JUNK or i.bytes[:2] == b"\0\0":
                return False
            if (i.group(x86.X86_GRP_CALL) or i.group(x86.X86_GRP_JUMP)) and i.operands[0].type == x86.X86_OP_IMM \
                    and not in_text(i.operands[0].imm):
                return False
            if ALIASES.get(i.mnemonic, i.mnemonic) in ("ret", "jmp", "int3") or (i.mnemonic == "int" and i.op_str == "0x29"):
                return True
            addr += i.size
        return True

    # Seeds.
    strong = {img.entry}
    strong.update(v for v in img.exports if in_text(v))
    for b, e, u in img.pdata:
        (chained if img.unwind_flags(u) & 4 else strong).add(b)
    syms = ROOT / "build" / "syms.tsv"
    if args.module == "as64" and syms.exists():
        for line in open(syms):
            rva, _, kind, _ = line.split("\t", 3)
            if kind in ("func", "pubf") and in_text(img.base + int(rva, 16)):
                strong.add(img.base + int(rva, 16))
    try:
        g_lo, g_hi = img.section(".gem")
        strong.update(v for v in struct.unpack_from(f"<{(g_hi - g_lo) // 8}Q", img.read(g_lo, g_hi - g_lo)) if in_text(v))
    except KeyError:
        pass
    tls = getattr(img.pe, "DIRECTORY_ENTRY_TLS", None)
    if tls and tls.struct.AddressOfCallBacks:
        p = tls.struct.AddressOfCallBacks - img.pref_base + img.base
        while img.u64(p):
            strong.add(img.u64(p))
            p += 8
    # Aligned qwords in data sections that point into .text: vtables and callback tables (no relocations to tell).
    data_ptrs = set()
    for name, lo, hi, s in img.sections:
        if name in (".pdata", ".rsrc") or s.Characteristics & 0x20000000 or not s.SizeOfRawData:
            continue
        raw = img.read(lo, min(hi - lo, s.SizeOfRawData) & ~7)
        data_ptrs.update(v for v in struct.unpack_from(f"<{len(raw) // 8}Q", raw) if in_text(v))
    # A DLL's DIR64 relocations name every stored address, aligned or not, in data or in code (mss64.dll keeps
    # callbacks at +0xc in its provider records, 0x14a032090, and its MSSMIXER section has call tables among the code).
    data_ptrs.update(v for v in (img.u64(r) for r in img.relocs) if in_text(v))
    weak = {v for v in data_ptrs - strong if plausible(v)}

    # Chained .pdata parts are not seeds: real ones are reached by jumps from their function, and some cover jump-table
    # data (1.0.2: 0x140e84eac, 0x14018c4c4).
    work = list(strong | weak)
    call_targets.update(strong | weak)
    # where an exception unwind resumes a function (a catch's continuation, an __except body): code inside its owner
    # that only the unwind reaches (tools/ehinfo.py)
    from ehinfo import analyse as eh_analyse
    work.extend(eh_analyse(args.module, with_setjmp=False)[0])
    seen = set()

    def jump_table(addr, reg):
        """`jmp reg` at addr: walk back through the block for MSVC's switch dispatch and return (table, targets)."""
        prev, a = [], addr
        for _ in range(16):  # recent instructions, newest first (only those already decoded, i.e. this block)
            cand = [p for p in range(a - 1, a - 16, -1) if p in insns and p + insns[p][0] == a]
            if not cand:
                break
            a = cand[0]
            prev.append(insns[a])
        dword = byte = bound = None
        for size, m, ops in prev:
            if dword is None and m in ("mov", "movsxd") and MEM_DWORD.search(ops):
                dword = int(MEM_DWORD.search(ops).group(3), 16)
            elif dword is not None and byte is None and m == "movzx" and MEM_BYTE.search(ops):
                byte = int(MEM_BYTE.search(ops).group(3), 16)
            elif m == "cmp" and bound is None and re.search(r", (0x[0-9a-f]+|\d+)$", ops):
                bound = int(re.search(r", (0x[0-9a-f]+|\d+)$", ops).group(1), 0)
                break
        if dword is None:
            return None
        tbl = img.base + dword
        if byte is not None and bound is not None:
            count = max(img.read(img.base + byte, bound + 1)) + 1
        else:
            count = bound + 1 if bound is not None and bound < 4096 else 4096
        tgts = []
        for k in range(count):
            if img.section_of(tbl + 4 * k) is None or (byte is not None and tbl + 4 * k == img.base + byte):
                break  # the byte index table usually follows the dword table directly
            v = img.base + img.u32(tbl + 4 * k)
            if not in_text(v):
                break
            tgts.append(v)
        return (tbl, tgts) if tgts else None

    def decode_from(addr):
        while in_text(addr) and addr not in insns:
            off = addr - t_lo
            i = next(md.disasm(text[off:off + 16], addr, 1), None)
            if i is None:
                return
            m = ALIASES.get(i.mnemonic, i.mnemonic)  # lift.py ALIASES: `repz ret` ends the block like ret
            insns[addr] = (i.size, m, i.op_str)
            nxt = addr + i.size
            is_cj = i.group(x86.X86_GRP_CALL) or i.group(x86.X86_GRP_JUMP)
            if m == "lea" and i.operands[1].mem.base == x86.X86_REG_RIP:
                v = nxt + i.operands[1].mem.disp
                if in_text(v) and v not in lea_targets and plausible(v):
                    lea_targets.add(v)
                    call_targets.add(v)
                    work.append(v)
            if is_cj:
                op = i.operands[0]
                if op.type == x86.X86_OP_IMM and not in_text(op.imm):
                    bad_branches.append(addr)
                elif op.type == x86.X86_OP_IMM:
                    if i.group(x86.X86_GRP_CALL):
                        call_targets.add(op.imm)
                    work.append(op.imm)
                elif op.type == x86.X86_OP_MEM and op.mem.base == x86.X86_REG_RIP and op.mem.index == 0:
                    slot = nxt + op.mem.disp
                    if slot in img.imports:
                        import_calls[img.imports[slot]] += 1
                    elif m == "jmp":
                        unresolved.append(addr)
                elif m == "jmp":
                    jt = jump_table(addr, i.op_str) if op.type == x86.X86_OP_REG else None
                    if jt:
                        jump_tables[addr] = jt
                        work.extend(jt[1])
                    else:
                        unresolved.append(addr)
                if m == "jmp":
                    return
            if m in ENDS or (m == "int" and i.op_str == "0x29"):  # __fastfail never returns
                return
            addr = nxt

    t0 = time.time()
    while work:
        a = work.pop()
        if a in seen:
            continue
        seen.add(a)
        decode_from(a)
    dt = time.time() - t0

    cov = bytearray(t_hi - t_lo)
    for a, (s, _, _) in insns.items():
        cov[a - t_lo:a - t_lo + s] = b"\1" * s
    for tbl, tgts in jump_tables.values():  # tables that live inside .text
        if in_text(tbl):
            cov[tbl - t_lo:tbl - t_lo + 4 * len(tgts)] = b"\2" * (4 * len(tgts))
    covered = cov.count(1)
    tables_in_text = cov.count(2)
    pad = sum(1 for i, c in enumerate(cov) if not c and text[i] in (0xCC, 0x90))
    mn = collections.Counter(m for _, m, _ in insns.values())

    OUT = build_dir(args.module)
    OUT.mkdir(parents=True, exist_ok=True)
    with open(OUT / "discover.pkl", "wb") as f:
        pickle.dump(dict(insns=insns, calls=sorted(call_targets), jump_tables=jump_tables, unresolved=unresolved,
                         import_calls=import_calls, chained=sorted(chained), exe=img.stamp()), f)

    tsz = t_hi - t_lo
    rest = tsz - covered - pad - tables_in_text
    print(f"decode time {dt:.1f}s")
    print(f".text size            {tsz:>10,}")
    print(f"decoded instructions  {len(insns):>10,}  ({covered:,} bytes, {covered / tsz:.1%})")
    print(f"uncovered padding     {pad:>10,}")
    print(f"jump tables           {len(jump_tables):>10,}  ({tables_in_text:,} table bytes inside .text)")
    print(f"unexplained bytes     {rest:>10,}  ({rest / tsz:.2%})")
    print(f"function starts       {len(call_targets):>10,}  (strong {len(strong):,}, data-pointer {len(weak):,}, "
          f"lea {len(lea_targets):,}; chained parts {len(chained):,})")
    undecoded = [c for c in chained if c not in insns]
    print(f"chained parts not reached {len(undecoded):>8,}  {[hex(c) for c in undecoded[:6]]}")
    print(f"branches out of .text {len(bad_branches):>10,}  {[hex(c) for c in bad_branches[:6]]}")
    print(f"unresolved jmp        {len(unresolved):>10,}")
    print(f"import call sites     {sum(import_calls.values()):>10,}  ({len(import_calls)} imports)")
    print(f"distinct mnemonics    {len(mn):>10,}")


if __name__ == "__main__":
    main()
