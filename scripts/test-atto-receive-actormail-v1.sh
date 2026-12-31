#!/usr/bin/env bash
# receive(ActorMail<int>) admission on the native compiler: what compiles, what
# is refused, and that a refusal names its reason and emits no IR.
# Env: ATTOLANG_LLVMC = built oreslang-llvmc
set -euo pipefail
llvmc="${ATTOLANG_LLVMC:?set ATTOLANG_LLVMC to the built oreslang-llvmc}"
work="$(mktemp -d)"; trap 'rm -rf "$work"' EXIT
n=0
KIND=actor
actor() { printf 'define %s Counter as\n%s\nend\n' "$KIND" "$1" >"$work/a.atto"; }
ok() { actor "$1"; n=$((n + 1)); "$llvmc" --target=host "$work/a.atto" >"$work/out" 2>"$work/err" || { echo "FAIL refused: $1"; cat "$work/err"; exit 1; }
  grep -q '^@atto_actor_Counter_abi_v1' "$work/out"; }
no() { local want="$1"; shift; actor "$1"; n=$((n + 1))
  if "$llvmc" "${2:---target=host}" "$work/a.atto" >"$work/out" 2>"$work/err"; then echo "FAIL accepted: $1"; exit 1; fi
  test ! -s "$work/out"; grep -qF -- "$want" "$work/err" || { echo "FAIL wrong reason, wanted '$want': $1"; cat "$work/err"; exit 1; }; }
P='let int total = 0;' Z='state { let int total: -3 val int step: 2 }' R='receive(ActorMail<int> m): void'
G='self.handle_state(critical-write |s| -> {'
ok "$P $R { return; }"
ok "$P $R { }"
ok "$P $R { $G s.total = m.value; s.total = s.total + 1; }); self.send(self.handle_state(critical-read |s| -> s.total) * 2); return; }"
ok "$P receive(ActorMail<int> total2) -> void :: $G s.total = total2.value }) end"
ok "$Z $R { $G s.total = s.total + s.step + m.value; }); self.send(self.handle_state(critical-read |r| -> r.total)); return; }"
INGRESS=NATIVE_ACTOR_INGRESS_UNSUPPORTED
# `set place <- value` is the canonical update (atto-spec 27); each spelling
# must compile to the same code as the plain assignment
same() { ok "$1"; cp "$work/out" "$work/plain"; shift; local u
  for u; do ok "$u"; cmp "$work/plain" "$work/out" || { echo "FAIL different code: $u"; exit 1; }; done; }
same "$P $R { $G s.total = m.value; }); return; }" "$P $R { $G set s.total <- m.value; }); return; }" "$P $R { $G set s.total<-m.value }); return; }"
same "$P $R { $G s.total = s.total + 1; }); return; }" "$P $R { $G set s.total++; }); return; }" "$P $R { $G set ++s.total; }); return; }" \
  "$P $R { $G set s.total += 1; }); return; }" "$P $R { $G set s.total <- s.total + 1; }); return; }"
same "$P $R { $G s.total = s.total - 1; }); return; }" "$P $R { $G set s.total--; }); return; }" "$P $R { $G set --s.total; }); return; }" "$P $R { $G set s.total -= 1; }); return; }"
ok "$P $R { $G set s.total <- -m.value; set s.total *= 2; s.total += 1; }); return; }"
no "'=' does not follow set" "$P $R { $G set s.total = 1; }); return; }"
no "expected" "$P $R { $G s.total <- 1; }); return; }"
no "may only assign state fields" "$P $R { $G set s.total + + ; }); return; }"
no "may only assign state fields" "$P $R { $G s.total++; }); return; }"
no "expected" "$P $R { $G set ++s.total <- 1; }); return; }"
no "unknown actor field" "$P $R { $G set s.nope <- 1; }); return; }"
no "immutable or unknown actor field" "$Z $R { $G set s.step <- 1; }); return; }"
no "immutable or unknown actor field" "$Z $R { $G set s.step++; }); return; }"
no "may only assign state fields" "$P $R { $G set m.value <- 1; }); return; }"
no E_SEALED "$P $R { set self.total <- 1; return; }"
no E_SEALED "$Z $R { set self.total++; return; }"
# the message
no "$INGRESS" "$P receive(int m): void { return; }"
no "$INGRESS" "$P receive(ActorMail<bool> m): void { return; }"
no "$INGRESS" "$P receive(ActorMail<int> m, int x): void { return; }"
no "$INGRESS" "$P receive(self, ActorMail<int> m): void { return; }"
no "$INGRESS" "$P pub receive(ActorMail<int> m): void { return; }"
no E_ACTOR_MAIL_VALUE "$P $R { $G s.total = m; }); return; }"
no E_ACTOR_MAIL_VALUE "$P $R { $G s.total = m.sender; }); return; }"
no "message shadows field" "$P receive(ActorMail<int> total): void { return; }"
no "expected 'void'" "$P receive(ActorMail<int> m): int { return 1; }"
# in an ordinary actor state is sealed however it is declared (atto-spec
# decision 2026-12-22, atto-platform-conformance fixtures/actors/fail/189)
for D in "$P" "$Z"; do
  no E_SEALED "$D $R { self.total = m.value; return; }"
  no E_SEALED "$D $R { self.send(self.total); return; }"
  no E_SEALED "$D $R { self.send(total); return; }"
  no E_SEALED "$D $R { $G s.total = total; }); return; }"
  no "unknown actor field" "$D $R { $G s.nope = 1; }); return; }"
  no "unknown actor field" "$D $R { $G s.total = s.nope; }); return; }"
