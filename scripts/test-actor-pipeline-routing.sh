#!/usr/bin/env sh
# Standalone C++17 host actor pipeline routing checks, no LLVM toolchain needed.
# This is NOT evidence of compiled source self.forward_* guest lowering.
set -eu
cd "$(dirname "$0")/.."

for compiler in g++ clang++; do
  command -v "$compiler" >/dev/null 2>&1 || {
    echo "actor pipeline host gate requires both g++ and clang++" >&2; exit 1;
  }
done

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT HUP INT TERM

for compiler in g++ clang++; do
  for opt in 0 2; do
    for test in native_actor_pipe_contract_test native_actor_pipe_graph_contract_test native_actor_pipeline_routing_test native_actor_pipe_route_ledger_test; do
    for test in native_actor_pipe_contract_test native_actor_emit_pipe_contract_v3_test native_actor_pipe_graph_contract_test native_actor_pipeline_routing_test native_actor_pipe_transport_test bounded_actor_port_test native_actor_control_data_lane_test; do
      # The OOM seam exists in native routing TEST binaries only.
      if [ "$test" = native_actor_pipeline_routing_test ]; then
        set -- -DORESLANG_ACTOR_PIPE_FAULT_TESTS=1
      else
        set --
    for test in native_actor_pipe_contract_test native_actor_pipe_graph_contract_test native_actor_pipeline_routing_test native_actor_pipe_route_ledger_test native_actor_pipe_writer_promotion_fault_test; do
      set --
      if [ "$test" = native_actor_pipeline_routing_test ]; then
        set -- -DORESLANG_ACTOR_PIPE_FAULT_TESTS=1 -DORES_ACTOR_PIPE_TEST_FAULT_INJECTION=1
      fi
      "$compiler" -std=c++17 "-O$opt" -g -Wall -Wextra -Wpedantic -Werror \
        -pthread "$@" -Isrc/main/cpp "tests/$test.cpp" -o "$work/$test-$compiler-O$opt"
      "$work/$test-$compiler-O$opt"
      echo "ORES_ACTOR_PIPELINE_HOST_PASS compiler=$compiler opt=$opt test=$test"
    done
  done
done

if [ "${ORES_ACTOR_PIPELINE_SANITIZE:-1}" = 1 ]; then
  for compiler in g++ clang++; do
    for test in native_actor_pipe_contract_test native_actor_pipe_graph_contract_test native_actor_pipeline_routing_test native_actor_pipe_route_ledger_test; do
    for test in native_actor_pipe_contract_test native_actor_emit_pipe_contract_v3_test native_actor_pipe_graph_contract_test native_actor_pipeline_routing_test native_actor_pipe_transport_test bounded_actor_port_test native_actor_control_data_lane_test; do
      # The OOM seam exists in native routing TEST binaries only.
      if [ "$test" = native_actor_pipeline_routing_test ]; then
        set -- -DORESLANG_ACTOR_PIPE_FAULT_TESTS=1
      else
        set --
    for test in native_actor_pipe_contract_test native_actor_pipe_graph_contract_test native_actor_pipeline_routing_test native_actor_pipe_route_ledger_test native_actor_pipe_writer_promotion_fault_test; do
      set --
      if [ "$test" = native_actor_pipeline_routing_test ]; then
        set -- -DORESLANG_ACTOR_PIPE_FAULT_TESTS=1 -DORES_ACTOR_PIPE_TEST_FAULT_INJECTION=1
      fi
      "$compiler" -std=c++17 -O1 -g -Wall -Wextra -Wpedantic -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -pthread "$@" -Isrc/main/cpp "tests/$test.cpp" -o "$work/$test-$compiler-sanitize"
      ASAN_OPTIONS=detect_leaks=1 "$work/$test-$compiler-sanitize"
      echo "ORES_ACTOR_PIPELINE_SANITIZER_PASS compiler=$compiler test=$test"
    done
  done
fi

for compiler in g++ clang++; do
  "$compiler" -std=c++17 -O1 -g -Wall -Wextra -Wpedantic -Werror \
    -pthread -fsanitize=address,undefined -fno-omit-frame-pointer \
    -DORES_ACTOR_PIPE_TEST_FAULT_INJECTION -Isrc/main/cpp \
    tests/native_actor_pipe_writer_promotion_fault_test.cpp \
    -o "$work/writer-promotion-injected-$compiler"
  "$work/writer-promotion-injected-$compiler"
  echo "ORES_WRITER_PROMOTION_FAULT_PASS compiler=$compiler"
done

echo "ORES_ACTOR_PIPELINE_V3_TYPED_EMIT_HOST_ONLY_PASS"
echo "ORES_ACTOR_IO_CONTROL_HOST_MATRIX_PASS"
echo "ORES_ACTOR_PIPELINE_HOST_MATRIX_PASS"
