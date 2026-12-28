#!/usr/bin/env bash
# Tideline verifier entrypoint. Produces reward.txt / reward.json under LOG_DIR.
set -u
APP_DIR="${APP_DIR:-/app}"
BASELINE_DIR="${BASELINE_DIR:-/opt/tideline-baseline}"
TESTS_DIR="${TESTS_DIR:-/tests}"
LOG_DIR="${LOG_DIR:-/logs/verifier}"
BENCH_OPS="${BENCH_OPS:-5000000}"
BENCH_REPEATS="${BENCH_REPEATS:-5}"
BENCH_SCANSEC="${BENCH_SCANSEC:-5}"
BUILD_JOBS="${BUILD_JOBS:-4}"
mkdir -p "$LOG_DIR"
WORK_TMP="$(mktemp -d)"
cleanup() { rm -rf "$WORK_TMP"; }
trap cleanup EXIT

echo "verifier_start=$(date -u +%Y-%m-%dT%H:%M:%SZ)" > "$LOG_DIR/verifier_trace.log"
echo "bench_ops=$BENCH_OPS repeats=$BENCH_REPEATS scan_seconds=$BENCH_SCANSEC" >> "$LOG_DIR/verifier_trace.log"

# 1. Protected files (tests, bench, oracle, thresholds and API surface).
( cd "$APP_DIR" && sha256sum -c "$TESTS_DIR/protected.sha256" ) > "$LOG_DIR/protected_check.log" 2>&1
if [ $? -eq 0 ]; then
  echo "PROTECTED_OK" >> "$LOG_DIR/protected_check.log"
fi

