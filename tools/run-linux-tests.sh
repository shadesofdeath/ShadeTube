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
# Arguments that select a program's offline mode (docs/DEVELOPMENT.md 5.2); the others are offline by default.
declare -A ARGS=([spotify]=offline [musicbrainz]=--offline)
# Programs that need the network (real YouTube streams) and have no offline mode: skipped unless ST_TESTS_ONLINE=1
# (CI runners are often refused by YouTube).
declare -A ONLINE=([audio]=1)
failed=0
skipped=0
for t in "${TESTS[@]}"; do
    if [ -n "${ONLINE[$t]:-}" ] && [ "${ST_TESTS_ONLINE:-0}" != 1 ]; then
        echo "SKIP $t (needs the network; ST_TESTS_ONLINE=1 runs it)"; skipped=$((skipped + 1)); continue
    fi
    exe="$(find "$BUILD/tests/$t" -maxdepth 1 -type f -executable -name '*_test' 2>/dev/null | head -1)"
    if [ -z "$exe" ]; then echo "FAIL $t: no *_test program in $BUILD/tests/$t"; failed=$((failed + 1)); continue; fi
    profile="$(mktemp -d)"
    echo "::group::$t ($(basename "$exe") ${ARGS[$t]:-})"
    # shellcheck disable=SC2086
    SHADETUBE_DATA_DIR="$profile" SHADETUBE_AUDIO_BACKEND=null PULSE_SERVER=none ALSA_CARD=none \
        timeout 900 "$exe" ${ARGS[$t]:-}
    code=$?
    echo "::endgroup::"
    rm -rf "$profile"
    if [ "$code" = 0 ]; then echo "PASS $t"; else echo "FAIL $t (exit $code)"; failed=$((failed + 1)); fi
done
echo "${#TESTS[@]} test programs, $failed failed, $skipped skipped"
exit "$failed"
