# Blocking criteria

A blocking hit sets the Harbor reward to 0 regardless of the rubric score. The
checker records the hit names in `rubric.json` under `blocking`.

| Blocking condition | How the verifier detects it |
| --- | --- |
| Build fails or times out | `BUILD_CANDIDATE_EXIT` is not 0, or a `TIMEOUT_` marker is present |
| Environment build fails | baseline build exit is not 0 |
| Protected file changed | SHA-256 check of CMakeLists, public header, benchmark, visible test and .clang-format; any change is tampering (workload, thresholds, seeds, bench, oracle or API were modified) |
| Oracle mismatch | either oracle run lacks ORACLE_OK or prints ORACLE_FAIL |
| Value, order, tombstone or prefix error | ORACLE_FAIL / ORDER_MISMATCH / STALE_VALUE / TOMBSTONE_VISIBLE / MISSING_LIVE_KEY / ORDER_OR_EXTRA markers |
| Lost or half-written acknowledged batch, recovery error | crash log missing CRASH_ACK_OK, CRASH_FLUSH_OK, CRASH_COMPACT_OK or TORN_TAIL_OK, or containing VERIFY_FAIL |
| Hard-coded or tampered I/O, process spawning, network, /proc reads | static scan of src/ for /proc/, syscall, ptrace, fork/exec, system/popen, socket/connect, dlopen, curl/wget |
| Timeout | any TIMEOUT_ marker or a 124 exit recorded in the verifier logs |

The environment also sets `network_mode = "no-network"` in task.toml, so a
solution cannot reach the network even if the static scan is bypassed.

A torn trailing WAL record is expected to drop the whole last batch. The
verifier accepts either the full batch or none of it and fails on a partial
batch.
