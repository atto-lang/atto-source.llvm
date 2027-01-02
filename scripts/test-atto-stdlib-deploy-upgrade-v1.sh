#!/usr/bin/env bash
# The shared hot-upgrade rules, atto-common-source
# stdlib/core/deploy_upgrade.atto, compiled by this backend and compared with
# this backend's deployment runtime. A difference means that one of the two
# changed without the other.
#
# Env: ATTOLANG_LLVMC built oreslang-llvmc; ATTO_COMMON_SOURCE
#      atto-common-source checkout; CLANG clang matching the compiler's LLVM;
#      CC sanitizing C compiler (default clang; /usr/bin/clang on macOS).
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
llvmc="${ATTOLANG_LLVMC:?set ATTOLANG_LLVMC to the built oreslang-llvmc}"
common="${ATTO_COMMON_SOURCE:?set ATTO_COMMON_SOURCE to an atto-common-source checkout}"
clang="${CLANG:-clang}"
case "$(uname -s)" in Darwin) cc="${CC:-/usr/bin/clang}" ;; *) cc="${CC:-clang}" ;; esac
rt="$root/src/main/cpp/oreslang/runtime"
rules="$common/stdlib/core/deploy_upgrade.atto"
vectors="$common/contracts/v1/hot-deploy/upgrade-vectors-v1.txt"
work="$(mktemp -d)"; trap 'rm -rf "$work"' EXIT

"$llvmc" --target=host "$rules" >"$work/rules.ll"
san=(-g -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined -std=c11 -pthread -I "$root/src/main/cpp")
objects=() jobs=()
for unit in AttoActorDeployV1 ActorOwnedI64Heap NativeActorScheduler NativeOresVM NativeActorFuture \
            SourceActorBootstrap NativeExecutionContextStore NativeContinuationStore \
            NativeAwaitTraceBridge NativeLogicalTrace NativeActorLogicalFramesV1; do
  "$cc" -O1 "${san[@]}" -c "$rt/$unit.c" -o "$work/$unit.o" & jobs+=($!)
  objects+=("$work/$unit.o")
done
"$cc" -O1 "${san[@]}" -Wall -Wextra -Werror -c "$root/tests/atto_stdlib_deploy_upgrade_guest.c" -o "$work/guest.o" & jobs+=($!)
for job in "${jobs[@]}"; do wait "$job"; done
libs=(); [ "$(uname -s)" = Darwin ] || libs=(-ldl)

run() { # optimization level of the compiled rules
  "$clang" -O"$1" -Wno-override-module -c -x ir "$work/rules.ll" -o "$work/rules-O$1.o"
  "$cc" "${san[@]}" "$work/rules-O$1.o" "$work/guest.o" "${objects[@]}" ${libs[@]+"${libs[@]}"} -o "$work/guest-O$1"
  ASAN_OPTIONS=halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 "$work/guest-O$1" "$vectors" >"$work/out-O$1"
}
run 0 & O0=$!
run 2 & O2=$!
wait "$O0"; wait "$O2"
cat "$work/out-O0"
cmp "$work/out-O0" "$work/out-O2"
grep -qx ATTO_STDLIB_DEPLOY_UPGRADE_GUEST_PASS "$work/out-O0"
echo "ATTO_STDLIB_DEPLOY_UPGRADE_V1_GATE_PASS opt=0,2 sanitizers=asan,ubsan rules_sha256=$(shasum -a 256 "$rules" | cut -d' ' -f1)"
