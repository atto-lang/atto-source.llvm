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
if [[ "${SANITIZE:-0}" == thread ]]; then flags=(-O1 -g -fno-omit-frame-pointer -fsanitize=thread); fi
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
# A C or C++ program that keeps the guest's actors in a file (AttoSavedActorsV1.h)
# names its object here. Its `main` runs, and that of the guest does not.
host_flag=-DATTO_SAVED_ACTOR_HOST=0
if [[ -n "${ATTO_SAVED_ACTOR_HOST:-}" ]]; then
    [[ -f "$ATTO_SAVED_ACTOR_HOST" ]] || { printf 'ATTO_SAVED_ACTOR_HOST names the object of the host program\n' >&2; exit 2; }
    host_flag=-DATTO_SAVED_ACTOR_HOST=1
    link=("$ATTO_SAVED_ACTOR_HOST")
fi
# A program that runs inside another one, such as a phone app (AttoAppHostV1.h), is
# a library without a `main`. It has no door for an operator.
app_flag=-DATTO_APP_HOST=0
if [[ "${ATTO_APP_HOST:-0}" == 1 ]]; then
    if [[ "$host_flag" == *=1 || "${ATTO_ACTOR_UPGRADE:-0}" == 1 || "${ATTO_SCHEDULE_CONTROL:-0}" != 0 ]]; then
        printf 'ATTO_APP_HOST does not go with ATTO_SAVED_ACTOR_HOST, ATTO_ACTOR_UPGRADE or ATTO_SCHEDULE_CONTROL\n' >&2; exit 2
    fi
    app_flag=-DATTO_APP_HOST=1
    flags+=(-fPIC) # an app may put it into a shared library, as on Android
fi
if [[ "${ATTO_ACTOR_UPGRADE:-0}" == 1 || "$host_flag" == *=1 ]]; then
    nm -g "$object" | awk '$2 != "U" && $3 ~ /^_?atto_source_mail_(contract|schema)_table_v1$/ {found++} END {exit found != 2}' ||
        { printf 'ATTO_ACTOR_UPGRADE needs a program with general actors, from a compiler that writes their state schema\n' >&2; exit 2; }
    upgrade_flag=-DATTO_SOURCE_ACTOR_UPGRADE=1
    if [[ "$(uname -s)" != Darwin ]]; then link+=(-rdynamic -ldl); fi
fi
# A program under test runs in an order that `atto test --race` chooses and
# writes down what it did. Any other program contains none of that.
schedule_flag=-DATTO_SCHEDULE_CONTROL=0
if [[ "${ATTO_SCHEDULE_CONTROL:-0}" == [12] ]]; then
    [[ "$mail_flag" == *=1 ]] && ! nm -g "$object" | awk '$2 != "U" && $3 ~ /^_?atto_source_mail_contract_table_v1$/ {found=1} END {exit !found}' &&
        { printf 'ATTO_SCHEDULE_CONTROL needs the actor contract table of this program\n' >&2; exit 2; }
    schedule_flag=-DATTO_SCHEDULE_CONTROL=$ATTO_SCHEDULE_CONTROL # 2: with the elements of arrays
fi
# A program built with this can write down what its actors did.
events_flag=-DATTO_SOURCE_ACTOR_EVENTS=0
if [[ "${ATTO_ACTOR_EVENTS:-0}" == 1 ]]; then
    [[ "$mail_flag" == *=1 ]] || { printf 'ATTO_ACTOR_EVENTS needs a program with general actors\n' >&2; exit 2; }
    events_flag=-DATTO_SOURCE_ACTOR_EVENTS=1
fi
if [[ "$events_flag" == *=0 ]] && nm -g "$object" | awk '$NF ~ /^_?atto_source_mail_(site|fault|caught|wait)_v1$/ {found=1} END {exit !found}'; then
    printf 'this guest was compiled for debugging: build it with ATTO_ACTOR_EVENTS=1\n' >&2; exit 2
