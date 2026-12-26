#!/usr/bin/env bash
set -euo pipefail
export LC_ALL=C
ulimit -c 0 || true
if [[ $# -ne 2 ]]; then
  echo "usage: $0 <oreslang-llvmc> <clang>" >&2
  exit 2
fi
compiler="$1"
clang="$2"
fixtures="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/fixtures/logical-punctuation-v1"
tmp="$(mktemp -d "${TMPDIR:-/tmp}/atto-punct-ops.XXXXXX")"
trap 'rm -rf "$tmp"' EXIT
for executable in "$compiler" "$clang"; do
  if [[ ! -x "$executable" ]]; then
    echo "compiler or clang not executable: $executable" >&2
    exit 2
  fi
done
# Portable wall-clock limits: GNU timeout, Homebrew gtimeout, or a perl alarm
# fallback (macOS has no timeout(1)). Exit codes mirror GNU timeout: 124 on
# expiry, 128+signal when the child dies by a signal.
if ! command -v timeout >/dev/null; then
  if command -v gtimeout >/dev/null; then
    timeout() { gtimeout "$@"; }
  else
    timeout() {
      local secs="${1%s}"; shift
      perl -e 'my $t = shift; my $pid = fork(); die "fork: $!" unless defined $pid;
               if (!$pid) { exec @ARGV; exit 127 }
               $SIG{ALRM} = sub { kill "KILL", $pid; waitpid($pid, 0); exit 124 };
               alarm $t; waitpid($pid, 0); my $s = $?;
               exit(($s & 127) ? 128 + ($s & 127) : ($s >> 8))' "$secs" "$@"
    }
  fi
fi
# The stdio reactor needs a pipe. Preserve both pipeline statuses: pipefail
# alone returns the rightmost failure, not necessarily the guest exit code.
expect_guest_output() {
  local binary="$1" expected="$2" prefix="$3" label="$4"
  local -a pipeline_status
  if timeout 20s "$binary" 2>"$prefix.stderr" | cat >"$prefix.stdout"; then
    pipeline_status=("${PIPESTATUS[@]}")
  else
    pipeline_status=("${PIPESTATUS[@]}")
  fi
  if [[ "${pipeline_status[0]}" -ne 42 || "${pipeline_status[1]}" -ne 0 || -s "$prefix.stderr" ]] ||
      ! cmp -s "$expected" "$prefix.stdout"; then
    echo "$label: guest=${pipeline_status[0]} capture=${pipeline_status[1]}" >&2
    return 1
  fi
}

ir="$tmp/positive.ll"
if ! timeout 40s "$compiler" --target=host "$fixtures/scalar-parity.atto" > "$ir"; then
  echo "native compiler rejected positive .atto source" >&2
  exit 1
fi
if [[ ! -s "$ir" ]]; then
  echo "native compiler emitted empty IR" >&2
  exit 1
fi
for opt in 0 2; do
  binary="$tmp/native-O$opt"
  timeout 40s "$clang" "-O$opt" -x ir "$ir" -o "$binary"
  status=0
  timeout 20s "$binary" >"$tmp/native-O$opt.stdout" 2>"$tmp/native-O$opt.stderr" || status=$?
  if [[ -s "$tmp/native-O$opt.stdout" ]]; then
    echo "native guest emitted unexpected stdout at O$opt" >&2
    exit 1
  fi
  if [[ "$status" -ne 42 ]]; then
    echo "native guest returned $status at O$opt, expected 42" >&2
    exit 1
  fi
done
# `and`/`or`/`xor` are infix operators that may still name a callable, and `^^`
# on two bools is exclusive or (owner decision 2026-12-26, atto-spec ch.16).
words_ir="$tmp/word-operators.ll"
timeout 40s "$compiler" --target=host "$fixtures/word-operators.atto" >"$words_ir"
test -s "$words_ir" || { echo "missing word operator IR" >&2; exit 1; }
for opt in 0 2; do
  binary="$tmp/words-O$opt"
  timeout 40s "$clang" "-O$opt" -x ir "$words_ir" -o "$binary"
  status=0
  timeout 20s "$binary" >"$tmp/words-O$opt.stdout" 2>"$tmp/words-O$opt.stderr" || status=$?
  if [[ "$status" -ne 42 || -s "$tmp/words-O$opt.stdout" ]]; then
    echo "word operator guest failed at O$opt: status=$status" >&2
    exit 1
  fi
done
# Both exclusive-or spellings evaluate the right operand: rem by zero must trap.
for operator in xor '^^'; do
  printf 'pub fnc main(): int { return (false %s (Integer.rem(1, 0) == 0)) ? 42 : 7; }\n' \
    "$operator" >"$tmp/eager-xor.atto"
  timeout 40s "$compiler" --target=host "$tmp/eager-xor.atto" >"$tmp/eager-xor.ll"
  for opt in 0 2; do
    timeout 40s "$clang" "-O$opt" -x ir "$tmp/eager-xor.ll" -o "$tmp/eager-xor-O$opt"
    status=0
    timeout 20s "$tmp/eager-xor-O$opt" >/dev/null 2>&1 || status=$?
    if [[ "$status" -ne $((128 + $(kill -l ILL))) && "$status" -ne $((128 + $(kill -l TRAP))) ]]; then
      echo "$operator skipped its right operand at O$opt: status=$status" >&2
      exit 1
    fi
  done
done
# Every spelling is admitted in a capture-free Task body, not only Xor().
for spelling in 'Xor(true, false)' 'true xor false' 'true ^^ false'; do
  printf 'pub fnc main(): int { let Task<int> t = task { return (%s) ? 42 : 7; }; val int r = await t; return r; }\n' \
    "$spelling" >"$tmp/task-xor.atto"
  if ! timeout 40s "$compiler" --target=host "$tmp/task-xor.atto" >"$tmp/task-xor.ll" || [[ ! -s "$tmp/task-xor.ll" ]]; then
    echo "Task body rejected: $spelling" >&2
    exit 1
  fi
done
echo "ATTO_WORD_OPERATORS_O0_O2_PASS"
# A real runtime-trap RHS must be skipped by false && and true ||.
# These executable tests go beyond the pure truth table and verify CFG behavior.
short_ir="$tmp/short-circuit-runtime.ll"
timeout 40s "$compiler" --target=host "$fixtures/short-circuit-runtime.atto" >"$short_ir"
test -s "$short_ir" || { echo "missing short-circuit IR" >&2; exit 1; }
for opt in 0 2; do
  binary="$tmp/short-circuit-O$opt"
  timeout 40s "$clang" "-O$opt" -x ir "$short_ir" -o "$binary"
  status=0
  timeout 20s "$binary" >"$tmp/short-circuit-O$opt.stdout" 2>"$tmp/short-circuit-O$opt.stderr" || status=$?
  if [[ "$status" -ne 42 || -s "$tmp/short-circuit-O$opt.stdout" ]]; then
    echo "short-circuit runtime guest failed at O$opt: status=$status" >&2
    cat "$tmp/short-circuit-O$opt.stderr" >&2
    exit 1
  fi
done
echo "ATTO_LOGICAL_SHORT_CIRCUIT_RUNTIME_O0_O2_PASS"

# Shared synthetic 32-case settlement policy: execute optimized and
# unoptimized generated native code against the identical guest oracle.
settlement_ir="$tmp/scoped-settlement.ll"
timeout 40s "$compiler" --target=host "$fixtures/scoped-settlement-truth-table.atto" >"$settlement_ir"
test -s "$settlement_ir"
for opt in 0 2; do
  binary="$tmp/settlement-O$opt"
  timeout 40s "$clang" "-O$opt" -x ir "$settlement_ir" -o "$binary"
  status=0
  timeout 20s "$binary" >"$tmp/settlement-O$opt.stdout" 2>"$tmp/settlement-O$opt.stderr" || status=$?
  if [[ "$status" -ne 42 || -s "$tmp/settlement-O$opt.stdout" || -s "$tmp/settlement-O$opt.stderr" ]]; then
    echo "scoped settlement guest failed at O$opt: status=$status" >&2
    exit 1
  fi
done
echo "ATTO_SCOPED_SETTLEMENT_NATIVE_O0_O2_PASS cases=32"


# Observable side-effects provide a stronger ordering proof than pure
# boolean truth tables: the two skipped rhs() calls must emit nothing,
# followed by exactly one left and one right emission from ^^.
order_ir="$tmp/xor-order-once.ll"
# Native stdio (including int output) uses the compiler-owned string region.
# Its reactor admits pipes and sockets, not a redirected regular output file.
root="$(cd "$fixtures/../../.." && pwd -P)"
string_runtime="$root/src/main/cpp/oreslang/runtime/NativeStringRegion.c"
test -f "$string_runtime" || { echo "missing pinned native String runtime" >&2; exit 2; }
timeout 40s "$compiler" --target=host "$fixtures/xor-order-once.atto" >"$order_ir"
test -s "$order_ir" || { echo "missing XOR order IR" >&2; exit 1; }
printf '1\n2\n' >"$tmp/xor-order.expected"
for opt in 0 2; do
  binary="$tmp/xor-order-O$opt"
  timeout 40s "$clang" "-O$opt" -x ir "$order_ir" -x c -std=c11 \
    -I "$root/src/main/cpp" "$string_runtime" -pthread -o "$binary"
  expect_guest_output "$binary" "$tmp/xor-order.expected" "$tmp/xor-order-O$opt" \
    "XOR operand exactly-once left-to-right proof failed at O$opt"
done
echo "ATTO_LOGICAL_XOR_LEFT_RIGHT_EXACT_ONCE_O0_O2_PASS"

# XOR always visits RHS, whereas AND/OR visit RHS only when needed.
# llvm.trap is emitted by checked Integer.rem with zero divisor.
for name in xor-eager-trap and-reached-rhs-trap or-reached-rhs-trap; do
  ir="$tmp/$name.ll"
  timeout 40s "$compiler" --target=host "$fixtures/$name.atto" >"$ir"
  test -s "$ir" || { echo "missing runtime trap IR for $name" >&2; exit 1; }
  grep -q 'llvm.trap' "$ir" || { echo "expected checked runtime trap in $name" >&2; exit 1; }
  for opt in 0 2; do
    binary="$tmp/$name-O$opt"
    timeout 40s "$clang" "-O$opt" -x ir "$ir" -o "$binary"
    status=0
    timeout 20s "$binary" >"$tmp/$name-O$opt.stdout" 2>"$tmp/$name-O$opt.stderr" || status=$?
    if [[ "$status" -ne $((128 + $(kill -l ILL))) && "$status" -ne $((128 + $(kill -l TRAP))) ]]; then
      echo "expected LLVM trap (SIGILL or SIGTRAP) for $name at O$opt; got status=$status" >&2
      exit 1
    fi
    if [[ -s "$tmp/$name-O$opt.stdout" ]]; then
      echo "unexpected stdout from trapping $name at O$opt" >&2
      exit 1
    fi
  done
  echo "ATTO_LOGICAL_TRAP_RUNTIME_O0_O2_PASS name=$name"
done

for name in reject-int-and reject-int-or reject-int-xor reject-int-and-dead-rhs reject-int-or-dead-rhs reject-int-xor-left reject-skipped-mixed-xor reject-int-word-xor reject-word-operator-binding reject-int-xor-equality-precedence reject-single-caret reject-spaced-caret reject-bare-pipe reject-bare-ampersand; do
  out="$tmp/$name.ll"
  diagnostic="$tmp/$name.stderr"
  status=0
  timeout 40s "$compiler" --target=host "$fixtures/$name.atto" >"$out" 2>"$diagnostic" || status=$?
  if [[ "$status" -ne 1 ]]; then
    echo "expected compiler source rejection, not success or infrastructure failure: $name, status=$status" >&2
    exit 1
  fi
  if [[ -s "$out" ]]; then
    echo "compiler emitted executable IR after rejection: $name" >&2
    exit 1
  fi
  if [[ ! -s "$diagnostic" ]]; then
    echo "compiler provided no diagnostic for $name" >&2
    exit 1
  fi
done
# Compound XOR is restricted to writable integer locals.
cat >"$tmp/compound-xor.atto" <<'ATTO'
fnc rhs(): int {
  stdio.stdout.println(3);
  return 10;
}
pub fnc main(): int {
  let int x = 12;
  x ^^= rhs();
  let int edge = -9223372036854775807 - 1;
  edge ^^= -1;
  let int high = edge;
  edge ^^= -1;
  let int low = edge;
  edge ^^= edge;
  return (x eq 6 && high eq 9223372036854775807 &&
          low eq (-9223372036854775807 - 1) && edge eq 0) ? 42 : 7;
}
ATTO
timeout 40s "$compiler" --target=host "$tmp/compound-xor.atto" >"$tmp/compound-xor.ll"
test -s "$tmp/compound-xor.ll"
printf '3\n' >"$tmp/compound-xor.expected"
for opt in 0 2; do
  binary="$tmp/compound-xor-O$opt"
  timeout 40s "$clang" "-O$opt" -x ir "$tmp/compound-xor.ll" -x c -std=c11 \
    -I "$root/src/main/cpp" "$string_runtime" -pthread -o "$binary"
  expect_guest_output "$binary" "$tmp/compound-xor.expected" "$tmp/compound-xor-O$opt" \
    "compound XOR boundary or exactly-once RHS failure at O$opt"
done

negative_index=0
for body in 'val int x = 12; x ^^= 10; return x;' \
            'let int x = 12; x ^^= true; return x;' \
            'let bool x = true; x ^^= false; return 0;' \
            'let int x = 12; x ^^= 1.5; return x;' \
            'let int x = 12; x ^= 10; return x;' \
            'let int x = 12; x ^^ = 10; return x;' \
            'let int x = 12; x ^ ^= 10; return x;' \
            'let int x = 12; x ^/*gap*/^= 10; return x;' \
            'let int x = 12; x ^^/*gap*/= 10; return x;'; do
  negative_index=$((negative_index + 1))
  printf 'pub fnc main(): int { %s }\n' "$body" >"$tmp/compound-reject.atto"
  status=0
  timeout 40s "$compiler" --target=host "$tmp/compound-reject.atto" \
    >"$tmp/compound-reject.ll" 2>"$tmp/compound-reject.stderr" || status=$?
  if [[ "$status" -ne 1 || -s "$tmp/compound-reject.ll" || ! -s "$tmp/compound-reject.stderr" ]]; then
    echo "compound XOR negative $negative_index did not produce a clean source rejection: status=$status" >&2
    exit 1
  fi
done
echo "ATTO_COMPOUND_XOR_NATIVE_O0_O2_PASS negatives=$negative_index"

# The words never name a variable or parameter, never take ints, and need two
# operands; Integer.bitXor stays integer-only.
for body in 'val WORD = true; return 0;' 'let int WORD = 1; return 0;' \
            'bool WORD = true; return 0;' 'val WORD: bool = true; return 0;' \
            'return (1 WORD 2) ? 42 : 7;' 'return (true WORD 1) ? 42 : 7;' \
            'return (WORD true) ? 42 : 7;' 'return (true WORD) ? 42 : 7;' \
            'return Integer.bitXor(true, false) ? 42 : 7;' \
            'return 0; } fnc f(int WORD): int { return 1;' \
            'return 0; } fnc f(WORD: int): int { return 1;'; do
  for word in and or xor; do
    printf 'pub fnc main(): int { %s }\n' "${body//WORD/$word}" >"$tmp/word-reject.atto"
    status=0
    timeout 40s "$compiler" --target=host "$tmp/word-reject.atto" \
      >"$tmp/word-reject.ll" 2>"$tmp/word-reject.stderr" || status=$?
    if [[ "$status" -ne 1 || -s "$tmp/word-reject.ll" || ! -s "$tmp/word-reject.stderr" ]]; then
      echo "word operator negative was not cleanly rejected: ${body//WORD/$word} status=$status" >&2
      exit 1
    fi
  done
done
echo "ATTO_WORD_OPERATOR_NEGATIVES_PASS"



# Named reductions: real source -> IR -> executable, including literal identities.
cat >"$tmp/named-reduction.atto" <<'ATTO'
fnc risky(int n): bool { return Integer.rem(1,n) eq 0; }
pub fnc main(): int {
  val bool a = Xor(true, false);
  val bool b = And(true, false);
  val bool c = Or(true, false);
  val bool d = Xor([true, false]);
  val bool e = And([true, false, true, true, true]);
  val bool f = Or([true, false, true, false]);
  return (a && !b && c && d && !e && f &&
    And([]) && !Or([]) && !Xor([]) &&
    And([true]) && !Or([false]) && Xor([true]) &&
    Xor(true,true,true) && !Xor(true,true) &&
    !And(false,risky(0)) && Or(true,risky(0))) ? 42 : 7;
}
ATTO
timeout 40s "$compiler" --target=host "$tmp/named-reduction.atto" >"$tmp/named-reduction.ll"
test -s "$tmp/named-reduction.ll"
for opt in 0 2; do
  timeout 40s "$clang" "-O$opt" -x ir "$tmp/named-reduction.ll" -o "$tmp/named-O$opt"
  status=0
  timeout 20s "$tmp/named-O$opt" >"$tmp/named-O$opt.stdout" 2>"$tmp/named-O$opt.stderr" || status=$?
  if [[ "$status" -ne 42 || -s "$tmp/named-O$opt.stdout" || -s "$tmp/named-O$opt.stderr" ]]; then
    echo "named Boolean reduction guest failed at O$opt: status=$status" >&2
    exit 1
  fi
done
for gate in And Or Xor; do
  for args in '' 'true' '1,2' 'false,1' 'true,1' '[true,1]' '[[true]]' '[true],[false]' '[true,risky(0)]'; do
    printf 'fnc risky(int n): bool { return Integer.rem(1,n) eq 0; }\npub fnc main(): int { return %s(%s) ? 42 : 7; }\n' "$gate" "$args" >"$tmp/named-reject.atto"
    status=0
    timeout 40s "$compiler" --target=host "$tmp/named-reject.atto" >"$tmp/named-reject.ll" 2>"$tmp/named-reject.stderr" || status=$?
    if [[ "$status" -ne 1 || -s "$tmp/named-reject.ll" || ! -s "$tmp/named-reject.stderr" ]]; then
      echo "named reduction rejection failed: $gate($args) status=$status" >&2
      exit 1
    fi
  done
done
echo "ATTO_NAMED_BOOLEAN_NATIVE_O0_O2_PASS negatives=27"
echo "logical punctuation: native O0/O2 + short-circuit/trap execution + compile negatives passed"
