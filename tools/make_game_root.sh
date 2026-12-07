#!/bin/sh
# Build the virtual game root <repo>/game: AS64 expects to sit in the vanilla AS2 folder, which is
# the user's Steam copy and is never written. So:
#   - vanilla content (resource/, localization.pak, mods/, N.pat): symbolic links into the Steam copy; the runtime
#     refuses every write that resolves under it (runtime/kernel32_file.c read_only);
#   - the AS64 package (unpacked AS64.7z: as64.exe, DLLs, as64/, mss/ 64-bit filters, steam_appid.txt): links;
#   - the vanilla 32-bit d3dcompiler_47.dll (runtime/d3dcompiler.c's helper runs it): a link;
#   - what the game writes (log/, profiles/, shader_cache/, screenshots/): real folders here.
# Re-running adds what is missing and repoints our links (a new AS64 package or Steam folder); real files and
# folders here (what the game wrote) are never touched. The launcher uses it by default (runtime/main.c; AS64_DIR overrides).
set -e
#   AS2_DIR=<vanilla Steam folder> AS64_PKG=<unpacked AS64.7z> sh tools/make_game_root.sh
VANILLA="${AS2_DIR:-$HOME/Games/Men of War Assault Squad 2}"
AS64="${AS64_PKG:?set AS64_PKG to the folder AS64.7z was unpacked into}"
[ -f "$VANILLA/d3dcompiler_47.dll" ] || { echo "not the vanilla AS2 folder (no d3dcompiler_47.dll): $VANILLA"; exit 1; }
[ -f "$AS64/as64.exe" ] || { echo "not an unpacked AS64 package (no as64.exe): $AS64"; exit 1; }
ROOT="$(cd "$(dirname "$0")/.." && pwd)/game"
mkdir -p "$ROOT"
link() {
    t="$ROOT/$(basename "$1")"
    if [ -L "$t" ]; then [ "$(readlink "$t")" = "$1" ] || ln -sfn "$1" "$t"
    elif [ ! -e "$t" ]; then ln -s "$1" "$t"; fi
}
for f in resource localization.pak mods d3dcompiler_47.dll; do link "$VANILLA/$f"; done
for f in "$VANILLA"/*.pat; do [ -e "$f" ] && link "$f"; done
for f in "$AS64"/*; do [ "$(basename "$f")" = log ] || link "$f"; done
# links left into another (older) AS64 package for files this one no longer has
for t in "$ROOT"/*; do
    [ -L "$t" ] || continue
    d=$(dirname "$(readlink "$t")")
    [ "$d" != "$AS64" ] && [ -f "$d/as64.exe" ] && [ ! -e "$AS64/$(basename "$t")" ] && rm "$t"
done
mkdir -p "$ROOT/log" "$ROOT/profiles" "$ROOT/shader_cache" "$ROOT/screenshots"
echo "game root: $ROOT"
ls -l "$ROOT"
