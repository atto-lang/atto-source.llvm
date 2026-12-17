# Shared test-only helpers. Source only inside a trusted fixture harness.
# Trusted synthetic header only; no package discovery or user-provided flags.
# The AST selects the one approved declaration; the C compiler independently
# checks its exact target function-pointer type. No source-text regex parsing.
import_header() {
    local clang=$1
    rm -f generated.atto || return 1
    "$clang" --target=x86_64-linux-gnu -std=c11 -pedantic-errors -Werror -x c -fsyntax-only -Xclang -ast-dump=json api.h > ast.json 2> diagnostic || return 1
    jq -e '[.inner[] | select(.kind == "FunctionDecl" and .name == "atto_add_i64")] | length == 1 and (.[0] | .mangledName == "atto_add_i64" and .type.qualType == "int64_t (int64_t, int64_t)" and (.storageClass // "extern") == "extern" and (.inline // false) == false and (.variadic // false) == false and (.loc | has("expansionLoc") | not) and (.loc | has("spellingLoc") | not) and (.inner | length == 2 and all(.[]; .kind == "ParmVarDecl" and .type.qualType == "int64_t")))' ast.json > /dev/null || return 1
    cat > witness.c <<'C'
#include <stdint.h>
#include "api.h"
_Static_assert(sizeof(int64_t) == 8, "width");
_Static_assert(_Generic(&atto_add_i64, int64_t (*)(int64_t, int64_t): 1, default: 0), "signature");
C
    "$clang" --target=x86_64-linux-gnu -std=c11 -pedantic-errors -Werror -fsyntax-only witness.c 2> diagnostic || return 1
    printf '%s\n' 'extern fnc atto_add_i64(int a, int b): int using ffi;' > generated.atto || return 1
}
prepare_m1_guest() {
    rm -f guest.atto || return 1
    import_header "$1" || return 1
    cat generated.atto > guest.atto || return 1
    cat >> guest.atto <<'ATTO'
pub fnc main(): int using ffi {
    return atto_add_i64(20, 22);
}
ATTO
}
