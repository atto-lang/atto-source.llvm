#!/usr/bin/env bash
# Generated actor interface files (`.attoabi`, `.attoi`):
#   1. the reviewed files are what the compiler writes, and writing them does
#      not change the emitted image;
#   2. a host that knows an actor only from its `.attoabi` finds every value in
#      the compiled image (ASan/UBSan), and rejects a file for another version;
#   3. code changes leave `.attoi` alone; state and message changes move only
#      their own digest;
#   4. an actor the format cannot describe is refused and leaves no file.
#
# atto-source.cranelift keeps the same two sources and reviewed files, so the
# compilers cannot drift apart without one of these tests failing.
#
# Env: ATTOLANG_LLVMC built oreslang-llvmc; CLANG clang matching its LLVM;
# CC sanitizing compiler (default clang; /usr/bin/clang on macOS).
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
llvmc="${ATTOLANG_LLVMC:?set ATTOLANG_LLVMC to the built oreslang-llvmc}"
clang="${CLANG:-clang}"
fx="$root/tests/fixtures"
work="$(mktemp -d)"; trap 'rm -rf "$work"' EXIT
fail() { echo "ATTO_ACTOR_INTERFACE_FAIL: $*" >&2; exit 1; }
case "$(uname -s)" in
  Darwin) cc="${CC:-/usr/bin/clang}"; so=(-shared -undefined dynamic_lookup); host=() ;;
  *)      cc="${CC:-clang}"; so=(-shared -Wl,-z,lazy -Wl,--unresolved-symbols=ignore-all); host=(-rdynamic -ldl) ;;
esac
"$cc" -std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined -fno-sanitize-recover=undefined \
  "$root/tests/atto_actor_interface_v1_test.c" ${host[@]+"${host[@]}"} -o "$work/host"

emit() { # name source
  "$llvmc" --target=host "--actor-abi=$work/$1.attoabi" "--actor-interface=$work/$1.attoi" "$2" >"$work/$1.ll"
}
module() { # name
  "$clang" -O2 -fPIC -Wno-override-module -c -x ir "$work/$1.ll" -o "$work/$1.o"
  "$cc" "${so[@]}" "$work/$1.o" -o "$work/$1.module"
}

for name in ledger quiet; do
  emit "$name" "$fx/atto-actor-interface/$name.atto"
  for kind in attoabi attoi; do
    cmp "$fx/atto-actor-interface/$name.$kind" "$work/$name.$kind" || fail "$name.$kind is not what was reviewed"
  done
  "$llvmc" --target=host "$fx/atto-actor-interface/$name.atto" | cmp - "$work/$name.ll" ||
    fail "$name: the options changed the image"
done
for v in v1 v2 v2-state-block v3-one-way v4-may-fail v5-on-start; do
  emit "$v" "$fx/atto-actor-migration/$v.atto"
done
# How the state is written down is not part of the interface.
cmp "$work/v2.attoabi" "$work/v2-state-block.attoabi"
cmp "$work/v2.attoi" "$work/v2-state-block.attoi"
# The smallest int is a constant the language allows; trust the image about it.
printf '%s\n' 'define actor Edge as' '  state { let int low = -9223372036854775808;' '  let int high = 9223372036854775807; }' \
  '  receive(ActorMail<int> mail): void { return; }' 'end' 'pub routine main(): void { return; }' >"$work/edge.atto"
emit edge "$work/edge.atto"

pids=()
for name in ledger quiet edge v1 v2 v3-one-way v4-may-fail v5-on-start; do module "$name" & pids+=("$!"); done
for pid in "${pids[@]}"; do wait "$pid" || fail "a module did not build"; done
# At the same time: macOS scans each new library when it is first loaded.
pids=()
for name in ledger quiet edge v1 v2 v3-one-way v4-may-fail v5-on-start; do
  "$work/host" "$work/$name.module" "$work/$name.attoabi" & pids+=("$!")
done
for pid in "${pids[@]}"; do wait "$pid" || fail "a file does not describe its image"; done
for pair in v1:v2 v2:v1 v2:v3-one-way ledger:quiet; do
  if "$work/host" "$work/${pair%:*}.module" "$work/${pair#*:}.attoabi" >/dev/null 2>&1; then
    fail "the ${pair%:*} image passed as ${pair#*:}"
  fi
done
echo ATTO_ACTOR_INTERFACE_WRONG_VERSION_REFUSED

digest() { grep "\"$2_sha256\"" "$work/$1.attoi"; }
same() { [ "$(digest "$1" "$3")" = "$(digest "$2" "$3")" ]; }
variant() { # name sed-program
  sed "$2" "$fx/atto-actor-interface/ledger.atto" >"$work/$1.atto"
  ! cmp -s "$work/$1.atto" "$fx/atto-actor-interface/ledger.atto" || fail "$1 changed nothing"
  emit "$1" "$work/$1.atto"
}
variant body 's/mail.value \* s.step/mail.value - s.step/'
cmp "$work/ledger.attoi" "$work/body.attoi"
cmp "$work/ledger.attoabi" "$work/body.attoabi"
variant noreply '/self.send/d'
same ledger noreply state || fail "a reply change moved the state digest"
! same ledger noreply messages || fail "a reply change is invisible"
variant constant 's/seen = -7/seen = -8/'
same ledger constant messages || fail "a state change moved the message digest"
! same ledger constant state || fail "a state change is invisible"
echo ATTO_ACTOR_INTERFACE_DIGESTS_PASS

refuse() { # name diagnostic source [option]
  printf '%s\npub routine main(): void { return; }\n' "$3" >"$work/$1.atto"
  if "$llvmc" "${4:---target=host}" "--actor-abi=$work/$1.attoabi" "--actor-interface=$work/$1.attoi" \
      "$work/$1.atto" >"$work/$1.ll" 2>"$work/err"; then fail "$1 was accepted"; fi
  grep -Fq "$2" "$work/err" || { cat "$work/err" >&2; fail "$1: wrong diagnostic"; }
  [ ! -s "$work/$1.ll" ] && [ ! -e "$work/$1.attoabi" ] && [ ! -e "$work/$1.attoi" ] || fail "$1 left output"
  echo "ATTO_ACTOR_INTERFACE_REFUSED case=$1"
}
one='define actor T as state { let int a = 1; } receive(ActorMail<int> mail): void { return; } end'
unsupported=E_ACTOR_INTERFACE_UNSUPPORTED
refuse two-actors "$unsupported: the program must define exactly one actor" "$one ${one/actor T/actor U}"
refuse no-actor "$unsupported: the program must define exactly one actor" ''
refuse on-message "$unsupported: actor T must use receive(ActorMail<int>)" \
  'define actor T as state { let int a = 1; } pub mtd on_message(int v): int { return v; } end'
# Its image returns a value without self.send, so it makes no claim about replies.
"$llvmc" --target=host "$work/on-message.atto" >"$work/old.ll"
grep -q '@atto_actor_T_fields_v1' "$work/old.ll" || fail "on_message lost its image"
if grep -q '_traits_v1' "$work/old.ll"; then fail "on_message claims traits"; fi
# Without a state block: with one, the parser takes an actor with String mail for an HTTP actor.
refuse string-mail "$unsupported: actor T must use receive(ActorMail<int>)" \
  'define actor T as receive(ActorMail<String> mail): void { return; } end'
refuse wasm "require a native target" "$one" --target=wasm32
echo ATTO_ACTOR_INTERFACE_V1_PASS
