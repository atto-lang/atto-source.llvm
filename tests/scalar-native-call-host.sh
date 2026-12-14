#!/usr/bin/env bash
# HOST_ONLY: trusted synthetic C providers and callers; not Atto FFI admission.
set -euo pipefail
export LC_ALL=C
unset LD_PRELOAD LD_LIBRARY_PATH LD_AUDIT
[[ $(uname -s) == Linux && $(uname -m) == x86_64 ]] || exit 77
for tool in gcc clang readelf mktemp; do command -v "$tool" >/dev/null; done
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cd "$work"
cat > api.h <<'C'
#include <stdint.h>
int64_t atto_echo(int64_t);
_Bool atto_not(_Bool);
double atto_choose(_Bool, double);
void atto_set(int64_t);
int64_t atto_get(void);
C
cat > provider.c <<'C'
#include "api.h"
static int64_t state;
int64_t atto_echo(int64_t x) { return x; }
_Bool atto_not(_Bool x) { return !x; }
double atto_choose(_Bool keep, double x) { return keep ? x : 0.0; }
void atto_set(int64_t x) { state = x; }
int64_t atto_get(void) { return state; }
C
cat > consumer.c <<'C'
#include "api.h"
#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
_Static_assert(CHAR_BIT == 8 && sizeof(int64_t) == 8, "i64");
_Static_assert(sizeof(double) == 8 && FLT_RADIX == 2 && DBL_MANT_DIG == 53 && DBL_MAX_EXP == 1024, "f64");
static unsigned checks;
static void require(int ok, const char *label) {
    if (!ok) { fprintf(stderr, "FAIL %s\n", label); exit(1); }
    ++checks;
}
/* Canonical one-byte interchange adapter, separate from the C _Bool ABI. */
static int checked_not(uint8_t input, uint8_t *out) {
    if (input > 1) return 0;
    *out = (uint8_t)atto_not((_Bool)input);
    return 1;
}
int main(void) {
    require(atto_echo(INT64_MIN) == INT64_MIN, "minimum i64");
    require(atto_echo(INT64_MAX) == INT64_MAX, "maximum i64");
    require(atto_not(0) == 1, "false");
    require(atto_not(1) == 0, "true");
    for (unsigned i = 0; i < 256; ++i) {
        uint8_t out = 0xa5;
        int ok = checked_not((uint8_t)i, &out);
        require(i < 2 ? (ok && out == 1-i) : (!ok && out == 0xa5), "bool interchange");
    }
    require(atto_choose(1, 1.25) == 1.25, "mixed scalar");
    require(signbit(atto_choose(1, -0.0)), "negative zero");
    require(!signbit(atto_choose(1, 0.0)), "positive zero");
    require(isinf(atto_choose(1, INFINITY)) && atto_choose(1, INFINITY) > 0, "positive infinity");
    require(isinf(atto_choose(1, -INFINITY)) && atto_choose(1, -INFINITY) < 0, "negative infinity");
    require(isnan(atto_choose(1, NAN)), "NaN category");
    require(atto_choose(0, NAN) == 0.0, "mixed false branch");
    atto_set(INT64_MIN);
    require(atto_get() == INT64_MIN, "void call effect");
    atto_set(42);
    require(atto_get() == 42, "void call update");
    printf("HOST_ONLY scalar_checks=%u PASS\n", checks);
    return 0;
}
C
# Match the reviewed expected type before a caller can be built or run.
cat > witness.c <<'C'
#include <stdint.h>
#include "candidate.h"
_Static_assert(_Generic(&atto_choose, double (*)(_Bool, double): 1, default: 0), "interface mismatch");
C
for cc in gcc clang; do
    "$cc" --version | sed -n '1p'
    cp api.h candidate.h
    "$cc" -std=c11 -Werror -fsyntax-only witness.c
    for declaration in 'float atto_choose(_Bool, double);' 'double atto_choose(int64_t, double);' 'double atto_choose(double, _Bool);' 'double atto_choose(_Bool, double, ...);'; do
        printf '#include <stdint.h>\n%s\n' "$declaration" > candidate.h
        if "$cc" -std=c11 -Werror -fsyntax-only witness.c > rejected.out 2> rejected.err; then
            echo "FAIL incompatible declaration: $declaration" >&2; exit 1
        fi
        grep -Fq 'interface mismatch' rejected.err
    done
    echo "PASS $cc interface_witnesses=5"
done
for provider in gcc clang; do
    "$provider" -std=c11 -O2 -Wall -Wextra -Werror -fPIC -shared -Wl,-soname,libatto_scalar.so.1 provider.c -o libatto_scalar.so.1
    for consumer in gcc clang; do
        "$consumer" -std=c11 -O2 -Wall -Wextra -Werror consumer.c ./libatto_scalar.so.1 '-Wl,-rpath,$ORIGIN' -o app
        readelf -d app > dynamic.txt
        grep -Fq 'Shared library: [libatto_scalar.so.1]' dynamic.txt
        printf 'provider=%s consumer=%s ' "$provider" "$consumer"
        ./app
    done
done
clang -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer -fPIC -shared -Wl,-soname,libatto_scalar.so.1 provider.c -o libatto_scalar.so.1
clang -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer consumer.c ./libatto_scalar.so.1 '-Wl,-rpath,$ORIGIN' -o app
printf 'provider=clang consumer=clang ASan+UBSan '
./app
echo 'HOST_ONLY; actual Atto calls, NaN wire canonicalization, artifact admission and backend parity NOT_EXECUTED'
