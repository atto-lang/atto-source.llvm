#!/usr/bin/env bash
# A compiled program may print far more lines than the runtime's 1,024-record
# queue holds. It must wait for its output, not fail, and a reader that never
# reads must still end the run with a nonzero status.
set -euo pipefail
export LC_ALL=C
if [[ $# -ne 2 ]]; then
  echo "usage: $0 <oreslang-llvmc> <clang>" >&2
  exit 2
fi
compiler="$1"
clang="$2"
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
tmp="$(mktemp -d "${TMPDIR:-/tmp}/atto-backpressure.XXXXXX")"
holder=
trap '[[ -z "$holder" ]] || kill "$holder" 2>/dev/null || true; rm -rf "$tmp"' EXIT
LINES_PRINTED=20000

cat >"$tmp/many.atto" <<EOF
fnc count(int n): int {
    stdio.println(n);
    if n == 1 { return 0; }
    return count(n - 1);
}
pub fnc main(): int { return count($LINES_PRINTED); }
EOF
seq "$LINES_PRINTED" -1 1 >"$tmp/expected"
same() { # <label>
  cmp "$tmp/expected" "$tmp/actual" || { echo "$1: wrong output" >&2; exit 1; }
}
"$clang" -O2 -std=c11 -I "$root/src/main/cpp" -c \
  "$root/src/main/cpp/oreslang/runtime/NativeStringRegion.c" -o "$tmp/runtime.o"
"$compiler" --target=host "$tmp/many.atto" >"$tmp/many.ll"
for opt in 0 2; do
  "$clang" "-O$opt" -w -x ir "$tmp/many.ll" -x none "$tmp/runtime.o" -pthread -o "$tmp/many"
  # Any nonzero guest status ends the script through set -e and pipefail.
  "$tmp/many" | cat >"$tmp/actual"
  same "O$opt pipe"
  "$tmp/many" | { sleep 1; cat; } >"$tmp/actual"
  same "O$opt slow pipe"
  "$tmp/many" >"$tmp/actual"
  same "O$opt file"
  "$tmp/many" >/dev/null
done

# sleep holds the read end open and never reads.
mkfifo "$tmp/stuck"
sleep 60 <"$tmp/stuck" &
holder=$!
start=$SECONDS
status=0
"$tmp/many" >"$tmp/stuck" || status=$?
elapsed=$((SECONDS - start))
if [[ $status -ne 1 || $elapsed -lt 4 || $elapsed -gt 40 ]]; then
  echo "stuck reader: exit $status after ${elapsed}s, expected exit 1 after about 5s" >&2
  exit 1
fi
echo "stdout backpressure: pipe, slow pipe, file and /dev/null passed at O0/O2; stuck reader failed after ${elapsed}s"
