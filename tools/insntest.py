"""Instruction tests: each sampled instruction of as64.exe runs from random states twice, as real x86-64 under Rosetta 2
(runtime/insntest.c built for x86_64, the instruction's own bytes in the mapped image) and as the lifted C (the same
harness built for arm64), and registers, defined flags, xmm/ymm and touched memory are compared.

  python -I tools/insntest.py [--module as64|icuuc77|icuin77] [--per-shape N] [--states N] [--only mnemonic,...]

shortcut: flags x86 leaves undefined, AF, and ymm bits 255:128 after non-ymm instructions are not compared (the lifter
models VEX.128 upper zeroing only in functions that use ymm: docs/TODO.md 4).
"""
import argparse
import collections
import random
import re
import struct
import shutil
import subprocess
import sys
from pathlib import Path

import capstone
from capstone import x86

sys.path.insert(0, str(Path(__file__).parent))
import lift  # noqa: E402
from pe import ROOT  # noqa: E402

OUT = ROOT / "build" / "insntest"
SCR_BASE, SCR_SIZE = 0x200000000, 0x100000
IMG_BASE, IMG_SIZE = 0x140000000, 0x1b44000  # main() sets them from --module
STATE_FMT = "<16QQII512s"
TEST_FMT = "<QII3Q3II" + STATE_FMT[1:]
RES_FMT = "<" + STATE_FMT[1:] + "384s"
SKIP = {"jmp", "call", "ret", "int", "int3", "ud2", "hlt", "cpuid", "xgetbv", "rdsspq", "rdtsc", "ldmxcsr", "stmxcsr", "leave",
        "loop", "jrcxz", "jecxz", "fnclex", "fprem", "fnstsw", "fld", "fstp", "fldcw", "fnstcw", "wait",
        "pause", "prefetcht0", "prefetchw", "sfence", "lfence", "mfence", "nop", "endbr64", "vzeroupper"}
FLAGS = [("cf", x86.X86_EFLAGS_UNDEFINED_CF), ("zf", x86.X86_EFLAGS_UNDEFINED_ZF), ("sf", x86.X86_EFLAGS_UNDEFINED_SF),
         ("of", x86.X86_EFLAGS_UNDEFINED_OF), ("pf", x86.X86_EFLAGS_UNDEFINED_PF)]
GPRN = lift.GPR
# Flags not compared per mnemonic. imul: SF/ZF/PF are undefined in the SDM but capstone does not mark them.
# cmpxchg, ptest, vptest: Rosetta 2 departs from the SDM (cmpxchg flags = [mem] - rax; the SDM, Bochs, QEMU and KVM:
# rax - [mem], as the lifter does; ptest leaves OF/SF/PF instead of clearing them); the lifter follows the SDM, MSVC code reads only ZF/CF.
NOCMP = {"imul": {"sf", "zf", "pf"}, "cmpxchg": {"cf", "sf", "pf", "of"},
         "ptest": {"of", "sf", "pf"}, "vptest": {"of", "sf", "pf"}}

# TODO 9a #6: 32-bit rcl/rcr/shld/shrd by cl and by an immediate that masks to 0 (the destination is still
# zero-extended), 64-bit forms beside them, and idiv r32/r64 (make_state gives the overflow guard's edges)
SYNTH = ["d3d0", "d3d8", "41d3d1", "d3db", "c1d000", "c1d800", "c1d020", "48d3d0", "48d3d8",
         "0fa5d0", "0fadd0", "410fa5ca", "0fa4d000", "0facd000", "0fa4d020", "480fa5d0", "480fadd0",
         "f7f9", "41f7f8", "48f7f9",
         # TODO 9a #6: ymm shifts by an m128 / xmm count (the binaries have only the imm form); one count for both lanes
         "c5f5d200", "c5e5f25108", "c5d5d322", "c5c5f333", "c535e206", "c5f5d2c2", "c44125f3d4"]
