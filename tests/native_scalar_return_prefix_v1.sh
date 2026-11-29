#!/usr/bin/env bash
# Production compiler -> LLVM IR -> Clang -> native process, not Wasm evidence.
set -euo pipefail
compiler=${1:?native compiler}
clang=${2:-clang}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
positive=0
negative=0
run_guest() {
  printf '%s\n' "$1" > "$tmp/input.atto"
  "$compiler" --target=host "$tmp/input.atto" > "$tmp/guest.ll"
  test -s "$tmp/guest.ll"
  "$clang" -O0 -x ir "$tmp/guest.ll" -o "$tmp/guest"
  local rc=0
  "$tmp/guest" > "$tmp/stdout" 2> "$tmp/stderr" || rc=$?
  test "$rc" -eq 42
  test ! -s "$tmp/stdout" && test ! -s "$tmp/stderr"
  positive=$((positive+1))
}
reject() {
  printf '%s\n' "$1" > "$tmp/input.atto"
  if "$compiler" --target=host "$tmp/input.atto" > "$tmp/guest.ll" 2>"$tmp/err"; then
    printf 'unexpected success: %s\n' "$1" >&2; exit 1
  fi
  test ! -s "$tmp/guest.ll"
  negative=$((negative+1))
}
for intro in '' 'fnc ' 'routine '; do
  for result in 'int <-' 'int •' '<int>' '<int> <-' '<int> •'; do
    run_guest "${intro}${result} twice(int x) { return x * 2; } pub fnc main(): int { return twice(21); }"
  done
done
run_guest 'pub <int> main() { return 42; }'
run_guest 'pub fnc main(): int { return 42; }'
run_guest 'pub fnc main(): int { return 43 - 1; }'
run_guest '<bool> yes() { return true; } pub fnc main(): int { if (yes()) { return 42; } else { return 0; } }'
for result in 'int <-' 'int •' '<int>' '<int> <-' '<int> •'; do
  run_guest "define class Point as let int x = 40; pub mtd ${result} read_x() { return self.x + 2; } end pub fnc main(): int { let mut Point p = new Point(); return p.read_x(); }"
  run_guest "define class Point as let int x = 40; end pub mtd (Point self) ${result} read_x() { return self.x + 2; } pub fnc main(): int { let mut Point p = new Point(); return p.read_x(); }"
done
for result in 'int < -' '<int> <- •' '<int> • <-' '<int> • •' '<int> <- <-' '<int> < -' '<int> ∙' '<>' '<Option<int>>'; do
  reject "fnc ${result} main() { return 42; }"
done
reject 'fnc <int> main(): int { return 42; }'
reject 'fnc <int> main() -> int { return 42; }'
reject 'define class Point as let int x = 40; pub <int> value() { return 1; } pub int <- value() { return 2; } end pub fnc main(): int { return 42; }'
reject 'define class Point as let int x = 40; end pub mtd (Point self) <void> on_start() { return; } pub fnc main(): int { return 42; }'
printf 'PREFIX_NATIVE_GUESTS=%s NEGATIVES_NO_IR=%s\n' "$positive" "$negative"
