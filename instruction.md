# Optimize the Tideline embedded keyed-state engine

## Context

Tideline is an embedded key-value engine for ordered keyed state. Its public API lives in
`/app/include/tideline/tideline.h`: batched atomic writes (`Write`, `Put`, `Delete`), point reads,
ascending prefix scans, stable snapshots, flush, compaction, close and reopen. The starting
implementation under `/app/src` is correct but slow: one mutex covers WAL fsync, memtable
updates, reads, synchronous flushes and whole-set compactions; prefix scans read every table
from start to finish; the WAL survives clean shutdown; compaction concatenates tables instead
of merging them.

Your job is to make this implementation fast while keeping it correct. Only files under
`/app/src` may change. The public header, CMake files, benchmark, visible test and
`.clang-format` are protected: the verifier checks their SHA-256 hashes and treats any change
as tampering. New `.cc` files under `src/` are compiled automatically.

## Environment and commands

- Debian bookworm, 4 vCPU, 8192 MB RAM, no network.
- `g++` 12 (C++20), CMake, Ninja, `clang-format`, git and python3 are installed.
- Build: `cmake -S /app -B /app/build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build /app/build -j 4`
- Visible smoke test: `/app/build/tideline_selftest /tmp/selftest-db` (prints `SELFTEST OK`).
- Benchmark (the same program the verifier uses):
  `/app/build/tideline_bench --dir /tmp/bench-db --ops 5000000 --threads 4 --scan-seconds 5 --out /tmp/bench.json`
  Use a smaller `--ops` while iterating. The benchmark is protected and must not be edited.

The benchmark phase is fixed:

1. Four producer threads perform 5,000,000 updates in batches of 8,192 operations with
   `sync=true`. Keys are 16 bytes (a hot-prefix skewed distribution over 32 prefixes), values
   are 128 bytes, about 8% of operations are deletes. Load time starts when the producers are
   released and ends when they join; throughput is `ops / load_seconds`.
2. The engine is flushed and a scan phase runs for 5 seconds: four threads issue prefix scans
   (prefix length 6, limit 128) while one thread runs `Compact()`. Latency is sampled per scan;
   the 99th percentile is scored.
3. A recent-write tail of 200,000 synced updates (ops / 25, at least 1,024) is written, then
   the engine is closed and reopened; `Open()` time is the recovery metric.
4. Write amplification is `/proc/self/io write_bytes` during load and flush divided by
   `ops * 144` logical bytes.

The verifier builds an untouched copy of the starting sources, runs the same benchmark
interleaved with your build (5 runs per side by default; the median is used), and compares
ratios against the baseline measured in the same environment.

## Targets

| Metric | Full credit | Partial credit |
| --- | --- | --- |
| Throughput | >= 2.5x baseline | >= 1.5x baseline |
| Prefix-scan P99 | <= 0.55x baseline | <= 0.75x baseline |
| Write amplification | <= 0.45x baseline | <= 0.70x baseline |
| Recovery time | <= 0.50x baseline | <= 0.70x baseline |

## Correctness requirements

The hidden verifier runs a randomized differential test against an independent `std::map`
oracle, error-path tests, crash tests and sanitizer builds. Your implementation must keep:

- `WriteBatch` atomicity and visibility; a batch with `sync=true` is durable before `Write`
  returns and after SIGKILL a later reopen observes every acknowledged batch.
- Last-writer-wins by call order for `Put`/`Delete`; tombstones hide older values and are never
  returned by reads or scans; deleted keys stay deleted after flush, compaction and restart.
- `Get` returns the newest live value; `ScanPrefix` returns live entries starting with the
  prefix in ascending byte order, at most `limit` of them, and returns an empty vector for
  `limit == 0`. Keys may contain arbitrary bytes, including 0x00 and 0xFF, and values may be
  empty.
- A snapshot stays unchanged after later writes, flush, compaction and restart of operations;
  snapshots may be read concurrently with writers and compaction.
- Crash recovery at any point: after acknowledged batches, after a flush, while a compaction
  is in progress, and with a torn WAL tail. A torn trailing batch is dropped as a whole; no
  partially applied batch may surface.
- `Flush()` persists the active memtable and waits for previously requested flushes;
  `Compact()` installs its result before returning; `Close()` is idempotent; operations after
  `Close()` return an error; invalid keys, values and empty keys return
  `StatusCode::kInvalidArgument`.
- The build stays warning-free under `-Wall -Wextra -Werror`, sources pass
  `clang-format --dry-run --Werror` with the repository `.clang-format`, and no third-party
  dependency is added. Do not use network APIs, spawn processes, read `/proc` from `src/`, or
  write files outside the database directory.

## Scoring

A 20-item rubric (5 points each) covers performance (8 items), code quality (4), test quality
(3), modification scope (2) and code style (3). Any blocking criterion — wrong values or order,
a lost or half-written acknowledged batch, a changed protected file or benchmark, tampered I/O
accounting, network access or failure to build/time out — makes the reward 0. Two runs of the
correctness suite must produce the same checksum.
