#!/bin/sh
# Compile build/<module>/gen/*.c (tools/lift_all.py's output) into build/<module>/obj/*.o, in parallel, skipping objects
# newer than their source and the headers it includes (funcs.h -> cpu.h -> rcpss_tab.h). -ffp-contract=off: x86 rounds
# each SSE operation (docs/PLAN.md K8, runtime/cpu.h). OPT=-O1 for the old level (-O2 like mow4mac, TODO 65).
# XFLAGS: extra flags (PGO / ThinLTO: tools/pgo.sh); FORCE=1 rebuilds every object (a flag change isn't seen).
#   sh tools/build_gen.sh [module]
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"
MOD=${1:-as64}
# relative: PGO names a file's static functions by the path it was compiled as, so the profile in pgo/ fits any clone
GEN=build/$MOD/gen
OBJ=build/$MOD/obj
mkdir -p "$OBJ"
export ROOT GEN OBJ XFLAGS FORCE OPT WFLAGS
ls "$GEN"/*.c | xargs -P "$(sysctl -n hw.ncpu)" -n 1 sh -c '
  src=$1; o=$OBJ/$(basename "$src" .c).o
  [ -n "$FORCE" ] && stale=1; for d in "$src" "$ROOT/runtime/cpu.h" "$ROOT/runtime/rcpss_tab.h" "$GEN/funcs.h"; do [ "$o" -nt "$d" ] || stale=1; done
  [ -z "$stale" ] && exit 0
  clang ${OPT:--O2} -fno-strict-aliasing ${WFLAGS:--w} -ffp-contract=off $XFLAGS -I"$ROOT/runtime" -I"$GEN" -c "$src" -o "$o"' sh
echo "objects in $OBJ"
