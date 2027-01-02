#!/usr/bin/env bash
set -euo pipefail
test "$(git hash-object --no-filters tests/fixtures/time-index-guest-v1/kernels.atto)" = "f5c9871b811d38220e2128b4958c27866fcc9895"
test "$(git hash-object --no-filters tests/fixtures/time-index-guest-v1/main-suffix.atto)" = "452e9364f8c271a68490177f9d593d6ccb647cfa"
work="$(mktemp -d)"
trap 'rm -rf -- "$work"' EXIT
cat tests/fixtures/time-index-guest-v1/kernels.atto tests/fixtures/time-index-guest-v1/main-suffix.atto > "$work/guest.atto"
cmake -S . -B "$work/build" -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON
cmake --build "$work/build" --parallel 2 --target oreslang-llvmc
"$work/build/oreslang-llvmc" "$work/guest.atto" > "$work/guest.ll"
test -s "$work/guest.ll"
rt=src/main/cpp/oreslang/runtime
for opt in 0 2; do
  clang -O"$opt" -Wno-override-module -x ir "$work/guest.ll" \
    -x c -std=c11 -I src/main/cpp -pthread "$rt/NativeRecordRegion.c" \
    "$rt/NativeStringRegion.c" -o "$work/guest-$opt"
  rc=0; timeout 20 "$work/guest-$opt" || rc=$?
  test "$rc" = 42
done
echo 'ATTO_TIME_INDEX_GUEST_PASS cases=32 backend=llvm-native-O0-O2'
