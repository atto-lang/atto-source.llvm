#!/usr/bin/env bash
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
  g++ -std=c++20 -O"$opt" -g -Wall -Wextra -Werror -fno-omit-frame-pointer -fsanitize=thread -pthread -Isrc/main/cpp verification/select-future-callback-mixed.cpp -o "$scratch/probe"
  timeout 240 "$scratch/probe" | tee "$scratch/result"
  grep -Fx 'FUTURE_CALLBACK_AND_MIXED_SELECT_PASS histories=10' "$scratch/result"
  grep -E '^MIXED_SELECT_RACE_PASS rounds=2048 future=[0-9]+ channel=[0-9]+ cancel=[0-9]+$' "$scratch/result"
  grep -Fx 'MIXED_SELECT_LATE_ARM_PASS histories=384 future=128 channel=128 cancel=128' "$scratch/result"
  echo "MIXED_SELECT_TSAN_PASS opt=$opt"
done
