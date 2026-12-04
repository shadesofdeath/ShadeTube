#!/bin/sh
# Wraps a macOS build into ShadeTube.app (development use: links Homebrew's libraries; bundle-app.sh makes it
# self-contained).
#   packaging/macos/make-app.sh build/mac-debug   ->   build/mac-debug/ShadeTube.app
set -e
BUILD=${1:-build/mac-debug}
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
APP="$BUILD/ShadeTube.app"
VERSION=$(sed -n 's/^project(ShadeTube VERSION \([0-9.]*\).*/\1/p' "$ROOT/CMakeLists.txt")
rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"
cp "$BUILD/bin/shadetube" "$APP/Contents/MacOS/shadetube"
sed "s/@VERSION@/$VERSION/g" "$ROOT/packaging/macos/Info.plist.in" > "$APP/Contents/Info.plist"
# Icon: the 512 px PNG of the Linux icon set -> .icns
ICONSET=$(mktemp -d)/ShadeTube.iconset
mkdir -p "$ICONSET"
SRC="$ROOT/packaging/linux/icons/hicolor/512x512/apps/io.github.shadesofdeath.ShadeTube.png"
for s in 16 32 128 256 512; do
    sips -z $s $s "$SRC" --out "$ICONSET/icon_${s}x${s}.png" >/dev/null
    d=$((s * 2)); [ $d -le 512 ] && sips -z $d $d "$SRC" --out "$ICONSET/icon_${s}x${s}@2x.png" >/dev/null
done
iconutil -c icns "$ICONSET" -o "$APP/Contents/Resources/ShadeTube.icns"
codesign --force --sign - "$APP" >/dev/null 2>&1 || true   # ad-hoc signature (local runs)
echo "$APP"
