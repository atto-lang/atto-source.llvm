#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for cc in gcc clang; do
 for opt in 1 2; do
  flags=(-std=c11 -O"$opt" -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc/main/cpp)
  "$cc" "${flags[@]}" tests/actor_i64_heap_zero_alloc.c src/main/cpp/oreslang/runtime/ActorOwnedI64Heap.c -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=free -o "$tmp/heap"
  "$tmp/heap"
  "$cc" "${flags[@]}" -pthread tests/actor_i64_heap_concurrent_retirement.c src/main/cpp/oreslang/runtime/ActorOwnedI64Heap.c -o "$tmp/concurrent"
  "$tmp/concurrent"
  "$cc" "${flags[@]}" tests/actor_heap_access_trace_test.c src/main/cpp/oreslang/runtime/ActorOwnedI64Heap.c -o "$tmp/trace"
  "$tmp/trace"
  "$cc" "${flags[@]}" tests/actor_heap_trace_failure.c src/main/cpp/oreslang/runtime/ActorOwnedI64Heap.c -Wl,--wrap=calloc,--wrap=free -o "$tmp/trace-failure"
  "$tmp/trace-failure" | tee "$tmp/trace-failure.log"
  grep -Fx 'LLVM_TRACE_FAILURE_PASS rounds=64 injected_failures=64 retries=32 calloc_attempts=160 successful=96 scrubbed_frees=96' "$tmp/trace-failure.log"
  "$cc" "${flags[@]}" tests/actor_heap_upgrade_test.c src/main/cpp/oreslang/runtime/ActorOwnedI64Heap.c -Wl,--wrap=calloc,--wrap=free -o "$tmp/upgrade"
  "$tmp/upgrade" > "$tmp/upgrade.log"
  grep -v "^ATTO_ACTOR_HEAP_UPGRADE_V1_PASS " "$tmp/upgrade.log" | diff -u tests/fixtures/actor_heap_upgrade_golden_v1.txt -
  tail -1 "$tmp/upgrade.log" | grep -Fx "ATTO_ACTOR_HEAP_UPGRADE_V1_PASS scrubbed_frees=27"
 done
done
z3 -smt2 verification/formal/actor-heap-loan-quiescence-v1.smt2 > "$tmp/actual"
cat "$tmp/actual"
{ for i in $(seq 1 8); do echo unsat; done; for i in $(seq 1 3); do echo sat; done; } > "$tmp/expected"
diff -u "$tmp/expected" "$tmp/actual"
# Supervisor fence induction: loan quiescence is not caller quiescence.
z3 -smt2 verification/formal/actor-heap-supervisor-fence-v1.smt2 > "$tmp/fence-actual"
cat "$tmp/fence-actual"
{ for i in $(seq 1 9); do echo unsat; done; for i in $(seq 1 4); do echo sat; done; } > "$tmp/fence-expected"
diff -u "$tmp/fence-expected" "$tmp/fence-actual"

# Separate TSan binaries (incompatible with ASan); controls must establish
# that instrumentation runs and recognizes a real data race. An unavailable
# TSan runtime or a generic nonzero control exit is not a qualifying result.
for opt in 1 2; do
  flags=(-std=c11 -O"$opt" -g -Wall -Wextra -Werror -fno-omit-frame-pointer -fsanitize=thread -pthread -Isrc/main/cpp)
  gcc "${flags[@]}" tests/actor_heap_tsan_control.c -o "$tmp/tsan-control"
  TSAN_OPTIONS=halt_on_error=1:exitcode=86 "$tmp/tsan-control" safe
  status=0
  TSAN_OPTIONS=halt_on_error=1:exitcode=86 "$tmp/tsan-control" race > "$tmp/tsan-control.log" 2>&1 || status=$?
  test "$status" = 86
  grep -F 'WARNING: ThreadSanitizer: data race' "$tmp/tsan-control.log"
  gcc "${flags[@]}" tests/actor_i64_heap_concurrent_retirement.c src/main/cpp/oreslang/runtime/ActorOwnedI64Heap.c -o "$tmp/tsan-retirement"
  TSAN_OPTIONS=halt_on_error=1:exitcode=86 "$tmp/tsan-retirement" | tee "$tmp/tsan-retirement.log"
  grep -Fx 'LLVM_CONCURRENT_RETIREMENT rounds=128 releases=512 denied=256 destroyed=128' "$tmp/tsan-retirement.log"
  echo "LLVM_HEAP_TSAN_PASS opt=$opt safe_control=pass race_control=detected"
done

# Failure-atomic optional trace allocation.
z3 -smt2 verification/formal/actor-heap-trace-admission-v1.smt2 > "$tmp/trace-proof-actual"
cat "$tmp/trace-proof-actual"
{ for i in $(seq 1 6); do echo unsat; done; for i in $(seq 1 3); do echo sat; done; } > "$tmp/trace-proof-expected"
diff -u "$tmp/trace-proof-expected" "$tmp/trace-proof-actual"
