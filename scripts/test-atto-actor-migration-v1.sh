#!/usr/bin/env bash
# `upgrade from` / `downgrade to` blocks of a hot-deployable actor:
#   1. every file in refused/ fails to compile with the message on its first
#      line, and writes no IR;
#   2. the compile-time upgrade check accepts a version whose block names the
#      previous fields, and still refuses one whose blocks do not;
#   3. the blocks run on live actors: canary, rollback, failure, skipped
#      versions and unloading, at -O0 and -O2 under ASan/UBSan.
#
# Env: ATTOLANG_LLVMC built oreslang-llvmc; CLANG clang matching its LLVM;
#      CC sanitizing C compiler (default clang; /usr/bin/clang on macOS);
#      ATTO_GATE_OPTS optimization levels (default "0 2").
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
llvmc="${ATTOLANG_LLVMC:?set ATTOLANG_LLVMC to the built oreslang-llvmc}"
clang="${CLANG:-clang}"
fx="$root/tests/fixtures/atto-actor-migration"
rt="$root/src/main/cpp/oreslang/runtime"
work="$(mktemp -d)"; trap 'rm -rf "$work"' EXIT
fail() { echo "ATTO_ACTOR_MIGRATION_FAIL: $*" >&2; exit 1; }
case "$(uname -s)" in
  Darwin) cc="${CC:-/usr/bin/clang}"; so=dylib; so_flags=(-shared -undefined dynamic_lookup); host_flags=() ;;
  *) cc="${CC:-clang}"; so=so; so_flags=(-shared -Wl,-Bsymbolic -Wl,--unresolved-symbols=ignore-all); host_flags=(-rdynamic -ldl) ;;
esac

refused=0
for source in "$fx"/refused/*.atto; do
  want="$(sed -n '1s|^// expect: ||p' "$source")"
  test -n "$want" || fail "$source has no expectation"
  if "$llvmc" --target=host "$source" >"$work/out.ll" 2>"$work/err"; then fail "$source compiled"; fi
  test ! -s "$work/out.ll" || fail "$source wrote IR"
  grep -Fq "$want" "$work/err" || { cat "$work/err" >&2; fail "$source: expected '$want'"; }
  refused=$((refused + 1))
done
test "$refused" -eq 19
echo "ATTO_MIGRATION_REFUSED_PASS files=$refused"

versions=(v1 v2 v3-one-way v4-may-fail v5-on-start)
"$llvmc" --target=host "$fx/v2-state-block.atto" >"$work/v2-state-block.ll"
for v in "${versions[@]}"; do
  "$llvmc" --target=host "--actor-state-manifest=$work/$v.manifest" "$fx/$v.atto" >"$work/$v.ll"
done
check() { "$llvmc" --target=host "--upgrade-from=$work/$1.manifest" "$fx/$2.atto" 2>"$work/err"; }
for pair in "v1 v2" "v1 v3-one-way" "v1 v4-may-fail" "v1 v5-on-start" "v2 v5-on-start" "v1 v2-state-block"; do
  read -r from to <<<"$pair"
  check "$from" "$to" | cmp - "$work/$to.ll" || fail "$from -> $to should be accepted"
done
for pair in "v2 v3-one-way" "v3-one-way v2" "v5-on-start v2" "v2 v1"; do
  read -r from to <<<"$pair"
  if check "$from" "$to" >"$work/out.ll"; then fail "$from -> $to was accepted"; fi
  test ! -s "$work/out.ll" || fail "$from -> $to wrote IR"
  grep -q E_UPGRADE_MIGRATE_MISSING "$work/err" || { cat "$work/err" >&2; fail "$from -> $to: wrong diagnostic"; }
done
echo "ATTO_MIGRATION_CHECK_PASS hu=HU02,HU03 accepted=6 refused=4"

san=(-g -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined)
units=()
for unit in AttoActorDeployV1 ActorOwnedI64Heap NativeActorScheduler NativeOresVM NativeActorFuture \
            SourceActorBootstrap NativeExecutionContextStore NativeContinuationStore \
            NativeAwaitTraceBridge NativeLogicalTrace NativeActorLogicalFramesV1; do units+=("$rt/$unit.c"); done
run_level() {
  local o="$1" v images=()
  for v in "${versions[@]}"; do
    "$clang" -O"$o" -fPIC -Wno-override-module -c -x ir "$work/$v.ll" -o "$work/$v-O$o.o"
    [ "$v" = v1 ] && continue
    "$cc" "${so_flags[@]}" "$work/$v-O$o.o" -o "$work/$v-O$o.$so"
    images+=("$work/$v-O$o.$so")
  done
  "$cc" -O"$o" "${san[@]}" -std=c11 -Wall -Wextra -pthread -DORESLANG_SOURCE_ACTOR_TESTING -I "$root/src/main/cpp" \
    "$work/v1-O$o.o" "$root/tests/atto_actor_migration_v1_test.c" "${units[@]}" \
    ${host_flags[@]+"${host_flags[@]}"} -o "$work/migration-O$o"
  ASAN_OPTIONS=halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 "$work/migration-O$o" "${images[@]}" >"$work/out-O$o"
  grep -qx ATTO_ACTOR_MIGRATION_V1_PASS "$work/out-O$o"
}
pids=()
levels="${ATTO_GATE_OPTS:-0 2}"
for o in $levels; do run_level "$o" & pids+=("$!"); done
for pid in "${pids[@]}"; do wait "$pid" || fail "a runtime level failed"; done
for o in $levels; do grep -a "^ATTO_" "$work/out-O$o" | sed "s/^/O$o /"; done
echo ATTO_ACTOR_MIGRATION_GATE_V1_PASS
