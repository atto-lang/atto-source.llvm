#!/usr/bin/env bash
# Signatures of actor images, files with trusted keys and the record of a signed
# image. Env: CC (default clang); ATTO_COMMON_SOURCE, a checkout that holds the
# shared vectors: then the copy here must be the same.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"; cd "$root"
rt=src/main/cpp/oreslang/runtime; vectors=tests/fixtures/atto-hot-deploy/image-signature-vectors-v1.txt
[ -z "${ATTO_COMMON_SOURCE:-}" ] || cmp "$ATTO_COMMON_SOURCE/contracts/v1/hot-deploy/image-signature-vectors-v1.txt" "$vectors"
work="$(mktemp -d)"; trap 'rm -rf "$work"' EXIT
check() { # NAME FLAGS...
  local dir="$work/$1"; shift; mkdir -m 700 "$dir" "$dir/store"
  "${CC:-clang}" -std=c11 -g -Wall -Wextra -Wpedantic -Werror "$@" -I src/main/cpp tests/atto_deploy_signature_v1_test.c \
    "$rt/AttoDeploySignatureV1.c" "$rt/AttoDeployStoreV1.c" -o "$dir/test"
  "$dir/test" "$vectors" "$dir/store"
}
check O0 -O0 -fsanitize=address,undefined -fno-sanitize-recover=undefined & a=$!
check O2 -O2 & b=$!
wait "$a"; wait "$b"
echo ATTO_DEPLOY_SIGNATURE_V1_GATE_PASS
