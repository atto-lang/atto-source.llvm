#!/usr/bin/env bash
# Link a compiled generic source-root graph against the VM-owned CLI runtime.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
if [[ $# != 2 ]]; then printf 'usage: %s GUEST_OBJECT OUTPUT_DIRECTORY\n' "$0" >&2; exit 2; fi
object="$(cd "$(dirname "$1")" && pwd -P)/$(basename "$1")"
[[ -f "$object" ]]
mkdir -p "$2"
output="$(cd "$2" && pwd -P)"
clang="${CLANG:-clang}"
cxx="${CXX:-clang++}"
flags=(-O2 -g)
if [[ "${SANITIZE:-0}" == 1 ]]; then flags=(-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined); fi
runtime=()
# On Mach-O a direct weak import in the executable still needs a defining
# object. Admit the complete optional descriptor inventory at native link.
actor_symbols="$(nm -g "$object" | awk '$2 == "T" && $3 ~ /^_?oreslang_source_actor_(count|descriptor)_v[12]$/ {print substr($3,length($3),1)}' | sort | tr '\n' ' ')"
actor_flag=-DORES_SOURCE_HAS_GENERIC_ACTORS=0
case "$actor_symbols" in
    '') ;;
    '1 1 ') actor_flag=-DORES_SOURCE_HAS_GENERIC_ACTORS=1 ;;
    '2 2 ') actor_flag=-DORES_SOURCE_HAS_GENERIC_ACTORS_V2=1 ;;
    *) printf 'incomplete or mixed generic source actor descriptor inventory\n' >&2; exit 2 ;;
esac
pipe_symbols="$(nm -g "$object" | awk '$2 == "T" && $3 ~ /^_?oreslang_source_pipe_actor_(count|descriptor)_v1$/ {count++} END {print count+0}')"
pipe_flag=-DORES_SOURCE_HAS_PIPE_ACTORS=0
case "$pipe_symbols" in
    0) ;;
    2) pipe_flag=-DORES_SOURCE_HAS_PIPE_ACTORS=1 ;;
    *) printf 'incomplete source pipe actor descriptor inventory\n' >&2; exit 2 ;;
esac
network_flag=-DORES_SOURCE_HAS_NETWORK=0
if nm -u "$object" | awk '$NF ~ /^_?ores_source_cli_net_(listen|accept|read|write|split)$/ {found=1} END {exit !found}'; then
    network_flag=-DORES_SOURCE_HAS_NETWORK=1
fi
mail_symbols="$(nm -g "$object" | awk '$2 != "U" && $3 ~ /^_?oreslang_source_mail_actor_(count|table)_v1$/ {count++} END {print count+0}')"
mail_flag=-DORES_SOURCE_HAS_MAIL_ACTORS=0
case "$mail_symbols" in
    0) ;;
    2) mail_flag=-DORES_SOURCE_HAS_MAIL_ACTORS=1 ;;
    *) printf 'incomplete general actor descriptor inventory\n' >&2; exit 2 ;;
esac
# A program that takes new actor code while it runs has an operator socket, and
# exports the runtime to the images it loads. Any other program has neither.
upgrade_flag=-DATTO_SOURCE_ACTOR_UPGRADE=0
link=()
if [[ "${ATTO_ACTOR_UPGRADE:-0}" == 1 ]]; then
    nm -g "$object" | awk '$2 != "U" && $3 ~ /^_?atto_source_mail_contract_table_v1$/ {found=1} END {exit !found}' ||
        { printf 'ATTO_ACTOR_UPGRADE needs a program with general actors\n' >&2; exit 2; }
    upgrade_flag=-DATTO_SOURCE_ACTOR_UPGRADE=1
    if [[ "$(uname -s)" != Darwin ]]; then link=(-rdynamic -ldl); fi
