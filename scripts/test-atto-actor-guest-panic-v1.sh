#!/usr/bin/env bash
# A checked-arithmetic panic in a compiled .atto actor fails that actor only.
# Links real compiler output with the real runtime under ASan/UBSan at -O0/-O2.
#
# Env: ATTOLANG_LLVMC (or ORESLANG_LLVMC), CLANG, CC as in
#      test-atto-actor-hot-deploy-v1.sh.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
llvmc="${ATTOLANG_LLVMC:-${ORESLANG_LLVMC:?set ATTOLANG_LLVMC to the built oreslang-llvmc}}"
clang="${CLANG:-clang}"
case "$(uname -s)" in Darwin) cc="${CC:-/usr/bin/clang}" ;; *) cc="${CC:-clang}" ;; esac
fx="$root/tests/fixtures/actor-guest-panic"
rt="$root/src/main/cpp/oreslang/runtime"
work="$(mktemp -d)"; trap 'rm -rf "$work"' EXIT
export ASAN_OPTIONS=halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1
fail() { echo "ATTO_ACTOR_GUEST_PANIC_FAIL $*" >&2; exit 1; }
body() { sed -n "/^define .*@$2(/,/^}/p" "$work/$1.ll"; }

for f in direct callee deferred owned recursive owning-callee; do
  flags=(--target=host)
  case "$f" in own*) flags+=(--experimental-owned-int) ;; esac
  "$llvmc" "${flags[@]}" "$fx/$f.atto" >"$work/$f.ll"
  ! body "$f" oreslang_actor_Fragile_on_message | grep -q 'llvm.trap' || fail "$f handler still traps"
done
for g in callee:square callee:twice_square deferred:square recursive:fact recursive:share; do
  ! body "${g%%:*}" "${g##*:}.actor.contained" | grep -q 'llvm.trap' || fail "$g clone traps"
  body "${g%%:*}" "${g##*:}.actor.contained" | grep -q '^define internal' || fail "$g has no clone"
  # Callers outside a handler keep the trapping original.
  body "${g%%:*}" "${g##*:}" | grep -q 'llvm.trap' || fail "$g original changed"
done
# Owners in a callee: no clone, so nothing can be leaked by an early return.
! grep -q 'boxed.actor.contained' "$work/owning-callee.ll" || fail "owning callee was cloned"

san=(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined)
# name, then harness arguments: OWNED GOOD EXPECTED POISON...
cases=(
  "direct 0 3 9 4000000000 9223372036854775807"
  "callee 0 3 18 4000000000 3000000000"
  "deferred 0 3 9 4000000000 9223372036854775807"
  "owned 2 1 1 4000000000 100000 9223372036854775807"
  "recursive 0 3 -44 21 5"
)
run_opt() {
  local opt="$1" objects=() source pids=() pid
  for source in AttoActorDeployV1 ActorOwnedI64Heap NativeActorScheduler NativeOresVM NativeActorFuture \
      SourceActorBootstrap NativeExecutionContextStore NativeContinuationStore NativeAwaitTraceBridge \
      NativeLogicalTrace NativeActorLogicalFramesV1; do
    "$cc" -O"$opt" -g "${san[@]}" -std=c11 -pthread -DORESLANG_SOURCE_ACTOR_TESTING \
      -I "$root/src/main/cpp" -c "$rt/$source.c" -o "$work/$source-$opt.o" & pids+=($!)
    objects+=("$work/$source-$opt.o")
  done
  "$cc" -O"$opt" -g "${san[@]}" -std=c11 -pthread -DORESLANG_SOURCE_ACTOR_TESTING -I "$root/src/main/cpp" \
    -c "$root/tests/source_actor_guest_panic_test.c" -o "$work/host-$opt.o" & pids+=($!)
  for pid in "${pids[@]}"; do wait "$pid"; done
  local entry name args
  for entry in "${cases[@]}"; do
    read -r name args <<<"$entry"
    if [ "$name" = recursive ] && [ "$opt" = 0 ]; then
      # Unoptimized code has no tail calls; 3000000 frames need -O2.
      sed 's/i64 3000000/i64 3000/' "$work/$name.ll" >"$work/$name-$opt.ll"
    else
      cp "$work/$name.ll" "$work/$name-$opt.ll"
    fi
    "$clang" -O"$opt" -fPIC -Wno-override-module -c -x ir "$work/$name-$opt.ll" -o "$work/$name-$opt.o"
    "$cc" "${san[@]}" -pthread "$work/$name-$opt.o" "$work/host-$opt.o" "${objects[@]}" -o "$work/$name-$opt"
    # shellcheck disable=SC2086
    "$work/$name-$opt" $args | sed "s/\$/ case=$name opt=$opt/" | tee "$work/$name-$opt.out"
    grep -q '^ATTO_ACTOR_GUEST_PANIC_PASS ' "$work/$name-$opt.out" || fail "$name -O$opt"
  done
  # Control: with the trap back in the handler the same run must die by signal.
  sed 's/call void @oreslang_source_actor_panic()/call void @llvm.trap()/' "$work/direct.ll" >"$work/trap-$opt.ll"
  "$clang" -O"$opt" -fPIC -Wno-override-module -c -x ir "$work/trap-$opt.ll" -o "$work/trap-$opt.o"
  "$cc" "${san[@]}" -pthread "$work/trap-$opt.o" "$work/host-$opt.o" "${objects[@]}" -o "$work/trap-$opt"
  local status=0
  ASAN_OPTIONS=handle_sigill=0:handle_sigtrap=0 "$work/trap-$opt" 0 3 9 4000000000 >/dev/null 2>&1 || status=$?
  [ "$status" -gt 128 ] || fail "control -O$opt exited $status instead of trapping"
  echo "ATTO_ACTOR_GUEST_PANIC_CONTROL_PASS opt=$opt signal=$((status - 128))"
}
run_opt 0 & o0=$!
run_opt 2 & o2=$!
wait "$o0"; wait "$o2"
echo "ATTO_ACTOR_GUEST_PANIC_V1_PASS"
