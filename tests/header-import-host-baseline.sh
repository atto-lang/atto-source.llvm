#!/usr/bin/env bash
# HOST_ONLY: fixed scalar header-import experiment, not a public importer.
set -euo pipefail
export LC_ALL=C
[[ $(uname -s) == Linux && $(uname -m) == x86_64 ]] || exit 77
clang=${CLANG:-clang}
for tool in "$clang" jq mktemp; do command -v "$tool" >/dev/null; done
fixture_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
source "$fixture_dir/fixed-header-m1-fixture.sh"
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cd "$work"
count=0
case_header() {
    local label=$1 expected=$2 declaration=$3
    printf '#include <stdint.h>\n%s\n' "$declaration" > api.h
    if prepare_m1_guest "$clang"; then
        [[ $expected == accept ]] || { echo "FAIL $label accepted" >&2; exit 1; }
        [[ $(cat generated.atto) == 'extern fnc atto_add_i64(int a, int b): int using ffi;' ]]
        [[ $(head -n 1 guest.atto) == "$(cat generated.atto)" ]]
        [[ $(tail -n +2 guest.atto) == $'pub fnc main(): int using ffi {\n    return atto_add_i64(20, 22);\n}' ]]
        cp guest.atto expected.atto
        prepare_m1_guest "$clang"
        cmp -s expected.atto guest.atto
    else
        [[ $expected == reject ]] || { echo "FAIL $label rejected" >&2; cat diagnostic >&2; exit 1; }
        [[ ! -e generated.atto && ! -e guest.atto ]]
    fi
    count=$((count+1))
    printf 'PASS %s %s\n' "$label" "$expected"
}
"$clang" --version | sed -n '1p'
case_header named accept 'int64_t atto_add_i64(int64_t a, int64_t b);'
case_header unnamed accept 'int64_t atto_add_i64(int64_t, int64_t);'
case_header explicit_extern accept 'extern int64_t atto_add_i64(int64_t x, int64_t y);'
case_header unrelated accept $'void ignored(void);\nint64_t atto_add_i64(int64_t a, int64_t b);'
case_header missing reject 'int64_t other(int64_t a, int64_t b);'
case_header wrong_return reject 'int32_t atto_add_i64(int64_t a, int64_t b);'
case_header unsigned reject 'int64_t atto_add_i64(uint64_t a, int64_t b);'
case_header native_long reject 'long atto_add_i64(long a, long b);'
case_header pointer reject 'int64_t atto_add_i64(int64_t *a, int64_t b);'
case_header variadic reject 'int64_t atto_add_i64(int64_t a, int64_t b, ...);'
case_header wrong_arity reject 'int64_t atto_add_i64(int64_t a);'
case_header unspecified reject 'int64_t atto_add_i64();'
case_header static reject 'static int64_t atto_add_i64(int64_t a, int64_t b);'
case_header definition reject 'int64_t atto_add_i64(int64_t a, int64_t b) { return a+b; }'
case_header macro_name reject $'#define NAME atto_add_i64\nint64_t NAME(int64_t a, int64_t b);'
case_header duplicate reject $'int64_t atto_add_i64(int64_t a, int64_t b);\nint64_t atto_add_i64(int64_t a, int64_t b);'
case_header calling_convention reject '__attribute__((ms_abi)) int64_t atto_add_i64(int64_t a, int64_t b);'
case_header alias_deferred reject $'typedef int64_t Word;\nWord atto_add_i64(Word a, Word b);'
case_header malformed reject 'int64_t atto_add_i64(int64_t a, int64_t b)'
echo "HOST_ONLY header_and_guest_preparation_cases=$count PASS; real Atto compilation, guest execution and production authorization NOT_EXECUTED"
