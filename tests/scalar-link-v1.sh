#!/usr/bin/env bash
# Linux x86-64, normal compiler build. Arguments are absolute paths.
set -euo pipefail
export LC_ALL=C
unset LD_PRELOAD LD_LIBRARY_PATH LD_AUDIT
[[ $(uname -sm) == 'Linux x86_64' ]] || exit 77
cc=$(realpath -e "$1")
clang=$(realpath -e "$2")
audit=$(realpath -e "$3")
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cd "$work"
hash() { sha256sum "$1" | cut -d' ' -f1; }
compile() { "$cc" --experimental-scalar-link-v1 "$@"; }
deny() {
    if compile "$@" >out 2>err; then echo "unexpected acceptance: $1"; exit 1; fi
    test ! -s out && test -s err || exit 1
}
provider() {
    local rev=$1 name=$2 value=$3
    printf 'define module prices as pub fnc %s(): int { return %s; } end\n' "$name" "$value" > prices.atto
    local args=(shop "shop/prices@$rev" prices "$(hash prices.atto)" prices.atto)
    compile header "${args[@]}" > "$rev.oresi"
    compile provider "${args[@]}" > prices.ll
    "$audit" prices.ll
    "$clang" -Wno-override-module -O2 -fPIC -x ir -c prices.ll -o prices.o
    "$clang" -shared -Wl,-z,defs,-z,now,-soname,libprices.so.1 prices.o -o "$rev.so"
    nm -D --defined-only --format=posix "$rev.so" |
        awk '$1 ~ /^__atto_slot_v1_/ && $2=="T" {n++} END {exit !(NR==1 && n==1)}'
    rm prices.atto prices.ll prices.o
}
expect() {
    local rc=0
    ./app >out 2>err || rc=$?
    test "$rc" = "$1"
    test ! -s out
    test ! -s err
    echo "PASS app=$rc"
}
provider one quote 40
mv one.so libprices.so.1
test ! -e prices.atto
echo 'import namespace prices from "prices"; pub fnc main(): int { return prices.quote() + 2; }' > app.atto
args=(shop shop/prices@one prices "$(hash app.atto)" app.atto)
compile consumer "${args[@]}" "$(hash one.oresi)" one.oresi > app.ll
"$audit" app.ll
"$clang" -Wno-override-module -O2 -x ir -c app.ll -o app.o
"$clang" app.o ./libprices.so.1 -Wl,-z,now '-Wl,-rpath,$ORIGIN' -o app
readelf -d app > dynamic
grep -Fq 'Shared library: [libprices.so.1]' dynamic
sha256sum app app.ll app.o one.oresi > stable
expect 42
provider two quote 41
cmp one.oresi two.oresi
mv two.so libprices.so.1
expect 43
provider three renamed 41
deny consumer "${args[@]}" "$(hash one.oresi)" three.oresi
deny consumer "${args[@]}" "$(hash three.oresi)" three.oresi
sed 's/():int/():i32/' one.oresi > bad.oresi
deny consumer "${args[@]}" "$(hash bad.oresi)" bad.oresi
deny consumer shop shop/prices@one prices "$(hash one.oresi)" app.atto "$(hash one.oresi)" one.oresi
for decl in 'quote(int x): int { return x; }' 'quote(): int using ffi { return 41; }'; do
    echo "define module prices as pub fnc $decl end" > invalid.atto
    deny header shop shop/prices@one prices "$(hash invalid.atto)" invalid.atto
done
mv libprices.so.1 good.so
mv three.so libprices.so.1
rc=0
./app >out 2>err || rc=$?
test "$rc" = 127
grep -Fq 'undefined symbol: __atto_slot_v1_' err
mv good.so libprices.so.1
expect 43
sha256sum -c stable
echo 'PASS separate compilation, replacement, negative controls and rollback'
