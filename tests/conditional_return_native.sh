#!/usr/bin/env bash
set -euo pipefail
[[ $# = 2 ]]
compiler="$(realpath "$1")"
clang="$2"
tmp="$(mktemp -d)"
trap 'rm -rf -- "$tmp"' EXIT
runs=0
run_guest() {
  printf 'fnc candidate(int x): int { return x+1; } pub fnc main(): int { %s }\n' "$1" > "$tmp/guest.atto"
  "$compiler" --target=host "$tmp/guest.atto" > "$tmp/guest.ll"
  test -s "$tmp/guest.ll"
  for opt in 0 2; do
    "$clang" "-O$opt" -x ir "$tmp/guest.ll" -o "$tmp/guest"
    status=0
    "$tmp/guest" || status=$?
    test "$status" = "$2"
    runs=$((runs+1))
  done
}
for marker in '^?' 'return?'; do
  run_guest "$marker 0; $marker 42; return 1;" 42
  run_guest "$marker 0; return 42;" 42
  run_guest "$marker candidate(41); return 1;" 42
  run_guest "$marker candidate(-1); return 42;" 42
done
for marker in '^?=' 'return?='; do
  run_guest "$marker 0 42; $marker 0 0; return 1;" 0
  run_guest "$marker [1,42] 7; $marker [1,42] 42; return 1;" 42
  run_guest "$marker [0,42] candidate(41); return 1;" 42
  run_guest "$marker [0,42] candidate(8); return 42;" 42
done
test "$runs" = 32
negatives=0
for body in '^ ? 42; return 1;' 'return ? 42; return 1;' '^? = 42 42; return 1;' '^?=[] 42; return 1;' 'return?=[42,42] 42; return 1;' '^?=[1,true] 42; return 1;' '^?=[1,] 42; return 1;' '^? true; return 1;' '^?=false 0; return 1;' '^? 0;' '^?;' 'return ^? 42;'; do
  printf 'pub fnc main(): int { %s }\n' "$body" > "$tmp/invalid.atto"
  status=0
  "$compiler" --target=host "$tmp/invalid.atto" > "$tmp/invalid.ll" 2> "$tmp/invalid.err" || status=$?
  test "$status" != 0
  test ! -s "$tmp/invalid.ll"
  test -s "$tmp/invalid.err"
  negatives=$((negatives+1))
done
test "$negatives" = 12
echo "LLVM_CONDITIONAL_RETURN_NATIVE_PASS native=$runs negatives=$negatives"
