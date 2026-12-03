#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
: "${ORESLANG_LLVMC:?}" "${ORES_NO_GC_IR_AUDIT:?}" "${CLANG:?}"
work="$(mktemp -d)"
trap 'rm -rf -- "$work"' EXIT
pass=0; negative=0
for opt in 0 2; do
  export ORESLANG_LLVM_AOT_OPT_LEVEL="$opt"
  for source in     'pub fnc main(): int { val Array<int> slots = []; return slots.length(); }'     'pub fnc main(): int { val Array<int> slots = [11,22,33]; return slots.get(1); }'     'pub fnc main(): int { val Array<int> slots = [-9223372036854775808,9223372036854775807]; return slots.length(); }'; do
    printf '%s\n' "$source" > "$work/input.atto"
    case "$source" in *'[]'*) want=0;; *'get(1)'*) want=22;; *) want=2;; esac
    rm -f "$work/guest"
    bash scripts/compile-aot.sh "$work/input.atto" "$work/guest"
    rc=0
    timeout 15s "$work/guest" > "$work/out" 2> "$work/err" || rc=$?
    test "$rc" = "$want"
    test ! -s "$work/err"
    pass=$((pass+1))
  done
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
test "$pass" = 6; test "$negative" = 12
