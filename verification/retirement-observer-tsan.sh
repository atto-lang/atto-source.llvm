#!/usr/bin/env bash
# HOST_ONLY. Positive and negative TSan instrumentation controls are mandatory.
set -euo pipefail
scratch="$(mktemp -d)"
trap 'rm -rf "$scratch"' EXIT
export TSAN_OPTIONS=halt_on_error=1:exitcode=86
for opt in 1 2; do
  gcc -std=c11 -O"$opt" -g -Wall -Wextra -Werror -fno-omit-frame-pointer -fsanitize=thread -pthread tests/actor_heap_tsan_control.c -o "$scratch/control"
  timeout 60 "$scratch/control" safe
  status=0
  timeout 60 "$scratch/control" race > "$scratch/control.log" 2>&1 || status=$?
  test "$status" = 86
  grep -F 'WARNING: ThreadSanitizer: data race' "$scratch/control.log"
  g++ -std=c++17 -O"$opt" -g -Wall -Wextra -Werror -fno-omit-frame-pointer -fsanitize=thread -pthread -Isrc/main/cpp/oreslang/runtime tests/physical_receipt_race_product_test.cpp -o "$scratch/registry"
  timeout 180 "$scratch/registry" | tee "$scratch/result"
  grep -Fx 'RETIREMENT_OBSERVER_PASS callback=128 terminal=256' "$scratch/result"
  grep -Fx 'PHYSICAL_RACE_PRODUCT_PASS races=256 stale=256 peer=256' "$scratch/result"
  echo "RETIREMENT_TSAN_PASS opt=$opt safe_control=pass race_control=detected"
done
