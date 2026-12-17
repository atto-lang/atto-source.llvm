#!/usr/bin/env bash
# Trusted local Linux x86-64 build directory, serialized writer. Inputs must
# come from the checked scalar compiler. This checks linkage, not provenance.
set -euo pipefail
export LC_ALL=C
unset LD_PRELOAD LD_LIBRARY_PATH LD_AUDIT
[[ $# == 5 ]] || { echo 'usage: link-scalar-provider-v1.sh CLANG static|shared PROVIDER_IR CONSUMER_OBJECT OUTPUT' >&2; exit 64; }
[[ $(uname -sm) == 'Linux x86_64' ]] || exit 77
clang=$(realpath -e -- "$1")
mode=$2
ir=$(realpath -e -- "$3")
consumer=$(realpath -e -- "$4")
dir=$(realpath -e -- "$(dirname -- "$5")")
name=$(basename -- "$5")
out=$dir/$name
case "$mode" in
    static) [[ $name =~ ^lib[A-Za-z0-9_]+\.a$ ]] || exit 64 ;;
    shared) [[ $name =~ ^lib[A-Za-z0-9_]+\.so\.[0-9]+$ ]] || exit 64 ;;
    *) exit 64 ;;
esac
[[ ! -L $out && (! -e $out || -f $out) && $out != "$ir" && $out != "$consumer" && $out != "$clang" ]] || exit 64
stage=$(mktemp -d "$dir/.scalar-link.XXXXXXXX")
trap 'rm -rf -- "$stage"' EXIT
nm --undefined-only --format=posix "$consumer" > "$stage/imports"
slot=$(awk '$1 ~ /^__atto_slot_v1_/ {print $1}' "$stage/imports")
[[ $slot =~ ^__atto_slot_v1_[0-9a-f]{64}$ ]] || { echo 'expected one scalar import' >&2; exit 65; }
"$clang" -Wno-override-module -O2 -fPIC -x ir -c "$ir" -o "$stage/provider.o"
candidate=$stage/$name
if [[ $mode == static ]]; then
    # Always build a fresh archive. Updating an old archive can retain removed members.
    ar rcsD "$candidate" "$stage/provider.o"
    [[ $(ar t "$candidate") == provider.o ]]
    nm -g --defined-only --format=posix "$stage/provider.o" > "$stage/exports"
else
    "$clang" -shared -Wl,-z,defs,-z,now,-z,text,-soname,"$name" "$stage/provider.o" -o "$candidate"
    readelf -d "$candidate" > "$stage/dynamic"
    grep -Fq "Library soname: [$name]" "$stage/dynamic"
    nm -D --defined-only --format=posix "$candidate" > "$stage/exports"
fi
awk -v slot="$slot" 'NR==1 && $1==slot && $2=="T" {ok=1} END {exit !(ok && NR==1)}' "$stage/exports" ||
    { echo 'provider does not match consumer slot' >&2; exit 65; }
# Same filesystem. A failed compile, archive or export check leaves the
# previous library intact. Static applications still need a final relink.
mv -fT -- "$candidate" "$out"
