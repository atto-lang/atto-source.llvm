#!/usr/bin/env bash
# Trusted source-repository exact Git-blob integration preflight. This does
# not authorize or perform cross-repository export or certify guest execution.
# Source #1896's compiler/ABI files and #1897's actor-turn runtime files were
# combined from exact blob IDs into this integrated review branch.
set -euo pipefail

expected_head="${1:-}"
if [[ ! "$expected_head" =~ ^[[:xdigit:]]{40}$ ]]; then
  echo "TENANTVM_UNIFIED_SOURCE_SHA_REQUIRED" >&2
  exit 2
fi
root="$(git rev-parse --show-toplevel)"
cd "$root"
if [[ "$(git rev-parse HEAD)" != "${expected_head,,}" ]]; then
  echo "TENANTVM_UNIFIED_WRONG_HEAD" >&2
  exit 1
fi
if [[ -n "$(git status --porcelain --untracked-files=all)" ]]; then
  echo "TENANTVM_UNIFIED_DIRTY_TREE" >&2
  exit 1
fi

# Each file must exist as a regular file and match the commit under test. Its
# content is not fixed here: the workflows that use this script build the
# compiler from these files and run the guest.
while IFS= read -r path; do
  [[ -n "$path" ]] || continue
  if [[ ! -f "$path" || -L "$path" ]]; then
    echo "TENANTVM_UNIFIED_MISSING_FILE $path" >&2
    exit 1
  fi
  actual="$(git rev-parse --verify "HEAD:$path")"
  disk="$(git hash-object -- "$path")"
  mode="$(git ls-tree HEAD -- "$path" | awk '{print $1}')"
  if [[ "$mode" != 100644 || "$disk" != "$actual" ]]; then
    echo "TENANTVM_UNIFIED_BLOB_OR_MODE_MISMATCH $path" >&2
    exit 1
  fi
  printf 'TENANTVM_EXACT_SOURCE_BLOB %s %s\n' "$path" "$actual"
done <<'SOURCE_FILES'
src/main/cpp/oreslang/main.cpp
tests/fixtures/tenantvm-trusted-scalar.atto
tests/native_tenantvm_atto_guest_test.cpp
src/main/cpp/oreslang/runtime/OresVM.hpp
src/main/cpp/oreslang/runtime/OresIsolateVM.hpp
src/main/cpp/oreslang/runtime/OresIsolateAbi.h
tests/native_tenantvm_actor_turn_object_test.cpp
tests/tenantvm_actor_turn_exact_checkout.sh
SOURCE_FILES

printf 'TENANTVM_UNIFIED_SOURCE_IDENTITY_VERIFIED head=%s mode=HOST_AOT_REVIEW_ONLY\n' "$expected_head"
