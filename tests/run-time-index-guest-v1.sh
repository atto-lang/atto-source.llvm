#!/usr/bin/env bash
set -euo pipefail
test "$(git hash-object --no-filters tests/fixtures/time-index-guest-v1/kernels.atto)" = "7bacc0c0bfa3667dde8c073067cd9400cbb340c8"
test "$(git hash-object --no-filters tests/fixtures/time-index-guest-v1/main-suffix.atto)" = "dcd95c1032fc3fe54feb5d5e618af100411bf989"
work="$(mktemp -d)"
trap 'rm -rf -- "$work"' EXIT
cat tests/fixtures/time-index-guest-v1/kernels.atto tests/fixtures/time-index-guest-v1/main-suffix.atto > "$work/guest.atto"
cmake -S . -B "$work/build" -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON
cmake --build "$work/build" --parallel 2 --target oreslang-llvmc
"$work/build/oreslang-llvmc" "$work/guest.atto" > "$work/guest.ll"
test -s "$work/guest.ll"
for opt in 0 2; do
  clang -O"$opt" -Wno-override-module -x ir "$work/guest.ll" -o "$work/guest-$opt"
  rc=0; timeout 20 "$work/guest-$opt" || rc=$?
  test "$rc" = 42
done
echo 'ATTO_TIME_INDEX_GUEST_PASS cases=32 backend=llvm-native-O0-O2'
