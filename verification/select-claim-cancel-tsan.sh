#!/usr/bin/env bash
# Actual host continuation fence; instrumented clean/race controls required.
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
  g++ -std=c++20 -O"$opt" -g -Wall -Wextra -Werror -fno-omit-frame-pointer -fsanitize=thread -pthread -Isrc/main/cpp tests/native_select_continuation_multi_owner_test.cpp -o "$scratch/probe"
  timeout 240 "$scratch/probe" | tee "$scratch/result"
  grep -E '^CLAIM_CANCEL_STRESS_PASS rounds=100000 claims=[1-9][0-9]* cancellations=[1-9][0-9]*$' "$scratch/result"
  grep -Fx 'PASS 640 native owner settlements: 320 owner destruction, 320 explicit STOP; reverse order, stale and foreign tickets denied' "$scratch/result"
  echo "SELECT_CLAIM_CANCEL_TSAN_PASS opt=$opt safe_control=pass race_control=detected"
done
