#!/bin/sh
# Puts a self-contained ShadeTube.app (bundle-app.sh) into a compressed .dmg, beside a link to /Applications:
#   packaging/macos/make-dmg.sh build/mac-release/ShadeTube.app [out dir]   ->   <out dir>/ShadeTube-<ver>-<arch>.dmg
# and a .sha256 next to it, plus a "sha256: <hex>  <file>" line on stdout (for the release notes), the .dmg's path last.
# The version comes from the app's Info.plist, the architecture from its binary; the out dir defaults to the app's
# folder. Only system tools (ditto, hdiutil). The .dmg itself isn't signed: the app inside carries the signature.
set -eu
[ $# -ge 1 ] && [ -d "$1/Contents/MacOS" ] || { echo "usage: $0 path/to/ShadeTube.app [out dir]" >&2; exit 2; }
APP=$(cd "$1" && pwd -P)
OUT=${2:-$(dirname "$APP")}
mkdir -p "$OUT"
VERSION=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' "$APP/Contents/Info.plist")
ARCH=$(lipo -archs "$APP/Contents/MacOS/shadetube" | tr ' ' '-')
DMG="$OUT/ShadeTube-$VERSION-$ARCH.dmg"

STAGE=$(mktemp -d)
trap 'rm -rf "$STAGE"' EXIT
ditto "$APP" "$STAGE/ShadeTube.app"   # keeps the signature, symlinks and extended attributes
ln -s /Applications "$STAGE/Applications"
rm -f "$DMG"
# ULFO (LZFSE): smaller than UDZO and opens on every macOS the app runs on.
hdiutil create -quiet -volname "ShadeTube $VERSION" -srcfolder "$STAGE" -fs HFS+ -format ULFO "$DMG"
hdiutil verify -quiet "$DMG"
NAME=$(basename "$DMG")
(cd "$OUT" && shasum -a 256 "$NAME" > "$NAME.sha256")
echo "sha256: $(cat "$DMG.sha256")"
echo "$DMG"
