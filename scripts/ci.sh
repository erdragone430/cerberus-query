#!/usr/bin/env bash
# Builds one preset and runs its tests: scripts/ci.sh release|debug|asan|tsan
# Exactly what CI runs.
set -euo pipefail
cd "$(dirname "$0")/.."
preset=${1:-release}
jobs=${JOBS:-$(nproc)}
[[ $preset == tsan ]] && deps=tsan || deps=release
scripts/build_deps.sh "$deps"

# Arrow is not instrumented in the asan preset, so container annotations that
# cross the library boundary would be reported falsely.
export ASAN_OPTIONS=detect_container_overflow=0:detect_leaks=1
export UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1
export TSAN_OPTIONS=halt_on_error=1:suppressions=$PWD/tests/tsan.supp

cmake --preset "$preset" >/dev/null
cmake --build --preset "$preset" -j"$jobs"
# setarch -R: GCC 13's TSan runtime cannot start under high-entropy ASLR. Only
# there, because containers do not allow it by default.
run=()
[[ $preset == tsan ]] && run=(setarch -R)
"${run[@]}" ctest --test-dir "build/$preset" --output-on-failure -j"$jobs"
