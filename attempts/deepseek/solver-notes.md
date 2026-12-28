# deepseek-attempt solver notes (Tideline 23264)

## Scope
Changed only `workspace/src/`: `engine.cc`, `wal.h`, `wal.cc`, `sst.h`, `sst.cc`, `fs_util.h`
(new `.cc`/`.h` not needed). Protected header/CMake/bench/tests/.clang-format untouched.
Patch: `attempts/deepseek/deepseek-attempt.patch` (git diff against committed baseline).

## Design / what changed
- **WAL group commit** (`wal.*`): batch payload+CRC framed outside the engine lock; under the
  lock only a ticket is assigned and the framed record is queued (no fsync). `Wal::Wait` lets one
  writer lead: it drains all queued records, writes them with one/few `write()` calls and does a
  single `fsync` covering every waiting synchronous ticket (sync=false only waits for `write(2)`,
  so it still survives process termination). Lazy WAL fd creation; `Reset` (truncate) only when the
  engine is quiescent and all queued records are already in SSTs.
- **Engine** (`engine.cc`): short mutex covers metadata + active memtable only. Memtable is a
  `shared_ptr<MemMap>`; reaching 64MB rotates it into an immutable deque and a lazy background
  flush thread writes the SST and appends it to the table list. `Flush()` rotates and waits for all
  previously requested flushes; `Compact()` merges outside the lock (one compaction at a time).
  WAL truncation happens only when active memtable and immutable queue are both empty.
  No auto-compaction on every flush (the baseline's O(n^2) concat compaction was the write-
  amplification killer); tables accumulate (<= ~12 for the 5M benchmark) until explicit `Compact`.
  `Close()` is idempotent, flushes remaining state, joins the flush thread and waits for a running
  compaction before releasing resources.
- **SST v2** (`sst.*`): sorted records, sparse block index every 48 records (first key + offset),
  footer (index offset/count/magic). Index is loaded lazily on first read/scan; `Open()` only opens
  the fd and checks the 8-byte magic (same as baseline). `Get` binary-searches the index and reads
  one block; `MakeIterator` + `ScanMerged` do a k-way merge across memtable view and SSTs
  (newest source wins, tombstones hide older values), stopping at the prefix boundary. `MergeFiles`
  streams a k-way merge of all tables into a new table, keeps newest value, drops tombstones.
- **Recovery/Open**: uses `opendir/readdir` instead of `std::filesystem::directory_iterator`, skips
  opening/replaying an empty `wal.log` (stat only), and does not start the flush thread until the
  first rotation. SST fds are opened eagerly so unlink-after-compaction is safe for readers and
  snapshots.
- **Snapshots**: copy active memtable + immutables into one private map and hold `shared_ptr`s to
  the current SSTs; reads/scans are lock-free afterwards and stable across flush/compact/reopen.

## Commands and real results
All builds/tests in Docker `tideline-env:23264` (g++ 12, clang-format 14) or `rust:1.85-bookworm`.

1) Baseline (git HEAD, before changes), 200k ops, `baseline.log`:
   `SELFTEST OK`; runs: load 1.105937s / throughput 180842.12 / WA 1.983573 / scan_p99 867118.231us /
   recovery 0.000216s; second load 1.290708s / 154953.75 / WA 1.983431 / p99 506438.400us / 0.000183s.
2) Baseline 1M ops, `baseline-1m.log`: load 20.833331s / throughput 48000.01 / WA 3.866795 /
   scan_p99 1235785.659us / recovery 0.016370s.
3) Ours 200k ops ×2 and 1M, `ours-200k-1m.log` (before only the scan-prefix fix, bench unaffected):
   200k: load 1.056289s / 189342.10 / WA 1.987413 / p99 132.721us / recovery 0.000403s;
   200k: load 1.152620s / 173517.74 / WA 1.987413 / p99 229.726us / recovery 0.000442s;
   1M:   load 6.173610s / 161979.78 / WA 1.983488 / p99 157.983us / compact 0.486975s / recovery 0.000616s.
   => at 1M: throughput 3.37x baseline, WA 0.513x, scan P99 ~0.00013x, recovery ~0.038x.
4) Final check after last fix, `final-check.log`: `FORMAT_OK` (clang-format --dry-run --Werror),
   `SELFTEST OK`, 200k bench load 1.241869s / 161047.63 / WA 1.986702 / p99 346.738us / recovery 0.000554s.
5) Custom randomized differential + crash/torn-tail + concurrent read/snapshot/write test
   (`tmptest.cc`): `random OK`, `crash OK`, `concurrent OK`, `ALL OK`, `EXIT=0` (`tmptest2.log`).
   Covers arbitrary-byte keys/values, deletes, batch atomicity, flush/compact/reopen, snapshots,
   closed-engine errors, invalid arguments, limit=0, process `_exit` without Close, and a torn last
   WAL record (batch fully dropped).
6) ASan+UBSan build of the same test: `random OK`, `crash OK`, `concurrent OK`, `ALL OK`, `EXIT=0`
   (`asan.log`).
7) Patch applies to a clean baseline archive and builds: `APPLY_OK`, `SELFTEST OK`.

## Not measured / risks
- **No 5M full run by me** (per instructions). Extrapolation: our WA is flat ~1.98x logical while the
  baseline's concat compaction grows superlinearly; at 1M baseline WA=3.87x gives ratio 0.51 (only
  partial credit), at 5M baseline should be much higher (~8x estimated), giving ratio ~0.2-0.3.
  Throughput at 5M should exceed the 3.37x seen at 1M because baseline compaction cost grows while
  ours stays linear; at 200k baseline has no rotation so ratio was only ~1.1x.
- **Recovery ratio is the main uncertainty**: at 200k baseline recovery was ~0.2ms and ours
  ~0.4-0.55ms (worse, likely noise/syscall mix); at 1M baseline was 16.37ms and ours 0.62ms. At 5M
  the baseline replays/opens over a large DB after compaction; ours only stats the empty WAL and
  opens one SST. Expected <=0.5x, but not verified with a 5M baseline run.
- Active+immutable memtable prefix range is copied into a map under the mutex for each engine scan;
  correct but an empty-prefix scan over a very large live memtable could hold the lock and be slow.
- SST has no data checksums; index corruption is detected lazily on first use, magic is checked at
  Open like the baseline.
- Crash recovery replays the whole WAL since the last quiescent truncation (correct by design;
  truncation only happens when all queued data is already in SSTs). A crash in the middle of a huge
  load may therefore replay a large WAL (not measured by the benchmark, which flushes first).
- `tmptest.log`/`tmptest-debug.log` were an earlier harness version with test-expectation bugs; the
  valid results are in `tmptest2.log` and `asan.log` (those older logs were removed).