YSHIFT = ("vpsrld", "vpslld", "vpsrlq", "vpsllq", "vpsrad")
YCNT = 0xC0000  # scratch offset of 16-byte cells {small count, random}: make_state points ymm-shift m128 counts here

MEMSZ = {"byte": 1, "word": 2, "dword": 4, "qword": 8, "tbyte": 10, "xmmword": 16, "ymmword": 32}
# immediates that select a mode: each value is its own shape
IMM_MODE = ("round", "pcmp", "insertps", "extractps", "shuf", "pshuf", "blend", "dpp", "palignr", "pclmul", "perm",
            "pextr", "pinsr", "mpsadbw", "cmpps", "cmppd", "cmpss", "cmpsd", "vcmp")


def text_shape(m, op_str):
    """Shape key from the disassembly text: register classes (high byte apart), memory size and addressing form,
    mode-selecting immediates by value, small immediates (0, 1) apart, a register repeated across operands marked."""
    base = m.split(" ")[-1]
    parts, regs = [], []
    for t in (x.strip() for x in op_str.split(",")) if op_str else ():
        if "[" in t:
            sz = MEMSZ.get(t.split(" ")[0], 0)
            inner = t[t.index("[") + 1:t.rindex("]")]
            comps = [c.strip() for c in inner.replace("-", "+").split("+")]
            form = "rip" if comps[0] == "rip" else ("b" + ("32" if comps[0].startswith("e") or comps[0].endswith("d") else "")
                                                     if comps[0] in lift.REG else "")
            if any("*" in c for c in comps):
                form += "i" + next(c.split("*")[1] for c in comps if "*" in c)
            elif len(comps) > 1 and comps[1] in lift.REG:
                form += "i1"
            if any(c.startswith("0x") or c.isdigit() for c in comps):
                form += "d"
            parts.append(f"m{sz}[{form}]")
        elif t in lift.REG:
            _, sz, sh = lift.REG[t]
            parts.append(f"r{sz}" + ("h" if sh else ""))
            regs.append(lift.REG[t][0])
        elif t.startswith(("xmm", "ymm")):
            parts.append(t[0])
            regs.append(t)
        else:
            v = int(t, 0) if t.lstrip("-").startswith(("0x", "0", "1", "2", "3", "4", "5", "6", "7", "8", "9")) else None
            if v is not None and base.startswith(IMM_MODE):
                parts.append(f"i={v:#x}")
            else:
                parts.append("i" if v is None or v not in (0, 1) else f"i{v}")
    same = "=" if len(regs) != len(set(regs)) else ""
    return f"{m} {','.join(parts)}{same}"


def rand_float_bits(rng, size):
    if size == 4:
        pick = rng.random()
        if pick < 0.5:
            return struct.unpack("<I", struct.pack("<f", rng.uniform(-1e4, 1e4)))[0]
        return rng.choice([0, 0x80000000, 0x7f800000, 0xff800000, 0x7fc00000, 0xffc00000, 0x00000001, 0x3f800000,
                           0x4f000000, 0xcf000000, 0x5f000000, 0x7fa00001, 0xffc01234, 0x7fc0abcd, rng.getrandbits(32)])  # SNaN, payload QNaNs
    pick = rng.random()
    if pick < 0.5:
        return struct.unpack("<Q", struct.pack("<d", rng.uniform(-1e6, 1e6)))[0]
    return rng.choice([0, 1 << 63, 0x7ff0000000000000, 0x7ff8000000000000, 1, 0x3ff0000000000000,
                       0x43e0000000000000, 0xc3e0000000000000, 0x7ff4000000000001, 0xfff8000000001234,
                       0x7ff800000000abcd, rng.getrandbits(64)])


def rand_xmm(rng):
    kind = rng.random()
    if kind < 0.4:
        return b"".join(struct.pack("<I", rand_float_bits(rng, 4)) for _ in range(8))
    if kind < 0.7:
        return b"".join(struct.pack("<Q", rand_float_bits(rng, 8)) for _ in range(4))
    return bytes(rng.getrandbits(8) for _ in range(32))


