#!/usr/bin/env bash
set -euo pipefail
compiler="$1"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
run_guest() {
  local name="$1" status
  rm -f "$work/guest"
  "$compiler" "$work/$name.atto" -o "$work/guest"
  status=0
  timeout 10s "$work/guest" || status=$?
  test "$status" = 42
  echo "VRTL_LLVM_POLICY fixture=$name result=42"
}
cp tests/vrtl-policy/restart.atto "$work/restart.atto"
printf '\npub fnc main(): int { return restart_budget_fixture(); }\n' >> "$work/restart.atto"
run_guest restart
cp tests/vrtl-policy/clock.atto "$work/clock.atto"
printf '\npub fnc main(): int { return virtual_clock_fixture(); }\n' >> "$work/clock.atto"
run_guest clock
cp tests/vrtl-policy/clock.atto "$work/matrix.atto"
printf '\npub fnc main(): int {\n' >> "$work/matrix.atto"
count=0
for a in 0 1 2; do
 for b in 0 1 2; do
  for sa in 1 2 3; do
   for sb in 1 2 3; do
    x=$((a*4+sa)); y=$((b*4+sb)); want=0
    if ((x<y)); then want=1; elif ((x>y)); then want=2; fi
    count=$((count+1))
    printf 'if virtual_clock_order(%s,%s,%s,%s) neq %s then return 1; fi\n' "$a" "$sa" "$b" "$sb" "$want" >> "$work/matrix.atto"
   done
  done
 done
done
printf 'return 42; }\n' >> "$work/matrix.atto"
test "$count" = 81
run_guest matrix
echo "VRTL_LLVM_POLICY independent_clock_cases=$count"
