#!/usr/bin/env bash
# Output printed before a scalar trap or abort must reach the pipe. The native String
# runtime prints from a writer thread, so an undrained trap loses lines at
# random: each guest prints LINES_PRINTED lines, traps, and is run RUNS times at O0 and
# O2. Guests that do not print must not import the drain.
set -euo pipefail
export LC_ALL=C
ulimit -c 0 || true
if [[ $# -ne 2 ]]; then
  echo "usage: $0 <oreslang-llvmc> <clang>" >&2
  exit 2
fi
compiler="$1"
clang="$2"
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
string_runtime="$root/src/main/cpp/oreslang/runtime/NativeStringRegion.c"
for executable in "$compiler" "$clang"; do
  [[ -x "$executable" ]] || { echo "not executable: $executable" >&2; exit 2; }
done
tmp="$(mktemp -d "${TMPDIR:-/tmp}/atto-trap-drain.XXXXXX")"
trap 'rm -rf "$tmp"' EXIT
LINES_PRINTED=100
RUNS=5

# name|fail(a) body|argument
cases='add|return a + 1;|9223372036854775807
sub|return a - 2;|-9223372036854775807
mul|return a * 2;|9223372036854775807
neg|int low = a - 1; return -low;|-9223372036854775807
div|return Integer.div_trunc(7, a);|0
rem|return Integer.rem(7, a);|0
shift|return 1 <<< a;|64'

# source_file <file> <body> <argument> <statement run LINES_PRINTED times>
source_file() {
  cat >"$1" <<EOF
fnc fail(int a): int { $2 }
fnc count(int n): int {
    $4
    if n == 1 { return 0; }
    return count(n - 1);
}
pub fnc main(): int {
    int counted = count($LINES_PRINTED);
    return fail($3) + counted;
}
EOF
}
build() { # <name>
  "$compiler" --target=host "$tmp/$1.atto" >"$tmp/$1.ll" || {
    echo "compiler rejected $1" >&2; exit 1; }
}

# repeat_guest <name> <opt> <expected status> <expected output> [extra object...]
# Native stdio admits pipes, not a redirected regular file; with pipefail the
# pipeline status is the guest status. stderr is merged so either stream counts.
repeat_guest() {
  local run status
  "$clang" "-O$2" -w -x ir "$tmp/$1.ll" -x none "${@:5}" "$tmp/runtime.o" -pthread -o "$tmp/loud"
  for ((run = 1; run <= RUNS; run++)); do
    status=0
    { "$tmp/loud" 2>&1 | cat >"$tmp/actual"; } 2>/dev/null || status=$?
    if [[ "$status" -ne "$3" ]] || ! cmp -s "$4" "$tmp/actual"; then
      echo "$1 at O$2, run $run: status=$status (expected $3)," \
        "$(wc -l <"$tmp/actual") of $LINES_PRINTED lines" >&2
      exit 1
    fi
  done
}

"$clang" -O2 -std=c11 -I "$root/src/main/cpp" -c "$string_runtime" -o "$tmp/runtime.o"
seq "$LINES_PRINTED" -1 1 >"$tmp/expected"
checked=0
while IFS='|' read -r name body argument; do
  source_file "$tmp/$name.atto" "$body" "$argument" 'stdio.println(n);'
  source_file "$tmp/$name-quiet.atto" "$body" "$argument" ''
  build "$name"
  build "$name-quiet"

  # Structure: every trap, not only the one this guest reaches, is drained.
  awk '/call void @llvm\.trap\(\)/ { traps++; if (previous !~ /call void @ores_string_panic_flush\(\)/) bad++ }
       { previous = $0 } END { exit !(traps && !bad) }' "$tmp/$name.ll" || {
    echo "$name: a trap is not preceded by the output drain" >&2; exit 1; }
  if grep -q 'ores_string' "$tmp/$name-quiet.ll"; then
    echo "$name: a guest without output imports the String runtime" >&2; exit 1
  fi

  for opt in 0 2; do
    # Linked without the String runtime: proves there is no new dependency and
    # gives the platform's trap signal (SIGILL or SIGTRAP) for this guest.
    "$clang" "-O$opt" -w -x ir "$tmp/$name-quiet.ll" -o "$tmp/quiet"
    signal=0
    { "$tmp/quiet"; } 2>/dev/null || signal=$?
    [[ "$signal" -eq 132 || "$signal" -eq 133 ]] || {
      echo "$name at O$opt: expected SIGILL or SIGTRAP, got status $signal" >&2; exit 1; }
    repeat_guest "$name" "$opt" "$signal" "$tmp/expected"
  done
  checked=$((checked + 1))
done <<<"$cases"

# Diagnostics use the second output lane; the drain has to cover it as well.
source_file "$tmp/stderr.atto" 'return a + 1;' 9223372036854775807 'stdio.err.write_line("e");'
build stderr
yes e | head -n "$LINES_PRINTED" >"$tmp/expected-stderr" || true
for opt in 0 2; do
  repeat_guest stderr "$opt" "$signal" "$tmp/expected-stderr"
done

# Reading past the end aborts inside the C array runtime, and generated aborts
# must be drained like traps. The array runtime must link without the String one.
array_guest() { # <name> <statement run LINES_PRINTED times>
  cat >"$tmp/$1.atto" <<EOF
fnc count(int n): int {
    $2
    if n == 1 { return 0; }
    return count(n - 1);
}
pub fnc main(): int {
    let mut Array<int> xs = new Array<int>();
    xs.add(5);
    int counted = count($LINES_PRINTED);
    return xs.get(7) + counted;
}
EOF
  build "$1"
}
"$clang" -O2 -std=c11 -I "$root/src/main/cpp" -c \
  "$root/src/main/cpp/oreslang/runtime/NativeIntArrayRegion.c" -o "$tmp/array.o"
array_guest array 'stdio.println(n);'
array_guest array-quiet ''
awk '/call void @(abort|oreslang_int_array_unhandled_resource_failure)\(/ { exits++; if (previous !~ /call void @ores_string_panic_flush\(\)/) bad++ }
     { previous = $0 } END { exit !(exits && !bad) }' "$tmp/array.ll" || {
  echo "array: an abort is not preceded by the output drain" >&2; exit 1; }
if grep -q 'ores_string' "$tmp/array-quiet.ll"; then
  echo "array: a guest without output imports the String runtime" >&2; exit 1
fi
"$clang" -w -x ir "$tmp/array-quiet.ll" -x none "$tmp/array.o" -pthread -o "$tmp/quiet"
status=0
{ "$tmp/quiet"; } 2>/dev/null || status=$?
[[ "$status" -eq 134 ]] || { echo "array: expected SIGABRT, got status $status" >&2; exit 1; }
for opt in 0 2; do
  repeat_guest array "$opt" 134 "$tmp/expected" "$tmp/array.o"
done

# A guest that uses strings but never prints has no writer to drain.
source_file "$tmp/silent.atto" 'return a + 1;' 9223372036854775807 'if "a" == "b" { return 1; }'
build silent
grep -q 'ores_string_region_begin' "$tmp/silent.ll"
if grep -q 'ores_string_panic_flush' "$tmp/silent.ll"; then
  echo "a guest that never prints imports the output drain" >&2; exit 1
fi

test "$checked" -eq 7
echo "trap output drain: $checked trap kinds x O0/O2 x $RUNS runs, stderr and array aborts passed"
