#!/bin/zsh
# Build dist/Deadpool.app: the recompiled game + runtime, with SDL3 bundled and ad-hoc signed.
# The game data is not copied; the app finds the PC game folder on first launch (and remembers it).
# usage: tools/package.sh
set -euo pipefail
cd "${0:A:h}/.."

ninja -C build
app=dist/Deadpool.app
rm -rf "$app"
mkdir -p "$app/Contents/MacOS" "$app/Contents/Frameworks" "$app/Contents/Resources"

exe="$app/Contents/MacOS/DeadpoolRecomp"
cp build/DeadpoolRecomp "$exe"

# Bundle SDL3 next to the executable.
sdl=$(otool -L build/DeadpoolRecomp | awk '/libSDL3/ {print $1}')
sdl_name=${sdl:t}
cp -L "$sdl" "$app/Contents/Frameworks/$sdl_name"
chmod u+w "$app/Contents/Frameworks/$sdl_name"
install_name_tool -id "@executable_path/../Frameworks/$sdl_name" "$app/Contents/Frameworks/$sdl_name"
install_name_tool -change "$sdl" "@executable_path/../Frameworks/$sdl_name" "$exe"

# Icon from the game's own icon.ico, if the game folder is where we expect it.
game=${DEADPOOL_GAME:-$(cat ~/Library/Application\ Support/DeadpoolRecomp/game_path.txt 2>/dev/null)}
ico="$game/icon.ico"
if [[ -f $ico ]]; then
    tmp=$(mktemp -d)
    sips -s format png "$ico" --out "$tmp/icon.png" >/dev/null
    mkdir "$tmp/AppIcon.iconset"
    for s in 16 32 128 256 512; do
        sips -z $s $s "$tmp/icon.png" --out "$tmp/AppIcon.iconset/icon_${s}x${s}.png" >/dev/null
        sips -z $((s * 2)) $((s * 2)) "$tmp/icon.png" --out "$tmp/AppIcon.iconset/icon_${s}x${s}@2x.png" >/dev/null
    done
    iconutil -c icns "$tmp/AppIcon.iconset" -o "$app/Contents/Resources/AppIcon.icns"
    rm -rf "$tmp"
fi

cat > "$app/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleName</key><string>Deadpool</string>
    <key>CFBundleDisplayName</key><string>Deadpool</string>
    <key>CFBundleIdentifier</key><string>local.deadpoolrecomp</string>
    <key>CFBundleExecutable</key><string>DeadpoolRecomp</string>
    <key>CFBundlePackageType</key><string>APPL</string>
    <key>CFBundleShortVersionString</key><string>0.1</string>
    <key>CFBundleVersion</key><string>1</string>
    <key>CFBundleIconFile</key><string>AppIcon</string>
    <key>LSMinimumSystemVersion</key><string>13.3</string>
    <key>LSApplicationCategoryType</key><string>public.app-category.action-games</string>
    <key>NSHighResolutionCapable</key><true/>
    <key>GCSupportsControllerUserInteraction</key><true/>
</dict>
</plist>
PLIST

codesign --force -s - "$app/Contents/Frameworks/$sdl_name"
codesign --force -s - "$app"
codesign --verify --deep "$app"
du -sh "$app"
echo "built $app"
