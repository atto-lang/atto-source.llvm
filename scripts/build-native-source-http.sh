#!/usr/bin/env bash
# Link an independently compiled, complete HTTP source graph object against the
# native VM/scheduler. Compiler-emitted root and actor descriptors are required.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
if [[ $# != 2 ]]; then
  printf 'usage: %s COMPILED_SOURCE_OBJECT OUTPUT_DIRECTORY\n' "$0" >&2
  exit 2
fi
object="$(cd "$(dirname "$1")" && pwd -P)/$(basename "$1")"
[[ -f "$object" ]]
mkdir -p "$2"
output="$(cd "$2" && pwd -P)"
clang="${CLANG:-clang}"
cxx="${CXX:-clang++}"
flags=(-O2 -g)
if [[ "${SANITIZE:-0}" == 1 ]]; then
  flags=(-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined)
fi
runtime=()
for name in NativeActorScheduler ActorOwnedI64Heap NativeOresVM NativeActorFuture \
    SourceActorBootstrap NativeExecutionContextStore NativeContinuationStore \
    NativeAwaitTraceBridge NativeLogicalTrace NativeActorLogicalFramesV1 \
    NativeStringRegion SourceActorStringIngress NativeRecordRegion NativeIntArrayRegion NativeActorStringState NativeProcessValues NativeStringArrayCodec NativeStringSplit; do
  "$clang" "${flags[@]}" -std=c11 -pthread -I "$root/src/main/cpp" \
    -c "$root/src/main/cpp/oreslang/runtime/$name.c" -o "$output/$name.o"
  runtime+=("$output/$name.o")
done
"$cxx" "${flags[@]}" -DORES_NATIVE_HTTP_SOURCE_ROOT=1 -std=c++17 \
  -Wall -Wextra -Wpedantic -Werror -pthread -I "$root/src/main/cpp" \
  "$root/examples/native-http/server.cpp" \
  "$root/src/main/cpp/oreslang/runtime/NativeHttpActorTurn.cpp" \
  "$root/src/main/cpp/oreslang/runtime/NativeHttpClientV1.cpp" \
  "$root/src/main/cpp/oreslang/runtime/NativeHttpProxyV1.cpp" \
  "$root/src/main/cpp/oreslang/runtime/NativeSourceHttpActorOperationsV1.cpp" \
  "$object" "${runtime[@]}" -o "$output/native-http-server"
python3 - "$root" "$output" "$object" "$clang" "$cxx" "${SANITIZE:-0}" <<'PY'
import hashlib
import json
from pathlib import Path
import subprocess
import sys

root, output, obj = map(Path, sys.argv[1:4])
def git(*args):
    return subprocess.check_output(['git', '-C', str(root), *args], text=True).strip()
def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()
files = sorted((root / 'src/main/cpp/oreslang/runtime').glob('*'))
files += [root / 'examples/native-http/server.cpp', root / 'scripts/build-native-source-http.sh']
receipt = {
    'runtime_commit': git('rev-parse', 'HEAD'),
    'runtime_tree': git('rev-parse', 'HEAD^{tree}'),
    'runtime_dirty': bool(git('status', '--porcelain')),
    'runtime_files_sha256': {str(p.relative_to(root)): sha(p) for p in files if p.is_file()},
    'compiled_source_object': str(obj),
    'compiled_source_object_sha256': sha(obj),
    'binary_sha256': sha(output / 'native-http-server'),
    'clang': subprocess.check_output([sys.argv[4], '--version'], text=True).splitlines()[0],
    'cxx': subprocess.check_output([sys.argv[5], '--version'], text=True).splitlines()[0],
    'sanitized': sys.argv[6] == '1',
}
(output / 'build-receipt.json').write_text(json.dumps(receipt, indent=2) + '\n')
PY
printf '%s\n' "$output/native-http-server"
