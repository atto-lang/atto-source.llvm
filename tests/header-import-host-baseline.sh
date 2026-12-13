#!/usr/bin/env bash
# HOST_ONLY: fixed scalar header-import experiment, not a public importer.
set -euo pipefail
export LC_ALL=C
[[ $(uname -s) == Linux && $(uname -m) == x86_64 ]] || exit 77
clang=${CLANG:-clang}
for tool in "$clang" jq mktemp; do command -v "$tool" >/dev/null; done
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cd "$work"
# Trusted synthetic header only; no package discovery or user-provided flags.
# The AST selects the one approved declaration; the C compiler independently
# checks its exact target function-pointer type. No source-text regex parsing.
import_header() {
    rm -f generated.atto
    "$clang" --target=x86_64-linux-gnu -std=c11 -pedantic-errors -Werror -x c -fsyntax-only -Xclang -ast-dump=json api.h > ast.json 2> diagnostic || return 1
    jq -e '[.inner[] | select(.kind == "FunctionDecl" and .name == "atto_add_i64")] | length == 1 and (.[0] | .mangledName == "atto_add_i64" and .type.qualType == "int64_t (int64_t, int64_t)" and (.storageClass // "extern") == "extern" and (.inline // false) == false and (.variadic // false) == false and (.loc | has("expansionLoc") | not) and (.loc | has("spellingLoc") | not) and (.inner | length == 2 and all(.[]; .kind == "ParmVarDecl" and .type.qualType == "int64_t")))' ast.json > /dev/null || return 1
    cat > witness.c <<'C'
#include <stdint.h>
#include "api.h"
_Static_assert(sizeof(int64_t) == 8, "width");
_Static_assert(_Generic(&atto_add_i64, int64_t (*)(int64_t, int64_t): 1, default: 0), "signature");
C
    "$clang" --target=x86_64-linux-gnu -std=c11 -pedantic-errors -Werror -fsyntax-only witness.c 2> diagnostic || return 1
    printf '%s\n' 'extern fnc atto_add_i64(int a, int b): int using ffi;' > generated.atto
}
count=0
case_header() {
    local label=$1 expected=$2 declaration=$3
    printf '#include <stdint.h>\n%s\n' "$declaration" > api.h
    if import_header; then
        [[ $expected == accept ]] || { echo "FAIL $label accepted" >&2; exit 1; }
        [[ $(cat generated.atto) == 'extern fnc atto_add_i64(int a, int b): int using ffi;' ]]
    else
        [[ $expected == reject ]] || { echo "FAIL $label rejected" >&2; cat diagnostic >&2; exit 1; }
        [[ ! -e generated.atto ]]
    fi
    count=$((count+1))
    printf 'PASS %s %s\n' "$label" "$expected"
}
"$clang" --version | sed -n '1p'
case_header named accept 'int64_t atto_add_i64(int64_t a, int64_t b);'
case_header unnamed accept 'int64_t atto_add_i64(int64_t, int64_t);'
case_header explicit_extern accept 'extern int64_t atto_add_i64(int64_t x, int64_t y);'
case_header unrelated accept (void);\nint64_t atto_add_i64(int64_t a, int64_t b);'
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
echo "HOST_ONLY header_cases=$count PASS; automatic compiler import, guest execution and production authorization NOT_EXECUTED"
void ignored(void);\nint64_t atto_add_i64(int64_t a, int64_t b);'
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
echo "HOST_ONLY header_cases=$count PASS; automatic compiler import, guest execution and production authorization NOT_EXECUTED"
