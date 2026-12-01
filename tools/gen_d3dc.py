"""Regenerate d3dc/gen (the D3DCompile helper's lifted code) from the player's own 32-bit d3dcompiler_47.dll, which the
vanilla AS2 Steam folder ships. The repository carries no Microsoft code: this script lifts the DLL on the player's
machine with mow4mac's 32-bit lifter (d3dc/lift/, copied unchanged from ~/mow4mac/tools; what build_all.py does for one
module). d3dc/lift/host_imports.json is the argument bytes of the host functions the DLL imports (mow4mac's
runtime/*.c HOST declarations, regsum.host_imports()), so the register summaries match the original build.
  AS2_DIR=<vanilla AS2 folder> python3 -I tools/gen_d3dc.py      (needs capstone, pefile; ~2 min)
  ... tools/gen_d3dc.py --keys <table_all.c>   use another table's IMP_KEYS order (only to compare with an old build)
"""
import json
import multiprocessing as mp
import os
import re
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "d3dc/lift"))
os.environ.setdefault("MOW_DIR", os.environ.get("AS2_DIR", str(Path.home() / "Games/Men of War Assault Squad 2")))
import pe  # noqa: E402

pe.ROOT = ROOT  # build_dir(m) -> build/<m>: d3dcompiler_47's discover/memorder/regsum caches
import regsum  # noqa: E402

regsum.host_imports = lambda: json.loads((ROOT / "d3dc/lift/host_imports.json").read_text())
from lift import FnLifter, Program, Unsupported  # noqa: E402

MOD, CHUNKS, GEN = "d3dcompiler_47", 128, ROOT / "d3dc/gen"
_prog = None


def _init(sync, summaries, imp_index):
    global _prog
    _prog = Program(MOD)
    _prog.ic_profile, _prog.ic_targets, _prog.sync_mode, _prog.slot_mode = False, {}, sync, "off"
    _prog.imp_index, _prog.summaries, _prog.slot_plans = imp_index, summaries, {}


def _facts(addrs):
    out = {}
    for a in addrs:
        try:
            out[a] = FnLifter(_prog, a).lift(facts=True)[1]
        except Unsupported:
            pass
    return out


def _lift(args):
    k, addrs = args
    out, failed = ['#include "cpu.h"', '#include "decls.h"'], 0
    for a in addrs:
        try:
            out.append(FnLifter(_prog, a).lift())
        except Unsupported as e:
            failed += 1
            msg = str(e).replace('"', "'")[:80]
            out.append(f'void F_{a:08x}(CPU *restrict c) {{ guest_unimpl(c, {a:#x}u, "{msg}"); }}')
    (GEN / f"chunk{k:03}.c").write_text("\n".join(out))
    return failed


def main():
    t0, argv = time.time(), sys.argv[1:]
    img = pe.load(MOD)
    if not (pe.build_dir(MOD) / "discover.pkl").exists():
        import discover
        sys.argv = ["discover.py", MOD]
        discover.main()
    prog = Program(MOD)
    prog.is_ordered(prog.t_lo)  # memorder's analysis (cached) before the workers
    starts = sorted(a for a in prog.all_starts | prog.direct_calls if prog.t_lo <= a < prog.t_hi)
    if "--keys" in argv:
        src = Path(argv[argv.index("--keys") + 1]).read_text()
        body = re.search(r"IMP_KEYS\[\] = \{(.*?)\};", src, re.S).group(1)
        keys = [k.encode().decode("unicode_escape") for k in re.findall(r'"((?:[^"\\]|\\.)*)"', body)]
    else:
        keys = sorted({regsum.import_key(d, n) for d, n in img.imports.values()})
    imp_index = {k: i for i, k in enumerate(keys)}
    sums = regsum.load(MOD)
    if sums is None:
        with mp.Pool(os.cpu_count(), initializer=_init, initargs=("full", {}, {})) as pool:
            facts = {}
            for f in pool.imap_unordered(_facts, [starts[k::CHUNKS] for k in range(CHUNKS)]):
                facts.update(f)
        extern = regsum.extern_summaries(MOD)
        sums = regsum.solve(facts, extern)
        regsum.save(MOD, sums, extern)
    GEN.mkdir(parents=True, exist_ok=True)
    for old in GEN.glob("chunk*.c"):
        old.unlink()
    with mp.Pool(os.cpu_count(), initializer=_init, initargs=("live", sums, imp_index)) as pool:
        failed = sum(pool.map(_lift, [(k, starts[k::CHUNKS]) for k in range(CHUNKS)]))
    (GEN / "decls.h").write_text("\n".join([f"void F_{a:08x}(CPU *restrict c);" for a in starts]
                                           + ["extern uint32_t IMP_ADDR[];", "extern GuestFn IMP_FN[];"]))
    esc = ",".join('"' + k.replace("\\", "\\\\").replace('"', '\\"') + '"' for k in keys)
    (GEN / "table.c").write_text("\n".join([
        '#include "rt.h"', '#include "decls.h"',
        "const FnEntry FN_TABLE[] = {" + ",".join(f"{{{a:#x}u,F_{a:08x}}}" for a in starts) + "};",
        f"const int FN_COUNT = {len(starts)};", "const uint32_t IC_TARGETS[] = {0};", "const int IC_TARGET_COUNT = 0;",
        "const char *const IMP_KEYS[] = {" + esc + "};", f"const int IMP_COUNT = {len(keys)};",
        f"uint32_t IMP_ADDR[{len(keys)}] = {{0}};", f"GuestFn IMP_FN[{len(keys)}] = {{0}};"]) + "\n")
    print(f"{MOD}: {len(starts):,} functions ({failed} unliftable stubs) -> d3dc/gen, {time.time() - t0:.0f} s")


if __name__ == "__main__":
    main()
