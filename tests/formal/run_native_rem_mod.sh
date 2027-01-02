#!/usr/bin/env bash
# Required compiled-source translation validation, not a representative-only pass.
# Needs rustc, clang and z3.
set -euo pipefail
[[ $# == 2 ]]
compiler="$(realpath "$1")"
auditor="$(realpath "$2")"
[[ -x "$compiler" && -x "$auditor" ]]
root="$(cd "$(dirname "$0")/../.." && pwd -P)"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
cd "$root"
fixture=tests/fixtures/formal-dynamic-rem-mod.atto
"${Z3:-z3}" -version
rustc --edition=2021 -D warnings tests/formal/integer_proof.rs -o "$work/proof"
"$work/proof" check tests/formal/representative_rem_mod.ll tests/formal/representative_division.ll
"$compiler" "$fixture" >"$work/emitted.ll"
# The proof reads the text of two functions. LLVM itself checks the whole module.
"${CLANG:-clang}" -Wno-override-module -x ir -c "$work/emitted.ll" -o "$work/emitted.o"
# remainder is also a C library function, so the compiler renames the private one.
"$work/proof" prove "$work/emitted.ll" atto.remainder rem modulo mod
export ORESLANG_LLVMC="$compiler" ORES_NO_GC_IR_AUDIT="$auditor" ORESLANG_LLVM_AOT_PROFILE=off
for opt in 0 2; do
  ORESLANG_LLVM_AOT_OPT_LEVEL="$opt" bash scripts/compile-aot.sh "$fixture" "$work/guest-$opt"
  status=0
  timeout 10s "$work/guest-$opt" || status=$?
  test "$status" = 42
done
echo 'NATIVE_EMITTED_REM_MOD_PROOF_AND_AOT_PASS O0 O2'
