#!/usr/bin/env bash
# Verify the emitted machine code, without LLVM IR inlining or source substitution.
set -euo pipefail
[[ $# == 3 ]] || { echo 'usage: native_borrow_forward_machine.sh COMPILER LLC CLANG' >&2; exit 2; }
[[ $(uname -s) == Linux && $(uname -m) == x86_64 ]]
compiler=$1
llc=$2
clang=$3
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
audit() {
  local fixture=$1
  shift
  timeout 60s "$compiler" "$root/fixtures/ownership-bang-v1/$fixture" > "$tmp/guest.ll" 2> "$tmp/compile.err"
  test ! -s "$tmp/compile.err"
  # llc runs target code generation directly on compiler-produced IR; no
  # mid-end inlining, no hand-written replacement or annotation of the IR.
  timeout 60s "$llc" -mtriple=x86_64-unknown-linux-gnu -O=2 -filetype=obj "$tmp/guest.ll" -o "$tmp/guest.o"
  timeout 60s "$clang" -no-pie "$tmp/guest.o" -o "$tmp/guest"
  local caller target rc
  for pair in "$@"; do
    caller=${pair%%:*}
    target=${pair#*:}
    objdump --no-show-raw-insn -d --disassemble="$caller" "$tmp/guest" > "$tmp/dis"
    cat "$tmp/dis"
    # Require exactly one real instruction in this specific symbol; reject
    # empty/missing symbols, padding in symbol extent, moves, spills, loads,
    # calls or jumps to other targets. A jump through PLT is not accepted.
    awk -v caller="$caller" -v target="$target" '
      $0 ~ "^[[:xdigit:]]+ <" caller ">:$" { found++ }
      /^[[:space:]]*[[:xdigit:]]+:/ {
        count++
        if ($0 ~ "[[:space:]]jmp[q]?[[:space:]]+[[:xdigit:]]+[[:space:]]+<" target ">[[:space:]]*$") correct++
      }
      END { if (found != 1 || count != 1 || correct != 1) exit 1 }
    ' "$tmp/dis"
    echo "ATTO_X86_64_ZERO_MOVE_FORWARD|caller=$caller|callee=$target|instructions=1|moves=0|spills=0"
  done
  rc=0
  timeout 10s "$tmp/guest" > "$tmp/run.out" 2> "$tmp/run.err" || rc=$?
  test "$rc" = 42
  test ! -s "$tmp/run.err"
}
audit borrow-tail-forward.atto forward:inspect
audit borrow-class-forward.atto process:calculate process_explicit:calculate
echo 'PASS real emitted x86-64 machine-code forwarding (3 symbols, 2 guest executions)'
