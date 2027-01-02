#!/bin/sh
set -eu
test "$#" = 1
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
"${ATTO_LLVM_COMPILER:?set compiler path}" "$1" -o "$tmp/guest" --supervised-actor-v1
"$tmp/guest"
