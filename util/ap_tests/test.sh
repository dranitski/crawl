#!/bin/bash
# Build the autopilot, then run the death-checkpoint test suite (parallel, isolated,
# turn-capped). Works from any cwd. Args are passed through to run_tests.py.
# Usage: util/ap_tests/test.sh [timeout_s] [workers] [--turns=N] [-v] [--build]
set -e
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC="$HERE/../../crawl-ref/source"
if [[ "$*" == *--build* || -n "$AP_BUILD" ]]; then
    ( cd "$SRC" && make -j"$(nproc)" >/dev/null 2>&1 ) && echo "[built]"
fi
cd "$HERE"
exec python3 run_tests.py "${@/--build/}"
