#!/usr/bin/env bash
set -euo pipefail
if [[ $# -ne 4 ]]; then
  echo "usage: $0 <oreslang-llvmc> <clang> <owner-host> <source.atto>" >&2
  exit 64
fi
COMPILER="$1"
CLANG="$2"
HOST="$3"
SOURCE="$4"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
"$COMPILER" --owner-backed-inverted-abi "$SOURCE" > "$TMP/source-owner.ll"
test -s "$TMP/source-owner.ll"
grep -q '@atto_inverted_owner_append_i64_pair_v1' "$TMP/source-owner.ll"
grep -q '@atto_inverted_owner_acquire_write_v1' "$TMP/source-owner.ll"
grep -q '@atto_inverted_owner_acquire_read_v1' "$TMP/source-owner.ll"
if grep -Eq 'alloca \[[0-9]+ x i64\]' "$TMP/source-owner.ll"; then
  echo "FAIL: production owner ABI IR contains shadow stack columns" >&2
  exit 1
fi
"$CLANG" -x ir -shared -fPIC "$TMP/source-owner.ll" -o "$TMP/source-owner.so"
timeout 15s "$HOST" "$TMP/source-owner.so"