fi
# A program under test can stop as soon as an actor does something that the shared
# state machines of a supervisor and its child do not allow. Any other contains none of that.
boundary_flag=-DATTO_SOURCE_ACTOR_BOUNDARY=0
if [[ "${ATTO_ACTOR_BOUNDARY:-0}" == 1 ]]; then boundary_flag=-DATTO_SOURCE_ACTOR_BOUNDARY=1; fi
# A program that uses std.fs has the operations under it. Any other has none of them.
files_flag=-DATTO_SOURCE_FILES=0
if nm -g "$object" | awk '$NF ~ /^_?atto_source_fs_/ {found=1} END {exit !found}'; then files_flag=-DATTO_SOURCE_FILES=1; fi
# The same for the event-sourced actors that it calls. The thread for files serves them too.
durable_flag=-DATTO_SOURCE_DURABLE_CALLS=0
if nm -g "$object" | awk '$NF ~ /^_?atto_event_sourced_programs_v1$/ {found=1} END {exit !found}'; then
    durable_flag=-DATTO_SOURCE_DURABLE_CALLS=1
    files_flag=-DATTO_SOURCE_FILES=1
fi
# Their journal can also be on several computers. ATTO_EVENTLOG names the folder `capi` of
# atto-eventlog.rs, and ATTO_EVENTLOG_LIBRARY the one with the built libatto_eventlog_c.
eventlog_flags=(-DATTO_SOURCE_EVENTLOG=0)
if [[ -n "${ATTO_EVENTLOG:-}" && "$durable_flag" == *=1 ]]; then
    eventlog="$(cd "$ATTO_EVENTLOG" && pwd -P)"
    library="$(cd "${ATTO_EVENTLOG_LIBRARY:-$eventlog/target/release}" && pwd -P)"
    [[ -f "$eventlog/include/atto_eventlog_storage.hpp" ]] || { printf 'ATTO_EVENTLOG names the folder capi of atto-eventlog.rs\n' >&2; exit 2; }
    eventlog_flags=(-DATTO_SOURCE_EVENTLOG=1 -I "$eventlog/include" -I "$root/src/main/cpp/oreslang/runtime")
    link+=("-L$library" -latto_eventlog_c "-Wl,-rpath,$library")
fi
# The same for reading the environment.
env_flag=-DATTO_SOURCE_ENV=0
if nm -g "$object" | awk '$NF ~ /^_?atto_source_env_/ {found=1} END {exit !found}'; then env_flag=-DATTO_SOURCE_ENV=1; fi
# An app links SQLite only for a program that uses it: a phone may not have it.
sqlite_flag=-DATTO_SOURCE_SQLITE=1
if [[ "$app_flag" == *=1 ]] && ! nm -g "$object" | awk '$NF ~ /^_?ores_source_cli_sqlite_/ {found=1} END {exit !found}'; then sqlite_flag=-DATTO_SOURCE_SQLITE=0; fi
# A caller that links many guests against one unchanged checkout can name a
# directory for the runtime objects, so they compile once per set of flags.
units="$output"
if [[ -n "${ATTO_RUNTIME_OBJECTS:-}" ]]; then
    units="$ATTO_RUNTIME_OBJECTS/$(printf '%s ' "${flags[@]}" "$actor_flag" "$pipe_flag" "$mail_flag" "$upgrade_flag" "$schedule_flag" "$events_flag" "$boundary_flag" "$files_flag" "$durable_flag" "${eventlog_flags[@]}" "$env_flag" "$host_flag" "$app_flag" "$sqlite_flag" | shasum -a 256 | cut -c1-16)"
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
    unit "$name" "$clang" "${flags[@]}" "$schedule_flag" -std=c11 -pthread -I "$root/src/main/cpp" -c "$root/src/main/cpp/oreslang/runtime/$name.c"
done
if [[ "$schedule_flag" != *=0 ]]; then
    unit AttoScheduleControlV1 "$clang" "${flags[@]}" "$schedule_flag" -std=c11 -pthread -I "$root/src/main/cpp" -c "$root/src/main/cpp/oreslang/runtime/AttoScheduleControlV1.c"
