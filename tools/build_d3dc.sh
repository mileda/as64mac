#!/bin/sh
# Build build/d3dc_helper, the D3DCompile helper process (d3dc/d3dc_main.c; TODO 17, K4 (b)): the vanilla
# d3dcompiler_47 lifted by tools/gen_d3dc.py (d3dc/gen) + mow4mac's 32-bit runtime (d3dc/runtime32, a copy), with mow4mac's flags
# (tools/build_all.py _cc: -O2 -ffp-contract=off -fno-strict-aliasing). Chunk objects are kept between builds.
set -e
cd "$(dirname "$0")/.."
[ -f d3dc/gen/table.c ] || { echo "run tools/gen_d3dc.py first"; exit 1; }
mkdir -p build/d3dc_obj
CC="clang -c -O2 -ffp-contract=off -fno-strict-aliasing -w -Id3dc/runtime32 -Id3dc/gen -Id3dc"
# chunks: only when the source is newer than the object
ls d3dc/gen/chunk*.c | while read s; do o=build/d3dc_obj/$(basename "$s" .c).o; [ "$o" -nt "$s" ] || echo "$s"; done |
    xargs -P "$(sysctl -n hw.ncpu)" -I{} sh -c 'clang -c -O2 -ffp-contract=off -fno-strict-aliasing -w -Id3dc/runtime32 -Id3dc/gen "{}" -o "build/d3dc_obj/$(basename "{}" .c).o"'
RT="rt.c heap.c proc.c hle.c msvcr120.c msvcr120_stdio.c msvcr120_string.c msvcr120_math.c msvcr120_concrt.c kernel32.c
    kernel32_file.c kernel32_mow.c sync.c thread.c seh.c undname.c ucrt.c sched.c joblog.c d3dcompiler.c"
objs=""
for f in $RT; do $CC "d3dc/runtime32/$f" -o "build/d3dc_obj/rt_${f%.c}.o"; objs="$objs build/d3dc_obj/rt_${f%.c}.o"; done
$CC d3dc/gen/table.c -o build/d3dc_obj/table.o
$CC d3dc/d3dc_main.c -o build/d3dc_obj/main.o
$CC d3dc/xvid_kernel32.c -o build/d3dc_obj/xvid_kernel32.o
clang build/d3dc_obj/chunk*.o build/d3dc_obj/table.o build/d3dc_obj/main.o build/d3dc_obj/xvid_kernel32.o $objs -o build/d3dc_helper
echo "build/d3dc_helper"
