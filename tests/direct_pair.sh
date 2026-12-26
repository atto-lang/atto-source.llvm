#!/bin/sh
# Linux x86-64, LLVM 17+, GCC, no LTO. Host ABI qualification only.
set -eu
[ "$(uname -sm)" = "Linux x86_64" ] || exit 77
here=$(cd "$(dirname "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
"${CXX:-g++}" -std=c++17 -Wall -Wextra -Werror "$here/direct_pair_ir.cpp" -o gen
./gen > pair.ll
cat > peer.c <<'C'
#include <stdint.h>
typedef uint64_t U;
typedef struct { U x,y; } Pair;
C
for n in 0 1 2 3 4 5 6 7 8 9; do
    types='' values='' sum='' i=0
    while [ "$i" -lt "$n" ]; do
        types="$types U a$i,"
        sum="$sum + a$i"
        i=$((i+1))
        values="$values $i,"
    done
    cat >> peer.c <<C
extern U in$n($types Pair p);
extern U out$n(U x,U y);
U peer$n($types Pair p) { return 3*p.x+p.y $sum; }
int check$n(Pair p) {
    U expected=3*p.x+p.y+$((n*(n+1)/2));
    return in$n($values p)!=expected || out$n(p.x,p.y)!=expected;
}
C
done
echo 'int main(void) { Pair p={0x12345678abcdef01ULL,0x9876543212345678ULL};' >> peer.c
for n in 0 1 2 3 4 5 6 7 8 9; do
    echo "if(check$n(p)) return $((n+1));" >> peer.c
done
echo 'return 0;}' >> peer.c
for opt in 0 2; do
    "${LLC:-llc}" -O"$opt" pair.ll -filetype=obj -relocation-model=pic -o pair.o
    "${CC:-gcc}" -Wall -Werror -O"$opt" -fno-lto peer.c pair.o -o probe
    ./probe
    echo "PASS O$opt: 10 prefixes x both directions, 20 classifier rejections"
done
