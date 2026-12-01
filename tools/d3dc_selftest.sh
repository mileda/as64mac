#!/bin/sh
# Self-test of build/d3dc_helper (as ~/mow4mac/build/suite/t_d3dc.sh): D3DCompile on vanilla AS2's own shader sources
# with the defines of 24 shipped .pso keys (gamelogic.pak shader/cache/dx11.0) + the user's CrossOver-compiled ones;
# the DXBC compared byte for byte. Output build/d3dc_selftest/run.txt; last line the verdict.
cd "$(dirname "$0")/.."
G="${AS2_DIR:-$HOME/Games/Men of War Assault Squad 2}"; X=build/d3dc_t; D=build/d3dc_selftest
mkdir -p $D
[ -d $X/shader/dx10 ] || { mkdir -p $X; unzip -o -q "$G/resource/gamelogic.pak" "shader/*" -d $X; }
: > $D/list.txt
for f in $(ls $X/shader/cache/dx11.0 | awk 'NR % 96 == 1' | head -24); do printf '%s\t%s\n' "$PWD/$X/shader/cache/dx11.0/$f" "$PWD/$X/shader/dx10" >> $D/list.txt; done
for f in "$HOME/Documents/My Games/Men of War - Assault Squad 2"/shader_cache/dx11.0/*.pso; do
    [ -f "$f" ] && printf '%s\t%s\n' "$f" "$PWD/$X/shader/dx10" >> $D/list.txt; done
perl -e 'alarm 150; exec @ARGV' build/d3dc_helper "$G/d3dcompiler_47.dll" --selftest "$PWD/$D/list.txt" > $D/run.txt 2>&1
echo "exit $?" >> $D/run.txt
grep '\[d3dc\] selftest:' $D/run.txt || { echo "FAIL"; tail -5 $D/run.txt; }
