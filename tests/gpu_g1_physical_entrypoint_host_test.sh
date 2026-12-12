#!/usr/bin/env bash
# HOST_ONLY: real shell/Git, mocked CMake/CTest; never GPU evidence.
set -euo pipefail
entry=${1:?path to physical entrypoint}
root=$(mktemp -d)
trap 'rm -rf -- "$root"' EXIT
mkdir -p "$root/repo/scripts" "$root/bin" "$root/work"
cp "$entry" "$root/repo/scripts/verify-atto-cuda-g1-physical.sh"
git -C "$root/repo" init -q
git -C "$root/repo" add scripts
git -C "$root/repo" -c user.name=Fixture -c user.email=fixture@example.invalid commit -qm fixture
export EXPECTED_HEAD=$(git -C "$root/repo" rev-parse HEAD)
export REAL_GIT=$(command -v git) TEST_ROOT="$root"
cat >"$root/bin/git" <<'MOCK'
#!/usr/bin/env bash
set -eu
[[ ${CASE:-} != git-head-fail || $3 != rev-parse ]] || exit 13
[[ ${CASE:-} != git-status-fail || $3 != status ]] || exit 14
exec "$REAL_GIT" "$@"
MOCK
cat >"$root/bin/mktemp" <<'MOCK'
#!/usr/bin/env bash
set -eu
[[ "$*" == '-d /tmp/atto-cuda-g1.XXXXXXXX' ]]
mkdir -p "$TEST_ROOT/work/$CASE"
printf '%s\n' "$TEST_ROOT/work/$CASE"
MOCK
cat >"$root/bin/cmake" <<'MOCK'
#!/usr/bin/env bash
set -eu
printf '%s\n' "$*" >>"$TEST_ROOT/$CASE.calls"
if [[ $1 == -S ]]; then
    [[ " $* " == *' -DBUILD_TESTING=ON '* && " $* " == *' -DATTO_GPU_G1_REQUIRE_NVPTX=ON '* && " $* " == *' -DATTO_GPU_G1_REQUIRE_PHYSICAL=ON '* && " $* " == *' -DATTO_GPU_G1_CHECK_CUDA_SDK=ON '* && " $* " == *" -DATTO_GPU_G1_EXACT_HEAD_SHA=$EXPECTED_HEAD "* ]]
    [[ $CASE != configure-fail ]]
else
    [[ $* == *'--target oreslang-llvmc oreslang-gpu-g1-cuda-physical-probe oreslang-gpu-g1-cuda-adapter-compile-test --parallel 2' ]]
    [[ $CASE != build-fail ]]
fi
MOCK
cat >"$root/bin/ctest" <<'MOCK'
#!/usr/bin/env bash
set -eu
[[ " $* " == *' --no-tests=error -V -R ^native_gpu_g1_physical_cuda_hardware_required$ '* ]]
printf '%s\n' "$*" >>"$TEST_ROOT/$CASE.calls"
[[ $CASE != ctest-fail ]] || exit 5
[[ $CASE != empty-selection ]] || exit 8
[[ $CASE != missing-receipt ]] || exit 0
head=$EXPECTED_HEAD; class=PHYSICAL_RESTRICTED_ATTO_MAIN_COMPILER_KERNEL_NOT_HOST_LAUNCH; trust=EXTERNAL_REVIEW_REQUIRED
[[ $CASE != wrong-receipt-head ]] || head=0000000000000000000000000000000000000000
[[ $CASE != wrong-class ]] || class=HOST_ONLY
[[ $CASE != wrong-trust ]] || trust=SELF_REPORTED
printf 'GPU_G1_DEVICE_RECEIPT source_head=%s class=%s runner_trust=%s\n' "$head" "$class" "$trust"
MOCK
chmod +x "$root/bin/"*
export PATH="$root/bin:$PATH"
script="$root/repo/scripts/verify-atto-cuda-g1-physical.sh"
count=0
run() {
    export CASE=$1
    local want=$2; shift 2
    local rc=0
    bash "$script" "$@" >"$root/$CASE.log" 2>&1 || rc=$?
    if [[ $want == pass ]]; then
        [[ $rc == 0 && -s "$root/work/$CASE/receipt.txt" && $(wc -l <"$root/$CASE.calls") == 3 ]]
    else
        [[ $rc != 0 ]] || { echo "unexpected success: $CASE" >&2; exit 1; }
        if [[ $want == preflight ]]; then [[ ! -e "$root/$CASE.calls" ]]; fi
    fi
    ((count+=1))
    printf 'HOST_ONLY PASS %s\n' "$CASE"
}
run missing-sha preflight
run malformed-sha preflight bad
run wrong-head preflight 0000000000000000000000000000000000000000
: >"$root/repo/dirty"; run dirty-checkout preflight "$EXPECTED_HEAD"; rm "$root/repo/dirty"
run git-head-fail preflight "$EXPECTED_HEAD"
run git-status-fail preflight "$EXPECTED_HEAD"
for c in configure-fail build-fail ctest-fail empty-selection missing-receipt wrong-receipt-head wrong-class wrong-trust; do run "$c" fail "$EXPECTED_HEAD"; done
run valid-mock pass "$EXPECTED_HEAD"
printf 'CUDA_ENTRYPOINT_HOST_ONLY_PASS %s/15\n' "$count"
