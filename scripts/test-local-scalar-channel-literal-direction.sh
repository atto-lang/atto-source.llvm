#!/usr/bin/env bash
# Restricted source profile: literal send symmetry, not general channel ABI.
set -euo pipefail
compiler="${1:?compiler path required}"
cxx="${2:-clang++}"
work="$(mktemp -d)"
trap 'rm -rf -- "$work"' EXIT
prefix='pub suspends fnc main(): int using io, suspend { val Channel<int> c = Channel.new<int>(1); '
flags=(-std=c++17 -Wall -Wextra -Werror -pedantic -fsanitize=address,undefined -fno-omit-frame-pointer)
if [[ "$(uname -s)" == Linux ]]; then flags+=(-no-pie); fi
for value in -9223372036854775808 9223372036854775807 -0; do
  for send in "$value >> c" "c << $value" "copy! $value >> c" "c << copy! $value"; do
    printf '%s%s; val r = << c; return r.unwrap().unwrap() == %s ? 42 : 1; }\n' "$prefix" "$send" "$value" > "$work/guest.atto"
    "$compiler" --local-scalar-channel-v1 "$work/guest.atto" > "$work/guest.cpp"
    for opt in -O0 -O2; do
      "$cxx" "${flags[@]}" "$opt" "$work/guest.cpp" -o "$work/guest"
      status=0
      env -i PATH= "$work/guest" > "$work/out" 2> "$work/error" || status=$?
      [[ "$status" == 42 && ! -s "$work/out" && ! -s "$work/error" ]]
    done
  done
done
for send in '9223372036854775808 >> c' '-9223372036854775809 >> c' 'c.close(); 42 >> c' 'c << 1; 42 >> c'; do
  printf '%s%s; return 42; }\n' "$prefix" "$send" > "$work/guest.atto"
  status=0
  "$compiler" --local-scalar-channel-v1 "$work/guest.atto" > "$work/guest.cpp" 2> "$work/error" || status=$?
  [[ "$status" == 2 && ! -s "$work/guest.cpp" ]]
  grep -Fq 'E_SCALAR_CHANNEL_PROFILE:' "$work/error"
done
echo 'LOCAL_SCALAR_LITERAL_DIRECTION_PASS cases=12 optimizations=2 negatives=4'
