#!/usr/bin/env bash
# Host/IR witness only; NOT an Atto frontend, compiler or production Wasm test.
set -euo pipefail
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
rt="$root/src/main/cpp/oreslang/runtime"
tests="$root/tests"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
ulimit -c 0
cc=${CLANG:-clang}
node=${NODE:-node}
wasm_flags=(--target=wasm32 -Wno-override-module -nostdlib -Wl,--no-entry -Wl,--allow-undefined
    -Wl,--export=dbg_nested -Wl,--export=dbg_branch -Wl,--export=dbg_location
    -Wl,--export=dbg_checked_add -Wl,--export=dbg_bool)
for opt in 0 2; do
    "$cc" -Wno-override-module -O"$opt" -g -fsanitize=address,undefined \
        -fno-sanitize-recover=all -std=c11 -Wall -Wextra -Werror -I"$rt" \
        "$tests/debug_ssa_witness_v1.ll" "$tests/debug_ssa_native_v1_test.c" \
        "$rt/DebugScalarQueueV1.c" "$rt/DebugImagePortV1.c" "$rt/DebugDetachedRenderV1.c" \
        -o "$work/native-$opt"
    ASAN_OPTIONS=detect_leaks=1 "$work/native-$opt"
    "$cc" "${wasm_flags[@]}" -O"$opt" "$tests/debug_ssa_witness_v1.ll" -o "$work/witness-$opt.wasm"
    "$node" "$tests/debug_ssa_wasm_v1_test.mjs" "$work/witness-$opt.wasm"
done
# Deliberate code mutations must compile, then fail the actual Wasm test.
for mutation in duplicate speculate early; do
    case "$mutation" in
        duplicate) sed '/%operand = call i64 @test_operand(i64 20)/a\  %extra = call i64 @test_operand(i64 20)' "$tests/debug_ssa_witness_v1.ll" > "$work/mutant.ll" ;;
        speculate) sed '/%selected = icmp ne i32 %condition, 0/a\  %extra = call i64 @test_operand(i64 7)' "$tests/debug_ssa_witness_v1.ll" > "$work/mutant.ll" ;;
        early) sed '/^failed:$/a\  call void @debug_emit(i32 4, i32 1, i64 0)' "$tests/debug_ssa_witness_v1.ll" > "$work/mutant.ll" ;;
    esac
    "$cc" "${wasm_flags[@]}" -O2 "$work/mutant.ll" -o "$work/mutant.wasm"
    if "$node" "$tests/debug_ssa_wasm_v1_test.mjs" "$work/mutant.wasm" > "$work/mutant.log" 2>&1; then
        echo "undetected mutation: $mutation" >&2; exit 1
    fi
    grep -q 'AssertionError' "$work/mutant.log"
    echo "detected mutation: $mutation"
done
