#!/usr/bin/env bash
# Execute real LLVM guests, not a host emulation.
set -euo pipefail
compiler="$1"
dto="$2"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
python3 "$dto/reference/dto_wire_byte_guests.py" "$dto/fixtures/dto-wire-v1.tsv" "$tmp/guests"
run_case() {
    local src="$1" expected="$2"
    "$compiler" "$src" > "$tmp/guest.ll"
    clang -O2 -Wno-override-module -x ir "$tmp/guest.ll" -o "$tmp/guest"
    python3 - "$tmp/guest" "$expected" <<'PY'
import subprocess,sys
r=subprocess.run([sys.argv[1]],capture_output=True,timeout=10)
assert not r.stdout and not r.stderr and r.returncode==int(sys.argv[2]), (r.returncode,r.stdout,r.stderr,sys.argv[2])
PY
}
count=0
while IFS=$'\t' read -r name expected; do
    [[ "$name" =~ ^[a-z0-9_-]+\.atto$ && "$expected" =~ ^[0-9]+$ ]]
    run_case "$tmp/guests/$name" "$expected"
    echo "DTO_LLVM_BYTE $name PASS $expected"
    count=$((count+1))
done < "$tmp/guests/manifest.tsv"
test "$count" -eq 84
# Dynamic function operands and nonconstant lowering.
cat > "$tmp/mask.atto" <<'ATTO'
fnc mask(int a, int b): int { return a & b; }
pub fnc main(): int { return mask(-214, 255); }
ATTO
run_case "$tmp/mask.atto" 42
grep -Eq 'and i64' "$tmp/guest.ll"
# Match canonical arithmetic shift; >> remains channel I/O.
cat > "$tmp/ashr.atto" <<'ATTO'
fnc byte_value(int n, int k): int { return (n ashr k) & 255; }
pub fnc main(): int { return byte_value(-1, 56); }
ATTO
run_case "$tmp/ashr.atto" 255
cat > "$tmp/precedence.atto" <<'ATTO'
fnc value(int a, int b, int c): int { return a ^^ b & c; }
pub fnc main(): int { return value(40, 7, 2); }
ATTO
run_case "$tmp/precedence.atto" 42
cat > "$tmp/width.atto" <<'ATTO'
fnc mask(int a, int b): int { return a & b; }
pub fnc main(): int {
    if mask((-9223372036854775807 - 1), (-9223372036854775807 - 1)) eq (-9223372036854775807 - 1) then return 42; fi
    return 7;
}
ATTO
run_case "$tmp/width.atto" 42
reject() {
    local name="$1" source="$2"
    printf '%s\n' "$source" > "$tmp/$name.atto"
    if "$compiler" "$tmp/$name.atto" > "$tmp/$name.ll" 2> "$tmp/$name.err"; then
        echo "unexpected admission: $name" >&2
        exit 1
    fi
    test -s "$tmp/$name.err"
    echo "DTO_LLVM_DENIAL $name PASS"
}
reject bool-mask 'pub fnc main(): int { return true & 255; }'
reject int-bool-mask 'pub fnc main(): int { return 255 & false; }'
reject address-of 'pub fnc main(): int { return &42; }'
reject channel-shift 'pub fnc main(): int { return 42 >> 1; }'
echo "DTO_LLVM_BITAND_PASS bytes=$count targeted=4 denials=4"
