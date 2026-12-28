# Running and reading the verifier

## Prerequisites

Docker with the local images available (the environment image is built from
the public Debian bookworm base).

```bash
docker build -t tideline-env:23264 environment
```

## Run the reference solution through the verifier

```bash
docker run --rm --cpus 4 --memory 8g \
  -v "$PWD/tests:/tests:ro" -v "$PWD/solution:/solution:ro" -v "$PWD/proof:/logs/verifier" \
  tideline-env:23264 bash -c 'cd /app && git apply /solution/reference.patch && bash /tests/test.sh'
```

The container's /app starts at the baseline commit; the patch changes only
src/. The verifier prints the 20-item table and writes
`reward.txt`, `reward.json`, `rubric.json` and every raw log under the
mounted proof directory.

## Run a candidate or the model attempt

Replace the patch file with the candidate patch. A candidate that does not
patch /app is scored as the unchanged baseline (scope item fails, performance
items fail, correctness items pass). To rebuild the baseline copy or mount a
separate working tree, set `APP_DIR` and `BASELINE_DIR` for `test.sh`.
Useful knobs: `BENCH_OPS` (default 5000000), `BENCH_REPEATS` (default 5),
`BENCH_SCANSEC` (default 5).

## Local quick check without the full benchmark

```bash
docker run --rm --cpus 4 --memory 8g -v "$PWD/tests:/tests:ro" -v "$PWD/solution:/solution:ro" \
  -e BENCH_OPS=200000 -e BENCH_REPEATS=1 -e BENCH_SCANSEC=2 -v "$PWD/proof:/logs/verifier" \
  tideline-env:23264 bash -c 'cd /app && git apply /solution/reference.patch && bash /tests/test.sh'
```

## Logs

| File | Meaning |
| --- | --- |
| protected_check.log | sha256 check of protected files and PROTECTED_OK |
| scope.log | changed/untracked paths and SCOPE_OK |
| build_candidate.log, build_baseline.log, build_asan.log | CMake/Ninja output with exit codes |
| compile_hidden.log | hidden test compilation exit codes |
| selftest.log, error_paths.log | visible smoke test and API error paths |
| oracle_run1.log, oracle_run2.log | 100-seed differential runs with checksums |
| asan_oracle.log, asan_error_paths.log | sanitizer runs |
| crash.log | crash markers, verify output and CRASH_TEST_EXIT |
| queue_stress.log | concurrent stress, snapshot readers and peak RSS |
| clang_format.log, static_scan.log, deps_scan.log | style, tamper and dependency checks |
| bench-base-N.json, bench-cand-N.json | per-run benchmark metrics |
| rubric.txt, rubric.json, reward.txt, reward.json | final scoring |

## Interpretation

The reward is 1.0 only when all 20 items pass and no blocking criterion is
hit. A partially optimized solution scores only the rubric items it satisfies.
The packed evidence under proof/ was produced by this same test.sh; see
proof/bench-summary.json for the medians and ratios of the recorded run.
