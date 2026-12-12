#!/usr/bin/env bash
# Exact native guest gate. This is the synchronous hosted profile only.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
: "${EXPECTED_HEAD:?immutable source revision required}"
: "${ORESLANG_LLVMC:?exact compiler required}"
: "${CLANG:?native Clang required}"
test "$(git -C "$root" rev-parse HEAD)" = "$EXPECTED_HEAD"
test -z "$(git -C "$root" status --porcelain --untracked-files=all)"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
dir="$root/tests/fixtures/source-actor-bounded-churn-v1"
rt="$root/src/main/cpp/oreslang/runtime"
runtime=(ActorOwnedI64Heap NativeActorScheduler NativeOresVM NativeActorFuture SourceActorBootstrap NativeActorLogicalFramesV1 NativeExecutionContextStore NativeContinuationStore NativeAwaitTraceBridge NativeLogicalTrace)
sources=()
for s in "${runtime[@]}"; do sources+=("$rt/$s.c"); done
for opt in 0 2; do
  for name in positive positive-do-done positive-zero; do
    case "$name" in
      positive) count=128;;
      positive-do-done) count=7;;
      positive-zero) count=0;;
    esac
    timeout 120 "$ORESLANG_LLVMC" --target=host "$dir/$name.atto" >"$work/guest.ll" 2>"$work/compiler.err" || { cat "$work/compiler.err"; exit 1; }
    test -s "$work/guest.ll"
    test ! -s "$work/compiler.err"
    # Check the unoptimized CFG emitted by the actual source compiler.
    awk '
      /^actor[.]churn[.]scoped[.]body:/ { block=1; next }
      /^actor[.]churn[.]ready:/ { block=2; next }
      /^actor[.]churn[.]ready[.]denied:/ { block=3; next }
      /^[[:alnum:]_.]+:/ { block=0 }
      block==1 && /call i64 @oreslang_source_actor_spawn_id[(]/ { if (stage!=0) bad=1; stage=1 }
      block==1 && /call i32 @oreslang_source_actor_wait_ready_blocking_id[(]/ { if (stage!=1) bad=1; stage=2 }
      block==1 && /icmp eq i32 .*[, ]2/ { if (stage!=2) bad=1; stage=3 }
      block==1 && /br i1 .*label %actor[.]churn[.]ready, label %actor[.]churn[.]ready[.]denied/ { if (stage!=3) bad=1; stage=4 }
      block==2 && /call void @oreslang_source_actor_stop_id[(]/ { if (stage!=4) bad=1; stage=5 }
      block==2 && /br label %actor[.]churn[.]condition/ { if (stage!=5) bad=1; stage=6 }
      block==3 && /call void @abort[(]/ { denied=1 }
      block==3 && /unreachable/ { if (!denied) bad=1; trap=1 }
      /call .*@oreslang_source_actor_(spawn|stop|wait_ready_blocking)[(]/ { bad=1 }
      END { exit (stage==6 && trap && !bad ? 0 : 1) }
    ' "$work/guest.ll" || { echo "CHECKED_CHURN_CFG_NOT_PROVEN|$name"; cat "$work/guest.ll"; exit 1; }
    "$CLANG" -O"$opt" -g -fno-omit-frame-pointer -fsanitize=address,undefined -x ir "$work/guest.ll" -x c -std=c11 -DORESLANG_SOURCE_ACTOR_TESTING=1 -I "$root/src/main/cpp" "${sources[@]}" -pthread -o "$work/guest"
    readelf -h "$work/guest" >/dev/null
    rc=0
    ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 timeout 120 "$work/guest" >"$work/guest.out" 2>"$work/guest.err" || rc=$?
    if [[ "$rc" != "$count" || -s "$work/guest.out" ]]; then cat "$work/guest.out" "$work/guest.err"; exit 1; fi
    if grep -Eq 'ERROR: AddressSanitizer|runtime error:|UndefinedBehaviorSanitizer|LeakSanitizer' "$work/guest.err"; then cat "$work/guest.err"; exit 1; fi
    awk -v want="$count" '
      /^SOURCE_ACTOR_SPAWN_STOP_VERIFIED / {
        if ($0 != "SOURCE_ACTOR_SPAWN_STOP_VERIFIED constructor_on_worker=1 released=1 ready=1 accepted=0 processed=0 abandoned=0 last=0 successful=0 failed=0 failure_code=0") bad=1
        joined++
      }
      /^SOURCE_ACTOR_GROUP_VERIFIED / { if ($0 !~ /active=0 slots=1 peak=1 carriers=4$/) bad=1; groups++ }
      END { exit (joined==want && groups==want && !bad ? 0 : 1) }
    ' "$work/guest.err" || { cat "$work/guest.err"; exit 1; }
    echo "CHECKED_CHURN_NATIVE_PASS|head=$EXPECTED_HEAD|O$opt|case=$name|ready=$count|joins=$count"
  done
  for name in missing-stop double-stop unbounded-count await-suspension foreign-stop runtime-abi-shadow; do
    rc=0
    timeout 30 "$ORESLANG_LLVMC" --target=host "$dir/$name.atto" >"$work/negative.ll" 2>"$work/negative.err" || rc=$?
    case "$name" in
      missing-stop) expected='expected.*stop';;
      await-suspension) expected='native async/channel/select boundary unsupported: suspension-aware borrow checking and cancellation/actor lowering required';;
      double-stop) expected='expected.*identifier|bounded actor churn.*increment';;
      unbounded-count) expected='bounded actor churn count';;
      foreign-stop) expected='bounded actor churn must stop its exact scoped actor';;
      runtime-abi-shadow) expected="reserved native runtime ABI symbol 'oreslang_source_actor_wait_ready_blocking_id'";;
    esac
    if [[ "$rc" != 1 || -s "$work/negative.ll" ]] || ! grep -Eiq "$expected" "$work/negative.err"; then cat "$work/negative.err"; echo "CHECKED_CHURN_NEGATIVE_FAIL|$name|$rc"; exit 1; fi
  done
done
test "$(git -C "$root" rev-parse HEAD)" = "$EXPECTED_HEAD"
test -z "$(git -C "$root" status --porcelain --untracked-files=all)"
echo "CHECKED_CHURN_MATRIX_PASS|head=$EXPECTED_HEAD|positive=6|negative=12|ASAN_UBSAN=YES|async=NOT_QUALIFIED"
