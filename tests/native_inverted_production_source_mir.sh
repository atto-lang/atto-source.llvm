#!/usr/bin/env bash
# Compile and execute LLVM IR emitted from real production Atto inverted main.
# Covers the restricted two-i64 and heterogeneous typed-source fixtures.
set -euo pipefail
ulimit -c 0
emitter="${1:?production source-to-MIR emitter}"
clang="${2:?Clang executable}"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
[[ -x "$emitter" && -f "$emitter" && ! -L "$emitter" ]] || {
  echo 'FAIL: production source emitter missing or symlinked' >&2; exit 1;
}
clang_path="$(command -v "$clang")"
clang_binary="$(readlink -f "$clang_path")"
[[ -x "$clang_binary" && -f "$clang_binary" && ! -L "$clang_binary" ]] || {
  echo 'FAIL: Clang executable could not be pinned' >&2; exit 1;
}

"$emitter" source-valid > "$tmp/valid.ll"
grep -Fq 'store i64 42' "$tmp/valid.ll"
grep -Fq 'load i64' "$tmp/valid.ll"
grep -Fq 'icmp ult i64 0' "$tmp/valid.ll"
"$clang_binary" -Werror -Wno-override-module -x ir "$tmp/valid.ll" -o "$tmp/valid"
set +e
"$tmp/valid"
valid_status=$?
set -e
[[ "$valid_status" -eq 42 ]] || {
  echo "FAIL: production source read/write returned $valid_status, expected 42" >&2; exit 1;
}
echo 'INVERTED_PRODUCTION_SOURCE_MIR valid_write_read=42 native_execution=true'

for mode in uninitialized capacity-oob; do
  "$emitter" "source-$mode" > "$tmp/$mode.ll"
  grep -Fq 'icmp ult i64' "$tmp/$mode.ll"
  grep -Fq 'call void @llvm.trap()' "$tmp/$mode.ll"
  "$clang_binary" -Werror -Wno-override-module -x ir "$tmp/$mode.ll" -o "$tmp/$mode"
  set +e
  "$tmp/$mode" >/dev/null 2>&1
  status=$?
  set -e
  # LLVM trap lowers to SIGILL or SIGTRAP on supported native targets.
  # Do not count arbitrary failures (including a segfault or launch failure).
  case "$status" in
    132|133) ;;
    *) echo "FAIL: production source $mode expected trap, got status $status" >&2; exit 1 ;;
  esac
  echo "INVERTED_PRODUCTION_SOURCE_MIR $mode trap_status=$status"
done

echo 'INVERTED_PRODUCTION_SOURCE_MIR_PASS production_parser=true typed_mir=true llvm_native=true valid=1 negative=2'
# Heterogeneous i64/bool/f64 source path. f64_bits deliberately exercises a
# NaN payload and negative zero; emitted loads must compare exact bits.
typed_count=0
for layout in aos soa aosoa soaos; do
  "$emitter" source-typed-native "$layout" > "$tmp/typed-$layout.ll"
  grep -Fq 'store i64 7' "$tmp/typed-$layout.ll"
  grep -Fq 'store i8 0' "$tmp/typed-$layout.ll"
  grep -Fq 'store double 0x7FF8000000000042' "$tmp/typed-$layout.ll"
  grep -Fq 'store double 0x8000000000000000' "$tmp/typed-$layout.ll"
  grep -Fq 'load double' "$tmp/typed-$layout.ll"
  grep -Fq 'bitcast double' "$tmp/typed-$layout.ll"
  "$clang_binary" -Werror -Wno-override-module -x ir "$tmp/typed-$layout.ll" -o "$tmp/typed-$layout"
  set +e
  "$tmp/typed-$layout"
  typed_status=$?
  set -e
  [[ "$typed_status" -eq 7 ]] || {
    echo "FAIL: heterogeneous source $layout returned $typed_status, expected 7" >&2; exit 1;
  }
  echo "INVERTED_PRODUCTION_SOURCE_MIR mixed_i64_bool_f64 layout=$layout result=7 exact_ieee754=true"
  typed_count=$((typed_count + 1))
done
[[ "$typed_count" -eq 4 ]]
# Exercise the public emitter defaults, not explicit SoA parameters.
"$emitter" source-typed-native > "$tmp/typed-default.ll"
cmp "$tmp/typed-default.ll" "$tmp/typed-soa.ll"
for opt in -O0 -O2; do
  "$clang_binary" "$opt" -Werror -Wno-override-module -x ir "$tmp/typed-default.ll" -o "$tmp/typed-default"
  set +e
  "$tmp/typed-default"
  status=$?
  set -e
  [[ "$status" -eq 7 ]]
done
echo "INVERTED_PRODUCTION_SOURCE_MIR default_soa_native=2"

echo 'INVERTED_PRODUCTION_SOURCE_MIR mixed_i64_bool_f64_layouts=4 exact_ieee754=true native_execution=true'

set +e
"$emitter" source-typed-reject >"$tmp/reject.out" 2>"$tmp/reject.err"
reject_status=$?
set -e
[[ "$reject_status" -eq 2 && ! -s "$tmp/reject.out" ]] || {
  echo "FAIL: typed MIR must reject with status 2 and no emitted IR; got $reject_status" >&2; exit 1;
}
grep -Fq 'typed inverted write scalar kind mismatch' "$tmp/reject.err"
echo "INVERTED_PRODUCTION_SOURCE_MIR typed_kind_mismatch_rejected=true status=$reject_status"

echo 'INVERTED_PRODUCTION_SOURCE_MIR_TYPED_PASS i64_bool_f64=true exact_payload_load_store=true wrong_kind_rejected=true native_execution=true'