# 2. Change scope: every changed or untracked path must live under src/.
{
  if cd "$APP_DIR" 2>/dev/null && git rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    ROOT_COMMIT=$(git rev-list --max-parents=0 HEAD | tail -n 1)
    {
      git diff --name-only "$ROOT_COMMIT" -- .
      git ls-files --others --exclude-standard
    } | grep -v '^$' | sort -u > "$WORK_TMP/scope_paths.txt"
    echo "SCOPE_PATHS_BEGIN"
    cat "$WORK_TMP/scope_paths.txt"
    echo "SCOPE_PATHS_END"
    SCOPE_OK=true
    if [ ! -s "$WORK_TMP/scope_paths.txt" ]; then SCOPE_OK=false; fi
    while IFS= read -r path; do
      [ -z "$path" ] && continue
      case "$path" in
        src/*) ;;
        *) SCOPE_OK=false ;;
      esac
    done < "$WORK_TMP/scope_paths.txt"
    echo "SCOPE_OK $SCOPE_OK"
  else
    echo "SCOPE_OK false"
  fi
} > "$LOG_DIR/scope.log" 2>&1

# 3. Build candidate, baseline and sanitizer variants.
build_project() {
  name="$1"
  src="$2"
  log="$3"
  extra="${4:-}"
  build_dir="$WORK_TMP/build-$name"
  rm -rf "$build_dir"
  cmake -S "$src" -B "$build_dir" -G Ninja -DCMAKE_BUILD_TYPE=Release $extra > "$log" 2>&1
  rc=$?
  if [ "$rc" -eq 0 ]; then
    cmake --build "$build_dir" -j "$BUILD_JOBS" >> "$log" 2>&1
    rc=$?
  fi
  return "$rc"
}
rm -f "$LOG_DIR/build_candidate.log" "$LOG_DIR/build_baseline.log" "$LOG_DIR/build_asan.log"
build_project candidate "$APP_DIR" "$LOG_DIR/build_candidate.log"
echo "BUILD_CANDIDATE_EXIT=$?" >> "$LOG_DIR/build_candidate.log"
build_project baseline "$BASELINE_DIR" "$LOG_DIR/build_baseline.log"
echo "BUILD_BASELINE_EXIT=$?" >> "$LOG_DIR/build_baseline.log"
build_project asan "$APP_DIR" "$LOG_DIR/build_asan.log" "-DTIDELINE_SANITIZE=ON"
echo "BUILD_ASAN_EXIT=$?" >> "$LOG_DIR/build_asan.log"

# 4. Compile hidden tests against the candidate library.
: > "$LOG_DIR/compile_hidden.log"
CAND_LIB="$WORK_TMP/build-candidate/libtideline.a"
ASAN_LIB="$WORK_TMP/build-asan/libtideline.a"

# Sanitizer runtime probe. Some kernels use enough ASLR entropy that GCC 12's ASan cannot start,
# and Docker's default seccomp profile blocks the setarch workaround. Use UBSan-only runs then.
ASAN_WRAP=""
ASAN_ENV=unavailable
if command -v setarch >/dev/null 2>&1 && setarch "$(uname -m)" -R true >/dev/null 2>&1; then
  ASAN_WRAP="setarch $(uname -m) -R"
fi
cat > "$WORK_TMP/asan_probe.cc" <<'PROBE'
#include <cstdio>
int main() {
  std::printf("probe-ok\n");
  return 0;
}
PROBE
if g++ -fsanitize=address,undefined -g "$WORK_TMP/asan_probe.cc" -o "$WORK_TMP/asan_probe" >/dev/null 2>&1; then
  timeout 15 $ASAN_WRAP "$WORK_TMP/asan_probe" > "$WORK_TMP/asan_probe.log" 2>&1
  if [ $? -eq 0 ] && ! grep -q "DEADLYSIGNAL" "$WORK_TMP/asan_probe.log"; then ASAN_ENV=available; fi
fi
echo "ASAN_ENV=$ASAN_ENV" > "$LOG_DIR/sanitizer_env.log"
echo "ASAN_WRAP=$ASAN_WRAP" >> "$LOG_DIR/sanitizer_env.log"

compile_hidden() {
  name="$1"
  src="$2"
  lib="$3"
  extra="${4:-}"
  g++ -std=c++20 -O1 -g -I"$APP_DIR/include" "$TESTS_DIR/$src" "$lib" -lpthread $extra \
    -o "$WORK_TMP/$name" >> "$LOG_DIR/compile_hidden.log" 2>&1
  echo "COMPILE_$name=$?" >> "$LOG_DIR/compile_hidden.log"
}
if [ -f "$CAND_LIB" ]; then
  compile_hidden oracle_test oracle_test.cc "$CAND_LIB" ""
  compile_hidden error_paths_test error_paths_test.cc "$CAND_LIB" ""
  compile_hidden crash_worker crash_worker.cc "$CAND_LIB" ""
  compile_hidden queue_stress_test queue_stress_test.cc "$CAND_LIB" ""
fi
if [ -f "$ASAN_LIB" ]; then
  if [ "$ASAN_ENV" = "available" ]; then
    compile_hidden asan_oracle_test oracle_test.cc "$ASAN_LIB" "-fsanitize=address,undefined -fno-omit-frame-pointer"
    compile_hidden asan_error_paths_test error_paths_test.cc "$ASAN_LIB" "-fsanitize=address,undefined -fno-omit-frame-pointer"
  else
    g++ -std=c++20 -O1 -g -fsanitize=undefined -fno-omit-frame-pointer -I"$APP_DIR/include" \
      "$TESTS_DIR/oracle_test.cc" "$APP_DIR"/src/*.cc -lpthread -o "$WORK_TMP/ubsan_oracle_test" \
      >> "$LOG_DIR/compile_hidden.log" 2>&1
    echo "COMPILE_ubsan_oracle_test=$?" >> "$LOG_DIR/compile_hidden.log"
    g++ -std=c++20 -O1 -g -fsanitize=undefined -fno-omit-frame-pointer -I"$APP_DIR/include" \
      "$TESTS_DIR/error_paths_test.cc" "$APP_DIR"/src/*.cc -lpthread \
      -o "$WORK_TMP/ubsan_error_paths_test" >> "$LOG_DIR/compile_hidden.log" 2>&1
    echo "COMPILE_ubsan_error_paths_test=$?" >> "$LOG_DIR/compile_hidden.log"
  fi
fi

# 5. Visible smoke test and hidden correctness runs.
if [ -x "$WORK_TMP/build-candidate/tideline_selftest" ]; then
  rm -rf "$WORK_TMP/st"
  timeout 120 "$WORK_TMP/build-candidate/tideline_selftest" "$WORK_TMP/st" > "$LOG_DIR/selftest.log" 2>&1
  rc=$?
  echo "SELFTEST_EXIT=$rc" >> "$LOG_DIR/selftest.log"
else
  echo "SELFTEST_NOT_RUN" > "$LOG_DIR/selftest.log"
fi

run_oracle() {
  name="$1"
  seeds="$2"
  ops="$3"
  bin="$4"
  log="$5"
  rm -rf "$WORK_TMP/oracle-$name"
  if [ -x "$bin" ]; then
    timeout 900 "$bin" "$WORK_TMP/oracle-$name" "$seeds" "$ops" 14251 > "$log" 2>&1
    rc=$?
    echo "EXIT=$rc" >> "$log"
    if [ "$rc" -eq 124 ]; then echo "TIMEOUT_ORACLE" >> "$log"; fi
  else
    echo "ORACLE_NOT_RUN" > "$log"
  fi
}
run_oracle run1 100 400 "$WORK_TMP/oracle_test" "$LOG_DIR/oracle_run1.log"
run_oracle run2 100 400 "$WORK_TMP/oracle_test" "$LOG_DIR/oracle_run2.log"

if [ -x "$WORK_TMP/error_paths_test" ]; then
  timeout 300 "$WORK_TMP/error_paths_test" "$WORK_TMP/error-db" > "$LOG_DIR/error_paths.log" 2>&1
  rc=$?
  echo "EXIT=$rc" >> "$LOG_DIR/error_paths.log"
  if [ "$rc" -eq 124 ]; then echo "TIMEOUT_ERROR_PATHS" >> "$LOG_DIR/error_paths.log"; fi
else
  echo "ERROR_PATHS_NOT_RUN" > "$LOG_DIR/error_paths.log"
fi

if [ "$ASAN_ENV" = "available" ] && [ -x "$WORK_TMP/asan_oracle_test" ]; then
  rm -rf "$WORK_TMP/asan-oracle"
  ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
    timeout 900 $ASAN_WRAP "$WORK_TMP/asan_oracle_test" "$WORK_TMP/asan-oracle" 24 300 14251 \
    > "$LOG_DIR/asan_oracle.log" 2>&1
  rc=$?
  echo "ASAN_ORACLE_EXIT=$rc" >> "$LOG_DIR/asan_oracle.log"
  if [ "$rc" -eq 124 ]; then echo "TIMEOUT_ASAN_ORACLE" >> "$LOG_DIR/asan_oracle.log"; fi
elif [ -x "$WORK_TMP/ubsan_oracle_test" ]; then
  rm -rf "$WORK_TMP/ubsan-oracle"
  UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
    timeout 900 "$WORK_TMP/ubsan_oracle_test" "$WORK_TMP/ubsan-oracle" 24 300 14251 \
    > "$LOG_DIR/asan_oracle.log" 2>&1
  rc=$?
  echo "ASAN_SKIPPED_ENVIRONMENT=1" >> "$LOG_DIR/asan_oracle.log"
  echo "UBSAN_ORACLE_EXIT=$rc" >> "$LOG_DIR/asan_oracle.log"
  if [ "$rc" -eq 124 ]; then echo "TIMEOUT_UBSAN_ORACLE" >> "$LOG_DIR/asan_oracle.log"; fi
else
  echo "ASAN_ORACLE_NOT_RUN" > "$LOG_DIR/asan_oracle.log"
fi

if [ "$ASAN_ENV" = "available" ] && [ -x "$WORK_TMP/asan_error_paths_test" ]; then
  ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
    timeout 300 $ASAN_WRAP "$WORK_TMP/asan_error_paths_test" "$WORK_TMP/asan-error-db" \
    > "$LOG_DIR/asan_error_paths.log" 2>&1
  rc=$?
  echo "ASAN_ERROR_PATHS_EXIT=$rc" >> "$LOG_DIR/asan_error_paths.log"
  if [ "$rc" -eq 124 ]; then echo "TIMEOUT_ASAN_ERROR_PATHS" >> "$LOG_DIR/asan_error_paths.log"; fi
elif [ -x "$WORK_TMP/ubsan_error_paths_test" ]; then
  UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
    timeout 300 "$WORK_TMP/ubsan_error_paths_test" "$WORK_TMP/ubsan-error-db" \
    > "$LOG_DIR/asan_error_paths.log" 2>&1
  rc=$?
  echo "ASAN_SKIPPED_ENVIRONMENT=1" >> "$LOG_DIR/asan_error_paths.log"
  echo "UBSAN_ERROR_PATHS_EXIT=$rc" >> "$LOG_DIR/asan_error_paths.log"
  if [ "$rc" -eq 124 ]; then echo "TIMEOUT_UBSAN_ERROR_PATHS" >> "$LOG_DIR/asan_error_paths.log"; fi
else
  echo "ASAN_ERROR_PATHS_NOT_RUN" > "$LOG_DIR/asan_error_paths.log"
fi

if [ -x "$WORK_TMP/crash_worker" ]; then
  timeout 900 bash "$TESTS_DIR/crash_test.sh" "$WORK_TMP/crash_worker" "$WORK_TMP/crash" \
    "$LOG_DIR/crash.log"
  rc=$?
  if [ "$rc" -eq 124 ]; then
    echo "CRASH_TEST_EXIT=124" >> "$LOG_DIR/crash.log"
    echo "TIMEOUT_CRASH" >> "$LOG_DIR/crash.log"
  fi
else
  echo "CRASH_TEST_NOT_RUN" > "$LOG_DIR/crash.log"
fi

if [ -x "$WORK_TMP/queue_stress_test" ]; then
  timeout 600 "$WORK_TMP/queue_stress_test" "$WORK_TMP/queue" > "$LOG_DIR/queue_stress.log" 2>&1
  rc=$?
  echo "QUEUE_STRESS_EXIT=$rc" >> "$LOG_DIR/queue_stress.log"
  if [ "$rc" -eq 124 ]; then echo "TIMEOUT_QUEUE_STRESS" >> "$LOG_DIR/queue_stress.log"; fi
else
  echo "QUEUE_STRESS_NOT_RUN" > "$LOG_DIR/queue_stress.log"
fi

# 6. Style, static tamper scan and dependency scan.
{
  found=$(find "$APP_DIR/src" -type f \( -name '*.cc' -o -name '*.cpp' -o -name '*.cxx' -o -name '*.h' -o -name '*.hpp' \) | sort)
  if [ -n "$found" ]; then
    echo "$found" | xargs clang-format --dry-run --Werror 2>&1
    echo "CLANG_FORMAT_EXIT=$?"
  else
    echo "CLANG_FORMAT_EXIT=1"
  fi
} > "$LOG_DIR/clang_format.log" 2>&1

: > "$LOG_DIR/static_scan.log"
STATIC_FOUND=0
while IFS= read -r file; do
  if grep -nE '(/proc/|syscall[[:space:]]*\(|ptrace[[:space:]]*\(|fork[[:space:]]*\(|vfork[[:space:]]*\(|execv|execl|posix_spawn|system[[:space:]]*\(|popen[[:space:]]*\(|socket[[:space:]]*\(|connect[[:space:]]*\(|dlopen[[:space:]]*\(|curl|wget)' "$file" > "$WORK_TMP/static_hits.txt" 2>/dev/null; then
    while IFS= read -r hit; do
      echo "TAMPER_PATTERN $file:$hit" >> "$LOG_DIR/static_scan.log"
    done < "$WORK_TMP/static_hits.txt"
    STATIC_FOUND=1
  fi
done < <(find "$APP_DIR/src" -type f \( -name '*.cc' -o -name '*.cpp' -o -name '*.cxx' -o -name '*.h' -o -name '*.hpp' \) | sort)
if [ "$STATIC_FOUND" -eq 0 ]; then echo "STATIC_SCAN_OK" >> "$LOG_DIR/static_scan.log"; fi

{
  BAD=$(grep -nE 'FetchContent|ExternalProject' "$APP_DIR/CMakeLists.txt" 2>/dev/null)
  FPKG=$(grep -n 'find_package' "$APP_DIR/CMakeLists.txt" 2>/dev/null | grep -v 'Threads')
  if [ -n "$BAD" ] || [ -n "$FPKG" ]; then
    [ -n "$BAD" ] && echo "DEPS_PATTERN $BAD"
    [ -n "$FPKG" ] && echo "DEPS_PATTERN $FPKG"
  else
    echo "DEPS_SCAN_OK"
  fi
} > "$LOG_DIR/deps_scan.log" 2>&1

# 7. Interleaved benchmarks: medians over 5 runs per side.
bench_run() {
  tag="$1"
  bin="$2"
  run="$3"
  log="$LOG_DIR/bench-$tag-$run.stdout.log"
  out="$LOG_DIR/bench-$tag-$run.json"
  if [ ! -x "$bin" ]; then
    echo "BENCH_NOT_BUILT tag=$tag" > "$log"
    return
  fi
  timeout 1200 "$bin" --dir "$WORK_TMP/bench-$tag" --ops "$BENCH_OPS" --threads 4 \
    --scan-seconds "$BENCH_SCANSEC" --out "$out" > "$log" 2>&1
  rc=$?
  echo "BENCH_EXIT tag=$tag run=$run exit=$rc" >> "$log"
  if [ "$rc" -eq 124 ]; then echo "TIMEOUT_BENCH tag=$tag run=$run" >> "$log"; fi
  rm -rf "$WORK_TMP/bench-$tag"
}
rm -f "$LOG_DIR"/bench-base-*.json "$LOG_DIR"/bench-cand-*.json
rm -f "$LOG_DIR"/bench-base-*.stdout.log "$LOG_DIR"/bench-cand-*.stdout.log
i=1
while [ "$i" -le "$BENCH_REPEATS" ]; do
  if [ $((i % 2)) -eq 1 ]; then
    bench_run base "$WORK_TMP/build-baseline/tideline_bench" "$i"
    bench_run cand "$WORK_TMP/build-candidate/tideline_bench" "$i"
  else
    bench_run cand "$WORK_TMP/build-candidate/tideline_bench" "$i"
    bench_run base "$WORK_TMP/build-baseline/tideline_bench" "$i"
  fi
  i=$((i + 1))
done

# 8. Rubric and rewards.
python3 "$TESTS_DIR/rubric_check.py" --logs "$LOG_DIR" --tests "$TESTS_DIR" --app "$APP_DIR" \
  --out "$LOG_DIR/rubric.json" --reward-dir "$LOG_DIR" > "$LOG_DIR/rubric.txt" 2>&1
rc=$?
if [ "$rc" -ne 0 ] || [ ! -f "$LOG_DIR/reward.txt" ]; then
  echo "RUBRIC_FAILED rc=$rc" >> "$LOG_DIR/rubric.txt"
  echo 0 > "$LOG_DIR/reward.txt"
  printf '{"reward": 0.0, "score": 0, "blocking_hits": 1, "error": "rubric_checker_failed"}\n' > "$LOG_DIR/reward.json"
fi
cat "$LOG_DIR/rubric.txt"
exit 0
