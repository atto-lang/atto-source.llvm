#!/usr/bin/env bash
# Compile and execute real LLVM load/store IR emitted from typed physical cells.
# This proves the specialized host codegen primitive only, not .atto frontend
# integration, runtime ownership, actor safety, or cross-backend parity.
set -euo pipefail
emitter="${1:?typed LLVM IR emitter executable}"
clang="${2:?Clang executable}"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
[[ -x "$emitter" && -f "$emitter" && ! -L "$emitter" ]] || {
  echo 'FAIL: typed LLVM IR emitter missing or symlinked' >&2; exit 1;
}
clang_path="$(command -v "$clang")"
clang_binary="$(readlink -f "$clang_path")"
[[ -x "$clang_binary" && -f "$clang_binary" && ! -L "$clang_binary" ]] || {
  echo 'FAIL: Clang toolchain executable could not be pinned' >&2; exit 1;
}
count=0
for layout in aos soa aosoa soaos; do
  for field in id enabled weight; do
    expected=0
    ir="$tmp/$layout-$field.ll"
    binary="$tmp/$layout-$field"
    "$emitter" "$layout" "$field" > "$ir"
    [[ -s "$ir" ]] || { echo "FAIL: empty LLVM IR $layout/$field" >&2; exit 1; }
    grep -Fq 'icmp ult i64 %row, 5' "$ir"
    grep -Fq 'call i64 @atto_layout_roundtrip(i64 4)' "$ir"
    grep -Fq '%expected.payload = add i64 0,' "$ir"
    grep -Fq '%matches = icmp eq i64 %value, %expected.payload' "$ir"
    if [[ "$layout" == "aosoa" ]]; then
      grep -Fq 'udiv i64 %row, 4' "$ir"
      grep -Fq 'urem i64 %row, 4' "$ir"
      grep -Fq 'mul i64 %tile.index' "$ir"
    else
      grep -Fq 'mul i64 %row' "$ir"
    fi
    case "$field" in
      id)
        grep -Fq 'store i64 42, ptr %cell, align 8' "$ir"
        grep -Fq 'load i64, ptr %cell, align 8' "$ir" ;;
      enabled)
        grep -Fq 'store i8 1, ptr %cell, align 1' "$ir"
        grep -Fq 'load i8, ptr %cell, align 1' "$ir"
        grep -Fq 'call void @llvm.trap()' "$ir" ;;
      weight)
        grep -Fq 'store double 0x4045400000000000, ptr %cell, align 8' "$ir"
        grep -Fq 'load double, ptr %cell, align 8' "$ir"
        grep -Fq 'bitcast double %loaded to i64' "$ir" ;;
    esac
    "$clang_binary" -Werror -Wno-override-module -x ir "$ir" -o "$binary"
    set +e
    "$binary"
    actual=$?
    set -e
    if [[ "$actual" -ne "$expected" ]]; then
      echo "FAIL: $layout/$field returned $actual, expected exact payload status $expected" >&2
      exit 1
    fi
    echo "LLVM_TYPED_ACCESS layout=$layout field=$field exact_payload_status=$actual"
    count=$((count + 1))
  done
done
[[ "$count" -eq 12 ]]
echo 'INVERTED_PHYSICAL_LLVM_ACCESS_V1_PASS modules=12 layouts=4 scalar_types=3 exact_payload_roundtrip=true native_execution=true'
