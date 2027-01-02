#!/usr/bin/env bash
# Atto actor hot deploy v1: real compiled v1 Counter linked into the host,
# independently compiled v2/v3/v4 shared-object images loaded at runtime,
# keyed canary + rollback in ONE OS process. ASan/UBSan at -O0 and -O2.
#
# Env:
#   ATTOLANG_LLVMC (or ORESLANG_LLVMC)  built oreslang-llvmc
#   CLANG  clang matching the compiler's LLVM; lowers generated IR to objects
#   CC     sanitizing C compiler/linker for runtime + harness (default: clang;
#          on macOS /usr/bin/clang, because Homebrew LLVM 21's ASan runtime
#          deadlocks during its own initialization on macOS 26)
# Generated actor code reaches state only through runtime calls, which are
# instrumented; the IR objects themselves are not sanitizer-instrumented.
set -euo pipefail
opts="${ATTO_GATE_OPTS:-0 2}"   # run one level per process to parallelize
for o in $opts; do case "$o" in 0|2) ;; *) echo "bad ATTO_GATE_OPTS" >&2; exit 2 ;; esac; done
test -n "${opts// /}"
# Counter sources in the canonical receive(ActorMail<int>) form and in the older
# on_message(int) form must both pass everything. One form per process.
if [ -z "${ATTO_GATE_FORM:-}" ]; then
  for form in receive on_message; do ATTO_GATE_FORM="$form" bash "${BASH_SOURCE[0]}"; done
  exit 0
fi
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
llvmc="${ATTOLANG_LLVMC:-${ORESLANG_LLVMC:?set ATTOLANG_LLVMC to the built oreslang-llvmc}}"
clang="${CLANG:-clang}"
fx="$root/tests/fixtures/atto-hot-deploy"
case "$ATTO_GATE_FORM" in
  receive) sources="$fx-receive"; result=void ;;
  on_message) sources="$fx"; result=int ;;
  *) echo "bad ATTO_GATE_FORM" >&2; exit 2 ;;
esac
rt="$root/src/main/cpp/oreslang/runtime"
work="$(mktemp -d)"; trap 'rm -rf "$work"' EXIT

case "$(uname -s)" in
  Darwin) cc="${CC:-/usr/bin/clang}"; so_ext=dylib
          so_flags=(-shared -undefined dynamic_lookup); host_flags=() ;;
  *)      cc="${CC:-clang}"; so_ext=so
          so_flags=(-shared -Wl,-Bsymbolic -Wl,--unresolved-symbols=ignore-all)
          host_flags=(-rdynamic -ldl) ;;
esac

for v in counter-v1 counter-v2 counter-v3-unhealthy counter-v4-schema counter-v5-renamed counter-v7-nonconstant; do
  "$llvmc" --target=host "$sources/$v.atto" >"$work/$v.ll"
  grep -Eq '^@atto_actor_Counter_abi_v1 = constant \[8 x i64\]' "$work/$v.ll"
  grep -Eq 'define .*@oreslang_actor_Counter_on_message\(' "$work/$v.ll"
