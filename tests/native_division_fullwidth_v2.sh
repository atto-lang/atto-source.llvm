#!/usr/bin/env bash
# Actual compiler output, not a synthetic IR replacement.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
cd "$root"
compiler="${1:-build/oreslang-llvmc}"
clang="${2:-clang}"
[[ -x "$compiler" ]] || exit 2
[[ "$(uname -s)" == Linux && "$(uname -m)" == x86_64 ]] || exit 2
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
ulimit -c 0
fixture=tests/fixtures/formal-dynamic-division.atto
test "$(git hash-object "$fixture")" = 0664f544c8672f708176e05acf2c9f84acb00964
"$compiler" "$fixture" > "$work/guest.ll"
grep -E '^define .*i64 @quotient\(i64' "$work/guest.ll"
grep -E 'sdiv i64' "$work/guest.ll"
grep -F 'llvm.trap' "$work/guest.ll"
for mode in 0 2; do
  "$clang" -O"$mode" -x ir -c "$work/guest.ll" -o "$work/guest.o"
  objcopy --redefine-sym main=atto_division_fixture_main "$work/guest.o" "$work/guest-renamed.o"
  "$clang" -std=c11 -O2 -Wall -Wextra -Werror tests/native_division_fullwidth_v2.c "$work/guest-renamed.o" -o "$work/observer"
  "$work/observer" | tee "$work/result-$mode"
  grep -Fx 'LLVM_DIVISION_FULLWIDTH_PASS values=109 traps=12 total=121' "$work/result-$mode"
done
for case in zero overflow; do
  case "$case" in
    zero) expected=E_DIVISION_BY_ZERO ;;
    overflow) expected=E_DIVISION_OVERFLOW ;;
  esac
  if "$compiler" "tests/fixtures/numeric-division-$case.atto" > "$work/$case.ll" 2> "$work/$case.err"; then
    echo "literal division fault was admitted: $case" >&2; exit 1
  fi
  test ! -s "$work/$case.ll"
  grep -F "$expected" "$work/$case.err"
done
echo LLVM_DIVISION_LITERAL_DENIALS_PASS count=2
