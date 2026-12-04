#!/usr/bin/env bash
set -euo pipefail
compiler=$(realpath "$1")
clang=$(realpath "$2")
audit=$(realpath "$3")
root="$(cd "$(dirname "$0")" && pwd)"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
ulimit -c 0
comparisons=0; variants=0
for style in angle bullet; do
  prefix='<int>'
  if [[ "$style" == bullet ]]; then prefix='int •'; fi
  for op in add sub mul; do
    case "$op" in
      add) operator='+'; args='20,22'; intrinsic=sadd;;
      sub) operator='-'; args='64,22'; intrinsic=ssub;;
      mul) operator='*'; args='6,7'; intrinsic=smul;;
    esac
    id="$style-$op"
    printf 'pub fnc main(): int { const f = %s |int x,int y| -> x%s y; return f(%s); }\n' "$prefix" "$operator" "$args" > "$work/$id.atto"
    "$compiler" --target=host "$work/$id.atto" > "$work/$id.ll"
    "$audit" "$work/$id.ll"
    grep -F 'define internal i64 @"$atto_leading_scalar$0"(i64 %x, i64 %y)' "$work/$id.ll"
    grep -F "llvm.$intrinsic.with.overflow.i64" "$work/$id.ll"
    grep -F 'call i64 @"$atto_leading_scalar$0"' "$work/$id.ll"
    test "$(grep -c '^define i32 @main()' "$work/$id.ll")" = 1
    # First execute the untouched source-generated process wrapper.
    "$clang" -O2 -x ir "$work/$id.ll" -o "$work/$id-original"
    rc=0; "$work/$id-original" || rc=$?
    test "$rc" = 42
    # Only rename the process main and append a runtime-input observer;
    # the compiler-produced helper definition and all checked IR stay intact.
    sed 's/^define i32 @main()/define i32 @atto_original_process_main()/' "$work/$id.ll" > "$work/$id-probe.ll"
    cat >> "$work/$id-probe.ll" <<'IR'

define i64 @atto_test_probe(i64 %a, i64 %b) {
entry:
  %v = call i64 @"$atto_leading_scalar$0"(i64 %a, i64 %b)
  ret i64 %v
}
IR
    for opt in 0 2 3; do
      "$clang" "-O$opt" -x ir -c "$work/$id-probe.ll" -o "$work/$id-O$opt.o"
      c++ -std=c++20 -O2 "$root/native_leading_scalar_optimizer_driver.cpp" "$work/$id-O$opt.o" -o "$work/$id-O$opt"
      output=$(timeout 300s "$work/$id-O$opt" "$op")
      [[ "$output" =~ ^LLVM_NATIVE_HELPER_PASS\ op=$op\ comparisons=65913\ traps=[1-9][0-9]*$ ]]
      echo "$style O$opt $output"
      sha256sum "$work/$id.ll" "$work/$id-probe.ll" "$work/$id-O$opt.o" "$work/$id-O$opt"
      comparisons=$((comparisons+65913)); variants=$((variants+1))
    done
  done
done
test "$variants" = 18
test "$comparisons" = 1186434
echo "LLVM_NATIVE_OPTIMIZER_PASS variants=$variants comparisons=$comparisons"
