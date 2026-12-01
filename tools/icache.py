"""Pick inline-cache sites from indirect-call profiles (docs/TODO.md, port of ~/mow4mac/tools/icache.py).

A --icprof build (tools/lift.py lift with AS64MAC_ICPROF_BUILD=1) run with AS64MAC_ICPROF=<file> writes "site<TAB>target<TAB>calls"
lines. This merges one or more of them (each scaled to the same total, so scenes weigh equally), takes the hottest
sites until they cover --coverage of all calls, and for each keeps up to --max-targets targets that get at least
--min-share of the site's calls. The result (tools/icache_sites.txt by default) is what tools/lift.py reads (AS64MAC_IC, default tools/icache_sites.txt):
"site target [target...]" lines in hex, hottest site first. Targets 0 (outside the lifted modules) are never cached; tools/lift.py caches lifted targets of any module (a call
into another module gets a declaration of its F_ function).

  python -I tools/icache.py build/icprof/match.tsv [-o tools/icache_sites.txt]
"""
import argparse
import collections
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("profiles", nargs="+")
    ap.add_argument("-o", "--out", default=str(ROOT / "tools/icache_sites.txt"))
    ap.add_argument("--coverage", type=float, default=0.99, help="fraction of all indirect calls the sites cover")
    ap.add_argument("--min-share", type=float, default=0.05, help="a target's minimum share of its site's calls")
    ap.add_argument("--max-targets", type=int, default=2)
    args = ap.parse_args()

    sites = collections.defaultdict(collections.Counter)
    for p in args.profiles:
        rows = [line.split() for line in Path(p).read_text().splitlines() if line.strip()]
        total = sum(int(n) for *_, n in rows)
        for s, t, n in rows:
            sites[int(s, 16)][int(t, 16)] += int(n) / total
    total = sum(sum(c.values()) for c in sites.values())
    ranked = sorted(sites.items(), key=lambda kv: -sum(kv[1].values()))

    out, covered, cached = [], 0.0, 0.0
    for s, c in ranked:
        if covered >= args.coverage * total:
            break
        n = sum(c.values())
        covered += n
        ts = [(t, k) for t, k in c.most_common(args.max_targets) if t and k >= args.min_share * n]
        cached += sum(k for _, k in ts)
        if ts:
            out.append(f"{s:#x} " + " ".join(f"{t:#x}" for t, _ in ts) + f"  # {n / total:.2%}: "
                       + " ".join(f"{k / n:.0%}" for _, k in ts))
    Path(args.out).write_text(
        f"# tools/icache.py {' '.join(Path(p).name for p in args.profiles)}: {len(out)} sites, "
        f"{cached / total:.1%} of indirect calls hit a cached target\n" + "\n".join(out) + "\n")
    print(f"{len(out)} sites of {len(sites)}; they take {covered / total:.1%} of calls, "
          f"{cached / total:.1%} hit a cached target -> {args.out}")


if __name__ == "__main__":
    main()
