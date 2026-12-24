# Arenix region allocator

A single-threaded, cache-aware region (arena) allocator implementing the
Arenix `region_alloc.h` API.

## Layout

```
src/region_alloc.c        the allocator
arenix/include/           region_alloc.h (do not modify)
arenix/conformance/       official conformance tests + runner
microbench/               quick portable micro-benchmarks (x86-64 and ARM64)
tests_extra/              extra stress tests beyond the official suite
DESIGN.md                 design document
ai_logs/                  AI usage logs
```

## Build and test

```sh
bash arenix/conformance/run_conformance.sh .        # standard + ASan/UBSan builds
bash arenix/conformance/run_conformance.sh . -- --seed 42 --only T09,T10
microbench/run_bench.sh                             # region allocator vs glibc malloc
gcc -std=c11 -O2 -Iarenix/include tests_extra/stress_reserved.c src/region_alloc.c -o /tmp/st && /tmp/st
```

## Capabilities

| Capability        | Status |
|-------------------|--------|
| RA_CAP_PREFAULT   | yes    |
| RA_CAP_FREE       | not yet |
| RA_CAP_HINTS      | not yet |
| RA_CAP_GROUPS     | not yet |
| RA_CAP_EPOCHS     | not yet |
| RA_CAP_HUGEPAGES  | not yet |
