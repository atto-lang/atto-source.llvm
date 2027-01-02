#!/usr/bin/env bash
set -euo pipefail
driver=$(cd "$(dirname "$0")" && pwd)/build_list_aot.py
if [[ ${1:-} == --frontend ]]; then
    mode=(--frontend "${2:?provide C++ frontend}")
    shift
else
    mode=(--compiler-classes "${1:?provide compiled parser classes}")
fi
cases=${2:?provide the Java ci/list-aot/cases directory}
dir=$(mktemp -d)
trap 'rm -rf "$dir"' EXIT
build() {
    python3 "$driver" "${mode[@]}" "$cases/$1.atto" "$dir/$1"
}
for id in LC01 LC02 LC03 LC04 LC05 LC06 LC07 flags filter empty_flags pairs reversed shadow nested inferred ownership moved_empty; do
    build "$id"
    expected=42
    if [[ "$id" == reversed ]]; then expected=1; fi
    result=0
    (cd "$dir"; env -i "./$id") || result=$?
    echo "$id exit $result"
    test "$result" -eq "$expected"
done
for pair in LC11:E_LIST_GUARD LC12:E_LIST_ITERABLE LC13:E_LIST_PROJECTION LC14:E_LIST_COMPREHENSION_MIXED LC15:E_LIST_USE_AFTER_MOVE; do
    id=${pair%:*}
    if build "$id" 2>"$dir/log"; then exit 1; fi
    grep -F "${pair#*:}" "$dir/log"
    test ! -e "$dir/$id"
done
if build pairs 2>"$dir/log"; then exit 1; fi
grep -F "output path already exists" "$dir/log"
