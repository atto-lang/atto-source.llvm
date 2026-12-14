#!/usr/bin/env bash
set -euo pipefail
if [[ $# -ne 1 ]]; then
  echo "usage: $0 <z3-executable>" >&2
  exit 64
fi
SOLVER="$1"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
MODEL="$ROOT/tests/formal/owner_lease_invariants_v1.smt2"
test -x "$SOLVER"
test -s "$MODEL"
OUTPUT="$("$SOLVER" -smt2 "$MODEL")"
UNSAT_COUNT="$(printf '%s\n' "$OUTPUT" | grep -Ec '^unsat$' || true)"
if [[ "$UNSAT_COUNT" -ne 10 ]] || printf '%s\n' "$OUTPUT" | grep -Eq '^(sat|unknown|error)$'; then
  printf '%s\n' "$OUTPUT" >&2
  echo "OWNER_LEASE_SMT_FAIL expected=10_unsat actual=$UNSAT_COUNT" >&2
  exit 1
fi
echo "OWNER_LEASE_SMT_PASS checks=$UNSAT_COUNT"
