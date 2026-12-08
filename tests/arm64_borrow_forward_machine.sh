#!/usr/bin/env bash
# Verify the emitted machine code, without LLVM IR inlining or source substitution.
set -euo pipefail
[[ $# == 3 ]] || { echo 'usage: arm64_borrow_forward_machine.sh COMPILER LLC AARCH64_GCC' >&2; exit 2; }
[[ $(uname -s) == Linux && $(uname -m) == x86_64 ]]
compiler=$1
llc=$2
linker=$3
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
  timeout 60s "$llc" -mtriple=aarch64-unknown-linux-gnu -O=2 -filetype=obj "$tmp/guest.ll" -o "$tmp/guest.o"
  timeout 60s "$linker" -static -no-pie "$tmp/guest.o" -o "$tmp/guest"
  local caller target rc
  for pair in "$@"; do
    caller=${pair%%:*}
    target=${pair#*:}
    aarch64-linux-gnu-objdump --no-show-raw-insn -d --disassemble="$caller" "$tmp/guest" > "$tmp/dis"
    cat "$tmp/dis"
    # Require exactly one real instruction in this specific symbol; reject
    # empty/missing symbols, padding in symbol extent, moves, spills, loads,
    # calls or jumps to other targets. A jump through PLT is not accepted.
    awk -v caller="$caller" -v target="$target" '
      /^[[:xdigit:]]+ </ && substr($0,index($0,"<")) == "<" caller ">:" { found++ }
      /^[[:space:]]*[[:xdigit:]]+:/ {
        count++
        if ($0 ~ "[[:space:]]b[[:space:]]+[[:xdigit:]]+[[:space:]]+<" && substr($0,index($0,"<")) == "<" target ">") correct++
      }
      END { if (found != 1 || count != 1 || correct != 1) exit 1 }
    ' "$tmp/dis"
    echo "ATTO_AARCH64_ZERO_MOVE_FORWARD|caller=$caller|callee=$target|instructions=1|moves=0|spills=0"
  done
  rc=0
  timeout 10s qemu-aarch64 "$tmp/guest" > "$tmp/run.out" 2> "$tmp/run.err" || rc=$?
  test "$rc" = 42
  test ! -s "$tmp/run.err"
}
audit borrow-tail-forward.atto forward:inspect
audit borrow-class-forward.atto process:calculate process_explicit:calculate
audit borrow-multi-forward.atto forward_two:difference forward_six:sum_six
# The compiler's conservative hint must not certify a reordered or duplicated
# argument. Backend codegen may choose an ordinary legal tail call separately.
for caller in swapped duplicated; do
  awk -v name="$caller" '
    $0 ~ "^define .*@" name "\\(" { found++; active=1 }
    active && / (musttail|tail) call / { bad=1 }
    active && /call i64 @difference/ { calls++ }
    active && /^}/ { active=0 }
    END { if (found != 1 || calls != 1 || bad || active) exit 1 }
  ' "$tmp/guest.ll"
done
audit borrow-receiver-chain.atto Data.relay:Data.read Data.relay_again:Data.relay end_of_chain:Data.relay_again chain_three:end_of_chain chain_two:chain_three chain_one:chain_two
echo 'PASS real emitted AArch64 machine-code forwarding under QEMU (11 symbols, 4 guest executions); receiver and transitive chain; reordered and duplicate IR hint controls'
