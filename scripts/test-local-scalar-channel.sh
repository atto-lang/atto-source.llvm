#!/usr/bin/env bash
# Opt-in local scalar channel source -> C++ -> native guest; no scheduler claim.
set -euo pipefail
compiler="${1:?compiler path required}"
cxx="${2:-clang++}"
work="$(mktemp -d)"
trap 'rm -rf -- "$work"' EXIT
head='pub suspends fnc main(): int using io, suspend { '
base='val Channel<int> c = Channel.new<int>(2); val int x = 42; '
positives=(
  'x >> c; copy! x >> c; val a = << c; val b << c; return b.unwrap().unwrap() == x ? 42 : 1;'
  'c << x; c << copy! x; c >> val a; val b << c; return a.unwrap().unwrap() == b.unwrap().unwrap() ? 42 : 1;'
  'x >> c; c << 7; val a = << c; val b << c; return a.unwrap().unwrap();'
  'c << 7; copy! x >> c; c >> val a; val b = << c; return b.unwrap().unwrap();'
  'x >> c; c.close(); val a << c; return a.unwrap().unwrap();'
  'c.close(); val a = << c; return a.unwrap().is_none() ? 42 : 1;'
  'x >> c; c.close(); val a = << c; val b << c; return b.unwrap().is_none() ? 42 : 1;'
  'c << 0; val a = << c; return a.unwrap().is_none() ? 1 : 42;'
  'x >> c; c << 7; val a << c; c << copy! x; val b << c; val d << c; return d.unwrap().unwrap();'
  'copy! x >> c; val a << c; return x;'
)
negatives=(
  'x >> c; x >> c; x >> c; return x;'
  'val a << c; return x;'
  'c.close(); x >> c; return x;'
  'c << c; return x;'
  'copy!x >> c; return x;'
  'copy!! x >> c; return x;'
  'take! x >> c; return x;'
  'borrow! x >> c; return x;'
  'const a = << c; return x;'
  'val int a = << c; return x;'
  'c < < x; return x;'
  'x > > c; return x;'
  'x >> c >> c; return x;'
  'val a = << x; return x;'
  'x >> c; val a << c; return a;'
  'val Channel<int> d = Channel.new<int>(0); return x;'
  'val int x = 1; return x;'
  'return x; } pub fnc second():int { return 1;'
)
[[ ${#positives[@]} == 10 && ${#negatives[@]} == 18 ]]
for body in "${negatives[@]}"; do
  printf '%s%s%s }\n' "$head" "$base" "$body" > "$work/guest.atto"
  status=0
  "$compiler" --local-scalar-channel-v1 "$work/guest.atto" > "$work/rejected.cpp" 2> "$work/error" || status=$?
  [[ "$status" == 2 && ! -s "$work/rejected.cpp" ]]
  grep -Fq 'E_SCALAR_CHANNEL_PROFILE:' "$work/error"
done
flags=(-std=c++17 -Wall -Wextra -Werror -pedantic)
sanitize=(-fsanitize=address,undefined -fno-omit-frame-pointer)
if [[ "$(uname -s)" == Linux ]]; then sanitize+=(-no-pie); fi
for opt in -O0 -O2; do
  for body in "${positives[@]}"; do
    printf '%s%s%s }\n' "$head" "$base" "$body" > "$work/guest.atto"
    "$compiler" --local-scalar-channel-v1 "$work/guest.atto" > "$work/guest.cpp"
    test -s "$work/guest.cpp"
    # Scan unsanitized native object references; sanitizer-runtime allocations
    # are not guest allocation evidence. This is not a transitive closure proof.
    "$cxx" "${flags[@]}" "$opt" -c "$work/guest.cpp" -o "$work/guest.o"
    nm -u "$work/guest.o" > "$work/symbols"
    if grep -Eq '(^|[[:space:]])_?(malloc|calloc|realloc|free|aligned_alloc|posix_memalign|_Zn[a-zA-Z0-9_]*|GC_[a-zA-Z0-9_]*)$' "$work/symbols"; then
      cat "$work/symbols" >&2; exit 1
    fi
    "$cxx" "${flags[@]}" "$opt" "${sanitize[@]}" "$work/guest.cpp" -o "$work/guest"
    rm "$work/guest.atto" "$work/guest.cpp" "$work/guest.o"
    status=0
    env -i PATH= "$work/guest" > "$work/out" 2> "$work/error" || status=$?
    [[ "$status" == 42 && ! -s "$work/out" && ! -s "$work/error" ]]
  done
  echo "LOCAL_SCALAR_CHANNEL_PROFILE_PASS $opt guests=10"
done
echo 'LOCAL_SCALAR_CHANNEL_PROFILE_PASS guests=20 negatives=18; not general channel ABI or scheduler certification'
