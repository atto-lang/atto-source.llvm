#!/usr/bin/env bash
# Production compiler -> IR -> machine code. Narrow typed direct-call profile.
set -euo pipefail
compiler=$1
clang=$2
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
ulimit -c 0 || true
ok=0
reject=0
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
negative capture '(|int x| -> x + outside)(40)'
negative duplicate '(|int x, int x| -> x)(1,2)'
negative missing '(|int x, int y| -> x+y)(42)'
negative extra '(|int x| -> x)(42,0)'
negative quoted '(|int x| -> "x")(42)'
negative wrong_type '(|x: bool| -> x)(42)'
negative wrong_arg '(|int x| -> x)(true)'
negative stored '(|int x| -> x)'
negative effect '(|int x| -> x + foo())(42)'
negative computed_arg '(|int x| -> x)(40+2)'
negative wrong_result '(|int x| : bool -> x)(42)'
test "$ok" -eq 22
test "$reject" -eq 11
echo "NATIVE_CLOSED_TYPED_CALLABLE guest_runs=$ok rejections=$reject"
