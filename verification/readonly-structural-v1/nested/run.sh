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
g++ -std=c++17 -Wall -Wextra -Werror -O2 verify_scoped.cpp -o "$tmp/scoped-gcc"
"$tmp/scoped-gcc"
clang++ -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -g verify_scoped.cpp -o "$tmp/scoped-clang"
"$tmp/scoped-clang"
for compiler in g++ clang++; do
    for spec in 's.leave();' 's.enter();' 'auto c=s;' 's.with_scope([](auto& x){return &x;});'; do
        printf '#include "scoped_loans.hpp"\nint main(){atto::loan_reference::ScopedLoans s; %s}\n' "$spec" > "$tmp/negative.cpp"
        if "$compiler" -std=c++17 -I. -fsyntax-only "$tmp/negative.cpp" > "$tmp/out" 2>&1; then
            echo "unexpected acceptance: $spec"
            exit 1
        fi
        echo "$compiler rejected $spec"
    done
done
