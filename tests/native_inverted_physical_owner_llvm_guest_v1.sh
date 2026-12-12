#!/usr/bin/env bash
set -euo pipefail
if [[ $# -ne 3 ]]; then
  echo "usage: $0 <host-harness> <clang> <llvm-ir>" >&2
  exit 64
fi
HARNESS="$1"
CLANG="$2"
IR="$3"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
"$CLANG" -x ir -shared -fPIC "$IR" -o "$TMP/owner-guest.so"
"$HARNESS" "$TMP/owner-guest.so"
