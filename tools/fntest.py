"""Function-level difference test (docs/TODO.md 6a): whole as64.exe functions (CRT math first) run from the same inputs
as real x86-64 under Rosetta 2 and as the lifted C, results compared bit for bit. runtime/fntest.c is the harness;
build/as64/obj must be current (tools/build_gen.sh).

  python -I tools/fntest.py [--n N] [--only name,...] [--seed S]   -> build/fntest/report.txt

An input that reaches an import (errno / error paths: no kernel32 yet) is "E" on a side; both sides must agree on it.
"""
import argparse
import math
import random
import struct
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from pe import MILES, ROOT, game_dir  # noqa: E402

OUT = ROOT / "build" / "fntest"
SYMS = {}
for line in open(ROOT / "build" / "syms.tsv"):
    f = line.rstrip("\n").split("\t")
    if len(f) >= 4 and f[2] == "func":
        SYMS.setdefault(f[3], 0x140000000 + int(f[0], 16))

# name: kind (0 f(f32), 1 f(f32,f32), 2 f(f64), 3 f(f64,f64)). The dispatchers take the SSE2 path (__use_fma3_lib = 0).
FUNCS = {
    "sinf": 0, "cosf": 0, "tanf": 0, "expf": 0, "logf": 0, "log2f": 0, "acosf": 0, "asinf": 0, "atanf": 0, "floorf": 0,
    "powf": 1, "atan2f": 1, "fmodf": 1,
    "sin": 2, "cos": 2, "tan": 2, "exp": 2, "log": 2, "log10": 2, "acos": 2, "asin": 2, "atan": 2, "sqrt": 2,
    "floor": 2, "ceil": 2, "sinh": 2, "cosh": 2, "tanh": 2,
    "pow": 3, "atan2": 3, "fmod": 3,
    "_control87": 4,  # eScene::SyncCheck compares _control87(0, 0) between MP peers (docs/TODO.md 7)
}
TEST, RES = "<QIIQQ", "<QII"
# MXCSR bits compared: not the exception status bits (5:0, not modelled, docs/TODO.md 9a) and not the mask bits (12:7):
# Rosetta 2 reads them back as 1 whatever was loaded (measured: ldmxcsr 0x1f00 -> stmxcsr 0x1f80), real x86 keeps them.
# _control87's return value (kind 4) holds the masks and is compared.
MXCSR_CMP = ~(0x3f | 0x1f80)


def f32(x):
    return struct.unpack("<I", struct.pack("<f", x))[0]


def f64(x):
    return struct.unpack("<Q", struct.pack("<d", x))[0]


