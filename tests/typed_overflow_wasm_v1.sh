#!/usr/bin/env bash
set -euo pipefail
compiler=$(realpath "$1")
root=$(realpath "$2")
runtime=$(realpath "$3")
test "$(git hash-object "$root/typed_overflow_wasm_host.mjs")" = a23c0c980994fed535227f5570eb730194be2c4f
test "$(git hash-object "$root/typed_overflow_wasmtime_guest.c")" = 10b8e30cb7ad5ef37d3e0aaaaf809ccd7f52fef5
"$runtime" --version
node --version
clang-18 --version
mapfile -t archives < <(find /usr/lib/llvm-18/lib/clang -type f -name "*builtins*wasm32*.a" | sort)
test "${#archives[@]}" -eq 1
builtins="${archives[0]}"
sha256sum "$builtins"
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cd "$work"
handler='}catch(err){if err is type ArithmeticOverflowError{return 73;}else{return 99;}fi}finally{} }'
printf 'pub fnc main(a:int,b:int,d:int):int{try{return (a*b)/d;%s\n' "$handler" > direct.atto
printf '%s\n' 'fnc mul(int a,int b):int{return a*b;}' 'fnc div(int a,int b):int{return a/b;}' > named.atto
printf 'pub fnc main(a:int,b:int,d:int):int{try{return div(mul(a,b),d);%s\n' "$handler" >> named.atto
printf 'fnc handle_overflow(int a,int b,int d):int{try{return (a*b)/d;%s\n' "$handler" > helper.atto
printf '%s\n' 'pub fnc main(a:int,b:int,d:int):int{return handle_overflow(a,b,d);}' >> helper.atto
for variant in direct named helper; do
    timeout 30 "$compiler" --typed-overflow-recovery-v1 "$variant.atto" > "$variant.ll" 2> compiler.stderr
    test ! -s compiler.stderr
    test -s "$variant.ll"
    for opt in 0 2; do
        clang-18 --target=wasm32 -Wno-override-module -O"$opt" -c "$variant.ll" -o guest.o
        clang-18 --target=wasm32 -nostdlib -Wl,--no-entry -Wl,--export=oreslang_scalar_entry -Wl,--export=__heap_base -Wl,--export-memory guest.o "$builtins" -o direct.wasm
        timeout 30 node "$root/typed_overflow_wasm_host.mjs" direct.wasm > node.stdout
        grep -Fx 'WASM_RECOVERY_ORACLE_PASS calls=6591 normal=3558 mul_catch=2730 propagated=297 div_catch=6' node.stdout
        clang-18 --target=wasm32 -ffreestanding -std=c11 -Wall -Wextra -Werror -O2 -c "$root/typed_overflow_wasmtime_guest.c" -o oracle.o
        clang-18 --target=wasm32 -nostdlib -Wl,--no-entry -Wl,--export=verify guest.o oracle.o "$builtins" -o checked.wasm
        timeout 30 node --input-type=module -e 'import fs from "node:fs";import assert from "node:assert/strict";const m=new WebAssembly.Module(fs.readFileSync("checked.wasm"));assert.deepEqual(WebAssembly.Module.imports(m),[]);assert.equal(new WebAssembly.Instance(m).exports.verify(),6591);'
        timeout 30 "$runtime" run --invoke verify checked.wasm > wasmtime.stdout 2> wasmtime.stderr
        grep -Fx '6591' wasmtime.stdout
        sha256sum "$variant.atto" "$variant.ll" direct.wasm checked.wasm
        echo "LLVM_WASM_RECOVERY_EXECUTED variant=$variant O$opt node_direct=6591 node_linked=6591 wasmtime_linked=6591"
    done
done
echo 'LLVM_WASM_RECOVERY_PASS node_direct=39546 node_linked=39546 wasmtime_linked=39546 total=118638'
