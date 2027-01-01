#!/usr/bin/env bash
# Run one part of the CTest suite, or check that all parts together ran the whole suite.
#
#   ctest-shard.sh list   BUILD_DIR OUT             write every registered test name
#   ctest-shard.sh run    BUILD_DIR INDEX COUNT OUT run tests INDEX, INDEX+COUNT, ... (INDEX from 1)
#   ctest-shard.sh verify ALL_NAMES COUNT PART...   fail unless the parts cover ALL_NAMES
set -euo pipefail

names_from_listing() { sed -nE 's/^ *Test +#[0-9]+: (.+)$/\1/p'; }
names_from_junit() {
  sed -nE 's/^[[:space:]]*<testcase name="([^"]*)".*$/\1/p' "$1" |
    sed -e 's/&quot;/"/g' -e 's/&lt;/</g' -e 's/&gt;/>/g' -e "s/&apos;/'/g" -e 's/&amp;/\&/g'
}

mode="${1:?mode}"; shift
case "$mode" in
  list)
    build="${1:?build directory}"; out="${2:?output}"
    mkdir -p "$(dirname "$out")"
    ctest --test-dir "$build" -N | names_from_listing | LC_ALL=C sort > "$out"
    test -s "$out" || { echo "no CTest tests are registered in $build" >&2; exit 65; }
    test -z "$(uniq -d "$out")" || { echo "duplicate CTest names:" >&2; uniq -d "$out" >&2; exit 65; }
    echo "registered tests: $(wc -l < "$out")"
    ;;
  run)
    build="${1:?build directory}"; index="${2:?index}"; count="${3:?count}"; out="${4:?output}"
    [[ "$index" =~ ^[1-9][0-9]*$ && "$count" =~ ^[1-9][0-9]*$ && "$index" -le "$count" ]] ||
      { echo "bad part $index of $count" >&2; exit 64; }
    mkdir -p "$(dirname "$out")"
    junit="$(cd "$(dirname "$out")" && pwd)/part-$index.xml"
    rm -f "$junit" "$out"
    status=0
    ctest --test-dir "$build" -I "$index,,$count" --output-on-failure --output-junit "$junit" || status=$?
    # The names come from the results, not from the request, so a part that stopped early is noticed.
    test -s "$junit" || { echo "CTest wrote no results for part $index" >&2; exit 65; }
    names_from_junit "$junit" | LC_ALL=C sort -u > "$out"
    echo "part $index of $count ran $(wc -l < "$out") tests, ctest exit $status"
    exit "$status"
    ;;
  verify)
    all="${1:?all names}"; count="${2:?count}"; shift 2
    test "$#" -eq "$count" || { echo "expected $count parts, got $#" >&2; exit 65; }
    test -s "$all" || { echo "the list of registered tests is empty" >&2; exit 65; }
    ran="$(mktemp)"; trap 'rm -f "$ran"' EXIT
    LC_ALL=C sort -u "$@" > "$ran"
    missing="$(LC_ALL=C comm -23 "$all" "$ran")"
    unknown="$(LC_ALL=C comm -13 "$all" "$ran")"
    test -z "$missing" || { printf 'tests that no part ran:\n%s\n' "$missing" >&2; exit 1; }
    test -z "$unknown" || { printf 'tests that are not registered:\n%s\n' "$unknown" >&2; exit 1; }
    echo "all $(wc -l < "$all") registered tests ran"
    ;;
  *) echo "unknown mode: $mode" >&2; exit 64 ;;
esac
