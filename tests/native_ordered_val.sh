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
run_positive ordered 'fnc bump(int q):int { return q+1; } pub fnc main():int { if false then return 1; fi val q = 40; val r = bump(q); val t = bump(r); return t; }'
run_positive nested 'pub fnc main():int { if true then val q = 41; val yes = q eq 41; if yes then return q+1; fi fi return 1; }'
run_positive immutable_call 'fnc answer():int { return 42; } pub fnc main():int { if false then return 1; fi val result = answer(); return result; }'
reject immutable 'pub fnc main():int { if false then return 1; fi val q = 1; set q <- 42; return q; }'
reject unknown 'pub fnc main():int { if false then return 1; fi val q = missing; return q; }'
reject array_alias 'pub fnc main():int { if true then val Array<int> a = new Array<int>(); val alias = a; return alias; fi return 42; }'
reject array_alias_nested 'pub fnc main():int { if true then val Array<int> a = new Array<int>(); if true then val alias = a; return alias; fi fi return 42; }'
reject sum_handle 'pub fnc main():int { if true then val q = Some(42); return q; fi return 1; }'
test "$positive" = 6
test "$negative" = 5
echo "NATIVE_ORDERED_VAL_PASS native=$positive no_ir_negatives=$negative"
