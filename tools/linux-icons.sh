#!/usr/bin/env bash
# Renders the Linux app icons (hicolor theme sizes) from assets/logo/app-icon.svg into packaging/linux/icons/.
# Run after the logo changes and commit the result (packages install the folder as it is: cmake/LinuxPackaging.cmake).
# Needs rsvg-convert (librsvg2-bin); ImageMagick's convert is the fallback.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SVG="$ROOT/assets/logo/app-icon.svg"
ID=io.github.shadesofdeath.ShadeTube
OUT="$ROOT/packaging/linux/icons/hicolor"
rm -rf "$OUT"
mkdir -p "$OUT/scalable/apps"
cp "$SVG" "$OUT/scalable/apps/$ID.svg"
for s in 16 22 24 32 48 64 128 256 512; do
    d="$OUT/${s}x${s}/apps"
    mkdir -p "$d"
    if command -v rsvg-convert >/dev/null; then
        rsvg-convert -w "$s" -h "$s" -o "$d/$ID.png" "$SVG"
    else
        convert -background none -density 384 "$SVG" -resize "${s}x${s}" "$d/$ID.png"
    fi
done
command -v optipng >/dev/null && optipng -quiet -o7 "$OUT"/*/apps/*.png || true
find "$OUT" -type f | sort
