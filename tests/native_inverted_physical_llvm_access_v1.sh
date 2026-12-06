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
tail_count=0
for layout in aos soa aosoa soaos; do
  for field in id enabled weight; do
    for row in 0 1 2 3 4; do
      ir="$tmp/$layout-$field-$row.ll"
      binary="$tmp/$layout-$field-$row"
      "$emitter" "$layout" "$field" "$row" 5 > "$ir"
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

    # Invalid accesses must be rejected by the typed owner's permit issuer
    # before LLVM IR is emitted. A failed access must publish no partial IR.
    invalid_out="$tmp/$layout-$field-oob.stdout"
    invalid_err="$tmp/$layout-$field-oob.stderr"
    set +e
    "$emitter" "$layout" "$field" 5 5 > "$invalid_out" 2> "$invalid_err"
    invalid_status=$?
    set -e
    if [[ "$invalid_status" -ne 2 || -s "$invalid_out" ]] ||
       ! grep -Fq 'INVERTED_LLVM_ACCESS_REJECTED:' "$invalid_err"; then
      echo "FAIL: capacity out-of-bounds access was not denied before IR emission for $layout/$field" >&2
      cat "$invalid_err" >&2
      exit 1
    fi
    echo "LLVM_TYPED_ACCESS layout=$layout field=$field capacity_oob_pre_codegen_denial_status=$invalid_status"

    # Capacity remains five, but only two rows are initialized. The owner
    # permit must reject row two, despite its physical address being allocated.
    tail_out="$tmp/$layout-$field-tail.stdout"
    tail_err="$tmp/$layout-$field-tail.stderr"
    set +e
    "$emitter" "$layout" "$field" 2 2 > "$tail_out" 2> "$tail_err"
    tail_status=$?
    set -e
    if [[ "$tail_status" -ne 2 || -s "$tail_out" ]] ||
       ! grep -Fq 'INVERTED_LLVM_ACCESS_REJECTED:' "$tail_err"; then
      echo "FAIL: uninitialized logical-tail access was not denied before IR emission for $layout/$field" >&2
      cat "$tail_err" >&2
      exit 1
    fi
    echo "LLVM_TYPED_ACCESS layout=$layout field=$field uninitialized_tail_pre_codegen_denial_status=$tail_status"
    tail_count=$((tail_count + 1))
  done
done
[[ "$count" -eq 60 && "$tail_count" -eq 12 ]]
echo 'INVERTED_PHYSICAL_LLVM_ACCESS_V1_PASS valid_invocations=60 capacity_oob_pre_codegen_denials=12 uninitialized_tail_pre_codegen_denials=12 layouts=4 scalar_types=3 runtime_address_oracle=true logical_length_guard=true native_execution=true'
