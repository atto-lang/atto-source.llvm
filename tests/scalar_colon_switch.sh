#!/usr/bin/env bash
# Real native compiler -> emitted LLVM IR -> linked executable, not a host model.
set -euo pipefail
compiler=$1
clang=$2
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
ulimit -c 0 || true
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
# The existing auditor screens known tracing-GC constructs; it is not a
# whole-process proof. Require it on both native test platforms.
rustc --edition=2021 -D warnings "$root/scripts/audit_no_gc_ir.rs" -o "$tmp/no-gc-audit"
guard_args=(-x none)
if [[ $(uname -s) == Linux ]]; then
    "$clang" -std=gnu11 -Wall -Wextra -Werror -O2 -c "$root/tests/scalar_switch_alloc_guard.c" -o "$tmp/alloc-guard.o"
    guard_args=(-x none "$tmp/alloc-guard.o" -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=aligned_alloc,--wrap=posix_memalign,--wrap=free)
    # Validate both the clean path and every negative control at both
    # optimization levels, before attributing a guest pass to the guard.
    for level in 0 2; do
        "$clang" -std=gnu11 -Wall -Wextra -Werror -fno-builtin "-O$level" "$root/tests/scalar_switch_alloc_control.c" "${guard_args[@]}" -o "$tmp/guard-control"
        status=0
        "$tmp/guard-control" || status=$?
        test "$status" -eq 42
        for n in 1 2 3 4 5 6; do
            args=()
            for ((i=0; i<n; i++)); do args+=(x); done
            status=0
            "$tmp/guard-control" "${args[@]}" || status=$?
            test "$status" -eq 111
        done
    done
    echo "ALLOCATION_GUARD_CONTROLS=12_FORBIDDEN_CALLS_2_CLEAN"
else
    echo "ALLOCATION_GUARD=NOT_EXECUTED_NON_LINUX; IR_SCREEN_ONLY"
fi
ok=0
reject=0
positive() {
    local name=$1 expected=$2 source=$3 level status
    printf '%s\n' "$source" > "$tmp/$name.atto"
    "$compiler" "$tmp/$name.atto" > "$tmp/$name.ll" 2> "$tmp/$name.err"
    test -s "$tmp/$name.ll"
    test ! -s "$tmp/$name.err"
    "$tmp/no-gc-audit" "$tmp/$name.ll"
    for level in 0 2; do
        "$clang" "-O$level" -x ir "$tmp/$name.ll" "${guard_args[@]}" -o "$tmp/$name-$level"
        status=0
        "$tmp/$name-$level" > "$tmp/stdout" 2> "$tmp/stderr" || status=$?
        test "$status" -eq "$expected"
        test ! -s "$tmp/stdout"
        test ! -s "$tmp/stderr"
        ok=$((ok+1))
    done
    echo "PASS $name"
}
negative() {
    local name=$1 diagnostic=$2 source=$3
    printf '%s\n' "$source" > "$tmp/$name.atto"
    if "$compiler" "$tmp/$name.atto" > "$tmp/$name.ll" 2> "$tmp/$name.err"; then
        echo "unexpected compiler success: $name" >&2; exit 1
    fi
    test ! -s "$tmp/$name.ll"
    if ! grep -F -- "$diagnostic" "$tmp/$name.err"; then
        printf 'wrong diagnostic for %s; expected %s\n' "$name" "$diagnostic" >&2
        cat "$tmp/$name.err" >&2
        exit 1
    fi
    reject=$((reject+1))
}
# Keep binding-arrow receipts separate from the unrelated switch profile.
if [[ ${3:-} == --binding-arrow-only ]]; then
    positive arrow-let 42 'pub fnc main(): int { let a <- 42; return a; }'
    positive arrow-typed 42 'pub fnc main(): int { let int a <- 42; return a; }'
    positive arrow-set 42 'pub fnc main(): int { let a = 0; set a <- 42; return a; }'
    positive arrow-set-expression 42 'pub fnc main(): int { let a = 0; set a <- 21 + 21; return a; }'
    positive arrow-set-read-expression 42 'pub fnc main(): int { let a = 20; set a <- a * 2 + 2; return a; }'
    positive arrow-bool 42 'pub fnc main(): int { let bool a <- true; return a ? 42 : 0; }'
    positive arrow-bool-set 42 'pub fnc main(): int { let bool a <- false; set a <- true; return a ? 42 : 0; }'
    negative arrow-named 'E_OWNERSHIP: native arrow pilot requires intrinsic int or bool literal' 'pub fnc main(): int { let b = 42; let a <- b; return a; }'
    negative arrow-compound 'E_OWNERSHIP: native arrow pilot requires intrinsic int or bool literal' 'pub fnc main(): int { let a <- 21 + 21; return a; }'
    negative arrow-missing "unknown field receiver 'missing'" 'pub fnc main(): int { set missing <- 42; return 0; }'
    negative arrow-immutable 'E_IMMUTABLE_REBIND' 'pub fnc main(): int { const a = 0; set a <- 42; return a; }'
    negative arrow-type 'native scalar assignment' 'pub fnc main(): int { let a = 0; set a <- true; return a; }'
    negative arrow-set-immutable-expression 'E_IMMUTABLE_REBIND' 'pub fnc main(): int { const a = 0; set a <- 21+21; return a; }'
    negative arrow-set-type-expression 'native scalar assignment requires int, got bool' 'pub fnc main(): int { let a = 0; set a <- (1 eq 1); return a; }'
    negative arrow-set-moved-read 'E_MOVED: use of explicitly moved int' 'pub fnc main(): int { let a=20; const b=take! a; set a <- a+22; return b; }'
    positive arrow-scoped 42 'pub fnc main(): int { if true { let int a <- 42; return a; } else { return 0; } return 0; }'
    positive arrow-scoped-set 42 'pub fnc main(): int { if true { let int a <- 0; set a <- 42; return a; } else { return 0; } return 0; }'
    positive arrow-scoped-set-expression 42 'pub fnc main(): int { if true { let int a = 20; set a <- a*2+2; return a; } else { return 0; } return 0; }'
    positive arrow-copy-source 42 'pub fnc main(): int { let int a = 10; let int b = 16; set a <- a + b; return a + b; }'
    positive arrow-checked-division 42 'pub fnc main(): int { let int a = 84; set a <- a / 2; return a; }'
    positive arrow-boolean-expression 42 'pub fnc main(): int { let bool a = false; set a <- !a; return a ? 42 : 0; }'
    positive arrow-scoped-expression 42 'pub fnc main(): int { if true { let int a = 21; set a <- a * 2; return a; } else { return 0; } return 0; }'
    positive arrow-loop 42 'pub fnc main(): int { let int i = 0; loop { if i >= 7 do break; fi set i <- i + 1; } return i * 6; }'
    positive arrow-for-update 42 'pub fnc main(): int { let int n = 0; for (let int i = 0; i < 7; set i <- i + 1) { set n <- n + 6; } return n; }'
    negative arrow-scoped-compound 'E_OWNERSHIP: native arrow pilot requires intrinsic int or bool literal' 'pub fnc main(): int { if true { let int a <- 21 + 21; return a; } else { return 0; } return 0; }'
    positive arrow-call 42 'fnc value(): int { return 42; } pub fnc main(): int { let int a = 0; set a <- value(); return a; }'
    negative arrow-call-type 'native scalar assignment' 'fnc value(): bool { return true; } pub fnc main(): int { let int a = 0; set a <- value(); return a; }'
    negative arrow-call-nominal 'scalar assignment type' 'fnc value(): Option<int> { return Some(1); } pub fnc main(): int { let int a = 0; set a <- value(); return a; }'
    negative arrow-string 'E_OWNERSHIP: native update arrow requires intrinsic int/bool binding' 'pub fnc main(): int { let String a = "text"; set a <- a; return 42; }'
    negative arrow-nominal-source 'E_OWNERSHIP: native update arrow requires intrinsic int/bool binding' 'pub fnc main(): int { let Option<int> a = Some(1); let int b = 0; set b <- a; return b; }'
    negative arrow-nominal-target 'E_OWNERSHIP: native update arrow requires intrinsic int/bool binding' 'pub fnc main(): int { let Option<int> a = Some(1); set a <- 42; return 42; }'
    negative arrow-for-wrong-counter 'native index loop must update its own counter' 'pub fnc main(): int { let int n = 0; for (let int i = 0; i < 7; set n <- n + 1) { } return n; }'
    test "$ok" -eq 34
    test "$reject" -eq 15
    echo "NATIVE_LITERAL_BINDING_ARROW positive_guest_runs=$ok diagnostic_rejections=$reject"
    exit 0
