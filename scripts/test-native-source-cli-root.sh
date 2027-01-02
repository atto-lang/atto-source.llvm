#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
flags=(-O2)
if [[ "${SANITIZE:-0}" == 1 ]]; then flags=(-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined); fi
"${CLANG:-clang}" "${flags[@]}" -std=c11 -I "$root/src/main/cpp" -c "$root/tests/native_source_cli_root_test.c" -o "$work/guest.o"
"$root/scripts/build-native-source-cli.sh" "$work/guest.o" "$work/runtime" >/dev/null
"${PYTHON:-python3}" "$root/tests/native_source_cli_root_test.py" "$work/runtime/native-cli"
