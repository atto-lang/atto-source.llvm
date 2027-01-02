#!/usr/bin/env bash
# Compile one .atto file to a native program, run it and exit with its status.
#   scripts/run-guest-main.sh <oreslang-llvmc> <clang> <file>
# Exit 1: the compiler rejected the file. Exit 125: clang could not build it.
set -u
dir=$(mktemp -d) || exit 125
trap 'rm -rf "$dir"' EXIT
"$1" "$3" > "$dir/guest.ll" || exit 1
"$2" -w -x ir "$dir/guest.ll" -o "$dir/guest" >&2 || exit 125
"$dir/guest"