done
no "immutable or unknown actor field" "val int total = 0; $R { $G s.total = 1; }); return; }"
no "immutable or unknown actor field" "$Z $R { $G s.step = 1; }); return; }"
no "may not use self" "$Z $R { $G s.total = self.handle_state(critical-read |r| -> r.total); }); return; }"
no "expected critical-write" "$Z $R { self.handle_state(critical-read |s| -> { s.total = 1; }); return; }"
no "expected critical-read" "$Z $R { self.send(self.handle_state(critical-write |s| -> s.total)); return; }"
no "unknown" "$Z $R { $G s.total = 1; }); self.send(s.total); return; }"
no "requires an int literal" "state { let int total: 1 + 1 } $R { return; }"
no "needs one receive(ActorMail<int>) handler" "state { let int total: 0 } pub fnc read(): int { return 1; }"
# order and effects
no "must be the last action" "$P $R { self.send(1); $G s.total = 2; }); return; }"
no "must be the last action" "$P $R { self.send(1); self.send(2); return; }"
no "$INGRESS" "$P $R { stdio.println(1); return; }"
no "$INGRESS" "$P $R { self.stop(); return; }"
no "$INGRESS" "$P $R { return; }" --target=wasm32
# on_start: once per incarnation, before the first message
W='using state.write' RW='using state.read, state.write' U='state { let int total; let int step; }'
S='on_start(): void' A='s.total = 1; s.step = 2;'
ok "$U $S $W { $G $A }); } $R { return; }"
ok "$U $R { return; } $S $W { $G $A }); return; }"
ok "$U $S $RW { $G s.total = 1; }); val x = self.handle_state(critical-read |s| -> s.total); $G s.step = x + 1; }); } $R { return; }"
ok "$P $S $W :: $G s.total -= 1; s.total *= 2 }) end $R { return; }"
ok "$P $S { } $R { return; }"
no "does not assign field 'step'" "$U $S $W { $G s.total = 1; }); } $R { return; }"
no "'total' has no value" "$U $R { return; }"
no "read before on_start assigns it" "$U $S $W { $G s.total = s.step; s.step = 1; }); } $R { return; }"
ok "$U $S $W { $G set s.total <- 1; set s.step <- 2; }); } $R { return; }"
no "read before on_start assigns it" "$U $S $W { $G s.total += 1; s.step = 1; }); } $R { return; }"
no "read before on_start assigns it" "$U $S $W { $G set s.total++; s.step = 1; }); } $R { return; }"
no "read before on_start assigns it" "$U $S $RW { val x = self.handle_state(critical-read |s| -> s.step); $G s.total = x; s.step = 1; }); } $R { return; }"
no "needs an initializer" "state { val int total; } $S { } $R { return; }"
no "takes no parameters" "$P on_start(int x): void { } $R { return; }"
no "expected 'void'" "$P on_start(): int { return 1; } $R { return; }"
no "no message to reply to" "$P $S { self.send(1); } $R { return; }"
no "duplicate actor hook" "$P $S { } $S { } $R { return; }"
no "duplicate actor hook" "$P $R { return; } $R { return; }"
no "needs one receive(ActorMail<int>) handler" "$P $S { }"
no E_ACTOR_HOOK_CALL "$P $S { } $R { self.on_start(); }"
no "requires pub on_message(int)" "$P susp $S { } $R { return; }"
no E_SEALED "$P $S $W { self.total = 1; } $R { return; }"
no "$INGRESS" "$P $S { } $R { return; }" --target=wasm32
no "cortex-m target" "$P $S { } $R { return; }" --target=thumbv7m-none-eabi
# effects: required on on_start, checked on receive when written
no E_STATE_EFFECT "$P $S { $G s.total = 1; }); } $R { return; }"
no E_STATE_EFFECT "$P $S using state.read { $G s.total = 1; }); } $R { return; }"
no E_STATE_EFFECT "$P $S $W { val x = self.handle_state(critical-read |s| -> s.total); } $R { return; }"
ok "$P $R $RW { $G s.total = 1; }); self.send(self.handle_state(critical-read |s| -> s.total)); }"
no E_STATE_EFFECT "$P $R $W { self.send(self.handle_state(critical-read |s| -> s.total)); }"
no "duplicate function effect" "$P $R using state.read, state.read { return; }"
no "unknown function effect" "$P $R using state.drop { return; }"
no "$INGRESS" "$P $R using io { return; }"
# locals and compound assignment
ok "$P $R { val int a = m.value; val b = a * 2; $G s.total += a + b; }); self.send(b); }"
no "shadows a field or the message" "$P $R { val total = 1; }"
no "shadows a field or the message" "$P $R { val m = 1; }"
no "duplicate actor local" "$P $R { val a = 1; val a = 2; }"
no "shadows a field, a local or the message" "$P $R { val s = 1; $G s.total = 1; }); }"
no "unknown" "$P $R { val a = b; val b = 1; }"
no "unknown" "$P $S { val a = 1; } $R { self.send(a); }"
no "requires int" "$P $R { val a = m.value > 1; }"
no "only assign state fields" "$P $R { $G s.total + = 1; }); }"
# a serial actor handles one message at a time, so its plain fields may be
# named directly; that emits exactly what the guarded form emits
KIND='serial actor'
ok "$P $R { return; }"
ok "$P $R { $G s.total += m.value; }); val t = self.handle_state(critical-read |s| -> s.total); self.send(t * 2); }"
cp "$work/out" "$work/guarded"
ok "$P $R { self.total += m.value; val t = self.total; self.send(t * 2); }"
cmp "$work/out" "$work/guarded"
KIND=actor
ok "$P $R { $G s.total += m.value; }); val t = self.handle_state(critical-read |s| -> s.total); self.send(t * 2); }"
cmp "$work/out" "$work/guarded"         # nor does the word serial change the code
KIND='serial actor'
same "$P $R { self.total = self.total + 1; return; }" "$P $R { set self.total++; return; }" "$P $R { set self.total <- self.total + 1; return; }"
no E_SEALED "$Z $R { set self.total <- 1; return; }"
no "unknown actor field" "$P $R { set self.nope <- 1; return; }"
no "'=' does not follow set" "$P $R { set self.total = 1; return; }"
no "may only assign state fields" "$P $R { set x <- 1; return; }"
ok "$P $S { self.total = 7; } $R { self.send(self.total); return; }"
ok "$P receive(ActorMail<int> m) -> void :: self.total = m.value end"
ok "$Z $R { $G s.total = s.total + s.step + m.value; }); return; }"
no E_SEALED "$Z $R { self.total = m.value; return; }"
no E_SEALED "$Z $R { self.send(self.total); return; }"
no E_SEALED "$P $R { self.send(total); return; }"
no "may not use self" "$P $R { $G s.total = self.total + 1; }); return; }"
no "unknown actor field" "$P $R { self.nope = 1; return; }"
no "unknown actor field" "$P $R { self.send(self.nope); return; }"
no "immutable or unknown actor field" "val int total = 0; $R { self.total = 1; return; }"
no "must be the last action" "$P $R { self.send(1); self.total = 2; return; }"
KIND='serial http actor'
no HTTP_ACTOR_BACKEND_UNSUPPORTED "$P $R { return; }"
KIND=actor
# state attached outside the actor, before or after it
attached() { local how="$1" want="$2" before="$3" body="$4" after="$5"; n=$((n + 1))
  printf '%s\ndefine actor Counter as\n%s\nend\n%s\n' "$before" "$body" "$after" >"$work/a.atto"
  if "$llvmc" --target=host "$work/a.atto" >"$work/out" 2>"$work/err"; then test "$how" = ok
  else test "$how" = no && test ! -s "$work/out" && grep -qF -- "$want" "$work/err"; fi ||
    { echo "FAIL attached $how '$want': $before / $body / $after"; cat "$work/err"; exit 1; }; }
