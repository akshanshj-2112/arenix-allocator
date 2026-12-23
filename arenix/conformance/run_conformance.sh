#!/usr/bin/env bash
# run_conformance.sh - build your allocator and run the conformance tests.
#
#   conformance/run_conformance.sh <submission_dir> [-- <ra_test options>]
#
# <submission_dir> must contain a CMakeLists.txt defining a STATIC library target
# named "region_alloc" (see API_SPEC.md, section 12).
#
# Your allocator is built and tested twice:
#   release : -O2, with malloc/syscall counting (hygiene and leak tests run)
#   asan    : AddressSanitizer + UndefinedBehaviorSanitizer
# A submission is conformant when both builds report 0 failed tests.
#
# Options after "--" go to the test binary, for example:
#   conformance/run_conformance.sh my_allocator -- --only T09,T10 --seed 42
#
# Environment: CC / CXX to choose compilers (default: clang, falling back to
# gcc if clang's sanitizer runtime is missing); WORK_DIR for build output
# (default: ./conformance_build).
set -uo pipefail

KIT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TEAM_DIR="${1:?usage: run_conformance.sh <submission_dir> [-- <ra_test options>]}"
shift
[[ "${1:-}" == "--" ]] && shift
TEST_ARGS=("$@")
[[ -f "$TEAM_DIR/CMakeLists.txt" ]] || { echo "error: $TEAM_DIR/CMakeLists.txt not found"; exit 2; }
TEAM_DIR="$(cd "$TEAM_DIR" && pwd)"
WORK="${WORK_DIR:-$PWD/conformance_build}"
mkdir -p "$WORK"
WORK="$(cd "$WORK" && pwd)"

if [[ -z "${CC:-}" ]]; then
  probe="$(mktemp -d)"
  echo 'int main(void){return 0;}' > "$probe/p.c"
  if clang -fsanitize=address,undefined "$probe/p.c" -o "$probe/p" >/dev/null 2>&1; then
    CC=clang; CXX="${CXX:-clang++}"
  else
    echo "note: clang sanitizer runtime not found, using gcc/g++"
    CC=gcc; CXX="${CXX:-g++}"
  fi
  rm -rf "$probe"
fi
CXX="${CXX:-c++}"
JOBS="$(nproc 2>/dev/null || echo 2)"

declare -A VFLAGS=(
  [release]="-O2 -g -march=native"
  [asan]="-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=undefined"
)
declare -A VDEFS=([release]="-DRA_HOOKS" [asan]="-DRA_SANITIZER")
declare -A VLINK=([release]="" [asan]="-fsanitize=address,undefined")

overall=0
for v in release asan; do
  echo
  echo "=============== $v build ==============="
  bdir="$WORK/$v"
  rm -rf "$bdir"
  mkdir -p "$bdir"
  if ! cmake -S "$TEAM_DIR" -B "$bdir/lib" -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_C_COMPILER="$CC" -DCMAKE_CXX_COMPILER="$CXX" \
        -DCMAKE_C_FLAGS="${VFLAGS[$v]}" -DCMAKE_CXX_FLAGS="${VFLAGS[$v]}" \
        -DCMAKE_C_FLAGS_RELEASE="" -DCMAKE_CXX_FLAGS_RELEASE="" \
        -DCMAKE_EXE_LINKER_FLAGS="${VLINK[$v]}" -DCMAKE_SHARED_LINKER_FLAGS="${VLINK[$v]}" \
        -DRA_INCLUDE_DIR="$KIT/include" > "$bdir/build.log" 2>&1 \
     || ! cmake --build "$bdir/lib" -j "$JOBS" >> "$bdir/build.log" 2>&1; then
    echo "BUILD FAILED. Last lines of $bdir/build.log:"
    tail -n 25 "$bdir/build.log"
    overall=1
    continue
  fi
  lib="$(find "$bdir/lib" -name 'libregion_alloc.a' | head -n 1)"
  if [[ -z "$lib" ]]; then
    echo "BUILD FAILED: no libregion_alloc.a (the target must be STATIC and named region_alloc)"
    overall=1
    continue
  fi
  objs=("$bdir/ra_test.o")
  $CC -std=c11 ${VFLAGS[$v]} ${VDEFS[$v]} -I"$KIT/include" -I"$KIT/conformance" \
      -c "$KIT/conformance/ra_test.c" -o "$bdir/ra_test.o" || { overall=1; continue; }
  if [[ "$v" == "release" ]]; then
    $CC -std=c11 ${VFLAGS[$v]} -DRA_HOOKS -I"$KIT/conformance" \
        -c "$KIT/conformance/ra_hooks.c" -o "$bdir/ra_hooks.o" || { overall=1; continue; }
    objs+=("$bdir/ra_hooks.o")
  fi
  if ! $CXX ${VLINK[$v]} -o "$bdir/ra_test" "${objs[@]}" "$lib" -lpthread -ldl -lm >> "$bdir/build.log" 2>&1; then
    echo "LINK FAILED (missing or misnamed API functions?). Last lines of $bdir/build.log:"
    tail -n 25 "$bdir/build.log"
    overall=1
    continue
  fi
  ASAN_OPTIONS="detect_leaks=0:abort_on_error=1:allocator_may_return_null=1" \
  UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
    "$bdir/ra_test" --build "$v" "${TEST_ARGS[@]}"
  [[ $? -eq 0 ]] || overall=1
done

echo
if [[ $overall -eq 0 ]]; then
  echo "RESULT: CONFORMANT (both builds passed)"
else
  echo "RESULT: NOT CONFORMANT (see failures above; build output in $WORK)"
fi
exit $overall
