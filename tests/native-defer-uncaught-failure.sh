#!/usr/bin/env bash
# Compiles the fixture once per case and compares its exact output.
set -euo pipefail
compiler="$1"
clang="$2"
fixture="$3"
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
runtime="$root/src/main/cpp/oreslang/runtime/NativeStringRegion.c"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

prefix='2\n1\n42\n'
expected=(
    "${prefix}100\n"                                          # no failure
    "${prefix}2\n1\n100\n"                                    # overflow
    "${prefix}3\n100\n"                                       # zero divisor
    "${prefix}4\n100\n"                                       # shift by 64
    "${prefix}2\n1\n0\n1\n2\n3\n4\n5\n6\n7\n8\n9\n10\n11\n12\n100\n"  # 13 frames
    "${prefix}7\n6\n5\n100\n"                                 # a defer that fails
)
for case in "${!expected[@]}"; do
    sed "s/SELECTED/$case/" "$fixture" > "$work/case.atto"
    "$compiler" "$work/case.atto" > "$work/guest.ll"
    printf "${expected[$case]}" > "$work/expected"
    for flags in -O0 -O2 "-O1 -g -fsanitize=address,undefined -fno-sanitize-trap=all"; do
        # shellcheck disable=SC2086
        "$clang" $flags -w -x ir "$work/guest.ll" -x c "$runtime" -std=c11 -pthread \
            -I "$root/src/main/cpp" -o "$work/guest"
        # The runtime rejects regular-file stdout, so read it through a pipe.
        set +e
        ASAN_OPTIONS=detect_leaks=0:handle_sigill=0:handle_sigtrap=0 "$work/guest" 2> "$work/stderr" | cat > "$work/stdout"
        status=${PIPESTATUS[0]}
        set -e
        if ! cmp "$work/expected" "$work/stdout"; then
            echo "case $case $flags: exit $status, got:"; cat "$work/stdout" "$work/stderr"; exit 1
        fi
        if grep -q 'AddressSanitizer' "$work/stderr"; then cat "$work/stderr"; exit 1; fi
        if [ "$case" = 0 ]; then test "$status" = 42; else test "$status" -ge 128; fi
    done
    echo "NATIVE_DEFER_UNCAUGHT_FAILURE_PASS case=$case"
done
# A program without defer carries none of this.
printf 'pub fnc main(): int { const a = 40; return a + 2; }\n' > "$work/plain.atto"
"$compiler" "$work/plain.atto" > "$work/plain.ll"
if grep -q 'atto.cleanup\|atto.failed' "$work/plain.ll"; then
    echo "unexpected cleanup support in a plain program"; exit 1
fi
if grep -q 'atto.failed' "$work/guest.ll"; then echo "marker metadata leaked"; exit 1; fi
