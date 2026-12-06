#!/usr/bin/env bash
# Compile and execute LLVM IR emitted from real production Atto inverted main.
# This exact source slice supports only two i64 fields in the current parser.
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
  [[ "$status" -ne 0 ]] || {
    echo "FAIL: production source $mode row escaped runtime bounds guard" >&2; exit 1;
  }
  echo "INVERTED_PRODUCTION_SOURCE_MIR $mode trap_status=$status"
done

echo 'INVERTED_PRODUCTION_SOURCE_MIR_PASS production_parser=true typed_mir=true llvm_native=true valid=1 negative=2'