fi
# A caller that links many guests against one unchanged checkout can name a
# directory for the runtime objects, so they compile once per set of flags.
units="$output"
if [[ -n "${ATTO_RUNTIME_OBJECTS:-}" ]]; then
    units="$ATTO_RUNTIME_OBJECTS/$(printf '%s ' "${flags[@]}" "$actor_flag" "$pipe_flag" "$network_flag" "$mail_flag" "$upgrade_flag" | shasum -a 256 | cut -c1-16)"
    mkdir -p "$units"
fi
unit() { # unit NAME COMMAND...: compile NAME.o unless this run already has it
    local target="$units/$1.o"
    shift
    if [[ "$units" == "$output" || ! -f "$target" ]]; then
        "$@" -o "$target.$$"
        mv -f "$target.$$" "$target"
    fi
    runtime+=("$target")
}
for name in NativeActorScheduler ActorOwnedI64Heap NativeOresVM NativeActorFuture SourceActorBootstrap \
    NativeExecutionContextStore NativeContinuationStore NativeAwaitTraceBridge NativeLogicalTrace \
    NativeActorLogicalFramesV1 NativeStringRegion SourceActorStringIngress NativeRecordRegion NativeIntArrayRegion NativeProcessValues NativeStringArrayCodec NativeStringSplit NativeRecordTextRetention; do
    unit "$name" "$clang" "${flags[@]}" -std=c11 -pthread -I "$root/src/main/cpp" -c "$root/src/main/cpp/oreslang/runtime/$name.c"
done
for name in NativeSourceRootV1 NativeSourceTransferV2 NativeSourceBytesV1 NativeSourceTcpV1; do
    unit "$name" "$cxx" "${flags[@]}" "$actor_flag" "$pipe_flag" "$network_flag" "$mail_flag" "$upgrade_flag" -std=c++17 -Wall -Wextra -Wpedantic -Werror -pthread -I "$root/src/main/cpp" -c "$root/src/main/cpp/oreslang/runtime/$name.cpp"
done
if [[ "$upgrade_flag" == *=1 ]]; then
    unit AttoImageFileV1 "$clang" "${flags[@]}" -std=c11 -pthread -I "$root/src/main/cpp" -c "$root/src/main/cpp/oreslang/runtime/AttoImageFileV1.c"
fi
"$cxx" "${flags[@]}" -pthread "$object" "${runtime[@]}" ${link[@]+"${link[@]}"} -lsqlite3 -o "$output/native-cli"
python3 - "$root" "$output" "$object" "$clang" "$cxx" "${SANITIZE:-0}" <<'PY_RECEIPT'
import hashlib
import json
from pathlib import Path
import subprocess
import sys
root, output, guest = map(Path, sys.argv[1:4])
def git(*args):
    return subprocess.check_output(['git', '-C', str(root), *args], text=True).strip()
def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()
files = sorted((root / 'src/main/cpp/oreslang/runtime').glob('*')) + [root / 'scripts/build-native-source-cli.sh']
loader = ['otool', '-L'] if sys.platform == 'darwin' else ['ldd']
receipt = {
    'runtime_commit': git('rev-parse', 'HEAD'),
    'runtime_tree': git('rev-parse', 'HEAD^{tree}'),
    'runtime_dirty': bool(git('status', '--porcelain')),
    'runtime_files_sha256': {str(p.relative_to(root)): sha(p) for p in files if p.is_file()},
    'compiled_source_object': str(guest),
    'compiled_source_object_sha256': sha(guest),
    'binary_sha256': sha(output / 'native-cli'),
    'clang': subprocess.check_output([sys.argv[4], '--version'], text=True).splitlines()[0],
    'cxx': subprocess.check_output([sys.argv[5], '--version'], text=True).splitlines()[0],
    'sanitized': sys.argv[6] == '1',
    'dynamic_dependencies': subprocess.check_output(loader + [str(output / 'native-cli')], text=True).splitlines(),
}
(output / 'build-receipt.json').write_text(json.dumps(receipt, indent=2) + '\n')
PY_RECEIPT
printf '%s\n' "$output/native-cli"
