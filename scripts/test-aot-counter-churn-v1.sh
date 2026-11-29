#!/usr/bin/env bash
# Actual scheduler-driven legacy handler; not full sealed-state or process zero-GC certification.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
: "${EXPECTED_HEAD:?}" "${ORESLANG_LLVMC:?}" "${ORES_NO_GC_IR_AUDIT:?}" "${CLANG:?}"
test "$(git -C "$root" rev-parse HEAD)" = "$EXPECTED_HEAD"
test -z "$(git -C "$root" status --porcelain)"
work="$(mktemp -d)"; trap 'rm -rf "$work"' EXIT
"$ORESLANG_LLVMC" --target=host "$root/tests/fixtures/source-actor-counter-four.ores" >"$work/counter.ll"
"$ORES_NO_GC_IR_AUDIT" "$work/counter.ll"
grep -E 'define .*@oreslang_actor_Counter_on_message\(' "$work/counter.ll"
for opt in 0 2; do
  "$CLANG" -O"$opt" -g -fsanitize=address,undefined -fno-omit-frame-pointer \
    -fno-builtin-malloc -fno-builtin-calloc -fno-builtin-realloc -fno-builtin-free \
    -x ir "$work/counter.ll" -x c "$root/tests/aot_counter_churn_harness.c" \
    "$root/src/main/cpp/oreslang/runtime/ActorOwnedI64Heap.c" \
    "$root/src/main/cpp/oreslang/runtime/NativeActorScheduler.c" \
    "$root/src/main/cpp/oreslang/runtime/NativeOresVM.c" \
    "$root/src/main/cpp/oreslang/runtime/NativeActorFuture.c" \
    "$root/src/main/cpp/oreslang/runtime/SourceActorBootstrap.c" \
    "$root/src/main/cpp/oreslang/runtime/NativeExecutionContextStore.c" \
    "$root/src/main/cpp/oreslang/runtime/NativeContinuationStore.c" \
    "$root/src/main/cpp/oreslang/runtime/NativeAwaitTraceBridge.c" \
    "$root/src/main/cpp/oreslang/runtime/NativeLogicalTrace.c" \
    "$root/src/main/cpp/oreslang/runtime/NativeActorLogicalFramesV1.c" \
    -std=c11 -pthread -I "$root/src/main/cpp" \
    -Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc -Wl,--wrap=free -o "$work/churn-$opt"
  readelf -Wh "$work/churn-$opt" >/dev/null
  ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 timeout 60s "$work/churn-$opt" | tee "$work/out"
  grep -Fx 'AOT_HEAP_LOAN_SCRUB_PASS incarnations=128 allocations=128 frees=128 loan_deferred=128 physical_scrub=128' "$work/out"
  grep -Fx 'AOT_COUNTER_SCHEDULER_CHURN_PASS actors=128 handler_turns=256 intercepted_handler_allocations=0 stale_ids_denied=128' "$work/out"
  sha256sum "$work/churn-$opt"
done
