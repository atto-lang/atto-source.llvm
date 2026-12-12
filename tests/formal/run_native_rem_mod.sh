#!/usr/bin/env bash
# Required compiled-source translation validation, not a representative-only pass.
set -euo pipefail
[[ $# == 2 ]]
compiler="$(realpath "$1")"
auditor="$(realpath "$2")"
[[ -x "$compiler" && -x "$auditor" ]]
root="$(cd "$(dirname "$0")/../.." && pwd -P)"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
cd "$root"
python -m venv "$work/venv"
"$work/venv/bin/python" -m pip install --disable-pip-version-check --only-binary=:all: z3-solver==4.13.3.0 llvmlite==0.47.0
export PATH="$work/venv/bin:$PATH"
cp tests/formal/z3-wheel-cli.py "$work/z3"
chmod 700 "$work/z3"
python tests/formal/verify_remainder.py --solver "$work/z3" --compiler "$compiler"
export ORESLANG_LLVMC="$compiler" ORES_NO_GC_IR_AUDIT="$auditor" ORESLANG_LLVM_AOT_PROFILE=off
for opt in 0 2; do
  ORESLANG_LLVM_AOT_OPT_LEVEL="$opt" bash scripts/compile-aot.sh tests/fixtures/formal-dynamic-rem-mod.atto "$work/guest-$opt"
  status=0
  timeout 10s "$work/guest-$opt" || status=$?
  test "$status" = 42
done
echo 'NATIVE_EMITTED_REM_MOD_PROOF_AND_AOT_PASS O0 O2'
