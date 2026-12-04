#!/bin/sh
# Turns a macOS build into a self-contained ShadeTube.app that runs without Homebrew:
#   packaging/macos/bundle-app.sh build/mac-release   ->   build/mac-release/ShadeTube.app
# - every non-system library the app needs (transitively, the gdk-pixbuf loaders' too) is copied into
#   Contents/Frameworks, and every reference is rewritten to @rpath/<name> (the app: @executable_path/../Frameworks);
# - GTK's runtime data goes into Contents/Resources: the gdk-pixbuf loaders (Contents/PlugIns/gdk-pixbuf) and their
#   loaders.cache (paths relative to Contents; the app makes them absolute at startup, main_linux.cpp), the compiled
#   GSettings schemas, the hicolor icon theme index, GTK's data and fontconfig's configuration;
# - an ad-hoc signature, inside out, after all rewrites (install_name_tool invalidates the old ones).
# check-bundle.sh verifies the result. Needs the Homebrew packages the build used (docs/DEVELOPMENT.md §1).
set -eu
BUILD=${1:-build/mac-release}
HERE=$(cd "$(dirname "$0")" && pwd)
BREW=$(brew --prefix)

APP=$("$HERE/make-app.sh" "$BUILD" | tail -n 1)   # the plain .app: binary, Info.plist, icon
[ -d "$APP/Contents/MacOS" ] || { echo "bundle-app.sh: make-app.sh made no app from $BUILD" >&2; exit 1; }
C="$APP/Contents"
FW="$C/Frameworks"
PLUG="$C/PlugIns/gdk-pixbuf"
RES="$C/Resources"
mkdir -p "$FW" "$PLUG"
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
EXE_DIR=$(dirname "$(realpath "$BUILD/bin/shadetube")")

# The LC_RPATH entries of a Mach-O file, @loader_path / @executable_path resolved against its original location.
rpaths() {
    otool -l "$1" | awk '$1 == "cmd" && $2 == "LC_RPATH" { getline; getline; print $2 }' |
        sed -e "s|^@loader_path|$(dirname "$1")|" -e "s|^@executable_path|$EXE_DIR|"
}

