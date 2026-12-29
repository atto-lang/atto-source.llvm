#!/usr/bin/env bash
# Linux test adapter. Input source comes from the requesting test, never TCP.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
dir=${1:?temporary output directory}
: "${NODE_INCLUDE:?set NODE_INCLUDE to the Node-API header directory}"
"${CXX:-c++}" -std=c++17 -I"$here/../../src/main/cpp" "$here/emit.cpp" -o "$dir/emit"
for field in count balance; do
  "$dir/emit" < "$dir/$field.atto" > "$dir/$field.ll"
  if "$dir/emit" < "$dir/$field.invalid.atto" > "$dir/invalid.ll" 2>"$dir/error"; then
    exit 1
  fi
  grep -qx E_DURABLE_COUNTER_ACTOR_ABI "$dir/error"
  test ! -s "$dir/invalid.ll"
  "${CLANG:-clang}" -fPIC -c "$dir/$field.ll" -o "$dir/$field.o"
  "${CC:-cc}" -Wall -Wextra -Werror -Wno-unused-parameter -fPIC -shared -I"$NODE_INCLUDE" \
    "$here/bridge.c" "$dir/$field.o" -o "$dir/$field.node"
done
