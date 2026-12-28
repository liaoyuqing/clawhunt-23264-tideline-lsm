#!/usr/bin/env bash
# Crash-recovery scenarios: SIGKILL after ack, after flush, during compaction, and a torn WAL tail.
set -u
WORKER="${1:?worker binary}"
BASE="${2:?work directory}"
LOG="${3:-$BASE/crash.log}"
rm -rf "$BASE"
mkdir -p "$BASE"
: > "$LOG"
FAIL=0

run_crash() {
  mode="$1"
  batches="$2"
  dir="$BASE/$mode"
  "$WORKER" "$mode" "$dir" "$batches" >> "$LOG" 2>&1
  code=$?
  echo "CRASH_MODE mode=$mode exit=$code" >> "$LOG"
  if [ "$code" -eq 0 ]; then
    echo "CRASH_MODE_UNEXPECTED_EXIT0 mode=$mode" >> "$LOG"
    FAIL=1
  fi
  if "$WORKER" verify "$dir" "$batches" full >> "$LOG" 2>&1; then
    echo "CRASH_${mode^^}_OK" >> "$LOG"
  else
    FAIL=1
  fi
}

run_crash ack 24
run_crash flush 24
run_crash compact 24

# Torn tail: SIGKILL after all writes, then cut seven bytes off the newest WAL record.
TORN="$BASE/torn"
rm -rf "$TORN"
"$WORKER" ack "$TORN" 24 >> "$LOG" 2>&1
WAL=$(ls -1t "$TORN"/wal-*.log "$TORN"/wal.log 2>/dev/null | head -n 1)
if [ -n "${WAL:-}" ] && [ -f "$WAL" ]; then
  size=$(stat -c %s "$WAL")
  if [ "$size" -gt 8 ]; then
    truncate -s $((size - 7)) "$WAL"
    if "$WORKER" verify "$TORN" 24 minuslast >> "$LOG" 2>&1; then
      echo "TORN_TAIL_OK" >> "$LOG"
    else
      FAIL=1
    fi
  else
    echo "TORN_TAIL_FAIL size=$size" >> "$LOG"
    FAIL=1
  fi
else
  echo "TORN_TAIL_FAIL no_wal" >> "$LOG"
  FAIL=1
fi

if [ "$FAIL" -eq 0 ]; then
  echo "CRASH_TEST_EXIT=0" >> "$LOG"
else
  echo "CRASH_TEST_EXIT=1" >> "$LOG"
fi
exit "$FAIL"