done
# v1..v3 share state schema + protocol identity; v4 (extra field) must not.
abi() { grep -E '^@atto_actor_Counter_abi_v1' "$work/$1.ll" | sed -E 's/.*\[8 x i64\] \[//; s/\].*//'; }
test "$(abi counter-v1)" = "$(abi counter-v2)"
# The DATA protocol id is FNV-1a-64 of a string every backend shares, so a
# receive actor has the same identity on LLVM, Java, .NET and Cranelift, and
# never upgrades from (or to) an on_message actor by accident.
fnv1a64() { local h=$((0xcbf29ce484222325)) i; for ((i = 0; i < ${#1}; ++i)); do h=$(((h ^ $(printf '%d' "'${1:i:1}")) * 0x100000001b3)); done; echo "$h"; }
test "$(abi counter-v1 | tr -d ' ' | cut -d, -f5)" = "i64$(fnv1a64 "atto.actor.protocol.v1|Counter|on_message(int)->$result")"
test "$(abi counter-v1)" = "$(abi counter-v3-unhealthy)"
test "$(abi counter-v1)" != "$(abi counter-v4-schema)"

san=(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined)
runtime_c=("$rt/AttoActorDeployV1.c" "$rt/ActorOwnedI64Heap.c" "$rt/NativeActorScheduler.c"
           "$rt/NativeOresVM.c" "$rt/NativeActorFuture.c" "$rt/SourceActorBootstrap.c"
           "$rt/NativeExecutionContextStore.c" "$rt/NativeContinuationStore.c"
           "$rt/NativeAwaitTraceBridge.c" "$rt/NativeLogicalTrace.c" "$rt/NativeActorLogicalFramesV1.c")
for opt in $opts; do
  for v in counter-v1 counter-v2 counter-v3-unhealthy counter-v4-schema counter-v5-renamed counter-v7-nonconstant; do
    "$clang" -O"$opt" -fPIC -Wno-override-module -c -x ir "$work/$v.ll" -o "$work/$v-O$opt.o"
  done
  for v in counter-v2 counter-v3-unhealthy counter-v4-schema counter-v5-renamed counter-v7-nonconstant; do
    "$cc" "${so_flags[@]}" "$work/$v-O$opt.o" -o "$work/$v-O$opt.$so_ext"
  done
  # A candidate image carries only compiled actor code: no runtime copy.
  if nm -g "$work/counter-v2-O$opt.$so_ext" | grep -Eq ' [TDBS] _?(ores_actor_i64_heap_|oreslang_source_actor_|atto_source_actor_)'; then
    echo "image unexpectedly defines runtime symbols" >&2; exit 1
  fi
  "$cc" -O"$opt" -g "${san[@]}" -std=c11 -pthread -DORESLANG_SOURCE_ACTOR_TESTING -I "$root/src/main/cpp" \
    "$work/counter-v1-O$opt.o" "$root/tests/atto_actor_hot_deploy_v1_test.c" "${runtime_c[@]}" \
    ${host_flags[@]+"${host_flags[@]}"} -o "$work/hot-deploy-O$opt"
  ASAN_OPTIONS=halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
    "$work/hot-deploy-O$opt" "$work/counter-v2-O$opt.$so_ext" "$work/counter-v3-unhealthy-O$opt.$so_ext" \
    "$work/counter-v4-schema-O$opt.$so_ext" "$work/counter-v5-renamed-O$opt.$so_ext" \
    "$work/counter-v7-nonconstant-O$opt.$so_ext" "$fx/bucket-vectors-v1.txt" "$fx/key-vectors-v1.txt" | tee "$work/out-O$opt"
  for marker in ATTO_DEPLOY_BUCKET_VECTORS_PASS ATTO_DEPLOY_KEY_VECTORS_PASS ATTO_DEPLOY_SCHEMA_GATE_PASS ATTO_DEPLOY_CANARY_PASS \
                ATTO_DEPLOY_CANARY_PANIC_PASS \
                ATTO_DEPLOY_PROMOTE_PASS ATTO_DEPLOY_SUPERVISOR_RESTART_PASS ATTO_DEPLOY_ROLLBACK_PASS \
                ATTO_DEPLOY_SCHEMA_MIGRATION_PASS ATTO_DEPLOY_MIGRATION_FAILURE_PASS ATTO_DEPLOY_MIGRATION_BUDGET_PASS \
                ATTO_ACTOR_HOT_DEPLOY_V1_PASS; do
    grep -q "^$marker " "$work/out-O$opt"
  done
  # Automatic canary controller, with the shared stdlib rules compiled by this
  # backend when ATTO_COMMON_SOURCE provides them.
  canary_guest=()
  shared_canary="${ATTO_COMMON_SOURCE:-}/stdlib/core/canary_control.atto"
  if [ -n "${ATTO_COMMON_SOURCE:-}" ] && [ -f "$shared_canary" ]; then
    for vectors in canary-vectors-v1 canary-held-vectors-v1; do
      cmp "$ATTO_COMMON_SOURCE/contracts/v1/hot-deploy/$vectors.txt" "$fx/$vectors.txt"
    done
    "$llvmc" --target=host "$shared_canary" >"$work/canary_control.ll"
    "$clang" -O"$opt" -fPIC -Wno-override-module -c -x ir "$work/canary_control.ll" -o "$work/canary_control-O$opt.o"
    canary_guest=(-DATTO_CANARY_GUEST "$work/canary_control-O$opt.o")
  fi
  "$cc" -O"$opt" -g "${san[@]}" -std=c11 -pthread -DORESLANG_SOURCE_ACTOR_TESTING -I "$root/src/main/cpp" \
    "$work/counter-v1-O$opt.o" "$root/tests/atto_canary_controller_v1_test.c" "${runtime_c[@]}" \
    ${canary_guest[@]+"${canary_guest[@]}"} ${host_flags[@]+"${host_flags[@]}"} -o "$work/canary-O$opt"
  ASAN_OPTIONS=halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
    "$work/canary-O$opt" "$work/counter-v2-O$opt.$so_ext" "$work/counter-v3-unhealthy-O$opt.$so_ext" \
    "$work/counter-v4-schema-O$opt.$so_ext" "$fx/canary-vectors-v1.txt" "$fx/canary-held-vectors-v1.txt" 2>"$work/canary-err" | tee "$work/out-canary-O$opt" \
    || { tail -40 "$work/canary-err" >&2; exit 1; }
  grep -q "^ATTO_CANARY_CONTROLLER_V1_PASS " "$work/out-canary-O$opt"
  # Operation receipts, with the shared stdlib rules when available.
  receipt_guest=()
  shared_receipt="${ATTO_COMMON_SOURCE:-}/stdlib/core/deploy_receipt.atto"
  if [ -n "${ATTO_COMMON_SOURCE:-}" ] && [ -f "$shared_receipt" ]; then
    cmp "$ATTO_COMMON_SOURCE/contracts/v1/hot-deploy/receipt-vectors-v1.txt" "$fx/receipt-vectors-v1.txt"
    "$llvmc" --target=host "$shared_receipt" >"$work/deploy_receipt.ll"
    "$clang" -O"$opt" -fPIC -Wno-override-module -c -x ir "$work/deploy_receipt.ll" -o "$work/deploy_receipt-O$opt.o"
    receipt_guest=(-DATTO_RECEIPT_GUEST "$work/deploy_receipt-O$opt.o")
  fi
  "$cc" -O"$opt" -g "${san[@]}" -std=c11 -pthread -I "$root/src/main/cpp" \
    "$work/counter-v1-O$opt.o" "$root/tests/atto_deploy_receipts_v1_test.c" "${runtime_c[@]}" \
    ${receipt_guest[@]+"${receipt_guest[@]}"} ${host_flags[@]+"${host_flags[@]}"} -o "$work/receipts-O$opt"
  ASAN_OPTIONS=halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
    "$work/receipts-O$opt" "$work/counter-v2-O$opt.$so_ext" "$fx/receipt-vectors-v1.txt" | tee "$work/out-receipts-O$opt"
  grep -q "^ATTO_DEPLOY_RECEIPTS_V1_PASS " "$work/out-receipts-O$opt"
  # Digest-checked loading. The digests come from shasum, not from the runtime.
  "$cc" -O"$opt" -g "${san[@]}" -std=c11 -pthread -I "$root/src/main/cpp" \
    "$work/counter-v1-O$opt.o" "$root/tests/atto_image_digest_v1_test.c" "${runtime_c[@]}" \
    ${host_flags[@]+"${host_flags[@]}"} -o "$work/digest-O$opt"
  "$cc" -fPIC "${so_flags[@]}" -DATTO_CONSTRUCTOR_IMAGE "$root/tests/atto_image_digest_v1_test.c" -o "$work/constructor-O$opt.$so_ext"
  sum() { shasum -a 256 "$1" | cut -d' ' -f1; }
  images=("$work/counter-v2-O$opt.$so_ext" "$work/counter-v3-unhealthy-O$opt.$so_ext" "$work/constructor-O$opt.$so_ext")
  mkdir "$work/swap-O$opt" "$work/tmp-O$opt"
  TMPDIR="$work/tmp-O$opt" ASAN_OPTIONS=halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 "$work/digest-O$opt" "$work/swap-O$opt" \
    "${images[0]}" "$(sum "${images[0]}")" "${images[1]}" "$(sum "${images[1]}")" "${images[2]}" "$(sum "${images[2]}")" \
    | tee "$work/out-digest-O$opt"
  grep -q "^ATTO_IMAGE_DIGEST_V1_PASS " "$work/out-digest-O$opt"
  test -z "$(ls -A "$work/tmp-O$opt")"   # no copy left behind
  # on_start exists only next to receive, so one form covers it.
  if [ "$ATTO_GATE_FORM" = receive ]; then
    for v in v1 v2 v3-panics v4-new-field v5-new-constant; do
      "$llvmc" --target=host "$fx-on-start/start-$v.atto" >"$work/start-$v.ll"
      "$clang" -O"$opt" -fPIC -Wno-override-module -c -x ir "$work/start-$v.ll" -o "$work/start-$v-O$opt.o"
      [ "$v" = v1 ] || "$cc" "${so_flags[@]}" "$work/start-$v-O$opt.o" -o "$work/start-$v-O$opt.$so_ext"
    done
    "$cc" -O"$opt" -g "${san[@]}" -std=c11 -pthread -I "$root/src/main/cpp" \
      "$work/start-v1-O$opt.o" "$root/tests/atto_actor_on_start_v1_test.c" "${runtime_c[@]}" \
      ${host_flags[@]+"${host_flags[@]}"} -o "$work/on-start-O$opt"
    ASAN_OPTIONS=halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 "$work/on-start-O$opt" \
      "$work/start-v2-O$opt.$so_ext" "$work/start-v3-panics-O$opt.$so_ext" \
      "$work/start-v4-new-field-O$opt.$so_ext" "$work/start-v5-new-constant-O$opt.$so_ext" | tee "$work/out-on-start-O$opt"
    grep -q "^ATTO_ACTOR_ON_START_V1_PASS " "$work/out-on-start-O$opt"
  fi
  # Independent SHA-256 of every printed old-heap digest preimage (HU07, HU14).
  for hu in HU07 HU14; do
    pre="$(grep -m1 "^ATTO_HEAP_DIGEST_PREIMAGE hu=$hu " "$work/out-O$opt")"
    want="$(sed -E "s/.*digest=([0-9a-f]{64}).*/\1/" <<<"$pre")"
    got="$(sed -E "s/.*hex=([0-9a-f]+).*/\1/" <<<"$pre" | xxd -r -p | shasum -a 256 | cut -d" " -f1)"
    test -n "$want" && test "$want" = "$got"
    echo "ATTO_HEAP_DIGEST_INDEPENDENT_PASS hu=$hu opt=$opt digest=$got"
  done
done

# Shared stdlib: compile atto-common-source stdlib/core/deploy_route.atto with
# THIS backend and check it against the shared vectors and the native runtime.
if [ -n "${ATTO_COMMON_SOURCE:-}" ]; then
  shared="$ATTO_COMMON_SOURCE/stdlib/core/deploy_route.atto"
  shared_vectors="$ATTO_COMMON_SOURCE/contracts/v1/hot-deploy/bucket-vectors-v1.txt"
  cmp "$shared_vectors" "$fx/bucket-vectors-v1.txt"
  cmp "$ATTO_COMMON_SOURCE/contracts/v1/hot-deploy/key-vectors-v1.txt" "$fx/key-vectors-v1.txt"
  "$llvmc" --target=host "$shared" >"$work/deploy_route.ll"
  "$clang" -O2 -Wno-override-module -c -x ir "$work/deploy_route.ll" -o "$work/deploy_route.o"
  "$cc" -O1 -g "${san[@]}" -std=c11 -pthread -I "$root/src/main/cpp" \
    "$work/deploy_route.o" "$root/tests/atto_stdlib_deploy_route_guest.c" "${runtime_c[@]}" \
    ${host_flags[@]+"${host_flags[@]}"} -o "$work/deploy-route-guest"
  ASAN_OPTIONS=halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
    "$work/deploy-route-guest" "$shared_vectors" | tee "$work/out-stdlib"
  grep -q '^ATTO_STDLIB_DEPLOY_ROUTE_GUEST_PASS ' "$work/out-stdlib"
  echo "ATTO_STDLIB_DEPLOY_ROUTE_SHARED_SOURCE sha256=$(shasum -a 256 "$shared" | cut -d' ' -f1)"
fi
echo "ATTO_ACTOR_HOT_DEPLOY_V1_GATE_PASS form=$ATTO_GATE_FORM opt=${opts// /,} sanitizers=asan,ubsan stdlib_guest=$( [ -n "${ATTO_COMMON_SOURCE:-}" ] && echo executed || echo not_requested )"
