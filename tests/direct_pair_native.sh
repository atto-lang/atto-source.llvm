#!/bin/sh
set -eu
compiler=$1
llc=$2
src=$(dirname "$0")/direct_pair_native.atto
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd_target=x86_64-unknown-linux-gnu
emit() { "$compiler" --experimental-byval-ir-v1 "$cd_target" "$1"; }
# Only rewrite type-position markers in generated fixtures. Labels, call
# arguments and rebind must stay unchanged. Compare complete modules.
equivalent() {
    sed -E 's/byval (Point|Pair|Sample) /\1 /g' "$1" > "$tmp/auto.atto"
    if cmp -s "$1" "$tmp/auto.atto"; then exit 1; fi
    emit "$tmp/auto.atto" > "$tmp/auto.ll"
    cmp "$2" "$tmp/auto.ll"
    # An ownership operator belongs at the call, never on a parameter.
    sed -E 's/byval (Point|Pair|Sample) /borrow! \1 /g' "$1" > "$tmp/operator.atto"
    refused "$tmp/operator.atto" E_SIGNATURE
}
# The compiler must refuse the file with the named error and print no IR.
refused() {
    status=0
    emit "$1" > "$tmp/bad.ll" 2> "$tmp/err" || status=$?
    if [ "$status" != 2 ] || [ -s "$tmp/bad.ll" ] || ! grep -Fq "$2" "$tmp/err"; then
        echo "Unexpected result for $1" >&2
        cat "$tmp/err" >&2
        exit 1
    fi
}
negative() {
    sed "$1" "$src" > "$tmp/bad.atto"
    status=0
    emit "$tmp/bad.atto" > "$tmp/bad.ll" 2> "$tmp/err" || status=$?
    if [ "$status" != 2 ] || [ -s "$tmp/bad.ll" ] || ! grep -Fq "$2" "$tmp/err"; then
        echo "Unexpected result for $1" >&2
        cat "$tmp/err" >&2
        exit 1
    fi
}
emit "$src" > "$tmp/read.ll"
equivalent "$src" "$tmp/read.ll"
grep -Fq '@atto_pair_read_x(i64 %x, i64 %y)' "$tmp/read.ll"
grep -Fq 'ptr byval(%Pair) align 8 %p' "$tmp/read.ll"
sed 's/rebind byval/byval/' "$src" > "$tmp/plain.atto"
emit "$tmp/plain.atto" > "$tmp/plain.ll"
cmp "$tmp/read.ll" "$tmp/plain.ll"
negative 's/u64 y;/u64 x;/' E_BYVAL_LAYOUT
negative 's/byval Point/byval mut Point/' E_BYVAL_MODE
negative 's/byval Point/byval mut! Point/' E_BYVAL_MODE
negative 's/byval Point/byval byval Point/' E_BYVAL_MODE
negative 's/byval Point/byval take! Point/' E_SIGNATURE
negative 's/byval Point/byval Other/' E_BYVAL_LAYOUT
negative 's/byval Point/byval borrow ! Point/' E_BYVAL_LAYOUT
negative 's/return p.y/return a.y/' E_BYVAL_ORIGIN
negative 's/return p.y/return p.z/' E_BYVAL_FIELD
negative 's/return p.x/set p.x += 1; return p.x/' E_BYVAL_ACCESS
negative 's/u64 b,/u64 a,/' E_BYVAL_PREFIX
negative 's/read_y/read_x/' E_BYVAL_SYMBOL
negative 's/return p.y/return "p".y/' E_BYVAL_TOKEN
negative 's/u64 e,/u64 e, u64 f, u64 g, u64 h, u64 i, u64 j,/' E_BYVAL_PREFIX
negative 's/byval Point/byref Point/' E_BYVAL_MODE
cat > "$tmp/peer.c" <<'C'
#include <stdint.h>
#include <stddef.h>
typedef uint64_t U;
typedef struct { U x,y; } Point;
_Static_assert(sizeof(Point)==16 && offsetof(Point,y)==8 && _Alignof(Point)==8, "layout");
extern U atto_pair_read_x(Point);
extern U atto_pair_read_y(U,U,U,U,U,Point);
int main(void) {
    Point p={0x1234567876543210ULL,0xfedcba9876543210ULL};
    for (unsigned i=0;i<256;i++) {
        if (atto_pair_read_x(p)!=p.x || atto_pair_read_y(1,2,3,4,5,p)!=p.y) return 1;
        p.x=p.x*17+3;
        p.y=p.y*31+7;
    }
    return 0;
}
C
# Exercise every supported prefix with both fields through the compiler.
# The C peer uses its own platform classification, independently of Plan.
echo 'define struct Pair as u64 lo; u64 hi; end' > "$tmp/grid.atto"
cat > "$tmp/grid.c" <<'C'
#include <stdint.h>
typedef uint64_t U;
typedef struct { U lo,hi; } Pair;
C
types='' values='' prefix=''
for n in 0 1 2 3 4 5 6 7 8 9; do
    for field in lo hi; do
        fn=pick_${field}_$n
        echo "fnc $fn(${prefix}byval Pair pair): u64 { return pair.$field; }" >> "$tmp/grid.atto"
        echo "extern U atto_pair_$fn(${types}Pair);" >> "$tmp/grid.c"
        echo "static int $fn(Pair p) { return atto_pair_$fn(${values}p) != p.$field; }" >> "$tmp/grid.c"
    done
    types="${types}U, "
    values="${values}$((n+1)), "
    prefix="${prefix}u64 pre$n, "
done
echo 'int main(void) { Pair p = {0x8123456789abcdefULL,0xfedcba9876543210ULL};' >> "$tmp/grid.c"
for n in 0 1 2 3 4 5 6 7 8 9; do
    echo "if (pick_lo_$n(p) || pick_hi_$n(p)) return $((n+1));" >> "$tmp/grid.c"
