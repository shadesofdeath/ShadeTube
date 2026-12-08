#!/usr/bin/env bash
# Builds ShadeTube's Linux release packages into dist/ (docs/DEVELOPMENT.md 3.87 and 6):
#   shadetube_<ver>-1.<distro><release>_amd64.deb   CPack (version 1~<distro><release>), dependencies from dpkg-shlibdeps (fits that distro release)
#   shadetube-<ver>-1.x86_64.rpm                     only with --rpm: CPack on this (Debian-family) build, so its requires
#                                                    carry Debian sonames: no Fedora installs it; not a release file
#   ShadeTube-<ver>-x86_64.AppImage                  linuxdeploy; its own minimal FFmpeg, GTK / WebKitGTK from the system
#   ShadeTube-<ver>-x86_64.flatpak                   flatpak-builder (GNOME runtime), single-file bundle
# and a .sha256 next to each, plus a "sha256: <hex>  <file>" line per file on stdout (for the release notes).
#
# Usage: tools/package-linux.sh [--deb] [--rpm] [--appimage] [--flatpak] [--all] [options]
#   (no package option = --deb --appimage; --all = --deb --appimage --flatpak, the release files)
#   --build-dir DIR   Release build folder (default build/linux-release; the AppImage uses DIR-appimage)
#   --out DIR         output folder (default dist)
#   --skip-build      reuse the build folders as they are
#   --tools DIR       download / build cache: linuxdeploy, FFmpeg (default ~/.cache/shadetube-packaging)
#   --jobs N          parallel build jobs (default 8)
#   ST_DEB_RELEASE    environment: the .deb's revision (default 1~<os-release ID><VERSION_ID>, e.g. 1~ubuntu24.04;
#                     a derivative builds for its Ubuntu base with ST_DEB_RELEASE=1~ubuntu26.04)
#
# Needs: cmake, ninja, the build dependencies (docs/DEVELOPMENT.md 1), dpkg-dev (.deb), rpm (.rpm), nasm + patchelf + curl + gpg
# (the AppImage), flatpak-builder + elfutils + librsvg2-common + org.gnome.Sdk//51 (.flatpak). Run on the oldest distro
# release the packages should support: the CI builds the .deb on Ubuntu 24.04 and 26.04, the AppImage on 24.04.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="$ROOT/build/linux-release"
OUT="$ROOT/dist"
TOOLS="${XDG_CACHE_HOME:-$HOME/.cache}/shadetube-packaging"
JOBS=8
SKIP_BUILD=0
WANT=()
while [ $# -gt 0 ]; do
    case "$1" in
        --deb|--rpm|--appimage|--flatpak) WANT+=("${1#--}") ;;
        --all) WANT=(deb appimage flatpak) ;;
        --build-dir) BUILD="$(realpath -m "$2")"; shift ;;
        --out) OUT="$(realpath -m "$2")"; shift ;;
        --tools) TOOLS="$(realpath -m "$2")"; shift ;;
        --jobs) JOBS="$2"; shift ;;
        --skip-build) SKIP_BUILD=1 ;;
        -h|--help) sed -n '2,22p' "$0"; exit 0 ;;
        *) echo "unknown option: $1" >&2; exit 2 ;;
    esac
    shift
