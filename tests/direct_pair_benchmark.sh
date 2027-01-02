#!/bin/sh
# Linux x86-64, llc 17+, GNU objcopy and a C11 compiler. No timing gate.
set -eu
compiler=${1:?pass the built oreslang-llvmc}
llc=${2:-llc}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cat > "$tmp/peer.c" <<'C'
#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
typedef uint64_t U;
typedef struct { U word[WORDS]; } Value;
extern U atto_pair_measure(Value);

static uint64_t now_ns(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) abort();
    return (uint64_t)t.tv_sec*1000000000u + (uint64_t)t.tv_nsec;
}
int main(void) {
    const U count=2000000;
    Value v={{0}};
    v.word[WORDS-1]=17;
    for (int round=-1; round<7; ++round) {
        U sum=0;
        const U start=now_ns();
        for (U i=0; i<count; ++i) {
            v.word[0]=i;
            sum+=atto_pair_measure(v);
        }
        const U end=now_ns();
        if (sum!=count*(count-1)/2+17*count || end<=start) return 1;
        if (round>=0) printf("%.4f\n", (double)(end-start)/count);
    }
}
C
for words in 2 8; do
    fields='u64 first;'
    i=2
    while [ "$i" -lt "$words" ]; do
        fields="$fields u64 f$i;"
        i=$((i+1))
    done
    for mode in implicit explicit direct; do
        case "$mode" in
            implicit) marker='' ;;
            explicit) marker='borrow! ' ;;
            direct) marker='byval ' ;;
        esac
        # An unused anchor keeps all three cases in the same compiler path.
        cat > "$tmp/input.atto" <<ATTO
define struct Payload as $fields u64 last; end
fnc anchor(byval Payload p): u64 { return p.first; }
fnc measure(${marker}Payload p): u64 { return p.first + p.last; }
ATTO
        "$compiler" --target=x86_64-unknown-linux-gnu "$tmp/input.atto" > "$tmp/$mode.ll"
        "$llc" -O2 -filetype=obj -relocation-model=pic "$tmp/$mode.ll" -o "$tmp/$mode.o"
        objcopy -O binary --only-section=.text "$tmp/$mode.o" "$tmp/$mode.text"
        test -s "$tmp/$mode.text"
        if [ "$mode" != implicit ]; then
            cmp "$tmp/implicit.ll" "$tmp/$mode.ll"
            cmp "$tmp/implicit.text" "$tmp/$mode.text"
        fi
        "${CC:-cc}" -std=c11 -O2 -fno-lto -DWORDS="$words" "$tmp/peer.c" "$tmp/$mode.o" -o "$tmp/$mode"
        "$tmp/$mode" > "$tmp/times"
        test "$(wc -l < "$tmp/times")" -eq 7
        median=$(LC_ALL=C sort -n "$tmp/times" | sed -n '4p')
        echo "words=$words mode=$mode median_ns_per_iteration=$median"
    done
    echo "PASS words=$words identical LLVM IR and machine text across all three modes"
done
