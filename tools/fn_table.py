"""rt.c's FN_TABLE for a program made of lifted modules: every function start of each module, sorted by address
(the modules' address ranges don't overlap). Reads build/<module>/gen/funcs.h (tools/lift_all.py).

  python -I tools/fn_table.py out.c module...      e.g. build/fn_table.c as64 icuuc77 icuin77
  python -I tools/fn_table.py --check out.c module...   exit 1 unless out.c is from these modules' current files
"""
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from pe import build_dir, load  # noqa: E402


def stamps(mods):
    return "// files: " + " ".join(f"{m}={load(m).stamp()}" for m in mods) + "\n"


def main():
    if sys.argv[1] == "--check":  # build.sh: an in-place upgrade (new files, old build/) needs the first lift pass again
        out = Path(sys.argv[2])
        sys.exit(0 if out.exists() and stamps(sys.argv[3:]) in out.read_text() else 1)
    out, mods = Path(sys.argv[1]), sys.argv[2:]
    starts = sorted(int(a, 16) for m in mods
                    for a in re.findall(r"void F_([0-9a-f]+)\(", (build_dir(m) / "gen" / "funcs.h").read_text()))
    with open(out, "w") as f:
        f.write('#include "rt.h"\n' + stamps(mods) + "\n")
        f.write("".join(f"void F_{s:x}(CPU *restrict c);\n" for s in starts))
        f.write("\nconst FnEntry FN_TABLE[] = {\n")
        f.write("".join(f"  {{{s:#x}ull, F_{s:x}}},\n" for s in starts))
        f.write(f"}};\nconst int FN_COUNT = {len(starts)};\n")
    print(f"{out}: {len(starts)} functions from {', '.join(mods)}")


if __name__ == "__main__":
    main()
