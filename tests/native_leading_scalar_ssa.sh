#!/usr/bin/env bash
set -euo pipefail
compiler=$(realpath "$1")
clang=$(command -v "$2")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
ulimit -c 0
cases=0
run(){
 local id=$1 expected=$2 body=$3
 printf 'pub fnc main(): int { %s }\n' "$body" > "$work/$id.atto"
 "$compiler" --target=host "$work/$id.atto" > "$work/$id.ll"
 python3 - "$work/$id.ll" <<'PY'
import re,sys
s=open(sys.argv[1]).read()
for name in ('__oreslang_guest_main', '"$atto_leading_scalar$0"'):
    m=re.search(r'^define [^\n]*@'+re.escape(name)+r'\([^\n]*\)\s*[^\n]*\{\n(.*?)^}',s,re.M|re.S)
    assert m, name
    assert not re.search(r'\b(?:alloca|load|store)\b',m[1]),m[0]
PY
 for opt in 0 2; do
  "$clang" -O"$opt" -x ir "$work/$id.ll" -o "$work/$id"
  python3 - "$work/$id" "$expected" <<'PY'
import subprocess,sys,signal
r=subprocess.run([sys.argv[1]],capture_output=True,timeout=10)
assert r.stdout==b'' and r.stderr==b'',r
assert r.returncode==(-signal.SIGILL if sys.argv[2]=='trap' else int(sys.argv[2])),r
PY
  cases=$((cases+1))
 done
}
run angle 42 'const offset = 2; const f = <int> |int x| -> x+offset; return f(f(38));'
run bullet 42 'const offset = 2; const f = int • |int x| -> x+offset; return f(f(38));'
run order 42 'const f = <int> |int x,int y| -> x-y; return f(f(50,3),5);'
run repeated 42 'const f = int • |int x| -> x*2; return f(10)+f(11);'
run inner trap 'const f = <int> |int x| -> x+1; return f(f(9223372036854775807));'
run outer trap 'const f = int • |int x| -> x+1; return f(f(9223372036854775806));'
run unused trap 'const f = <int> |int x,int y| -> x; return f(42,9223372036854775807+1);'
test "$cases" = 14
echo "LLVM_SCALAR_SSA_PASS cases=7 executions=$cases"
