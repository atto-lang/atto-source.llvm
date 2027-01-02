#!/usr/bin/env bash
# Compile-time actor upgrade check (atto-cbc21 HU02, HU03), three parts:
#   1. header verdict == real runtime staging verdict (ASan/UBSan);
#   2. the compiler on real .atto fixtures, in both actor forms (on_message and
#      receive(ActorMail<int>)): a refused upgrade names the field, exits
#      non-zero and leaves neither IR nor a manifest;
#   3. modes that would skip the check refuse the options.
#
# Env: ATTOLANG_LLVMC built oreslang-llvmc; CC / CXX sanitizing compilers
# (default clang; /usr/bin/clang on macOS).
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
llvmc="${ATTOLANG_LLVMC:?set ATTOLANG_LLVMC to the built oreslang-llvmc}"
rt="$root/src/main/cpp/oreslang/runtime"
work="$(mktemp -d)"; trap 'rm -rf "$work"' EXIT
case "$(uname -s)" in
  Darwin) cc="${CC:-/usr/bin/clang}"; cxx="${CXX:-/usr/bin/clang++}"; libs=() ;;
  *)      cc="${CC:-clang}"; cxx="${CXX:-clang++}"; libs=(-ldl) ;;
esac
fail() { echo "ATTO_UPGRADE_CHECK_FAIL: $*" >&2; exit 1; }

san=(-g -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined -pthread)
objects=()
for unit in AttoActorDeployV1 ActorOwnedI64Heap NativeActorScheduler NativeOresVM NativeActorFuture \
            SourceActorBootstrap NativeExecutionContextStore NativeContinuationStore \
            NativeAwaitTraceBridge NativeLogicalTrace NativeActorLogicalFramesV1; do
  "$cc" -O1 "${san[@]}" -std=c11 -DORESLANG_SOURCE_ACTOR_TESTING -I "$root/src/main/cpp" \
    -c "$rt/$unit.c" -o "$work/$unit.o"
  objects+=("$work/$unit.o")
done
"$cxx" -O1 "${san[@]}" -std=c++17 -Wall -Wextra -Wpedantic -Werror -I "$root/src/main/cpp" \
  "$root/tests/atto_actor_state_manifest_v1_test.cpp" "${objects[@]}" \
  ${libs[@]+"${libs[@]}"} -o "$work/manifest-test"
"$work/manifest-test" | tee "$work/manifest.out"
grep -qx ATTO_ACTOR_STATE_MANIFEST_V1_PASS "$work/manifest.out"

compile() { "$llvmc" --target=host "$@"; }
accept() { # from to
  compile "--upgrade-from=$work/$1.manifest" "$fx/counter-$2.atto" | cmp - "$work/$2.ll" ||
    fail "$1 -> $2 should be accepted"
  echo "ATTO_UPGRADE_CHECK_ACCEPTED from=$1 to=$2"
}
refuse() { # hu from to expected-diagnostic
  local out="$work/refused.ll" manifest="$work/refused.manifest"
  if compile "--upgrade-from=$work/$2.manifest" "--actor-state-manifest=$manifest" \
      "$fx/counter-$3.atto" >"$out" 2>"$work/err"; then fail "$2 -> $3 was accepted"; fi
  grep -Fq "$4" "$work/err" || { cat "$work/err" >&2; fail "$2 -> $3: wrong diagnostic"; }
  test ! -s "$out" || fail "$2 -> $3 wrote IR"
  test ! -e "$manifest" || fail "$2 -> $3 wrote a manifest"
  echo "ATTO_UPGRADE_CHECK_REFUSED hu=$1 from=$2 to=$3 diagnostic=\"$4\""
}
for form in atto-hot-deploy atto-hot-deploy-receive; do
  fx="$root/tests/fixtures/$form"
  for v in v1 v2 v4-schema v5-renamed v7-nonconstant; do
    compile "--actor-state-manifest=$work/$v.manifest" "$fx/counter-$v.atto" >"$work/$v.ll"
    # The options change nothing about the emitted image.
    compile "$fx/counter-$v.atto" | cmp - "$work/$v.ll"
  done
  accept v1 v1
  accept v1 v2
  accept v1 v4-schema
  refuse HU02 v1 v5-renamed "E_UPGRADE_MIGRATE_MISSING: actor Counter: field 'total' was removed or renamed"
  refuse HU02 v4-schema v1 "E_UPGRADE_MIGRATE_MISSING: actor Counter: field 'seen' was removed or renamed"
  refuse HU03 v1 v7-nonconstant "E_UPGRADE_FIELD_UNSOURCED: actor Counter: new field 'seen'"
  echo "ATTO_UPGRADE_CHECK_FORM_PASS form=$form"
done

# A manifest that is missing or edited refuses the build as well.
sed 's/field total/field sum/' "$work/v1.manifest" >"$work/edited.manifest"
refuse - edited v1 "E_UPGRADE_MANIFEST_INVALID"
refuse - absent v1 "cannot open source"

# Modes that emit no native actor image must not ignore the options.
for mode in --target=wasm32 --target=thumbv7m-none-eabi --check --analyze --tree-shake \
            --constraint-descriptors --guest-abi=tenant-vm --actor-region-v1-guest; do
  if "$llvmc" "$mode" "--upgrade-from=$work/v1.manifest" "$fx/counter-v5-renamed.atto" \
      >"$work/mode.out" 2>"$work/err"; then fail "$mode ignored --upgrade-from"; fi
  test ! -s "$work/mode.out" || fail "$mode wrote output"
  grep -q 'require a native target' "$work/err" || { cat "$work/err" >&2; fail "$mode: wrong diagnostic"; }
done
echo ATTO_UPGRADE_CHECK_MODES_PASS
echo ATTO_ACTOR_UPGRADE_CHECK_V1_PASS
