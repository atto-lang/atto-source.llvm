#!/usr/bin/env bash
# Link one statically selected typed guest with a fresh native runtime.
# Optional compiler paths are trusted, prebuilt executables.
set -euo pipefail
cd "$(dirname "$0")/.."
out=${1:?supply an empty build directory}
backend=${2:?sqlite or postgres}
mkdir -p "$out"
out=$(realpath "$out")
test -z "$(ls -A "$out")"
cc=${CC:-cc}
cxx=${CXX:-c++}
flags=(-Isrc/main/cpp -O2 -pthread)
case "$backend" in
    sqlite) libs=(-lsqlite3) ;;
    postgres) flags+=(-DATTO_THEATRE_PG -I"$(pg_config --includedir)"); libs=(-lpq) ;;
    *) exit 2 ;;
esac
vm=()
for component in NativeActorFuture NativeActorScheduler NativeOresVM; do
    "$cc" -std=gnu11 "${flags[@]}" -c "src/main/cpp/oreslang/runtime/$component.c" -o "$out/$component.o"
    vm+=("$out/$component.o")
done
actor=tests/theatre/Counter.atto
"$cxx" -std=c++20 -Isrc/main/cpp tests/theatre/emit.cpp -o "$out/emit"
# Refuse a read-only guard for a write. An emitter crash is not a rejection.
sed 's/critical-write/critical-read/g' "$actor" > "$out/invalid.atto"
rc=0
"$out/emit" < "$out/invalid.atto" > "$out/invalid.ll" 2>"$out/diagnostic" || rc=$?
test "$rc" = 2 && test ! -s "$out/invalid.ll" || exit 1
grep -q E_DURABLE_COUNTER_ACTOR_ABI "$out/diagnostic"
sed 's/count/balance/g' "$actor" > "$out/mismatch.atto"
adapter() {
    local name=$1
    shift
    "$cxx" -std=c++17 -Wall -Wextra -Werror "${flags[@]}" "$@" -c runtime/theatre_counter.cpp -o "$out/$name-host.o"
}
link_guest() {
    "$cxx" -pthread "$out/$1-host.o" "$out/$2.o" "${vm[@]}" "${libs[@]}" -o "$out/$2"
}
adapter llvm
for name in llvm mismatch; do
    input="$actor"
    if [[ $name == mismatch ]]; then input="$out/mismatch.atto"; fi
    "$out/emit" < "$input" > "$out/$name.ll"
    "${CLANG:-clang}" -c -O2 "$out/$name.ll" -o "$out/$name.o"
    link_guest llvm "$name"
done
if [[ -n ${ATTO_CRANELIFT_COMPILER:-} ]]; then
    "$ATTO_CRANELIFT_COMPILER" emit-durable-counter-object "$actor" > "$out/cranelift.o"
    nm -S --radix=d "$out/cranelift.o" | awk '$4=="atto_durable_descriptor_v1" && $2+0==53 {ok++} END{exit ok!=1}'
    adapter cranelift -DATTO_COUNTER_DATA_SYMBOL
    link_guest cranelift cranelift
fi
if [[ -n ${FORGE_SCALAR:-} ]]; then
    "$FORGE_SCALAR" --durable-counter-actor-v1 "$actor" -o "$out/forge.cpp"
    "$cxx" -std=c++20 -O2 -c "$out/forge.cpp" -o "$out/forge.o"
    adapter forge -DATTO_COUNTER_FORGE
    link_guest forge forge
fi
