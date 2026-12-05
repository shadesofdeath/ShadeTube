#!/usr/bin/env bash
# Builds ShadeTube for Android (arm64-v8a, Android 10+; docs/DEVELOPMENT.md, Android) into build/android:
#   deps   the C/C++ libraries, statically, with vcpkg (android/vcpkg.json, android/triplets): ~1 h the first time
#   lib    libshadetube.so: the app's sources with the NDK (CMake + Ninja, ST_ANDROID)
#   apk    the APK around it, without Gradle: javac + d8 (the activity), aapt2 (manifest, icon), zipalign, apksigner
#          (the debug key, ~/.android/debug.keystore, made on first use) -> build/android/ShadeTube-<config>.apk
#
# Usage: tools/build-android.sh [deps|lib|apk|all] [Debug|Release]      (default: all Debug)
#   adb install -r build/android/ShadeTube-debug.apk; adb logcat -s ShadeTube
# Environment: ANDROID_HOME (default ~/Android/Sdk), ANDROID_NDK_HOME (default: the newest NDK there), VCPKG_ROOT
# (default ~/vcpkg), JOBS (default: all cores).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
STEP="${1:-all}"
CONFIG="${2:-Debug}"
SDK="${ANDROID_HOME:-$HOME/Android/Sdk}"
NDK="${ANDROID_NDK_HOME:-$(ls -d "$SDK"/ndk/* 2>/dev/null | sort -V | tail -1)}"
VCPKG="${VCPKG_ROOT:-$HOME/vcpkg}"
JOBS="${JOBS:-$(nproc)}"
API=29
TARGET_API=35
OUT="$ROOT/build/android"
DEPS="$OUT/vcpkg/arm64-android"
LIBDIR="$OUT/lib-${CONFIG,,}"

die() { echo "build-android: $*" >&2; exit 1; }
[ -d "$NDK" ] || die "no NDK (set ANDROID_NDK_HOME or install one with sdkmanager)"
export ANDROID_NDK_HOME="$NDK"

deps() {
    [ -x "$VCPKG/vcpkg" ] || die "no vcpkg at $VCPKG (git clone https://github.com/microsoft/vcpkg && ./bootstrap-vcpkg.sh)"
    "$VCPKG/vcpkg" install --x-manifest-root="$ROOT/android" --x-install-root="$OUT/vcpkg" \
        --overlay-triplets="$ROOT/android/triplets" --triplet arm64-android --host-triplet x64-linux
}

lib() {
    [ -d "$DEPS/lib" ] || die "no dependencies yet: tools/build-android.sh deps"
    # harfbuzz's and ICU's .pc files ask for -lc++: CMake would find the NDK's host libc++.so; the static one instead.
    # (the -U flags below: pkg-config is asked again on every configure, so a changed dependency is picked up)
    printf 'INPUT(-lc++_static -lc++abi)\n' > "$DEPS/lib/libc++.a"
    # Static libraries: pkg-config's --static flags (their private dependencies too), from vcpkg's .pc files only.
    PKG_CONFIG_LIBDIR="$DEPS/lib/pkgconfig:$DEPS/share/pkgconfig" PKG_CONFIG_PATH="" \
    cmake -S "$ROOT" -B "$LIBDIR" -G Ninja \
        -DCMAKE_BUILD_TYPE="$CONFIG" \
        -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
        -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-$API -DANDROID_STL=c++_static \
        -DCMAKE_FIND_ROOT_PATH="$DEPS" -DCMAKE_PREFIX_PATH="$DEPS" \
        -DPKG_CONFIG_ARGN=--static \
        -DST_BUILD_TESTS=OFF -U 'pkgcfg_lib_*_c++' -U '__pkg_config_checked_*'
    cmake --build "$LIBDIR" -j "$JOBS" --target ShadeTube
}

