#!/usr/bin/env bash
set -euo pipefail
if [[ $# -ne 3 ]]; then
  echo "usage: $0 <verified-mir-emitter-test> <owner-host-harness> <clang>" >&2
  exit 64
fi
EMITTER="$1"
HOST="$2"
CLANG="$3"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
"$EMITTER" --emit > "$TMP/verified-owner-mir.ll"
test -s "$TMP/verified-owner-mir.ll"
"$CLANG" -x ir -shared -fPIC "$TMP/verified-owner-mir.ll" -o "$TMP/verified-owner-mir.so"
"$HOST" "$TMP/verified-owner-mir.so"
