# Tideline (starting point)

This directory is copied to `/app` inside the task container.

- `include/tideline/tideline.h`: public API (protected).
- `src/`: implementation you may change.
- `bench/tideline_bench.cc`: fixed benchmark (protected).
- `tests/selftest.cc`: visible smoke test (protected).
- `CMakeLists.txt`, `.clang-format`: build and style configuration (protected).

## Build and run

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j 4
./build/tideline_selftest /tmp/selftest-db
./build/tideline_bench --dir /tmp/bench-db --ops 200000 --threads 4 --scan-seconds 2 --out /tmp/bench.json
```

Sanitizer build of the library:

```bash
cmake -S . -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=Release -DTIDELINE_SANITIZE=ON
cmake --build build-asan -j 4
```

The task statement in `/app/../instruction.md` (the Harbor task's `instruction.md`) defines the
correctness requirements and performance targets.
