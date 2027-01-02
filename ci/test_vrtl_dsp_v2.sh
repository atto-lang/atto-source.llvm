#!/usr/bin/env bash
set -euo pipefail
compiler="$1"
work="$(mktemp -d)"
trap 'rm -rf -- "$work"' EXIT
run_guest() {
  local name="$1" status opt
  rm -f "$work/guest" "$work/guest.ll"
  "$compiler" "$work/$name.atto" -o "$work/guest.ll" --emit-llvm
  test -s "$work/guest.ll"
  for opt in 0 2; do
    rm -f "$work/guest"
    "${CLANG:-clang}" "-O$opt" -x ir "$work/guest.ll" -o "$work/guest"
    test -x "$work/guest"
    status=0
    timeout 10s "$work/guest" >"$work/stdout" 2>"$work/stderr" || status=$?
    test "$status" = 42
    test ! -s "$work/stdout"
    test ! -s "$work/stderr"
    echo "VRTL_LLVM_DSP_V2 name=$name opt=$opt result=42"
  done
}
# Exercise explicit local mutation independently of the DSP fixture.
cat > "$work/set-positive.atto" <<'ATTO'
pub fnc update(int n): int {
    let int q = 1;
    if n eq 1 then set q <- q + 40; fi
    if n eq 0 then set q <- q + 100; fi
    return q;
}
pub fnc main(): int {
    if update(1) neq 41 then return 1; fi
    if update(0) neq 101 then return 2; fi
    if update(2) neq 1 then return 3; fi
    return 42;
}
ATTO
run_guest set-positive
for invalid in \
  'const q = 1; set q <- 2;' \
  'set q <- 2;' \
  'let int q = 1; set q <- true;' \
  'let int q = 1; let int r = 2; set q <- r <- 3;'; do
  printf 'pub fnc main(): int { %s return 42; }\n' "$invalid" > "$work/set-negative.atto"
  rm -f "$work/negative" "$work/negative.ll" "$work/negative.err"
  if "$compiler" "$work/set-negative.atto" -o "$work/negative.ll" --emit-llvm 2> "$work/negative.err"; then
    echo "Unexpected explicit assignment admission: $invalid" >&2
    exit 1
  fi
  test ! -s "$work/negative.ll"
  # A source diagnostic, not a usage or option error.
  grep -Eq '^[0-9]+:[0-9]+: E_[A-Z_]+: ' "$work/negative.err"
  test ! -e "$work/negative"
done
echo 'VRTL_LLVM_EXPLICIT_SET negative_cases=4'

cat tests/fixtures/vrtl-dsp-canonical.atto > "$work/canonical.atto"
printf '\npub fnc main(): int { return vrtl_dsp_fixture(); }\n' >> "$work/canonical.atto"
run_guest canonical
cat tests/fixtures/vrtl-dsp-v2.atto > "$work/fixture.atto"
printf '\npub fnc main(): int { return vrtl_dsp_fixture(); }\n' >> "$work/fixture.atto"
run_guest fixture
cat tests/fixtures/vrtl-dsp-v2.atto > "$work/matrix.atto"
printf '\npub fnc main(): int {\n' >> "$work/matrix.atto"
count=0
for c in 1 2 3 7 127 32768 65535 65536; do
 for q in -32768 -1 0 1 32767; do
  for d in -1 0 1; do
   m=$((q*c+d))
   if ((m < -32768*c || m > 32767*c)); then continue; fi
   printf 'if vrtl_dsp_average(%s,%s) neq %s then return 1; fi\n' "$m" "$c" "$((m/c))" >> "$work/matrix.atto"
   count=$((count+1))
  done
 done
done
printf 'return 42; }\n' >> "$work/matrix.atto"
test "$count" = 104
run_guest matrix
echo "VRTL_LLVM_DSP_V2 independent_cases=$count"

cat tests/fixtures/vrtl-dsp-canonical.atto > "$work/canonical-matrix.atto"
printf '\npub fnc main(): int {\n' >> "$work/canonical-matrix.atto"
count=0
for c in 1 2 3 7 127 32768 65535 65536; do
 for q in -32768 -1 0 1 32767; do
  for d in -1 0 1; do
   m=$((q*c+d))
   if ((m < -32768*c || m > 32767*c)); then continue; fi
   printf 'if vrtl_dsp_average(%s,%s) neq %s then return 1; fi\n' "$m" "$c" "$((m/c))" >> "$work/canonical-matrix.atto"
   count=$((count+1))
  done
 done
done
printf 'return 42; }\n' >> "$work/canonical-matrix.atto"
test "$count" = 104
run_guest canonical-matrix
echo "VRTL_LLVM_DSP_CANONICAL independent_cases=$count"

# Complete shared DSP inventory; guest success requires exact loop counts.
test "$(git hash-object tests/fixtures/vrtl-dsp-complete-main.atto)" = "74f1425a449d1294df54aa196d19529472a938dc"
cat tests/fixtures/vrtl-dsp-canonical.atto > "$work/complete-counts.atto"
printf '\n' >> "$work/complete-counts.atto"
cat tests/fixtures/vrtl-dsp-complete-main.atto >> "$work/complete-counts.atto"
run_guest complete-counts
echo 'DSP_COMPLETE_COUNT_BOUNDARIES|classes=32769|counts=65536|cases=524288'
