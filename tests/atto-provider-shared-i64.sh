#!/usr/bin/env bash
# Trusted test-owned C adapter around an ordinary compiled Atto provider; not direct Atto module ABI.
set -euo pipefail
export LC_ALL=C
unset LD_PRELOAD LD_LIBRARY_PATH LD_AUDIT
[[ $(uname -s) == Linux && $(uname -m) == x86_64 ]] || exit 77
[[ $# == 2 ]] || exit 64
compiler=$(realpath -e "$1")
clang=$(realpath -e "$2")
[[ -x $compiler && -x $clang ]]
fixture_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
source "$fixture_dir/fixed-header-m1-fixture.sh"
for tool in jq readelf nm sha256sum; do command -v "$tool" >/dev/null; done
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cd "$work"
mkdir lib
cat > api.h <<'C'
#include <stdint.h>
int64_t atto_add_i64(int64_t a, int64_t b);
C
# The approved C entry stays in a C adapter. The compiler must continue to
# reject a source body for the reserved foreign linker symbol.
cat > adapter.c <<'C'
#include "api.h"
extern int64_t atto_provider_sum(int64_t, int64_t);
int64_t atto_add_i64(int64_t a, int64_t b) {
    return atto_provider_sum(a, b);
}
C
cat > reserved.atto <<'ATTO'
pub fnc atto_add_i64(int a, int b): int { return a + b; }
pub fnc main(): int { return atto_add_i64(20, 22); }
ATTO
if "$compiler" --target=host reserved.atto > reserved.ll 2> reserved.stderr; then
    echo 'FAIL reserved FFI symbol gained source body' >&2; exit 1
fi
test ! -s reserved.ll
grep -Fq 'reserved ffi native linker symbol' reserved.stderr
echo 'PASS reserved foreign symbol source body rejected'
"$clang" -std=c11 -Wall -Wextra -Werror -O2 -fPIC -c adapter.c -o adapter.o
adapter_before=$(sha256sum adapter.c adapter.o)
# Linker-owned export list: do not publish compiler-generated main/runtime symbols.
cat > exports.map <<'MAP'
ATTO_MATH_I64_1 {
    global: atto_add_i64;
    local: *;
};
MAP
hash() { sha256sum "$1" | cut -d ' ' -f 1; }
expect_exit() {
    local expected=$1 got=0
    shift
    "$@" > run.stdout 2> run.stderr || got=$?
    if [[ $got != "$expected" || -s run.stdout || -s run.stderr ]]; then
        printf 'FAIL expected=%s actual=%s\n' "$expected" "$got" >&2
        cat run.stderr >&2
        exit 1
    fi
    printf 'PASS exit=%s\n' "$got"
}
build_provider() {
    local revision=$1
    # The actual arithmetic resides in independently compiler-generated Atto IR.
    cat > provider.atto <<ATTO
pub fnc atto_provider_sum(int a, int b): int {
    return a + b + $revision;
}
pub fnc main(): int {
    return atto_provider_sum(20, 22);
}
ATTO
    "$compiler" --target=host provider.atto > provider.ll
    grep -Eq '^define (dso_local )?i64 @atto_provider_sum\(i64 [^,]*, i64 [^)]*\)' provider.ll
    "$clang" -O2 -Wno-override-module -fPIC -x ir -c provider.ll -o provider.o
    "$clang" -shared -Wl,-z,defs,-z,now -Wl,--version-script=exports.map \
        -Wl,-soname,libatto_provider.so.1 provider.o adapter.o -o lib/libatto_provider.next
    nm -D --defined-only --format=posix lib/libatto_provider.next > exports.txt
    # GNU ld also publishes an absolute symbol for the version node.
    awk '$1=="ATTO_MATH_I64_1" && $2=="A" {next}
         $1=="atto_add_i64@@ATTO_MATH_I64_1" && $2=="T" {n++; next}
         {bad++} END {exit (bad || n!=1)}' exports.txt
    readelf -d lib/libatto_provider.next > provider.dynamic
    grep -Fq 'Library soname: [libatto_provider.so.1]' provider.dynamic
    mv lib/libatto_provider.next lib/libatto_provider.so.1
    printf 'provider_revision=%s source=%s ir=%s artifact=%s\n' "$revision" "$(hash provider.atto)" "$(hash provider.ll)" "$(hash lib/libatto_provider.so.1)"
}
build_consumer() {
    local name=$1 lhs=$2 rhs=$3
    import_header "$clang"
    cat generated.atto > "$name.atto"
    printf 'pub fnc main(): int using ffi { return atto_add_i64(%s, %s); }\n' "$lhs" "$rhs" >> "$name.atto"
    "$compiler" --target=host --ffi-grant=atto.math.i64.v1 "$name.atto" > "$name.ll"
    grep -Fq 'declare i64 @atto_add_i64(i64, i64)' "$name.ll"
    grep -Fq 'call i64 @atto_add_i64' "$name.ll"
    "$clang" -O2 -Wno-override-module -x ir -c "$name.ll" -o "$name.o"
    "$clang" "$name.o" lib/libatto_provider.so.1 '-Wl,-rpath,$ORIGIN/lib' -Wl,-z,now -o "$name"
    readelf -d "$name" > "$name.dynamic"
    grep -Fq 'Shared library: [libatto_provider.so.1]' "$name.dynamic"
    nm -D --undefined-only --format=posix "$name" > "$name.imports"
    grep -Eq '^atto_add_i64@ATTO_MATH_I64_1 U ' "$name.imports"
    sha256sum "$name.atto" "$name.ll" "$name.o" "$name" > "$name.sha256"
}
printf 'compiler_sha256=%s\n' "$(hash "$compiler")"
build_provider 0
provider_source_before=$(hash provider.atto)
provider_ir_before=$(hash provider.ll)
rm provider.atto provider.ll provider.o
build_consumer first 20 22
build_consumer second 7 8
expect_exit 42 ./first
expect_exit 15 ./second
header_before=$(hash api.h)
provider_before=$(hash lib/libatto_provider.so.1)
build_provider 1
test "$(hash provider.atto)" != "$provider_source_before"
test "$(hash provider.ll)" != "$provider_ir_before"
test "$(hash lib/libatto_provider.so.1)" != "$provider_before"
test "$(hash api.h)" = "$header_before"
test "$(sha256sum adapter.c adapter.o)" = "$adapter_before"
expect_exit 43 ./first
expect_exit 16 ./second
sha256sum -c first.sha256 second.sha256
if "$compiler" --target=host first.atto > denied.ll 2> denied.stderr; then
    echo 'FAIL ungranted consumer' >&2; exit 1
fi
test ! -s denied.ll
test -s denied.stderr
mv lib/libatto_provider.so.1 lib/libatto_provider.saved
got=0
./first > missing.stdout 2> missing.stderr || got=$?
test "$got" = 127
test ! -s missing.stdout
grep -Fq 'libatto_provider.so.1' missing.stderr
mv lib/libatto_provider.saved lib/libatto_provider.so.1
expect_exit 43 ./first
# Keep the SONAME and entry name. Only the advertised ABI version changes.
# This exercises glibc version negotiation, not authentication of the code.
sed 's/ATTO_MATH_I64_1/ATTO_MATH_I64_2/' exports.map > incompatible.map
"$clang" -shared -Wl,-z,defs,-z,now -Wl,--version-script=incompatible.map \
    -Wl,-soname,libatto_provider.so.1 provider.o adapter.o -o lib/incompatible.so
nm -D --defined-only --format=posix lib/incompatible.so > incompatible.exports
grep -Eq '^atto_add_i64@@ATTO_MATH_I64_2 T ' incompatible.exports
mv lib/libatto_provider.so.1 lib/good.so
mv lib/incompatible.so lib/libatto_provider.so.1
for name in first second; do
    got=0
    "./$name" > wrong.stdout 2> wrong.stderr || got=$?
    test "$got" = 1
    test ! -s wrong.stdout
    grep -F 'libatto_provider.so.1' wrong.stderr | grep -F 'ATTO_MATH_I64_1' | grep -F 'not found'
done
mv lib/good.so lib/libatto_provider.so.1
expect_exit 43 ./first
expect_exit 16 ./second
sha256sum -c first.sha256 second.sha256
echo 'PASS version mismatch rejected by both consumers and rollback verified'
echo 'RESTRICTED_ATTO_PROVIDER_ADAPTER_SHARED_PASS; explicit trusted C adapter; no direct Atto module ABI, production admission, actor or sanitizer proof'
