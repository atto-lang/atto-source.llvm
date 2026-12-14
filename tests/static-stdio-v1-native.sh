#!/usr/bin/env bash
set -euo pipefail
compiler="$1"
clang="$2"
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
export ORESLANG_LLVMC="$compiler" CLANG="$clang"
export ORES_NO_GC_IR_AUDIT="${ORES_NO_GC_IR_AUDIT:-$(dirname "$compiler")/oreslang-no-gc-ir-audit}"
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cat > "$work/guest.atto" <<'ATTO'
fnc main(): int {
    stdio.print("a", 42, true);
    stdio.println("a", 42, true);
    stdio.log("a", 42, true);
    stdio.print();
    stdio.println();
    stdio.log();
    stdio.log("a", "", "b");
    stdio.log(-9223372036854775808, 9223372036854775807);
    return 42;
}
ATTO
printf 'a42truea42true\na 42 true\n\n\na  b\n-9223372036854775808 9223372036854775807\n' > "$work/expected"
for opt in 0 2; do
    ORESLANG_LLVM_AOT_OPT_LEVEL="$opt" bash "$root/scripts/compile-aot.sh" "$work/guest.atto" "$work/guest"
    set +e
    timeout 20s "$work/guest" | cat > "$work/stdout"
    status=("${PIPESTATUS[@]}")
    set -e
    printf 'guest exit=%s sink exit=%s\n' "${status[0]}" "${status[1]}"
    test "${status[0]}" = 42
    test "${status[1]}" = 0
    cmp "$work/expected" "$work/stdout"
    echo "PASS actual native stdio scalar guest O$opt"
done
for call in 'stdio.log(1+2)' 'stdio.log(9223372036854775808)' 'stdio.log("a",)' 'stdio.out.write("a","b")'; do
    printf 'fnc main(): int { %s; return 42; }\n' "$call" > "$work/rejected.atto"
    if "$compiler" "$work/rejected.atto" > "$work/rejected.ll" 2> "$work/rejected.log"; then
        echo "unexpected admission: $call" >&2; exit 1
    fi
    test ! -s "$work/rejected.ll"
done
echo 'PASS four negative native stdio programs'
