#!/usr/bin/env bash
set -euo pipefail
compiler="${ATTO_LLVM_COMPILER:-target/release/atto-llvm}"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
positive=0
negative=0
pass() {
  printf '%s\n' "$1" > "$work/input.atto"
  rm -f "$work/guest.ll" "$work/guest"
  "$compiler" "$work/input.atto" -o "$work/guest.ll" --emit-llvm --freestanding-core --effect-check=no-alloc
  clang -x ir -O0 -c -o "$work/guest.o" "$work/guest.ll"
  test -z "$(nm -u "$work/guest.o")"
  clang -x ir -O2 -o "$work/guest" "$work/guest.ll"
  local status
  set +e
  timeout 15s "$work/guest"
  status=$?
  set -e
  test "$status" = "$2"
  positive=$((positive+1))
}
reject() {
  printf '%s\n' "$1" > "$work/input.atto"
  rm -f "$work/rejected.ll"
  if "$compiler" "$work/input.atto" -o "$work/rejected.ll" --emit-llvm >"$work/error" 2>&1; then
    echo "unexpected compilation" >&2; exit 1
  fi
  test ! -e "$work/rejected.ll"
  grep -q "$2" "$work/error" || { cat "$work/error" >&2; exit 1; }
  negative=$((negative+1))
}
pass 'fnc choose(bool flag): int { val int result = match flag over on true -> { val int local = 7; return local; } on false -> { const int local = 9; return local; } end; return result; } pub fnc main(): int { return choose(true); }' 7
pass 'fnc choose(bool flag): int { val int result = match flag over on true -> { val int local = 7; return local; } on false -> { const int local = 9; return local; } end; return result; } pub fnc main(): int { return choose(false); }' 9
pass 'pub fnc main(): int { val result: int = match true over on false -> 0, on true -> { int local = 40; return local + 2; } end; return result; }' 42
reject 'pub fnc main(): int { val int result = match true over on true -> { let int local = 7; return local; } on false -> 0 end; return result; }' E_MATCH_VALUE
reject 'pub fnc main(): int { val int result = match true over on true -> { const bool local = true; return local; } on false -> 0 end; return result; }' E_MATCH_VALUE
reject 'pub fnc main(): int { val int result = match true over on true -> 7 end; return result; }' E_MATCH_VALUE
reject 'pub fnc main(): int { val int result = match true over on true -> 7, on true -> 8 end; return result; }' E_MATCH_VALUE
reject 'pub fnc main(): int { val int result = match true over on true -> { const int local = true; return local; } on false -> 0 end; return result; }' E_TYPE
echo "LLVM_CLOSED_MATCH_CONST_PARITY_PASS positives=$positive negatives=$negative"
