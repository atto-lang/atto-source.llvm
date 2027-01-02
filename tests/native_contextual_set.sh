#!/usr/bin/env bash
set -euo pipefail
[[ $# = 2 ]]
compiler="$(realpath "$1")"
clang="$2"
work="$(mktemp -d)"
trap 'rm -rf -- "$work"' EXIT
positive=0
negative=0
run_positive() {
  local name="$1" source="$2"
  printf '%s\n' "$source" > "$work/$name.atto"
  "$compiler" --target=host "$work/$name.atto" > "$work/$name.ll"
  test -s "$work/$name.ll"
  for opt in 0 2; do
    rm -f "$work/guest"
    "$clang" "-O$opt" -x ir "$work/$name.ll" -o "$work/guest"
    local status=0
    timeout 10s "$work/guest" > "$work/stdout" 2> "$work/stderr" || status=$?
    test "$status" = 42
    test ! -s "$work/stdout"
    test ! -s "$work/stderr"
    positive=$((positive+1))
  done
}
reject() {
  local name="$1" source="$2" status=0
  printf '%s\n' "$source" > "$work/$name.atto"
  "$compiler" --target=host "$work/$name.atto" > "$work/$name.ll" 2> "$work/$name.err" || status=$?
  test "$status" = 1
  test ! -s "$work/$name.ll"
  test -s "$work/$name.err"
  negative=$((negative+1))
}
run_positive root 'pub fnc main(): int { let int q = 1; set q <- q + 41; return q; }'
run_positive conditional 'fnc update(int n): int { let int q = 1; if n eq 1 do set q <- q + 40; fi if n eq 0 do set q <- q + 100; fi return q; } pub fnc main(): int { if update(1) neq 41 do return 1; fi if update(0) neq 101 do return 2; fi if update(2) neq 1 do return 3; fi return 42; }'
run_positive nested 'pub fnc main(): int { let int q = 1; if true do if true do set q <- q + 41; fi else set q <- 9; fi return q; }'
run_positive branchlocal 'pub fnc main(): int { if true do let int q = 1; set q <- q + 41; return q; fi return 1; }'
run_positive contextual 'fnc set(int x): int { return x + 1; } pub fnc main(): int { let int q = 40; set q <- set(q); return set(q); }'
reject immutable 'pub fnc main(): int { const q = 1; set q <- 2; return 42; }'
reject unknown 'pub fnc main(): int { set q <- 2; return 42; }'
reject mismatch 'pub fnc main(): int { let int q = 1; set q <- true; return 42; }'
reject chain 'pub fnc main(): int { let int q = 1; let int r = 2; set q <- r <- 3; return 42; }'
reject branchimmutable 'pub fnc main(): int { const q = 1; if true do set q <- 2; fi return 42; }'
reject branchunknown 'pub fnc main(): int { if true do set q <- 2; fi return 42; }'
run_positive literal 'pub fnc main(): int { let int q = 1; set q <- 42; return q; }'
# An int is copied, so `r` keeps its value.
run_positive transfer 'pub fnc main(): int { let int q = 1; let int r = 21; set q <- r; return q + r; }'
test "$positive" = 14
test "$negative" = 6
echo "NATIVE_CONTEXTUAL_SET_PASS native=$positive no_ir_negatives=$negative"
