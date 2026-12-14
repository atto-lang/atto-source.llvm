#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
: "${ORESLANG_LLVMC:?exact source compiler required}"
: "${CLANG:=clang}"
: "${CLANGXX:=clang++}"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
native="$root/src/main/cpp/oreslang/runtime"
inc="$root/src/main/cpp"
timeout 90s "$ORESLANG_LLVMC" "$root/tests/fixtures/dst-native-counter-v1.atto" >"$work/counter.ll"
grep -q 'define .*@oreslang_actor_Counter_on_message' "$work/counter.ll"
grep -q 'define .*@oreslang_actor_Counter_init' "$work/counter.ll"
for profile in O0 O2 sanitized; do
  case "$profile" in
    O0) flags=(-O0);;
    O2) flags=(-O2);;
    sanitized) flags=(-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all);;
  esac
  "$CLANG" "${flags[@]}" -x ir -c "$work/counter.ll" -o "$work/guest.o"
  objects=()
  for unit in ActorOwnedI64Heap NativeActorScheduler NativeOresVM NativeActorFuture SourceActorBootstrap NativeExecutionContextStore NativeContinuationStore NativeAwaitTraceBridge NativeLogicalTrace NativeActorLogicalFramesV1; do
    "$CLANG" "${flags[@]}" -std=c11 -pthread -I "$inc" -c "$native/$unit.c" -o "$work/$unit.o"
    objects+=("$work/$unit.o")
  done
  "$CLANGXX" "${flags[@]}" -std=c++20 -pthread -I "$inc" "$root/tests/native_compiled_counter_replay.cpp" "$work/guest.o" "${objects[@]}" -o "$work/replay"
  timeout 60s "$work/replay"
  echo "LLVM_COMPILED_COUNTER_PROFILE_PASS $profile"
done
