#!/usr/bin/env bash
set -euo pipefail
compiler="$(realpath "${1:?compiler}")"
clang="${2:-clang}"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
[[ "$(uname -s)" == Linux && "$(uname -m)" == x86_64 ]]
cat > "$work/observer.c" <<'C'
#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>
extern int64_t observed(void);
int main(void) { return printf("%" PRId64 "\n", observed()) < 0; }
C
count=0
while IFS='|' read -r name expression expected; do
  printf 'pub fnc observed(): int { return %s; }\npub fnc main(): int { return 0; }\n' "$expression" > "$work/$name.atto"
  "$compiler" "$work/$name.atto" > "$work/$name.ll"
  grep -E '^define .*i64 @observed\(' "$work/$name.ll"
  for opt in 0 2; do
    "$clang" -O"$opt" -x ir -c "$work/$name.ll" -o "$work/guest.o"
    objcopy --redefine-sym main=atto_fixture_main "$work/guest.o" "$work/renamed.o"
    "$clang" -std=c11 -Wall -Wextra -Werror "$work/observer.c" "$work/renamed.o" -o "$work/observer"
    actual="$("$work/observer")"
    test "$actual" = "$expected"
    printf 'FULL_WIDTH_LLVM_PASS name=%s opt=%s value=%s\n' "$name" "$opt" "$actual"
    count=$((count+1))
  done
done <<'CASES'
max|9223372036854775806 + 1|9223372036854775807
min|(0 - 9223372036854775807) - 1|-9223372036854775808
above-js-safe|9007199254740992 + 1|9007199254740993
wide-product|3037000499 * 3037000499|9223372030926249001
CASES
test "$count" = 8
echo LLVM_SCALAR_FULLWIDTH_OBSERVATION_PASS count=8