done
echo 'return 0;}' >> "$tmp/grid.c"
emit "$tmp/grid.atto" > "$tmp/grid.ll"
equivalent "$tmp/grid.atto" "$tmp/grid.ll"
[ "$(grep -c '^define i64 @atto_pair_' "$tmp/grid.ll")" = 20 ]
[ "$(grep -c 'ptr byval(%Pair)' "$tmp/grid.ll")" = 10 ]
for opt in 0 2; do
    "$llc" -O"$opt" "$tmp/grid.ll" -filetype=obj -relocation-model=pic -o "$tmp/grid.o"
    "${CC:-cc}" -std=c11 -O"$opt" -fno-lto "$tmp/grid.c" "$tmp/grid.o" -o "$tmp/grid"
    "$tmp/grid"
    "$llc" -O"$opt" "$tmp/read.ll" -filetype=obj -relocation-model=pic -o "$tmp/read.o"
    "${CC:-cc}" -std=c11 -O"$opt" -fno-lto "$tmp/peer.c" "$tmp/read.o" -o "$tmp/peer"
    "$tmp/peer"
done
echo 'PASS direct pair: 15 rejects, equivalent IR, 1064 native calls'
# A three-function chain goes registers -> stack -> registers. Also
# verify scalar argument order independently of aggregate placement.
src=$(dirname "$0")/direct_pair_forward.atto
emit "$src" > "$tmp/forward.ll"
equivalent "$src" "$tmp/forward.ll"
negative 's/read_x(borrow!/missing(borrow!/' E_BYVAL_CALLEE
negative 's/return read_x(borrow! q)/return stacked(1,2,3,4,5,q)/' E_BYVAL_CALLEE
negative 's/borrow! q/borrow ! q/' E_BYVAL_BORROW
negative 's/borrow! q/mut q/' E_BYVAL_ORIGIN
negative 's/borrow! q/take! q/' E_BYVAL_ORIGIN
sed 's/borrow! q/copy! q/;s/5, p/5, copy! p/' "$src" > "$tmp/copied.atto"
emit "$tmp/copied.atto" > "$tmp/copied.ll"
cmp "$tmp/forward.ll" "$tmp/copied.ll"
negative 's/borrow! q/copy! unknown/' E_BYVAL_ORIGIN
negative 's/borrow! q/copy ! q/' E_BYVAL_COPY
negative 's/borrow! q/copy!q/' E_BANG_KEYWORD_WHITESPACE
negative 's/borrow! q/copy!! q/' E_BYVAL_COPY
negative 's/borrow! q/share! q/' E_BYVAL_ORIGIN
negative 's/borrow! q/a/' E_BYVAL_ORIGIN
negative 's/1, 2, 3, 4, 5, p/1, 2, 3, 4, p/' E_BYVAL_SCALAR
negative 's/5, p/5, 6, p/' E_BYVAL_ORIGIN
negative 's/pick(b, a, p)/pick(p, a, p)/' E_BYVAL_SCALAR
negative 's/u64 a, u64 b, u64 c/u64 read_x, u64 b, u64 c/' E_BYVAL_CALLEE
cat > "$tmp/forward.c" <<'C'
#include <stdint.h>
typedef uint64_t U;
typedef struct { U x,y; } Point;
extern U atto_pair_round_trip(Point);
extern U atto_pair_reverse(U,U,Point);
int main(void) {
    Point p={0xfedcba9876543210ULL,0x123456789abcdef0ULL};
    return atto_pair_round_trip(p)!=p.x || atto_pair_reverse(42,13,p)!=42;
}
C
for opt in 0 2; do
    "$llc" -O"$opt" "$tmp/forward.ll" -filetype=obj -relocation-model=pic -o "$tmp/forward.o"
    "${CC:-cc}" -O"$opt" -fno-lto "$tmp/forward.c" "$tmp/forward.o" -o "$tmp/forward"
    "$tmp/forward"
done
# Independent C callers. For each incoming prefix, exercise every outgoing
# prefix for each projection. Both literal and named inputs are covered.
incoming='' types='' values=''
for i in 0 1 2 3 4 5 6 7 8 9; do
    for field in lo hi; do
        echo 'define struct Pair as u64 lo; u64 hi; end' > "$tmp/pass.atto"
        echo '#include <stdint.h>' > "$tmp/pass.c"
        echo 'typedef uint64_t U; typedef struct { U lo,hi; } Pair;' >> "$tmp/pass.c"
        outgoing='' args=''
        for j in 0 1 2 3 4 5 6 7 8 9; do
            cat >> "$tmp/pass.atto" <<ATTO
fnc get$j(${outgoing}byval Pair p): u64 { return p.$field; }
fnc pass$j(${incoming}byval Pair p): u64 { return get$j(${args}p); }
ATTO
            echo "extern U atto_pair_pass$j(${types}Pair);" >> "$tmp/pass.c"
            outgoing="${outgoing}u64 a$j, "
            args="${args}$j, "
        done
        echo 'int main(void) { Pair p={0xfff123456789abcdULL,0x123456789abcdef0ULL};' >> "$tmp/pass.c"
        for j in 0 1 2 3 4 5 6 7 8 9; do
            echo "if (atto_pair_pass$j(${values}p)!=p.$field) return $((j+1));" >> "$tmp/pass.c"
        done
        echo 'return 0;}' >> "$tmp/pass.c"
        emit "$tmp/pass.atto" > "$tmp/pass.ll"
        equivalent "$tmp/pass.atto" "$tmp/pass.ll"
        [ "$(grep -c 'call i64 @atto_pair_get' "$tmp/pass.ll")" = 10 ]
        for opt in 0 2; do
            "$llc" -O"$opt" "$tmp/pass.ll" -filetype=obj -relocation-model=pic -o "$tmp/pass.o"
            "${CC:-cc}" -O"$opt" -fno-lto "$tmp/pass.c" "$tmp/pass.o" -o "$tmp/pass"
            "$tmp/pass"
        done
    done
    incoming="${incoming}u64 n$i, "
    values="${values}$i, "
    types="${types}U, "
