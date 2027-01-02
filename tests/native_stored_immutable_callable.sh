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
    node --input-type=module - "$work/$id.ll" "$calls" "$captures" "$arity" <<'JS'
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
const [path,...counts]=process.argv.slice(2);
const [calls,captures,arity]=counts.map(Number);
const ir=readFileSync(path,'utf8');
// Leading-result consts over plain integer literals use the compiler's
// existing leading-scalar lane, which passes captured literals directly.
const leading=ir.includes('$atto_leading_scalar$0');
const lane=leading?'atto_leading_scalar':'atto_stored_scalar';
const sym='(?:"\\$'+lane+'\\$0"|\\$'+lane+'\\$0)';
const defs=[...ir.matchAll(new RegExp('^define (?:internal|private) i64 @'+sym+'\\(([^\\n]*)\\)(?: !atto\\.source\\.routine_id\\.v1 ![0-9]+)? \\{$','gm'))];
assert.equal(defs.length,1);
const params=defs[0][1]?defs[0][1].split(', '):[];
assert.equal(params.length,arity+captures);
assert.ok(params.every(p=>/^i64 %[A-Za-z0-9$._-]+$/.test(p)));
const guests=[...ir.matchAll(/^define (?:internal |dso_local )?i64 @__oreslang_guest_main\(\)(?: !atto\.source\.routine_id\.v1 ![0-9]+)? \{\n([\s\S]*?)^\}/gm)];
assert.equal(guests.length,1);
const guest=guests[0][1];
const invocations=[...guest.matchAll(new RegExp('^\\s*%[A-Za-z0-9$._-]+ = call i64 @'+sym+'\\(([^\\n]*)\\)$','gm'))];
assert.equal(invocations.length,calls);
for(const invocation of invocations){const operands=invocation[1]?invocation[1].split(', '):[];assert.equal(operands.length,arity+captures);}
if(leading)assert.ok(!ir.includes('$atto_snapshot_'));
else for(let i=0;i<captures;i++){
  const slot='%"?\\$atto_snapshot_'+i+'\\.stack\\.owned"?';
  const stores=[...guest.matchAll(new RegExp('^\\s*store i64 [^,]+, (?:ptr|i64\\*) '+slot+'(?:, align [0-9]+)?$','gm'))];
  assert.equal(stores.length,1); assert.ok(stores[0].index<invocations[0].index);
  for(const invocation of invocations){
    const operand=invocation[1].split(', ')[i];
    const value=/^i64 (%(?:[A-Za-z0-9$._-]+|"[A-Za-z0-9$._-]+"))$/.exec(operand);assert.ok(value,operand);
    const loads=[...guest.matchAll(new RegExp('^\\s*(%(?:[A-Za-z0-9$._-]+|"[A-Za-z0-9$._-]+")) = load i64, (?:ptr|i64\\*) '+slot+'(?:, align [0-9]+)?$','gm'))].filter(m=>m[1]===value[1]);
    assert.equal(loads.length,1);assert.ok(stores[0].index+stores[0][0].length<loads[0].index&&loads[0].index<invocation.index);
  }
}
assert.ok(!/@(?:malloc|calloc|realloc|aligned_alloc|posix_memalign|GC_malloc|llvm\.gcroot)\b/.test(ir));
JS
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
positive prefix_angle 'const f = <int> |int x| -> x * 2; return f(21);' 42 1 0 1
positive prefix_bullet 'const f = int • |int x| -> x * 2; return f(13);' 26 1 0 1
positive prefix_repeat 'const f = <int> |x: int| -> x * 2; return f(10)+f(11);' 42 2 0 1
positive prefix_block 'const f = int • |int x| -> { return x*2; }; return f(9);' 18 1 0 1
positive prefix_nullary 'const f = <int> || -> 31; return f();' 31 1 0 0
positive prefix_bullet_nullary 'const f = int • || -> 19; return f();' 19 1 0 0
positive prefix_capture 'const int offset = 10; const f = <int> |int x| -> x+offset; return f(32);' 42 1 1 1
positive prefix_capture_inferred 'const offset = 2; const f = <int> |int x| -> x+offset; return f(40);' 42 1 1 1
positive bullet_capture_inferred 'const offset = 2; const f = int • |int x| -> x+offset; return f(40);' 42 1 1 1
positive prefix_capture_repeat 'const int a = 10; const int b = a+2; const f = int • |int x| -> x+b; return f(10)+f(8);' 42 2 1 1
positive prefix_capture_order 'const int a = 20; const int b = 3; const f = <int> |int x| -> b-a+x; return f(59);' 42 1 2 1
positive prefix_capture_shadow 'const int x = 99; const f = int • |int x| -> x+1; return f(41);' 42 1 0 1
negative prefix_capture_mutable 'let int offset = 10; const f = <int> |int x| -> x+offset; return f(32);'
negative bullet_capture_mutable 'val int offset = 10; const f = int • |int x| -> x+offset; return f(32);'
negative prefix_capture_unknown 'const int offset = 10; const f = <int> |int x| -> x+unknown; return f(32);'
negative prefix_capture_escape 'const int offset = 10; const f = <int> |int x| -> x+offset; return f;'
negative prefix_wrong_result 'const f = <bool> |int x| -> x; return f(42);'
negative prefix_wrong_arg 'const f = int • |int x| -> x; return f(true);'
negative prefix_duplicate 'const f = <int> |int x| : int -> x; return f(42);'
negative prefix_tail_duplicate 'const f = int • |int x| -> x as <int>; return f(42);'
negative prefix_escape 'const f = int • |int x| -> x; return f;'
negative prefix_nullary_arity 'const f = <int> || -> 42; return f(1);'
negative prefix_mutable 'let f = int • |int x| -> x; return f(42);'
test "$ok" -eq 40
negative forged_snapshot 'const int $atto_snapshot_0 = 10; val f = |int x| -> x+$atto_snapshot_0; return f(32);'
negative forged_projection 'const int offset = 10; val f = |int x| -> x+offset; return f($atto_snapshot_0);'
test "$reject" -eq 21
echo "NATIVE_STORED_IMMUTABLE_CALLABLE guest_runs=$ok rejections=$reject"