fi
test "$#" -eq 2
for pair in '7 11' '8 11' '4 22' '5 33' '9223372036854775807 33' '-9223372036854775808 22'; do
    read -r v expected <<< "$pair"
    positive "classify-$v" "$expected" "fnc classify(int v): int {
        do switch |v| over
            case 7, 8: return 11;
            case v < 5: return 22;
            default: return 33;
        end;
        return 99;
    } pub fnc main(): int { return classify($v); }"
done
positive predicate-before-label 22 'fnc choose(int v): int {
    do switch |v| over case v >= 7: return 22; case 7, 8: return 11; default: return 33; end;
    return 99;
} pub fnc main(): int { return choose(7); }'
positive snapshot 42 'fnc choose(int v): int {
    do switch |v * 6| over case 0: return 1; case 42, 43: return 42; default: return 99; end;
    return 0;
} pub fnc main(): int { return choose(7); }'
test "$(grep -Ec 'call.*@llvm\.smul\.with\.overflow\.i64\(' "$tmp/snapshot.ll")" -eq 1
positive legacy-arrow 42 'pub fnc main(): int {
    do switch |7| over case 7, 8 -> { return 42; } default -> { return 99; } end;
    return 0;
}'
negative duplicate 'duplicate native do switch case' 'pub fnc main(): int {
    do switch |7| over case 7, 7: return 11; default: return 42; end; return 0;
}'
negative mixed 'cannot mix colon and arrow suites' 'pub fnc main(): int {
    do switch |7| over case 7: return 11; default -> { return 42; } end; return 0;
}'
negative missing-return 'requires one explicit return per case' 'pub fnc main(): int {
    do switch |7| over case 7: default: return 42; end; return 0;
}'
negative other-predicate 'must be a scalar compile-time constant or direct colon subject comparison' 'fnc choose(int v, int w): int {
    do switch |v| over case w < 5: return 11; default: return 42; end; return 0;
} pub fnc main(): int { return choose(7, 1); }'
negative predicate-group 'must be a scalar compile-time constant or direct colon subject comparison' 'fnc choose(int v): int {
    do switch |v| over case 7, v < 5: return 11; default: return 42; end; return 0;
} pub fnc main(): int { return choose(7); }'
negative after-default 'case cannot appear after default' 'pub fnc main(): int {
    do switch |7| over default: return 42; case 7: return 11; end; return 0;
}'
test "$ok" -eq 18
test "$reject" -eq 6
echo "NATIVE_COLON_SWITCH positive_guest_runs=$ok negative_rejections=$reject"