# The file a load command of $1 (an original, not a bundle copy) refers to, as a real path.
resolve() {
    case $2 in
    @rpath/*)
        for r in $(rpaths "$1") $(rpaths "$EXE_DIR/shadetube") "$BREW/lib"; do
            [ -e "$r/${2#@rpath/}" ] && { realpath "$r/${2#@rpath/}"; return; }
        done ;;
    @loader_path/*) realpath "$(dirname "$1")/${2#@loader_path/}"; return ;;
    @executable_path/*) realpath "$EXE_DIR/${2#@executable_path/}"; return ;;
    /*) realpath "$2"; return ;;
    esac
    echo "bundle-app: cannot resolve $2 (needed by $1)" >&2
    exit 1
}

# Runs a command, showing its output only when it fails (install_name_tool / codesign warn about every signature).
quiet() {
    out=$("$@" 2>&1) || { printf '%s\n' "$out" >&2; exit 1; }
}

# Queue of Mach-O files to fix: "<bundle copy> <original> <kind>" (kind: exe, lib, plugin).
QUEUE="$WORK/queue"
printf '%s\t%s\t%s\n' "$C/MacOS/shadetube" "$(realpath "$BUILD/bin/shadetube")" exe > "$QUEUE"

# The gdk-pixbuf loaders (the PNG / JPEG ones are built into gdk-pixbuf) and their cache, written by Homebrew's
# gdk-pixbuf-query-loaders from the originals and then pointed at PlugIns/gdk-pixbuf relative to Contents.
LOADERS="$BREW/lib/gdk-pixbuf-2.0/2.10.0/loaders"
for l in "$LOADERS"/*.so; do
    cp "$(realpath "$l")" "$PLUG/$(basename "$l")"
    chmod u+w "$PLUG/$(basename "$l")"
    printf '%s\t%s\t%s\n' "$PLUG/$(basename "$l")" "$(realpath "$l")" plugin >> "$QUEUE"
done
mkdir -p "$RES/lib/gdk-pixbuf-2.0/2.10.0"
"$BREW/bin/gdk-pixbuf-query-loaders" "$LOADERS"/*.so | grep -v '^# LoaderDir' |
    sed "s|^\"$LOADERS/|\"PlugIns/gdk-pixbuf/|" > "$RES/lib/gdk-pixbuf-2.0/2.10.0/loaders.cache"

n=1
while [ "$n" -le "$(wc -l < "$QUEUE")" ]; do
    line=$(sed -n "${n}p" "$QUEUE")
    n=$((n + 1))
    copy=$(printf '%s' "$line" | cut -f1)
    orig=$(printf '%s' "$line" | cut -f2)
    kind=$(printf '%s' "$line" | cut -f3)
    id=$(otool -D "$orig" | tail -n +2)
    args=""
    for dep in $(otool -L "$orig" | tail -n +2 | awk '{ print $1 }'); do
        case $dep in /usr/lib/* | /System/*) continue ;; esac
        [ "$dep" = "$id" ] && continue
        real=$(resolve "$orig" "$dep")
        realid=$(otool -D "$real" | tail -n +2)
        name=$(basename "${realid:-$real}")
        if [ ! -e "$FW/$name" ]; then
            cp "$real" "$FW/$name"
            chmod u+w "$FW/$name"
            printf '%s' "$real" > "$WORK/src.$name"
            printf '%s\t%s\t%s\n' "$FW/$name" "$real" lib >> "$QUEUE"
        elif [ "$(cat "$WORK/src.$name")" != "$real" ]; then
            echo "bundle-app: two different libraries named $name ($real, $(cat "$WORK/src.$name"))" >&2
            exit 1
        fi
        args="$args -change $dep @rpath/$name"
    done
    [ -n "$id" ] && args="$args -id @rpath/$(basename "$copy")"
    for r in $(otool -l "$copy" | awk '$1 == "cmd" && $2 == "LC_RPATH" { getline; getline; print $2 }' | sort -u); do
        args="$args -delete_rpath $r"
    done
    case $kind in
    exe) args="$args -add_rpath @executable_path/../Frameworks" ;;
    lib) args="$args -add_rpath @loader_path" ;;
    plugin) args="$args -add_rpath @loader_path/../../Frameworks" ;;
    esac
    # shellcheck disable=SC2086   # word splitting wanted: Homebrew's paths have no spaces
    quiet install_name_tool $args "$copy"
done

# GSettings: GTK's own schemas, compiled for the bundle (GSETTINGS_SCHEMA_DIR).
SCHEMAS="$RES/share/glib-2.0/schemas"
mkdir -p "$SCHEMAS"
for s in "$BREW"/opt/gtk4/share/glib-2.0/schemas/org.gtk.gtk4.*.gschema.xml; do cp "$s" "$SCHEMAS/"; done
"$BREW/bin/glib-compile-schemas" "$SCHEMAS"
rm -f "$SCHEMAS"/*.xml

# GTK's data (emoji data and the like), the hicolor icon theme's index (GTK's own icons are built in) and
# fontconfig's configuration with its cache in the user's folder only (FONTCONFIG_PATH).
mkdir -p "$RES/share/icons/hicolor" "$RES/etc/fonts/conf.d"
cp -R "$BREW/opt/gtk4/share/gtk-4.0" "$RES/share/"
rm -rf "$RES/share/gtk-4.0/valgrind" "$RES/share/gtk-4.0/gtk4builder.rng"
cp "$BREW/share/icons/hicolor/index.theme" "$RES/share/icons/hicolor/"
grep -v "<cachedir>$BREW" "$BREW/etc/fonts/fonts.conf" > "$RES/etc/fonts/fonts.conf"
for f in "$BREW"/etc/fonts/conf.d/*.conf; do cp -L "$f" "$RES/etc/fonts/conf.d/"; done
# GIO's module folder (GIO_MODULE_DIR), empty: GIO loads no modules, never Homebrew's.
mkdir -p "$RES/lib/gio/modules"

# Ad-hoc signature: every library and loader first, then the bundle (which seals Resources and the executable).
find "$FW" "$C/PlugIns" -type f | while read -r f; do quiet codesign --force --sign - "$f"; done
quiet codesign --force --sign - "$APP"
echo "$APP"
