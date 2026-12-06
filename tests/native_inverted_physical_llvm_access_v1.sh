#!/usr/bin/env bash
# Compile and execute real LLVM load/store IR emitted from typed physical cells.
# This proves the specialized host codegen primitive only, not .atto frontend
# integration, runtime ownership, actor safety, or cross-backend parity.
set -euo pipefail
ulimit -c 0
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
    for row in 0 1 2 3 4; do
      ir="$tmp/$layout-$field-$row.ll"
      binary="$tmp/$layout-$field-$row"
      "$emitter" "$layout" "$field" "$row" > "$ir"
      [[ -s "$ir" ]] || { echo "FAIL: empty LLVM IR $layout/$field/$row" >&2; exit 1; }
      grep -Fq 'icmp ult i64 %row, 5' "$ir"
      grep -Fq "call i64 @atto_layout_roundtrip(i64 $row," "$ir"
      grep -Fq '%offset.matches = icmp eq i64 %access.offset, %expected.offset' "$ir"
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
      "$binary"
      echo "LLVM_TYPED_ACCESS layout=$layout field=$field row=$row exact_payload_status=0"
      count=$((count + 1))
    done

    # Compile an out-of-bounds invocation; the generated runtime row guard
    # must trap rather than reaching an inbounds GEP.
    invalid_ir="$tmp/$layout-$field-oob.ll"
    invalid_bin="$tmp/$layout-$field-oob"
    "$emitter" "$layout" "$field" 5 > "$invalid_ir"
    grep -Fq 'icmp ult i64 %row, 5' "$invalid_ir"
    grep -Fq 'call void @atto_layout_roundtrip(i64 5, i64 0)' "$invalid_ir"
    "$clang_binary" -Werror -Wno-override-module -x ir "$invalid_ir" -o "$invalid_bin"
    set +e
    "$invalid_bin" >/dev/null 2>&1
    invalid_status=$?
    set -e
    if [[ "$invalid_status" -eq 0 ]]; then
      echo "FAIL: out-of-bounds row admitted for $layout/$field" >&2
      exit 1
    fi
    echo "LLVM_TYPED_ACCESS layout=$layout field=$field out_of_bounds_trap_status=$invalid_status"
  done
done
[[ "$count" -eq 60 ]]
echo 'INVERTED_PHYSICAL_LLVM_ACCESS_V1_PASS valid_invocations=60 invalid_invocations=12 layouts=4 scalar_types=3 runtime_address_oracle=true bounds_trap=true native_execution=true'
