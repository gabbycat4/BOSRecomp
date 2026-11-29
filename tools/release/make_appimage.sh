#!/usr/bin/env bash
# Builds Blades of Steel Recompiled as a Linux AppImage on this PC.
#
#   bash tools/release/make_appimage.sh
#
# Packages the play build (build-play: the shared engine ~/Projects/nesrecomp,
# the configuration that was tested) as BladesOfSteelRecompiled-x86_64.AppImage
# in this folder. It uses this system's SDL2, freetype and harfbuzz (not
# bundled), so it runs on distributions as new as this one.
# Needs: cmake, ninja, gcc, SDL2 development files, curl, and your ROM as
# bos.nes here (the build generates the game's code from it; the ROM itself
# is never put in the AppImage, nor is the rink memory).
set -euo pipefail
cd "$(dirname "$0")/../.."
build=build-play
out=build-appimage
app="$out/AppDir"

if [ ! -f "$build/CMakeCache.txt" ]; then
    cmake -S . -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DNESRECOMP_ROOT="$HOME/Projects/nesrecomp"
fi
grep -q '^CMAKE_BUILD_TYPE:STRING=Release' "$build/CMakeCache.txt" || { echo "$build is not a Release build" >&2; exit 1; }
cmake --build "$build" --parallel

rm -rf "$app"
mkdir -p "$app/usr/bin" "$app/usr/share/bosrecomp" "$app/usr/share/doc/bosrecomp"
cp "$build/bosrecomp" "$app/usr/bin/"
strip "$app/usr/bin/bosrecomp"
cp -R "$build/assets" "$app/usr/share/bosrecomp/assets"

# licences: this port, the engine, the launcher/menu, the FM synth
doc="$app/usr/share/doc/bosrecomp"
engine="$(sed -n 's/^NESRECOMP_ROOT:PATH=//p' "$build/CMakeCache.txt")"
ui="$(sed -n 's/^NESRECOMP_RECOMP_UI:STRING=//p' "$build/CMakeCache.txt")"
[ -n "$ui" ] || ui=recomp-ui
cp LICENSE "$doc/BOSRecomp-LICENSE.txt"
cp NOTICE "$doc/BOSRecomp-NOTICE.txt"
cp README.md "$doc/README.md"
cp "$engine/LICENSE" "$doc/NESRecomp-LICENSE.txt"
cp "$engine/PERMISSIONS.md" "$doc/NESRecomp-PERMISSIONS.md" 2>/dev/null || true
cp "$engine/runner/cyc/vendor/emu2413/LICENSE" "$doc/emu2413-LICENSE.txt" 2>/dev/null || true
cp "$ui/LICENSE" "$doc/recomp-ui-LICENSE.txt" 2>/dev/null || true

cp packaging/linux/AppRun "$app/AppRun"
chmod +x "$app/AppRun"
cp packaging/linux/bosrecomp.desktop packaging/linux/bosrecomp.png "$app/"
ln -s bosrecomp.png "$app/.DirIcon"
echo "$(git describe --tags --always --dirty)-$(date +%Y%m%d%H%M)" > "$app/VERSION"
chmod -R u+rwX,go+rX "$app"          # appimagetool refuses files only their owner can read

if find "$app" \( -iname '*.nes' -o -iname 'rink*.bin' \) | grep -q .; then
    echo "A ROM or rink memory is in the package; stopping." >&2
    exit 1
fi

tool="$out/appimagetool"
if [ ! -x "$tool" ]; then
    curl -fsSL -o "$tool" https://github.com/AppImage/appimagetool/releases/download/continuous/appimagetool-x86_64.AppImage
    chmod +x "$tool"
fi
ARCH=x86_64 "$tool" --appimage-extract-and-run "$app" BladesOfSteelRecompiled-x86_64.AppImage
echo "Built BladesOfSteelRecompiled-x86_64.AppImage ($(cat "$app/VERSION"))"
