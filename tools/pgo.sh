#!/bin/sh
# Profile-guided + ThinLTO build of the launcher (IR PGO; after ~/mow4mac/tools/pgo.sh). The profile comes from the
# user's own replay, so it lives in build/pgo/. The gen and use builds must compile the SAME lifted sources: lift
# (tools/lift_all.py) before `gen`, never between `gen` and `use`.
#   sh tools/pgo.sh gen     instrumented build -> build/as64mac.pgogen (clears build/pgo/raw/); the game writes
#                           build/pgo/raw/*.profraw when it exits (runtime/rt.c rt_exit_flush)
#   sh tools/pgo.sh merge   build/pgo/raw/*.profraw -> build/pgo/as64mac.profdata
#   sh tools/pgo.sh use     PGO + ThinLTO build -> build/as64mac.new (LTO cache build/lto_cache/); counts the
#                           functions whose profile no longer matches (build/pgo/use_warnings.txt)
# -ffp-contract=off is compiled into the bitcode (no `contract` flags on fmul/fadd), so the link-time codegen can't fuse
# them into fmadd either; `use` counts fmadd in the lifted functions to show it (docs/TODO.md: Windows bit-exactness).
set -e
cd "$(dirname "$0")/.."
ROOT=$(pwd)
MODS="as64 icuuc77 icuin77 vcomp140"
case "$1" in
gen)
    rm -rf build/pgo/raw && mkdir -p build/pgo/raw
    X="-fprofile-generate=$ROOT/build/pgo/raw -DAS64MAC_PGO_GEN"
    for m in $MODS; do FORCE=1 XFLAGS="$X" sh tools/build_gen.sh "$m"; done
    XFLAGS="$X" OUT=build/as64mac.pgogen sh tools/build_launcher.sh
    ;;
merge)
    xcrun llvm-profdata merge -o build/pgo/as64mac.profdata build/pgo/raw/*.profraw
    ls -l build/pgo/as64mac.profdata
    ;;
use)
    [ -f build/pgo/as64mac.profdata ] || { echo "no build/pgo/as64mac.profdata: gen, run, merge first"; exit 1; }
    mkdir -p build/lto_cache
    X="-fprofile-use=$ROOT/build/pgo/as64mac.profdata -flto=thin"
    # -w hides IR PGO's "hash mismatch" (a function whose code changed since the profile gets no profile): show only
    # those (-Wbackend-plugin) and count them, so a stale profile is seen before a measurement.
    W="-Wno-everything -Wbackend-plugin"
    : > build/pgo/use_warnings.txt
    for m in $MODS; do
        FORCE=1 XFLAGS="$X" WFLAGS="$W" sh tools/build_gen.sh "$m" >> build/pgo/use_warnings.txt 2>&1 ||
            { tail -20 build/pgo/use_warnings.txt; exit 1; }
    done
    XFLAGS="$X" WFLAGS="$W" LDXFLAGS="-Wl,-cache_path_lto,$ROOT/build/lto_cache" OUT=build/as64mac.new \
        sh tools/build_launcher.sh >> build/pgo/use_warnings.txt 2>&1 || { tail -20 build/pgo/use_warnings.txt; exit 1; }
    echo "functions whose profile no longer matches (stale profile: gen, replay, merge again): $(grep -c 'hash mismatch' build/pgo/use_warnings.txt)"
    echo "fmadd-family instructions in lifted functions (compare with a non-LTO build):"
    otool -tV build/as64mac.new | awk '/^_F_[0-9a-f]+:/{f=1; next} /^_[A-Za-z]/{f=0} f && /\tf(n)?m(add|sub)\t/{n++} END{print n+0}'
    ;;
*)
    echo "usage: sh tools/pgo.sh gen|merge|use"; exit 2
    ;;
esac