def rand_gpr(rng):
    return rng.choice([0, 1, 0xffffffffffffffff, 0x7fffffffffffffff, 0x8000000000000000, 0x80000000, 0x7fffffff,
                       0xffffffff, 0xff, 0x80, rng.getrandbits(8), rng.getrandbits(16), rng.getrandbits(32),
                       rng.getrandbits(64), rng.getrandbits(64)])


def regions(i, st):
    """Memory the instruction touches: [(start, len)] or None when an address falls outside the mapped areas."""
    g = dict(zip(GPRN, st["gpr"]))
    out = []
    m = i.mnemonic.split(" ")[-1]
    for o in i.operands:
        if o.type != x86.X86_OP_MEM or m == "lea":  # lea computes the address, touches nothing
            continue
        if o.mem.segment not in (0, x86.X86_REG_DS, x86.X86_REG_SS, x86.X86_REG_ES):
            return None
        if o.mem.base == x86.X86_REG_RIP:
            ea = i.address + i.size + o.mem.disp
        else:
            ea, a32 = o.mem.disp, False
            for r, s in ((o.mem.base, 1), (o.mem.index, o.mem.scale)):
                if r:
                    n = i.reg_name(r)
                    if n not in lift.REG:
                        return None
                    v = g[lift.REG[n][0]]
                    if lift.REG[n][1] == 4:
                        v, a32 = v & 0xffffffff, True
                    ea += v * s
            ea &= 0xffffffff if a32 else 0xffffffffffffffff
        out.append((ea - 48, 128))
    if m in ("push", "pop", "pushfq", "popfq"):
        out.append((g["rsp"] - 64, 128))
    if m[:4] in ("movs", "stos", "scas", "cmps") and "[rdi]" in i.op_str:
        out.append((g["rdi"] - 64, 128))
        if m[:4] in ("movs", "cmps"):
            out.append((g["rsi"] - 64, 128))
    for s, n in out:
        if not (SCR_BASE <= s and s + n <= SCR_BASE + SCR_SIZE) and not (IMG_BASE <= s and s + n <= IMG_BASE + IMG_SIZE):
            return None
    return out[:3]