done
echo 'PASS Atto forwarding: 15 additional rejects, 400 cross-signature checks, 4 chain/order checks'
# Rebinding must switch the selected SSA inputs without storing through either loan.
src=$(dirname "$0")/direct_pair_rebind.atto
negative 's/rebind byval/byval/' E_BYVAL_FIXED
negative 's/set p <- next/set p <- unknown/' E_BYVAL_REPLACEMENT
negative 's/set p <- next/set p = next/' E_OWNERSHIP
negative 's/set p <- next/set p < - next/' E_OWNERSHIP
negative 's/set p <- next/set p.x <- next/' E_BYVAL_ACCESS
negative 's/byval Point next/byval Point p/' E_BYVAL_NAME
negative 's/byval Point next/byval Other next/' E_BYVAL_LAYOUT
negative 's/set p <- next/set p <- next; set p <- next/' E_BYVAL_ACCESS
negative 's/return read_x(p)/return read_x(absent)/' E_BYVAL_ORIGIN
cp "$src" "$tmp/rebind.atto"
cat > "$tmp/rebind.c" <<'C'
#include <stdint.h>
typedef uint64_t U;
typedef struct { U x,y; } Point;
extern U atto_pair_replace_x(Point,Point);
extern U atto_pair_replace_y(U,U,U,Point,Point);
int main(void) {
    Point p={4,9}, q={0xabcdef1234567890ULL,0xfedcba9876543210ULL};
    if (atto_pair_replace_x(p,q)!=q.x || atto_pair_replace_y(1,2,3,p,q)!=q.y) return 1;
C
prefix='' values='' types=''
for i in 0 1 2 3 4 5 6 7 8 9; do
    for mode in keep swap; do
        if [ "$mode" = keep ]; then stmt=''; expected=p; else stmt='set p <- q;'; expected=q; fi
        fn=${mode}_$i
        echo "fnc $fn(${prefix}rebind byval Point p, byval Point q): u64 { $stmt return read_x(p); }" >> "$tmp/rebind.atto"
        echo "extern U atto_pair_$fn(${types}Point,Point);" >> "$tmp/rebind.c"
        echo "if (atto_pair_$fn(${values}p,q)!=${expected}.x) return $((i+2));" >> "$tmp/rebind.c"
    done
    prefix="${prefix}u64 n$i, "
    values="${values}$i, "
    types="${types}U, "
done
echo 'return p.x!=4 || p.y!=9 || q.x!=0xabcdef1234567890ULL || q.y!=0xfedcba9876543210ULL; }' >> "$tmp/rebind.c"
emit "$tmp/rebind.atto" > "$tmp/rebind.ll"
equivalent "$tmp/rebind.atto" "$tmp/rebind.ll"
if grep -Eq '(^|[[:space:]])(store|alloca)([[:space:]]|$)' "$tmp/rebind.ll"; then exit 1; fi
for opt in 0 2; do
    "$llc" -O"$opt" "$tmp/rebind.ll" -filetype=obj -relocation-model=pic -o "$tmp/rebind.o"
    "${CC:-cc}" -O"$opt" -fno-lto "$tmp/rebind.c" "$tmp/rebind.o" -o "$tmp/rebind"
    "$tmp/rebind"
done
echo 'PASS local rebind: 9 additional rejects, 44 ABI checks, no stores or allocas'
# Both arms of a conditional rebind, including high bits in the guard.
src=$(dirname "$0")/direct_pair_conditional.atto
negative 's/rebind byval/byval/' E_BYVAL_FIXED
negative 's/flag eq 1/flag eq 18446744073709551616/' E_BYVAL_LITERAL
negative 's/flag eq 1 do/flag eq 1 then/' "expected 'do'"
negative 's/flag eq 1/p eq 1/' E_BYVAL_SCALAR
negative 's/flag eq 1/flag = 1/' "expected 'eq'"
negative 's/set p <- next/set next <- p/' E_BYVAL_BRANCH
negative 's/set p <- next/set p <- flag/' E_BYVAL_REPLACEMENT
negative 's/flag eq 1/0 eq 1/;s/set p <- next/set p.x <- next/' E_BYVAL_ACCESS
negative '/^    fi$/d' "expected 'fi'"
cp "$src" "$tmp/choose.atto"
cat > "$tmp/choose.c" <<'C'
#include <stdint.h>
typedef uint64_t U;
typedef struct { U x,y; } Point;
extern U atto_pair_choose_x(U,Point,Point);
int main(void) {
    Point p={4,9}, q={0xabcdef1234567890ULL,0xfedcba9876543210ULL};
    if (atto_pair_choose_x(1,p,q)!=q.x || atto_pair_choose_x(0x100000001ULL,p,q)!=p.x) return 1;
C
prefix='' types='' values=''
for i in 1 2 3 4 5 6 7 8 9; do
    for field in x y; do
        fn=select_${field}_$i
        echo "fnc $fn(${prefix}u64 flag, rebind byval Point p, byval Point q): u64 {
            if flag eq 1 do set p <- borrow! q; fi
            return p.$field;
        }" >> "$tmp/choose.atto"
        cat >> "$tmp/choose.c" <<C
    extern U atto_pair_$fn(${types}U,Point,Point);
    if (atto_pair_$fn(${values}1,p,q)!=q.$field ||
        atto_pair_$fn(${values}0x100000001ULL,p,q)!=p.$field) return $((i+1));
C
    done
    prefix="${prefix}u64 n$i, "
    types="${types}U, "
    values="${values}$((i+10)), "
done
echo 'return p.x!=4 || p.y!=9 || q.x!=0xabcdef1234567890ULL || q.y!=0xfedcba9876543210ULL; }' >> "$tmp/choose.c"
emit "$tmp/choose.atto" > "$tmp/choose.ll"
equivalent "$tmp/choose.atto" "$tmp/choose.ll"
[ "$(grep -c 'icmp eq i64' "$tmp/choose.ll")" = 19 ]
if grep -Eq '(^|[[:space:]])(store|alloca)([[:space:]]|$)' "$tmp/choose.ll"; then exit 1; fi
for opt in 0 2; do
    "$llc" -O"$opt" "$tmp/choose.ll" -filetype=obj -relocation-model=pic -o "$tmp/choose.o"
    "${CC:-cc}" -O"$opt" -fno-lto "$tmp/choose.c" "$tmp/choose.o" -o "$tmp/choose"
    "$tmp/choose"
done
echo 'PASS conditional rebind: 9 rejects, 76 native checks, no stores or allocas'
# Check contextual use, mixed edges and the default loan's access ceiling.
src=$(dirname "$0")/direct_pair_native.atto
negative 's/byval Point p/mut Point p/' E_BYVAL_MODE
negative 's/byval Point p/borrow! mut Point p/' E_SIGNATURE
negative 's/byval Point p/take! Point p/' E_SIGNATURE
negative 's/byval Point p/share! Point p/' E_SIGNATURE
negative 's/byval Point p/copy! Point p/' E_SIGNATURE
negative 's/byval Point p/Point p/;s/return p.x/set p.x += 1; return p.x/' E_BYVAL_ACCESS
negative 's/byval Point p/Point p/;s/return p.x/set p <- p; return p.x/' E_BYVAL_FIXED
src=$(dirname "$0")/direct_pair_conditional.atto
sed 's/byval Point p/Point p/g' "$src" > "$tmp/mixed.atto"
emit "$src" > "$tmp/strict.ll"
emit "$tmp/mixed.atto" > "$tmp/mixed.ll"
cmp "$tmp/strict.ll" "$tmp/mixed.ll"
cat > "$tmp/context.atto" <<'ATTO'
define struct byval as u64 x; u64 y; end
fnc read_x(byval byval): u64 { return byval.x; }
fnc via_direct(byval byval p): u64 { return read_x(p); }
fnc via_auto(byval p): u64 { return via_direct(borrow! p); }
ATTO
emit "$tmp/context.atto" > "$tmp/context.ll"
[ "$(grep -c '^define i64 @atto_pair_' "$tmp/context.ll")" = 3 ]
"$llc" -O2 "$tmp/context.ll" -filetype=obj -relocation-model=pic -o "$tmp/context.o"
echo 'PASS automatic pair passing: 25 full-module comparisons, 25 refused operators, mixed edges, contextual names, 7 rejects'
# Contextual rebind is also a valid nominal type, including before a comma.
src="$tmp/rebind_name.atto"
cat > "$src" <<'ATTO'
define struct rebind as u64 x; u64 y; end
fnc one(rebind p): u64 { return p.x; }
fnc two(rebind p, rebind q): u64 { return p.y; }
fnc swap(rebind rebind p, rebind q): u64 { set p <- q; return p.y; }
ATTO
emit "$src" > "$tmp/name.ll"
sed -E 's/rebind ([pq])([,)])/byval rebind \1\2/g' "$src" > "$tmp/marked.atto"
emit "$tmp/marked.atto" > "$tmp/marked.ll"
cmp "$tmp/name.ll" "$tmp/marked.ll"
sed -E 's/rebind ([pq])([,)])/borrow! rebind \1\2/g' "$src" > "$tmp/operator.atto"
refused "$tmp/operator.atto" E_SIGNATURE
negative 's/rebind rebind p/rebind p/' E_BYVAL_FIXED
echo 'PASS contextual rebind: 1 equivalent module, 1 refused operator and 1 fixed-binding rejection'

# Forward the selected loan across every incoming placement to both
# destinations. A register-to-stack call legitimately needs a temporary.
cat > "$tmp/relay.atto" <<'ATTO'
define struct Point as u64 x; u64 y; end
fnc reg(byval Point p): u64 { return p.y; }
fnc stack(u64 a, u64 b, u64 c, u64 d, u64 e, byval Point p): u64 { return p.y; }
ATTO
cat > "$tmp/relay.c" <<'C'
#include <stdint.h>
typedef uint64_t U;
typedef struct { U x,y; } Point;
int main(void) {
    Point p={1,0x8000000000000007ULL}, q={2,0xfedcba9876543210ULL};
C
prefix='' types='' values=''
for i in 1 2 3 4 5 6 7 8 9; do
    for dest in reg stack; do
        fn=relay_${dest}_$i
        args=''
        if [ "$dest" = stack ]; then args='1, 2, 3, 4, 5, '; fi
        cat >> "$tmp/relay.atto" <<ATTO
fnc $fn(${prefix}u64 flag, rebind byval Point p, byval Point q): u64 {
    if flag eq 1 do set p <- q; fi
    return $dest(${args}borrow! p);
}
ATTO
        cat >> "$tmp/relay.c" <<C
    extern U atto_pair_$fn(${types}U,Point,Point);
    if (atto_pair_$fn(${values}1,p,q)!=q.y ||
        atto_pair_$fn(${values}0x100000001ULL,p,q)!=p.y) return $i;
C
    done
    prefix="${prefix}u64 n$i, "
    types="${types}U, "
    values="${values}$((i+20)), "
done
echo 'return 0; }' >> "$tmp/relay.c"
emit "$tmp/relay.atto" > "$tmp/relay.ll"
equivalent "$tmp/relay.atto" "$tmp/relay.ll"
for opt in 0 2; do
    "$llc" -O"$opt" "$tmp/relay.ll" -filetype=obj -relocation-model=pic -o "$tmp/relay.o"
    "${CC:-cc}" -O"$opt" -fno-lto "$tmp/relay.c" "$tmp/relay.o" -o "$tmp/relay"
    "$tmp/relay"
done
echo 'PASS conditional forwarding: 72 native checks and 2 equivalent modules'

# The ordinary CLI must agree with the original opt-in entry point.
for fixture in native rebind conditional forward; do
    src=$(dirname "$0")/direct_pair_$fixture.atto
    emit "$src" > "$tmp/reference.ll"
    "$compiler" --check "$src" > "$tmp/check"
    test ! -s "$tmp/check"
    for flag in '' '--target=host' "--target=$cd_target"; do
        "$compiler" ${flag:+"$flag"} "$src" > "$tmp/ordinary.ll"
        cmp "$tmp/reference.ll" "$tmp/ordinary.ll"
    done
done
ordinary_reject() {
    status=0
    "$compiler" "$@" > "$tmp/rejected.ll" 2> "$tmp/rejected.err" || status=$?
    if [ "$status" -eq 0 ] || [ -s "$tmp/rejected.ll" ] || [ ! -s "$tmp/rejected.err" ]; then
        echo "Unexpected ordinary result: $* status=$status" >&2
        cat "$tmp/rejected.err" >&2
        exit 1
    fi
}
src=$(dirname "$0")/direct_pair_conditional.atto
"$compiler" "$src" > "$tmp/default-profile.ll"
"$compiler" --library-profile=std "$src" > "$tmp/hosted-profile.ll"
cmp "$tmp/default-profile.ll" "$tmp/hosted-profile.ll"
"$compiler" --check --library-profile=std "$src" > "$tmp/check-profile.ll"
test ! -s "$tmp/check-profile.ll"
ordinary_reject --library-profile=core "$src"
grep -qi freestanding "$tmp/rejected.err"
ordinary_reject --allocator-provider=bounded-arena "$src"
grep -qi freestanding "$tmp/rejected.err"
ordinary_reject --target=wasm32 --library-profile=std "$src"
ordinary_reject --target=wasm32 --library-profile=core "$src"
ordinary_reject --library-profile=std --library-profile=std "$src"
echo 'PASS hosted std default, no core or allocator bypass'
for option in --target=wasm32 --target=aarch64-unknown-linux-gnu --strict-aot --tree-shake; do
    ordinary_reject "$option" "$src"
done
for edit in 's/eq 1 do/eq 1 then/' 's/rebind byval/byval/' 's/set p <- next/set p.x <- next/' 's/rebind byval/rebind mut byval/' 's/return read_x(p)/return read_x(take! p)/' 's/return read_x(p)/return read_x(share! p)/' 's/return read_x(p)/return p/'; do
    sed "$edit" "$src" > "$tmp/illegal.atto"
    ordinary_reject "$tmp/illegal.atto"
    ordinary_reject --check "$tmp/illegal.atto"
done
# No partial output even when the last definition fails.
cp "$src" "$tmp/illegal.atto"
echo 'fnc escape(byval Point p): u64 { return p; }' >> "$tmp/illegal.atto"
ordinary_reject "$tmp/illegal.atto"
grep -q E_BYVAL_ESCAPE "$tmp/rejected.err" || { cat "$tmp/rejected.err" >&2; exit 1; }
echo 'pub fnc main(): int { let int byval = 42; return byval; }' > "$tmp/plain.atto"
"$compiler" "$tmp/plain.atto" > "$tmp/plain.ll"
grep -q '@main(' "$tmp/plain.ll"
echo 'PASS ordinary byval CLI: 12 IR comparisons, 4 silent checks, 19 rejections and contextual identifier'

# Nested integer layout, implicit and explicit loans, and checked composition.
src=$(dirname "$0")/direct_pair_sum.atto
emit "$src" > "$tmp/sum.ll"
"$compiler" "$src" > "$tmp/ordinary.ll"
cmp "$tmp/sum.ll" "$tmp/ordinary.ll"
equivalent "$src" "$tmp/sum.ll"
sed 's/): u64/) -> u64/g' "$src" > "$tmp/arrow.atto"
"$compiler" "$tmp/arrow.atto" > "$tmp/arrow.ll"
cmp "$tmp/sum.ll" "$tmp/arrow.ll"
negative 's/u64 n;/Pointer<u64> n;/' 'native Pointer<T> full-AOT lowering unsupported'
negative 's/u64 n;/Cell n;/' E_BYVAL_LAYOUT
negative 's/Cell y;/Cell y; u64 a; u64 b; u64 c; u64 d; u64 e; u64 f; u64 g;/' E_BYVAL_LAYOUT
negative 's/Cell y;/Cell x;/' E_BYVAL_LAYOUT
negative 's/Cell y;//' E_BYVAL_LAYOUT
negative 's/p.x.n/p.x/' E_BYVAL_FIELD
negative 's/p.x.n/p.x.z/' E_BYVAL_FIELD
negative 's/+ read_y(p)/+ read_y(take! p)/' E_BYVAL_ORIGIN
negative 's/+ read_y(p)/+ absent(p)/' E_BYVAL_CALLEE
negative 's/+ read_y(p)/+ p; return p.x.n/' E_BYVAL_ESCAPE
cat > "$tmp/sum.c" <<'C'
#include <stdint.h>
#include <sys/wait.h>
#include <unistd.h>
#include <signal.h>
typedef uint64_t U;
typedef struct { U n; } Cell;
typedef struct { Cell x,y; } Point;
extern U atto_pair_sum(Point);
extern U atto_pair_fields(Point);
extern U atto_pair_relay(Point);
extern U atto_pair_stack_sum(U,U,U,U,U,Point);
extern U atto_pair_choose_sum(U,U,U,Point,Point);
int main(void) {
    Point p={{UINT64_MAX-9},{9}}, q={{17},{23}};
    if (atto_pair_sum(p)!=UINT64_MAX || atto_pair_fields(q)!=40 ||
        atto_pair_relay(q)!=80 || atto_pair_stack_sum(1,2,3,4,5,q)!=40 ||
        atto_pair_choose_sum(3,4,1,p,q)!=40 ||
        atto_pair_choose_sum(3,4,4294967297ULL,p,q)!=UINT64_MAX) return 1;
    pid_t child=fork();
    if (child<0) return 2;
    if (!child) { p.y.n=10; (void)atto_pair_sum(p); _exit(3); }
    int status;
    return waitpid(child,&status,0)!=child || !WIFSIGNALED(status) || WTERMSIG(status)!=SIGILL;
}
C
ulimit -c 0
for opt in 0 2; do
    "$llc" -O"$opt" "$tmp/sum.ll" -filetype=obj -relocation-model=pic -o "$tmp/sum.o"
    "${CC:-cc}" -O"$opt" -fno-lto "$tmp/sum.c" "$tmp/sum.o" -o "$tmp/sum"
    "$tmp/sum"
done
echo 'PASS nested Pair: 12 native results, 2 checked overflow traps, 10 rejects'

# Exercise standalone declarations, with no earlier marker to steer dispatch.
for formal in 'byval mut Point p' 'byval take! Point p' 'byval rebind Point p' 'byref Point p'; do
    echo "define struct Point as u64 x; u64 y; end fnc bad($formal): u64 { return p.x; }" > "$tmp/single.atto"
    ordinary_reject "$tmp/single.atto"
    ordinary_reject --check "$tmp/single.atto"
done
src=$(dirname "$0")/direct_pair_distance.atto
"$compiler" "$src" > "$tmp/distance.ll"
equivalent "$src" "$tmp/distance.ll"
cat > "$tmp/distance.c" <<'C'
#include <stdint.h>
#include <sys/wait.h>
#include <unistd.h>
#include <signal.h>
typedef uint64_t U;
typedef struct { U x,y; } Point;
extern U atto_pair_calculate(Point);
extern U atto_pair_weighted(U,Point);
static int overflow(Point p) {
    pid_t child=fork();
    if (child<0) return 1;
    if (!child) { (void)atto_pair_calculate(p); _exit(0); }
    int status;
    return waitpid(child,&status,0)!=child || !WIFSIGNALED(status) || WTERMSIG(status)!=SIGILL;
}
int main(void) {
    Point p={3,4};
    return atto_pair_calculate(p)!=25 || atto_pair_weighted(5,p)!=26 ||
        atto_pair_calculate((Point){UINT32_MAX,0})!=UINT64_C(18446744065119617025) ||
        overflow((Point){UINT64_C(1)<<32,0}) ||
        overflow((Point){UINT32_MAX,UINT32_MAX});
}
C
for opt in 0 2; do
    "$llc" -O"$opt" "$tmp/distance.ll" -filetype=obj -relocation-model=pic -o "$tmp/distance.o"
    "${CC:-cc}" -O"$opt" -fno-lto "$tmp/distance.c" "$tmp/distance.o" -o "$tmp/distance"
    "$tmp/distance"
done
echo 'PASS distance: checked unsigned products, precedence, overflow and standalone negatives'

# Three or more INTEGER eightbytes are passed entirely on the stack.
fields='u64 f1; u64 f2;'
members='f1,f2'
for width in 3 4 5 6 7 8; do
    fields="$fields u64 f$width;"
    members="$members,f$width"
    src="$tmp/wide.atto"
    cat > "$src" <<ATTO
define struct Point as $fields end
fnc last(byval Point p): u64 { return p.f$width; }
fnc combine(Point p): u64 { return p.f1 + last(p) * p.f2; }
fnc choose(u64 flag, rebind byval Point p, byval Point next): u64 {
    if flag eq 1 do set p <- next; fi
    return combine(p);
}
fnc deep(u64 a,u64 b,u64 c,u64 d,u64 e,u64 f,u64 g,u64 h,u64 i,byval Point p): u64 {
    return last(p) + i;
}
ATTO
    "$compiler" "$src" > "$tmp/wide.ll"
    equivalent "$src" "$tmp/wide.ll"
    grep -Fq 'define i64 @atto_pair_last(ptr byval(%Pair) align 8 %p)' "$tmp/wide.ll"
    cat > "$tmp/wide.c" <<C
#include <stdint.h>
typedef uint64_t U;
typedef struct { U $members; } Point;
extern U atto_pair_last(Point);
extern U atto_pair_combine(Point);
extern U atto_pair_choose(U,Point,Point);
extern U atto_pair_deep(U,U,U,U,U,U,U,U,U,Point);
int main(void) {
    Point p={.f1=3,.f2=4,.f$width=5}, q={.f1=7,.f2=2,.f$width=13};
    if (atto_pair_combine(p)!=23 || atto_pair_choose(1,p,q)!=33 ||
        atto_pair_choose(4294967297ULL,p,q)!=23 ||
        atto_pair_deep(1,2,3,4,5,6,7,8,9,q)!=22) return 1;
    p.f$width=UINT64_MAX;
    return atto_pair_last(p)!=UINT64_MAX;
}
C
    for opt in 0 2; do
        "$llc" -O"$opt" "$tmp/wide.ll" -filetype=obj -relocation-model=pic -o "$tmp/wide.o"
        "${CC:-cc}" -O"$opt" -fno-lto "$tmp/wide.c" "$tmp/wide.o" -o "$tmp/wide"
        "$tmp/wide"
    done
done
echo 'PASS 3-8 word aggregates: 60 native results at O0/O2'

# Mixed scalar helpers, two live read loans and post-call reuse.
src=$(dirname "$0")/direct_pair_loans.atto
"$compiler" "$src" > "$tmp/loans.ll"
equivalent "$src" "$tmp/loans.ll"
negative 's/pick(1, p, p)/pick(1, p, borrow! mut p)/' E_BYVAL_ORIGIN
negative 's/pick(1, p, p)/pick(1, p, take! p)/' E_BYVAL_ORIGIN
negative 's/pick(1, p, p)/pick(1, p, share! p)/' E_BYVAL_ORIGIN
negative 's/pick(1, p, p)/pick(1, p, ghost)/' E_BYVAL_ORIGIN
negative 's/return add(p.x, p.y)/return relay(flag, p, q)/' E_BYVAL_CALLEE
negative 's/return n \* n/return square(n)/' E_BYVAL_CALLEE
negative 's/Point p, byval Point q/Point p, byval Point pick/;s/borrow! q/borrow! pick/' E_BYVAL_CALLEE
negative 's/square(p.x)/square(p)/' E_BYVAL_SCALAR
negative 's/add(p.x, p.y)/add(p.x, p.z)/' E_BYVAL_FIELD
echo 'fnc bad(byval int n): int { return n; }' > "$tmp/no-layout.atto"
ordinary_reject --check "$tmp/no-layout.atto"
grep -q E_BYVAL_LAYOUT "$tmp/rejected.err" || { cat "$tmp/rejected.err" >&2; exit 1; }
cat > "$tmp/loans.c" <<'C'
#include <stdint.h>
typedef uint64_t U;
typedef struct { U x,y; } Point;
extern U atto_pair_relay(U,Point,Point);
extern U atto_pair_alias_read(Point);
int main(void) {
    Point p={3,4}, q={17,23};
    return atto_pair_relay(1,p,q)!=49 || atto_pair_relay(0,p,q)!=16 ||
           atto_pair_alias_read(p)!=11;
}
C
for opt in 0 2; do
    "$llc" -O"$opt" "$tmp/loans.ll" -filetype=obj -relocation-model=pic -o "$tmp/loans.o"
    "${CC:-cc}" -O"$opt" -fno-lto "$tmp/loans.c" "$tmp/loans.o" -o "$tmp/loans"
    "$tmp/loans"
done

# Each caller placement (registers, split across arguments, stack) forwards
# to each callee placement. Both operands must survive independent conversion.
cat > "$tmp/routes.atto" <<'ATTO'
define struct Point as u64 x; u64 y; end
ATTO
cat > "$tmp/routes.c" <<'C'
#include <stdint.h>
typedef uint64_t U;
typedef struct { U x,y; } Point;
int main(void) {
    Point p={3,0x8000000000000011ULL}, q={4,0x7000000000000022ULL};
C
for n in 1 3 5; do
    prefix=''
    if [ "$n" -ge 3 ]; then prefix='u64 a, u64 b, '; fi
    if [ "$n" -eq 5 ]; then prefix="${prefix}u64 c, u64 d, "; fi
    echo "fnc choose$n(${prefix}u64 flag, rebind byval Point p, Point q): u64 {
        if flag eq 1 do set p <- q; fi
        return p.y;
    }" >> "$tmp/routes.atto"
done
for n in 1 3 5; do
    prefix='' types='' values=''
    if [ "$n" -ge 3 ]; then prefix='u64 a, u64 b, '; types='U,U,'; values='2,3,'; fi
    if [ "$n" -eq 5 ]; then prefix="${prefix}u64 c, u64 d, "; types='U,U,U,U,'; values='2,3,4,5,'; fi
    for dest in 1 3 5; do
        args=''
        if [ "$dest" = 3 ]; then args='8,9,'; fi
        if [ "$dest" = 5 ]; then args='6,7,8,9,'; fi
        fn=route_${n}_$dest
        echo "fnc $fn(${prefix}u64 flag, byval Point p, Point q): u64 {
            return choose$dest(${args}flag,p,q);
        }" >> "$tmp/routes.atto"
        echo "extern U atto_pair_$fn(${types}U,Point,Point);
          if (atto_pair_$fn(${values}1,p,q)!=q.y ||
              atto_pair_$fn(${values}4294967297ULL,p,q)!=p.y) return $n;" >> "$tmp/routes.c"
        echo "fnc reverse_$fn(${prefix}u64 flag, rebind byval Point p, Point q): u64 {
            if flag eq 1 do set p <- q; fi
            return choose$dest(${args}flag,borrow! q,p) + q.x + p.x;
        }" >> "$tmp/routes.atto"
        echo "extern U atto_pair_reverse_$fn(${types}U,Point,Point);
          if (atto_pair_reverse_$fn(${values}1,p,q)!=q.y+q.x+q.x ||
              atto_pair_reverse_$fn(${values}4294967297ULL,p,q)!=q.y+q.x+p.x) return $dest;" >> "$tmp/routes.c"
    done
