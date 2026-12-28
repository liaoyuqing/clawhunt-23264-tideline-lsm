# Task design

## Problem

The task asks a solver to optimize Tideline, a small embedded keyed-state
engine in C++20. The public API is fixed and models the core of an LSM-style
store: atomic write batches with a sync flag, point reads, ordered prefix
scans, snapshots, flush, compaction, close and reopen.

## Starting implementation

The baseline is correct but deliberately slow:

- one mutex covers WAL append + fsync, memtable insertion, reads, synchronous
  flush and whole-set compaction;
- one append-only WAL record holds a whole WriteBatch (CRC-checked), the WAL
  file is truncated after a successful flush, and Close leaves the active
  memtable in the WAL for replay;
- the memtable is a std::map limited to 64 MiB of accounted bytes;
- each flush writes a sorted table without index, bloom filter or block
  directory; when two or more tables exist, compaction concatenates their
  record sections in age order (high write amplification, no merging);
- point reads and prefix scans walk whole tables; point reads keep the last
  match because concatenated runs are not globally sorted;
- snapshots copy the memtable and hold open descriptors to the tables that
  existed when the snapshot was taken.

## Reference implementation

The reference patch keeps the public API and changes only src/:

- a single WAL writer thread drains up to 64 pending batches and fsyncs once
  per group (group commit); non-sync batches skip the fsync;
- four sharded memtables per generation let caller threads insert in parallel
  after their batch becomes durable; every record carries a sequence number,
  so reads resolve versions across shards and generations;
- the memtable generation limit is 128 MiB; crossing it rotates the
  generation and hands four memtables plus one WAL segment to a flush thread;
- the flusher merges the four shards into one table (4 KiB data blocks, sparse
  key index, 7-hash bloom filter, 64-byte footer) and then deletes the
  generation's WAL segment;
- prefix scans binary-search the index, read only matching blocks and stop
  early; results from all live sources are merged by sequence number, with an
  adaptive retry when a source was truncated by the per-source cap;
- compaction is triggered at 8 L0 tables or by an explicit Compact() call and
  merges L0+L1 by sequence number while holding no lock during table I/O;
- snapshots clone the active shard memtables and hold shared pointers to
  immutable tables; table files stay readable through open descriptors even
  after the live version unlinks them;
- Close stops the writer, waits for in-flight writers, flushes everything and
  joins the flusher.

## Benchmark

`bench/tideline_bench.cc` is protected. Defaults: 5,000,000 updates, four
threads, batches of 8,192 synced operations, 16-byte keys, 128-byte values,
about 8% deletes, 32 prefixes of which 8 receive 70% of traffic, 2,000,000 id
space (overwrites and tombstone revival occur). All randomness is splitmix64
with seed 14251 plus a per-thread offset, so the workload is deterministic.

Phases: load (throughput and write bytes), flush, a 5-second scan phase with
four scanner threads and one compactor thread, a recent-write tail of ops / 25
synced updates (200,000 at full scale), close, reopen (recovery time). The
tail rewards a clean shutdown that flushes and retires the WAL; a store that
keeps its active memtable only in the WAL must replay the whole tail.
Write amplification divides /proc/self/io write_bytes by ops * 144.
The verifier runs baseline and candidate alternately, 5 runs per side by
default, and compares medians so both sides see the same machine conditions.

## Correctness tests

- Oracle: 100 seeds x 400 steps, batches of 1-12 random operations against an
  independent std::map; after every batch it checks random point reads and
  prefix scans with limits 0..400; it mixes small and binary alphabets
  including 0x00/0xFF, forces flush/compaction, and verifies snapshots after
  18 further steps. Two runs must produce the same checksum.
- Error paths: opening a regular file as a database, empty/oversized keys and
  values, limit 0, 0xFF prefix, double close, operations after close, reopen.
- Crash tests: SIGKILL after acknowledged batches, after Flush(), during
  Compact(), and a torn tail obtained by truncating the newest WAL record by
  seven bytes (last batch must be all-or-nothing).
- Stress: 8 threads x 120 batches x 64 keys with intermittent flushes, a
  concurrent compactor and two snapshot readers; peak RSS must stay below
  2 GB.
- Sanitizers: ASan+UBSan+LSan builds of the oracle and error-path tests.

## Packaging

`environment/Dockerfile` builds a Debian bookworm image with g++ 12, CMake,
Ninja, clang-format, git and python3, commits the baseline in /app and keeps a
pristine copy at /opt/tideline-baseline. The verifier uploads tests/ to /tests
at run time. Ports and network are not used.
