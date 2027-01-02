#!/usr/bin/env bash
# run.sh FILE: compile one select-arms program to LLVM IR, build it natively and
# print what main returned. Used by check-corpus.mjs.
#   COMPILER=rust  the Rust atto-llvm (ATTO_LLVM)
#   COMPILER=cpp   the C++ oreslang-llvmc (ORESLANG_LLVMC)
# CLANG selects the clang that builds the IR.
set -euo pipefail
root="$(cd "$(dirname "$0")/../.." && pwd)"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
if [ "${COMPILER:-rust}" = cpp ]; then
  "${ORESLANG_LLVMC:-$root/build/oreslang-llvmc}" --select-arms-v1 "$1" > "$work/guest.ll"
else
  "${ATTO_LLVM:-$root/target/debug/atto-llvm}" "$1" -o "$work/guest.ll" --emit-llvm --select-arms-v1
fi
# Both compilers end main with a 32-bit exit status. Print the whole i64 from
# the guest function that it calls.
if [ "${COMPILER:-rust}" = cpp ]; then
  entry=__oreslang_guest_main
else
  entry="$(sed -n 's/.*%answer = call i64 @\(atto_func_[0-9]*\)().*/\1/p' "$work/guest.ll")"
fi
sed -i.bak -e 's/^define i32 @main(/define i32 @atto_exit_status(/' \
  -e "s/^define internal i64 @$entry()/define i64 @$entry()/" "$work/guest.ll"
printf '#include <stdio.h>\nlong long %s(void);\nint main(void) { printf("%%lld\\n", %s()); return 0; }\n' "$entry" "$entry" > "$work/host.c"
"${CLANG:-clang}" -O2 -Wno-override-module "$work/host.c" "$work/guest.ll" -o "$work/guest"
"$work/guest"
