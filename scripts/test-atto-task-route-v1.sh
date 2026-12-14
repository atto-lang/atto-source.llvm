#!/usr/bin/env bash
# Actual compiler-generated body/resume and timer plan DSO entries; host owns
# image leases and gates timer admission. No interpreter or fake scheduler.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
llvmc="${ATTOLANG_LLVMC:?set ATTOLANG_LLVMC}"
clang="${CLANG:-clang}"
rt="$root/src/main/cpp/oreslang/runtime"
work="$(mktemp -d)"; trap 'rm -rf "$work"' EXIT
sources=("$rt/ActorOwnedI64Heap.c" "$rt/NativeActorScheduler.c" "$rt/NativeOresVM.c"
         "$rt/NativeActorFuture.c" "$rt/SourceActorBootstrap.c" "$rt/NativeExecutionContextStore.c"
         "$rt/NativeContinuationStore.c" "$rt/NativeAwaitTraceBridge.c" "$rt/NativeLogicalTrace.c"
         "$rt/NativeActorLogicalFramesV1.c")
for v in 1 2; do
  "$llvmc" --target=host "$root/tests/fixtures/atto-hot-deploy/task-v$v.atto" >"$work/task$v.ll"
  grep -Eq 'define i32 @oreslang_actor_Worker_task_body\(' "$work/task$v.ll"
  grep -Eq 'define i64 @oreslang_actor_Worker_task_resume\(' "$work/task$v.ll"
  # Test-only linkage export of the exact compiler-generated immutable plan.
  # No rewriting of instructions, values, or generated body/resume functions.
  test "$(grep -c '^@oreslang_actor_Worker_task_steps = private constant ' "$work/task$v.ll")" = 1
  sed 's/^@oreslang_actor_Worker_task_steps = private constant /@oreslang_actor_Worker_task_steps = constant /' \
    "$work/task$v.ll" >"$work/task$v-export.ll"
done
for opt in 0 2; do
  for v in 1 2; do
    "$clang" -O"$opt" -fPIC -Wno-override-module -c -x ir "$work/task$v-export.ll" -o "$work/task$v.o"
    "$clang" -shared "$work/task$v.o" -o "$work/task$v.so"
  done
  "$clang" -O"$opt" -g -fsanitize=address,undefined -fno-omit-frame-pointer \
    -std=c11 -pthread -rdynamic -I"$root/src/main/cpp" \
    "$root/tests/atto_actor_task_route_v1_test.c" "${sources[@]}" \
    -Wl,--wrap=ores_native_vm_actor_arm_wake_timer -ldl -o "$work/host"
  ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
    timeout 45s "$work/host" "$work/task1.so" "$work/task2.so" | tee "$work/out"
  grep -Fx 'ATTO_TASK_ROUTE_GUEST_PASS old=42 new=84 peer=84 releases=6 stop_parked=1' "$work/out"
done
echo 'ATTO_TASK_ROUTE_COMPILED_GATE_PASS opt=0,2'
