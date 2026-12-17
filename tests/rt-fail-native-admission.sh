#!/usr/bin/env bash
set -euo pipefail
[[ $# = 2 ]]
compiler=$(realpath "$1")
clang=$2
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT

reject() {
  local label=$1 body=$2
  printf 'pub fnc main(): int { %s }\n' "$body" > "$tmp/$label.atto"
  if "$compiler" --target=host "$tmp/$label.atto" > "$tmp/$label.ll" 2> "$tmp/$label.err"; then
    echo "UNEXPECTED_RT_FAILURE_ADMISSION $label" >&2
    return 1
  fi
  test ! -s "$tmp/$label.ll"
  grep -F 'native rt fail requires verified exceptional unwind and cleanup lowering' "$tmp/$label.err"
}

reject statement 'rt fail("statement"); return 42;'
reject conditional 'if true; do rt fail("taken"); fi return 42;'
reject untaken 'if false; do rt fail("untaken"); fi return 42;'
reject expression 'return rt fail("expression");'

cat > "$tmp/control.atto" <<'ATTO'
fnc fail(int n): int { return n + 1; }
pub fnc main(): int {
  if fail(40) eq 41 then return 42; fi
  return 1;
}
ATTO
"$compiler" --target=host "$tmp/control.atto" > "$tmp/control.ll"
for opt in 0 2; do
  "$clang" "-O$opt" -x ir "$tmp/control.ll" -o "$tmp/control-O$opt"
  status=0
  "$tmp/control-O$opt" || status=$?
  test "$status" = 42
done
echo 'LLVM_RT_FAIL_ADMISSION_PASS native_controls=2 rejected=4'
