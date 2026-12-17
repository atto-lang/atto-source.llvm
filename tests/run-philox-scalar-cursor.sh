#!/usr/bin/env bash
set -euo pipefail
test "$(git hash-object tests/fixtures/philox-cursor-normal.atto)" = a194e722b14e6b7d738122571588a362b71823c4
test "$(git hash-object tests/fixtures/philox-cursor-carry.atto)" = bc3142fa5989e7ca29c817a82257bf95979f3a79
test "$(git hash-object tests/fixtures/philox-cursor-terminal.atto)" = 3cedcf82b02fd83858e8a5f4acc4521b997133a4
work="$(mktemp -d "${RUNNER_TEMP:-/tmp}/philox-cursor.XXXXXXXX")"
trap 'rm -rf -- "$work"' EXIT
sudo apt-get update -qq
sudo apt-get install -y --no-install-recommends clang llvm-dev cmake ninja-build rustc nodejs
cmake -G Ninja -S . -B "$work/build" -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON -DLLVM_DIR="$(llvm-config --cmakedir)"
cmake --build "$work/build" --target oreslang-llvmc oreslang-no-gc-ir-audit-build --parallel 2
export ORESLANG_LLVMC="$work/build/oreslang-llvmc"
export ORES_NO_GC_IR_AUDIT="$work/build/oreslang-no-gc-ir-audit"
for level in 0 2; do
  export ORESLANG_LLVM_AOT_OPT_LEVEL="$level"
  for scenario in normal carry terminal; do
    bin="$work/$scenario-O$level"
    bash scripts/compile-aot.sh "tests/fixtures/philox-cursor-$scenario.atto" "$bin"
    test -s "$bin" && test -x "$bin"
    status=0
    timeout 30s "$bin" || status=$?
    test "$status" = 42
    echo "PHILOX_SCALAR_CURSOR_PASS scenario=$scenario O$level"
  done
done
git diff --exit-code HEAD --
echo PHILOX_SCALAR_CURSOR_ALL_PASS words=23 sequences=3
