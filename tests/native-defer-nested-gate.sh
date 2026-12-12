#!/usr/bin/env bash
set -euo pipefail
compiler="$1"
clang="$2"
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$root"
"$compiler" tests/fixtures/native-defer-nested-trace.atto > "$work/trace.ll"
node tests/native-defer-stack-ir.mjs "$work/trace.ll"
"$compiler" tests/fixtures/native-defer-repeated-trace.atto > "$work/repeated.ll"
node tests/native-defer-stack-ir.mjs "$work/repeated.ll" 4
"$compiler" tests/fixtures/native-defer-nested-deny-alloc.atto > "$work/pure.ll"
node tests/native-defer-stack-ir.mjs "$work/pure.ll"
# Deliberately invalid captured divisor: the compiled cleanup must actually run.
sed 's/inner(7)/inner(0)/' tests/fixtures/native-defer-nested-deny-alloc.atto > "$work/zero.atto"
"$compiler" "$work/zero.atto" > "$work/zero.ll"
grep -F 'call void @llvm.trap' "$work/zero.ll" >/dev/null
wraps=(-Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc -Wl,--wrap=aligned_alloc -Wl,--wrap=posix_memalign -Wl,--wrap=mmap)
for opt in 0 2; do
    "$clang" "-O$opt" -x ir "$work/trace.ll" -x c src/main/cpp/oreslang/runtime/NativeStringRegion.c -std=c11 -pthread -I src/main/cpp -o "$work/trace"
    set +e
    timeout 30s "$work/trace" | cat > "$work/output"
    statuses=("${PIPESTATUS[@]}")
    set -e
    test "${statuses[0]}" = 42
    test "${statuses[1]}" = 0
    printf '20\n7\n2\n8\n10\n' > "$work/expected"
    cmp "$work/expected" "$work/output"
    "$clang" "-O$opt" -x ir "$work/repeated.ll" -x c src/main/cpp/oreslang/runtime/NativeStringRegion.c -std=c11 -pthread -I src/main/cpp -o "$work/repeated"
    set +e
    timeout 30s "$work/repeated" | cat > "$work/repeated-output"
    statuses=("${PIPESTATUS[@]}")
    set -e
    test "${statuses[0]}" = 42
    test "${statuses[1]}" = 0
    printf '20\n7\n2\n20\n9\n3\n10\n8\n10\n' > "$work/repeated-expected"
    cmp "$work/repeated-expected" "$work/repeated-output"
    printf 'REPEATED_NATIVE_DEFER_PASS O%s\n' "$opt"
    for kind in pure zero; do
        "$clang" "-O$opt" -x ir "$work/$kind.ll" -x c tests/native-defer-deny-alloc.c -std=c11 -D_POSIX_C_SOURCE=200809L -fno-builtin "${wraps[@]}" -o "$work/$kind"
    done
    "$clang" "-O$opt" -std=c11 -fno-builtin -Wall -Wextra -Werror tests/native-defer-allocator-controls.c tests/native-defer-deny-alloc.c -D_POSIX_C_SOURCE=200809L "${wraps[@]}" -o "$work/control"
    python3 - "$work" <<'PY'
import pathlib, signal, subprocess, sys
p=pathlib.Path(sys.argv[1])
for name, expected in (("pure",42),("zero",-signal.SIGILL)):
    r=subprocess.run([str(p/name)],capture_output=True,timeout=20)
    assert r.returncode == expected, (name,r.returncode,r.stdout,r.stderr)
    assert not r.stdout and not r.stderr,(name,r.stdout,r.stderr)
for args, expected in [([str(i)],42 if i==0 else 86) for i in range(7)]+[([],99),([""],99),(["11"],99),(["x"],99)]:
    r=subprocess.run([str(p/"control"),*args],capture_output=True,timeout=20)
    assert r.returncode == expected,(args,r.returncode,r.stdout,r.stderr)
    assert not r.stdout and not r.stderr,(args,r.stdout,r.stderr)
PY
    printf 'NESTED_DEFER_PASS O%s trace=1 pure=1 zero_trap=1 allocator_controls=6 no_allocation_control=1 invalid_arguments=4\n' "$opt"
done
sha256sum "$work/trace.ll" "$work/pure.ll" "$work/zero.ll"
