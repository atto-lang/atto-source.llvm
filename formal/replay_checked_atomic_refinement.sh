#!/usr/bin/env bash
set -euo pipefail
export LC_ALL=C
model="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)/checked_atomic_refinement.smt2"
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
z3 --version
timeout 90 z3 -smt2 "$model" > "$work/actual" 2> "$work/stderr"
if [[ -s "$work/stderr" ]]; then
  cat "$work/stderr" >&2
  exit 1
fi
cat > "$work/expected" <<'EXPECTED'
add_guard_equivalence
unsat
sub_guard_equivalence
unsat
add_thresholds_defined
unsat
sub_thresholds_defined
unsat
accepted_add_exact
unsat
accepted_sub_exact
unsat
successful_add_cas_refines
unsat
successful_sub_cas_refines
unsat
overflow_add_observation_sound
unsat
overflow_sub_observation_sound
unsat
add_omitted_negative_guard_mutation
sat
sub_omitted_negative_guard_mutation
sat
stale_add_store_mutation
sat
stale_sub_store_mutation
sat
overflow_observed_then_value_changes
sat
EXPECTED
diff -u "$work/expected" "$work/actual"
cat "$work/actual"
printf '%s\n' 'CHECKED_ATOMIC_REFINEMENT_PASS 10 UNSAT 5 SAT'
