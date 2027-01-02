#!/usr/bin/env bash
set -euo pipefail
frontend=${1:?provide C++ frontend}
root=$(mktemp -d)
trap 'rm -rf "$root"' EXIT
reject() {
    printf 'pub fnc main(): int { val List<int> xs = [1, 2]; val List<int> r = %s; return 42; }\n' "$1" >"$root/in.atto"
    if "$frontend" "$root/in.atto" >"$root/out" 2>"$root/error"; then
        echo "unexpected acceptance of $1" >&2
        exit 1
    fi
    test ! -s "$root/out"
    grep -F "$2" "$root/error"
}
reject 'list! for x in [], -> x' E_LIST_EMPTY_SOURCE
reject 'list! for x in ([]), -> x' E_LIST_EMPTY_SOURCE
reject 'list! for x in xs, when false, for y in [], -> y' E_LIST_EMPTY_SOURCE
reject 'list!for x in xs, -> x' E_COMP_BOUNDARY
reject 'list ! for x in xs, -> x' E_COMP_BOUNDARY
reject 'list! for x in xs, -> x, -> x' E_COMP_FINAL
reject 'list! for x in xs, -> x, when true' E_COMP_FINAL
reject 'list! for x in xs, -> -> x' E_LIST_NAME
reject 'list! for x in xs, when x, -> x' E_LIST_GUARD
reject 'list! for x in [x], -> x' E_LIST_SCOPE
reject 'list! for x in xs, when false, -> missing' E_LIST_SCOPE
reject 'list! for x in xs, -> x * 2147483647' E_LIST_RANGE
reject 'list! for x in xs, -> x; val int leak = x' E_LIST_SCOPE
reject '[x for x in xs]' E_LIST_PROJECTION_FIRST
reject '[0, x for x in xs]' E_LIST_COMPREHENSION_MIXED
reject 'std.comp(for x in xs, -> x)' E_LIST_EXPECTED
reject 'list! when true, -> 42' E_COMP_CLAUSE
reject 'list! for x in [1, false], -> x' E_LIST_ELEMENT
reject 'list! for b in [true], -> b + 1' E_LIST_OPERAND
reject 'list! for b in [false], -> b' E_LIST_PROJECTION
reject 'list! for x in xs, -> x; val List<bool> wrong = [1]' E_LIST_DESTINATION
reject 'list! for x in xs, -> x; val List<bool> flags = []; val List<int> bad = list! for b in flags, -> b + 1' E_LIST_OPERAND
reject 'std.comprehension(for x in xs, -> x, 2)' E_COMP_FINAL
reject 'list! for x in xs, when later, for later in [true], -> x' E_LIST_SCOPE
reject 'list! for x in xs, -> x; val alias = r' E_LIST_DESTINATION
reject 'list! for x in xs, -> x; val f = list! for x in xs, when false, -> x > 0; val bad = list! for b in f, -> b + 1' E_LIST_OPERAND
reject 'list! for x in take! xs, for y in xs, -> y' E_LIST_USE_AFTER_MOVE
reject 'list! for x in take! xs, when xs eq xs, -> x' E_LIST_USE_AFTER_MOVE
reject 'list! for xs in take! xs, -> xs; val next = list! for y in borrow! xs, -> y' E_LIST_USE_AFTER_MOVE
reject 'list! for x in take! xs, -> x; val next = list! for y in take! xs, -> y' E_LIST_USE_AFTER_MOVE
reject 'list! for x in xs, -> x; val List<int> empty = []; val a = list! for y in take! empty, -> y; val b = list! for z in empty, -> z' E_LIST_USE_AFTER_MOVE
reject 'list! for x in xs, when false, for y in take! xs, -> y' E_LIST_MOVE_CONTEXT
reject 'list! for x in std.comprehension(for y in take! xs, -> y), -> x' E_LIST_MOVE_CONTEXT
reject 'list! for x in take! [1, 2], -> x' E_LIST_OWNER
reject 'list! for x in borrow! xs, for y in borrow! x, -> y' E_LIST_ITERABLE
reject 'list! for x in borrow! xs, -> borrow! x' E_LIST_BORROW_ESCAPE
reject 'list! for x in xs, -> borrow! xs' E_LIST_BORROW_ESCAPE
# i64 and int64 are int, and boolean is bool: the output must be the same.
spell() {
    printf 'pub fnc main(): %s { val List<%s> xs = [1, 2]; val List<%s> f = list! for x in xs, -> x > 1; return 42; }\n' "$1" "$1" "$2" >"$root/in.atto"
    "$frontend" "$root/in.atto"
}
spell int bool >"$root/expected"
test -s "$root/expected"
for names in 'int64 boolean' 'i64 bool'; do
    spell ${names% *} ${names#* } | cmp - "$root/expected"
done
echo LIST_TYPE_SPELLINGS_PASS

# Keep the Java and LLVM token and scope boundaries aligned.
reject 'list! for x in take!xs, -> x' E_BANG_KEYWORD_WHITESPACE
reject 'list! for x in borrow!/*no space*/xs, -> x' E_BANG_KEYWORD_WHITESPACE
reject 'list! for x in (take! xs), for y in xs, -> y' E_LIST_USE_AFTER_MOVE
reject 'list! for x in xs, when false, for y in (take! xs), -> y' E_LIST_MOVE_CONTEXT
reject 'list! for std in xs, for y in std.comprehension(for n in xs, -> n), -> y' E_LIST_STD_SHADOW
reject 'list! for x in xs, -> x /* missing close' E_LIST_UNTERMINATED_COMMENT
reject 'list! for x in xs, -> x + 1__0' E_LIST_INTEGER
reject 'list! for x in xs, -> x + 0x_FF' E_LIST_INTEGER
reject 'list! for x in xs, -> x + 0b2' E_LIST_RANGE
reject 'list! for x in xs, when true !eq1, -> x' E_LIST_EXPECTED
reject 'list! for x in xs, -> x; return if r eq [2] then 42 else 1 fi' E_IF_EFFECT
equivalent() {
    printf 'pub fnc main(): int { val List<int> xs = [1, 2]; val r = %s; return 42; }\n' "$1" >"$root/in.atto"
    "$frontend" "$root/in.atto"
}
equivalent 'list! for x in borrow! xs, when x neq 1, -> x + 10' >"$root/expected"
test -s "$root/expected"
equivalent 'list!/* a /* b */ c */for when in ((borrow! (xs))), when when !eq 0b1, -> when + 0xA' | cmp - "$root/expected"
equivalent 'list! for std in borrow! xs, when std!eq 0o1, -> std + 1_0' | cmp - "$root/expected"
echo LIST_CLAUSE_BOUNDARIES_PASS
