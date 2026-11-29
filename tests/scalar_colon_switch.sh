#!/usr/bin/env bash
# Real native compiler -> emitted LLVM IR -> linked executable, not a host model.
set -euo pipefail
compiler=$1
clang=$2
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
ulimit -c 0 || true
ok=0
reject=0
positive() {
    local name=$1 expected=$2 source=$3 level status
    printf '%s\n' "$source" > "$tmp/$name.ores"
    "$compiler" "$tmp/$name.ores" > "$tmp/$name.ll" 2> "$tmp/$name.err"
    test -s "$tmp/$name.ll"
    test ! -s "$tmp/$name.err"
    for level in 0 2; do
        "$clang" "-O$level" -x ir "$tmp/$name.ll" -o "$tmp/$name-$level"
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
    printf '%s\n' "$source" > "$tmp/$name.ores"
    if "$compiler" "$tmp/$name.ores" > "$tmp/$name.ll" 2> "$tmp/$name.err"; then
        echo "unexpected compiler success: $name" >&2; exit 1
    fi
    test ! -s "$tmp/$name.ll"
    grep -F -- "$diagnostic" "$tmp/$name.err"
    reject=$((reject+1))
}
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
