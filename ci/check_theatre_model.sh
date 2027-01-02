#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
output=$(timeout 20 z3 -smt2 tests/theatre/recovery.smt2)
expected=$(printf 'unsat\nunsat\nsat\nsat\nsat\nsat\nsat\nsat')
if [[ "$output" != "$expected" ]]; then
    printf 'Unexpected recovery proof results\n%s\n' "$output" >&2
    exit 1
fi
echo "PASS model base, inductive step, both live paths and four mutant witnesses"
