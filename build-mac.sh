#!/bin/sh
# macOS build (Homebrew): ./build-mac.sh [Debug|Release] [target]
set -e
CONFIG=${1:-Debug}
BREW=$(brew --prefix)
export PKG_CONFIG_PATH="$BREW/opt/openssl@3/lib/pkgconfig:$BREW/opt/icu4c/lib/pkgconfig:$BREW/opt/curl/lib/pkgconfig:$BREW/opt/libpng/lib/pkgconfig:$BREW/opt/jpeg-turbo/lib/pkgconfig:$PKG_CONFIG_PATH"
DIR="build/mac-$(echo "$CONFIG" | tr '[:upper:]' '[:lower:]')"
[ -f "$DIR/build.ninja" ] || cmake -S . -B "$DIR" -G Ninja -DCMAKE_BUILD_TYPE="$CONFIG" -DST_BUILD_TESTS=OFF \
    -DCMAKE_PREFIX_PATH="$BREW/opt/openssl@3;$BREW/opt/curl;$BREW/opt/icu4c"
cmake --build "$DIR" ${2:+--target "$2"} -- -k 0
