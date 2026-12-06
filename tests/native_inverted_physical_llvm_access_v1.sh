#!/usr/bin/env bash
# Compile and execute real LLVM load/store IR emitted from typed physical cells.
# This proves the specialized host codegen primitive only, not .atto frontend
# integration, runtime ownership, actor safety, or cross-backend parity.
set -euo pipefail
trap 'status=$?; printf "LLVM_TEST_COMMAND_FAILED status=%s line=%s command=%q\\n" "$status" "$LINENO" "$BASH_COMMAND" >&2; exit "$status"' ERR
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

    # Compile an out-of-bounds invocation; the generated runtime row guard
    # must trap rather than reaching an inbounds GEP.
    invalid_ir="$tmp/$layout-$field-oob.ll"
    invalid_bin="$tmp/$layout-$field-oob"
    "$emitter" "$layout" "$field" 5 5 > "$invalid_ir"
    grep -Fq 'icmp ult i64 %row, 5' "$invalid_ir"
    if ! grep -Fq 'call i64 @atto_layout_roundtrip(i64 5, i64 0)' "$invalid_ir"; then
      echo "FAIL: out-of-bounds call was not emitted for $layout/$field" >&2
      grep -n 'atto_layout_roundtrip' "$invalid_ir" >&2 || true
      exit 1
    fi
    "$clang_binary" -Werror -Wno-override-module -x ir "$invalid_ir" -o "$invalid_bin"
    if "$invalid_bin" >/dev/null 2>&1; then
      invalid_status=0
    else
      invalid_status=$?
    fi
    if [[ "$invalid_status" -eq 0 ]]; then
      echo "FAIL: out-of-bounds row admitted for $layout/$field" >&2
      exit 1
    fi
    echo "LLVM_TYPED_ACCESS layout=$layout field=$field out_of_bounds_trap_status=$invalid_status"

    # Capacity remains five, but only two rows are initialized. Row two must
    # trap even though it falls within the allocated physical address range.
    tail_ir="$tmp/$layout-$field-uninitialized-tail.ll"
    tail_bin="$tmp/$layout-$field-uninitialized-tail"
    "$emitter" "$layout" "$field" 2 2 > "$tail_ir"
    grep -Fq 'icmp ult i64 %row, 2' "$tail_ir"
    if ! grep -Fq 'call i64 @atto_layout_roundtrip(i64 2, i64 0)' "$tail_ir"; then
      echo "FAIL: logical-tail call was not emitted for $layout/$field" >&2
      grep -n 'atto_layout_roundtrip' "$tail_ir" >&2 || true
      exit 1
    fi
    "$clang_binary" -Werror -Wno-override-module -x ir "$tail_ir" -o "$tail_bin"
    if "$tail_bin" >/dev/null 2>&1; then
      tail_status=0
    else
      tail_status=$?
    fi
    if [[ "$tail_status" -eq 0 ]]; then
      echo "FAIL: uninitialized row admitted for $layout/$field" >&2
      exit 1
    fi
    echo "LLVM_TYPED_ACCESS layout=$layout field=$field uninitialized_tail_trap_status=$tail_status"
    tail_count=$((tail_count + 1))
  done
done

# Every supported physical layout must preserve arbitrary IEEE-754 payload bits.
payload_count=0
for layout in aos soa aosoa soaos; do
  for payload in 8000000000000000 7ff8000000000042 7ff0000000000000 fff0000000000000 0000000000000001; do
    upper="$(printf '%s' "$payload" | tr '[:lower:]' '[:upper:]')"
    ir="$tmp/$layout-f64-$payload.ll"
    binary="$tmp/$layout-f64-$payload"
    "$emitter" "$layout" weight 1 5 "$payload" > "$ir"
    grep -Fq "store double 0x$upper, ptr %cell, align 8" "$ir"
    grep -Fq 'load double, ptr %cell, align 8' "$ir"
    grep -Fq '%loaded.bits = bitcast double %loaded to i64' "$ir"
    "$clang_binary" -Werror -Wno-override-module -x ir "$ir" -o "$binary"
    "$binary"
    echo "LLVM_TYPED_ACCESS layout=$layout field=weight payload_bits=$upper exact=true"
    payload_count=$((payload_count + 1))
  done
done
[[ "$count" -eq 60 && "$tail_count" -eq 12 && "$payload_count" -eq 20 ]]
echo 'INVERTED_PHYSICAL_LLVM_ACCESS_V1_PASS valid_invocations=60 capacity_oob_traps=12 uninitialized_tail_traps=12 f64_payloads=20 layouts=4 scalar_types=3 runtime_address_oracle=true logical_length_guard=true ieee754_bit_preservation=true native_execution=true'
