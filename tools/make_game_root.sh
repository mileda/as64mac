#!/bin/sh
# Build the virtual game root <repo>/game: AS64 expects to sit in the vanilla AS2 folder, which is
# the user's Steam copy and is never written. So:
#   - vanilla content (resource/, localization.pak, mods/, N.pat): symbolic links into the Steam copy; the runtime
#     refuses every write that resolves under it (runtime/kernel32_file.c read_only);
#   - the AS64 package (unpacked AS64.7z: as64.exe, DLLs, as64/, mss/ 64-bit filters, steam_appid.txt): links;
#   - the vanilla 32-bit d3dcompiler_47.dll (runtime/d3dcompiler.c's helper runs it): a link;
#   - what the game writes (log/, profiles/, shader_cache/, screenshots/): real folders here.
# Re-running only adds what is missing. The launcher uses it by default (runtime/main.c; AS64_DIR overrides).
set -e
#   AS2_DIR=<vanilla Steam folder> AS64_PKG=<unpacked AS64.7z> sh tools/make_game_root.sh
VANILLA="${AS2_DIR:-$HOME/Games/Men of War Assault Squad 2}"
AS64="${AS64_PKG:?set AS64_PKG to the folder AS64.7z was unpacked into}"
[ -f "$VANILLA/d3dcompiler_47.dll" ] || { echo "not the vanilla AS2 folder (no d3dcompiler_47.dll): $VANILLA"; exit 1; }
[ -f "$AS64/as64.exe" ] || { echo "not an unpacked AS64 package (no as64.exe): $AS64"; exit 1; }
ROOT="$(cd "$(dirname "$0")/.." && pwd)/game"
mkdir -p "$ROOT"
link() { [ -e "$ROOT/$(basename "$1")" ] || [ -L "$ROOT/$(basename "$1")" ] || ln -s "$1" "$ROOT/"; }
for f in resource localization.pak mods d3dcompiler_47.dll; do link "$VANILLA/$f"; done
for f in "$VANILLA"/*.pat; do [ -e "$f" ] && link "$f"; done
for f in "$AS64"/*; do [ "$(basename "$f")" = log ] || link "$f"; done
mkdir -p "$ROOT/log" "$ROOT/profiles" "$ROOT/shader_cache" "$ROOT/screenshots"
echo "game root: $ROOT"
ls -l "$ROOT"
