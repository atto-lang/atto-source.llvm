#!/usr/bin/env bash
# Standalone trusted-host primitive only; not scheduler/guest qualification.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
scratch="$(mktemp -d)"
trap 'rm -rf "$scratch"' EXIT
source="$root/tests/native_actor_receive_fence_host_test.cpp"
common=(-std=c++17 -Wall -Wextra -Wpedantic -Werror -UNDEBUG -pthread -I"$root/src/main/cpp")
expected=$'FENCE_MODEL states=16 transitions=128\nFENCE_CONCURRENCY rounds=128 workers=8\nNATIVE_RECEIVE_FENCE_HOST_PASS; not connected to guest lowering'
run_case() {
    local label="$1" compiler="$2" actual
    shift 2
    "$compiler" "${common[@]}" "$@" "$source" -o "$scratch/test"
    actual="$(timeout 30s "$scratch/test")"
    test "$actual" = "$expected"
    printf '%s\n%s\n' "$label" "$actual"
}
run_case GCC_O0 g++ -O0
run_case GCC_O2 g++ -O2
run_case CLANG_O0 clang++ -O0
run_case CLANG_O2 clang++ -O2
run_case CLANG_ASAN_UBSAN clang++ -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer
printf '%s\n' 'NATIVE_RECEIVE_FENCE_HOST_MATRIX_PASS builds=5 guest_executed=false'
