#!/usr/bin/env bash
# Real compiler IR -> fixture-only LLVM API transformation -> native guests.
set -euo pipefail
[[ $# == 3 ]]
compiler=$1
rewrite=$2
clang=$3
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
timeout 60s "$compiler" "$root/fixtures/ownership-bang-v1/borrow-tail-forward.atto" > "$tmp/before.ll"
timeout 30s "$rewrite" "$tmp/before.ll" "$tmp/after.ll"
extract_owner() {
    awk '/^define .*@local_owner\(/ { active=1; found++ } active { print } active && /^}/ {active=0} END {if(found!=1 || active) exit 1}' "$1"
}
extract_owner "$tmp/before.ll" > "$tmp/before.owner"
extract_owner "$tmp/after.ll" > "$tmp/after.owner"
grep -Eq 'call i64 @forward\(' "$tmp/before.owner"
grep -Eq 'call i64 @inspect\(' "$tmp/after.owner"
if grep -Eq 'call i64 @forward\(' "$tmp/after.owner"; then exit 1; fi
grep -Eq '^define .*@forward\(' "$tmp/after.ll"
# The owner must not become a tail caller and the pointer slot must survive.
if grep -Eq '(musttail|tail) call i64 @inspect\(' "$tmp/after.owner"; then exit 1; fi
grep -Eq 'alloca i64' "$tmp/after.owner"
for mode in before after; do
  for opt in 0 2; do
    timeout 60s "$clang" "-O$opt" -x ir "$tmp/$mode.ll" -o "$tmp/$mode-$opt"
    rc=0
    timeout 10s "$tmp/$mode-$opt" || rc=$?
    test "$rc" = 42
  done
done
# A valid LLVM module with a non-tail forwarding shape must reject.
sed 's/tail call i64 @inspect/call i64 @inspect/' "$tmp/before.ll" > "$tmp/negative.ll"
if cmp -s "$tmp/before.ll" "$tmp/negative.ll"; then exit 1; fi
if "$rewrite" "$tmp/negative.ll" "$tmp/rejected.ll"; then exit 1; fi
test ! -e "$tmp/rejected.ll"
echo 'LLVM_DIRECT_FORWARD_FIXTURE_PASS:4_native_executions_1_rejection'
