# Proof logs

All files here were produced by `tests/test.sh` (plus the small evidence
summaries noted below) inside the delivered environment image.

- `docker-run.stdout.log`: container stdout/stderr of the recorded reference run.
- `verifier_trace.log`: UTC start time and benchmark settings (5,000,000 ops, 5 repeats, 5 s scan).
- `protected_check.log`, `scope.log`: protected-file hashes and changed-file scope.
- `build_candidate.log`, `build_baseline.log`, `build_asan.log`: CMake/Ninja builds with exit codes.
- `oracle_run1.log`, `oracle_run2.log`: two 100-seed differential runs.
- `error_paths.log`, `asan_oracle.log`, `asan_error_paths.log`, `sanitizer_env.log`: API errors and sanitizer runs. The recorded run used ASan with ASLR disabled via setarch under an unconfined seccomp profile because the shared host exposes high ASLR entropy to GCC 12.
- `crash.log`, `queue_stress.log`: SIGKILL/torn-tail recovery and concurrent snapshot stress.
- `clang_format.log`, `static_scan.log`, `deps_scan.log`, `selftest.log`: style, tamper scan, dependency scan and visible smoke test.
- `bench-base-1..5.json`, `bench-cand-1..5.json`: per-run benchmark metrics (5 interleaved runs per side).
- `bench-summary.json`: medians and ratios computed from those ten files.
- `rubric.txt`, `rubric.json`, `reward.txt`, `reward.json`: the 20-item result and Harbor reward files.
- `ac1-layout.txt`, `ac2-rubric.txt`, `ac3-attempt.txt`, `ac4-rights.txt`: acceptance-criteria evidence summaries.
- `ac3-attempt.txt` points at the independent model attempt and its verifier logs under `attempts/deepseek/verifier/`.

The reference run recorded here scored 100/100 with reward 1.0; the
independent attempt's result is recorded separately and is not altered.
