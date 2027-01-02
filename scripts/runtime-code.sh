#!/usr/bin/env bash
# Prints a SHA-256 of the native runtime that a program built here gets: its
# sources, the build scripts, both C compilers and the flags that change its code.
# `atto-deploy inspect` shows the same number as `runtime_code` for a running program.
# usage: runtime-code.sh [cli|http]
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
kind="${1:-cli}"
cd "$root"
files=(scripts/runtime-code.sh "scripts/build-native-source-$kind.sh")
case "$kind" in
    cli) files+=(native/src/host_fs_broker.c) ;;
    http) files+=(examples/native-http/server.cpp) ;;
    *) printf 'usage: %s [cli|http]\n' "$0" >&2; exit 2 ;;
esac
{
    printf '%s\n' "$kind" "$(uname -sm)" "SANITIZE=${SANITIZE:-0}" "ATTO_ACTOR_BOUNDARY=${ATTO_ACTOR_BOUNDARY:-0}" \
        "ATTO_SCHEDULE_CONTROL=${ATTO_SCHEDULE_CONTROL:-0}" "ATTO_ACTOR_EVENTS=${ATTO_ACTOR_EVENTS:-0}"
    "${CLANG:-clang}" --version | head -1
    "${CXX:-clang++}" --version | head -1
    { printf '%s\0' "${files[@]}"; find src/main/cpp/oreslang/runtime native/include -type f \( -name '*.c' -o -name '*.cpp' -o -name '*.h' -o -name '*.hpp' \) -print0; } |
        LC_ALL=C sort -z | xargs -0 shasum -a 256
} | shasum -a 256 | cut -d' ' -f1
