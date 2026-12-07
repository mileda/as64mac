#!/bin/sh
# Build as64mac from your own game files: lift as64.exe (AS64 1.2.15), its ICU/vcomp DLLs and the vanilla
# d3dcompiler_47.dll to C, compile them for Apple Silicon with the profile in pgo/ (PGO + ThinLTO), and link
# build/as64mac. Settings come from local.env (copy local.env.example). See README.md.
#   sh build.sh            the whole build (a few minutes)
#   sh build.sh check      only check the inputs and tools
set -e
cd "$(dirname "$0")"
ROOT=$(pwd)
[ -f local.env ] || { echo "no local.env: cp local.env.example local.env, then edit it"; exit 1; }
. ./local.env
export AS2_DIR AS64_PKG STEAMWORKS_SDK
PY=${PY:-$ROOT/.venv/bin/python}
export PY
say() { printf '\n== %s (%s)\n' "$1" "$(date +%H:%M:%S)"; }
die() { printf '\nbuild.sh: %s\n' "$1"; exit 1; }
# run a step, its output in build/build.log; on failure show the end of it and stop
step() { "$@" >> build/build.log 2>&1 || { tail -25 build/build.log; die "failed: $*  (whole log: build/build.log)"; }; }

say "checking tools and inputs"
[ "$(uname -m)" = arm64 ] || die "needs an Apple Silicon Mac (arm64)"
command -v clang >/dev/null || die "no clang: xcode-select --install"
xcrun --find llvm-profdata >/dev/null 2>&1 || die "no llvm-profdata: install the Xcode Command Line Tools"
command -v sdl2-config >/dev/null || die "no SDL2: brew install sdl2"
[ -f "$AS2_DIR/d3dcompiler_47.dll" ] && [ -d "$AS2_DIR/resource" ] ||
    die "AS2_DIR is not the vanilla Men of War: Assault Squad 2 folder (Windows files): $AS2_DIR"
[ -f "$AS64_PKG/as64.exe" ] || die "AS64_PKG is not the unpacked AS64.7z (no as64.exe): $AS64_PKG"
[ -f "$STEAMWORKS_SDK/steam/steam_api.h" ] || die "STEAMWORKS_SDK has no steam/steam_api.h: $STEAMWORKS_SDK"
STEAMLIB="$HOME/Library/Application Support/Steam/Steam.AppBundle/Steam/Contents/MacOS/Frameworks/Steam Helper.app/Contents/MacOS/libsteam_api.dylib"
[ -f "$STEAMLIB" ] || die "no libsteam_api.dylib from the Mac Steam client: install Steam for Mac and log in once"
# The lifted code, the inline-cache sites and the PGO profile are made for exactly these files.
bad=0
while read -r sum where file; do
    case $where in as64) d=$AS64_PKG ;; as2) d=$AS2_DIR ;; esac
    got=$(shasum -a 256 "$d/$file" 2>/dev/null | cut -d' ' -f1)
    [ "$got" = "$sum" ] || { echo "  different file: $d/$file"; bad=1; }
