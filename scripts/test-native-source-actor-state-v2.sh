#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
flags=(-O2)
if [[ "${SANITIZE:-0}" == 1 ]]; then flags=(-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined); fi
# The three guests share one unchanged runtime; compile it once per flag set.
export ATTO_RUNTIME_OBJECTS="$work/objects"
for kind in actor_state task_io task_scope; do
    "${CLANG:-clang}" "${flags[@]}" -std=c11 -Wall -Wextra -Wpedantic -Werror -I "$root/src/main/cpp" \
        -c "$root/tests/native_source_${kind}_v2_test.c" -o "$work/$kind.o"
    "$root/scripts/build-native-source-cli.sh" "$work/$kind.o" "$work/$kind" >/dev/null
done
"${PYTHON:-python3}" - "$work/actor_state/native-cli" "$work/task_io/native-cli" "$work/task_scope/native-cli" <<'PY'
import pathlib
import select
import subprocess
import sys
import tempfile
import time
for carriers in (1,4):
    for trial in range(10):
        for binary in (sys.argv[1], sys.argv[3]):
            result=subprocess.run([binary, '--carriers', str(carriers), '--'], capture_output=True, timeout=10)
            assert (result.returncode,result.stdout,result.stderr)==(0,b'',b''),(binary,carriers,trial,result)
    with tempfile.TemporaryDirectory() as directory:
        path=pathlib.Path(directory).resolve()/'tail'
        path.write_bytes(b'initial\n')
        child=subprocess.Popen([sys.argv[2],'--carriers',str(carriers),'--allow-read='+str(path),'--',str(path)],
                               stdout=subprocess.PIPE,stderr=subprocess.PIPE)
        try:
            assert select.select([child.stdout],[],[],5)[0], 'missing initial task channel acknowledgement'
            assert child.stdout.readline()==b'ready\n'
            with path.open('ab',buffering=0) as stream:
                stream.write(b'caf\xc3')
                time.sleep(.1)
                assert child.poll() is None
                stream.write(b'\xa9\n')
            out,err=child.communicate(timeout=5)
            assert (child.returncode,out,err)==(0,b'',b''),(carriers,child.returncode,out,err)
        finally:
            if child.poll() is None:
                child.kill()
                child.wait()
print('NATIVE_SOURCE_STATEFUL_ACTOR_TASK_IO_V2_PASS=42')
PY