done
echo 'return 0; }' >> "$tmp/routes.c"
"$compiler" "$tmp/routes.atto" > "$tmp/routes.ll"
equivalent "$tmp/routes.atto" "$tmp/routes.ll"
for opt in 0 2; do
    "$llc" -O"$opt" "$tmp/routes.ll" -filetype=obj -relocation-model=pic -o "$tmp/routes.o"
    "${CC:-cc}" -O"$opt" -fno-lto "$tmp/routes.c" "$tmp/routes.o" -o "$tmp/routes"
    "$tmp/routes"
done
echo 'PASS two-loan calls: 78 native checks, 10 rejects, 4 complete IR comparisons'

# The physical word has the same width in both cases. Arithmetic does not.
src="$tmp/mixed-sign.atto"
cat > "$src" <<'ATTO'
define struct Sample as
    i64 delta;
    u64 count;
end

fnc choose_delta(u64 flag, rebind byval Sample p, Sample q): i64 {
    if flag eq 1 do set p <- q; fi
    return read_delta(p);
}

fnc read_delta(byval Sample p): i64 { return p.delta; }
fnc read_count(byval Sample p): u64 { return p.count; }
fnc sum_delta(byval Sample p, Sample q): i64 { return p.delta + q.delta; }
fnc product_delta(byval Sample p, Sample q): i64 { return p.delta * q.delta; }
ATTO
"$compiler" "$src" > "$tmp/sign.ll"
equivalent "$src" "$tmp/sign.ll"
grep -Fq 'call { i64, i1 } @llvm.sadd.with.overflow.i64' "$tmp/sign.ll"
grep -Fq 'call { i64, i1 } @llvm.smul.with.overflow.i64' "$tmp/sign.ll"
negative 's/return read_delta(p)/return read_count(p)/' E_BYVAL_TYPE
negative 's/return read_delta(p)/return flag/' E_BYVAL_TYPE
negative 's/return p.count/return p.delta/' E_BYVAL_TYPE
negative 's/p.delta + q.delta/p.delta + q.count/' E_BYVAL_TYPE
cat > "$tmp/sign.c" <<'C'
#include <stdint.h>
typedef struct { int64_t delta; uint64_t count; } Sample;
extern int64_t atto_pair_choose_delta(uint64_t,Sample,Sample);
extern uint64_t atto_pair_read_count(Sample);
extern int64_t atto_pair_sum_delta(Sample,Sample);
extern int64_t atto_pair_product_delta(Sample,Sample);
int main(int argc, char **argv) {
    Sample p={-7,UINT64_MAX}, q={3,0};
    if (argc>1) {
        if (*argv[1]=='a') atto_pair_sum_delta((Sample){INT64_MAX,0},q);
        else atto_pair_product_delta((Sample){INT64_MIN,0},(Sample){-1,0});
        return 0;
    }
    return atto_pair_choose_delta(1,p,q)!=3 ||
           atto_pair_choose_delta(4294967297ULL,p,q)!=-7 ||
           atto_pair_read_count(p)!=UINT64_MAX ||
           atto_pair_sum_delta(p,q)!=-4 || atto_pair_product_delta(p,q)!=-21;
}
C
for opt in 0 2; do
    "$llc" -O"$opt" "$tmp/sign.ll" -filetype=obj -relocation-model=pic -o "$tmp/sign.o"
    "${CC:-cc}" -O"$opt" -fno-lto "$tmp/sign.c" "$tmp/sign.o" -o "$tmp/sign"
    "$tmp/sign"
    for op in add multiply; do
        status=0
        "$tmp/sign" "$op" || status=$?
        test "$status" = 132
    done
