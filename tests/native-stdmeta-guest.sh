#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
export ORESLANG_LLVMC="$1" CLANG="$2"
export ORES_NO_GC_IR_AUDIT="${ORES_NO_GC_IR_AUDIT:-$(dirname "$1")/oreslang-no-gc-ir-audit}"
export ORESLANG_AOT_LTO=off ORESLANG_AOT_OBJECT_PIPELINE=direct ORESLANG_LLVM_AOT_PROFILE=off
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cat > "$work/guest.atto" <<'ATTO'
fnc helper(): int {
    process.stdmeta.write_line("😀");
    process.stderr.write("err");
    return 7;
}
fnc main(): int {
    stdio.print("legacy", 42, true);
    stdio.out.write_line("out");
    process.stdout.write("tail");
    stdio.meta.write_line("é");
    stdio.err.write_line("end");
    stdio.meta.write("\u0000");
    return helper();
}
ATTO
printf 'legacy42trueout\ntail' > "$work/expected.out"
printf 'é\nend\n\0😀\nerr' > "$work/expected.err"
for opt in 0 2; do
    ORESLANG_LLVM_AOT_OPT_LEVEL="$opt" bash "$root/scripts/compile-aot.sh" "$work/guest.atto" "$work/guest"
    mkfifo "$work/stdout.pipe" "$work/stderr.pipe"
    cat "$work/stdout.pipe" > "$work/out" & out_pid=$!
    cat "$work/stderr.pipe" > "$work/err" & err_pid=$!
    set +e
    timeout 20s "$work/guest" > "$work/stdout.pipe" 2> "$work/stderr.pipe" 3> "$work/unrelated"
    status=$?
    set -e
    wait "$out_pid";wait "$err_pid"
    test "$status" = 7;cmp "$work/out" "$work/expected.out";cmp "$work/err" "$work/expected.err"
    test ! -s "$work/unrelated"
    rm "$work/stdout.pipe" "$work/stderr.pipe"
    echo "PASS actual LLVM metadata guest O$opt"
done
# Inspect the compiled logical target symbols independently of host output.
"$ORESLANG_LLVMC" --target=host "$work/guest.atto" > "$work/guest.ll"
grep -E 'call .*@ores_string_print_metadata' "$work/guest.ll"
grep -E 'call .*@ores_string_print_error' "$work/guest.ll"
for call in 'stdio.meta.read()' 'process.stdmeta.write()' 'stdio.meta.write(42)' 'stdio.meta.write("a","b")' 'stdio.in.write("x")' 'process.meta.write("x")' 'stdio.metadata.write("x")' 'process.stdmeta.write_line("a",)' 'stdio.meta.write("a"+ "b")'; do
    printf 'fnc main(): int { %s; return 7; }\n' "$call" > "$work/rejected.atto"
    if "$ORESLANG_LLVMC" --target=host "$work/rejected.atto" > "$work/rejected.ll" 2> "$work/rejected.log";then echo "unexpected admission: $call" >&2;exit 1;fi
    test ! -s "$work/rejected.ll";test -s "$work/rejected.log"
done
echo 'PASS nine diagnostic source rejection controls'
