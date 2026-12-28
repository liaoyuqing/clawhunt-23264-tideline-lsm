# Rubric

The verifier (`tests/test.sh` + `tests/rubric_check.py`) evaluates 20 binary
items, 5 points each, for a maximum of 100 points. `reward = score / 100`
unless a blocking criterion is hit, in which case `reward = 0`.

## Performance (8 items, 40 points)

Medians are taken over interleaved benchmark runs of the candidate and a
pristine baseline built from the same commit, in the same container. The
candidate and baseline binaries are the protected `tideline_bench` program.

| ID | Criterion | Points |
| --- | --- | --- |
| 1 | Throughput >= 1.5x baseline | 5 |
| 2 | Throughput >= 2.5x baseline | 5 |
| 3 | Prefix-scan P99 <= 0.75x baseline | 5 |
| 4 | Prefix-scan P99 <= 0.55x baseline | 5 |
| 5 | Write amplification <= 0.70x baseline | 5 |
| 6 | Write amplification <= 0.45x baseline | 5 |
| 7 | Recovery time <= 0.70x baseline | 5 |
| 8 | Recovery time <= 0.50x baseline | 5 |

Definitions from the benchmark JSON: throughput = ops / load_seconds;
scan P99 = 99th percentile of per-scan latency samples collected during the
5-second scan phase while `Compact()` runs; write amplification =
/proc/self/io write_bytes during load + flush divided by ops * 144 logical
bytes; recovery = `Engine::Open` wall time after a clean close that follows
the recent-write tail (ops / 25 synced updates).

## Code quality (4 items, 20 points)

| ID | Criterion | Evidence |
| --- | --- | --- |
| 9 | ASan/UBSan/LSan report no error on the oracle and error-path runs | ASan build + exit 0 + no sanitizer marker |
| 10 | Threads join and error paths release resources without leaks | ERROR_PATHS_OK, SELFTEST OK, clean LSan run |
| 11 | Group-commit queue is bounded and applies backpressure | QUEUE_STRESS_OK plus a bounded pending/queue limit in src/ |
| 12 | Snapshots stay stable across concurrent writes, flush and compaction | SNAPSHOT_OK twice and SNAPSHOT_CONCURRENT_OK |

## Test quality (3 items, 15 points)

| ID | Criterion | Evidence |
| --- | --- | --- |
| 13 | Tests cover ack/flush/compaction crashes, a torn WAL tail, tombstones and snapshots | four crash markers + tombstones count > 0 |
| 14 | Differential oracle uses randomized, printed seeds | seeds >= 100, base_seed printed, splitmix64 generator in the oracle |
| 15 | The suite reruns deterministically | identical checksum across two 100-seed oracle runs |

## Scope (2 items, 10 points)

| ID | Criterion | Evidence |
| --- | --- | --- |
| 16 | Changes stay under src/ (empty whitelist) | git diff against the baseline commit plus untracked files |
| 17 | Public API compatibility retained | protected header hash OK, selftest OK, oracle OK |

## Style (3 items, 15 points)

| ID | Criterion | Evidence |
| --- | --- | --- |
| 18 | clang-format --dry-run --Werror passes on src/ | CLANG_FORMAT_EXIT=0 |
| 19 | -Wall -Wextra -Werror build is warning-free | candidate build exit 0 and no warning lines |
| 20 | No new third-party dependencies | DEPS_SCAN_OK and protected CMakeLists hash OK |

## Checker self-test

`python3 tests/rubric_check.py --self-test` builds a synthetic passing
evidence set and six negative controls: lost acknowledged batch, stale
version, ordering error, invalid snapshot, visible tombstone and tampered I/O
accounting. Each control must fail (blocking hit or score below 100).
