#!/usr/bin/env bash
# Production compiler, native IR and native guest. No host semantic fallback.
set -euo pipefail
compiler=$1
clang=$2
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
# The call must bind captured source slots in the declared hidden prefix.
# Only the specific unoptimized compiler profile is admitted.
guest = re.findall(r'^define (?:internal |dso_local )?i64 @__oreslang_guest_main\(\)[^\n]*\{\n(.*?)^\}', ir, re.M|re.S)
assert len(guest) == 1, 'missing unique guest entry'
caller = guest[0]
calls = re.findall(r'^\s*(%[A-Za-z0-9$._-]+) = call i64 @(?:"'+symbol+r'"|'+symbol+r')\(([^\n]*)\)\s*
assert not re.search(r'@(?:malloc|calloc|realloc|aligned_alloc|posix_memalign|GC_malloc|llvm\.gcroot)\b',ir), 'allocator/GC symbol in scalar profile'
PY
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
, caller, re.M)
assert len(calls) == 1, 'expected exactly one direct helper call'
result, operands = calls[0]
parts = operands.split(', ')
formal = sys.argv[3].split(', ')
assert len(parts) == len(formal), 'hidden/explicit argument count mismatch'
assert re.search(r'^\s*ret i64 '+re.escape(result)+r'\s*
assert not re.search(r'@(?:malloc|calloc|realloc|aligned_alloc|posix_memalign|GC_malloc|llvm\.gcroot)\b',ir), 'allocator/GC symbol in scalar profile'
PY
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
, caller, re.M), 'discarded helper result'
if sys.argv[2].startswith('$atto_scalar_capture
assert not re.search(r'@(?:malloc|calloc|realloc|aligned_alloc|posix_memalign|GC_malloc|llvm\.gcroot)\b',ir), 'allocator/GC symbol in scalar profile'
PY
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
):
    # All current positive capture fixtures have one explicit parameter.
    # Capture loads must originate from the exact matching initialized
    # local slot and precede the call in textual order. This is not a CFG dominance proof.
    call_position = caller.index(calls[0][0]+' = call i64')
    prefix = caller[:call_position]
    for formal_arg, actual_arg in zip(formal[:-1], parts[:-1]):
        name = formal_arg.removeprefix('i64 %')
        value = re.fullmatch(r'i64 (%[A-Za-z0-9$._-]+)', actual_arg)
        assert value, 'capture is not a scalar SSA value'
        slot = '%'+name+'.stack.owned'
        load = r'^\s*'+re.escape(value.group(1))+r' = load i64, (?:ptr|i64\*) '+re.escape(slot)+r'(?:, align [0-9]+)?\s*
assert not re.search(r'@(?:malloc|calloc|realloc|aligned_alloc|posix_memalign|GC_malloc|llvm\.gcroot)\b',ir), 'allocator/GC symbol in scalar profile'
PY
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

        assert len(re.findall(load,prefix,re.M)) == 1, 'wrong source capture slot: '+name
        stores = list(re.finditer(r'^\s*store i64 [^,]+, (?:ptr|i64\*) '+re.escape(slot)+r'(?:, align [0-9]+)?\s*
assert not re.search(r'@(?:malloc|calloc|realloc|aligned_alloc|posix_memalign|GC_malloc|llvm\.gcroot)\b',ir), 'allocator/GC symbol in scalar profile'
PY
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
,prefix,re.M))
        assert len(stores) == 1, 'capture slot must be initialized exactly once'
        assert stores[0].start() < re.search(load,prefix,re.M).start(), 'capture read before initialization'

assert not re.search(r'@(?:malloc|calloc|realloc|aligned_alloc|posix_memalign|GC_malloc|llvm\.gcroot)\b',ir), 'allocator/GC symbol in scalar profile'
PY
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
