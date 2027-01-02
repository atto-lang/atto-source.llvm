#!/bin/sh
# Use a unique database per test, but a fresh process for every operation.
set -eu
test "$#" -eq 3 || exit 64
for path in "$@"; do case "$path" in /*) ;; *) exit 64 ;; esac; done
frontend=$1
manager=$2
abi=$3
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
umask 077
tmp=$(mktemp -d)
tmp=$(CDPATH= cd -- "$tmp" && pwd)
trap 'rm -rf "$tmp"' EXIT
mkdir "$tmp/store" "$tmp/db"
manifest=$tmp/.atto.pkg.toml
source=$tmp/main.atto
image=$abi/build/archive_store.so
helper=$abi/build/pinned
test -f "$image"
hash=$(sha256sum "$image" | cut -d' ' -f1)
cat > "$manifest" <<END
schema_version="1"
[project]
name="archive_store_demo"
version="1"
root="."
[entrypoints]
main="main.atto"
[native]
archive_store="$hash"
END
driver=${ATTO_LLVM_DRIVER:-$tmp/driver}
if test -z "${ATTO_LLVM_DRIVER:-}"; then
    "${CXX:-c++}" -std=c++17 -Wall -Wextra -Werror -I"$here/../src/main/cpp" "$here/driver-test.cpp" -o "$driver"
fi
make_source() {
    printf 'import store from "native:archive_store";\npub fnc main(): int { return store.%s(%s, %s); }\n' "$1" "$2" "$3" > "$source"
}
compile_guest() {
    "$driver" --native-dep-v1 regular archive_store "$1" "$hash" "$source" > "$tmp/main.ll"
    node "$here/emit.mjs" "$frontend" "$source" regular archive_store "$1" "$hash" > "$tmp/reference.ll"
    cmp "$tmp/reference.ll" "$tmp/main.ll"
    "${LLC:-llc}" -filetype=obj -relocation-model=pic -o "$tmp/main.o" "$tmp/main.ll"
    "${CC:-cc}" -std=c17 -Wall -Wextra -Werror "$here/launch.c" "$tmp/main.o" -o "$tmp/main"
}
guest() (
    cd "$tmp/db"
    exec "$tmp/main" "$1" archive_store "$2" "$3" "$manager" "$manifest" "$helper" "$tmp/store" ${4+"$4"}
)
node_guest() (
    cd "$tmp/db"
    exec node --input-type=module - "$here/read-source.mjs" "$frontend" "$manager" "$helper" "$tmp/store" "$manifest" "$hash" "$1" "${2:-}" <<'JS'
import {dirname,join} from 'node:path';
import {pathToFileURL} from 'node:url';
import {readFileSync} from 'node:fs';
const [reader,frontend,manager,helper,store,manifest,digest,symbol,input] = process.argv.slice(2);
const {compileNativeNodeMain} = await import(new URL('./native-host.node.mjs',pathToFileURL(frontend)));
const {readSource} = await import(pathToFileURL(reader));
const guest = compileNativeNodeMain(readSource(join(dirname(manifest),'main.atto')),{
  mode:'project',profile:'regular',package:'archive_store',symbol,signature:input?'bytes->i64':'i64,i64->i64',
  manager,helper,store,manifest,digest,workDir:process.cwd()
});
console.log(String(await (input ? guest.main(readFileSync(input)) : guest.main())));
JS
)
reject() {
    expected=$1
    shift
    status=0
    "$@" > "$tmp/out" 2> "$tmp/err" || status=$?
    test "$status" = "$expected" && test ! -s "$tmp/out" || {
        cat "$tmp/err" >&2
        echo "expected status $expected with empty stdout, got $status" >&2
        exit 1
    }
}
make_source append_blocking 4096 3
"$manager" "$manifest" --profile regular --allow-native archive_store "$hash" --host "$helper" "$tmp/store" install "$image"
compile_guest append_blocking
reject 1 guest tenant append_blocking "$hash"
reject 1 guest regular verify_blocking "$hash"
reject 1 guest regular append_blocking "${hash}0"
cp "$manifest" "$tmp/declared"
sed -i '/^\[native\]/,$d' "$manifest"
reject 2 guest regular append_blocking "$hash"
reject 1 node_guest append_blocking
grep -q 'E_NATIVE_EXIT 2' "$tmp/err"
mv "$tmp/declared" "$manifest"
test ! -e "$tmp/db/events.db"

row1=$(guest regular append_blocking "$hash")
test "$row1" = 1
test -s "$tmp/db/events.db"
make_source verify_blocking "$row1" 4096
test "$(node_guest verify_blocking)" = 4096
make_source append_blocking 8193 5
row2=$(node_guest append_blocking)
test "$row2" = 2
make_source verify_blocking "$row2" 8193
compile_guest verify_blocking
test "$(guest regular verify_blocking "$hash")" = 8193
make_source verify_blocking "$row1" 8193
compile_guest verify_blocking
reject 6 guest regular verify_blocking "$hash"
make_source verify_blocking "$row1" 4096
test "$(node_guest verify_blocking)" = 4096
echo 'Persistent archive: LLVM wrote row 1, Node wrote row 2, fresh readers verified both. Grants and wrong length rejected.'

# Optional independent Linux x86-64 Forge emitter. Only the launch ABI is shared.
if test -n "${ATTO_FORGE_DRIVER:-}"; then
    forge_build() {
        "$ATTO_FORGE_DRIVER" --native-dep-v1 regular archive_store "$1" "$hash" "$source" > "$tmp/forge.s"
        "${CC:-cc}" -std=c17 -Wall -Wextra -Werror "$here/launch.c" "$tmp/forge.s" -o "$tmp/main"
    }
    reject 1 "$ATTO_FORGE_DRIVER" --native-dep-v1 tenant archive_store verify_blocking "$hash" "$source"
    forge_build verify_blocking
    test "$(guest regular verify_blocking "$hash")" = 4096
    make_source verify_blocking "$row2" 8193
    forge_build verify_blocking
    test "$(guest regular verify_blocking "$hash")" = 8193
    make_source append_blocking 16385 2
    forge_build append_blocking
    reject 1 guest tenant append_blocking "$hash"
    row3=$(guest regular append_blocking "$hash")
    test "$row3" = 3
    make_source verify_blocking "$row3" 16385
    compile_guest verify_blocking
    test "$(guest regular verify_blocking "$hash")" = 16385
    test "$(node_guest verify_blocking)" = 16385
    echo 'Forge verified LLVM and Node rows. LLVM and Node verified the Forge row.'
fi

# Independent random bytes, including NUL and invalid UTF-8. Reopen for each read.
bytes_source() {
    printf 'import store from "native:archive_store";\npub fnc main(Bytes payload): int { return store.%s(payload); }\n' "$1" > "$source"
}
llvm_bytes() {
    "$driver" --native-dep-v1 regular archive_store "$1" "$hash" "$source" > "$tmp/main.ll"
    "${LLC:-llc}" -filetype=obj -relocation-model=pic -o "$tmp/main.o" "$tmp/main.ll"
    "${CC:-cc}" -std=c17 -Wall -Wextra -Werror "$here/launch.c" "$tmp/main.o" -o "$tmp/main"
}
append=append_bytes_blocking
verify=verify_bytes_blocking
for writer in llvm node forge; do
    if test "$writer" = forge && test -z "${ATTO_FORGE_DRIVER:-}"; then continue; fi
    bytes_source "$append"
    { printf '\000\377\200'; head -c 131072 /dev/urandom; } > "$tmp/data"
    case "$writer" in
        llvm)
            llvm_bytes "$append"
            reject 1 guest tenant "$append" "$hash" 131075 < "$tmp/data"
            reject 64 guest regular "$append" "$hash" 131076 < "$tmp/data"
            reject 64 guest regular "$append" "$hash" 131074 < "$tmp/data"
            row=$(guest regular "$append" "$hash" 131075 < "$tmp/data") ;;
        node) row=$(node_guest "$append" "$tmp/data") ;;
        forge)
            forge_build "$append"
            row=$(guest regular "$append" "$hash" 131075 < "$tmp/data") ;;
    esac
    python3 - "$row" "$tmp" <<'PY'
from pathlib import Path
import sys
root = Path(sys.argv[2])
frame = bytearray(int(sys.argv[1]).to_bytes(8, 'little') + (root/'data').read_bytes())
(root/'good').write_bytes(frame)
frame[-1] ^= 1
(root/'bad').write_bytes(frame)
PY
    bytes_source "$verify"
    llvm_bytes "$verify"
    test "$(guest regular "$verify" "$hash" 131083 < "$tmp/good")" = 131075
    reject 6 guest regular "$verify" "$hash" 131083 < "$tmp/bad"
    test "$(node_guest "$verify" "$tmp/good")" = 131075
    if test -n "${ATTO_FORGE_DRIVER:-}"; then
        forge_build "$verify"
        test "$(guest regular "$verify" "$hash" 131083 < "$tmp/good")" = 131075
    fi
    echo "Verified all 131075 bytes from $writer after reopen. Rejected one flipped bit."
done
