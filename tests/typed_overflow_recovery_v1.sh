#!/usr/bin/env bash
# The input fixture checkout must be the public, pinned conformance revision.
set -euo pipefail
compiler=$(realpath "$1")
fixtures=$(realpath "$2")
test "$(git -C "$fixtures" rev-parse HEAD)" = 8d7cef4b0403330905539b1b9f64ebd8cef3388a
test "$(git -C "$fixtures" rev-parse HEAD^{tree})" = ca52bf6128118ab440243ed6158dc7d4917ebaf7
cd "$fixtures"
test "$(git hash-object normal.atto)" = a129b0dc76beb12d48fbe26cb8db7c6ffdbbd237
test "$(git hash-object multiply-overflow.atto)" = 57fefe3a20db57c385066dd4ec632024f4b770bc
test "$(git hash-object divide-overflow.atto)" = f7f34a3de4f076f4dcc50c44e08de4adf6268be7
test "$(git hash-object first-error.atto)" = 27aa2a125cbec217fd2d4c34019a07bd167c5a93
test "$(git hash-object divide-zero.atto)" = 8e9c908ef83bfdd5857eb1cbc71f69c8f9c1e77b
test "$(git hash-object helper-local.atto)" = a63552265483f11a9c867a69eb1fc557f1dcb292
test "$(git hash-object expected.tsv)" = 92e213ab4af0fabec1ff81240a430808fe4c3721
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cd "$work"
cat > host.c <<'EOF'
#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>
extern int32_t oreslang_scalar_entry(int64_t,int64_t,int64_t,int64_t,int64_t*);
int main(void) {
    const int64_t sentinels[] = {INT64_MIN, INT64_C(0x123456789abcdef), INT64_MAX};
    int64_t result = 0;
    int32_t previous = -1;
    for (unsigned i=0;i<3;i++) {
        int64_t out=sentinels[i];
        int32_t status=oreslang_scalar_entry(0,0,0,0,&out);
        if (status != 0 && (status!=2 || out!=sentinels[i])) return 100;
        if (i && (previous!=status || (status==0 && result!=out))) return 101;
        previous=status; result=out;
    }
    if(previous) return 2;
    printf("%" PRId64 "\n",result);
    return 0;
}
EOF
count=0
while IFS=$'\t' read -r name category expected; do
    if [ "$name" = case ]; then continue; fi
    timeout 30 "$compiler" --typed-overflow-recovery-v1 "$fixtures/$name.atto" > "$name.ll" 2> compiler.stderr
    test ! -s compiler.stderr
    test -s "$name.ll"
    timeout 30 "$compiler" --typed-overflow-recovery-v1 "$fixtures/$name.atto" > repeat.ll
    cmp "$name.ll" repeat.ll
    for opt in 0 2; do
        clang -Wno-override-module -O"$opt" -c "$name.ll" -o guest.o
        test -z "$(nm -u guest.o)"
        clang -std=c11 -Wall -Wextra -Werror -O2 host.c guest.o -o guest
        status=0
        timeout 20 ./guest > stdout 2> stderr || status=$?
        test ! -s stderr
        if [ "$category" = ok ]; then
            test "$status" -eq 0
            printf '%s\n' "$expected" > expected.txt
            cmp expected.txt stdout
        else
            test "$category" = divide-zero
            test "$status" -eq 2
            test ! -s stdout
        fi
        sha256sum "$fixtures/$name.atto" "$name.ll" guest.o
        echo "LLVM_SHARED_RECOVERY_CASE $name O$opt category=$category status=$status calls=3"
        count=$((count+3))
    done
done < "$fixtures/expected.tsv"
test "$count" -eq 36
handler='}catch(err){if err is type ArithmeticOverflowError{return 73;}else{return 99;}fi}finally{} }'
printf 'pub fnc main():int{try{return true;%s\n' "$handler" > bad-type.atto
printf 'pub fnc main():int{try{return missing(1);%s\n' "$handler" > bad-callee.atto
printf 'fnc f(int a):int{return f(a);}\npub fnc main():int{try{return f(1);%s\n' "$handler" > bad-recursion.atto
printf 'pub fnc main():int{try{return 9223372036854775808;%s\n' "$handler" > bad-literal.atto
printf '%s\n' 'pub fnc main():int{try{return 1+2;}catch(e){if wrong is type ArithmeticOverflowError{return 73;}else{return 99;}fi}finally{}}' > bad-binding.atto
printf '%s\n' 'pub fnc main():int{try{return 1+2;}catch(e){if e is type Error{return 73;}else{return 99;}fi}finally{}}' > bad-category.atto
printf '%s\n' 'pub fnc main():int{try{return 1+2;}catch(e){if e is type ArithmeticOverflowError{return 73;}else{return 99;}fi}finally{return 0;}}' > bad-cleanup.atto
printf 'pub fnc main(int a,int b,int c,int d,int e):int{try{return a+1;%s\n' "$handler" > bad-entry.atto
printf 'pub fnc main():int{try{return 1+2;%s trailing\n' "$handler" > bad-trailing.atto
for source in bad-*.atto; do
    status=0
    timeout 30 "$compiler" --typed-overflow-recovery-v1 "$source" > denied.ll 2> denial || status=$?
    test "$status" -eq 2
    test ! -s denied.ll
    grep -E '^E_TYPED_OVERFLOW_V1:' denial
    echo "LLVM_TYPED_RECOVERY_NEGATIVE_PASS $source"
done
echo "LLVM_SHARED_RECOVERY_NATIVE_PASS calls=$count invalid=9"
