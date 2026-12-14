#!/usr/bin/env bash
# HOST_ONLY: synthetic C provider/consumer, Linux ELF x86-64, not Atto guest evidence.
set -euo pipefail
export LC_ALL=C
unset LD_PRELOAD LD_LIBRARY_PATH LD_AUDIT
[[ $(uname -s) == Linux && $(uname -m) == x86_64 ]] || { echo 'unsupported host profile' >&2; exit 77; }
cc=${CC:-cc}
for tool in "$cc" ar readelf sha256sum mktemp; do command -v "$tool" >/dev/null; done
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
cat > consumer.c <<'C'
#include "api.h"
#include <inttypes.h>
#include <stdio.h>
int main(void) {
    printf("%" PRId64 "\n", atto_add_i64(20, 22));
    return 0;
}
C
cat > no_export.c <<'C'
int unrelated(void) { return 1; }
C
flags=(-std=c11 -O2 -Wall -Wextra -Werror)
hash() { sha256sum "$1" | cut -d ' ' -f 1; }
expect() { local label=$1 want=$2 got; shift 2; got=$("$@"); [[ $got == "$want" ]] || { printf 'FAIL %s: expected %s, got %s\n' "$label" "$want" "$got" >&2; exit 1; }; printf 'PASS %s\n' "$label"; }
check() { local label=$1; shift; "$@" || { printf 'FAIL %s\n' "$label" >&2; exit 1; }; printf 'PASS %s\n' "$label"; }
provider() {
    "$cc" "${flags[@]}" -fPIC -DOFFSET="$1" -c provider.c -o provider.o
    "$cc" -shared -Wl,-soname,libatto_math.so.1 provider.o -o lib/libatto_math.next
    mv lib/libatto_math.next lib/libatto_math.so.1
    ar rcs lib/libatto_math.a provider.o
}
"$cc" --version | sed -n '1p'
provider 0
header_before=$(hash api.h)
provider_before=$(hash lib/libatto_math.so.1)
"$cc" "${flags[@]}" -c consumer.c -o consumer.o
"$cc" consumer.o lib/libatto_math.a -o static_app
"$cc" consumer.o lib/libatto_math.so.1 '-Wl,-rpath,$ORIGIN/lib' -o shared_app
readelf -d shared_app > shared.dynamic
readelf -d static_app > static.dynamic
check shared_needed grep -Fq 'Shared library: [libatto_math.so.1]' shared.dynamic
check static_provider_not_needed bash -c '! grep -Fq "Shared library: [libatto_math.so.1]" static.dynamic'
expect shared_initial 42 ./shared_app
expect static_initial 42 ./static_app
consumer_before=$(hash consumer.o)
shared_before=$(hash shared_app)
static_before=$(hash static_app)
provider 1
check provider_changed test "$provider_before" != "$(hash lib/libatto_math.so.1)"
check header_unchanged test "$header_before" = "$(hash api.h)"
expect shared_after_provider_edit 43 ./shared_app
check shared_executable_unchanged test "$shared_before" = "$(hash shared_app)"
check consumer_object_unchanged test "$consumer_before" = "$(hash consumer.o)"
expect static_before_relink 42 ./static_app
check static_executable_unchanged test "$static_before" = "$(hash static_app)"
"$cc" consumer.o lib/libatto_math.a -o static_app
expect static_after_relink 43 ./static_app
check static_executable_changed test "$static_before" != "$(hash static_app)"
check consumer_still_unchanged test "$consumer_before" = "$(hash consumer.o)"
mv lib/libatto_math.so.1 lib/libatto_math.saved
if ./shared_app > missing.stdout 2> missing.stderr; then echo 'FAIL missing dependency accepted' >&2; exit 1; fi
check missing_dependency_diagnostic grep -Fq 'libatto_math.so.1' missing.stderr
check missing_dependency_no_output test ! -s missing.stdout
mv lib/libatto_math.saved lib/libatto_math.so.1
expect restored_shared 43 ./shared_app
"$cc" "${flags[@]}" -fPIC -shared no_export.c -o lib/no_export.so
if "$cc" consumer.o lib/no_export.so -o bad_app > link.stdout 2> link.stderr; then echo 'FAIL missing export linked' >&2; exit 1; fi
check missing_export_diagnostic grep -Fq 'atto_add_i64' link.stderr
check missing_export_no_artifact test ! -e bad_app
printf 'HOST_ONLY PASS; Atto compiler, header importer, production admission and guest parity NOT_EXECUTED\n'