done
echo 'PASS mixed i64 and u64: checked sum and product traps, conversions rejected'

src="$tmp/width.atto"
cat > "$src" <<'ATTO'
define struct Reading as
    i32 delta;
    u32 count;
end

define struct Sample as
    Reading reading;
    u64 stamp;
end

fnc choose_count(u64 flag, rebind byval Sample p, Sample q): u32 {
    if flag eq 1 do set p <- q; fi
    return read_count(p);
}

fnc read_count(byval Sample p): u32 { return p.reading.count; }
fnc read_delta(byval Sample p): i32 { return p.reading.delta; }
fnc read_stamp(byval Sample p): u64 { return p.stamp; }
fnc add_delta(byval Sample p, Sample q): i32 { return p.reading.delta + q.reading.delta; }
fnc mul_delta(byval Sample p, Sample q): i32 { return p.reading.delta * q.reading.delta; }
fnc add_count(byval Sample p, Sample q): u32 { return p.reading.count + q.reading.count; }
fnc mul_count(byval Sample p, Sample q): u32 { return p.reading.count * q.reading.count; }
fnc stacked(u64 a, u64 b, u64 c, u64 d, u64 e, byval Sample p): u32 {
    return read_count(p);
}
ATTO
"$compiler" "$src" > "$tmp/width.ll"
equivalent "$src" "$tmp/width.ll"
grep -Fq 'define i32 @atto_pair_read_count(i64 %x, i64 %y)' "$tmp/width.ll"
grep -Fq 'define i64 @atto_pair_read_stamp(i64 %x, i64 %y)' "$tmp/width.ll"
negative 's/u32 count;/u64 count;/' E_BYVAL_LAYOUT
negative 's/u64 stamp;/u64 stamp; u32 tail;/' E_BYVAL_LAYOUT
negative 's/return p.stamp/return p.reading.count/' E_BYVAL_TYPE
negative 's/return read_count(p)/return read_stamp(p)/' E_BYVAL_TYPE
cat > "$tmp/width.c" <<'C'
#include <stdint.h>
#include <stddef.h>
typedef struct { int32_t delta; uint32_t count; } Reading;
typedef struct { Reading reading; uint64_t stamp; } Sample;
_Static_assert(sizeof(Sample)==16 && offsetof(Sample,stamp)==8,"layout");
extern uint32_t atto_pair_choose_count(uint64_t,Sample,Sample);
extern uint32_t atto_pair_stacked(uint64_t,uint64_t,uint64_t,uint64_t,uint64_t,Sample);
extern int32_t atto_pair_read_delta(Sample);
extern uint64_t atto_pair_read_stamp(Sample);
extern int32_t atto_pair_add_delta(Sample,Sample), atto_pair_mul_delta(Sample,Sample);
extern uint32_t atto_pair_add_count(Sample,Sample), atto_pair_mul_count(Sample,Sample);
int main(int argc, char **argv) {
    Sample p={{INT32_MAX,UINT32_MAX},UINT64_MAX}, q={{1,1},17};
    if (argc>1) {
        switch (*argv[1]) {
            case 'a': atto_pair_add_delta(p,q); break;
            case 'b': p.reading.delta=INT32_MIN; q.reading.delta=-1; atto_pair_mul_delta(p,q); break;
            case 'c': atto_pair_add_count(p,q); break;
            case 'd': atto_pair_mul_count(p,p); break;
        }
        return 0;
    }
    p.reading.delta=INT32_MIN;
    return atto_pair_choose_count(1,p,q)!=1 ||
           atto_pair_choose_count(4294967297ULL,p,q)!=UINT32_MAX ||
           atto_pair_stacked(1,2,3,4,5,p)!=UINT32_MAX ||
           atto_pair_read_delta(p)!=INT32_MIN || atto_pair_read_stamp(p)!=UINT64_MAX;
}
C
for opt in 0 2; do
    "$llc" -O"$opt" "$tmp/width.ll" -filetype=obj -relocation-model=pic -o "$tmp/width.o"
    "${CC:-cc}" -O"$opt" -fno-lto "$tmp/width.c" "$tmp/width.o" -o "$tmp/width"
    "$tmp/width"
    for op in a b c d; do
        status=0
        "$tmp/width" "$op" || status=$?
        test "$status" = 132
    done
done
echo 'PASS mixed 32/64-bit fields, register and stack calls, eight overflow traps'