def make_state(i, rng):
    gpr = [rand_gpr(rng) for _ in range(16)]
    mem_regs = set()
    for o in i.operands:
        if o.type == x86.X86_OP_MEM:
            for r in (o.mem.base, o.mem.index):
                if r and r != x86.X86_REG_RIP:
                    mem_regs.add(lift.REG[i.reg_name(r)][0])
    m = i.mnemonic.split(" ")[-1]
    implicit = {"rsp"}
    if m[:4] in ("movs", "stos", "scas", "cmps"):
        implicit |= {"rsi", "rdi"}
    for k, r in enumerate(GPRN):
        if r in mem_regs or r in implicit:
            index_only = any(o.type == x86.X86_OP_MEM and o.mem.index and lift.REG[i.reg_name(o.mem.index)][0] == r
                             and not (o.mem.base and lift.REG.get(i.reg_name(o.mem.base), ("",))[0] == r) for o in i.operands)
            gpr[k] = rng.randrange(0, 64) if index_only else SCR_BASE + 0x40000 + rng.randrange(0, 0x8000) * 8
    if m in ("bt", "bts", "btr", "btc") and i.operands[0].type == x86.X86_OP_MEM and i.operands[1].type == x86.X86_OP_REG:
        # bit string: the signed register offset moves the access; keep it inside the compared window (+-48 bytes)
        r = lift.REG[i.reg_name(i.operands[1].reg)][0]
        gpr[GPRN.index(r)] = rng.randrange(-384, 384) & 0xffffffffffffffff
    for o in i.operands:  # [base + index*s + RVA]: a table in the image, the base register holds the image base
        if o.type == x86.X86_OP_MEM and o.mem.base and o.mem.base != x86.X86_REG_RIP and o.mem.disp >= 0x100000:
            gpr[GPRN.index(lift.REG[i.reg_name(o.mem.base)][0])] = IMG_BASE
    if m[:4] in ("movs", "stos", "scas", "cmps") or i.mnemonic.startswith("rep"):
        gpr[1] = rng.randrange(0, 9)  # rcx: a short count
    if m in ("div", "idiv") and rng.random() < 0.5:  # else rdx random: div_ok drops quotients out of range
        sz = i.operands[0].size
        if m == "div":
            gpr[2] = 0 if sz == 8 else gpr[2] & ~0xffffffff
        else:
            sign = (gpr[0] >> (8 * sz - 1)) & 1
            gpr[2] = (0xffffffffffffffff if sign else 0) if sz == 8 else (gpr[2] & ~0xffffffff) | (0xffffffff if sign else 0)
    ops = i.operands
    if m in ("rcl", "rcr", "shld", "shrd") and ops[0].type == x86.X86_OP_REG and ops[0].size == 4 and \
            ops[-1].type == x86.X86_OP_REG and i.reg_name(ops[-1].reg) == "cl" and rng.random() < 0.5:
        # a count that masks to 0: the 32-bit destination is still zero-extended (TODO 9a #6)
        gpr[1] = (gpr[1] & ~0xff) | rng.choice((0, 32, 64, 0xe0))
    if m == "idiv" and ops[0].type == x86.X86_OP_REG and lift.REG[i.reg_name(ops[0].reg)][0] not in ("rax", "rdx") and \
            rng.random() < 0.5:
        # the overflow guard's edges: divisor -1 / 1, dividend at the signed limits (INT_MIN / -1 faults: div_ok drops it)
        sz = ops[0].size
        bits, k = 8 * sz, GPRN.index(lift.REG[i.reg_name(ops[0].reg)][0])
        lo = (1 << bits) - 1
        d = rng.choice((lo, 1))
        gpr[k] = (gpr[k] & ~lo) | d if sz == 4 else d
        n = rng.choice((-(1 << 2 * bits - 1), -(1 << 2 * bits - 1) + 1, -(1 << bits - 1), -(1 << bits - 1) + 1, (1 << bits - 1) - 1))
        n &= (1 << 2 * bits) - 1
        gpr[0] = (gpr[0] & ~lo) | (n & lo) if sz == 4 else n & lo
        gpr[2] = (gpr[2] & ~lo) | (n >> bits) if sz == 4 else n >> bits
    flags = rng.getrandbits(5)
    ymm = b"".join(rand_xmm(rng) for _ in range(16))
    if m in YSHIFT and "ymm" in i.op_str and ops[-1].type != x86.X86_OP_IMM:  # in-range counts, else every lane is 0
        if ops[-1].type == x86.X86_OP_MEM:
            gpr[GPRN.index(lift.REG[i.reg_name(ops[-1].mem.base)][0])] = SCR_BASE + YCNT + rng.randrange(0, 256) * 16 - ops[-1].mem.disp
        else:
            r = ops[-1].reg - x86.X86_REG_XMM0
            ymm = ymm[:32 * r] + rng.randrange(0, 72).to_bytes(8, "little") + ymm[32 * r + 8:]
    return {"gpr": gpr, "flags": flags, "mxcsr": 0x1f80, "ymm": ymm}


def div_ok(i, st, scratch):
    m = i.mnemonic
    if m not in ("div", "idiv"):
        return True
    o = i.operands[0]
    sz = o.size
    if o.type == x86.X86_OP_REG:
        r, rs, _ = lift.REG[i.reg_name(o.reg)]
        d = st["gpr"][GPRN.index(r)] & ((1 << (8 * sz)) - 1)
    else:
        reg = regions(i, st)
        if not reg:
            return False
        ea = reg[0][0] + 48
        if SCR_BASE <= ea < SCR_BASE + SCR_SIZE:
            d = int.from_bytes(scratch[ea - SCR_BASE:ea - SCR_BASE + sz], "little")
        else:
            d = int.from_bytes(IMAGE[ea - IMG_BASE:ea - IMG_BASE + sz], "little")
    if d == 0:
        return False
    bits = 8 * sz
    g = st["gpr"]
    lo, hi = g[0] & ((1 << bits) - 1), g[2] & ((1 << bits) - 1)
    n = hi << bits | lo
    if m == "div":
        return n // d < 1 << bits
    sn = n - (1 << 2 * bits) if n >> (2 * bits - 1) else n
    sd = d - (1 << bits) if d >> (bits - 1) else d
    q = abs(sn) // abs(sd) * (1 if (sn < 0) == (sd < 0) else -1)  # truncating division
    return -(1 << (bits - 1)) <= q < 1 << (bits - 1)


