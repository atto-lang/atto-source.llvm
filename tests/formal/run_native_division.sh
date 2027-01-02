#!/usr/bin/env bash
set -euo pipefail
[[ $# == 2 ]]
export ORESLANG_LLVMC="$(realpath "$1")" ORES_NO_GC_IR_AUDIT="$(realpath "$2")"
[[ -x "$ORESLANG_LLVMC" && -x "$ORES_NO_GC_IR_AUDIT" ]]
root="$(cd "$(dirname "$0")/../.." && pwd -P)"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
cd "$root"
python -m venv "$work/venv"
"$work/venv/bin/python" -m pip install --disable-pip-version-check --only-binary=:all: z3-solver==4.13.3.0 llvmlite==0.47.0
export PATH="$work/venv/bin:$PATH"
cp tests/formal/z3-wheel-cli.py "$work/z3"
chmod 700 "$work/z3"
python tests/formal/verify_division.py --solver "$work/z3" --compiler "$ORESLANG_LLVMC"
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
  done
  python - "$work" "$opt" <<'PY'
import pathlib, signal, subprocess, sys
root = pathlib.Path(sys.argv[1])
for case, expected in [('normal', 42), ('zero', -signal.SIGILL), ('overflow', -signal.SIGILL)]:
    p = subprocess.run([str(root / (case + '-' + sys.argv[2]))], capture_output=True, timeout=10)
    if p.returncode != expected or p.stdout or p.stderr:
        raise RuntimeError((case, sys.argv[2], p.returncode, p.stdout, p.stderr))
PY
done
# Strict AOT must not silently admit a potentially trapping division.
if "$ORESLANG_LLVMC" --aot-profile=sealed-scalar-v1 "$work/normal.atto" >"$work/strict.ll" 2>"$work/strict.err"; then exit 1; fi
test ! -s "$work/strict.ll"
test -s "$work/strict.err"
echo 'NATIVE_DYNAMIC_DIVISION_TERMINAL_PASS positive=2 fault=4 strict_reject=1'
