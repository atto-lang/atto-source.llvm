#!/usr/bin/env bash
# LLVM source->IR->Clang execution smoke for the reviewed portable scalar/v1 corpus.
# Source compiler admission and OS exit code are NOT full guest i64-value parity.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$root"
compiler="${1:-build/oreslang-llvmc}"
[[ -x "$compiler" ]] || { echo 'missing built native LLVM compiler' >&2; exit 2; }
manifest=contracts/parity/portable-scalar-v1-20261101.json
native=tests/portable-scalar-v1-20261101.ores
test "$(git hash-object "$manifest")" = 001e8894cbeb87509878a4de36263a1a327805b1
test "$(git hash-object "$native")" = aea722da9dc85ca03f3646dfaea81f0a821c7360
test "$(grep -c '"id":' "$manifest")" -eq 22
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
accepted=0
executed=0
for record in \
  'zero|0|0' \
  'positive-forty-two|6 * 7|42' \
  'negative-forty-two|-7 * 6|-42' \
  'max-i64|9223372036854775807|9223372036854775807' \
  'min-i64|-9223372036854775808|-9223372036854775808' \
  'max-minus-one|9223372036854775807 - 1|9223372036854775806' \
  'min-plus-one|-9223372036854775808 + 1|-9223372036854775807' \
  'over-binary64-mantissa|9007199254740993 - 9007199254740992|1' \
  'negative-over-binary64|-9007199254740993 - (-9007199254740992)|-1' \
  'precedence|2 + 3 * 4|14' \
  'parentheses|(2 + 3) * 4|20' \
  'subtraction-left-assoc|20 - 5 - 3|12' \
  'grouped-subtraction|20 - (5 - 3)|18' \
  'double-negative|-(-42)|42' \
  'two-negative-factors|(-7) * (-6)|42' \
  'underscore-literal|1_000 + 24|1024'
do
  IFS='|' read -r id expression expected <<< "$record"
  grep -Fq -- "\"id\": \"$id\"" "$manifest"
  grep -Fq -- "\"expression\": \"$expression\"" "$manifest"
  source="$work/$id.ores"; ir="$work/$id.ll"; exe="$work/$id"
  printf 'pub fnc main():int{return %s;}\n' "$expression" > "$source"
  "$compiler" "$source" > "$ir" 2> "$work/$id.stderr" || {
    echo "portable LLVM compiler rejected valid scalar: $id" >&2
    cat "$work/$id.stderr" >&2
    exit 1
  }
  test -s "$ir"
  clang -x ir "$ir" -o "$exe"
  accepted=$((accepted+1))
  if [[ "$expected" =~ ^[0-9]+$ ]] && (( expected <= 255 )); then
    if "$exe" > "$work/$id.stdout" 2> "$work/$id.guest-stderr"; then status=0; else status=$?; fi
    test "$status" -eq "$expected" || {
      echo "LLVM executable status mismatch: $id got $status expected $expected" >&2
      exit 1
    }
    test ! -s "$work/$id.stdout"
    test ! -s "$work/$id.guest-stderr"
    executed=$((executed+1))
  fi
done
# The manifest lists `7 / 2` as rejected. On two ints '/' gives a double, which
# this compiler does not have yet, so the source is rejected and no IR is written.
# Integer.div_trunc is whole-number division.
grep -Fq '"id": "div-int"' "$manifest"
grep -Fq '"expression": "7 / 2"' "$manifest"
grep -Fq '"reason": "unsupported-int-division"' "$manifest"
printf 'pub fnc main():int{return 7 / 2;}\n' > "$work/div-int.atto"
if "$compiler" "$work/div-int.atto" > "$work/div-int.ll" 2> "$work/div-int.stderr"; then
  echo "'/' on two ints was accepted" >&2
  exit 1
fi
test ! -s "$work/div-int.ll"
grep -Fq E_INT_DIVISION "$work/div-int.stderr"
printf 'pub fnc main():int{return Integer.div_trunc(7, 2);}\n' > "$work/div-trunc.atto"
"$compiler" "$work/div-trunc.atto" > "$work/div-trunc.ll"
clang -x ir "$work/div-trunc.ll" -o "$work/div-trunc"
status=0
"$work/div-trunc" > "$work/div-trunc.stdout" 2> "$work/div-trunc.stderr" || status=$?
test "$status" -eq 3
test ! -s "$work/div-trunc.stdout"
test ! -s "$work/div-trunc.stderr"
echo LLVM_PORTABLE_SCALAR_DIVISION_PASS rejected=div-int div_trunc_exit=3
# The owner-approved merged atto-spec #151 reserves adjacent ^^ for int
# XOR; infix single ^ remains invalid. Preserve the old manifest bytes and
# execute its original historical negative as an explicit current positive.
grep -Fq '"id": "forbidden-double-caret"' "$manifest"
grep -Fq '"expression": "7 ^^ 3"' "$manifest"
printf 'pub fnc main():int{return 7 ^^ 3;}\n' > "$work/xor-int.atto"
"$compiler" "$work/xor-int.atto" > "$work/xor-int.ll"
clang -x ir "$work/xor-int.ll" -o "$work/xor-int"
status=0
"$work/xor-int" > "$work/xor-int.stdout" 2> "$work/xor-int.stderr" || status=$?
test "$status" -eq 4
test ! -s "$work/xor-int.stdout"
test ! -s "$work/xor-int.stderr"
echo LLVM_PORTABLE_SCALAR_XOR_MIGRATED_PASS historical_negative=forbidden-double-caret current_exit=4
rejected=0
failures=0
for record in \
  'forbidden-caret|7 ^ 3' \
  'forbidden-remainder|7 % 3' \
  'i64-overflow-literal|9223372036854775808' \
  'negative-i64-underflow-literal|-9223372036854775809'
do
  IFS='|' read -r id expression <<< "$record"
  grep -Fq -- "\"id\": \"$id\"" "$manifest"
  grep -Fq -- "\"expression\": \"$expression\"" "$manifest"
  source="$work/$id.ores"; ir="$work/$id.ll"
  printf 'pub fnc main():int{return %s;}\n' "$expression" > "$source"
  status=0
  "$compiler" "$source" > "$ir" 2> "$work/$id.stderr" || status=$?
  if [[ "$status" -ne 1 || -s "$ir" || ! -s "$work/$id.stderr" ]]; then
    echo "LLVM negative contract failed: $id status=$status" >&2
    failures=$((failures+1))
  else
    rejected=$((rejected+1))
  fi
done
test "$accepted" -eq 16
test "$failures" -eq 0
test "$rejected" -eq 4
# Never call a mere compile of i64::MAX full-value execution evidence: the
# existing native main wrapper translates only status codes 0..255.
echo "LLVM_PORTABLE_SCALAR_CURRENT_22 original_positive_admitted=$accepted historical_negative_migrated=2 rejected=$rejected actual_os_exit_runs=$((executed+2)) full_i64_guest_evidence=unverified"
