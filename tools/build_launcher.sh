#!/bin/sh
# Link the as64mac launcher: runtime/*.c host code + the lifted modules (tools/lift_all.py + tools/build_gen.sh for
# each of as64, icuuc77, icuin77, vcomp140 first) + one FN_TABLE over all of them -> build/as64mac
#   MAIN=runtime/seh_test.c OUT=build/seh_test sh tools/build_launcher.sh   the same with a test's main
#   XFLAGS (compile and link) / LDXFLAGS (link only): PGO / ThinLTO, tools/pgo.sh
set -e
MAIN=${MAIN:-runtime/main.c}
OUT=${OUT:-build/as64mac}
cd "$(dirname "$0")/.."
PY=${PY:-.venv/bin/python}
[ -f local.env ] && . ./local.env  # STEAMWORKS_SDK etc. (build.sh writes it)
$PY -I tools/crt_alias.py
$PY -I tools/fn_table.py build/fn_table.c as64 icuuc77 icuin77 vcomp140
# the D3DCompile helper (build/d3dc_helper: the vanilla 32-bit d3dcompiler_47 lifted by tools/gen_d3dc.py; runtime/d3dcompiler.c)
sh tools/build_d3dc.sh
# steam_api64 over the Mac Steam client's libsteam_api.dylib (build/steam/; tools/steam_gen.py writes steam_gen.inc)
clang++ -std=c++20 -c -O2 -fno-strict-aliasing -g -w -ffp-contract=off $XFLAGS -Iruntime -Ibuild/steam -I "${STEAMWORKS_SDK:?set STEAMWORKS_SDK (local.env)}" runtime/steam.cpp -o build/steam/steam.o
clang -O2 -fno-strict-aliasing -g ${WFLAGS:--w} -ffp-contract=off $XFLAGS $LDXFLAGS -Iruntime -DAS64MAC_BUILD_DIR="\"$(pwd)/build\"" runtime/rt.c runtime/proc.c runtime/hle.c runtime/kernel32*.c "$MAIN" runtime/lazy_dll.c runtime/crt_dll.c runtime/user32.c runtime/shell32.c runtime/comctl32.c runtime/advapi32.c runtime/dbghelp.c runtime/d3dcompiler.c runtime/miles.c runtime/winhttp.c runtime/com.c runtime/dwrite.c runtime/wic.c runtime/ole32.c runtime/ws2_32.c runtime/iphlpapi.c runtime/seh.c runtime/dxgi.c runtime/dxbc_msl.c \
    -x objective-c runtime/d3d11.m runtime/gdi32.m -x none build/crt_alias.c build/steam/steam.o \
    build/fn_table.c build/as64/obj/*.o build/icuuc77/obj/*.o build/icuin77/obj/*.o build/vcomp140/obj/*.o $(sdl2-config --cflags) -L"$(sdl2-config --prefix)/lib" -lSDL2 \
    -framework Cocoa -framework CoreGraphics -framework CoreFoundation -framework Metal -framework MetalFX -framework QuartzCore \
    -framework ImageIO -framework CoreText -framework AudioToolbox -lcurl -lz -liconv -licucore -lc++ -o "$OUT"