def rand_value(rng, single):
    """Bits of a float: ordinary ranges, around multiples of pi/4, huge, tiny, denormal, specials, raw bits."""
    k = rng.random()
    if single is None:  # _control87(new, mask): its _MCW_* fields, (0, 0), raw bits
        if k < 0.2:
            return 0
        if k < 0.4:
            return rng.getrandbits(32)
        return rng.getrandbits(32) & rng.choice([0x8001f, 0x300, 0x30000, 0x3000000, 0x80000, 0x1f, 0xffffffff])
    if k < 0.30:
        v = rng.uniform(-10, 10)
    elif k < 0.45:
        v = rng.randrange(-64, 64) * math.pi / 4 + rng.uniform(-1e-6, 1e-6)
    elif k < 0.55:
        v = rng.uniform(-1, 1)
    elif k < 0.65:
        v = math.copysign(10 ** rng.uniform(-40 if single else -300, 38 if single else 300), rng.choice((-1, 1)))
    elif k < 0.75:
        v = rng.uniform(0, 100)
    elif k < 0.85:
        if single:
            return rng.choice([0, 0x80000000, 0x7f800000, 0xff800000, 0x7fc00000, 0xffc00000, 0x7fa00001, 1, 0x807fffff,
                               0x3f800000, 0xbf800000, 0x7f7fffff, 0x00800000, 0x3f7fffff, 0x3f800001])
        return rng.choice([0, 1 << 63, 0x7ff0000000000000, 0xfff0000000000000, 0x7ff8000000000000, 0xfff8000000000000,
                           0x7ff4000000000001, 1, 0x800fffffffffffff, 0x3ff0000000000000, 0xbff0000000000000,
                           0x7fefffffffffffff, 0x0010000000000000, 0x3fefffffffffffff, 0x3ff0000000000001])
    else:
        return rng.getrandbits(32 if single else 64)
    try:
        return f32(v) if single else f64(v)
    except OverflowError:
        return f32(math.copysign(math.inf, v)) if single else f64(math.copysign(math.inf, v))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--n", type=int, default=20000, help="inputs per function")
    ap.add_argument("--only", default="")
    ap.add_argument("--seed", type=int, default=1)
    args = ap.parse_args()
    rng = random.Random(args.seed)
    only = set(args.only.split(",")) - {""}
    names = [n for n in FUNCS if not only or n in only]
    tests, meta = [], []
    for name in names:
        kind = FUNCS[name]
        single = None if kind == 4 else kind < 2
        for _ in range(args.n):
            a, b = rand_value(rng, single), rand_value(rng, single) if kind in (1, 3, 4) else 0
            tests.append(struct.pack(TEST, SYMS[name], kind, 0, a, b))
            meta.append((name, kind, a, b))
    OUT.mkdir(parents=True, exist_ok=True)
    (OUT / "tests.bin").write_bytes(b"".join(tests))
    rt = ROOT / "runtime"
    cc = ["clang", "-O2", "-fno-strict-aliasing", "-w", "-ffp-contract=off", f"-I{rt}"]
    exe = str(game_dir() / "as64.exe")
    subprocess.run(cc + ["-arch", "x86_64", "-ffp-model=strict", str(rt / "rt.c"), str(rt / "fntest.c"),
                         "-o", str(OUT / "fntest_x86")], check=True)
    # all four modules: inline caches (tools/lift.py) call ICU / vcomp functions directly from as64.exe code
    objs = sorted(str(p) for m in ("as64", "icuuc77", "icuin77", "vcomp140", *MILES) for p in (ROOT / "build" / m / "obj").glob("*.o"))
    subprocess.run([sys.executable, "-I", str(ROOT / "tools" / "fn_table.py"), str(OUT / "fn_table.c"), "as64"], check=True)
    objs.append(str(OUT / "fn_table.c"))
    subprocess.run(cc + ["-arch", "arm64", str(rt / "rt.c"), str(rt / "proc.c"), str(rt / "fntest.c"), *objs, "-o", str(OUT / "fntest_arm")],
                   check=True)
    files = [exe, str(OUT / "tests.bin")]
    subprocess.run(["arch", "-x86_64", str(OUT / "fntest_x86"), *files, str(OUT / "res_x86.bin")], check=True)
    subprocess.run([str(OUT / "fntest_arm"), *files, str(OUT / "res_arm.bin")], check=True)
    rx, ra = (OUT / "res_x86.bin").read_bytes(), (OUT / "res_arm.bin").read_bytes()
    size = struct.calcsize(RES)
    stats = {n: [0, 0, 0, []] for n in names}  # tests, error path or fault (both alike), differences, examples
    for k, (name, kind, a, b) in enumerate(meta):
        x, y = struct.unpack_from(RES, rx, k * size), struct.unpack_from(RES, ra, k * size)
        st = stats[name]
        st[0] += 1
        if x[1] == y[1] and x[1] in (1, 3):
            st[1] += 1
            continue
        if x[1] != y[1] or x[0] != y[0] or (x[2] & MXCSR_CMP) != (y[2] & MXCSR_CMP):
            st[2] += 1
            if len(st[3]) < 4:
                w = 8 if kind < 2 else 16
                show = lambda z: {1: "E", 2: "rsp!", 3: "F"}.get(z[1], f"{z[0]:0{w}x}")  # noqa: E731
                st[3].append(f"a={a:0{w}x} b={b:0{w}x}: x86 {show(x)} arm {show(y)}")
    total = sum(s[0] for s in stats.values())
    bad = [n for n in names if stats[n][2]]
    with open(OUT / "report.txt", "w") as r:
        r.write(f"{total} calls, {len(names)} functions, {len(bad)} with differences\n")
        for n in names:
            t, e, d, ex = stats[n]
            r.write(f"{'DIFF' if d else 'ok  '} {n:8} {t} calls, {e} error path / fault on both, {d} different\n")
            for line in ex:
                r.write(f"       {line}\n")
    print(open(OUT / "report.txt").read())


if __name__ == "__main__":
    main()
