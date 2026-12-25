#!/usr/bin/env bash
# Compiled-guest gate for the SHARED stdlib module
# atto-common-source stdlib/core/shard_route.atto (actor-per-key shard index).
#
# Required environment:
#   ATTOLANG_LLVMC (or ORESLANG_LLVMC)  built oreslang-llvmc
#   ATTO_COMMON_SOURCE                  atto-common-source checkout
# Optional: CLANG (IR -> object), CC (harness; default /usr/bin/clang on macOS).
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
llvmc="${ATTOLANG_LLVMC:-${ORESLANG_LLVMC:?set ATTOLANG_LLVMC to the built oreslang-llvmc}}"
common="${ATTO_COMMON_SOURCE:?set ATTO_COMMON_SOURCE to an atto-common-source checkout}"
clang="${CLANG:-clang}"
if [ "$(uname)" = Darwin ]; then cc="${CC:-/usr/bin/clang}"; else cc="${CC:-cc}"; fi
shared="$common/stdlib/core/shard_route.atto"
vectors_json="$common/contracts/v1/actor-shard/shard-index-vectors-v1.json"
expect_sha=f67062a5c35f230aae42750acfcf5f264fec131d8fd160b05bab2a7ae9e926fd
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

test "$(shasum -a 256 "$vectors_json" | cut -d' ' -f1)" = "$expect_sha"
jq -r '.counts as $c | .vectors[] | . as $v | range(0; $c | length) as $k
       | "\($c[$k]) \($v.sha256) \($v.indices[$k])"' "$vectors_json" >"$work/vectors.tsv"
test "$(wc -l <"$work/vectors.tsv" | tr -d ' ')" = 156

"$llvmc" --target=host "$shared" >"$work/shard_route.ll"
# The module must reduce without dividing by the shard count: after -O2
# constant propagation no division or remainder may have a register divisor.
"$clang" -O2 -Wno-override-module -S -emit-llvm -x ir "$work/shard_route.ll" -o "$work/shard_route-O2.ll"
if grep -Eq '(s|u)(div|rem) i64 [^,]+, %' "$work/shard_route-O2.ll"; then
  echo "ATTO_STDLIB_SHARD_ROUTE_FAIL variable divisor in emitted IR" >&2; exit 1
fi
for opt in 0 2; do
  "$clang" -O"$opt" -Wno-override-module -c -x ir "$work/shard_route.ll" -o "$work/shard_route-O$opt.o"
  "$cc" -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -std=c11 \
    "$work/shard_route-O$opt.o" "$root/tests/atto_stdlib_shard_route_guest.c" -o "$work/guest-O$opt"
  ASAN_OPTIONS=halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
    "$work/guest-O$opt" "$work/vectors.tsv" | tee "$work/out-O$opt"
  grep -q '^ATTO_STDLIB_SHARD_ROUTE_GUEST_PASS ' "$work/out-O$opt"
done
echo "ATTO_STDLIB_SHARD_ROUTE_SHARED_SOURCE sha256=$(shasum -a 256 "$shared" | cut -d' ' -f1)"
echo "ATTO_STDLIB_SHARD_ROUTE_V1_GATE_PASS opt=0,2 sanitizers=asan,ubsan vectors=156"
