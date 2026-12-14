#!/usr/bin/env bash
set -euo pipefail
[[ $# = 2 ]]
compiler="$(realpath "$1")"
clang="$2"
work="$(mktemp -d)"
trap 'rm -rf -- "$work"' EXIT
source_exact() {
  local n="$1"
  printf 'pub fnc main(): int { let int q = 0;\n'
  for ((i=0;i<n;i++)); do
    printf 'if q >= 0 then set q = q + 1; fi\n'
  done
  printf 'return q - %s + 42; }\n' "$n"
}
count=0
for n in 8 9 16 127 128; do
  source_exact "$n" > "$work/guest.atto"
  "$compiler" --target=host "$work/guest.atto" > "$work/guest.ll"
  test -s "$work/guest.ll"
  for opt in 0 2; do
    "$clang" "-O$opt" -x ir "$work/guest.ll" -o "$work/guest"
    status=0
    timeout 10s "$work/guest" > "$work/stdout" 2> "$work/stderr" || status=$?
    test "$status" = 42
    test ! -s "$work/stdout"
    test ! -s "$work/stderr"
    count=$((count+1))
  done
done
source_exact 129 > "$work/reject.atto"
status=0
"$compiler" --target=host "$work/reject.atto" > "$work/reject.ll" 2> "$work/reject.err" || status=$?
test "$status" = 1
test ! -s "$work/reject.ll"
grep -F 'native conditional CFG limit exceeded (128)' "$work/reject.err"
test "$count" = 10
echo "NATIVE_BRANCH_BUDGET_PASS native=$count no_ir_negatives=1"
