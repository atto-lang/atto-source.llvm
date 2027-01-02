#!/bin/sh
# Run on Linux x86-64 with GNU binutils. Unsupported hosts do not qualify.
set -eu
cd "$(dirname "$0")/.."
test "$(uname -sm)" = 'Linux x86_64' || exit 77
d=$(mktemp -d)
trap 'rm -rf "$d"' EXIT
flags="-Wall -Wextra -Werror -O2 -fsanitize=undefined -fno-sanitize-recover=all"
g++ -std=c++17 $flags experiments/rir1.cpp -o "$d/emit"
printf 'RIR1\na01\ns20\nx32\nw03\n' > "$d/body"
for arg in --unknown '--x86-64 extra'; do
  if "$d/emit" $arg < "$d/body" > "$d/bad"; then exit 1; fi
  test ! -s "$d/bad"
done
if printf 'RIR1\na01\nw33\n' | "$d/emit" --x86-64 > "$d/bad"; then exit 1; fi
test ! -s "$d/bad"
"$d/emit" --x86-64 < "$d/body" > "$d/body.s"
gcc -c "$d/body.s" -o "$d/body.o"
objcopy -O binary -j .text "$d/body.o" "$d/body.bin"
# Rows have 7, 7, 8 and 14 bytes respectively plus one ret per direction.
test "$(wc -c < "$d/body.bin")" -eq 74
g++ -std=c++17 $flags -Isrc/main/cpp tests/rir1.cpp "$d/body.o" -o "$d/actor"
"$d/actor"
