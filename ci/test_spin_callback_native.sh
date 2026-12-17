#!/usr/bin/env bash
# Native compiler candidate qualification; no substitute implementation.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
cd "$root"
fixtures="$root/tests/fixtures/spin-callback-loan-v1"
[[ -d "$fixtures" && ! -L "$fixtures" ]]
for fixture in "$fixtures"/*.atto; do
  [[ -f "$fixture" && ! -L "$fixture" ]]
done
test "$(git hash-object --no-filters -- "$fixtures/local-callback-suspension.atto")" = "644e32a3703767b70f7a6bf631336da4925ac42c"
test "$(git hash-object --no-filters -- "$fixtures/direct-callback-execution.atto")" = "9e02442be38263591079e25caefde6c38dba0374"
test "$(git hash-object --no-filters -- "$fixtures/stored-signature-characterization.atto")" = "c00d34ea91adb4fa5dc9d2f6b2d65c77fcb16873"
test "$(git hash-object --no-filters -- "$fixtures/nested-loan-storage.atto")" = "f8c3e1ea968c29516b12f123a11ff2a4fdae943c"
test "$(git hash-object --no-filters -- "$fixtures/captured-loan.atto")" = "a72972eaa3622a2e91dc199963428d0d995fc88a"
if [[ ${1:-} == --inventory-only ]]; then
  echo 'SPIN_LLVM_CORPUS_IDENTITY_ONLY_PASS cases=5'
  exit 0
fi
compiler="$(realpath "${1:?compiler required}")"
clang="$(realpath "$(command -v "${2:-clang}")")"
[[ -x "$compiler" && -f "$compiler" ]]
sha256sum "$compiler"
scratch="$(mktemp -d)"
trap 'rm -rf "$scratch"' EXIT
failures=0
observe() {
  local id=$1 expected=$2 status=0 codegen_status=0
  local source="$fixtures/$id.atto" log="$scratch/$id.check.err"
  timeout --kill-after=5s 60s "$compiler" --check "$source" > "$scratch/$id.check.out" 2> "$log" || status=$?
  if [[ $status -ge 124 || $status -eq 126 || $status -eq 127 ]]; then
    echo "SPIN_LLVM_CHECK_INCONCLUSIVE|$id|exit=$status"
    return 1
  fi
  if [[ $expected == characterization ]]; then
    echo "SPIN_LLVM_CHARACTERIZATION_ONLY|$id|exit=$status"
    return 0
  fi
  if [[ $expected == reject ]]; then
    [[ $status -eq 1 ]] || { echo "SPIN_LLVM_EXPECTED_OWNERSHIP_REJECT|$id|exit=$status"; return 1; }
    grep -Eq '\bE_(LIFETIME|BORROW)\b' "$log" || { echo "SPIN_LLVM_UNQUALIFIED_DIAGNOSTIC|$id"; return 1; }
    if grep -Eq '\bE_(SYNTAX|UNSUPPORTED|UNKNOWN_NAME)\b' "$log"; then return 1; fi
    timeout --kill-after=5s 60s "$compiler" "$source" > "$scratch/$id.ll" 2> "$scratch/$id.emit.err" || codegen_status=$?
    [[ $codegen_status -eq 1 && ! -s "$scratch/$id.ll" ]] || return 1
    grep -Eq '\bE_(LIFETIME|BORROW)\b' "$scratch/$id.emit.err" || return 1
    if grep -Eq '\bE_(SYNTAX|UNSUPPORTED|UNKNOWN_NAME)\b' "$scratch/$id.emit.err"; then return 1; fi
    echo "SPIN_LLVM_TYPED_REJECT_NO_IR|$id"
    return 0
  fi
  [[ $status -eq 0 ]] || { echo "SPIN_LLVM_CHECK_FAILED|$id|exit=$status"; return 1; }
  echo "SPIN_LLVM_CHECK_ACCEPT|$id"
  [[ $expected == guest ]] || return 0
  timeout --kill-after=5s 60s "$compiler" "$source" > "$scratch/$id.ll" 2> "$scratch/$id.emit.err" || return 1
  [[ -s "$scratch/$id.ll" ]] || return 1
  for opt in 0 2; do
    local binary="$scratch/$id-O$opt" guest_status=0
    timeout --kill-after=5s 60s "$clang" "-O$opt" -x ir "$scratch/$id.ll" -o "$binary" || return 1
    [[ -x "$binary" ]] || return 1
    (cd "$scratch"; timeout --kill-after=5s 10s env -i PATH=/usr/bin:/bin "$binary") > "$scratch/$id.stdout" 2> "$scratch/$id.stderr" || guest_status=$?
    [[ $guest_status -eq 42 && ! -s "$scratch/$id.stderr" ]] || return 1
    sha256sum "$scratch/$id.ll" "$binary"
    echo "SPIN_LLVM_NATIVE_GUEST|$id|O$opt|exit=42"
  done
}
# Each case is observed even if another is unsupported; aggregate fails closed.
for spec in local-callback-suspension:check direct-callback-execution:guest stored-signature-characterization:characterization nested-loan-storage:reject captured-loan:reject; do
  if ! observe "${spec%:*}" "${spec#*:}"; then
    failures=$((failures+1))
    echo "SPIN_LLVM_UNQUALIFIED|${spec%:*}"
  fi
done
test "$failures" -eq 0
echo 'SPIN_LLVM_CANDIDATE_ONLY_EXTERNAL_ATTESTATION_REQUIRED'
