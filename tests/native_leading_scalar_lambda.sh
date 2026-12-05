#!/usr/bin/env bash
set -euo pipefail
compiler=$1
clang=$2
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
pass=0
reject=0
positive() {
  local id=$1 body=$2 code
  printf 'pub fnc main(): int { %s }\n' "$body" > "$work/$id.atto"
  "$compiler" "$work/$id.atto" > "$work/$id.ll"
  grep -E 'define (internal|private) i64 @"?\$atto_leading_scalar\$0' "$work/$id.ll"
  if grep -E '@(malloc|calloc|realloc|GC_malloc|llvm.gcroot)\b' "$work/$id.ll"; then exit 1; fi
  for opt in 0 2; do
    "$clang" "-O$opt" -x ir "$work/$id.ll" -o "$work/$id-$opt"
    code=0
    "$work/$id-$opt" || code=$?
    test "$code" -eq 42
    pass=$((pass+1))
  done
}
negative() {
  local id=$1 body=$2
  printf 'pub fnc main(): int { %s }\n' "$body" > "$work/$id.atto"
  if "$compiler" "$work/$id.atto" > "$work/$id.ll" 2> "$work/$id.err"; then exit 1; fi
  test ! -s "$work/$id.ll"
  test -s "$work/$id.err"
  reject=$((reject+1))
}
positive angle 'const f = <int> |int x| -> x*2; return f(21);'
positive bullet 'const f = int • |x: int| -> x*2; return f(21);'
positive nullary 'const f = <int> || -> 42; return f();'
positive block 'const f = int • |int x| -> { return x*2; }; return f(21);'
positive capture 'const offset = 2; const f = <int> |int x| -> x+offset; return f(40);'
positive shadow 'const x = 99; const f = int • |int x| -> x+2; return f(40);'
negative unknown 'const f = <int> |int x| -> x+offset; return f(40);'
negative mutable 'let offset = 2; const f = <int> |int x| -> x+offset; return f(40);'
negative duplicate 'const f = int • |int x| : int -> x; return f(42);'
negative wrong 'const f = <bool> |int x| -> x; return f(42);'
negative arity 'const f = <int> |int x| -> x; return f();'
negative escape 'const f = <int> |int x| -> x; return f;'
positive repeated_angle 'const f = <int> |int x| -> x*2; return f(10)+f(11);'
positive repeated_bullet 'const f = int • |int x| -> x*2; return f(10)+f(11);'
positive computed 'const f = <int> |int x,int y| -> x-y; return f(3*7,1+3)+f(30,5);'
positive grouped 'const f = int • |int x| -> x; return f(100)-(f(70)-f(12));'
negative wrong_second_arity 'const f = <int> |int x| -> x; return f(1)+f();'
negative wrong_second_target 'const f = int • |int x| -> x; return f(1)+g(41);'
positive nested 'const offset = 2; const f = <int> |int x| -> x+offset; return f(f(38));'
positive nested_bullet 'const offset = 2; const f = int • |int x| -> x+offset; return f(f(18))+f(18);'
positive nested_order 'const f = <int> |int x,int y| -> x-y; return f(f(50,3),5);'
positive nested_arithmetic 'const f = <int> |int x| -> x+1; return f(f(4*10-1));'
positive negative_min 'const f = <int> |int x| -> x-x+42; return f(f(-9223372036854775808));'
negative nested_unknown 'const f = <int> |int x| -> x; return f(other(42));'
negative nested_arity 'const f = <int> |int x| -> x; return f(f());'
negative nested_capture 'const offset = 2; const f = <int> |int x| -> x; return f(f(offset));'
deep=$(printf 'f(%.0s' {1..18})42$(printf ')%.0s' {1..18})
negative nested_depth "const f = <int> |int x| -> x; return $deep;"
echo "NATIVE_LEADING_SCALAR_PASS guests=$pass rejected=$reject"
test "$pass" -eq 30
test "$reject" -eq 12
