#!/usr/bin/env bash
# Control endpoint v1: change the code of live compiled actors from another
# process. ASan/UBSan, -O0 and -O2 in parallel.
#
# Env:
#   ATTOLANG_LLVMC   built oreslang-llvmc
#   CLANG            clang matching the compiler's LLVM
#   CC               sanitizing C compiler (default: clang; macOS /usr/bin/clang)
#   ATTO_DEPLOY_CLI  built atto-deploy (atto-deploy.rs). Without it only the raw
#                    protocol is tested, and the last line says so.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
llvmc="${ATTOLANG_LLVMC:?set ATTOLANG_LLVMC to the built oreslang-llvmc}"
clang="${CLANG:-clang}"
cli="${ATTO_DEPLOY_CLI:-}"
fx="$root/tests/fixtures/atto-hot-deploy"
rt="$root/src/main/cpp/oreslang/runtime"
work="$(mktemp -d /tmp/atto-ctl.XXXXXX)"; trap 'rm -rf "$work"' EXIT   # socket paths are short

case "$(uname -s)" in
  Darwin) cc="${CC:-/usr/bin/clang}"; so_ext=dylib; so_flags=(-shared -undefined dynamic_lookup); host_flags=() ;;
  *) cc="${CC:-clang}"; so_ext=so
     so_flags=(-shared -Wl,-Bsymbolic -Wl,--unresolved-symbols=ignore-all); host_flags=(-rdynamic -ldl) ;;
esac
versions=(counter-v1 counter-v2 counter-v3-unhealthy counter-v4-schema)
for v in "${versions[@]}"; do "$llvmc" --target=host "$fx/$v.atto" >"$work/$v.ll"; done
runtime_c=("$rt/AttoDeployControlV1.c" "$rt/AttoActorDeployV1.c" "$rt/ActorOwnedI64Heap.c" "$rt/NativeActorScheduler.c"
           "$rt/NativeOresVM.c" "$rt/NativeActorFuture.c" "$rt/SourceActorBootstrap.c"
           "$rt/NativeExecutionContextStore.c" "$rt/NativeContinuationStore.c"
           "$rt/NativeAwaitTraceBridge.c" "$rt/NativeLogicalTrace.c" "$rt/NativeActorLogicalFramesV1.c")
sum() { shasum -a 256 "$1" | cut -d' ' -f1; }

