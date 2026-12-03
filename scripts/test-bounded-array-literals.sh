#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
: "${ORESLANG_LLVMC:?}" "${ORES_NO_GC_IR_AUDIT:?}" "${CLANG:?}"
work="$(mktemp -d)"
trap 'rm -rf -- "$work"' EXIT
pass=0; negative=0
run_case() {
  local label="$1" source="$2" want="$3" rc=0
  printf '%s\n' "$source" > "$work/input.atto"
  rm -f "$work/guest"
  echo "LLVM_LITERAL_CASE|$label|O$opt"
  bash scripts/compile-aot.sh "$work/input.atto" "$work/guest"
  timeout 15s "$work/guest" > "$work/out" 2> "$work/err" || rc=$?
  if [[ "$rc" != "$want" || -s "$work/err" || -s "$work/out" ]]; then
    echo "LLVM_LITERAL_RUNTIME_FAILURE|$label|O$opt|expected=$want|actual=$rc"
    cat "$work/out" "$work/err"; exit 1
  fi
  pass=$((pass+1))
}
for opt in 0 2; do
  export ORESLANG_LLVM_AOT_OPT_LEVEL="$opt"
  run_case empty 'pub fnc main(): int { val Array<int> slots = []; return slots.size; }' 0
  run_case ordered 'pub fnc main(): int { val Array<int> slots = [11,22,33]; return slots.get(1); }' 22
  run_case extremes 'pub fnc main(): int { val Array<int> slots = [-9223372036854775808,9223372036854775807]; val int low = slots.get(0); val int high = slots.get(1); return low == -9223372036854775808 && high == 9223372036854775807 && slots.size == 2 ? 42 : 1; }' 42
  run_case empty_add 'pub fnc main(): int { val Array<int> slots = []; slots.add(42); return slots.get(0); }' 42
  values="$(seq -s, 1 32)"
  run_case max_cells "pub fnc main(): int { val Array<int> slots = [$values]; val int first = slots.get(0); val int last = slots.get(31); return first == 1 && last == 32 && slots.size == 32 ? 42 : 1; }" 42
  run_case later_write 'pub fnc main(): int { val Array<int> slots = [11,22,33]; slots.set(1,42); val int a = slots.get(0); val int b = slots.get(1); val int c = slots.get(2); return a == 11 && b == 42 && c == 33 ? 42 : 1; }' 42
  for literal in '[true]' '[1+2]' '[9223372036854775808]' '[-9223372036854775809]' '[1,]' "[$(printf '1,%.0s' {1..32})1]"; do
    printf 'pub fnc main(): int { val Array<int> slots = %s; return 0; }\n' "$literal" > "$work/input.atto"
    rm -f "$work/guest"
    if bash scripts/compile-aot.sh "$work/input.atto" "$work/guest" > "$work/deny.log" 2>&1; then
      echo "unexpected literal admission: $literal" >&2; exit 1
    fi
    test ! -e "$work/guest"
    negative=$((negative+1))
  done
done
echo "LLVM_BOUNDED_ARRAY_LITERAL_PASS executions=$pass negative_no_artifact=$negative"
test "$pass" = 12; test "$negative" = 12
