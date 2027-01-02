#!/usr/bin/env bash
# Real LLVM C++ frontend -> audited IR -> Clang -> native guest, no fallback.
set -euo pipefail
cd "$(dirname "$0")/.."
: "${ORESLANG_LLVMC:?}" "${ORES_NO_GC_IR_AUDIT:?}" "${CLANG:?}"
test -x "$ORESLANG_LLVMC"
test -x "$ORES_NO_GC_IR_AUDIT"
dir="tests/shared-sequence-write-recovery-v1"
work="$(mktemp -d)"
trap 'rm -rf -- "$work"' EXIT
ulimit -c 0
test "$(sha256sum "$dir/cases.tsv" | cut -d' ' -f1)" = 63f6a42cdf17f9d760dc0dd5698be4f819b8e36e5f7266a7b0d77478da1434ab
n=0
while IFS='|' read -r name index source_hash stdout_hash; do
  case "$name" in negative|upper-bound|above-i32|wrap-positive|wrap-negative|accepted) ;; *) exit 1 ;; esac
  test "$(sha256sum "$dir/$name.atto" | cut -d' ' -f1)" = "$source_hash"
  test "$(sha256sum "$dir/$name.stdout" | cut -d' ' -f1)" = "$stdout_hash"
  n=$((n+1))
done < "$dir/cases.tsv"
test "$n" = 6
printf '%s\n' 'pub fnc main(): int { return 40 + ; }' > "$work/invalid.atto"
for opt in 0 2; do
  export ORESLANG_LLVM_AOT_OPT_LEVEL="$opt"
  bash scripts/compile-aot.sh contracts/atto-parity-v1/add.atto "$work/control-$opt"
  status=0
  timeout 15s "$work/control-$opt" > "$work/control.out" 2> "$work/control.err" || status=$?
  test "$status" = 42
  if bash scripts/compile-aot.sh "$work/invalid.atto" "$work/invalid-$opt" > "$work/invalid.log" 2>&1; then
    echo "invalid source accepted at O$opt" >&2; exit 1
  fi
  test ! -e "$work/invalid-$opt"
done
echo 'LLVM_RECOVERY_CONTROLS_PASS executions=2 negative_no_artifact=2'
passed=0; frontend=0; build=0; runtime=0
while IFS='|' read -r name index source_hash stdout_hash; do
  source="$dir/$name.atto"
  for opt in 0 2; do
    export ORESLANG_LLVM_AOT_OPT_LEVEL="$opt"
    out="$work/$name-$opt"
    if ! timeout 60s "$ORESLANG_LLVMC" --target=host "$source" > "$out.ll" 2> "$out.frontend.log"; then
      frontend=$((frontend+1))
      echo "LLVM_RECOVERY|$name|O$opt|FRONTEND_FAILURE"
      cat "$out.frontend.log"
      continue
    fi
    if ! timeout 120s bash scripts/compile-aot.sh "$source" "$out.exe" > "$out.build.log" 2>&1; then
      build=$((build+1))
      echo "LLVM_RECOVERY|$name|O$opt|AOT_BUILD_FAILURE"
      cat "$out.build.log"
      continue
    fi
    status=0
    timeout 15s "$out.exe" > "$out.stdout" 2> "$out.stderr" || status=$?
    if [[ "$status" == 0 && ! -s "$out.stderr" ]] && cmp -s "$out.stdout" "$dir/$name.stdout"; then
      passed=$((passed+1))
      echo "LLVM_RECOVERY|$name|O$opt|PASS"
    else
      runtime=$((runtime+1))
      echo "LLVM_RECOVERY|$name|O$opt|RUNTIME_OR_TRACE_FAILURE|exit=$status"
      diff -u "$dir/$name.stdout" "$out.stdout" || true
      cat "$out.stderr"
    fi
    test "$(sha256sum "$source" | cut -d' ' -f1)" = "$source_hash"
  done
done < "$dir/cases.tsv"
test "$((passed+frontend+build+runtime))" = 12
echo "LLVM_RECOVERY_RESULT total=12 pass=$passed frontend_failure=$frontend aot_build_failure=$build runtime_failure=$runtime"
test "$passed" = 12
