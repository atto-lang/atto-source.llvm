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
# Source-free valid IR controls are separate from actual Atto guest evidence.
cat > "$tmp/control.ll" <<'IR'
define i64 @inspect(ptr %p) {
  %v = load i64, ptr %p
  ret i64 %v
}
define i64 @forward(ptr %p) {
  %v = tail call i64 @inspect(ptr %p)
  ret i64 %v
}
define i64 @local_owner(i64 %x) {
  %p = alloca i64
  store i64 %x, ptr %p
  %v = call i64 @forward(ptr %p)
  ret i64 %v
}
define i32 @main() {
  %v = call i64 @local_owner(i64 42)
  %r = trunc i64 %v to i32
  ret i32 %r
}
IR
"$rewrite" "$tmp/control.ll" "$tmp/control-after.ll"
for mode in volatile atomic recursive extra; do
    case "$mode" in
      volatile) sed 's/load i64, ptr %p/load volatile i64, ptr %p/' "$tmp/control.ll" ;;
      atomic) sed 's/load i64, ptr %p/load atomic i64, ptr %p monotonic, align 8/' "$tmp/control.ll" ;;
      recursive) sed 's/load i64, ptr %p/call i64 @forward(ptr %p)/' "$tmp/control.ll" ;;
      extra) sed 's/%v = load i64, ptr %p/%unused = add i64 1, 2\n  %v = load i64, ptr %p/' "$tmp/control.ll" ;;
    esac > "$tmp/$mode.ll"
    # Require a valid LLVM module independently of the adapter rejection.
    "$clang" -x ir -c "$tmp/$mode.ll" -o "$tmp/$mode.o"
    if "$rewrite" "$tmp/$mode.ll" "$tmp/$mode-out.ll"; then exit 1; fi
    test ! -e "$tmp/$mode-out.ll"
done
echo 'LLVM_DIRECT_FORWARD_FIXTURE_PASS:4_native_executions_1_source_rejection_4_source_free_rejections'
