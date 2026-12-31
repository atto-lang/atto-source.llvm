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
S='on_start(): void' W='using state.write'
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
# state is sealed however it is declared, in a serial actor too (atto-spec
# decision 2026-12-22, atto-platform-conformance fixtures/actors/fail/189)
for KIND in actor 'serial actor'; do for D in "$P" "$Z"; do
  no E_SEALED "$D $R { self.total = m.value; return; }"
  no E_SEALED "$D $R { self.send(self.total); return; }"
  no E_SEALED "$D $R { self.send(total); return; }"
  no E_SEALED "$D $R { $G s.total = total; }); return; }"
  no "unknown actor field" "$D $R { $G s.nope = 1; }); return; }"
  no "unknown actor field" "$D $R { $G s.total = s.nope; }); return; }"
  no E_SEALED "$D $R { self.total += m.value; return; }"
  no E_SEALED "$D $R { val t = self.total; return; }"
  no E_SEALED "$D $S $W { self.total = 7; } $R { return; }"
  no "may not use self" "$D $R { $G s.total = self.total + 1; }); return; }"
  no E_SEALED "$D receive(ActorMail<int> m) -> void :: self.total = m.value end"
done; done
KIND=actor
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
RW='using state.read, state.write' U='state { let int total; let int step; }'
A='s.total = 1; s.step = 2;'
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
# a serial actor uses the same guards, and the word serial changes no code
SUM="$P $S $W { $G s.total = 7; }); } $R { $G s.total += m.value; }); val t = self.handle_state(critical-read |s| -> s.total); self.send(t * 2); }"
ok "$SUM"
cp "$work/out" "$work/ordinary"
KIND='serial actor'
ok "$SUM"
cmp "$work/out" "$work/ordinary"
ok "$P $R { return; }"
ok "$P receive(ActorMail<int> m) -> void :: $G s.total = m.value }) end"
ok "$Z $R { $G s.total = s.total + s.step + m.value; }); return; }"
same "$P $R { $G s.total = s.total + 1; }); return; }" "$P $R { $G set s.total++; }); return; }" "$P $R { $G set s.total <- s.total + 1; }); return; }"
for how in 'self.total = 1;' 'self.total += m.value;' 'set self.total <- 1;' 'set self.total++;' 'set ++self.total;' 'self.send(self.total);' 'self.send(total);'; do
  no E_SEALED "$P $R { $how return; }"
  no E_SEALED "$Z $R { $how return; }"
done
no E_SEALED "$P $S { self.total = 7; } $R { return; }"
no "must be the last action" "$P $R { self.send(1); self.total = 2; return; }"
no "may only use handle_state" "$P $R { set x <- 1; return; }"
# handle_state(...) means self.handle_state(...)
same "$P $R { $G s.total = 1; }); self.send(self.handle_state(critical-read |s| -> s.total)); }" "$P $R { ${G#self.} s.total = 1; }); self.send(handle_state(critical-read |s| -> s.total)); }"
no "may not nest" "$P $R { self.send(self.handle_state(critical-read |s| -> handle_state(critical-read |t| -> t.total))); }"
# the older on_message handler follows the same rule, serial or not
M='pub fnc on_message(int n): int' READ='self.handle_state(critical-read |s| ->'
for KIND in actor 'serial actor'; do
  same "$P $M { $G s.total = s.total + n; }); return $READ s.total * 2); }" "$P $M { ${G#self.} set s.total += n; }); return handle_state(critical-read |s| -> s.total) * 2; }"
  ok "$P $M { val was = $READ s.total); val next = was + n; $G s.total = next; }); return was; }"
  ok "$P $M { return n + 1; }"
  for how in total self.total; do
    no E_SEALED "$P $M { $how = n; return n; }"
    no E_SEALED "$P $M { return $how; }"
    no E_SEALED "$P $M { return n + ($how * 2); }"
    no E_SEALED "$P $M { val a = $how; return a; }"
  done
  no E_SEALED "$P $M { set self.total <- n; return n; }"
  no E_SEALED "$P $M { $G s.total = total + n; }); return n; }"
  no "may not use self" "$P $M { return $READ self.total); }"
  no "may not nest" "$P $M { return $READ handle_state(critical-read |t| -> t.total)); }"
  no "expected critical-write" "$P $M { self.handle_state(critical-read |s| -> { s.total = n; }); return n; }"
  no "expected critical-read" "$P $M { return self.handle_state(critical-write |s| -> s.total); }"
  no "shadows a field, a local or the message" "$P $M { return self.handle_state(critical-read |n| -> n.total); }"
  no "unknown actor field" "$P $M { $G s.nope = n; }); return n; }"
  no "unknown" "$P $M { return s.total; }"
  no "shadows a field or the message" "$P $M { val n = 1; return n; }"
  no "duplicate actor local" "$P $M { val a = 1; val a = 2; return a; }"
  no "shadows field" "$P pub fnc on_message(int total): int { return total; }"
done
KIND=actor
# and serial may follow the attributes an actor can carry
for how in '@ActorFrameBudget(2)' '@ActorMaxThreads(MaxActorThreads.LOW)'; do
  n=$((n + 1))
  printf '%s define serial actor Counter as\n%s\nend\n' "$how" "$P $M { $G s.total += n; }); return $READ s.total); }" >"$work/a.atto"
  "$llvmc" --target=host "$work/a.atto" >"$work/out" 2>"$work/err" || { echo "FAIL refused: $how"; cat "$work/err"; exit 1; }
done
# a receive that answers HTTP requests follows the same rule, serial or not
http() { n=$((n + 1)); printf 'define %s W receives String as\n%s\nsusp receive(ActorMail<String> m): void { val r = http.claim(m.value); val b = await r.body_text(); %s }\nend\n' "$2" "$P" "$3" >"$work/a.atto"
  if "$llvmc" --target=host "$work/a.atto" >"$work/out" 2>"$work/err"; then test -z "$1" || { echo "FAIL accepted http: $3"; exit 1; }
  else test -n "$1" && test ! -s "$work/out" && grep -qF -- "$1" "$work/err" || { echo "FAIL http, wanted '$1': $3"; cat "$work/err"; exit 1; }; fi; }
SET='set self.total <- self.total + 1;' ANSWER='await r.respond(200, "text/plain", b);'
http '' actor "$ANSWER"
http 'only through self.handle_state' actor "$SET $ANSWER"
http 'only through self.handle_state' 'serial actor' "$SET $ANSWER"
http 'only through self.handle_state' actor "self.total = 1; $ANSWER"
http 'only through self.handle_state' 'serial actor' "self.total = 1; $ANSWER"
http 'only through self.handle_state' actor 'await r.respond(self.total, "text/plain", b);'
http 'only through self.handle_state' 'serial actor' 'await r.respond(self.total, "text/plain", b);'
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
