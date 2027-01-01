#!/usr/bin/env bash
# Compiled code reads AttoIntArrayView at fixed offsets, so they must be the
# same on every target. Needs no libc or linker for the targets: it only checks
# the types. tests/native_cross_target_matrix.rs compiles the whole runtime.
set -euo pipefail
if [[ $# -ne 1 ]]; then
  echo "usage: $0 <clang>" >&2
  exit 2
fi
clang="$1"
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"

for target in x86_64-unknown-linux-gnu aarch64-unknown-linux-gnu i686-unknown-linux-gnu \
    armv7-unknown-linux-gnueabihf arm64-apple-macosx; do
  for language in "c -std=c11 -DATTO_ASSERT=_Static_assert" "c++ -std=c++17 -DATTO_ASSERT=static_assert"; do
    # shellcheck disable=SC2086
    "$clang" --target="$target" -ffreestanding -fsyntax-only -Wall -Werror -Wno-pragma-once-outside-header \
      -I "$root/src/main/cpp" -x $language - <<'EOF'
#include <stddef.h>
#include "oreslang/runtime/NativeIntArrayRegion.h"
ATTO_ASSERT(offsetof(AttoIntArrayView, values) == 0, "values");
ATTO_ASSERT(offsetof(AttoIntArrayView, capacity) == 8, "capacity");
ATTO_ASSERT(offsetof(AttoIntArrayView, length) == 16, "length");
ATTO_ASSERT(sizeof(AttoIntArrayView) == 24, "size");
EOF
  done
done
echo "int array view: offsets 0, 8 and 16 on x86_64, aarch64, i686, armv7 and macOS arm64"
