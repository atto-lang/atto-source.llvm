#!/usr/bin/env bash
set -euo pipefail
compiler=$(realpath "$1")
oracle=$(realpath "$2")
test "$(git hash-object "$oracle")" = a12cfe02d65f215191256df104efce94790c1feb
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
    "$compiler" --typed-overflow-recovery-v1 "$variant.atto" > "$variant.ll" 2> compiler.stderr
    test ! -s compiler.stderr
    test -s "$variant.ll"
    "$compiler" --typed-overflow-recovery-v1 "$variant.atto" > repeat.ll
    cmp "$variant.ll" repeat.ll
    for opt in 0 2; do
        clang -Wno-override-module -O"$opt" -c "$variant.ll" -o guest.o
        test -z "$(nm -u guest.o)"
        clang -std=c11 -Wall -Wextra -Werror -O2 -fsanitize=undefined -fno-sanitize-recover=all "$oracle" guest.o -o guest
        timeout 20 ./guest > stdout 2> stderr
        test ! -s stderr
        grep -Fx 'RECOVERY_ORACLE_PASS normal=3558 mul_catch=2730 propagated=297 div_catch=6' stdout
        sha256sum "$variant.atto" "$variant.ll" guest.o
        echo "LLVM_DYNAMIC_RECOVERY_CASE $variant O$opt calls=6591"
    done
done
# Use noncommutative arithmetic and distinct inputs to detect any slot swap.
printf 'pub fnc main(a:int,b:int,c:int,d:int):int{try{return ((a*100+b)*100+c)*100+d;%s\n' "$handler" > four.atto
cat > slots.c <<'EOF'
#include <stdint.h>
extern int32_t oreslang_scalar_entry(int64_t,int64_t,int64_t,int64_t,int64_t*);
int main(void) {
    int64_t out = -1;
    if (oreslang_scalar_entry(1,2,3,4,&out) || out != 1020304) return 1;
    if (oreslang_scalar_entry(4,3,2,1,&out) || out != 4030201) return 2;
    return 0;
}
EOF
"$compiler" --typed-overflow-recovery-v1 four.atto > four.ll
for opt in 0 2; do
    clang -Wno-override-module -O"$opt" -c four.ll -o guest.o
    test -z "$(nm -u guest.o)"
    clang -std=c11 -Wall -Wextra -Werror slots.c guest.o -o guest
    timeout 20 ./guest
    echo "LLVM_FOUR_SLOT_PASS O$opt calls=2"
done
echo 'LLVM_DYNAMIC_RECOVERY_NATIVE_PASS calls=39550'
