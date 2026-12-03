#!/usr/bin/env bash
# Actual Atto source -> LLVM IR -> linked executable. No host substitution.
set -euo pipefail
compiler=$1
clang=$2
validator="$(dirname -- "$0")/closed_scalar_llvm_translation_validator.mjs"
command -v node >/dev/null
node "$validator"
call_validator="$(dirname -- "$0")/closed_scalar_llvm_call_boundary_validator.mjs"
node "$call_validator"
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
ulimit -c 0 || true
ok=0
reject=0
positive() {
    local id=$1 expression=$2 expected=${3:-42} level status
    printf 'pub fnc main(): int { return %s; }\n' "$expression" > "$work/$id.atto"
    "$compiler" "$work/$id.atto" > "$work/$id.ll" 2> "$work/$id.err"
    test -s "$work/$id.ll"
    test ! -s "$work/$id.err"
    # Require a private callable helper and forbid obvious managed allocation
    # symbols in this scalar IR profile. This is not a complete no-GC audit.
    if [[ $id != control ]]; then grep -F 'atto_closed_nullary' "$work/$id.ll"; fi
    if grep -E '@(malloc|calloc|realloc|aligned_alloc|GC_malloc|llvm\.gcroot)\b' "$work/$id.ll"; then
        echo "unexpected allocator/GC IR: $id" >&2; exit 1
    fi
    # The strict candidate validates seven shared closed scalar helpers
    # before Clang optimization, in addition to native execution.
    local ast=''
    case "$id" in
        zero) ast='["sub",["lit","42"],["lit","42"]]' ;;
        seventeen) ast='["sub",["lit","20"],["lit","3"]]' ;;
        twenty_nine) ast='["add",["lit","3"],["mul",["lit","2"],["lit","13"]]]' ;;
        grouped_precedence) ast='["mul",["add",["lit","3"],["lit","2"]],["lit","13"]]' ;;
        signed_negation) ast='["neg",["neg",["lit","19"]]]' ;;
        nested_subtraction) ast='["sub",["lit","100"],["sub",["lit","70"],["lit","1"]]]' ;;
        maximum_subtraction) ast='["sub",["lit","9223372036854775807"],["lit","9223372036854775796"]]' ;;
    esac
    if [[ -n "$ast" ]]; then
        node "$validator" "$work/$id.ll" '$atto_closed_nullary$0' "$ast"
        node "$call_validator" "$work/$id.ll" '__oreslang_guest_main' '$atto_closed_nullary$0'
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
    local id=$1 source=$2
    printf '%s\n' "$source" > "$work/$id.atto"
    if "$compiler" "$work/$id.atto" > "$work/$id.ll" 2> "$work/$id.err"; then
        echo "unexpected compiler success: $id" >&2; exit 1
    fi
    test ! -s "$work/$id.ll"
    grep -F 'NATIVE_CLOSED_LAMBDA_PROFILE' "$work/$id.err"
    reject=$((reject+1))
}
positive control '6 * 7'
positive arrow '(-> 6 * 7)()'
positive pipes '(|| -> 42)()'
positive colon '(|| : int -> 42)()'
positive fat '(|| => int -> 42)()'
positive grouped_colon '(|| (: int) -> 20 - 3)()' 17
positive grouped_fat '(|| (=> int) -> 3 + 2 * 13)()' 29
positive grouped_colon_block '(|| (: int) -> { return (3 + 2) * 13; })()' 65
positive grouped_fat_block '(|| (=> int) -> { return 42; })()'
positive angle '(-> <int> 42)()'
positive grouped '(-> (int) 42)()'
positive grouping '(-> (40 + 2))()'
positive block '(-> { return 42; })()'
positive legacy '(-> int { return 42; })()'
positive grouped-block '(-> (int) { return 42; })()'
positive pipes-block '(|| { return 42; })()'
positive sibling '(-> 20)() + (-> 22)()'
# Different exit values and noncommutative operations prevent a constant-42
# implementation from satisfying the entire suite.
positive zero '(-> 42 - 42)()' 0
positive seventeen '(-> 20 - 3)()' 17
positive twenty_nine '(-> 3 + 2 * 13)()' 29
positive grouped_precedence '(-> (3 + 2) * 13)()' 65
positive signed_negation '(-> -(-19))()' 19
positive nested_subtraction '(-> 100 - (70 - 1))()' 31
positive maximum_subtraction '(-> 9223372036854775807 - 9223372036854775796)()' 11
# Exit status boundary controls are distinct from raw i64 guest results.
positive status_255 '(-> 255)()' 255
positive status_256 '(-> 256)()' 1
positive status_negative '(-> -1)()' 1
positive status_high32 '(-> 4294967296)()' 1
positive status_max '(-> 9223372036854775807)()' 1
positive status_min '(-> -9223372036854775807 - 1)()' 1
negative capture 'pub fnc main(): int { val x = 42; return (-> x)(); }'
negative arity 'pub fnc main(): int { return (-> 42)(1); }'
negative stored 'pub fnc main(): int { return (-> 42); }'
negative bool 'pub fnc main(): int { return (-> true)(); }'
negative malformed 'pub fnc main(): int { return (-> <bool> 42)(); }'
negative spaced-fat 'pub fnc main(): int { return (|| = > int -> 42)(); }'
negative quoted-type 'pub fnc main(): int { return (|| : "int" -> 42)(); }'
negative quoted-return 'pub fnc main(): int { return (-> { "return" 42; })(); }'
negative newline $'pub fnc main(): int { return (-> (int)\n42)(); }'
negative grouped_empty 'pub fnc main(): int { return (|| (: ) -> 42)(); }'
negative grouped_unclosed 'pub fnc main(): int { return (|| (=> int -> 42)(); }'
negative grouped_spaced_fat 'pub fnc main(): int { return (|| (= > int) -> 42)(); }'
negative grouped_wrong_type 'pub fnc main(): int { return (|| (: bool) -> 42)(); }'
negative grouped_duplicate 'pub fnc main(): int { return (|| (: int) => int -> 42)(); }'
negative grouped_missing_result 'pub fnc main(): int { return (|| (: int) -> { return; })(); }'
positive postfix_expr '(|| -> 20 - 3 as <int>)()' 17
positive postfix_block '(|| -> { return 3 + 2 * 13; } as <int>)()' 29
positive postfix_arrow '(-> (3 + 2) * 13 as <int>)()' 65
negative postfix_type 'pub fnc main(): int { return (|| -> 42 as <bool>)(); }'
negative postfix_duplicate 'pub fnc main(): int { return (|| (: int) -> 42 as <int>)(); }'
negative postfix_legacy_duplicate 'pub fnc main(): int { return (|| -> int { return 42; } as <int>)(); }'
negative postfix_twice 'pub fnc main(): int { return (|| -> 42 as <int> as <int>)(); }'
negative postfix_nested 'pub fnc main(): int { return (|| -> (42 as <int>))(); }'
negative postfix_missing_close 'pub fnc main(): int { return (|| -> 42 as <int)(); }'
test "$ok" -eq 66
test "$reject" -eq 21
echo "NATIVE_CLOSED_NULLARY_CALLABLE guest_runs=$ok rejections=$reject"