D='define state on actor Counter as { let int total: 4 }' B="$R { $G s.total += m.value; }); }"
attached ok '' "$D" "$B" ''
cp "$work/out" "$work/before"
attached ok '' '' "$B" "$D"
cmp "$work/out" "$work/before"          # where it is written changes nothing
attached ok '' '' "state { let int total: 4 } $B" ''
cmp "$work/out" "$work/before"          # nor does writing it inline
attached no E_STATE_DUPLICATE "$D" "$B" "$D"
attached no E_STATE_DUPLICATE "$D" "state { let int total: 4 } $B" ''
attached no E_STATE_DUPLICATE '' "state { let int total: 4 } $B" "$D"
attached no E_STATE_DUPLICATE '' "$P $B" "$D"
attached no E_STATE_DUPLICATE '' "$P pub on_message(int x): int { return x; }" "$D"
attached no E_STATE_OWNER_UNRESOLVED '' "$P $B" 'define state on actor Other as { let int total: 4 }'
attached no E_STATE_OWNER_KIND 'define class Holder as end' "$P $B" 'define state on actor Holder as { let int total: 4 }'
attached no E_STATE_OWNER_KIND '' "$P $B" 'define state on class Counter as { let int total: 4 }'
attached no 'actor receive/private abstract slots unsupported' '' "$B" 'define state on actor Other as { let int total: 4 }'
echo "ATTO_RECEIVE_ACTORMAIL_V1_PASS cases=$n"
