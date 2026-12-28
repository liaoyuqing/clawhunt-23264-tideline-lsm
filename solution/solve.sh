#!/usr/bin/env bash
# Reference solution entrypoint for Harbor. The solution folder is copied to /solution and
# this script runs from the task working directory.
set -euo pipefail
APP="${TIDELINE_APP:-/app}"
SOL="${TIDELINE_SOLUTION_DIR:-/solution}"
cd "$APP"
if git rev-parse --is-inside-work-tree >/dev/null 2>&1; then
  git apply --whitespace=nowarn "$SOL/reference.patch"
else
  patch -p1 < "$SOL/reference.patch"
fi
cmake -S "$APP" -B "$APP/build" -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build "$APP/build" -j 4
rm -rf /tmp/tideline-solve-selftest
"$APP/build/tideline_selftest" /tmp/tideline-solve-selftest
echo SOLVE_OK
