#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
flags=(-O2)
if [[ "${SANITIZE:-0}" == 1 ]]; then flags=(-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined); fi
"${CLANG:-clang}" "${flags[@]}" -std=c11 -Wall -Wextra -Wpedantic -Werror -I "$root/src/main/cpp" -c "$root/tests/native_source_actor_reply_test.c" -o "$work/guest.o"
"$root/scripts/build-native-source-cli.sh" "$work/guest.o" "$work/runtime" >/dev/null
"${PYTHON:-python3}" - "$work/runtime/native-cli" <<'PY'
import subprocess
import sys
for carriers in (1, 4):
    for trial in range(10):
        result = subprocess.run([sys.argv[1], '--carriers', str(carriers), '--'], capture_output=True, timeout=10)
        assert (result.returncode, result.stdout, result.stderr) == (0, b'', b''), (carriers, trial, result)
print('SCALAR_ACTOR_REPLY_TASK_ABI_PASS=20')
PY