fi
for name in NativeSourceRootV1 NativeSourceTransferV2 NativeSourceBytesV1 NativeSourceTcpV1; do
    unit "$name" "$cxx" "${flags[@]}" "$actor_flag" "$pipe_flag" "$mail_flag" "$upgrade_flag" "$schedule_flag" "$events_flag" "$boundary_flag" "$files_flag" "$durable_flag" "${eventlog_flags[@]}" "$env_flag" "$host_flag" "$app_flag" "$sqlite_flag" -std=c++17 -Wall -Wextra -Wpedantic -Werror -pthread -I "$root/src/main/cpp" -I "$root/native/include" -c "$root/src/main/cpp/oreslang/runtime/$name.cpp"
done
if [[ "$files_flag" == *=1 ]]; then
    unit host_fs_broker "$clang" "${flags[@]}" -std=c11 -pthread -I "$root/native/include" -c "$root/native/src/host_fs_broker.c"
fi
images=()
if [[ "$upgrade_flag" == *=1 ]]; then images=(AttoActorDeployV1 AttoDeployControlV1 AttoDeployStoreV1 AttoDeploySignatureV1)
elif [[ "$events_flag" == *=1 ]]; then images=(AttoActorDeployV1); fi # the digest of a file
code_flag=()
if [[ "$upgrade_flag" == *=1 ]]; then code_flag=("-DATTO_RUNTIME_CODE=\"$("$root/scripts/runtime-code.sh" cli)\""); fi
for name in ${images[@]+"${images[@]}"}; do
    unit "$name" "$clang" "${flags[@]}" ${code_flag[@]+"${code_flag[@]}"} -std=c11 -pthread -I "$root/src/main/cpp" -c "$root/src/main/cpp/oreslang/runtime/$name.c"
done
product="$output/native-cli"
if [[ "$app_flag" == *=1 ]]; then
    product="$output/libatto-app.a"
    rm -f "$product"
    "${AR:-ar}" rcs "$product" "$object" "${runtime[@]}" # the app links it with the C++ library, and -lsqlite3 if the guest uses that
else
    "$cxx" "${flags[@]}" -pthread "$object" "${runtime[@]}" ${link[@]+"${link[@]}"} -lsqlite3 -o "$product"
fi
python3 - "$root" "$output" "$object" "$clang" "$cxx" "${SANITIZE:-0}" "$product" <<'PY_RECEIPT'
import hashlib
import json
from pathlib import Path
import subprocess
import sys
root, output, guest = map(Path, sys.argv[1:4])
product = Path(sys.argv[7])
def git(*args):
    return subprocess.check_output(['git', '-C', str(root), *args], text=True).strip()
def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()
files = sorted((root / 'src/main/cpp/oreslang/runtime').rglob('*')) + [root / 'scripts/build-native-source-cli.sh']
loader = ['otool', '-L'] if sys.platform == 'darwin' else ['ldd']
receipt = {
    'runtime_commit': git('rev-parse', 'HEAD'),
    'runtime_tree': git('rev-parse', 'HEAD^{tree}'),
    'runtime_dirty': bool(git('status', '--porcelain')),
    'runtime_files_sha256': {str(p.relative_to(root)): sha(p) for p in files if p.is_file()},
    'compiled_source_object': str(guest),
    'compiled_source_object_sha256': sha(guest),
    'binary_sha256': sha(product),
    'clang': subprocess.check_output([sys.argv[4], '--version'], text=True).splitlines()[0],
    'cxx': subprocess.check_output([sys.argv[5], '--version'], text=True).splitlines()[0],
    'sanitized': sys.argv[6] != '0',
    'dynamic_dependencies': [] if product.suffix == '.a'
        else subprocess.check_output(loader + [str(product)], text=True).splitlines(),
}
(output / 'build-receipt.json').write_text(json.dumps(receipt, indent=2) + '\n')
PY_RECEIPT
printf '%s\n' "$product"
