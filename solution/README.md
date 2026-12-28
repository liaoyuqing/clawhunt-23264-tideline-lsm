# Reference solution

`reference.patch` is a unified diff from the baseline sources to the reference
implementation; it touches only `src/engine.cc`, `src/wal.h`, `src/wal.cc`,
`src/sst.h` and `src/sst.cc`. `solve.sh` applies it to /app, builds with
CMake + Ninja and runs the visible smoke test.

Design notes are in ../docs/TASK_DESIGN.md. The measured verifier result for
this patch is recorded in ../proof/.
