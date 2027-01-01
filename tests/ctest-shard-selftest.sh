#!/usr/bin/env bash
# scripts/ctest-shard.sh must run every test once across its parts and notice a missing one.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
tool="$root/scripts/ctest-shard.sh"
work="$(mktemp -d)"; trap 'rm -rf "$work"' EXIT
mkdir "$work/src"
cat > "$work/src/CMakeLists.txt" <<'CMAKE'
cmake_minimum_required(VERSION 3.20)
project(shards NONE)
enable_testing()
foreach(i RANGE 1 7)
  add_test(NAME t${i} COMMAND "${CMAKE_COMMAND}" -E true)
endforeach()
add_test(NAME "quoted <a&b>" COMMAND "${CMAKE_COMMAND}" -E true)
if(WITH_FAILURE)
  add_test(NAME broken COMMAND "${CMAKE_COMMAND}" -E false)
endif()
CMAKE
fail() { echo "FAIL: $*" >&2; exit 1; }
cmake -S "$work/src" -B "$work/b" > /dev/null
"$tool" list "$work/b" "$work/names/all" > /dev/null
for i in 1 2 3; do "$tool" run "$work/b" "$i" 3 "$work/p/$i" > /dev/null; done
test "$(cat "$work"/p/[123] | wc -l)" -eq 8 || fail "the parts overlap or miss a test"
"$tool" verify "$work/names/all" 3 "$work"/p/[123]
if "$tool" verify "$work/names/all" 3 "$work"/p/[12] 2> /dev/null; then fail "a missing part was accepted"; fi
sed 1d "$work/p/2" > "$work/p/short"
if "$tool" verify "$work/names/all" 3 "$work/p/1" "$work/p/short" "$work/p/3" 2> /dev/null; then fail "a missing test was accepted"; fi
echo ghost >> "$work/p/short"; cat "$work/p/2" >> "$work/p/short"
if "$tool" verify "$work/names/all" 3 "$work/p/1" "$work/p/short" "$work/p/3" 2> /dev/null; then fail "an unknown test was accepted"; fi
if "$tool" run "$work/b" 4 3 "$work/p/4" 2> /dev/null; then fail "part 4 of 3 was accepted"; fi
cmake -S "$work/src" -B "$work/b" -DWITH_FAILURE=ON > /dev/null
if "$tool" run "$work/b" 1 1 "$work/p/all" > /dev/null 2>&1; then fail "a failing test was hidden"; fi
grep -qx broken "$work/p/all" || fail "a failing test is missing from the results"
echo "ctest-shard self-test passed"
