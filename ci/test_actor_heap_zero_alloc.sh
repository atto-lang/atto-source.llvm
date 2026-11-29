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
