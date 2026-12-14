#!/usr/bin/env bash
# Exact-head LLVM O0/O2 compiled-guest gate for core-four.
# Source-only and synthetic compiler results NEVER satisfy this script.
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd -P)"
cd "$root"
: "$EXPECTED_HEAD"
[[ -n "$EXPECTED_HEAD" && "$(git rev-parse HEAD)" == "$EXPECTED_HEAD" ]] || {
  echo 'core-four: checkout SHA mismatch' >&2; exit 65;
}
[[ -z "$(git status --porcelain --untracked-files=no)" ]] || {
  echo 'core-four: dirty tracked source' >&2; exit 65;
}
compiler="${ORESLANG_LLVMC:-$root/build/oreslang-llvmc}"
auditor="${ORES_NO_GC_IR_AUDIT:-$root/build/oreslang-no-gc-ir-audit}"
[[ -x "$compiler" && -x "$auditor" ]] || {
  echo 'core-four: compiled llvmc and no-GC IR auditor required' >&2; exit 69;
}
command -v clang >/dev/null || { echo 'core-four: clang required' >&2; exit 69; }
command -v node >/dev/null || { echo 'core-four: node required' >&2; exit 69; }
tmp="$(mktemp -d)"
trap 'rm -rf -- "$tmp"' EXIT
export ORESLANG_LLVMC="$compiler" ORES_NO_GC_IR_AUDIT="$auditor"
export ATTO_CORE_FOUR_LANE=llvm-native
export ATTO_CORE_FOUR_COMPILE_ARGV_JSON='["bash","scripts/compile-aot.sh","{source}","{artifact}"]'
export ATTO_CORE_FOUR_RUN_ARGV_JSON='["{artifact}"]'
failed=0
for level in 0 2; do
  export ORESLANG_LLVM_AOT_OPT_LEVEL="$level"
  status=0
  node scripts/run-core-four-guest.mjs > "$tmp/receipt-O$level.json" || status=$?
  if [[ "$status" != 0 ]]; then
    cat "$tmp/receipt-O$level.json"
    echo "core-four: O$level guest execution failed (exit $status)" >&2
  if ! node scripts/run-core-four-guest.mjs > "$tmp/receipt-O$level.json"; then
    cat "$tmp/receipt-O$level.json"
    echo "core-four: O$level guest execution failed" >&2
    failed=1
    continue
  fi
  cat "$tmp/receipt-O$level.json"
  # Retain failed receipts and continue to the other optimization level.
  receipt="$tmp/receipt-O$level.json"
  if ! node scripts/run-core-four-guest.mjs > "$receipt"; then
    echo "core-four: O$level guest execution failed" >&2
    cat "$receipt" >&2
    failed=1
    continue
  fi
  if ! node -e '
    const fs=require("node:fs");
    const x=JSON.parse(fs.readFileSync(process.argv[1],"utf8"));
    if(x.failed!==0 || x.passed!==2 || x.certified_guest_passes!==0)
      process.exit(1);
    if(!Array.isArray(x.observations) || x.observations.length!==2 ||
       x.observations.some(o=>o.status!=="local-executed-observation") ||
       new Set(x.observations.map(o=>o.name)).size!==2 ||
       !x.observations.some(o=>o.name==="smoke") ||
       !x.observations.some(o=>o.name==="contract_failure"))
      process.exit(1);
  ' "$tmp/receipt-O$level.json"; then
    echo "core-four: O$level compiled guest receipts incomplete" >&2
  ' "$receipt"; then
    echo "core-four: O$level compiled guest receipts incomplete" >&2
    cat "$receipt" >&2
    failed=1
    continue
  fi
  printf 'CORE_FOUR_LLVM_LOCAL_GUEST_PASS|head=%s|O%s|fixtures=2|compilation=real|source_model=no\n' "$EXPECTED_HEAD" "$level"
done
# Each compiler ownership negative must reach its own checker diagnostic.
# Do not turn an earlier guest failure into a skipped negative.
for name in borrow-use-after-take borrow-escape borrow-conflicting-loans; do
  src="$root/tests/fixtures/core-four-v1/$name.atto"
  [[ -f "$src" ]] || { echo "missing ownership fixture: $name" >&2; exit 65; }
  negative_ir="$tmp/$name.ll"
  negative_log="$tmp/$name.stderr"
  status=0
  timeout 30s "$compiler" --target=host "$src" >"$negative_ir" 2>"$negative_log" || status=$?
  if [[ "$status" != 1 || -s "$negative_ir" ]]; then
    echo "core borrow: unexpected compiler status $status or emitted IR: $name" >&2
    echo "core ownership negative failed: $name status=$status IR-bytes=$(wc -c < "$negative_ir")" >&2
    cat "$negative_log" >&2
    failed=1
    continue
  fi
  case "$name" in
    borrow-use-after-take) diagnostic='use of explicitly moved int' ;;
    borrow-escape) diagnostic='borrowed reference may only be passed to a borrowed parameter' ;;
    borrow-conflicting-loans) diagnostic='conflicting active native borrow' ;;
    borrow-use-after-take)
      # A generic error mentioning borrow-use-after-take.atto is NOT proof.
      grep -Fqi 'use of explicitly moved int' "$negative_log" || {
        echo "core ownership use-after-move diagnostic missing: $name" >&2; cat "$negative_log" >&2; failed=1; continue;
      } ;;
    borrow-escape)
      # Require the checker-specific return/loan rule, not the fixture name.
      grep -Fqi 'borrowed reference may only be passed to a borrowed parameter' "$negative_log" || {
        echo "core ownership borrow-escape diagnostic missing: $name" >&2; cat "$negative_log" >&2; failed=1; continue;
      } ;;
    borrow-conflicting-loans)
      grep -Fqi 'conflicting active native borrow' "$negative_log" || {
        echo "core ownership shared/mutable conflict diagnostic missing: $name" >&2;
        cat "$negative_log" >&2; failed=1; continue;
      } ;;
  esac
  cat "$negative_log" >&2
  if ! grep -Fqi "$diagnostic" "$negative_log"; then
    echo "core ownership diagnostic missing: $name" >&2
    failed=1
    continue
  fi
  printf 'CORE_FOUR_LLVM_BORROW_COMPILER_NEGATIVE|head=%s|case=%s|IR=NONE\n' "$EXPECTED_HEAD" "$name"
done
if [[ "$failed" != 0 ]]; then exit 1; fi
if [[ "$failed" != 0 ]]; then
  echo 'CORE_FOUR_LLVM_LOCAL_MATRIX_FAILED' >&2
  exit 1
fi
echo 'CORE_FOUR_LLVM_LOCAL_MATRIX_PASS|O0+O2|non_certifying_until_independent_CI'
