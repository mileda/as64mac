"""Lift every function start of a module to C: build/<module>/gen/f_NNN.c (chunks) + funcs.h, and a report of what
failed (whole functions) or became guest_unimpl stops (single instructions).

  python -I tools/lift_all.py [module] [--chunk N]
"""
import argparse
import collections
import sys
import time
from multiprocessing import Pool
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import lift  # noqa: E402
from pe import build_dir  # noqa: E402

_prog = None


def _init(module):
    global _prog
    _prog = lift.Program(module)


def _lift(start):
    try:
        f = lift.FnLifter(_prog, start)
        return start, f.lift(), f.unsupported, None
    except lift.Unsupported as e:
        return start, None, [], str(e)
    except Exception as e:  # a lifter bug: report it with the function, don't stop the run
        return start, None, [], f"lifter error {type(e).__name__}: {e}"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("module", nargs="?", default="as64")
    ap.add_argument("--chunk", type=int, default=400)
    args = ap.parse_args()
    prog = lift.Program(args.module)
    starts = sorted(s for s in prog.all_starts if prog.t_lo <= s < prog.t_hi)
    t0 = time.time()
    with Pool(initializer=_init, initargs=(args.module,)) as pool:
        res = pool.map(_lift, starts, chunksize=64)
    out = build_dir(args.module) / "gen"
    out.mkdir(parents=True, exist_ok=True)
    for old in out.glob("f_*.c"):
        old.unlink()
    ok = [(s, c) for s, c, _, e in res if c is not None]
    failed = [(s, e) for s, c, _, e in res if c is None]
    stops = collections.Counter(m for _, c, u, _ in res for m in u)
    with open(out / "funcs.h", "w") as h:
        h.write('#pragma once\n#include "cpu.h"\n')
        for s in starts:
            h.write(f"void F_{s:x}(CPU *restrict c);\n")
    for k in range(0, len(ok), args.chunk):
        with open(out / f"f_{k // args.chunk:03d}.c", "w") as f:
            f.write('#include "funcs.h"\n#pragma STDC FP_CONTRACT OFF  // x86 rounds each operation (cpu.h)\n\n')
            for s, c in ok[k:k + args.chunk]:
                f.write(c + "\n\n")
    (out / "table.c").unlink(missing_ok=True)  # FN_TABLE spans modules now: tools/fn_table.py
    # failed functions get a stub that stops with their reason, so the program still links
    with open(out / "f_failed.c", "w") as f:
        f.write('#include "funcs.h"\n\n')
        for s, e in failed:
            f.write(f'void F_{s:x}(CPU *restrict c) {{ guest_unimpl(c, {s:#x}ull, "not lifted"); }}\n')
    reasons = collections.Counter(e.split(": ", 1)[-1].split(" 0x")[0][:60] for _, e in failed)
    with open(build_dir(args.module) / "lift_report.txt", "w") as r:
        r.write(f"functions {len(starts)} lifted {len(ok)} failed {len(failed)} in {time.time() - t0:.0f}s\n")
        r.write(f"instruction stops {sum(stops.values())}: " + " ".join(f"{m}:{n}" for m, n in stops.most_common()) + "\n")
        r.write("failure reasons: " + "; ".join(f"{k} x{n}" for k, n in reasons.most_common()) + "\n")
        for s, e in failed:
            r.write(f"FAIL {s:#x} {e}\n")
    print(open(build_dir(args.module) / "lift_report.txt").read()[:3000])


if __name__ == "__main__":
    main()
