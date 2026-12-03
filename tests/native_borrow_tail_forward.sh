#!/usr/bin/env bash
# Compiler-backed gate. SSA identity does not prove physical register reuse.
set -euo pipefail
[[ $# == 2 ]] || { echo 'usage: native_borrow_tail_forward.sh COMPILER CLANG' >&2; exit 2; }
compiler=$1
clang=$2
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
timeout 60s "$compiler" "$root/fixtures/ownership-bang-v1/borrow-tail-forward.atto" > "$tmp/guest.ll" 2> "$tmp/compile.err"
test ! -s "$tmp/compile.err"
extract() {
  awk -v name="$1" '
    $0 ~ "^define .*@" name "\\(" { found++; active=1 }
    active { print }
    active && /^}/ { active=0 }
    END { if (found != 1 || active) exit 1 }
  ' "$tmp/guest.ll"
}
extract forward > "$tmp/forward"
extract local_owner > "$tmp/owner"
grep -Eq '^define .*@forward\(ptr %value\)' "$tmp/forward"
grep -Eq 'tail call i64 @inspect\(ptr %value\)' "$tmp/forward"
if grep -Eq '(^|[[:space:]])(alloca|store)([[:space:]]|$)' "$tmp/forward"; then
  echo 'borrow forwarding materialized a stack copy' >&2; exit 1
fi
grep -Eq 'call i64 @forward\(' "$tmp/owner"
if grep -Eq '(musttail|tail) call i64 @forward\(' "$tmp/owner"; then
  echo 'stack owner incorrectly tail-forwarded' >&2; exit 1
fi
for opt in 0 2; do
  timeout 60s "$clang" "-O$opt" -x ir "$tmp/guest.ll" -o "$tmp/guest-$opt"
  rc=0
  timeout 10s "$tmp/guest-$opt" > "$tmp/run.out" 2> "$tmp/run.err" || rc=$?
  test "$rc" = 42
  test ! -s "$tmp/run.err"
done
echo 'PASS real borrow tail-forward IR and O0/O2 execution; physical register allocation unclaimed'
