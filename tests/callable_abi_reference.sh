#!/usr/bin/env bash
# Host-only qualification; does not build or execute the Atto compiler.
set -euo pipefail
[[ $(uname -s) == Linux && $(uname -m) == x86_64 ]]
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
wrap=-Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc
for opt in 0 2; do
    clang -O"$opt" -c "$root/callable_abi_reference.ll" -o "$work/ref.o"
    for cc in clang gcc; do
        "$cc" -std=c11 -Wall -Wextra -Werror -O"$opt" \
            "$root/callable_abi_reference.c" "$work/ref.o" "$wrap" -o "$work/run"
        "$work/run"
    done
done
clang -O1 -fsanitize=address,undefined -c "$root/callable_abi_reference.ll" -o "$work/ref.o"
clang -std=c11 -Wall -Wextra -Werror -O1 -fsanitize=address,undefined \
    "$root/callable_abi_reference.c" "$work/ref.o" "$wrap" -o "$work/run"
"$work/run"
printf '%s\n' 'HOST_REFERENCE_ONLY: five configurations passed'
