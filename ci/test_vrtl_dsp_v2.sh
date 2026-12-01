#!/usr/bin/env bash
set -euo pipefail
compiler="$1"
work="$(mktemp -d)"
trap 'rm -rf -- "$work"' EXIT
run_guest() {
  local name="$1" status=0
  rm -f "$work/guest"
  "$compiler" "$work/$name.atto" -o "$work/guest"
  test -x "$work/guest"
  timeout 10s "$work/guest" >"$work/stdout" 2>"$work/stderr" || status=$?
  test "$status" = 42
  test ! -s "$work/stdout"
  test ! -s "$work/stderr"
  echo "VRTL_LLVM_DSP_V2 name=$name result=42"
}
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
