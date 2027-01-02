#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
flags=(-O2)
if [[ "${SANITIZE:-0}" == 1 ]]; then flags=(-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined); fi
"${CLANG:-clang}" "${flags[@]}" -std=c11 -Wall -Wextra -Wpedantic -Werror -I "$root/src/main/cpp" \
    -c "$root/tests/native_source_pipe_v1_test.c" -o "$work/guest.o"
"$root/scripts/build-native-source-cli.sh" "$work/guest.o" "$work/runtime" >/dev/null
"${PYTHON:-python3}" - "$work/runtime/native-cli" <<'PY'
import subprocess
import sys
import select
import signal
payload=b''.join(f'{index:03d} café '.encode()+b'x'*1024+b'\n' for index in range(200))
for carriers in (1,4):
    for trial in range(10):
        result=subprocess.run([sys.argv[1],'--carriers',str(carriers),'--'],input=payload,capture_output=True,timeout=20)
        assert (result.returncode,result.stdout,result.stderr)==(0,payload,b''),(carriers,trial,result.returncode,result.stderr)
        child=subprocess.Popen([sys.argv[1],'--carriers',str(carriers),'--','cancel'],stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE)
        try:
            assert child.wait(timeout=10)==0, (carriers,trial,child.stderr.read())
            assert child.stdout.read()==b'' and child.stderr.read()==b''
        finally:
            if child.poll() is None:
                child.kill()
                child.wait()
            child.stdin.close()
        child=subprocess.Popen([sys.argv[1],'--carriers',str(carriers),'--','signal'],stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE)
        try:
            assert select.select([child.stdout],[],[],5)[0] and child.stdout.readline()==b'ready\n'
            child.send_signal(signal.SIGTERM)
            assert child.wait(timeout=10)==143, (carriers,trial,child.stderr.read())
            assert child.stdout.read()==b'' and child.stderr.read()==b''
        finally:
            if child.poll() is None:
                child.kill()
                child.wait()
            child.stdin.close()
print('NATIVE_SOURCE_PIPE_V1_PASS=60 rows_per_trial=200 idle_cancellation=20 sigterm=20')
PY