gate() (
  opt="$1"; dir="$work/O$opt"; mkdir -m 700 "$dir" "$dir/run" "$dir/self"
  export ASAN_OPTIONS=halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1
  for v in "${versions[@]}"; do
    "$clang" -O"$opt" -fPIC -Wno-override-module -c -x ir "$work/$v.ll" -o "$dir/$v.o"
    [ "$v" = counter-v1 ] || "$cc" "${so_flags[@]}" "$dir/$v.o" -o "$dir/$v.$so_ext"
  done
  "$cc" -O"$opt" -g -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined \
    -std=c11 -pthread -DATTO_DEPLOY_CONTROL_TESTING -I "$root/src/main/cpp" "$dir/counter-v1.o" \
    "$root/tests/atto_deploy_control_v1_test.c" "${runtime_c[@]}" ${host_flags[@]+"${host_flags[@]}"} -o "$dir/host"
  v2="$dir/counter-v2.$so_ext"; v3="$dir/counter-v3-unhealthy.$so_ext"; v4="$dir/counter-v4-schema.$so_ext"
  "$dir/host" self "$dir/self" "$v2" "$(sum "$v2")" "$v3" "$(sum "$v3")" & self=$!
  [ -n "$cli" ] || { wait "$self"; exit; }

  mkfifo "$dir/in" "$dir/out"
  export ATTO_DEPLOY_SOCKET="$dir/run/ctl.sock"
  "$dir/host" serve "$ATTO_DEPLOY_SOCKET" <"$dir/in" >"$dir/out" 2>"$dir/err" & host=$!
  trap 'kill "$host" "$self" 2>/dev/null || true' EXIT
  exec 3>"$dir/in" 4<"$dir/out"
  hear() { read -r -t 120 line <&4 || { echo "host stopped" >&2; tail -20 "$dir/err" >&2; exit 1; }; }
  fail() { echo "ATTO_DEPLOY_CLI_FAIL opt=$opt $*" >&2; cat "$dir/cli" "$dir/cli-err" "$dir/err" >&2; exit 1; }
  # want EXIT ARGS... : run the CLI and compare its exit status.
  want() { local code=0 expect="$1"; shift; "$cli" "$@" >"$dir/cli" 2>"$dir/cli-err" || code=$?
           [ "$code" = "$expect" ] || fail "exit $code, want $expect: $*"; }
  said() { grep -qx "$(printf '%b' "$1")" "$dir/cli" || fail "missing: $1"; }
  # probe ONCE TWICE WRONG : what the actors' code did in one full round.
  probe() { echo probe >&3; hear; [ "$line" = "$(printf 'probe\tonce=%s\ttwice=%s\twrong=%s' "$@")" ] || fail "got '$line', want $*"; }
  c=(--cohort counter)

  hear; pid="${line#*pid=}"; [ "$pid" = "$host" ]
  want 0 inspect; said "pid\t$pid"; said 'members\t48'; probe 48 0 0
  want 2 traffic "${c[@]}" --percent 0.001
  want 2 inspect --socket "$dir/run/none.sock"
  want 1 promote "${c[@]}"; said 'result\tNO_CANDIDATE'
  want 1 stage "${c[@]}" --image "$v2" --sha256 "$(sum "$v3")"; said 'status\tINVALID_ARTIFACT'; said 'ran\t0'
  want 1 stage "${c[@]}" --image "$v2" --sha256 "$(sum "$v2")" --epoch 999; said 'status\tSTALE_EPOCH'

  # Deploy v2: staged, then 10% of the actors, with two replies lost on the way.
  want 0 stage "${c[@]}" --image "$v2" --sha256 "$(sum "$v2")"; probe 48 0 0
  echo 'drop 2' >&3; hear
  want 0 traffic "${c[@]}" --percent 10; said 'replayed\t1'
  on="$(awk -F'\t' '$1=="on_candidate"{print $2}' "$dir/cli")"; moved="$on"
  [ "$on" -gt 0 ] && [ "$on" -lt 24 ]; said "moved_to_candidate\t$moved"
  probe $((48 - on)) "$on" 0
  # Every reply lost: the CLI must not guess. The printed ID settles it.
  echo 'drop 4' >&3; hear
  want 3 rollback "${c[@]}"
  id="$(awk '$1=="operation"{print $2}' "$dir/cli-err")"
  want 0 receipt "${c[@]}" --operation "$id"; said 'kind\ttraffic'; said 'candidate_bps\t0'; probe 48 0 0
  want 1 receipt "${c[@]}" --operation 1:1; said 'status\tOUTCOME_UNKNOWN'
  want 0 traffic "${c[@]}" --percent 100; probe 0 48 0
  want 0 promote "${c[@]}"; probe 0 48 0
  want 0 inspect; said "stable\t$(sum "$v2")"; said 'candidate\tnone'; said 'images\t1'

  # A layout change is all or nothing.
  want 0 stage "${c[@]}" --image "$v4" --sha256 "$(sum "$v4")"
  want 1 traffic "${c[@]}" --percent 1; said 'result\tROLLBACK_UNAVAILABLE'; said 'on_candidate\t0'; probe 0 48 0
  want 0 abort "${c[@]}"

  # A version that gives wrong answers reaches 10% of the actors and is rolled back.
  want 0 stage "${c[@]}" --image "$v3" --sha256 "$(sum "$v3")"
  want 0 traffic "${c[@]}" --percent 10; on="$(awk -F'\t' '$1=="on_candidate"{print $2}' "$dir/cli")"; [ "$on" -gt 0 ]
  probe 0 $((48 - on)) "$on"
  want 0 rollback "${c[@]}"; said "moved_to_stable\t$on"; probe 0 48 0
  want 0 abort "${c[@]}"
  want 0 inspect; said "pid\t$pid"; said 'images\t1'; said 'candidate\tnone'
  echo quit >&3; hear; rounds="${line#*rounds=}"
  exec 3>&-
  wait "$host" || fail "host exit"
  wait "$self" || fail "raw protocol test"
  trap - EXIT
  grep -qE 'ERROR: AddressSanitizer|runtime error' "$dir/err" && fail sanitizer
  [ ! -e "$ATTO_DEPLOY_SOCKET" ] || fail "socket left behind"
  echo "ATTO_DEPLOY_CLI_PASS opt=$opt pid=$pid canary_actors=$moved messages=$((rounds * 48))"
)
pids=(); for o in 0 2; do gate "$o" & pids+=($!); done
status=0; for p in "${pids[@]}"; do wait "$p" || status=1; done
[ "$status" = 0 ]
echo "ATTO_DEPLOY_CONTROL_V1_GATE_PASS opt=0,2 sanitizers=asan,ubsan cli=$([ -n "$cli" ] && echo executed || echo not_requested)"
