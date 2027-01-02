#!/usr/bin/env bash
# Build from an explicit sibling atto-source.rs checkout. No network access.
set -euo pipefail
root="$(cd "$(dirname "$0")" && pwd)"
frontend="$(cd "${1:?path to atto-source.rs}" && pwd)"
dest="${2:?destination for atto-llvm-array}"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
cargo build --manifest-path "$frontend/Cargo.toml" --locked --offline --lib --target-dir "$work"
rustc --edition=2021 --extern "atto_compiler=$work/debug/libatto_compiler.rlib" \
  -L "dependency=$work/debug/deps" "$root/main.rs" -o "$dest"
