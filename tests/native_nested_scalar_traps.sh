#!/usr/bin/env bash
set -euo pipefail
compiler=$(realpath "$1")
clang=$(command -v "$2")
clang=$(realpath "$clang")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
ulimit -c 0
traps=0; values=0
run(){
  local id=$1 expected=$2 body=$3
  printf 'pub fnc main(): int { %s }\n' "$body" > "$work/$id.atto"
  "$compiler" --target=host "$work/$id.atto" > "$work/$id.ll"
  grep -Fq 'define internal i64 @"$atto_leading_scalar$0"' "$work/$id.ll"
  if grep -E '@(malloc|calloc|realloc|GC_malloc|llvm.gcroot)\b' "$work/$id.ll"; then exit 1; fi
  for opt in 0 2; do
    "$clang" "-O$opt" -x ir "$work/$id.ll" -o "$work/$id-$opt"
    python3 - "$work/$id-$opt" "$expected" <<'PY'
import signal,subprocess,sys
r=subprocess.run([sys.argv[1]],capture_output=True,timeout=10)
assert r.stdout == b'', r
assert r.stderr == b'', r
if sys.argv[2]=='trap':
    assert r.returncode == -signal.SIGILL,r
else:
    assert r.returncode == int(sys.argv[2]),r
PY
    if [[ "$expected" == trap ]]; then traps=$((traps+1)); else values=$((values+1)); fi
  done
  echo "LLVM_NESTED_TRAP_CASE_PASS $id $expected"
}
run inner trap 'const f = <int> |int x| -> x+1; return f(f(9223372036854775807));'
run outer trap 'const f = int • |int x| -> x+1; return f(f(9223372036854775806));'
run canceled trap 'const f = <int> |int x| -> x * -1; return f(f(-9223372036854775808));'
run unused trap 'const f = int • |int x,int y| -> x+1; return f(42,f(9223372036854775807,0));'
run control 42 'const f = <int> |int x,int y| -> x; return f(42,f(1,2));'
run right-nested 42 'const f = <int> |int x,int y| -> x-y; return f(50,f(11,3));'
run weighted-right 42 'const f = int • |int x,int y| -> x*2-y; return f(25,f(6,4));'
run both-nested 42 'const f = <int> |int x,int y| -> x-y; return f(f(70,20),f(15,7));'
run shadow-right 42 'const x = 99; const f = <int> |int x,int y| -> x-y; return f(53,f(17,6));'
run right-capture 42 'const bias = 3; const f = int • |int x,int y| -> x-y+bias; return f(f(50,4),10);'
run right-overflow trap 'const f = <int> |int x,int y| -> x-y; return f(42,f(9223372036854775807,-1));'
test "$traps" = 10; test "$values" = 12
echo "LLVM_NESTED_TRAP_PASS traps=$traps values=$values"
