#!/usr/bin/env bash
# Restricted M1 guest qualification using test-generated C header binding.
# Not general header importing or trusted production FFI.
set -euo pipefail
export LC_ALL=C
unset LD_PRELOAD LD_LIBRARY_PATH LD_AUDIT
[[ $(uname -s) == Linux && $(uname -m) == x86_64 ]] || { echo 'unsupported host profile' >&2; exit 77; }
[[ $# == 2 ]] || { echo 'usage: bash tests/shared-link-m1-guest.sh COMPILER CLANG' >&2; exit 64; }
compiler=$(realpath -e "$1")
clang=$(realpath -e "$2")
[[ -x $compiler && -x $clang ]]
command -v jq >/dev/null
fixture_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
source "$fixture_dir/fixed-header-m1-fixture.sh"
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cd "$work"
mkdir lib
cat > api.h <<'C'
#include <stdint.h>
int64_t atto_add_i64(int64_t a, int64_t b);
C
cat > provider.c <<'C'
#include "api.h"
#ifndef OFFSET
#define OFFSET 0
#endif
int64_t atto_add_i64(int64_t a, int64_t b) { return a + b + OFFSET; }
C
prepare_m1_guest "$clang"
test -s generated.atto
test -s guest.atto
hash() { sha256sum "$1" | cut -d ' ' -f 1; }
expect_exit() {
    local label=$1 want=$2 got=0
    shift 2
    "$@" > run.stdout 2> run.stderr || got=$?
    if [[ $got != "$want" || -s run.stderr ]]; then
        printf 'FAIL %s: expected exit %s, got %s\n' "$label" "$want" "$got" >&2
        cat run.stderr >&2
        exit 1
    fi
    printf 'PASS %s exit=%s\n' "$label" "$got"
}
provider() {
    "$clang" -std=c11 -O2 -Wall -Wextra -Werror -fPIC -DOFFSET="$1" -c provider.c -o provider.o
    "$clang" -shared -Wl,-soname,libatto_math.so.1 provider.o -o lib/libatto_math.next
    mv lib/libatto_math.next lib/libatto_math.so.1
    ar rcs lib/libatto_math.a provider.o
}
printf 'compiler_sha256=%s\n' "$(hash "$compiler")"
"$clang" --version
source_hash=$(hash guest.atto)
binding_hash=$(hash generated.atto)
header_hash=$(hash api.h)
printf 'header_sha256=%s binding_sha256=%s\n' "$header_hash" "$binding_hash"
"$compiler" --target=host --ffi-grant=atto.math.i64.v1 guest.atto > guest.ll
test "$(hash guest.atto)" = "$source_hash"
grep -Fq 'declare i64 @atto_add_i64(i64, i64)' guest.ll
grep -Fq 'call i64 @atto_add_i64' guest.ll
# Negative control must reject without leaking partial IR.
if "$compiler" --target=host guest.atto > denied.ll 2> denied.stderr; then
    echo 'FAIL ungranted foreign call accepted' >&2; exit 1
fi
test ! -s denied.ll
test -s denied.stderr
provider 0
"$clang" -O2 -Wno-override-module -x ir -c guest.ll -o guest.o
"$clang" guest.o lib/libatto_math.a -o static_guest
"$clang" guest.o lib/libatto_math.so.1 '-Wl,-rpath,$ORIGIN/lib' -o shared_guest
readelf -d shared_guest > shared.dynamic
grep -Fq 'Shared library: [libatto_math.so.1]' shared.dynamic
readelf -d static_guest > static.dynamic
if grep -Fq 'Shared library: [libatto_math.so.1]' static.dynamic; then
    echo 'FAIL static guest has shared provider dependency' >&2; exit 1
fi
expect_exit static_initial 42 ./static_guest
expect_exit shared_initial 42 ./shared_guest
before_shared=$(hash shared_guest)
before_static=$(hash static_guest)
before_obj=$(hash guest.o)
before_ir=$(hash guest.ll)
before_lib=$(hash lib/libatto_math.so.1)
before_header=$(hash api.h)
provider 1
test "$(hash lib/libatto_math.so.1)" != "$before_lib"
test "$(hash api.h)" = "$before_header"
expect_exit shared_after_provider_edit 43 ./shared_guest
test "$(hash shared_guest)" = "$before_shared"
expect_exit static_before_relink 42 ./static_guest
test "$(hash static_guest)" = "$before_static"
"$clang" guest.o lib/libatto_math.a -o static_guest
expect_exit static_after_relink 43 ./static_guest
test "$(hash static_guest)" != "$before_static"
test "$(hash guest.o)" = "$before_obj"
test "$(hash guest.ll)" = "$before_ir"
test "$(hash guest.atto)" = "$source_hash"
test "$(hash generated.atto)" = "$binding_hash"
test "$(hash api.h)" = "$header_hash"
mv lib/libatto_math.so.1 lib/libatto_math.saved
if ./shared_guest > missing.stdout 2> missing.stderr; then
    echo 'FAIL missing provider accepted' >&2; exit 1
fi
grep -Fq 'libatto_math.so.1' missing.stderr
test ! -s missing.stdout
mv lib/libatto_math.saved lib/libatto_math.so.1
expect_exit restored_shared 43 ./shared_guest
if "$clang" guest.o -o missing_symbol > link.stdout 2> link.stderr; then
    echo 'FAIL missing symbol accepted' >&2; exit 1
fi
grep -Fq 'atto_add_i64' link.stderr
test ! -e missing_symbol
printf 'guest_source=%s guest_ir=%s guest_object=%s shared_executable=%s updated_provider=%s\n' "$source_hash" "$before_ir" "$before_obj" "$before_shared" "$(hash lib/libatto_math.so.1)"
echo 'RESTRICTED_M1_GUEST_PASS; test-generated fixed header binding; general compiler header importer, authenticated artifact admission, sanitizer qualification and backend parity NOT_EXECUTED'
