#!/usr/bin/env bash
set -euo pipefail
compiler="$1"
fixture=tests/fixtures/vrtl-dsp-const-set.atto
test "$(git hash-object "$fixture")" = 3a4c34e49784e5105dc9f712a5fd7aa3d5153da1
work="$(mktemp -d)"
trap 'rm -rf -- "$work"' EXIT
invalid=-9223372036854775807
cases=0
executions=0
run_guest() {
  local name="$1" status
  "$compiler" "$work/$name.atto" -o "$work/$name.ll" --emit-llvm
  "$compiler" "$work/$name.atto" -o "$work/$name.repeat.ll" --emit-llvm
  cmp "$work/$name.ll" "$work/$name.repeat.ll"
  for opt in 0 2; do
    clang -x ir "-O$opt" -fno-lto "$work/$name.ll" -o "$work/$name-O$opt"
    readelf -h "$work/$name-O$opt" | grep -E 'Class:[[:space:]]*ELF64'
    status=0
    (ulimit -s 256; timeout 10s "$work/$name-O$opt") > "$work/stdout" 2> "$work/stderr" || status=$?
    test "$status" = 42
    test ! -s "$work/stdout"
    test ! -s "$work/stderr"
    executions=$((executions+1))
    echo "VRTL_LLVM_DSP name=$name opt=$opt result=42"
  done
}
cat "$fixture" > "$work/fixture.atto"
printf '\npub fnc main(): int { return vrtl_dsp_fixture(); }\n' >> "$work/fixture.atto"
run_guest fixture
for n in 1 2 3 7 31 255 256 1023 32768 65535 65536; do
  name="count-$n"
  cat "$fixture" > "$work/$name.atto"
  printf '\npub fnc main(): int {\n' >> "$work/$name.atto"
  lo=$((-32768*n)); hi=$((32767*n))
  index=0
  for s in "$lo" "$((lo+1))" "$((-n-1))" "$((-n))" -1 0 1 "$((n-1))" "$n" "$((n+1))" "$((hi-1))" "$hi" "$((lo-1))" "$((hi+1))"; do
    want=$invalid
    if ((s>=lo && s<=hi)); then want=$((s/n)); fi
    index=$((index+1)); cases=$((cases+1))
    printf 'if vrtl_dsp_average(%s,%s) neq %s then return %s; fi\n' "$s" "$n" "$want" "$index" >> "$work/$name.atto"
  done
  printf 'return 42; }\n' >> "$work/$name.atto"
  run_guest "$name"
done
name=invalid-count
cat "$fixture" > "$work/$name.atto"
printf '\npub fnc main(): int {\n' >> "$work/$name.atto"
index=0
for n in -1 0 65537 9223372036854775807; do
  index=$((index+1)); cases=$((cases+1))
  printf 'if vrtl_dsp_average(0,%s) neq %s then return %s; fi\n' "$n" "$invalid" "$index" >> "$work/$name.atto"
done
printf 'return 42; }\n' >> "$work/$name.atto"
run_guest "$name"
test "$cases" = 158
test "$executions" = 26
echo "VRTL_LLVM_DSP fixture_checks=12 cases=$cases optimizations=2 executions=$executions failures=0"

# Check the same checked-local assignment authority used by the DSP source.
# No output IR may be published for an invalid assignment.
for lane in immutable unbound wrong_type; do
  case "$lane" in
    immutable) body='const int q = 1; set q <- 42; return q;' ;;
    unbound) body='set absent <- 42; return 42;' ;;
    wrong_type) body='let int q = 1; set q <- true; return q;' ;;
  esac
  printf 'pub fnc main(): int { %s }\n' "$body" > "$work/$lane.atto"
  if "$compiler" "$work/$lane.atto" -o "$work/$lane.ll" --emit-llvm > "$work/$lane.out" 2> "$work/$lane.err"; then
    echo "invalid set admitted: $lane" >&2
    exit 1
  fi
  test ! -e "$work/$lane.ll"
  test -s "$work/$lane.err"
  case "$lane" in
    immutable) grep -E 'E_IMMUTABLE' "$work/$lane.err" ;;
    unbound) grep -E 'E_UNBOUND' "$work/$lane.err" ;;
    wrong_type) grep -E 'E_TYPE' "$work/$lane.err" ;;
  esac
  echo "VRTL_LLVM_SET_REJECT lane=$lane"
done
echo 'VRTL_LLVM_SET_NEGATIVE_PASS cases=3'
