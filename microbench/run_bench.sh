#!/usr/bin/env bash
# Build the allocator with -O2 and run the micro-benchmarks against it and glibc malloc.
#   microbench/run_bench.sh            benchmark src/region_alloc.c, then malloc
#   microbench/run_bench.sh other.c    benchmark another implementation (e.g. an old version)
# Works on x86-64 and ARM64 Linux.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SRC="${1:-$ROOT/src/region_alloc.c}"
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT
CC="${CC:-gcc}"
FLAGS="-std=c11 -O2 -march=native -I$ROOT/arenix/include"
$CC $FLAGS -c "$SRC" -o "$OUT/ra.o"
$CC $FLAGS "$ROOT/microbench/bench.c" "$OUT/ra.o" -o "$OUT/bench"
"$OUT/bench"
[[ -n "${1:-}" ]] || "$OUT/bench" malloc
