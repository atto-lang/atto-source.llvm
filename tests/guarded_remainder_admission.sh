#!/usr/bin/env bash
set -euo pipefail
compiler="$1"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
# The exact same expression form is exercised in the real profiling AOT matrix.
# A rejection is not a pass unless the sealed effect gate specifically denies it.
for rhs in 'b' '(b > 0 ? a : 1)' '(b > 0 ? b : 0)' '(b >= 0 ? b : 1)' '(b > 0 ? b : -1)'; do
  printf 'fnc sample(int a, int b): int { return Integer.rem(a, %s); }\npub fnc main(): int { return sample(42, 7); }\n' "$rhs" > "$work/negative.atto"
  set +e
  "$compiler" --aot-profile=sealed-scalar-v1 "$work/negative.atto" > "$work/out" 2> "$work/err"
  status=$?
  set -e
  test "$status" = 1
  test ! -s "$work/out"
  grep -Fq 'sealed AOT requires fully modeled statically admitted effects and calls' "$work/err"
done
printf 'fnc sample(int a, int b): int { return Integer.rem(a, (b > 0 ? b : 1)); }\npub fnc main(): int { return sample(42, 7); }\n' > "$work/positive.atto"
"$compiler" --aot-profile=sealed-scalar-v1 "$work/positive.atto" > "$work/out"
test -s "$work/out"
echo GUARDED_REMAINDER_ADMISSION_PASS positive=1 negatives=5
