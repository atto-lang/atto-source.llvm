#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
flags=(-O2)
if [[ "${SANITIZE:-0}" == 1 ]]; then flags=(-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined); fi
runtime=()
for source in NativeIntArrayRegion NativeRecordRegion NativeStringRegion SourceActorStringIngress \
    NativeActorScheduler ActorOwnedI64Heap NativeOresVM NativeActorFuture SourceActorBootstrap NativeExecutionContextStore \
    NativeContinuationStore NativeAwaitTraceBridge NativeLogicalTrace NativeActorLogicalFramesV1; do
    "${CLANG:-clang}" "${flags[@]}" -std=c11 -D_GNU_SOURCE -I "$root/src/main/cpp" -c "$root/src/main/cpp/oreslang/runtime/$source.c" -o "$work/$source.o"
    runtime+=("$work/$source.o")
done
"${CXX:-clang++}" "${flags[@]}" -std=c++17 -Wall -Wextra -Wpedantic -Werror -I "$root/src/main/cpp" \
    "$root/tests/native_source_transfer_v2_test.cpp" "$root/src/main/cpp/oreslang/runtime/NativeSourceTransferV2.cpp" \
    "$root/src/main/cpp/oreslang/runtime/NativeSourceBytesV1.cpp" \
    "${runtime[@]}" -o "$work/transfer"
"$work/transfer"
printf 'NATIVE_SOURCE_RECURSIVE_TRANSFER_PASS\n'
