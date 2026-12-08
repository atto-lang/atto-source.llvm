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
EXPECTED="$(printf '%s\n' unsat unsat unsat unsat unsat unsat unsat unsat unsat unsat)"
if [[ "$OUTPUT" != "$EXPECTED" ]]; then
  printf '%s\n' "$OUTPUT" >&2
  echo "OWNER_LEASE_SMT_FAIL expected=10_unsat actual=$UNSAT_COUNT" >&2
  exit 1
fi
echo "OWNER_LEASE_SMT_PASS checks=$UNSAT_COUNT"

# Separate registry-scope and cleanup transition obligations, including explicit SAT controls.
SCOPE_MODEL="$ROOT/tests/formal/owner_scope_cleanup_v1.smt2"
test -s "$SCOPE_MODEL"
SCOPE_OUTPUT="$("$SOLVER" -smt2 "$SCOPE_MODEL")"
SCOPE_EXPECTED="$(printf '%s\n' unsat unsat unsat unsat unsat unsat unsat unsat sat sat sat sat)"
if [[ "$SCOPE_OUTPUT" != "$SCOPE_EXPECTED" ]]; then
  printf '%s\n' "$SCOPE_OUTPUT" >&2
  echo "OWNER_SCOPE_CLEANUP_SMT_FAIL expected=8_unsat_4_sat" >&2
  exit 1
fi
echo "OWNER_SCOPE_CLEANUP_SMT_PASS safety=8 controls=4"

PAIR_MODEL="$ROOT/tests/formal/owner_pair_publication_v1.smt2"
test -s "$PAIR_MODEL"
PAIR_OUTPUT="$("$SOLVER" -smt2 "$PAIR_MODEL")"
PAIR_EXPECTED="$(printf '%s\n' unsat unsat unsat unsat unsat unsat sat sat sat sat)"
if [[ "$PAIR_OUTPUT" != "$PAIR_EXPECTED" ]]; then
  printf '%s\n' "$PAIR_OUTPUT" >&2
  echo "OWNER_PAIR_PUBLICATION_SMT_FAIL expected=6_unsat_4_sat" >&2
  exit 1
fi
echo "OWNER_PAIR_PUBLICATION_SMT_PASS safety=6 controls=4"
