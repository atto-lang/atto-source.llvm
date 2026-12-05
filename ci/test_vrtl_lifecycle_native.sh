#!/usr/bin/env bash
set -euo pipefail
compiler="$1"
fixture="$2"
work="$(mktemp -d)"
trap 'rm -rf -- "$work"' EXIT
test "$(git hash-object "$fixture")" = "b2e900250142f1d2b0a05d503427c1da5e1d5aec"
run_guest() {
  local name="$1" opt status
  "$compiler" "$work/$name.atto" -o "$work/$name.ll" --emit-llvm
  "$compiler" "$work/$name.atto" -o "$work/$name.repeat.ll" --emit-llvm
  cmp "$work/$name.ll" "$work/$name.repeat.ll"
  for opt in 0 2; do
    clang -x ir "-O$opt" -fno-lto "$work/$name.ll" -o "$work/$name-O$opt"
    readelf -h "$work/$name-O$opt" | grep -E 'Class:[[:space:]]*ELF64'
    status=0
    (ulimit -s 256; timeout 10s "$work/$name-O$opt") >"$work/stdout" 2>"$work/stderr" || status=$?
    test "$status" = 42
    test ! -s "$work/stdout"
    test ! -s "$work/stderr"
    echo "VRTL_LLVM_NATIVE name=$name optimization=O$opt exit=42 stack_kib=256"
  done
}
cat "$fixture" > "$work/fixture.atto"
printf '\npub fnc main(): int { return lifecycle_fixture(); }\n' >> "$work/fixture.atto"
run_guest fixture
cat "$fixture" > "$work/matrix.atto"
printf '\npub fnc main(): int {\n' >> "$work/matrix.atto"
count=0
for state in -1 0 1 2 3 4; do
  for event in -1 0 1 2 3 4; do
    expected=0
    case "$state:$event" in
      1:1) expected=2;;
      1:3|2:2|2:3) expected=3;;
    esac
    count=$((count+1))
    printf '  if lifecycle_transition(%s, %s) neq %s then return %s; fi\n' "$state" "$event" "$expected" "$count" >> "$work/matrix.atto"
  done
done
printf 'return 42; }\n' >> "$work/matrix.atto"
test "$count" = 36
run_guest matrix
echo "VRTL_LLVM_LIFECYCLE fixture_checks=13 matrix_cases=$count optimizations=2 failures=0"
