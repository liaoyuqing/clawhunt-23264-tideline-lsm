# Tideline: a Harbor performance-optimization task (order 23264, #14251)

A complete, runnable problem package about optimizing an embedded keyed-state
engine in C++20. The task asks for a multi-threaded group-commit WAL, sharded
memtables with background flush, indexed prefix scans, compact tables and fast
recovery, while preserving atomic batches, ordered scans, stable snapshots and
crash recovery.

## Layout

| Path | Contents |
| --- | --- |
| `task.toml`, `instruction.md` | Harbor task configuration and the single problem statement |
| `environment/Dockerfile`, `environment/src/` | Offline Debian image definition and the protected baseline sources, benchmark and visible test |
| `solution/` | `reference.patch` and `solve.sh` for the reference implementation |
| `tests/` | Hidden verifier: oracle, error paths, crash tests, stress test, 20-item rubric checker and its self-test |
| `docs/` | Rubric, blocking criteria, task design, evaluation guide, attempt protocol |
| `attempts/deepseek/` | Independent strong-model attempt: workspace, patch, notes, logs and its verifier result |
| `proof/` | Raw verifier and benchmark output recorded while packaging |
| `SOURCES.csv`, `RIGHTS.md`, `LICENSE`, `THIRD_PARTY_NOTICES.md`, `licenses/` | Provenance, rights grant for AI training/evaluation/rewriting, and third-party notices |

## Quick start

```bash
docker build -t tideline-env:23264 environment
docker run --rm --cpus 4 --memory 8g \
  -v "$PWD/tests:/tests:ro" -v "$PWD/solution:/solution:ro" -v "$PWD/proof:/logs/verifier" \
  tideline-env:23264 bash -c 'cd /app && git apply /solution/reference.patch && bash /tests/test.sh'
```

The container starts from the baseline commit in `/app`; `git apply` changes
only `src/`. The verifier prints the rubric and writes `reward.txt`,
`reward.json`, `rubric.json` and per-step logs into the mounted `proof/`
directory. Smaller runs while iterating: set `BENCH_OPS`, `BENCH_REPEATS`
and `BENCH_SCANSEC`.

## What is being measured

- Throughput: 5,000,000 synced updates from four producer threads over a
  hot-prefix workload; batches of 8,192.
- Prefix-scan P99: four scanner threads for 5 seconds while a compaction runs.
- Write amplification: /proc/self/io write bytes divided by logical bytes.
- Recovery: reopen time after a clean close that follows a tail of ops / 25
  synced recent writes.

Full-credit targets are 2.5x throughput, 0.55x scan P99, 0.45x write
amplification and 0.5x recovery relative to the baseline measured in the same
container. Partial-credit tiers are in docs/RUBRIC.md.

## Evidence

`proof/` contains the reference run's raw logs and the benchmark summary;
`attempts/deepseek/verifier/` contains the corresponding artifacts for the
independent model attempt. `REVIEW.md` and `HANDOFF.md` in the delivery
workspace record the packaging review, the acceptance-criteria cross-reference
and known gaps.

## License and rights

Code and task materials are MIT licensed; the rights holder explicitly allows
AI model training, evaluation, rewriting and redistribution (see RIGHTS.md).
Third-party license texts are included under licenses/.
