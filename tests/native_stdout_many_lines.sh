#!/usr/bin/env bash
# Printing must not use up the runtime's 65,536 string slots. Each program
# prints 150,000 lines, in rounds that keep the recursion shallow.
set -euo pipefail
export LC_ALL=C
if [[ $# -ne 2 ]]; then
  echo "usage: $0 <oreslang-llvmc> <clang>" >&2
  exit 2
fi
compiler="$1"
clang="$2"
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
tmp="$(mktemp -d "${TMPDIR:-/tmp}/atto-many-lines.XXXXXX")"
trap 'rm -rf "$tmp"' EXIT

"$clang" -O2 -std=c11 -I "$root/src/main/cpp" -c \
  "$root/src/main/cpp/oreslang/runtime/NativeStringRegion.c" -o "$tmp/runtime.o"

fail() { echo "$1" >&2; exit 1; }
check() { # <name> <print statement> <awk expression for the line of n>
  local name="$1" dir="$tmp/$1" opt
  mkdir "$dir"
  cat >"$dir/main.atto" <<EOF
fnc count(int n): int {
    $2
    if n == 1 { return 0; }
    return count(n - 1);
}
fnc rounds(int n): int {
    val int status = count(15000);
    if n == 1 { return status; }
    return rounds(n - 1);
}
pub fnc main(): int { return rounds(10); }
EOF
  awk "BEGIN { for (r = 0; r < 10; ++r) for (n = 15000; n; --n) print $3 }" >"$dir/expected"
  "$compiler" --target=host "$dir/main.atto" >"$dir/main.ll"
  for opt in 0 2; do
    "$clang" "-O$opt" -w -x ir "$dir/main.ll" -x none "$tmp/runtime.o" -pthread -o "$dir/main"
    "$dir/main" | cat >"$dir/actual" || fail "$name O$opt pipe: exit $?, $(wc -l <"$dir/actual") lines"
    cmp "$dir/expected" "$dir/actual" || fail "$name O$opt pipe: wrong output"
    "$dir/main" >"$dir/actual" || fail "$name O$opt file: exit $?, $(wc -l <"$dir/actual") lines"
    cmp "$dir/expected" "$dir/actual" || fail "$name O$opt file: wrong output"
    "$dir/main" >/dev/null || fail "$name O$opt /dev/null: exit $?"
  done
}
# Independent programs, so build and run them at the same time.
pids=()
check int 'stdio.println(n);' 'n' & pids+=($!)
check bool 'stdio.println(n == 1);' '(n == 1 ? "true" : "false")' & pids+=($!)
check literal 'stdio.println("tick");' '"tick"' & pids+=($!)
check record 'stdio.println("n=", n, " last=", n == 1);' '"n=" n " last=" (n == 1 ? "true" : "false")' & pids+=($!)
check log 'stdio.log("n", n, n == 1);' '"n " n " " (n == 1 ? "true" : "false")' & pids+=($!)
failed=0
for pid in "${pids[@]}"; do wait "$pid" || failed=1; done
[[ $failed -eq 0 ]] || fail "stdout many lines: a program failed"
echo "stdout many lines: 150000 ints, bools, literals, records and logs passed at O0/O2 to a pipe, a file and /dev/null"
