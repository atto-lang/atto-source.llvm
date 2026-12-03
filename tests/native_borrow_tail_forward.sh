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
# Compile the actual requested surface syntax and compare implicit/explicit loans.
timeout 60s "$compiler" "$root/fixtures/ownership-bang-v1/borrow-class-forward.atto" > "$tmp/guest.ll" 2> "$tmp/compile.err"
test ! -s "$tmp/compile.err"
for fn in process process_explicit; do
  extract "$fn" > "$tmp/$fn"
  grep -Eq 'tail call i64 @calculate\(ptr %data\)' "$tmp/$fn"
  if grep -Eq '(^|[[:space:]])(alloca|store)([[:space:]]|$)' "$tmp/$fn"; then exit 1; fi
done
# Exact same emitted function body after normalizing just the symbol.
sed 's/@process_explicit(/@process(/' "$tmp/process_explicit" | sed 's/ !atto.source.routine_id.v1 ![0-9]*//g' > "$tmp/explicit.norm"
sed 's/ !atto.source.routine_id.v1 ![0-9]*//g' "$tmp/process" > "$tmp/implicit.norm"
diff -u "$tmp/implicit.norm" "$tmp/explicit.norm"
for opt in 0 2; do
  timeout 60s "$clang" "-O$opt" -x ir "$tmp/guest.ll" -o "$tmp/class-$opt"
  rc=0
  timeout 10s "$tmp/class-$opt" > "$tmp/run.out" 2> "$tmp/run.err" || rc=$?
  test "$rc" = 42
  test ! -s "$tmp/run.err"
done
# A plain argument may not acquire exclusive authority, and a plain owner
# must not silently opt into the broader borrow-default migration.
for kind in escalation owner spaced; do
  case "$kind" in
    escalation)
      sed 's/fnc calculate(borrow! Data/fnc calculate(borrow! mut Data/' "$root/fixtures/ownership-bang-v1/borrow-class-forward.atto" > "$tmp/$kind.atto" ;;
    owner)
      sed 's/process(borrow! data)/process(data)/' "$root/fixtures/ownership-bang-v1/borrow-class-forward.atto" > "$tmp/$kind.atto" ;;
    spaced)
      sed 's/borrow! Data/borrow ! Data/' "$root/fixtures/ownership-bang-v1/borrow-class-forward.atto" > "$tmp/$kind.atto" ;;
  esac
  rc=0
  timeout 60s "$compiler" "$tmp/$kind.atto" > "$tmp/negative.ll" 2> "$tmp/negative.err" || rc=$?
  test "$rc" = 1
  test ! -s "$tmp/negative.ll"
  test -s "$tmp/negative.err"
  if [[ "$kind" != spaced ]]; then
    grep -F 'borrowed argument requires explicit' "$tmp/negative.err"
  fi
done
echo 'PASS canonical class formal forwarding; implicit/explicit IR equal; O0/O2 exit 42; 3 rejection controls'
