#!/bin/sh
# `eq` compares values and `==` compares identity on class instances. This
# backend does neither for classes yet, so it must reject both spellings
# without IR. On int and bool the two spellings must compile to the same IR.
set -eu
compiler=${1:?expected native compiler binary}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT HUP INT TERM

emit() { "$compiler" "$work/guest.atto" >"$work/$1.ll" 2>"$work/error"; }

for type in int bool; do
  for pair in 'eq ==' 'neq !='; do
    for op in $pair; do
      printf 'fnc same(%s a, %s b): bool { return a %s b; }\npub fnc main(): int { return 42; }\n' \
        "$type" "$type" "$op" >"$work/guest.atto"
      if ! emit out; then
        printf '%s %s must compile\n' "$type" "$op" >&2
        cat "$work/error" >&2
        exit 1
      fi
      grep -v '^source_filename\|^; ModuleID' "$work/out.ll" >"$work/now"
      if [ "$op" = eq ] || [ "$op" = neq ]; then
        mv "$work/now" "$work/word"
      elif ! cmp -s "$work/word" "$work/now"; then
        printf '%s %s differs from the word operator\n' "$type" "$op" >&2
        exit 1
      fi
    done
  done
done

class='pub define class Point as
  pub val int x;
  pub constructor(int x) { self.x = x; }
end
'
direct() {
  printf '%sfnc check(): bool {\n  val Point a = new Point(1);\n  val Point b = new Point(1);\n  return %s;\n}\npub fnc main(): int { return 42; }\n' \
    "$class" "$1" >"$work/guest.atto"
}
borrowed() {
  printf '%sfnc same(borrow Point a, borrow Point b): bool { return %s; }\npub fnc main(): int { return 42; }\n' \
    "$class" "$1" >"$work/guest.atto"
}
for form in direct borrowed; do
  # Control: the same program compiles when it compares a field.
  "$form" 'a.x == b.x'
  if ! emit out; then
    printf '%s control must compile\n' "$form" >&2
    cat "$work/error" >&2
    exit 1
  fi
  for op in eq == neq !=; do
    "$form" "a $op b"
    if emit out; then
      printf 'class instances accepted by %s (%s)\n' "$op" "$form" >&2
      exit 1
    fi
    if [ -s "$work/out.ll" ] || [ ! -s "$work/error" ]; then
      printf 'rejection of %s (%s) left IR or gave no diagnostic\n' "$op" "$form" >&2
      exit 1
    fi
  done
done
echo 'equality contract: scalars agree, class instances rejected'
