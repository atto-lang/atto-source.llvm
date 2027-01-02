#!/usr/bin/env bash
# A compiled program prints the same bytes and exits 0 whether its output goes
# to a pipe, a regular file or /dev/null. native_stdout_backpressure.sh covers
# more lines than the runtime's queue holds.
set -euo pipefail
export LC_ALL=C
if [[ $# -ne 2 ]]; then
  echo "usage: $0 <oreslang-llvmc> <clang>" >&2
  exit 2
fi
compiler="$1"
clang="$2"
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
tmp="$(mktemp -d "${TMPDIR:-/tmp}/atto-stdout.XXXXXX")"
trap 'rm -rf "$tmp"' EXIT
LINES_PRINTED=500

cat >"$tmp/out.atto" <<EOF
fnc count(int n): int {
    stdio.println(n);
    if n == 1 { return 0; }
    return count(n - 1);
}
pub fnc main(): int { return count($LINES_PRINTED); }
EOF
cat >"$tmp/both.atto" <<'EOF'
pub fnc main(): void {
    stdio.println("out");
    stdio.err.write_line("err");
    stdio.println("last");
}
EOF
seq "$LINES_PRINTED" -1 1 >"$tmp/out.expected"
printf 'out\nerr\nlast\n' >"$tmp/both.expected"
printf 'out\nlast\n' >"$tmp/both.stdout"
echo err >"$tmp/both.stderr"

same() { # <label> <expected> <actual>
  cmp "$2" "$3" || { echo "$1: wrong output" >&2; exit 1; }
}
"$clang" -O2 -std=c11 -I "$root/src/main/cpp" -c \
  "$root/src/main/cpp/oreslang/runtime/NativeStringRegion.c" -o "$tmp/runtime.o"
for name in out both; do
  "$compiler" --target=host "$tmp/$name.atto" >"$tmp/$name.ll"
done
for opt in 0 2; do
  for name in out both; do
    "$clang" "-O$opt" -w -x ir "$tmp/$name.ll" -x none "$tmp/runtime.o" -pthread -o "$tmp/$name"
    # Any nonzero guest status ends the script through set -e and pipefail.
    "$tmp/$name" 2>&1 | cat >"$tmp/actual"
    same "$name O$opt pipe" "$tmp/$name.expected" "$tmp/actual"
    "$tmp/$name" >"$tmp/actual" 2>&1
    same "$name O$opt file" "$tmp/$name.expected" "$tmp/actual"
    echo before >"$tmp/actual"
    "$tmp/$name" >>"$tmp/actual" 2>&1
    same "$name O$opt append" <(echo before; cat "$tmp/$name.expected") "$tmp/actual"
    "$tmp/$name" >/dev/null 2>&1
  done
  "$tmp/both" >"$tmp/stdout" 2>"$tmp/stderr"
  same "O$opt separate stdout" "$tmp/both.stdout" "$tmp/stdout"
  same "O$opt separate stderr" "$tmp/both.stderr" "$tmp/stderr"
  "$tmp/both" >/dev/null 2>"$tmp/stderr"
  same "O$opt stderr beside /dev/null" "$tmp/both.stderr" "$tmp/stderr"
  # A failed write must still be reported by the exit status.
  if [[ -c /dev/full ]] && "$tmp/out" >/dev/full; then
    echo "O$opt: a full device was reported as success" >&2; exit 1
  fi
done
echo "stdout destinations: pipe, file, append and /dev/null passed at O0/O2"
