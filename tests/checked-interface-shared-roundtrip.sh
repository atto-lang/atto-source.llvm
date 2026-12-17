#!/usr/bin/env bash
# SELFTEST_ONLY: source-free fixed interface fixture, not a production loader.
set -euo pipefail
export LC_ALL=C
unset LD_PRELOAD LD_LIBRARY_PATH LD_AUDIT
[[ $(uname -s) == Linux && $(uname -m) == x86_64 ]] || exit 77
[[ $# == 2 ]] || { echo 'usage: script COMPILER CLANG' >&2; exit 64; }
compiler=$(realpath -e "$1")
clang=$(realpath -e "$2")
[[ -x $compiler && -x $clang ]]
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cd "$work"
mkdir lib
hash() { sha256sum "$1" | cut -d ' ' -f 1; }
expect_exit() {
    local want=$1 got=0
    shift
    "$@" > guest.stdout 2> guest.stderr || got=$?
    [[ $got == "$want" && ! -s guest.stdout && ! -s guest.stderr ]]
}
for row in 'cart1 cart 40' 'cart2 cart 41' 'tax1 tax 2'; do
    read -r mode module value <<< "$row"
    printf 'define module %s as pub fnc value(): int { return %s; } end\n' "$module" "$value" > "$mode.atto"
    "$compiler" --selftest-interface-export "$mode" "$mode.atto" > "$mode.oresi"
    "$compiler" --selftest-interface-provider "$mode" "$mode.atto" > "$mode.ll"
    "$clang" -O2 -fPIC -x ir -c "$mode.ll" -o "$mode.o"
    # Test fixture only: compile the checked provider into a shared library.
    "$clang" -shared -Wl,-z,defs "-Wl,-soname,lib$module.so.1" "$mode.o" -o "$mode.so"
    rm -- "$mode.atto"
done
[[ -z $(find . -name '*.atto' -print -quit) ]]
[[ $(hash cart1.oresi) == 953146f806df330f53c6c2eea071f69065ffe667c2bdb85198d86803396a061e ]]
[[ $(hash tax1.oresi) == de69d621238e49e0fd4b4b76b68afda2c9172afc7136577ff3758bcef9f08c7c ]]
cmp cart1.oresi cart2.oresi
! cmp -s cart1.so cart2.so
"$compiler" --selftest-interface-consumer-files 1 cart1.oresi tax1.oresi > consumer.ll
"$compiler" --selftest-interface-consumer-files 2 cart2.oresi tax1.oresi > revised.ll
cmp consumer.ll revised.ll
"$clang" -O2 -x ir -c consumer.ll -o consumer.o
cp cart1.so lib/libcart.so.1
cp tax1.so lib/libtax.so.1
"$clang" consumer.o lib/libcart.so.1 lib/libtax.so.1 '-Wl,-rpath,$ORIGIN/lib' -Wl,-z,now -o consumer
readelf -d consumer > dynamic.txt
grep -Fq 'Shared library: [libcart.so.1]' dynamic.txt
grep -Fq 'Shared library: [libtax.so.1]' dynamic.txt
sha256sum consumer consumer.o consumer.ll lib/libtax.so.1 cart1.oresi tax1.oresi > stable.sha256
expect_exit 42 ./consumer
# Replacement uses the second independently generated fixture, not arbitrary bytes.
cp cart2.so lib/cart.next
mv -f lib/cart.next lib/libcart.so.1
expect_exit 43 ./consumer
sha256sum -c stable.sha256
cp cart1.so lib/cart.next
mv -f lib/cart.next lib/libcart.so.1
expect_exit 42 ./consumer
sha256sum -c stable.sha256
mv lib/libtax.so.1 lib/tax.hidden
rc=0; ./consumer > missing.stdout 2> missing.stderr || rc=$?
[[ $rc != 0 && $rc != 42 && $rc != 43 && ! -s missing.stdout ]]
grep -Fq 'libtax.so.1' missing.stderr
mv lib/tax.hidden lib/libtax.so.1
expect_exit 42 ./consumer
sha256sum -c stable.sha256
printf '%s\n' 'CHECKED_INTERFACE_SHARED_ROUNDTRIP_PASS native=42/43/42/42 provider_sources=ABSENT unchanged_consumer=1 missing_dependency=REJECTED SELFTEST_ONLY'
