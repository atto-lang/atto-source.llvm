#!/usr/bin/env bash
# Production compiler -> IR -> machine code. Narrow typed direct-call profile.
set -euo pipefail
compiler=$1
clang=$2
validator="$(dirname -- "$0")/typed_callable_llvm_verifier.mjs"
command -v node >/dev/null
node "$validator"
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
ulimit -c 0 || true
ok=0
reject=0
traps=0
positive() {
    local id=$1 expression=$2 expected=$3 status level
    printf 'pub fnc main(): int { return %s; }\n' "$expression" > "$work/$id.atto"
    "$compiler" "$work/$id.atto" > "$work/$id.ll" 2> "$work/$id.err"
    test -s "$work/$id.ll"
    test ! -s "$work/$id.err"
    grep -F 'atto_closed_typed' "$work/$id.ll"
    if grep -E '@(malloc|calloc|realloc|aligned_alloc|GC_malloc|llvm\.gcroot)\b' "$work/$id.ll"; then
        echo "unexpected allocator/GC IR: $id" >&2; exit 1
    fi
    local params='' args='' ast=''
    case "$id" in
        add) params='["x","y"]'; args='["40","2"]'; ast='["add",["param","x"],["param","y"]]' ;;
        sub) params='["x","y"]'; args='["20","3"]'; ast='["sub",["param","x"],["param","y"]]' ;;
        reverse) params='["x","y"]'; args='["3","20"]'; ast='["sub",["param","y"],["param","x"]]' ;;
        mul) params='["x","y"]'; args='["7","6"]'; ast='["mul",["param","x"],["param","y"]]' ;;
        minzero) params='["x","y"]'; args='["-9223372036854775808","0"]'; ast='["mul",["param","x"],["param","y"]]' ;;
        eight) params='["a","b","c","d","e","f","g","h"]'; args='["1","2","3","4","5","6","9223372036854775807","9223372036854775796"]'; ast='["sub",["param","g"],["param","h"]]' ;;
        prefix_angle) params='["x"]'; args='["21"]'; ast='["mul",["param","x"],["lit","2"]]' ;;
        prefix_bullet) params='["x"]'; args='["13"]'; ast='["mul",["param","x"],["lit","2"]]' ;;
        prefix_name_first) params='["x"]'; args='["20"]'; ast='["sub",["param","x"],["lit","3"]]' ;;
        prefix_block) params='["x"]'; args='["9"]'; ast='["mul",["param","x"],["lit","2"]]' ;;
        prefix_mixed) params='["x","y"]'; args='["20","3"]'; ast='["sub",["param","x"],["param","y"]]' ;;

    esac
    if [[ -n "$ast" ]]; then
        node "$validator" "$work/$id.ll" '$atto_closed_typed$0' '__oreslang_guest_main' "$params" "$args" "$ast"
    fi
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
overflow() {
    local id=$1 expression=$2 level
    printf 'pub fnc main(): int { return %s; }\n' "$expression" > "$work/$id.atto"
    "$compiler" "$work/$id.atto" > "$work/$id.ll" 2> "$work/$id.err"
    test -s "$work/$id.ll"
    test ! -s "$work/$id.err"
    grep -F 'atto_closed_typed' "$work/$id.ll"
    grep -F 'llvm.trap' "$work/$id.ll"
    local params='["x","y"]' args ast
    case "$id" in
        add_overflow) args='["9223372036854775807","1"]'; ast='["add",["param","x"],["param","y"]]' ;;
        sub_underflow) args='["-9223372036854775808","1"]'; ast='["sub",["param","x"],["param","y"]]' ;;
        mul_overflow) args='["9223372036854775807","2"]'; ast='["mul",["param","x"],["param","y"]]' ;;
        neg_overflow) params='["x"]'; args='["-9223372036854775808"]'; ast='["neg",["param","x"]]' ;;
        *) return 1 ;;
    esac
    node "$validator" "$work/$id.ll" '$atto_closed_typed$0' '__oreslang_guest_main' "$params" "$args" "$ast"
    for level in 0 2; do
        "$clang" "-O$level" -x ir "$work/$id.ll" -o "$work/$id-$level"
        node --input-type=module - "$work/$id-$level" <<'JS'