done <<EOF
ba42b274c65fcab67a3509eef9523db3e5c24f1fd3a5bb8e3e14460179df26a7 as64 as64.exe
5a8aa85945b591ebd8b03d485cc32526904fb447fd626325fae035c9a688c31c as64 as64.pdb
c32696ca01b35c1b26a9146f3fd7544abbbec9586a6ef30765e618ed9c0f486d as64 icuuc77.dll
9c3773bbe7ddafdf7aaa0ac2d40d310e043f144028bef3a22ea2da3a8bcf4cc4 as64 icuin77.dll
95d4ce4a6802d1e18b5e0e1722cc30ea72ca7e033f83828f05c0b7b993fe7cbf as64 vcomp140.dll
260e127610beb8492371d4707a1302eb0dde53418bca05beadd459e0d3625a51 as64 mss64.dll
d843052475159aa0f4343e35b8607c58b3f8d371031c48fd818bbb6f5db9b1ca as64 mss/binkawin64.asi
f8a65be40bb3c8d9d91889280027008a0cc21a0f75fc8b52946af2f76040c00d as64 mss/mss64dolby.flt
d1d8be9d7723b39b11d12bc613f6afba51af82d6195677eda1c84cb8c1ad75a9 as64 mss/mss64ds3d.flt
955c7cb66bbeddfabec2ff27901328fa7edddf6a2e5ab64b5b68e57e6a106c2f as64 mss/mss64dsp.flt
0fdb47d69128bcabec130a1ea5da99da2995c7431d1de33f2ea6e4d4619c8f23 as64 mss/mss64eax.flt
1c2d952166f301e08ac1c6ffd8aacfca3da20daf0eae7d32eca131cbfa182c20 as64 mss/mss64mp3.asi
7a5c79e1b4a03febf49f4c5ba3463066b74c6084d5d721deacd21b55dbf9b63d as64 mss/mss64ogg.asi
da11052a8e7ed95a892331d0d8cb02292c27079f4fb8b4fb61185ed66ff5f125 as64 mss/mss64srs.flt
61dd8e1f6f0cc0c14e57371843c086674b3b7ca5db05381bb42e026c3fdd8686 as2 d3dcompiler_47.dll
EOF
[ $bad = 0 ] || die "these are not AS64 1.2.15 / the current Steam AS2 files (README: Requirements)"
echo "ok"
[ "$1" = check ] && exit 0

if [ ! -x "$PY" ]; then
    say "Python environment (.venv)"
    BASE=""  # the translator needs Python 3.10+; macOS's own python3 is 3.9
    for p in python3.13 python3.12 python3.11 python3.10 python3; do
        command -v $p >/dev/null && $p -c 'import sys; sys.exit(sys.version_info < (3, 10))' 2>/dev/null && { BASE=$p; break; }
    done
    if [ -n "$BASE" ]; then
        $BASE -m venv .venv && .venv/bin/pip install -q -r requirements.txt || die "pip install failed"
    elif command -v uv >/dev/null; then
        uv venv -q -p 3.13 .venv && uv pip install -q -p .venv/bin/python -r requirements.txt || die "uv install failed"
    else
        die "needs Python 3.10 or newer: brew install python@3.13"
    fi
fi

mkdir -p build && : > build/build.log
say "game folder (game/: links to your files; the Steam folder is never written)"
step sh tools/make_game_root.sh
echo "$ROOT/game"

say "Steam bridge"
mkdir -p build/steam
cp "$STEAMLIB" build/steam/libsteam_api.dylib
step $PY -I tools/steam_gen.py

say "symbols (as64.pdb)"
step $PY -I tools/pdb.py game/as64.pdb build/syms.tsv

. tools/mods.sh
for m in $MODS; do
    say "analysing $m"
    step $PY -I tools/discover.py $m
    step $PY -I tools/ehinfo.py $m
    step $PY -I tools/memorder.py $m
done
# "0 failures" only counts decoded code: stop if a stored address points into bytes discover.py never decoded
say "coverage check (code discovery missed)"
step $PY -I tools/coverage_check.py $MODS
# The inline caches (tools/icache_sites.txt) only call functions listed in build/fn_table.c (lift.py is_lifted),
# which comes from the lifted modules: on a first build (or new game files), lift once for the list, then again with
# the caches.
if ! $PY -I tools/fn_table.py --check build/fn_table.c $MODS; then
    say "lifting (first pass, for the function list)"
    for m in $MODS; do step $PY -I tools/lift_all.py $m; done
    step $PY -I tools/fn_table.py build/fn_table.c $MODS
fi
for m in $MODS; do
    say "lifting $m"
    step $PY -I tools/lift_all.py $m
done

say "lifting d3dcompiler_47 (the shader compiler helper)"
step $PY -I tools/gen_d3dc.py

say "compiling (PGO + ThinLTO; the longest step)"
mkdir -p build/pgo
cp pgo/as64mac.profdata build/pgo/as64mac.profdata
step sh tools/pgo.sh use
tail -2 build/build.log
mv build/as64mac.new build/as64mac

say "done"
echo "play:  $ROOT/build/as64mac      (Steam for Mac must be running and logged in)"
