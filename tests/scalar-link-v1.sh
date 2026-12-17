#!/usr/bin/env bash
# Linux x86-64, normal compiler build. Arguments are absolute paths.
set -euo pipefail
export LC_ALL=C
unset LD_PRELOAD LD_LIBRARY_PATH LD_AUDIT
[[ $(uname -sm) == 'Linux x86_64' ]] || exit 77
cc=$(realpath -e "$1")
clang=$(realpath -e "$2")
audit=$(realpath -e "$3")
helper=$(realpath -e "$(dirname "$0")/../scripts/link-scalar-provider-v1.sh")
builder=$(realpath -e "$(dirname "$0")/../scripts/build-scalar-consumer-v1.sh")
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
    if [[ $rev == one ]]; then
        ar rcsD libprices.a prices.o
    else
        mv prices.ll "$rev.ll"
    fi
    rm -f prices.atto prices.ll prices.o
}
expect() {
    local rc=0
    "./${2:-app}" >out 2>err || rc=$?
    test "$rc" = "$1"
    test ! -s out
    test ! -s err
    echo "PASS ${2:-app}=$rc"
}
provider one quote 40
mv one.so libprices.so.1
test ! -e prices.atto
echo 'import namespace prices from "prices"; pub fnc main(): int { return prices.quote() + 2; }' > app.atto
args=(shop shop/prices@one prices "$(hash app.atto)" app.atto)
compile consumer "${args[@]}" "$(hash one.oresi)" one.oresi > app.ll
"$audit" app.ll
# A fixture installation pin. Real callers pin the entire toolchain closure.
install=$(hash "$cc")
cache_build() {
    bash "$builder" "$cc" "$clang" "$audit" cache "$install" "$@"
}
cached() {
    local state=$1
    shift
    cache_build "$@" > candidate.o 2>cache.log || { cat cache.log >&2; exit 1; }
    grep -Fx "scalar cache $state" cache.log
    test -s candidate.o
}
mkdir -m700 cache
pin=$(hash one.oresi)
cached miss "${args[@]}" "$pin" one.oresi
mv candidate.o app.o
cached hit "${args[@]}" "$pin" one.oresi
cmp app.o candidate.o
printf corrupt > cache/consumer.o
cached miss "${args[@]}" "$pin" one.oresi
cmp app.o candidate.o
printf interrupted > cache/receipt
cached miss "${args[@]}" "$pin" one.oresi
sha256sum cache/receipt cache/consumer.o > saved
echo 'invalid source' > changed.atto
for digest in "$(hash app.atto)" "$(hash changed.atto)"; do
    if cache_build shop shop/prices@one prices "$digest" changed.atto "$pin" one.oresi > rejected.o 2>err; then exit 1; fi
    test ! -s rejected.o
    test -s err
    sha256sum -c saved
done
sed 's/+ 2/+ 3/' app.atto > changed.atto
cached miss shop shop/prices@one prices "$(hash changed.atto)" changed.atto "$pin" one.oresi
"$clang" candidate.o libprices.a -o changed
expect 43 changed
cached miss "${args[@]}" "$pin" one.oresi
install=$(hash "$audit")
cached miss "${args[@]}" "$pin" one.oresi
install=$(hash "$cc")
# One writer builds, all others must reuse the same complete object.
pids=()
for i in {1..6}; do
    cache_build "${args[@]}" "$pin" one.oresi > "$i.o" 2>"$i.log" &
    pids+=("$!")
done
for pid in "${pids[@]}"; do wait "$pid"; done
for i in {1..6}; do cmp app.o "$i.o"; done
test "$(grep -hx 'scalar cache miss' [1-6].log | wc -l)" = 1
test "$(grep -hx 'scalar cache hit' [1-6].log | wc -l)" = 5
echo 'PASS concurrent cache 1 miss 5 hits'
"$clang" app.o ./libprices.so.1 -Wl,-z,now '-Wl,-rpath,$ORIGIN' -o app
readelf -d app > dynamic
grep -Fq 'Shared library: [libprices.so.1]' dynamic
link_static() {
    "$clang" app.o ./libprices.a -o static.next
    readelf -d static.next > static.dynamic
    if grep -Fq 'libprices.so' static.dynamic; then exit 1; fi
    mv static.next static
}
link_static
expect 42 static
sha256sum static > before
sha256sum app app.ll app.o one.oresi > stable
expect 42
provider two quote 41
cmp one.oresi two.oresi
cached hit "${args[@]}" "$pin" two.oresi
cmp app.o candidate.o
# Seed a stale member to catch accidental in-place archive updates.
cp app.o stale.o
ar rcsD libprices.a stale.o
bash "$helper" "$clang" static two.ll app.o libprices.a
test "$(ar t libprices.a)" = provider.o
bash "$helper" "$clang" shared two.ll app.o libprices.so.1
expect 43
expect 42 static
sha256sum -c before
link_static
expect 43 static
sha256sum libprices.a libprices.so.1 static > published
provider three renamed 41
sha256sum cache/receipt cache/consumer.o > saved
for digest in "$pin" "$(hash three.oresi)"; do
    if cache_build "${args[@]}" "$digest" three.oresi > rejected.o 2>err; then exit 1; fi
    test ! -s rejected.o
    test -s err
    sha256sum -c saved
done
cached hit "${args[@]}" "$pin" one.oresi
deny consumer "${args[@]}" "$(hash one.oresi)" three.oresi
deny consumer "${args[@]}" "$(hash three.oresi)" three.oresi
sed 's/():int/():i32/' one.oresi > bad.oresi
deny consumer "${args[@]}" "$(hash bad.oresi)" bad.oresi
deny consumer shop shop/prices@one prices "$(hash one.oresi)" app.atto "$(hash one.oresi)" one.oresi
for decl in 'quote(int x): int { return x; }' 'quote(): int using ffi { return 41; }'; do
    echo "define module prices as pub fnc $decl end" > invalid.atto
    deny header shop shop/prices@one prices "$(hash invalid.atto)" invalid.atto
done
printf 'invalid IR\n' > broken.ll
for pair in static:libprices.a shared:libprices.so.1; do
    if bash "$helper" "$clang" "${pair%:*}" three.ll app.o "${pair#*:}" 2>err; then exit 1; fi
    grep -Fq 'provider does not match consumer slot' err
    if bash "$helper" "$clang" "${pair%:*}" broken.ll app.o "${pair#*:}" 2>err; then exit 1; fi
    test -s err
    sha256sum -c published
done
test -z "$(find . -name '.scalar-link.*' -print)"
mv libprices.so.1 good.so
expect 43 static
mv three.so libprices.so.1
rc=0
./app >out 2>err || rc=$?
test "$rc" = 127
grep -Fq 'undefined symbol: __atto_slot_v1_' err
mv good.so libprices.so.1
expect 43
sha256sum -c stable
echo 'PASS separate compilation, replacement, negative controls and rollback'