import assert from 'node:assert/strict';
import { spawnSync } from 'node:child_process';
const p = spawnSync(process.argv[2], [], { timeout: 10000 });
assert.ifError(p.error);
assert.equal(p.status, null);
assert.ok(['SIGILL', 'SIGTRAP'].includes(p.signal), String(p.signal));
assert.equal(p.stdout.length, 0);
assert.equal(p.stderr.length, 0);
JS
        traps=$((traps+1))
    done
}
negative() {
    local id=$1 expression=$2
    printf 'pub fnc main(): int { return %s; }\n' "$expression" > "$work/$id.atto"
    if "$compiler" "$work/$id.atto" > "$work/$id.ll" 2> "$work/$id.err"; then
        echo "unexpected compiler success: $id" >&2; exit 1
    fi
    test ! -s "$work/$id.ll"
    grep -F 'NATIVE_TYPED_LAMBDA_PROFILE' "$work/$id.err"
    reject=$((reject+1))
}
positive add '(|int x, int y| -> x + y)(40,2)' 42
positive sub '(|int x, int y| -> x - y)(20,3)' 17
positive reverse '(|int x, int y| -> y - x)(3,20)' 17
positive mul '(|x: int, y: int| : int -> x * y)(7,6)' 42
positive minzero '(|int x, int y| -> x * y)(-9223372036854775808,0)' 0
positive precedence '(|int x, int y, int z| -> x + y * z)(3,2,13)' 29
positive grouping '(|int x, int y, int z| -> (x+y)*z)(3,2,13)' 65
positive block '(|int x| : int -> { return -x; })(-19)' 19
positive assoc '(|int x, int y, int z| -> x-y-z)(100,70,1)' 29
positive grouped_sub '(|int x, int y, int z| -> x-(y-z))(100,70,1)' 31
positive sibling '(|int x| -> x+1)(19)+(|int x| -> x*2)(11)' 42
positive eight '(|int a,int b,int c,int d,int e,int f,int g,int h| -> g-h)(1,2,3,4,5,6,9223372036854775807,9223372036854775796)' 11
overflow add_overflow '(|int x,int y| -> x+y)(9223372036854775807,1)'
overflow sub_underflow '(|int x,int y| -> x-y)(-9223372036854775808,1)'
overflow mul_overflow '(|int x,int y| -> x*y)(9223372036854775807,2)'
overflow neg_overflow '(|int x| -> -x)(-9223372036854775808)'
negative capture '(|int x| -> x + outside)(40)'
negative duplicate '(|int x, int x| -> x)(1,2)'
negative missing '(|int x, int y| -> x+y)(42)'
negative extra '(|int x| -> x)(42,0)'
negative quoted '(|int x| -> "x")(42)'
negative wrong_type '(|x: bool| -> x)(42)'
negative wrong_arg '(|int x| -> x)(true)'
negative stored '(|int x| -> x)'
negative effect '(|int x| -> x + foo())(42)'
positive computed_arg '(|int x| -> x)(40+2)' 42
positive computed_order '(|int x,int y| -> x-y)(3*7,1+3)' 17
positive computed_reverse '(|int x,int y| -> y-x)(1+3,3*7)' 17
positive computed_nested '(|int x,int y| -> x-y)((3+2)*13,2*17)' 31
positive computed_minzero '(|int x,int y| -> x*y)(-9223372036854775807-1,0)' 0
positive computed_signed '(|int x| -> -x)(-(10+9))' 19
negative ambient_arg '(|int x| -> x)(outside)'
negative effect_arg '(|int x| -> x)(foo())'
negative string_arg '(|int x| -> x)("42")'
negative named_arg '(|int x| -> x)(x:42)'
negative wrong_result '(|int x| : bool -> x)(42)'
# Owner-approved prefix result spellings (spec #458). Both use the
# existing native typed helper and checked arithmetic path.
positive prefix_angle '(<int> |int x| -> x*2)(21)' 42
positive prefix_bullet '(int • |int x| -> x*2)(13)' 26
positive prefix_name_first '(<int> |x: int| -> x-3)(20)' 17
positive prefix_block '(int • |int x| -> { return x*2; })(9)' 18
positive prefix_angle_nullary '(<int> || -> 31)()' 31
positive prefix_bullet_nullary '(int • || -> 19)()' 19
positive prefix_mixed '(<int> |int x,y: int| -> x-y)(20,3)' 17
positive prefix_block_nullary '(int • || -> { return 42; })()' 42
negative prefix_result_mismatch '(<bool> |int x| -> x)(42)'
negative prefix_bullet_mismatch '(bool • |int x| -> x)(42)'
negative prefix_body_mismatch '(int • |int x| -> true)(42)'
negative prefix_duplicate '(<int> |int x| : int -> x)(42)'
negative prefix_postfix_duplicate '(int • |int x| -> x as <int>)(42)'
negative prefix_wrong_argument '(<int> |int x| -> x)(true)'
negative prefix_missing_pipe '(int • (int x) -> x)(42)'
negative prefix_missing_arrow '(<int> |int x| x)(42)'
negative prefix_fallthrough '(int • || -> {})()'
negative prefix_nullary_arity '(<int> || -> 42)(1)'
positive prefix_computed_angle '(<int> |int x| -> x*2)(3*7)' 42
positive prefix_computed_bullet '(int • |int x,int y| -> x-y)(3*7,1+3)' 17
test "$ok" -eq 56
test "$traps" -eq 8
negative nine_parameters '(|int a,int b,int c,int d,int e,int f,int g,int h,int i| -> i)(1,2,3,4,5,6,7,8,9)'
test "$reject" -eq 25
echo "NATIVE_CLOSED_TYPED_CALLABLE guest_runs=$ok overflow_traps=$traps rejections=$reject"
