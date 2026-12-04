#!/bin/sh
# Checks that a ShadeTube.app from bundle-app.sh is self-contained (also for CI):
#   packaging/macos/check-bundle.sh build/mac-release/ShadeTube.app            # the files
#   packaging/macos/check-bundle.sh --launch build/mac-release/ShadeTube.app   # ... and a start
# The files: no Mach-O file in the bundle names /opt/homebrew or /usr/local in a load command (libraries, install
# names, rpaths), every @rpath library exists in Contents/Frameworks, no other non-system path is linked, the data
# files don't point at Homebrew, and the signature verifies.
# --launch: starts the app with a throwaway profile, the null audio backend and --screenshot, with Homebrew's folders
# made unreadable (sandbox-exec); it must save the screenshot and exit by itself, every library it loaded
# (DYLD_PRINT_LIBRARIES) must come from the bundle or the system, and no font configuration or schema may be missing.
set -eu
LAUNCH=0
[ "${1:-}" = "--launch" ] && { LAUNCH=1; shift; }
[ $# -eq 1 ] && [ -d "$1/Contents/MacOS" ] || { echo "usage: $0 [--launch] path/to/ShadeTube.app" >&2; exit 2; }
APP=$(cd "$1" && pwd -P)
FW="$APP/Contents/Frameworks"
fail=0
bad() { echo "FAIL: $*" >&2; fail=1; }

machos=0
for f in $(find "$APP" -type f | tr ' ' '\001'); do   # (paths with spaces survive the loop as \001)
    f=$(printf '%s' "$f" | tr '\001' ' ')
    file -b "$f" | grep -q '^Mach-O' || continue
    machos=$((machos + 1))
    rel=${f#"$APP"/}
    for hit in $(otool -l "$f" | grep -E '(/opt/homebrew|/usr/local)' | awk '{ print $2 }'); do
        bad "$rel: names $hit"
    done
    id=$(otool -D "$f" | tail -n +2)   # a library's own install name comes first in otool -L
    for dep in $(otool -L "$f" | tail -n +2 | awk '{ print $1 }'); do
        [ "$dep" = "$id" ] && continue
        case $dep in
        /usr/lib/* | /System/*) ;;
        @rpath/*) [ -e "$FW/${dep#@rpath/}" ] || bad "$rel: $dep is not in Contents/Frameworks" ;;
        *) bad "$rel: links $dep" ;;
        esac
    done
    for r in $(otool -l "$f" | awk '$1 == "cmd" && $2 == "LC_RPATH" { getline; getline; print $2 }'); do
        case $r in @*) ;; *) bad "$rel: rpath $r" ;; esac
    done
done
[ "$machos" -gt 1 ] || bad "no bundled libraries (run bundle-app.sh, not only make-app.sh)"
for hit in $(grep -rIlE '/opt/homebrew|/usr/local' "$APP/Contents/Resources" || true); do
    bad "$hit names Homebrew"
done
codesign --verify --deep --strict "$APP" || bad "the signature does not verify"
echo "$machos Mach-O files checked"

if [ "$LAUNCH" = 1 ]; then
    TMP=$(mktemp -d)
    PNG="$TMP/screenshot.png"
    # Where sandbox-exec exists, reading /opt/homebrew and /usr/local is denied, as on a Mac without Homebrew (env
    # passes DYLD_PRINT_LIBRARIES on: the system drops DYLD_ variables when it starts sandbox-exec itself).
    NO_BREW='(version 1)(allow default)(deny file-read* (subpath "/opt/homebrew") (subpath "/usr/local"))'
    set -- /usr/bin/env
    command -v sandbox-exec > /dev/null && set -- sandbox-exec -p "$NO_BREW" "$@"
    "$@" SHADETUBE_DATA_DIR="$TMP/profile" SHADETUBE_AUDIO_BACKEND=null DYLD_PRINT_LIBRARIES=1 \
        "$APP/Contents/MacOS/shadetube" --screenshot 4000 "$PNG" > "$TMP/stdout.log" 2> "$TMP/stderr.log" &
    pid=$!
    waited=0
    while kill -0 "$pid" 2>/dev/null; do
        [ "$waited" -ge 120 ] && { kill "$pid"; bad "the app did not exit within 60 s"; break; }
        sleep 0.5
        waited=$((waited + 1))
    done
    code=0
    wait "$pid" || code=$?
    [ "$code" = 0 ] || bad "the app exited with $code"
    [ -s "$PNG" ] && echo "screenshot: $PNG" || bad "no screenshot"
    # dyld[pid]: <uuid> /path (the uuid only on newer systems; dyld's other lines aren't paths)
    sed -n 's|^dyld\[[0-9]*\]: \(<[^>]*> \)\{0,1\}\(/.*\)$|\2|p' "$TMP/stderr.log" | sort -u > "$TMP/loaded.txt"
    awk -v app="$APP/" 'index($0, app) == 1 { b++ } /^\/(usr\/lib|System)\// { s++ }
        END { printf "%d libraries loaded from the bundle, %d from the system\n", b, s }' "$TMP/loaded.txt"
    # GTK's runtime data missing shows up as these (a font configuration, a schema, ...)
    grep -E 'Fontconfig error|-CRITICAL|Library not loaded' "$TMP/stderr.log" | sed 's|^|FAIL: |' >&2 || true
    grep -qE 'Fontconfig error|-CRITICAL|Library not loaded' "$TMP/stderr.log" && fail=1
    awk -v app="$APP/" 'index($0, app) != 1 && !/^\/(usr\/lib|System)\//' "$TMP/loaded.txt" > "$TMP/outside.txt"
    if [ -s "$TMP/outside.txt" ]; then
        sed 's|^|FAIL: loaded from outside the bundle: |' "$TMP/outside.txt" >&2
        fail=1
    fi
    [ "$fail" = 0 ] || { echo "--- the app's output ($TMP)" >&2; grep -v '^dyld\[' "$TMP/stderr.log" | tail -n 40 >&2; }
fi

[ "$fail" = 0 ] && echo "OK: $APP is self-contained"
exit "$fail"
