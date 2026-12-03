#!/usr/bin/env bash
# Runs the Linux test programs: the folders listed in tests/CMakeLists.txt (_linux_tests), each in its offline mode
# where it has one, with a fresh sandbox profile, the null audio backend and no sound. Used by the CI
# (.github/workflows/linux.yml) and locally:
#   tools/run-linux-tests.sh <build dir> [test folder...]
# Exit status: the number of failed programs (0 = all passed). UI tests need a display: run it under xvfb-run -a.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="${1:?usage: run-linux-tests.sh <build dir> [test folder...]}"; shift
if [ $# -gt 0 ]; then
    TESTS=("$@")
else
    # The names inside set(_linux_tests ...), on one line or several (tr: a Windows checkout has CRLF line ends).
    mapfile -t TESTS < <(tr -d '\r' < "$ROOT/tests/CMakeLists.txt" | awk '
        /^[ \t]*set\(_linux_tests/ { on = 1; sub(/.*set\(_linux_tests/, "") }
        on { sub(/#.*/, ""); end = sub(/\).*/, ""); for (i = 1; i <= NF; i++) print $i; if (end) on = 0 }')
fi
# Arguments that select a program's offline mode (docs/DEVELOPMENT.md 5.2), by program; the others are offline by default.
declare -A ARGS=([spotify_test]=offline [mb_test]=--offline)
# Folders whose programs need the network (real YouTube streams) and have no offline mode: skipped unless
# ST_TESTS_ONLINE=1 (CI runners are often refused by YouTube).
declare -A ONLINE=([audio]=1)
# WebKitGTK (login_test) runs its web processes in bubblewrap, which needs user namespaces: containers, chroots and
# hosts that restrict them (AppArmor) make WebKit abort. The tests only load their own pages from 127.0.0.1, so there
# they run without WebKit's sandbox.
if ! bwrap --ro-bind / / true >/dev/null 2>&1; then
    export WEBKIT_DISABLE_SANDBOX_THIS_IS_DANGEROUS=1
    echo "note: bubblewrap can't create namespaces here: WebKitGTK runs unsandboxed (the tests load local pages only)"
fi
programs=0
failed=0
skipped=0
for t in "${TESTS[@]}"; do
    if [ -n "${ONLINE[$t]:-}" ] && [ "${ST_TESTS_ONLINE:-0}" != 1 ]; then
        echo "SKIP $t (needs the network; ST_TESTS_ONLINE=1 runs it)"; skipped=$((skipped + 1)); continue
    fi
    # Every program of the folder (tests/lyrics has several: lyrics_test, romanize_test...).
    mapfile -t exes < <(find "$BUILD/tests/$t" -maxdepth 1 -type f -executable -name '*_test' 2>/dev/null | sort)
    if [ ${#exes[@]} = 0 ]; then echo "FAIL $t: no *_test program in $BUILD/tests/$t"; failed=$((failed + 1)); continue; fi
    for exe in "${exes[@]}"; do
        name="$(basename "$exe")"
        programs=$((programs + 1))
        profile="$(mktemp -d)"
        echo "::group::$t/$name ${ARGS[$name]:-}"
        # shellcheck disable=SC2086
        SHADETUBE_DATA_DIR="$profile" SHADETUBE_AUDIO_BACKEND=null PULSE_SERVER=none ALSA_CARD=none \
            timeout 900 "$exe" ${ARGS[$name]:-}
        code=$?
        echo "::endgroup::"
        rm -rf "$profile"
        if [ "$code" = 0 ]; then echo "PASS $t/$name"; else echo "FAIL $t/$name (exit $code)"; failed=$((failed + 1)); fi
    done
done
echo "${#TESTS[@]} test folders, $programs programs run, $failed failed, $skipped folders skipped"
exit "$failed"
