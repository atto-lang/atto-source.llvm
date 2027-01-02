#!/bin/sh
# Compile both host profiles and compare the CLI result byte for byte.
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
compile() {
    "${CXX:-c++}" -std=c++17 -Wall -Wextra -Werror -I"$here/../src/main/cpp" "$here/buffer-check.cpp" "$@"
}
compile -o "$tmp/check"
compile -DATTO_TENANT_ONLY -o "$tmp/tenant"
source="$tmp/main.atto"
hash=$(printf '%064d' 0)
cat > "$source" <<'ATTO'
import codec from "native:reverse";
pub fnc main(Bytes data): Bytes { return codec.reverse_blocking(data); }
ATTO
check() {
    "$1" --native-dep-v1 "$2" reverse reverse_blocking "$hash" "$3" "$4" > "$tmp/out"
}
reject() {
    if check "$@"; then exit 1; fi
    test ! -s "$tmp/out"
}
check "$tmp/check" regular "$source" 'bytes->bytes'
printf 'bytes->bytes reverse reverse_blocking %s\n' "$hash" | cmp - "$tmp/out"
reject "$tmp/tenant" regular "$source" 'bytes->bytes'
reject "$tmp/check" tenant "$source" 'bytes->bytes'
reject "$tmp/check" regular "$source" 'bytes->i64'
ln -s "$source" "$tmp/link.atto"
mkfifo "$tmp/input.atto"
for file in "$tmp/link.atto" "$tmp/input.atto" main.atto; do
    reject "$tmp/check" regular "$file" 'bytes->bytes'
done
printf '\000' >> "$source"
reject "$tmp/check" regular "$source" 'bytes->bytes'
truncate -s 262145 "$source"
reject "$tmp/check" regular "$source" 'bytes->bytes'
