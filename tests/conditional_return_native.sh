#!/usr/bin/env bash
set -euo pipefail
[[ $# = 2 ]]
compiler="$(realpath "$1")"
clang="$2"
tmp="$(mktemp -d)"
trap 'rm -rf -- "$tmp"' EXIT
runs=0
run_guest() {
  run_source "fnc candidate(int x): int { return x+1; } pub fnc main(): int { $1 }" "$2"
}
run_source() {
  printf '%s\n' "$1" > "$tmp/guest.atto"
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
for marker in '^?' 'return?'; do
  run_source "fnc probe(int x): bool { return x eq 42; } fnc chosen(int x): bool { $marker probe(x); return false; } pub fnc main(): int { if chosen(42) then return 42; fi return 1; }" 42
  run_source "fnc probe(int x): bool { return x eq 42; } fnc chosen(int x): bool { $marker probe(x); return true; } pub fnc main(): int { if chosen(0) then return 42; fi return 1; }" 42
done
labels="$(seq -s, 0 63)"
for marker in '^?=' 'return?='; do
  run_source "fnc probe(int x): bool { return x eq 42; } fnc chosen(int x): bool { $marker false probe(x); return true; } pub fnc main(): int { if chosen(0) then return 1; fi return 42; }" 42
  run_source "fnc probe(int x): bool { return x eq 42; } fnc chosen(int x): bool { $marker [false,true] probe(x); return true; } pub fnc main(): int { if chosen(0) then return 1; fi return 42; }" 42
  run_guest "$marker [$labels] candidate(62); return 1;" 63
done
# A simple early-return guard must not be reordered behind a later nested CFG.
for arg in 0 1 2 3; do
  expected=$((40+arg))
  run_source "fnc choose(int x): int { if x eq 0 { return 40; } if x eq 1 { return 41; } if x < 3 { if x eq 2 { return 42; } } return 43; } pub fnc main(): int { return choose($arg); }" "$expected"
done
run_source "fnc choose(int x): int { if x < 2 { return 42; } if x < 3 { if x eq 1 { return 1; } } return 0; } pub fnc main(): int { return choose(1); }" 42
run_source "fnc choose(int x): int { if x eq 1 { return 42; } if x eq 1 then return 1; else return 0; fi } pub fnc main(): int { return choose(1); }" 42
test "$runs" = 64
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
for invalid in "$labels,64" "$labels,0"; do
  printf 'pub fnc main(): int { return?=[%s] 63; return 42; }\n' "$invalid" > "$tmp/invalid.atto"
  status=0
  "$compiler" --target=host "$tmp/invalid.atto" > "$tmp/invalid.ll" 2> "$tmp/invalid.err" || status=$?
  test "$status" != 0
  test ! -s "$tmp/invalid.ll"
  test -s "$tmp/invalid.err"
  negatives=$((negatives+1))
done
for body in '^?=0 false; return true;' 'return?=[false,false] false; return true;' '^? 1; return true;'; do
  printf 'fnc chosen(): bool { %s } pub fnc main(): int { return 42; }\n' "$body" > "$tmp/invalid.atto"
  status=0
  "$compiler" --target=host "$tmp/invalid.atto" > "$tmp/invalid.ll" 2> "$tmp/invalid.err" || status=$?
  test "$status" != 0
  test ! -s "$tmp/invalid.ll"
  test -s "$tmp/invalid.err"
  negatives=$((negatives+1))
done
test "$negatives" = 17
echo "LLVM_CONDITIONAL_RETURN_NATIVE_PASS native=$runs negatives=$negatives"