done
[ ${#WANT[@]} -gt 0 ] || WANT=(deb appimage)
want() { [[ " ${WANT[*]} " == *" $1 "* ]]; }

VERSION="$(sed -nE 's/^project\(ShadeTube VERSION ([0-9.]+).*/\1/p' "$ROOT/CMakeLists.txt")"
[ -n "$VERSION" ] || { echo "no version in CMakeLists.txt" >&2; exit 1; }
DISTRO="$(. /etc/os-release && echo "${ID:-linux}${VERSION_ID:-}")"   # ubuntu24.04 (a subshell: it sets VERSION too)
APP_ID=io.github.shadesofdeath.ShadeTube
mkdir -p "$OUT" "$TOOLS"
log() { printf '\n== %s\n' "$*"; }
PRODUCED=()

# ---- downloads, pinned by SHA-256 (GitHub's published asset digests; FFmpeg: also its release signature) ----------
fetch() {   # fetch <url> <sha256> <dest>
    local url="$1" sum="$2" dest="$3"
    if [ ! -f "$dest" ] || ! echo "$sum  $dest" | sha256sum -c --status; then
        curl -fL --retry 3 -o "$dest.part" "$url"
        echo "$sum  $dest.part" | sha256sum -c --status || { echo "SHA-256 mismatch: $url" >&2; rm -f "$dest.part"; exit 1; }
        mv "$dest.part" "$dest"
    fi
}
LINUXDEPLOY_URL=https://github.com/linuxdeploy/linuxdeploy/releases/download/1-alpha-20251107-1/linuxdeploy-x86_64.AppImage
LINUXDEPLOY_SHA=c20cd71e3a4e3b80c3483cef793cda3f4e990aca14014d23c544ca3ce1270b4d
APPIMAGETOOL_URL=https://github.com/AppImage/appimagetool/releases/download/1.9.1/appimagetool-x86_64.AppImage
APPIMAGETOOL_SHA=ed4ce84f0d9caff66f50bcca6ff6f35aae54ce8135408b3fa33abfc3cb384eb0
AIRUNTIME_TAG=20251108
AIRUNTIME_URL=https://github.com/AppImage/type2-runtime/releases/download/$AIRUNTIME_TAG/runtime-x86_64
AIRUNTIME_SHA=2fca8b443c92510f1483a883f60061ad09b46b978b2631c807cd873a47ec260d
FFMPEG_VER=7.1.6
FFMPEG_SHA=d1406dea139dba8b99409d78222272fe25fe30cc5dad7e11c70874f45e4ed17f
FFMPEG_KEY=FCF986EA15E6E293A5644F10B4322F04D67658D8   # FFmpeg release signing key <ffmpeg-devel@ffmpeg.org>
FFMPEG_CONF=2   # bump when build_ffmpeg's configuration changes (the cached build is keyed by it)
LAME_VER=3.100
LAME_SHA=ddfe36cab873794038ae2c1210557ad34857a4b6bdc515785d1da9e175b1da1e
LIBJPEG_VER=3.2.1   # libjpeg-turbo, linked into the AppImage's binary (build_libjpeg)
LIBJPEG_SHA=c27ad72a68da151177929aa969ae773a2da5ac2af9ce946079314fdac8cece7f

configure() {   # configure <build dir> [extra cmake args...]
    local dir="$1"; shift
    cmake -S "$ROOT" -B "$dir" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr \
        -DST_BUILD_TESTS=OFF "$@"
}

# ---- .deb / .rpm ---------------------------------------------------------------------------------------------------
if want deb || want rpm; then
    if [ "$SKIP_BUILD" = 0 ]; then
        log "Release build ($BUILD)"
        configure "$BUILD" -DST_DEB_RELEASE="${ST_DEB_RELEASE:-1~$DISTRO}"
        cmake --build "$BUILD" -j "$JOBS"
    fi
    if want deb; then
        log ".deb"
        (cd "$BUILD" && cpack -G DEB -B "$BUILD/_packages")
        f="$(ls -t "$BUILD"/_packages/shadetube_*.deb | head -1)"
        # The file is named as GitHub stores a release asset ('~' becomes '.'), so the name in the notes, the
        # .sha256 and the download agree; the package's own version keeps its '~' (1~ubuntu24.04 sorts before 1).
        n="$(basename "$f" | tr '~' '.')"
        cp "$f" "$OUT/$n"; PRODUCED+=("$OUT/$n")
        dpkg-deb -f "$f" Package Version Depends Recommends
    fi
    if want rpm; then
        if command -v rpmbuild >/dev/null; then
            log ".rpm"
            (cd "$BUILD" && cpack -G RPM -B "$BUILD/_packages")
            f="$(ls -t "$BUILD"/_packages/shadetube-*.rpm | head -1)"
            cp "$f" "$OUT/"; PRODUCED+=("$OUT/$(basename "$f")")
            rpm -qp --requires "$f" 2>/dev/null | grep -v '^rpmlib' | head -40 || true
        else
            echo "skipping .rpm: no rpmbuild (apt install rpm)"
        fi
    fi
fi

# ---- AppImage ------------------------------------------------------------------------------------------------------
# What is inside: the app (assets are embedded) and a small FFmpeg of its own (decoders and demuxers for the audio and
# video formats the app plays, the MP3 muxer + LAME encoder for MP3 downloads - LAME linked in statically, LGPL like
# FFmpeg - sonames renamed by --build-suffix so they never clash with the system's FFmpeg), the build machine's ICU
# (versioned sonames) and libjpeg-turbo linked into the binary with its symbols kept private (build_libjpeg: a
# bundled libjpeg.so.8 would also be the one the system's GTK and libtiff get, and libtiff on Arch needs libjpeg-turbo
# 3's 12-bit functions, issue #7). What comes from the system: glibc, GTK 4 (4.14+) with GLib, cairo, Pango, librsvg, libcurl,
# OpenSSL, libsecret, libpulse and, for the YouTube Music sign-in, WebKitGTK 6.0 - what every current GNOME / KDE desktop has.
# Bundling GTK (linuxdeploy-plugin-gtk) is deliberately not done: a bundled GTK older than the system's breaks the
# system's WebKitGTK (the login window), input methods and themes, and WebKitGTK itself cannot be relocated into an
# AppImage (its helper processes are found through a compiled-in path).
build_ffmpeg() {
    FFPREFIX="$TOOLS/ffmpeg-$FFMPEG_VER-st-$FFMPEG_CONF"
    [ -f "$FFPREFIX/.done" ] && return 0
    log "FFmpeg $FFMPEG_VER + LAME $LAME_VER (LGPL) -> $FFPREFIX"
    # LAME, static and position-independent, linked into libavcodec-st (MP3 downloads use libmp3lame).
    local lametar="$TOOLS/lame-$LAME_VER.tar.gz" lame="$TOOLS/lame-$LAME_VER-pic"
    fetch "https://downloads.sourceforge.net/project/lame/lame/$LAME_VER/lame-$LAME_VER.tar.gz" "$LAME_SHA" "$lametar"
    rm -rf "$lame" "$lame-src"; mkdir -p "$lame-src"
    tar -xzf "$lametar" -C "$lame-src" --strip-components=1
    (cd "$lame-src" && ./configure --prefix="$lame" --enable-static --disable-shared --with-pic --disable-frontend \
        --disable-decoder --disable-gtktest >/dev/null)
    make -C "$lame-src" -j "$JOBS" >/dev/null
    make -C "$lame-src" install >/dev/null
    local tar="$TOOLS/ffmpeg-$FFMPEG_VER.tar.xz"
    fetch "https://ffmpeg.org/releases/ffmpeg-$FFMPEG_VER.tar.xz" "$FFMPEG_SHA" "$tar"
    if command -v gpg >/dev/null; then
        curl -fsSL -o "$tar.asc" "https://ffmpeg.org/releases/ffmpeg-$FFMPEG_VER.tar.xz.asc" || true
        local gh="$TOOLS/gnupg"; mkdir -p "$gh"; chmod 700 "$gh"
        GNUPGHOME="$gh" gpg --batch -q --keyserver hkps://keyserver.ubuntu.com --recv-keys "$FFMPEG_KEY" 2>/dev/null || true
        GNUPGHOME="$gh" gpg --batch -q --verify "$tar.asc" "$tar" 2>&1 | grep -q 'Good signature' \
            && echo "FFmpeg signature: good ($FFMPEG_KEY)" || echo "FFmpeg signature not checked (SHA-256 pinned)"
    fi
    local src="$TOOLS/ffmpeg-$FFMPEG_VER-src"
    rm -rf "$src" "$FFPREFIX"; mkdir -p "$src"
    tar -xJf "$tar" -C "$src" --strip-components=1
    (cd "$src" && ./configure --prefix="$FFPREFIX" --build-suffix=-st \
        --enable-shared --disable-static --enable-pic --disable-programs --disable-doc --disable-debug \
        --disable-autodetect --enable-zlib --disable-avdevice --disable-avfilter --disable-network \
        --disable-everything \
        --enable-protocol=file,pipe,data \
        --enable-demuxer=mov,matroska,webm_dash_manifest,mp3,aac,flac,ogg,wav,w64,aiff,caf,asf,wv,ape,mpegts,hls,mpc,mpc8,tta,dsf,amr \
        --enable-decoder=aac,aac_latm,aac_fixed,mp1,mp1float,mp2,mp2float,mp3,mp3float,mp3adu,mp3on4,flac,alac,opus,vorbis,wmav1,wmav2,wmapro,wmalossless,ape,wavpack,tta,mpc7,mpc8,dsd_lsbf,dsd_msbf,dsd_lsbf_planar,dsd_msbf_planar,amrnb,amrwb,ac3,eac3,'pcm_*',h264,hevc,vp8,vp9,mjpeg,png \
        --enable-parser=aac,aac_latm,mpegaudio,flac,opus,vorbis,ac3,h264,hevc,vp8,vp9,mjpeg,png \
        --enable-bsf=aac_adtstoasc,h264_mp4toannexb,vp9_superframe_split \
        --enable-muxer=mp3 --enable-libmp3lame --enable-encoder=libmp3lame \
        --extra-cflags="-I$lame/include" --extra-ldflags="-L$lame/lib" \
        --enable-swresample --enable-swscale)
    make -C "$src" -j "$JOBS"
    make -C "$src" install
    # .pc files are named after the libraries (libavcodec-st.pc): add the plain names the app's CMake looks for.
    for pc in "$FFPREFIX"/lib/pkgconfig/*-st.pc; do ln -sf "$(basename "$pc")" "${pc%-st.pc}.pc"; done
    cp "$src/COPYING.LGPLv2.1" "$FFPREFIX/COPYING.LGPLv2.1"
    cp "$lame-src/COPYING" "$FFPREFIX/LAME-COPYING"
    touch "$FFPREFIX/.done"
}

# libjpeg-turbo for the AppImage: static and position-independent, linked into the binary (ST_LIBJPEG_STATIC,
# src/gfx/CMakeLists.txt) with --exclude-libs keeping its symbols out of the binary's dynamic symbol table. The
# system's GTK and libtiff then always get the system's own libjpeg, whatever its version (libjpeg.so.8 or .62).
build_libjpeg() {
    JPEGPREFIX="$TOOLS/libjpeg-turbo-$LIBJPEG_VER-static"
    [ -f "$JPEGPREFIX/.done" ] && return 0
    log "libjpeg-turbo $LIBJPEG_VER (static) -> $JPEGPREFIX"
    local tar="$TOOLS/libjpeg-turbo-$LIBJPEG_VER.tar.gz" src="$TOOLS/libjpeg-turbo-$LIBJPEG_VER-src"
    fetch "https://github.com/libjpeg-turbo/libjpeg-turbo/releases/download/$LIBJPEG_VER/libjpeg-turbo-$LIBJPEG_VER.tar.gz" \
        "$LIBJPEG_SHA" "$tar"
    rm -rf "$src" "$JPEGPREFIX"; mkdir -p "$src"
    tar -xzf "$tar" -C "$src" --strip-components=1
    cmake -S "$src" -B "$src/build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$JPEGPREFIX" \
        -DCMAKE_INSTALL_LIBDIR=lib -DENABLE_SHARED=OFF -DENABLE_STATIC=ON -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
        -DWITH_TURBOJPEG=OFF >/dev/null
    cmake --build "$src/build" -j "$JOBS" >/dev/null
    cmake --install "$src/build" >/dev/null
    cp "$src/LICENSE.md" "$JPEGPREFIX/LICENSE.md"
    cp "$src/README.ijg" "$JPEGPREFIX/README.ijg"
    touch "$JPEGPREFIX/.done"
}

if want appimage; then
    ABUILD="$BUILD-appimage"
    build_ffmpeg
    build_libjpeg
    if [ "$SKIP_BUILD" = 0 ] || [ ! -f "$ABUILD/build.ninja" ]; then
        log "Release build for the AppImage ($ABUILD, FFmpeg from $FFPREFIX, libjpeg-turbo from $JPEGPREFIX)"
        PKG_CONFIG_PATH="$FFPREFIX/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}" configure "$ABUILD" \
            -DST_LIBJPEG_STATIC="$JPEGPREFIX"
    fi
    PKG_CONFIG_PATH="$FFPREFIX/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}" cmake --build "$ABUILD" -j "$JOBS"
    # libjpeg linked in and private (build_libjpeg): no libjpeg.so needed, no jpeg_* exported.
    if readelf -d "$ABUILD/bin/shadetube" 2>/dev/null | grep -q 'NEEDED.*libjpeg' ||
       nm -D --defined-only "$ABUILD/bin/shadetube" | grep -q ' jpeg_'; then
        echo "the AppImage binary still uses or exports libjpeg" >&2; exit 1
    fi
    log "AppImage"
    APPDIR="$ABUILD/AppDir"
    rm -rf "$APPDIR"
    DESTDIR="$APPDIR" cmake --install "$ABUILD" --prefix /usr --strip
    # The bundled FFmpeg, under its sonames, found through the binary's RUNPATH. Nothing else is bundled: linuxdeploy
    # runs with every other library excluded (it would otherwise copy the whole closure of GTK and curl from the build
    # machine: libffi, pcre2, gnutls... that must come from the system together with the GTK that uses them).
    mkdir -p "$APPDIR/usr/lib"
    for f in "$FFPREFIX"/lib/*-st.so.*.*.*; do
        so="$(readelf -d "$f" | sed -n 's/.*Library soname: \[\(.*\)\]/\1/p')"
        install -m755 "$f" "$APPDIR/usr/lib/$so"
        strip --strip-unneeded "$APPDIR/usr/lib/$so"
        patchelf --set-rpath '$ORIGIN' "$APPDIR/usr/lib/$so"   # libavformat-st -> libavutil-st next to it
    done
    # ICU comes from the build machine too (the library sort's collation): its soname differs between distributions
    # (libicuuc.so.74 on Ubuntu 24.04, 76+ later) and so do its symbols (u_strlen_74), so it lives next to the system's
    # own that other libraries load. A library under the same soname as the system's would not: the process loads one
    # libjpeg.so.8, and the system's GTK and libtiff would get the bundled one (issue #7; libjpeg is linked in instead).
    patchelf --set-rpath '$ORIGIN/../lib' "$APPDIR/usr/bin/shadetube"
    mapfile -t extra < <(ldd "$APPDIR/usr/bin/shadetube" | awk '$1 ~ /^libicu/ && $3 ~ /^\// { print $1 " " $3 }')
    for entry in "${extra[@]}"; do
        so="${entry%% *}"; path="$(readlink -f "${entry#* }")"
        install -m755 "$path" "$APPDIR/usr/lib/$so"
        strip --strip-unneeded "$APPDIR/usr/lib/$so"
        patchelf --set-rpath '$ORIGIN' "$APPDIR/usr/lib/$so"   # libicui18n -> libicuuc -> libicudata next to it
        # its license from the package it came from (ICU: Unicode-3.0)
        pkg="$(dpkg-query -S "$path" 2>/dev/null | head -1 | cut -d: -f1 || true)"
        if [ -n "$pkg" ] && [ -f "/usr/share/doc/$pkg/copyright" ]; then
            install -Dm644 "/usr/share/doc/$pkg/copyright" "$APPDIR/usr/share/doc/shadetube/$pkg-copyright"
        fi
    done
    install -Dm644 "$FFPREFIX/COPYING.LGPLv2.1" "$APPDIR/usr/share/doc/shadetube/FFmpeg-COPYING.LGPLv2.1"
    install -Dm644 "$FFPREFIX/LAME-COPYING" "$APPDIR/usr/share/doc/shadetube/LAME-COPYING"
    install -Dm644 "$JPEGPREFIX/LICENSE.md" "$APPDIR/usr/share/doc/shadetube/libjpeg-turbo-LICENSE.md"   # IJG + BSD
    install -Dm644 "$JPEGPREFIX/README.ijg" "$APPDIR/usr/share/doc/shadetube/libjpeg-turbo-README.ijg"
    printf '%s\n' "FFmpeg $FFMPEG_VER: https://ffmpeg.org/releases/ffmpeg-$FFMPEG_VER.tar.xz (sha256 $FFMPEG_SHA)" \
        "LAME $LAME_VER, linked into libavcodec-st: https://downloads.sourceforge.net/project/lame/lame/$LAME_VER/lame-$LAME_VER.tar.gz (sha256 $LAME_SHA)" \
        "Both unmodified, LGPL; built by tools/package-linux.sh (build_ffmpeg) of this ShadeTube version." \
        > "$APPDIR/usr/share/doc/shadetube/FFmpeg-SOURCE.txt"
    LD="$TOOLS/linuxdeploy-x86_64.AppImage"
    AIT="$TOOLS/appimagetool-x86_64.AppImage"
    RUNTIME="$TOOLS/runtime-x86_64-$AIRUNTIME_TAG"
    fetch "$LINUXDEPLOY_URL" "$LINUXDEPLOY_SHA" "$LD"
    fetch "$APPIMAGETOOL_URL" "$APPIMAGETOOL_SHA" "$AIT"
    fetch "$AIRUNTIME_URL" "$AIRUNTIME_SHA" "$RUNTIME"
    chmod +x "$LD" "$AIT"
    # linuxdeploy: AppRun, the desktop file and icon at the top of the AppDir, RUNPATHs checked.
    (cd "$ABUILD" && APPIMAGE_EXTRACT_AND_RUN=1 ARCH=x86_64 \
        "$LD" --appdir "$APPDIR" \
            --executable "$APPDIR/usr/bin/shadetube" \
            --desktop-file "$APPDIR/usr/share/applications/$APP_ID.desktop" \
            --icon-file "$APPDIR/usr/share/icons/hicolor/256x256/apps/$APP_ID.png" \
            --exclude-library '*')
    # AppRun: linuxdeploy's is a symlink to the binary, so the process would be called "AppRun" (ps, pkill, system
    # monitors). A script that execs the binary keeps its name: shadetube.
    rm -f "$APPDIR/AppRun"
    printf '%s\n' '#!/bin/sh' '# ShadeTube AppImage: start the app under its own process name' \
        'HERE="${APPDIR:-$(dirname "$(readlink -f "$0")")}"' 'exec "$HERE/usr/bin/shadetube" "$@"' > "$APPDIR/AppRun"
    chmod 755 "$APPDIR/AppRun"
    # appimagetool with the pinned runtime (its default downloads the "continuous" one at build time).
    rm -f "$ABUILD"/ShadeTube-*.AppImage
    (cd "$ABUILD" && APPIMAGE_EXTRACT_AND_RUN=1 ARCH=x86_64 \
        "$AIT" --no-appstream --runtime-file "$RUNTIME" "$APPDIR" "ShadeTube-$VERSION-x86_64.AppImage")
    # What the AppImage needs from the system (for the docs / a quick check on a target machine).
    echo "system libraries the app needs:"
    readelf -d "$APPDIR/usr/bin/shadetube" | sed -n 's/.*Shared library: \[\(.*\)\]/\1/p' |
        grep -v -x -F -f <(ls "$APPDIR/usr/lib") | sed 's/^/  /'
    f="$ABUILD/ShadeTube-$VERSION-x86_64.AppImage"
    [ -f "$f" ] || { echo "linuxdeploy made no $f" >&2; exit 1; }
    cp "$f" "$OUT/"; PRODUCED+=("$OUT/$(basename "$f")")
    echo "bundled libraries:"; ls "$APPDIR/usr/lib" | sed 's/^/  /'
fi

# ---- Flatpak -------------------------------------------------------------------------------------------------------
if want flatpak; then
    log "Flatpak"
    # flatpak-builder runs the host's appstreamcli compose, which loads the SVG icon through gdk-pixbuf: without the SVG
    # loader (librsvg2-common, only a Recommends, so --no-install-recommends leaves it out) compose stops with a bare
    # "file-read-error" (the CI's Flatpak job failed that way from 0.14.0 to 0.16.0).
    if [ -n "${GDK_PIXBUF_MODULE_FILE:-}" ]; then pixbuf_caches=("$GDK_PIXBUF_MODULE_FILE")
    else pixbuf_caches=(/usr/lib*/gdk-pixbuf-2.0/2.10.0/loaders.cache /usr/lib/*/gdk-pixbuf-2.0/2.10.0/loaders.cache); fi
    if ! grep -qs svg "${pixbuf_caches[@]}"; then
        echo "gdk-pixbuf has no SVG loader: install librsvg2-common (appstreamcli compose reads the SVG icon)" >&2
        exit 1
    fi
    FB="$BUILD-flatpak"
    mkdir -p "$FB"
    flatpak-builder --user --force-clean --disable-rofiles-fuse --ccache --jobs="$JOBS" --repo="$FB/repo" \
        --state-dir="$FB/state" "$FB/build" "$ROOT/packaging/linux/$APP_ID.yml"
    f="$OUT/ShadeTube-$VERSION-x86_64.flatpak"
    flatpak build-bundle "$FB/repo" "$f" "$APP_ID" \
        --runtime-repo=https://dl.flathub.org/repo/flathub.flatpakrepo
    PRODUCED+=("$f")
fi

# ---- checksums -----------------------------------------------------------------------------------------------------
log "done"
for f in "${PRODUCED[@]}"; do
    (cd "$(dirname "$f")" && sha256sum "$(basename "$f")" > "$(basename "$f").sha256")
    printf 'sha256: %s  %s\n' "$(cut -d' ' -f1 < "$f.sha256")" "$(basename "$f")"
done