def lift_test(prog, i, name):
    f = lift.FnLifter(prog, i.address)
    f.body_set = {i.address}
    f.cur = i
    f.lift_insn(i)
    lines = []
    for ln in f.lines:
        if isinstance(ln, tuple):
            if ln[0] == "zu" and f.ymm_used:
                lines.append(f"  y{ln[1]} = (Xmm){{0}};")
            elif ln[0] == "vzu":
                lines.append("  " + " ".join(f"y{n} = (Xmm){{0}};" for n in range(16)))
            continue
        lines.append(ln)
    body = "\n".join(lines)
    if "goto" in body or "guest_call" in body or "return" in body:
        raise lift.Unsupported("control flow")
    regs = ", ".join(f"{r}=c->{r}" for r in GPRN)
    xs = ", ".join(f"x{n}=c->xmm[{n}]" for n in range(16))
    ys = ", ".join(f"y{n}=c->ymmh[{n}]" for n in range(16))
    st = " ".join(f"c->{r}={r};" for r in GPRN) + " " + " ".join(f"c->xmm[{n}]=x{n}; c->ymmh[{n}]=y{n};" for n in range(16))
    return (f"static void {name}(CPU *restrict c, uint8_t *fl) {{\n  uint64_t {regs};\n  Xmm {xs};\n  Xmm {ys};\n"
            f"  uint8_t cf=fl[0], zf=fl[1], sf=fl[2], of=fl[3], pf=fl[4];\n{body}\n  {st}\n"
            f"  fl[0]=cf; fl[1]=zf; fl[2]=sf; fl[3]=of; fl[4]=pf;\n}}\n")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--per-shape", type=int, default=3)
    ap.add_argument("--states", type=int, default=12)
    ap.add_argument("--only", default="")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--module", default="as64")
    args = ap.parse_args()
    rng = random.Random(args.seed)
    prog = lift.Program(args.module)
    global IMG_BASE, IMG_SIZE
    IMG_BASE, IMG_SIZE = prog.img.base, len(prog.img.mem)
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    md.detail = True
    only = set(args.only.split(",")) - {""}
    by_shape = collections.defaultdict(list)
    for a in sorted(prog.insns):
        m = prog.insns[a][1]
        base = m.split(" ")[-1]
        if base in SKIP or base.startswith(("j", "f")) or "gs:" in prog.insns[a][2] or (only and base not in only):
            continue
        by_shape[text_shape(m, prog.insns[a][2])].append(a)
    # memory operands: random bytes in half the 8-byte cells, float specials and ordinary floats in the rest
    cells = []
    for _ in range(SCR_SIZE // 8):
        k = rng.random()
        if k < 0.5:
            cells.append(rng.getrandbits(64).to_bytes(8, "little"))
        elif k < 0.75:
            cells.append(struct.pack("<II", rand_float_bits(rng, 4), rand_float_bits(rng, 4)))
        else:
            cells.append(struct.pack("<Q", rand_float_bits(rng, 8)))
    for k in range(256):  # see YCNT
        cells[(YCNT >> 3) + 2 * k] = rng.randrange(0, 72).to_bytes(8, "little")
    scratch = b"".join(cells)
    OUT.mkdir(parents=True, exist_ok=True)
    (OUT / "scratch.bin").write_bytes(scratch)
    # synthetic instructions the binaries lack (no 32-bit rcl/shld/shrd by cl or 0): placed in int3 padding of .text
    mem, synth = bytearray(prog.img.mem), []
    want = [bytes.fromhex(h) for h in SYNTH if not only or md.disasm(bytes.fromhex(h), 0).__next__().mnemonic in only]
    t_lo, t_hi = prog.img.section(".text")
    for run in re.finditer(rb"\xcc{8,}", mem[t_lo - IMG_BASE:t_hi - IMG_BASE]):  # the harness patches (and restores) what follows
        if not want:
            break
        b, at = want.pop(), t_lo - IMG_BASE + run.start()
        mem[at:at + len(b)] = b
        synth.append(IMG_BASE + at)
    if want:
        sys.exit("insntest: no int3 padding left for the synthetic instructions")
    (OUT / "image.bin").write_bytes(mem)
    global IMAGE
    IMAGE = bytes(mem)
    for a in synth:
        i = next(md.disasm(IMAGE[a - IMG_BASE:a - IMG_BASE + 16], a, 1))
        by_shape["synthetic " + i.mnemonic + " " + i.op_str] = [a]
    funcs, recs, meta = [], [], []
    shapes = {}
    for s, sites in sorted(by_shape.items()):
        for a in rng.sample(sites, min(len(sites), 4 * args.per_shape)):
            i = next(md.disasm(IMAGE[a - IMG_BASE:a - IMG_BASE + 16], a, 1))
            if shapes.get(s, 0) >= args.per_shape:
                continue
            try:
                code = lift_test(prog, i, f"T_{len(funcs)}")
            except lift.Unsupported as e:
                meta.append(("unsupported", s, a, str(e)))
                continue
            except Exception as e:
                meta.append(("lifter error", s, a, f"{type(e).__name__}: {e}"))
                continue
            made = 0
            for _ in range(args.states * 4):
                st = make_state(i, rng)
                if "mxcsr" in code and rng.random() < 0.75:
                    st["mxcsr"] = 0x1f80 | rng.randrange(1, 4) << 13
                reg = regions(i, st)
                if reg is None or not div_ok(i, st, scratch):
                    continue
                regs = [r for r, _ in reg] + [0] * (3 - len(reg))
                lens = [n for _, n in reg] + [0] * (3 - len(reg))
                recs.append(struct.pack(TEST_FMT, a, i.size, len(reg), *regs, *lens, len(funcs), *st["gpr"], st["flags"],
                                        st["mxcsr"], 0, st["ymm"]))
                meta.append(("test", s, a, i))
                made += 1
                if made == args.states:
                    break
            if made:
                funcs.append(code)
                shapes[s] = shapes.get(s, 0) + 1
    (OUT / "tests.bin").write_bytes(b"".join(recs))
    with open(OUT / "tests.c", "w") as f:
        f.write('#include "cpu.h"\n#pragma clang diagnostic ignored "-Wunused"\n#pragma STDC FP_CONTRACT OFF\n')
        f.write("".join(funcs))
        f.write("typedef void (*TestFn)(CPU *c, uint8_t *fl);\nconst TestFn T_TABLE[] = {" + ", ".join(f"T_{k}" for k in range(len(funcs))) + "};\n")
    rt = ROOT / "runtime"
    cc = ["clang", "-O2", "-fno-strict-aliasing", "-w", "-ffp-contract=off", f"-I{rt}"]
    # both sides -O2 (the arm side = the game's flags). A SIGBUS of the x86 side at -O2 (2026-11-25 12:25) did not recur
    # with the same tools and inputs: the harness now names the test that faults (TODO 6a)
    subprocess.run(cc + ["-arch", "x86_64", "-mavx2", str(rt / "insntest.c"), "-o", str(OUT / "insntest_x86")], check=True)
    subprocess.run(cc + ["-arch", "arm64", str(rt / "insntest.c"), str(OUT / "tests.c"), "-o", str(OUT / "insntest_arm")], check=True)
    files = [str(OUT / n) for n in ("image.bin", "scratch.bin", "tests.bin")]
    base = hex(IMG_BASE)
    subprocess.run(["arch", "-x86_64", str(OUT / "insntest_x86"), *files, str(OUT / "res_x86.bin"), base], check=True)
    subprocess.run([str(OUT / "insntest_arm"), *files, str(OUT / "res_arm.bin"), base], check=True)
    rx, ra = (OUT / "res_x86.bin").read_bytes(), (OUT / "res_arm.bin").read_bytes()
    size = struct.calcsize(RES_FMT)
    tests = [m for m in meta if m[0] == "test"]
    bad = collections.defaultdict(list)
    for k, (_, s, a, i) in enumerate(tests):
        x = struct.unpack_from(RES_FMT, rx, k * size)
        y = struct.unpack_from(RES_FMT, ra, k * size)
        diffs = []
        # 32-bit cmpxchg that succeeds: the SDM leaves rax alone, Rosetta 2 zero-extends it (real Intel unchecked: K6);
        # MSVC code reads only eax there
        cx32 = i.mnemonic.split()[-1] == "cmpxchg" and i.operands[0].size == 4
        for r in range(16):
            if x[r] != y[r] and not (cx32 and r == 0 and (x[r] ^ y[r]) >> 32 and (x[r] ^ y[r]) & 0xffffffff == 0):
                diffs.append(f"{GPRN[r]} {x[r]:#x}!={y[r]:#x}")
        shift_n = i.mnemonic in ("shl", "sal", "shr", "sar", "rol", "ror", "rcl", "rcr", "shld", "shrd") and not (
            len(i.operands) == 1 or i.operands[-1].type == x86.X86_OP_IMM and i.operands[-1].imm == 1)
        for n, (fl, undef) in enumerate(FLAGS):
            if fl == "of" and shift_n:
                continue  # OF is undefined for shift/rotate counts other than 1
            if fl in NOCMP.get(i.mnemonic.split()[-1], ()):
                continue
            if not i.eflags & undef and (x[16] >> n & 1) != (y[16] >> n & 1):
                diffs.append(f"{fl} {x[16] >> n & 1}!={y[16] >> n & 1}")
        ymm_insn = "ymm" in i.op_str
        for r in range(16):
            xa, ya = x[19][32 * r:32 * r + (32 if ymm_insn else 16)], y[19][32 * r:32 * r + (32 if ymm_insn else 16)]
            if xa != ya:
                diffs.append(f"xmm{r} {xa.hex()}!={ya.hex()}")
        if (x[17] & ~0x3f) != (y[17] & ~0x3f):  # exception flags (bits 5:0) are not modelled: docs/TODO.md 9a
            diffs.append(f"mxcsr {x[17]:#x}!={y[17]:#x}")
        if x[20] != y[20]:
            diffs.append(f"mem {x[20].hex()}!={y[20].hex()}")
        if diffs:
            bad[s].append((a, i.mnemonic + " " + i.op_str, diffs))
    nshapes = len(shapes)
    rep = OUT / f"report_{args.module}.txt"  # one per module (a DLL run overwrote as64's); report.txt: the last run
    with open(rep, "w") as r:
        r.write(f"{len(tests)} tests, {nshapes} instruction shapes, {len(bad)} shapes with differences\n")
        untested = [k for k in by_shape if k not in shapes]
        r.write(f"COVERAGE {len(by_shape)} shapes in the binary ({sum(map(len, by_shape.values()))} sites), "
                f"{len(shapes)} tested; untested {len(untested)} shapes, {sum(len(by_shape[k]) for k in untested)} sites\n")
        for m in meta:
            if m[0] != "test":
                r.write(f"{m[0].upper()} {m[1]} {m[2]:#x} {m[3]}\n")
        for s, lst in sorted(bad.items()):
            r.write(f"\nDIFF {s}: {len(lst)} tests\n")
            for a, txt, diffs in lst[:3]:
                r.write(f"  {a:#x} {txt}: {'; '.join(diffs)[:400]}\n")
    shutil.copyfile(rep, OUT / "report.txt")
    print(open(rep).read()[:6000])


if __name__ == "__main__":
    main()
