#!/usr/bin/env bash
set -euo pipefail
cd -- "$(dirname -- "$0")"
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
python3 model.py
python3 counterexamples.py
g++ -std=c++17 -O2 -Wall -Wextra -Werror verify.cpp -o "$tmp/gcc"
"$tmp/gcc"
clang++ -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -g verify.cpp -o "$tmp/clang"
"$tmp/clang"
node verify.mjs