apk() {
    local bt so stage keystore name
    bt="$(ls -d "$SDK"/build-tools/* | sort -V | tail -1)"
    local jar="$SDK/platforms/android-$TARGET_API/android.jar"
    [ -f "$jar" ] || jar="$(ls "$SDK"/platforms/*/android.jar | sort -V | tail -1)"
    so="$LIBDIR/bin/libshadetube.so"
    [ -f "$so" ] || die "no $so yet: tools/build-android.sh lib $CONFIG"
    stage="$OUT/apk-${CONFIG,,}"
    rm -rf "$stage"
    mkdir -p "$stage/classes" "$stage/res/mipmap-xxxhdpi" "$stage/res/mipmap-xxhdpi" "$stage/root/lib/arm64-v8a"

    # The activity.
    javac --release 17 -encoding UTF-8 -nowarn -classpath "$jar" -d "$stage/classes" \
        $(find "$ROOT/android/app/src/main/java" -name '*.java')
    "$bt/d8" --min-api $API --lib "$jar" --output "$stage/root" $(find "$stage/classes" -name '*.class')

    # Manifest and the launcher icon (the Linux package's renderings).
    cp "$ROOT/packaging/linux/icons/hicolor/256x256/apps/io.github.shadesofdeath.ShadeTube.png" \
        "$stage/res/mipmap-xxxhdpi/ic_launcher.png"
    cp "$ROOT/packaging/linux/icons/hicolor/128x128/apps/io.github.shadesofdeath.ShadeTube.png" \
        "$stage/res/mipmap-xxhdpi/ic_launcher.png"
    cp -r "$ROOT/android/app/src/main/res/." "$stage/res/"   # the app's own resources (xml/: the backup rules)
    "$bt/aapt2" compile --dir "$stage/res" -o "$stage/res.zip"
    local version
    version="$(sed -n 's/^project(ShadeTube VERSION \([0-9.]*\).*/\1/p' "$ROOT/CMakeLists.txt")"
    IFS=. read -r major minor patch <<< "$version"
    "$bt/aapt2" link -o "$stage/base.apk" -I "$jar" --manifest "$ROOT/android/app/src/main/AndroidManifest.xml" \
        --min-sdk-version $API --target-sdk-version $TARGET_API \
        $([ "${CONFIG,,}" = debug ] && echo --debug-mode) \
        --version-name "$version" --version-code $((major * 10000 + minor * 100 + patch)) \
        "$stage/res.zip"

    # The code: classes.dex and the native library (stored: the system maps it from the APK).
    # Without its debug info (Release: without any symbol); the unstripped one in $LIBDIR/bin resolves a crash's
    # addresses (ndk-stack -sym).
    local strip=--strip-debug
    [ "${CONFIG,,}" = debug ] || strip=--strip-all
    "$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip" $strip -o "$stage/root/lib/arm64-v8a/libshadetube.so" "$so"
    (cd "$stage/root" && zip -q "$stage/base.apk" classes.dex && zip -q -0 "$stage/base.apk" lib/arm64-v8a/libshadetube.so)

    # Signing: a release with your own key (Android installs an update only with the key the app was first installed
    # with; keep it safe):
    #   keytool -genkeypair -keystore ~/.android/shadetube-release.jks -alias shadetube -keyalg RSA -keysize 4096 \
    #       -validity 10000 -dname "CN=ShadeTube"
    #   ST_ANDROID_KEYSTORE=~/.android/shadetube-release.jks ST_ANDROID_KEY_ALIAS=shadetube \
    #       ST_ANDROID_KEY_PASS=... tools/build-android.sh all Release
    # Without it (and for Debug): the debug key, made on first use.
    local ks_args
    if [ "${CONFIG,,}" != debug ] && [ -n "${ST_ANDROID_KEYSTORE:-}" ]; then
        [ -f "$ST_ANDROID_KEYSTORE" ] || die "no keystore at $ST_ANDROID_KEYSTORE; make one first (once, and keep it safe):
  keytool -genkeypair -keystore $ST_ANDROID_KEYSTORE -alias ${ST_ANDROID_KEY_ALIAS:-shadetube} -keyalg RSA -keysize 4096 -validity 10000 -dname CN=ShadeTube"
        [ -n "${ST_ANDROID_KEY_PASS:-}" ] || die "ST_ANDROID_KEY_PASS is not set"
        ks_args=(--ks "$ST_ANDROID_KEYSTORE" --ks-key-alias "${ST_ANDROID_KEY_ALIAS:-shadetube}"
                 --ks-pass env:ST_ANDROID_KEY_PASS --key-pass env:ST_ANDROID_KEY_PASS)
    else
        keystore="$HOME/.android/debug.keystore"
        if [ ! -f "$keystore" ]; then
            mkdir -p "$HOME/.android"
            keytool -genkeypair -keystore "$keystore" -storepass android -keypass android -alias androiddebugkey \
                -keyalg RSA -keysize 2048 -validity 10000 -dname "CN=Android Debug,O=Android,C=US"
        fi
        [ "${CONFIG,,}" = debug ] || echo "build-android: no ST_ANDROID_KEYSTORE: signed with the debug key (not for sharing)" >&2
        ks_args=(--ks "$keystore" --ks-pass pass:android --key-pass pass:android)
    fi
    name="$OUT/ShadeTube-${CONFIG,,}.apk"
    "$bt/zipalign" -f -P 16 4 "$stage/base.apk" "$stage/aligned.apk"
    "$bt/apksigner" sign "${ks_args[@]}" --out "$name" "$stage/aligned.apk"
    echo "build-android: $name"
}

case "$STEP" in
deps) deps ;;
lib) lib ;;
apk) apk ;;
all) deps && lib && apk ;;
*) die "unknown step $STEP (deps, lib, apk, all)" ;;
esac
