#!/usr/bin/env bash
# Build compiled Oreslang actor + native HTTP adapter; no Java/JIT at runtime.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
output="${1:-$root/build/native-http}"
mkdir -p "$output"
output="$(cd "$output" && pwd -P)"
compiler="${ORESLANG_LLVMC:-$root/build/oreslang-llvmc}"
clang="${CLANG:-clang}"
cxx="${CXX:-clang++}"
flags=(-O2 -g)
if [[ "${SANITIZE:-0}" == 1 ]]; then flags=(-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined); fi
worker="${ORESLANG_HTTP_WORKER_SOURCE:-$root/examples/native-http/worker.atto}"
worker="$(cd "$(dirname "$worker")" && pwd -P)/$(basename "$worker")"
"$compiler" "$worker" > "$output/worker.ll"
"$clang" "${flags[@]}" -x ir -c "$output/worker.ll" -o "$output/worker.o"
# The compiled object defines the optional native continuation entrypoint.
# Select it at link time (including Mach-O/ASan); legacy artifacts remain valid.
resume_flags=()
if nm -g "$output/worker.o" | awk '$2 ~ /^[Tt]$/ && $3 ~ /^_?oreslang_actor_HttpWorker_http_resume_string$/ { found=1 } END { exit !found }'; then
  resume_flags=(-DORES_NATIVE_HTTP_HAS_RESUME=1)
fi
runtime=()
for name in NativeActorScheduler ActorOwnedI64Heap NativeOresVM NativeActorFuture \
    SourceActorBootstrap NativeExecutionContextStore NativeContinuationStore \
    NativeAwaitTraceBridge NativeLogicalTrace NativeActorLogicalFramesV1 \
    NativeStringRegion NativeRecordRegion SourceActorStringIngress; do
  "$clang" "${flags[@]}" -std=c11 -pthread -I "$root/src/main/cpp" -c "$root/src/main/cpp/oreslang/runtime/$name.c" -o "$output/$name.o"
  runtime+=("$output/$name.o")
done
"$cxx" "${flags[@]}" ${resume_flags[@]+"${resume_flags[@]}"} -std=c++17 -Wall -Wextra -Wpedantic -Werror -pthread -I "$root/src/main/cpp" \
  "$root/examples/native-http/server.cpp" "$root/src/main/cpp/oreslang/runtime/NativeHttpActorTurn.cpp" \
  "$root/src/main/cpp/oreslang/runtime/NativeHttpClientV1.cpp" \
  "$root/src/main/cpp/oreslang/runtime/NativeHttpProxyV1.cpp" \
  "$output/worker.o" "${runtime[@]}" -o "$output/native-http-server"
python3 - "$root" "$output" "$compiler" "$clang" "$cxx" "$worker" <<'PYTHON'
import hashlib, json, pathlib, subprocess, sys
root, output = map(pathlib.Path, sys.argv[1:3])
def git(*args): return subprocess.check_output(['git', '-C', str(root), *args], text=True).strip()
files = sorted((root/'src/main/cpp/oreslang/runtime').glob('*'))
files += sorted((root/'examples/native-http').glob('*.atto'))
files += [root/'examples/native-http/server.cpp']
sources = {str(p.relative_to(root)): hashlib.sha256(p.read_bytes()).hexdigest() for p in files if p.is_file()}
worker = pathlib.Path(sys.argv[6])
receipt = {'worker_source': str(worker.relative_to(root)) if worker.is_relative_to(root) else str(worker),
           'worker_source_sha256': hashlib.sha256(worker.read_bytes()).hexdigest(),
           'source_commit': git('rev-parse', 'HEAD'), 'source_tree': git('rev-parse', 'HEAD^{tree}'),
           'dirty': bool(git('status', '--porcelain')), 'sources_sha256': sources,
           'binary_sha256': hashlib.sha256((output/'native-http-server').read_bytes()).hexdigest(),
           'compiler_sha256': hashlib.sha256(pathlib.Path(sys.argv[3]).read_bytes()).hexdigest(),
           'clang': subprocess.check_output([sys.argv[4], '--version'], text=True).splitlines()[0],
           'cxx': subprocess.check_output([sys.argv[5], '--version'], text=True).splitlines()[0]}
(output/'build-receipt.json').write_text(json.dumps(receipt, indent=2)+'\n')
PYTHON
printf '%s\n' "$output/native-http-server"
