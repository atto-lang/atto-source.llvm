#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
cc="${1:?compiler required}"
mode="${2:?mode required}"
work="$(mktemp -d)"
trap 'rm -rf -- "$work"' EXIT
flags=(-std=c++20 -Wall -Wextra -Wpedantic -Werror -UNDEBUG -pthread -Isrc/main/cpp)
case "$mode" in
  optimized) flags+=(-O2);;
  sanitized) flags+=(-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-pie -no-pie);;
  *) exit 2;;
esac
for source in native_shared_domain_arena_test native_region_registry_test native_monotonic_domain_v1_test; do
  "$cc" "${flags[@]}" "tests/$source.cpp" -o "$work/$source"
  for round in 1 2 3; do
    ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 timeout 120 "$work/$source" | tee "$work/output"
    if [[ "$source" == native_monotonic_domain_v1_test ]]; then
      grep -Fx 'PASS DOMAIN_ISSUED=100000 BOUNDARY_ISSUED=64 BOUNDARY_DENIED=960 PERMANENT_DENIALS=100000' "$work/output"
    fi
    echo "NATIVE_IDENTITY_PASS $cc $mode $source round=$round"
  done
done
