#!/usr/bin/env bash
# Single-entry local cache for the checked scalar profile. Trusted private
# workspace, immutable installation, cooperative writers. stdout is the object
# snapshot, so a concurrent update cannot change the caller's chosen bytes.
set -euo pipefail
export LC_ALL=C
unset LD_PRELOAD LD_LIBRARY_PATH LD_AUDIT
[[ $# == 12 ]] || { echo 'usage: build-scalar-consumer-v1.sh COMPILER CLANG AUDITOR CACHE INSTALL_SHA DOMAIN RELEASE MODULE SOURCE_SHA SOURCE HEADER_SHA HEADER' >&2; exit 64; }
[[ $(uname -sm) == 'Linux x86_64' ]] || exit 77
cc=$(realpath -e -- "$1")
clang=$(realpath -e -- "$2")
audit=$(realpath -e -- "$3")
cache=$4
installation=$5
domain=$6
release=$7
module=$8
src_pin=$9
src=${10}
header_pin=${11}
header=${12}
[[ $installation =~ ^[0-9a-f]{64}$ && ! $installation =~ ^0+$ ]] || exit 64
[[ -f $src && ! -L $src && -f $header && ! -L $header ]] || exit 65
[[ -d $cache && ! -L $cache && -O $cache && $(stat -c %a -- "$cache") == 700 ]] || exit 65
cache=$(realpath -e -- "$cache")
umask 077
exec 9< "$cache"
flock -x 9
stage=$(mktemp -d "$cache/.build.XXXXXXXX")
trap 'rm -rf -- "$stage"' EXIT
hash() { sha256sum < "$1" | cut -d' ' -f1; }
# Bound both copies before hashing. Compile the same bytes that were keyed.
head -c 65537 -- "$src" > "$stage/main.atto"
head -c 4097 -- "$header" > "$stage/api.oresi"
[[ $(stat -c %s "$stage/main.atto") -le 65536 && $(stat -c %s "$stage/api.oresi") -le 4096 ]]
[[ $(hash "$stage/main.atto") == "$src_pin" && $(hash "$stage/api.oresi") == "$header_pin" ]] ||
    { echo 'scalar input pin mismatch' >&2; exit 65; }
flags=(-target x86_64-unknown-linux-gnu -Wno-override-module -O2 -x ir -c)
key() {
    local tool
    {
        printf '%s\0' scalar-consumer-v1 "$installation" "$domain" "$release" "$module" \
            "$src_pin" "$header_pin" "${flags[@]}"
        for tool in "$cc" "$clang" "$audit"; do
            printf '%s\0' "$tool"
            sha256sum < "$tool" || return 1
        done
    } | sha256sum | cut -d' ' -f1
}
expected=$(key)
obj=$cache/consumer.o
receipt=$cache/receipt
for path in "$obj" "$receipt"; do
    [[ ! -L $path && ( ! -e $path || -f $path ) ]] || exit 65
done
if [[ -s $obj && -f $receipt && $(stat -c %s "$obj") -le 2097152 ]] &&
    printf '%s %s\n' "$expected" "$(hash "$obj")" | cmp -s - "$receipt"; then
    echo 'scalar cache hit' >&2
    cat "$obj"
    exit 0
fi
"$cc" --experimental-scalar-link-v1 consumer "$domain" "$release" "$module" \
    "$src_pin" "$stage/main.atto" "$header_pin" "$stage/api.oresi" > "$stage/main.ll"
"$audit" "$stage/main.ll" >&2
"$clang" "${flags[@]}" "$stage/main.ll" -o "$stage/main.o"
[[ -s $stage/main.o && $(stat -c %s "$stage/main.o") -le 2097152 ]]
[[ $(key) == "$expected" ]] || { echo 'scalar toolchain changed' >&2; exit 65; }
# A crash between renames leaves an inconsistent pair. The next read checks
# both hashes and recompiles on any mismatch, including a truncated receipt.
printf '%s %s\n' "$expected" "$(hash "$stage/main.o")" > "$stage/receipt"
mv -fT "$stage/main.o" "$obj"
mv -fT "$stage/receipt" "$receipt"
echo 'scalar cache miss' >&2
cat "$obj"
