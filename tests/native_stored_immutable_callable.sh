#!/usr/bin/env bash
set -euo pipefail
compiler=$1
clang=$2
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
ok=0
reject=0
positive() {
    local id=$1 body=$2 expected=$3 calls=$4 captures=$5 arity=$6 status level
    printf 'pub fnc main(): int { %s }\n' "$body" > "$work/$id.atto"
    "$compiler" "$work/$id.atto" > "$work/$id.ll" 2> "$work/$id.err"
    test -s "$work/$id.ll"
    test ! -s "$work/$id.err"
    PYTHONOPTIMIZE=0 python3 - "$work/$id.ll" "$calls" "$captures" "$arity" <<'PY'
import re, sys
ir = open(sys.argv[1], encoding='utf-8').read()
calls, captures, arity = map(int, sys.argv[2:])
sym = r'(?:"\$atto_stored_scalar\$0"|\$atto_stored_scalar\$0)'
defs = re.findall(r'^define (?:internal|private) i64 @'+sym+r'\(([^\n]*)\)(?: !atto\.source\.routine_id\.v1 ![0-9]+)? \{$', ir, re.M)
assert len(defs) == 1, 'one private stored helper required'
params = defs[0].split(', ')
assert len(params) == arity+captures and all(re.fullmatch(r'i64 %[A-Za-z0-9$._-]+',p) for p in params), 'scalar-only ABI'
guest = re.findall(r'^define (?:internal |dso_local )?i64 @__oreslang_guest_main\(\)(?: !atto\.source\.routine_id\.v1 ![0-9]+)? \{\n(.*?)^\}', ir, re.M|re.S)
assert len(guest) == 1
guest = guest[0]
invocations = list(re.finditer(r'^\s*%[A-Za-z0-9$._-]+ = call i64 @'+sym+r'\(([^\n]*)\)$', guest, re.M))
assert len(invocations) == calls, 'wrong number of direct invocations'
for i in range(captures):
    slot = r'%"?\$atto_snapshot\$'+str(i)+r'\.stack\.owned"?'
    stores = list(re.finditer(r'^\s*store i64 [^,]+, (?:ptr|i64\*) '+slot+r'(?:, align [0-9]+)?$',guest,re.M))
    assert len(stores)==1 and stores[0].start()<invocations[0].start(), 'snapshot must be stored once before first call'
    for invocation in invocations:
        operand = invocation.group(1).split(', ')[i]
        value = re.fullmatch(r'i64 (%[A-Za-z0-9$._-]+)', operand)
        assert value, 'capture is not a scalar SSA'
        loads = list(re.finditer(r'^\s*'+re.escape(value.group(1))+r' = load i64, (?:ptr|i64\*) '+slot+r'(?:, align [0-9]+)?$',guest,re.M))
        assert len(loads)==1 and stores[0].end()<loads[0].start()<invocation.start(), 'capture does not come from definition snapshot'
assert not re.search(r'@(?:malloc|calloc|realloc|aligned_alloc|posix_memalign|GC_malloc|llvm\.gcroot)\b',ir), 'allocator/GC symbol'
PY
    for level in 0 2; do
        "$clang" "-O$level" -x ir "$work/$id.ll" -o "$work/$id-$level"
        status=0
        "$work/$id-$level" > "$work/stdout" 2> "$work/stderr" || status=$?
        test "$status" -eq "$expected"
        test ! -s "$work/stdout"
        test ! -s "$work/stderr"
        ok=$((ok+1))
    done
}
negative() {
    local id=$1 body=$2
    printf 'pub fnc main(): int { %s }\n' "$body" > "$work/$id.atto"
    if "$compiler" "$work/$id.atto" > "$work/$id.ll" 2> "$work/$id.err"; then
        echo "unexpected compiler success: $id" >&2; exit 1
    fi
    test ! -s "$work/$id.ll"
    test -s "$work/$id.err"
    reject=$((reject+1))
}
positive repeat 'const int offset = 10; val f = |int x| -> x+offset; return f(1)+f(21);' 42 2 1 1
positive noncommutative 'const int a = 20; const int b = 3; val f = |int x| -> b-a+x; return f(34)-f(17);' 17 2 2 1
positive computed 'const int offset = 10; val f = |int x| -> x+offset; return f(4*8);' 42 1 1 1
positive shadow 'const int x = 99; val f = |int x| -> x+1; return f(19)+f(21);' 42 2 0 1
positive boundary 'const int offset = 9223372036854775807; val f = |int x| -> offset-x; return f(9223372036854775796);' 11 1 1 1
positive two_args 'const int offset = 3; val f = |int x,int y| -> x-y+offset; return f(3*7,1+3)+f(20,1);' 42 2 1 2
positive chained 'const int a = 10; const int b = a+2; val f = |int x| -> b+x; return f(30);' 42 1 1 1
positive closed 'val f = |int x| -> x*2; return f(10)+f(11);' 42 2 0 1
negative mutable 'let int offset = 10; val f = |int x| -> x+offset; return f(32);'
negative escape 'const int offset = 10; val f = |int x| -> x+offset; return f;'
negative unused 'val f = |int x| -> x; return 42;'
negative intervening 'const int offset = 10; val f = |int x| -> x+offset; const int later = 32; return f(later);'
negative nested 'val f = |int x| -> x; return f(f(42));'
negative wrong_arity 'val f = |int x,int y| -> x+y; return f(42);'
negative duplicate 'const int f = 10; val f = |int x| -> x; return f(42);'
negative const_callable 'const int offset = 10; const f = |int x| -> x+offset; return f(32);'
test "$ok" -eq 16
test "$reject" -eq 8
echo "NATIVE_STORED_IMMUTABLE_CALLABLE guest_runs=$ok rejections=$reject"
