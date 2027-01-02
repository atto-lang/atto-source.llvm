#!/usr/bin/env bash
# Standalone native tests. No other checkout, Java frontend or runtime needed.
set -euo pipefail
root=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cxx=${CXX:-g++}
"$cxx" -std=c++17 -Wall -Wextra -Werror -O1 -fsanitize=undefined \
    -fno-sanitize-recover=all "$root/list_frontend.cpp" -o "$work/frontend"
bash "$root/test_syntax.sh" "$work/frontend"
mkdir "$work/run"
driver=(python3 -I "$root/build_list_aot.py" --frontend "$work/frontend")
guest() {
    local name=$1 expected=$2 status=0
    "${driver[@]}" "$work/$name.atto" "$work/run/$name"
    rm "$work/$name.atto"
    test -x "$work/run/$name"
    test ! -L "$work/run/$name"
    (cd "$work/run"; env -i "./$name") || status=$?
    echo "$name returned $status"
    test "$status" -eq "$expected"
}
for name in LC01 LC30 LC31; do
    cp "$root/cases/$name.atto" "$work/$name.atto"
    guest "$name" 42
done
# The wrong list order must take the false arm. Exit 17 is distinguishable
# from both success (42) and an ordinary command-line failure (1).
sed -e 's/\[21, 31, 32\]/[32, 31, 21]/' -e 's/else 1 fi/else 17 fi/' \
    "$root/cases/LC30.atto" >"$work/reversed.atto"
guest reversed 17
for pair in LC16:E_LIST_BORROW_ESCAPE LC29:E_LIST_EMPTY_SOURCE LC32:E_BANG_KEYWORD_WHITESPACE; do
    status=0
    "${driver[@]}" "$root/cases/${pair%:*}.atto" "$work/run/rejected" 2>"$work/log" || status=$?
    test "$status" -eq 1
    grep -Fw "${pair#*:}" "$work/log"
    test ! -e "$work/run/rejected" && test ! -L "$work/run/rejected" || exit 1
done
