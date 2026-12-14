#!/usr/bin/env bash
set -euo pipefail
compiler="${1:?compiler}"
include="${2:?include root}"
header="${3:?header}"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
printf '#include "%s"\nint main() { double in[2]={1,2}, out=0; atto::compute::pair_scalar(in,&out,1); return out==3 ? 0 : 1; }\n' "$header" > "$tmp/check.cpp"
"$compiler" -std=c++17 -I"$include" -fno-fast-math -ffp-contract=off "$tmp/check.cpp" -o "$tmp/check"
"$tmp/check"
for mode in -ffast-math -ffinite-math-only -Ofast; do
    if "$compiler" -std=c++17 -I"$include" "$mode" -c "$tmp/check.cpp" -o "$tmp/check.o" > "$tmp/log" 2>&1; then
        echo "FAIL: unsafe FP mode admitted: $mode" >&2
        exit 1
    fi
    grep -Fq 'Atto fixed-tree reduction requires strict floating-point compilation' "$tmp/log"
done
echo 'STRICT_FP_COMPILE_PASS strict=1 rejected=3'
