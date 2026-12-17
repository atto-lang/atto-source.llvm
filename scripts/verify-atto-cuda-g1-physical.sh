#!/usr/bin/env bash
# Manual, trusted NVIDIA host only. Never run unreviewed PR code on a privileged runner.
set -euo pipefail
if [[ $# -ne 1 || ! ${1:-} =~ ^[0-9a-f]{40}$ ]]; then
    echo 'usage: bash scripts/verify-atto-cuda-g1-physical.sh INDEPENDENT_EXACT_COMMIT_SHA' >&2
    exit 2
fi
expected=$1
repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)
actual=$(git -C "$repo" rev-parse HEAD)
dirty=$(git -C "$repo" status --porcelain --untracked-files=normal)
if [[ $actual != "$expected" || -n $dirty ]]; then
    echo 'CUDA G1: wrong head or dirty source tree' >&2
    exit 2
fi
# Keep outputs out of the immutable checkout. Retain artifacts on success/failure.
work=$(mktemp -d /tmp/atto-cuda-g1.XXXXXXXX)
printf 'CUDA G1 build and receipt directory: %s\n' "$work"
cmake -S "$repo" -B "$work/build" -DBUILD_TESTING=ON \
    -DCMAKE_BUILD_TYPE=Release \
    -DATTO_GPU_G1_REQUIRE_NVPTX=ON \
    -DATTO_GPU_G1_REQUIRE_PHYSICAL=ON \
    -DATTO_GPU_G1_CHECK_CUDA_SDK=ON \
    "-DATTO_GPU_G1_EXACT_HEAD_SHA=$expected"
cmake --build "$work/build" --target oreslang-llvmc \
    oreslang-gpu-g1-cuda-physical-probe \
    oreslang-gpu-g1-cuda-adapter-compile-test --parallel 2
# CTest exits successfully on an empty selection unless --no-tests=error.
# Verbose output is necessary to preserve the hardware gate's receipt.
ctest --test-dir "$work/build" --no-tests=error -V \
    -R '^native_gpu_g1_physical_cuda_hardware_required$' \
    | tee "$work/physical.log"
grep -F "GPU_G1_DEVICE_RECEIPT source_head=$expected " "$work/physical.log" \
    | grep -F 'class=PHYSICAL_RESTRICTED_ATTO_MAIN_COMPILER_KERNEL_NOT_HOST_LAUNCH' \
    | grep -F 'runner_trust=EXTERNAL_REVIEW_REQUIRED' > "$work/receipt.txt"
printf '%s\n' 'CUDA G1 restricted source kernel/PTX driver-load proof only; not strict CUBIN AOT, guest host launch, or production CUDA parity.'
