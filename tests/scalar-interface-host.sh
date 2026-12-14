#!/usr/bin/env bash
# Synthetic trusted fixture only; no general importer or executable authority.
set -euo pipefail
export LC_ALL=C
[[ $(uname -s) == Linux && $(uname -m) == x86_64 ]] || exit 77
clang=${CLANG:-clang}
for tool in "$clang" jq sha256sum; do command -v "$tool" >/dev/null; done
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cd "$work"
import_scalar() {
    rm -f interface.json candidate.json || return 1
    "$clang" --target=x86_64-linux-gnu -std=c11 -pedantic-errors -Werror -x c -fsyntax-only -Xclang -ast-dump=json api.h > ast.json 2> diagnostic || return 1
    jq -ceS '
        def scalar: . == "int64_t" or . == "_Bool" or . == "double";
        def wire: if . == "int64_t" then "i64" elif . == "_Bool" then "bool" elif . == "double" then "f64" else "void" end;
        [.inner[] | select(.kind == "FunctionDecl" and .name == "atto_scalar_probe")] |
        select(length == 1) | .[0] |
        select(.mangledName == .name and (.storageClass // "extern") == "extern" and (.inline // false) == false and (.variadic // false) == false and (.loc | has("expansionLoc") | not) and (.loc | has("spellingLoc") | not)) |
        (.inner // []) as $nodes |
        select(($nodes | length) <= 2 and all($nodes[]; .kind == "ParmVarDecl" and (.type.qualType | scalar))) |
        ($nodes | map(.type.qualType)) as $p |
        (.type.qualType | split(" (")[0]) as $r |
        select(($r | scalar) or $r == "void") |
        select(.type.qualType == ($r + " (" + (if ($p | length) == 0 then "void" else ($p | join(", ")) end) + ")")) |
        {schema:"atto.scalar-interface.host.v1",target:"x86_64-linux-gnu",calling_convention:"c-default",symbol:.name,params:($p|map(wire)),result:($r|wire),c_params:$p,c_result:$r}
    ' ast.json > candidate.json || return 1
    local ret params
    ret=$(jq -er '.c_result' candidate.json) || return 1
    params=$(jq -er 'if (.c_params|length)==0 then "void" else .c_params|join(", ") end' candidate.json) || return 1
    cat > witness.c <<C
#include <stdint.h>
#include <limits.h>
#include <float.h>
#include "api.h"
_Static_assert(CHAR_BIT == 8 && sizeof(int64_t) == 8 && INT64_MIN < 0, "i64");
_Static_assert(sizeof(double) == 8 && FLT_RADIX == 2 && DBL_MANT_DIG == 53 && DBL_MAX_EXP == 1024, "binary64");
_Static_assert(_Generic(&atto_scalar_probe, $ret (*)($params): 1, default: 0), "signature");
C
    "$clang" --target=x86_64-linux-gnu -std=c11 -pedantic-errors -Werror -fsyntax-only witness.c 2> diagnostic || return 1
    mv candidate.json interface.json || return 1
}
positive=0
negative=0
: > digests
for ret in int64_t _Bool double void; do
    for first in none int64_t _Bool double; do
        for second in none int64_t _Bool double; do
            [[ $first != none || $second == none ]] || continue
            params=$first
            if [[ $first == none ]]; then params=void; elif [[ $second != none ]]; then params="$first, $second"; fi
            printf '#include <stdint.h>\n%s atto_scalar_probe(%s);\n' "$ret" "$params" > api.h
            import_scalar
            jq -e --arg r "$ret" --arg p "$params" '.c_result == $r and (if (.c_params|length)==0 then "void" else .c_params|join(", ") end) == $p' interface.json >/dev/null
            cp interface.json expected.json
            import_scalar
            cmp -s interface.json expected.json
            sha256sum interface.json | cut -d ' ' -f 1 >> digests
            positive=$((positive+1))
        done
    done
done
[[ $(sort -u digests | wc -l) == "$positive" ]]
reject() {
    printf '#include <stdint.h>\n%s\n' "$1" > api.h
    if import_scalar; then printf 'FAIL accepted %s\n' "$1" >&2; exit 1; fi
    [[ ! -e interface.json ]]
    negative=$((negative+1))
}
reject 'int64_t other(int64_t);'
reject 'int32_t atto_scalar_probe(int64_t);'
reject 'int64_t atto_scalar_probe(uint64_t);'
reject 'double atto_scalar_probe(float);'
reject 'long atto_scalar_probe(long);'
reject 'long double atto_scalar_probe(void);'
reject 'int64_t atto_scalar_probe(int64_t *);'
reject 'int64_t atto_scalar_probe(int64_t, ...);'
reject 'int64_t atto_scalar_probe(int64_t, int64_t, int64_t);'
reject 'int64_t atto_scalar_probe();'
reject 'static int64_t atto_scalar_probe(int64_t);'
reject 'int64_t atto_scalar_probe(int64_t a) { return a; }'
reject $'#define NAME atto_scalar_probe\nint64_t NAME(int64_t);'
reject $'int64_t atto_scalar_probe(int64_t);\nint64_t atto_scalar_probe(int64_t);'
reject '__attribute__((ms_abi)) int64_t atto_scalar_probe(int64_t);'
reject $'typedef int64_t Word;\nWord atto_scalar_probe(Word);'
reject 'int64_t atto_scalar_probe(int64_t)'
printf 'HOST_ONLY positive=%s negative=%s unique_descriptors=%s PASS\n' "$positive" "$negative" "$positive"
