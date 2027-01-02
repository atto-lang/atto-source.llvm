#!/usr/bin/env bash
# Required compiled-source translation validation, not a representative-only pass.
# Needs rustc, clang and z3.
set -euo pipefail
[[ $# == 2 ]]
export ORESLANG_LLVMC="$(realpath "$1")" ORES_NO_GC_IR_AUDIT="$(realpath "$2")"
[[ -x "$ORESLANG_LLVMC" && -x "$ORES_NO_GC_IR_AUDIT" ]]
root="$(cd "$(dirname "$0")/../.." && pwd -P)"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
cd "$root"
"${Z3:-z3}" -version
rustc --edition=2021 -D warnings tests/formal/integer_proof.rs -o "$work/proof"
"$work/proof" check tests/formal/representative_rem_mod.ll tests/formal/representative_division.ll
"$ORESLANG_LLVMC" tests/fixtures/formal-dynamic-division.atto >"$work/emitted.ll"
# The proof reads the text of one function. LLVM itself checks the whole module.
"${CLANG:-clang}" -Wno-override-module -x ir -c "$work/emitted.ll" -o "$work/emitted.o"
"$work/proof" prove "$work/emitted.ll" quotient div
export ORESLANG_LLVM_AOT_PROFILE=off
cat > "$work/normal.atto" <<'ATTO'
fnc q(int a, int b): int { return Integer.div_trunc(a, b); }
pub fnc main(): int {
    if q(7, 2) neq 3 do return 1; fi
    if q(-7, 2) neq -3 do return 2; fi
    if q(7, -2) neq -3 do return 3; fi
    if q(-7, -2) neq 3 do return 4; fi
    if q(0, -1) neq 0 do return 5; fi
    if q((-9223372036854775807 - 1), 1) neq (-9223372036854775807 - 1) do return 6; fi
    return 42;
}
ATTO
cat > "$work/zero.atto" <<'ATTO'
fnc q(int a, int b): int { return Integer.div_trunc(a, b); }
pub fnc main(): int { return q(1, 0); }
ATTO
cat > "$work/overflow.atto" <<'ATTO'
fnc q(int a, int b): int { return Integer.div_trunc(a, b); }
pub fnc main(): int { return q((-9223372036854775807 - 1), -1); }
ATTO
for opt in 0 2; do
  for case in normal zero overflow; do
    ORESLANG_LLVM_AOT_OPT_LEVEL="$opt" bash scripts/compile-aot.sh "$work/$case.atto" "$work/$case-$opt"
    status=0
    # timeout reports a core dump on its own stderr, so only the program writes to the files.
    timeout 10s sh -c 'ulimit -c 0; exec "$1" >"$2/out" 2>"$2/err"' sh "$work/$case-$opt" "$work" || status=$?
    # A failed check is SIGILL on x86 and SIGTRAP on ARM, and prints nothing.
    case "$case:$status" in
      normal:42 | zero:132 | zero:133 | overflow:132 | overflow:133) ;;
      *) echo "unexpected exit $status from $case at O$opt" >&2; exit 1 ;;
    esac
    if [[ -s "$work/out" || -s "$work/err" ]]; then
      echo "unexpected output from $case at O$opt:" >&2
      cat "$work/out" "$work/err" >&2
      exit 1
    fi
  done
done
# Strict AOT must not silently admit a potentially trapping division.
if "$ORESLANG_LLVMC" --aot-profile=sealed-scalar-v1 "$work/normal.atto" >"$work/strict.ll" 2>"$work/strict.err"; then exit 1; fi
test ! -s "$work/strict.ll"
test -s "$work/strict.err"
echo 'NATIVE_DYNAMIC_DIVISION_TERMINAL_PASS positive=2 fault=4 strict_reject=1'
