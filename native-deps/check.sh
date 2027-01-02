#!/bin/sh
# Inputs are trusted absolute paths to the JS frontend, manager, ABI checkout.
set -eu
test "$#" -eq 3 || exit 64
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
frontend=$1
manager=$2
abi=$3
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir -m700 "$tmp/store"
compile_driver() {
    "${CXX:-c++}" -std=c++17 -Wall -Wextra -Werror -I"$here/../src/main/cpp" "$here/driver-test.cpp" "$@"
}
compile_driver -o "$tmp/driver"
compile_driver -DATTO_TENANT_ONLY -o "$tmp/tenant-driver"
driver=${ATTO_LLVM_DRIVER:-$tmp/driver}
manifest=$tmp/.atto.pkg.toml
image=$abi/build/archive.so
helper=$abi/build/pinned
hash=$(sha256sum "$image" | cut -d' ' -f1)
cp "$here/archive.atto" "$tmp/main.atto"
cat > "$manifest" <<END
schema_version="1"
[project]
name="archive_demo"
version="1"
root="."
[entrypoints]
main="main.atto"
[native]
archive="$hash"
END
reject() {
    expected=$1
    shift
    status=0
    "$@" >"$tmp/out" 2>"$tmp/err" || status=$?
    test "$status" = "$expected" && test ! -s "$tmp/out" || {
        cat "$tmp/err" >&2
        echo "expected $expected with empty stdout, got $status" >&2
        exit 1
    }
}
cpp_emit() {
    "$driver" --native-dep-v1 "$1" archive roundtrip_blocking "$hash" "$tmp/main.atto"
}
emit() {
    node "$here/emit.mjs" "$frontend" "$tmp/main.atto" "$1" archive roundtrip_blocking "$hash"
}
node_reference() {
    node "$here/node-reference.mjs" "$frontend" "$manager" "$helper" "$tmp/store" "$manifest" "$hash" "$@"
}
reject_source() {
    reject 1 cpp_emit regular
    reject 1 emit regular
    grep -q "Error: $1" "$tmp/err"
    reject 1 node_reference
    grep -q "Error: $1" "$tmp/err"
}
reject 1 cpp_emit tenant
reject 1 "$tmp/tenant-driver" --native-dep-v1 regular archive roundtrip_blocking "$hash" "$tmp/main.atto"
reject 1 "$driver" --native-dep-v1 regular archive roundtrip_blocking "$hash" "$tmp/main.atto" --guest-abi=tenant-vm
reject 1 "$driver" --native-dep-v1 regular other roundtrip_blocking "$hash" "$tmp/main.atto"
reject 1 node "$here/emit.mjs" "$frontend" "$tmp/main.atto" regular archive roundtrip_blocking "$hash" tenant
grep -q 'Error: E_NATIVE_ARGUMENTS' "$tmp/err"
reject 1 node_reference tenant
grep -q 'Error: E_NATIVE_ARGUMENTS' "$tmp/err"
reject 1 node "$here/emit.mjs" "$frontend" "$tmp/main.atto" regular other roundtrip_blocking "$hash"
grep -q E_NATIVE_DENIED "$tmp/err"
printf '//\377\n' > "$tmp/main.atto"
cat "$here/archive.atto" >> "$tmp/main.atto"
reject_source E_NATIVE_SOURCE_UTF8
truncate -s 262145 "$tmp/main.atto"
reject_source E_NATIVE_SOURCE_SIZE
rm "$tmp/main.atto"
ln -s "$here/archive.atto" "$tmp/main.atto"
reject_source E_NATIVE_SOURCE_OPEN
rm "$tmp/main.atto"
mkfifo "$tmp/main.atto"
reject_source E_NATIVE_SOURCE_TYPE
rm "$tmp/main.atto"
sed 's/4096, 3/-9223372036854775808, 9223372036854775807/' "$here/archive.atto" > "$tmp/main.atto"
emit regular > "$tmp/boundary.ll"
cpp_emit regular > "$tmp/cpp.ll"
cmp "$tmp/boundary.ll" "$tmp/cpp.ll"
grep -q 'i64 -9223372036854775808, i64 9223372036854775807)' "$tmp/boundary.ll"
sed 's/4096, 3/9223372036854775808, 3/' "$here/archive.atto" > "$tmp/main.atto"
reject 1 cpp_emit regular
reject 1 emit regular
grep -q E_NATIVE_SOURCE "$tmp/err"
cp "$here/archive.atto" "$tmp/main.atto"
reject 1 emit tenant
grep -q E_NATIVE_DENIED "$tmp/err"
reject 2 "$manager" "$manifest" --profile tenant
reject 2 "$manager" "$manifest" --profile tenant --allow-native archive "$hash" --host "$helper" "$tmp/store" install "$image"
test ! -e "$tmp/store/$hash"
"$manager" "$manifest" --profile regular --allow-native archive "$hash" --host "$helper" "$tmp/store" install "$image"
build_guest() {
    cpp_emit regular > "$tmp/main.ll"
    emit regular > "$tmp/reference.ll"
    cmp "$tmp/main.ll" "$tmp/reference.ll"
    "${LLC:-llc}" -filetype=obj -relocation-model=pic -o "$tmp/main.o" "$tmp/main.ll"
    "${CC:-cc}" -std=c17 -Wall -Wextra -Werror "$here/launch.c" "$tmp/main.o" -o "$tmp/main"
}
build_guest
guest() {
    "$tmp/main" "$1" archive "$2" "$3" "$manager" "$manifest" "$helper" "$tmp/store"
}
reject 1 guest tenant roundtrip_blocking "$hash"
reject 1 "$tmp/main" regular other roundtrip_blocking "$hash" "$manager" "$manifest" "$helper" "$tmp/store"
reject 1 guest regular wrong_symbol "$hash"
reject 1 guest regular roundtrip_blocking "${hash}0"
compare() {
    result=$(guest regular roundtrip_blocking "$hash")
    reference=$(node_reference)
    test "$result" = "$1" && test "$reference" = "$1" || exit 1
    echo "Node and LLVM AOT verified $1 bytes"
}
compare 4096
sed 's/4096, 3/8193, 5/' "$here/archive.atto" > "$tmp/main.atto"
build_guest
compare 8193
sed 's/4096, 3/1048577, 3/' "$here/archive.atto" > "$tmp/main.atto"
build_guest
reject 6 guest regular roundtrip_blocking "$hash"
cp "$here/archive.atto" "$tmp/main.atto"
build_guest
cp "$manifest" "$tmp/valid"
sed -i '/^\[native\]/,$d' "$manifest"
reject 2 guest regular roundtrip_blocking "$hash"
mv "$tmp/valid" "$manifest"
printf tampered > "$tmp/store/$hash"
reject 64 guest regular roundtrip_blocking "$hash"
grep -q 'digest mismatch' "$tmp/err"
echo "Tenant, symbol, digest, bounds, revocation and tamper checks passed."
