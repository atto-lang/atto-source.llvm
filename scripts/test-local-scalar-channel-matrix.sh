#!/usr/bin/env bash
# Experimental source emitter -> generated C++ -> native bundle, not general LLVM ABI.
set -euo pipefail
compiler="${1:?compiler path required}"
cxx="${2:-clang++}"
work="$(mktemp -d)"
trap 'rm -rf -- "$work"' EXIT
head='pub suspends fnc main(): int using io, suspend { '
printf '#include <cstdint>\n#include <cstddef>\n#include <cstdlib>\n' > "$work/bundle.cpp"
count=0
append_guest() {
  local program="$1"
  printf '%s%s }\n' "$head" "$program" > "$work/guest.atto"
  "$compiler" --local-scalar-channel-v1 "$work/guest.atto" > "$work/guest.cpp"
  # The restricted emitter has precisely these three global includes.
  printf '#include <cstdint>\n#include <cstddef>\n#include <cstdlib>\n' > "$work/includes"
  head -n 3 "$work/guest.cpp" | cmp -s "$work/includes" -
  printf 'namespace case_%s {\n' "$count" >> "$work/bundle.cpp"
  tail -n +4 "$work/guest.cpp" >> "$work/bundle.cpp"
  printf '}\n' >> "$work/bundle.cpp"
  count=$((count + 1))
}
for capacity in $(seq 1 16); do
  body="val Channel<int> c = Channel.new<int>($capacity); val int x = -9223372036854775808; "
  for j in $(seq 1 "$capacity"); do
    body+="c << -$j; "
  done
  body+='val first = << c; copy! x >> c; c.close(); '
  for j in $(seq 1 "$capacity"); do
    case $((j % 3)) in
      0) body+="val r$j = << c; ";;
      1) body+="val r$j << c; ";;
      2) body+="c >> val r$j; ";;
    esac
  done
  body+='val eof = << c; '
  append_guest "$body return first.unwrap().unwrap() == -1 ? 42 : 1;"
  for j in $(seq 1 "$capacity"); do
    if [[ "$j" -eq "$capacity" ]]; then expected=-9223372036854775808; else expected="-$((j+1))"; fi
    append_guest "$body return r$j.unwrap().unwrap() == $expected ? 42 : 2;"
  done
  append_guest "$body return eof.unwrap().is_none() ? 42 : 3;"
  append_guest "$body return x == -9223372036854775808 ? 42 : 4;"
done
append_guest 'val Channel<int> c = Channel.new<int>(1); c << 9223372036854775807; val a = << c; return a.unwrap().unwrap() == 9223372036854775807 ? 42 : 5;'
append_guest 'val Channel<int> c = Channel.new<int>(1); c << -0; val a = << c; return a.unwrap().unwrap() == 0 ? 42 : 6;'
[[ "$count" == 186 ]]
printf 'int main(){\n' >> "$work/bundle.cpp"
for j in $(seq 0 "$((count-1))"); do
  printf 'if(case_%s::main()!=42)return 1;\n' "$j" >> "$work/bundle.cpp"
done
printf 'return 42;}\n' >> "$work/bundle.cpp"
negatives=0
for literal in -9223372036854775809 9223372036854775808 --1 '- 1'; do
  printf '%sval Channel<int> c = Channel.new<int>(1); c << %s; return 42; }\n' "$head" "$literal" > "$work/guest.atto"
  status=0
  "$compiler" --local-scalar-channel-v1 "$work/guest.atto" > "$work/rejected.cpp" 2> "$work/error" || status=$?
  [[ "$status" == 2 && ! -s "$work/rejected.cpp" ]]
  grep -Fq 'E_SCALAR_CHANNEL_PROFILE:' "$work/error"
  negatives=$((negatives+1))
done
flags=(-std=c++17 -Wall -Wextra -Werror -pedantic)
sanitize=(-fsanitize=address,undefined -fno-omit-frame-pointer)
if [[ "$(uname -s)" == Linux ]]; then sanitize+=(-no-pie); fi
for opt in -O0 -O2; do
  "$cxx" "${flags[@]}" "$opt" -c "$work/bundle.cpp" -o "$work/bundle.o"
  nm -u "$work/bundle.o" > "$work/symbols"
  if grep -Eq '(^|[[:space:]])_?(malloc|calloc|realloc|free|aligned_alloc|posix_memalign|_Zn[a-zA-Z0-9_]*|GC_[a-zA-Z0-9_]*)$' "$work/symbols"; then
    cat "$work/symbols" >&2; exit 1
  fi
  "$cxx" "${flags[@]}" "$opt" "${sanitize[@]}" "$work/bundle.cpp" -o "$work/bundle${opt}"
done
rm "$work/guest.atto" "$work/guest.cpp" "$work/bundle.cpp" "$work/bundle.o"
for opt in -O0 -O2; do
  status=0
  env -i PATH= "$work/bundle${opt}" > "$work/out" 2> "$work/error" || status=$?
  [[ "$status" == 42 && ! -s "$work/out" && ! -s "$work/error" ]]
  echo "LOCAL_SCALAR_CHANNEL_MATRIX_PASS $opt cases=$count negatives=$negatives BUNDLED_NATIVE_GUESTS"
done
