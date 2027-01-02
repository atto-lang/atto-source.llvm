#!/usr/bin/env bash
set -euo pipefail
test "$(git hash-object tests/fixtures/philox-cursor-normal.atto)" = 34baaa6132cf3708eb8403e70c006f52450d61a6
test "$(git hash-object tests/fixtures/philox-cursor-carry.atto)" = bd4435cc0eca0ee964c0bd4ac2b64dda2d295e0b
test "$(git hash-object tests/fixtures/philox-cursor-terminal.atto)" = 3e41737563409f86c46977faec8617e3a8ca2462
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
