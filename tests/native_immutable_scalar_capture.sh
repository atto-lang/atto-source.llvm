#!/usr/bin/env bash
# Production compiler, native IR and native guest. No host semantic fallback.
set -euo pipefail
compiler=$1
clang=$2
validator="$(dirname -- "$0")/immutable_capture_llvm_verifier.mjs"
command -v node >/dev/null
node "$validator"
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
ulimit -c 0 || true
ok=0
reject=0
positive() {
    local id=$1 body=$2 expected=$3 symbol=$4 signature=$5 status level
    printf 'pub fnc main(): int { %s }\n' "$body" > "$work/$id.atto"
    "$compiler" "$work/$id.atto" > "$work/$id.ll" 2> "$work/$id.err"
    test -s "$work/$id.ll"
    test ! -s "$work/$id.err"
    # Exact private by-value parameter layout. A pointer or hidden
    # environment slot must not be accepted by this profile.
    PYTHONOPTIMIZE=0 python3 - "$work/$id.ll" "$symbol" "$signature" <<'PY'
import re, sys
ir = open(sys.argv[1], encoding='utf-8').read()
symbol = re.escape(sys.argv[2])
signature = re.escape(sys.argv[3])
pattern = r'^define (?:internal|private) i64 @(?:"'+symbol+r'"|'+symbol+r')\('+signature+r'\)(?: !atto\.source\.routine_id\.v1 ![0-9]+)? \{$'
assert len(re.findall(pattern,ir,re.M)) == 1, 'private scalar helper signature mismatch'
assert not re.search(r'@(?:malloc|calloc|realloc|aligned_alloc|posix_memalign|GC_malloc|llvm\.gcroot)\b',ir), 'allocator/GC symbol in scalar profile'
PY
    node "$validator" "$work/$id.ll" "$id" "$symbol"
    for level in 0 2; do
        "$clang" "-O$level" -x ir "$work/$id.ll" -o "$work/$id-$level"
        status=0
        "$work/$id-$level" > "$work/stdout" 2> "$work/stderr" || status=$?
        test "$status" -eq "$expected"
        test ! -s "$work/stdout"
        test ! -s "$work/stderr"
        ok=$((ok+1))
    done
}
negative() {
    local id=$1 body=$2
    printf 'pub fnc main(): int { %s }\n' "$body" > "$work/$id.atto"
    if "$compiler" "$work/$id.atto" > "$work/$id.ll" 2> "$work/$id.err"; then
        echo "unexpected compiler success: $id" >&2; exit 1
    fi
    test ! -s "$work/$id.ll"
    test -s "$work/$id.err"
    reject=$((reject+1))
}
positive offset 'const int offset = 10; return (|int x| -> x+offset)(32);' 42 '$atto_scalar_capture$0' 'i64 %offset, i64 %x'
positive order 'const int a = 20; const int b = 3; return (|int x| -> b-a+x)(34);' 17 '$atto_scalar_capture$0' 'i64 %b, i64 %a, i64 %x'
positive repeated 'const int offset = 10; return (|int x| -> offset+x+offset)(22);' 42 '$atto_scalar_capture$0' 'i64 %offset, i64 %x'
positive chained 'const int a = 10; const int b = a+2; return (|int x| -> b+x)(30);' 42 '$atto_scalar_capture$0' 'i64 %b, i64 %x'
positive computed 'const int offset = 10; return (|int x| -> x+offset)(4*8);' 42 '$atto_scalar_capture$0' 'i64 %offset, i64 %x'
positive unused 'const int ignored = 99; const int offset = 10; return (|int x| -> x+offset)(32);' 42 '$atto_scalar_capture$0' 'i64 %offset, i64 %x'
positive shadow 'const int x = 99; return (|int x| -> x+1)(41);' 42 '$atto_closed_typed$0' 'i64 %x'
positive boundary 'const int offset = 9223372036854775807; return (|int x| -> offset-x)(9223372036854775796);' 11 '$atto_scalar_capture$0' 'i64 %offset, i64 %x'
negative mutable 'let int offset = 10; return (|int x| -> x+offset)(32);'
negative mutable_referent 'val int offset = 10; return (|int x| -> x+offset)(32);'
negative bool_capture 'const bool offset = true; return (|int x| -> x+offset)(32);'
negative forward 'const int a = b; const int b = 10; return (|int x| -> x+a)(32);'
negative escape 'const int offset = 10; return (|int x| -> x+offset);'
negative nonterminal 'const int offset = 10; return (|int x| -> x+offset)(31)+1;'
negative unknown 'const int offset = 10; return (|int x| -> x+other)(32);'
negative total_slots 'const int c = 1; return (|int a,int b,int d,int e,int f,int g,int h,int i| -> c+i)(1,2,3,4,5,6,7,8);'
test "$ok" -eq 16
test "$reject" -eq 8
echo "NATIVE_IMMUTABLE_SCALAR_CAPTURE guest_runs=$ok rejections=$reject"
