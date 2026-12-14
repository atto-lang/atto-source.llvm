#!/usr/bin/env bash
# Rust-hosted native LLVM compiler lane; real ELF execution, not a host oracle.
set -euo pipefail
cd "$(dirname "$0")/.."
compiler="${ATTO_LLVM_COMPILER:-target/release/atto-llvm}"
test -x "$compiler"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
positive=0
negative=0
pass() {
  printf '%s\n' "$1" > "$work/input.atto"
  rm -f "$work/guest" "$work/guest.ll" "$work/repeat.ll"
  "$compiler" "$work/input.atto" -o "$work/guest.ll" --emit-llvm
  "$compiler" "$work/input.atto" -o "$work/repeat.ll" --emit-llvm
  cmp "$work/guest.ll" "$work/repeat.ll"
  clang -x ir -O2 -o "$work/guest" "$work/guest.ll"
  local status
  set +e
  timeout 15s "$work/guest" > "$work/guest.stdout"
  status=$?
  set -e
  test "$status" = 42
  if [[ "${2:-}" == silent ]]; then test ! -s "$work/guest.stdout"; fi
  positive=$((positive+1))
}
reject() {
  printf '%s\n' "$1" > "$work/input.atto"
  rm -f "$work/rejected.ll"
  if "$compiler" "$work/input.atto" -o "$work/rejected.ll" --emit-llvm >"$work/rejected.log" 2>&1; then
    echo "negative compiled" >&2; exit 1
  fi
  test ! -e "$work/rejected.ll"
  if ! grep -q "$2" "$work/rejected.log"; then
    printf "Expected diagnostic %s for %s\n" "$2" "$1" >&2
    cat "$work/rejected.log" >&2
    exit 1
  fi
  negative=$((negative+1))
}
pass 'pub fnc main(): int { return match 2 over in [0,1,2] -> 42, on _ -> 0 end; }'
pass 'pub fnc main(): int { return match 7 over in [0,1,2] -> 0, on _ -> 42 end; }'
pass 'pub fnc main(): int { return match 7 over is in [int,string] -> 42 end; }'
pass 'pub fnc main(): int { return match true over is in [int,bool] -> 42 end; }'
pass 'pub fnc main(): int { return match 2 over on 0 -> 0, is in [int,bool] -> 42 end; }'
pass 'pub fnc main(): int { return match 2 over is in [int,bool] when false -> 0, is int -> 42 end; }'
pass 'pub fnc main(): int { return match 2 over on 2 -> 42, in [1,2,3] -> 0, on _ -> 0 end; }'
pass 'pub fnc main(): int { return match 2 over in [1,2] when false -> 0, in [1,2] -> 42, on _ -> 0 end; }'
pass 'pub fnc main(): int { return match (-9223372036854775807 - 1) over in [-9223372036854775808,0] -> 42, on _ -> 0 end; }'
pass 'fnc get(): int { return 2; } pub fnc main(): int { return match get() over in [1,2] -> 42, on _ -> 0 end; }'
reject 'pub fnc main(): int { return match 2 over in [] -> 42, on _ -> 0 end; }' E_MATCH
reject 'pub fnc main(): int { return match 2 over in [2,2] -> 42, on _ -> 0 end; }' E_MATCH
reject 'pub fnc main(): int { return match 2 over in [1,2] -> 42, on 2 -> 0, on _ -> 0 end; }' E_MATCH
reject 'pub fnc main(): int { return match 2 over in [1,2] -> 42 end; }' E_MATCH
reject 'pub fnc main(): int { return match 2 over in values -> 42, on _ -> 0 end; }' E_UNSUPPORTED
reject 'pub fnc main(): int { return match 7 over is in [] -> 42 end; }' E_SYNTAX
reject 'pub fnc main(): int { return match 7 over is in [int,int] -> 42 end; }' E_MATCH
reject 'pub fnc main(): int { return match 7 over is in [string,String] -> 42 end; }' E_MATCH
reject 'pub fnc main(): int { return match 7 over is in [int,42] -> 42 end; }' E_SYNTAX
reject 'pub fnc main(): int { return match 7 over is in [int,bool] -> 42, on _ -> 0 end; }' E_MATCH
pass 'const Pattern p = on 5; pub fnc main(): int { return match 5 over on p -> 42, on _ -> 0 end; }'
pass 'const Pattern p = in [5,6,7]; pub fnc main(): int { return match 6 over on p -> 42, on _ -> 0 end; }'
pass 'const Pattern[] z = [on 1,in [2,3],on true]; pub fnc main(): int { return match 3 over in z -> 42, on _ -> 0 end; }'
pass 'const Pattern[] z = [on 1,on true]; pub fnc main(): int { return match true over in z -> 42, on _ -> 0 end; }'
pass 'const Pattern[] z = [is int,is bool]; pub fnc main(): int { return match 7 over is in z -> 42 end; }'
pass 'pub fnc main(): int { return match 3 over in [on 1,in [2,3]] -> 42, on _ -> 0 end; }'
pass 'const Pattern p = is Int; pub fnc main(): int { return match 7 over on p -> 42 end; }'
pass 'const Pattern[] z = [on true,on false]; pub fnc main(): int { return match false over in z -> 42 end; }'
pass 'const Pattern[] z = [on 1,on 2]; pub fnc main(): int { return match 2 over in z when false -> 0, in z -> 42, on _ -> 0 end; }'
reject 'const Pattern p = on 5; pub fnc main(): int { return p; }' E_PATTERN_ESCAPE
reject 'const Pattern p = on q; const Pattern q = on p; pub fnc main(): int { return 42; }' E_PATTERN_NAME
reject 'const Pattern[] z = [on 1,2]; pub fnc main(): int { return 42; }' E_SYNTAX
reject 'const Pattern[] z = [is int,on 1]; pub fnc main(): int { return match 2 over is in z -> 42 end; }' E_PATTERN_TYPE
reject 'const Pattern[] z = [on 1,on 1]; pub fnc main(): int { return 42; }' E_MATCH
reject 'const Pattern[] z = [is int,is Int]; pub fnc main(): int { return 42; }' E_MATCH
reject 'const Pattern p = on 1; pub fnc main(): int { return match 1 over in p -> 42, on _ -> 0 end; }' E_PATTERN_TYPE
reject 'const Pattern[] z = [on 1]; pub fnc main(): int { return match 1 over on z -> 42, on _ -> 0 end; }' E_PATTERN_TYPE
reject 'const Pattern[] z = [on 1,on 2]; pub fnc main(): int { return match 2 over in z -> 42, on 2 -> 0, on _ -> 0 end; }' E_MATCH
pass 'type X = int | bool; const Pattern p = is X; pub fnc main(): int { return match 7 over on p -> 42 end; }'
pass 'type X = int; type Y = X | bool; const Pattern[] z = [is Y]; pub fnc main(): int { return match true over is in z -> 42 end; }'
pass 'type X = int | bool; pub fnc main(): int { return match 7 over is in [X,string] -> 42 end; }'
reject 'type X = Y; type Y = X; pub fnc main(): int { return 42; }' E_UNSUPPORTED
reject 'type X = int; type Y = X | Int; pub fnc main(): int { return 42; }' E_MATCH
reject 'type X = int; const Pattern X = on 5; pub fnc main(): int { return 42; }' E_PATTERN_NAME
reject 'type X = int; pub fnc main(): int { return X; }' E_PATTERN_TYPE
pass 'pub fnc main(): int { do switch 7 over case 7, 8: return 42; case -1: return 0; default: return 0; end; }'
pass 'pub fnc main(): int { switch 8 over { case 7, 8: return 42; case -1: return 0; default: return 0; } }'
pass 'pub fnc main(): int { do switch -1 over case 7, 8: return 0; case -1: return 42; default: return 0; end; }'
pass 'pub fnc main(): int { switch 5 over { case 7, 8: return 0; case -1: return 0; default: return 42; } }'
pass 'pub fnc main(): int { do switch -9223372036854775808 over case -9223372036854775808, 0: return 42; default: return 0; end; }'
pass 'pub fnc main(): int { let n = 0; do switch 7 over case 7: n = 42; default: n = 0; end; return n; }'
pass 'pub fnc main(): int { switch 7 over { case 7: do switch 8 over case 8: return 42; default: return 0; end; default: return 0; } }'
pass 'fnc subject(): int { return 8; } pub fnc main(): int { do switch subject() over case 7, 8: return 42; default: return 0; end; }'
reject 'pub fnc main(): int { switch 7 over case 7: return 42; default: return 0; end; }' E_SYNTAX
reject 'pub fnc main(): int { do switch 7 over case 7, 8: return 42; case 8, 9: return 0; default: return 0; end; }' E_MATCH
reject 'pub fnc main(): int { do switch 7 over case 0, -0: return 42; default: return 0; end; }' E_MATCH
reject 'pub fnc main(): int { switch 7 over { case 7: return 42; default: return 0; end; } }' E_SYNTAX
reject 'pub fnc main(): int { do switch 7 over case 7: return 42; default: return 0; }' E_SYNTAX
reject 'pub fnc main(): int { do switch 7 over case 7: return 42; end; }' E_MATCH
reject 'pub fnc main(): int { do switch 7 over default: return 42; case 7: return 0; end; }' E_MATCH
reject 'pub fnc main(): int { do switch 7 over case 7, true: return 42; default: return 0; end; }' E_UNSUPPORTED
reject 'pub fnc main(): int { do switch 7 over case 7: return 42; default: return false; end; }' E_TYPE
reject 'pub fnc main(): int { do switch 7 over case 9223372036854775808: return 42; default: return 0; end; }' E_INTEGER_RANGE
pass 'fnc classify(int v): int { do switch v over case 7, 8: return 0; case v < 5: return 42; default: return 0; end; } pub fnc main(): int { return classify(4); }'
pass 'fnc classify(int v): int { switch v over { case v >= 5: return 42; case 7, 8: return 0; default: return 0; } } pub fnc main(): int { return classify(7); }'
pass 'fnc classify(int v): int { do switch v over case 7, 8: return 42; case v >= 5: return 0; default: return 0; end; } pub fnc main(): int { return classify(7); }'
pass 'fnc classify(int v): int { switch v over { case 7, 8: return 0; case v < 5: return 0; default: return 42; } } pub fnc main(): int { return classify(5); }'
pass 'fnc classify(int v): int { do switch v over case v < -1: return 42; case 7: return 0; default: return 0; end; } pub fnc main(): int { return classify(-2); }'
pass 'fnc classify(int v): int { do switch v over case 7: return 0; case 5 < v: return 42; default: return 0; end; } pub fnc main(): int { return classify(6); }'
reject 'fnc classify(int v): int { do switch v over case 7: return 42; case v < 5, 8: return 0; default: return 0; end; } pub fnc main(): int { return classify(4); }' E_SYNTAX
reject 'fnc classify(int v): int { do switch v over case 7: return 42; case v: return 0; default: return 0; end; } pub fnc main(): int { return classify(4); }' E_UNSUPPORTED
reject 'fnc classify(int v): int { do switch v over case 7: return 42; case v < true: return 0; default: return 0; end; } pub fnc main(): int { return classify(4); }' E_UNSUPPORTED
reject 'fnc classify(int v): int { do switch v over case 7: return 42; case v < 5: return false; default: return 0; end; } pub fnc main(): int { return classify(7); }' E_TYPE
reject 'fnc classify(int v): int { do switch v over case 7: return 42; case v < missing: return 0; default: return 0; end; } pub fnc main(): int { return classify(7); }' E_UNBOUND
pass 'const Pattern[] ps = [on 5, is int]; pub fnc main(): int { return match 7 over in ps -> 42 end; }'
pass 'const Pattern[] ps = [on 5, is int]; pub fnc main(): int { return match 5 over in ps -> 42 end; }'
pass 'const Pattern[] ps = [on 5, is int]; pub fnc main(): int { return match 5 over in ps when false -> 0, on _ -> 42 end; }'
reject 'const Pattern[] ps = [on 5, is int]; pub fnc main(): int { return match 5 over is in ps -> 42 end; }' E_PATTERN_TYPE
reject 'const Pattern[] ps = [on 5, is int]; pub fnc main(): int { return ps; }' E_PATTERN_ESCAPE
reject 'const Pattern[] ps = [on 5, is int]; pub fnc main(): int { return match true over in ps -> 42, on _ -> 0 end; }' E_MATCH
pass 'const Pattern[] ps = [on 5,on 7]; pub fnc main(): int { return match 7 over ps[0] -> 0, ps[1] -> 42, _ -> 0 end; }'
pass 'const Pattern[] ps = [on 7,on 5]; pub fnc main(): int { return match 7 over ps[0] -> 42, ps[1] -> 0, _ -> 0 end; }'
pass 'const Pattern p = on 5; pub fnc main(): int { return match 5 over p -> 42, _ -> 0 end; }'
pass 'const Pattern[] ps = [in [2,3],on 7]; pub fnc main(): int { return match 3 over ps[0] -> 42, ps[1] -> 0, _ -> 0 end; }'
pass 'const Pattern[] ps = [on 5,is int]; pub fnc main(): int { return match 7 over ps[1] -> 42 end; }'
pass 'const Pattern[] ps = [on 1,on 4294967297]; pub fnc main(): int { return match 4294967297 over ps[0] -> 0, ps[1] -> 42, _ -> 0 end; }'
reject 'const Pattern[] ps = [on 5]; pub fnc main(): int { return match 5 over ps[1] -> 42, _ -> 0 end; }' E_PATTERN_INDEX
reject 'const Pattern[] ps = [on 5]; pub fnc main(): int { return match 5 over ps[-1] -> 42, _ -> 0 end; }' E_PATTERN_INDEX
reject 'const Pattern[] ps = [on 5]; pub fnc main(): int { return match 5 over ps[i] -> 42, _ -> 0 end; }' E_PATTERN_INDEX
reject 'const Pattern p = on 5; pub fnc main(): int { return match 5 over p[0] -> 42, _ -> 0 end; }' E_PATTERN_TYPE
reject 'const Pattern[] ps = [on 5]; pub fnc main(): int { return match 5 over ps -> 42, _ -> 0 end; }' E_PATTERN_TYPE
reject 'const Pattern[] ps = [on 5]; pub fnc main(): int { return match 5 over ps[0] -> 42, ps[0] -> 0, _ -> 0 end; }' E_MATCH
pass 'const Pattern[] ps = [on 5,on 7]; pub fnc main(): int { return match<int> 7 over ps[0] -> 0, ps[1] -> 42, _ -> 0 end; }'
reject 'pub fnc main(): int { return match<int> 5 over on 5 -> 42, _ -> false end; }' E_TYPE
reject 'pub fnc main(): int { return match<bool> 5 over on 5 -> true, _ -> false end; }' E_TYPE
pass 'const Pattern[] ps = [on 1,on 4294967297]; fnc classify(int x): int { return match<int> x over ps[0] -> 0, ps[1] -> 42, _ -> 0 end; } pub fnc main(): int { return classify(4294967297); }'
pass 'const Pattern[] ps = [on 1,on 4294967297]; fnc classify(int x): int { return match<int> x over ps[0] -> 42, ps[1] -> 0, _ -> 0 end; } pub fnc main(): int { return classify(1); }'
reject 'const Pattern[] ps = [on 5,on 5]; fnc classify(int x): int { return match<int> x over ps[0] -> 42, ps[1] -> 0, _ -> 0 end; } pub fnc main(): int { return classify(5); }' E_MATCH
reject 'const Pattern[] ps = [on 5,on 7]; fnc classify(int x): int { return match<int> x over ps[0] -> 42, ps[1] -> 0 end; } pub fnc main(): int { return classify(5); }' E_MATCH
pass 'const Pattern p = match |x| -> x eq 5 || x eq 4294967301; pub fnc main(): int { return match<int> 4294967301 over p -> 42, _ -> 0 end; }'
pass 'const Pattern p = match |x| -> x eq 5 || x eq 4294967301; pub fnc main(): int { return match<int> 6 over p -> 0, _ -> 42 end; }'
pass 'const Pattern[] ps = [on 1,match |x| -> x eq -9223372036854775808 || x eq 7]; pub fnc main(): int { return match<int> 7 over ps[0] -> 0, ps[1] -> 42, _ -> 0 end; }'
reject 'const Pattern p = match |x| -> y eq 5; pub fnc main(): int { return 42; }' E_PATTERN_NAME
reject 'const Pattern p = match |x| -> x eq y; pub fnc main(): int { return 42; }' E_PATTERN_TYPE
reject 'const Pattern p = match |x| -> x eq 5 || x eq 5; pub fnc main(): int { return 42; }' E_MATCH
reject 'const Pattern p = match |x| -> x eq true; pub fnc main(): int { return 42; }' E_PATTERN_TYPE
test "$positive" = 49
test "$negative" = 53
pass 'const Pattern[] ps = [on 1,on 4294967297]; fnc classify(int x): int { return match<int> x over ps[0] -> 0, ps[1] -> 42, _ -> 0 end; } pub fnc main(): int { return classify(4294967297); }'
pass 'const Pattern[] ps = [on 1,on 4294967297]; fnc classify(int x): int { return match<int> x over ps[0] -> 42, ps[1] -> 0, _ -> 0 end; } pub fnc main(): int { return classify(1); }'
reject 'const Pattern[] ps = [on 5,on 5]; fnc classify(int x): int { return match<int> x over ps[0] -> 42, ps[1] -> 0, _ -> 0 end; } pub fnc main(): int { return classify(5); }' E_MATCH
reject 'const Pattern[] ps = [on 5,on 7]; fnc classify(int x): int { return match<int> x over ps[0] -> 42, ps[1] -> 0 end; } pub fnc main(): int { return classify(5); }' E_MATCH
pass 'define enum P as Five -> on 5 Alias -> P.Five Exactly(int x) -> on x end fnc classify(int x): int { return match<int> x over P.Five -> 42, _ -> 0 end; } pub fnc main(): int { return classify(5); }'
pass 'define enum P as Five -> on 5 Alias -> P.Five Exactly(int x) -> on x end fnc classify(int x): int { return match<int> x over P.Alias -> 42, _ -> 0 end; } pub fnc main(): int { return classify(5); }'
pass 'define enum P as Five -> on 5 Alias -> P.Five Exactly(int x) -> on x end fnc classify(int x): int { return match<int> x over P.Exactly(-7) -> 42, _ -> 0 end; } pub fnc main(): int { return classify(-7); }'
pass 'define enum P as Five -> on 5 Alias -> P.Five Exactly(int x) -> on x end fnc classify(int x): int { return match<int> x over P.Exactly(1) -> 0, P.Exactly(4294967297) -> 42, _ -> 0 end; } pub fnc main(): int { return classify(4294967297); }'
pass 'define enum P as Five -> on 5 Alias -> P.Five Exactly(int x) -> on x end fnc classify(int x): int { return match<int> x over P.Exactly(-9223372036854775808) -> 42, _ -> 0 end; } pub fnc main(): int { return classify(-9223372036854775808); }'
pass 'define enum P as Five -> on 5 Alias -> P.Five Exactly(int x) -> on x end fnc classify(int x): int { return match<int> x over P.Exactly(9223372036854775807) -> 42, _ -> 0 end; } pub fnc main(): int { return classify(9223372036854775807); }'
pass 'define enum P as Five -> on 5 Alias -> P.Five Exactly(int x) -> on x end fnc classify(int x): int { return match<int> x over P.Five -> 0, _ -> 42 end; } pub fnc main(): int { return classify(6); }'
reject 'define enum P as Five -> on 5 Alias -> P.Five Exactly(int x) -> on x end fnc classify(int x): int { return match<int> x over P.Five -> 42, P.Alias -> 0, _ -> 0 end; } pub fnc main(): int { return classify(5); }' E_MATCH
reject 'define enum P as Five -> on 5 Alias -> P.Five Exactly(int x) -> on x end fnc classify(int x): int { return match<int> x over P.Five -> 42, P.Exactly(5) -> 0, _ -> 0 end; } pub fnc main(): int { return classify(5); }' E_MATCH
reject 'define enum P as Five -> on 5 Alias -> P.Five Exactly(int x) -> on x end fnc classify(int x): int { return match<int> x over P.Five -> 42 end; } pub fnc main(): int { return classify(5); }' E_MATCH
reject 'define enum P as Five -> on 5 Alias -> P.Five Exactly(int x) -> on x end fnc classify(int x): int { return match<int> x over P.Exactly(true) -> 42, _ -> 0 end; } pub fnc main(): int { return classify(5); }' E_PATTERN_TYPE
reject 'define enum P as Five -> on 5 Alias -> P.Five Exactly(int x) -> on x end fnc classify(int x): int { return match<int> x over P.Exactly(x) -> 42, _ -> 0 end; } pub fnc main(): int { return classify(5); }' E_PATTERN_TYPE
reject 'define enum P as Five -> on 5 Alias -> P.Five Exactly(int x) -> on x end fnc classify(int x): int { return match<int> x over P.Missing -> 42, _ -> 0 end; } pub fnc main(): int { return classify(5); }' E_PATTERN_NAME
reject 'define enum P as A -> P.B B -> P.A end fnc classify(int x): int { return match<int> x over P.A -> 42, _ -> 0 end; } pub fnc main(): int { return classify(5); }' E_PATTERN_NAME
reject 'define enum P as A -> P.A end fnc classify(int x): int { return match<int> x over P.A -> 42, _ -> 0 end; } pub fnc main(): int { return classify(5); }' E_PATTERN_NAME
reject 'define enum P as Five -> on 5 Alias -> P.Five Exactly(int x) -> on x end fnc classify(int x): int { return match<int> x over P.Five when false -> 42, _ -> 0 end; } pub fnc main(): int { return classify(5); }' E_UNSUPPORTED
reject 'define enum P as Five -> on 5 Alias -> P.Five Exactly(int x) -> on x end fnc classify(int x): int { return match<int> x over P.Five -> 42, in [5,7] -> 0, _ -> 0 end; } pub fnc main(): int { return classify(5); }' E_UNSUPPORTED
reject 'define enum P as Five -> on 5 Alias -> P.Five Exactly(int x) -> on x end fnc classify(bool x): int { return match<int> x over P.Five -> 42, _ -> 0 end; } pub fnc main(): int { return classify(true); }' E_TYPE
reject 'define enum P as Five -> on 5 Alias -> P.Five Exactly(int x) -> on x end fnc classify(int x): int { return match<int> x over P.Five -> 42, _ -> false end; } pub fnc main(): int { return classify(5); }' E_TYPE
test "$positive" = 55
test "$negative" = 63
# Exercise the exact 64-alternative limit, with signed endpoints and a miss.
pred=''
for n in $(seq 0 61) -9223372036854775808 9223372036854775807; do
  [[ -z "$pred" ]] || pred+=' || '
  pred+="v eq $n"
done
for n in 0 31 61 -9223372036854775808 9223372036854775807; do
  pass "const Pattern p = match |v| -> $pred; fnc classify(int v): int { return match<int> v over p -> 42, _ -> 0 end; } pub fnc main(): int { return classify($n); }"
done
pass "const Pattern p = match |v| -> $pred; fnc classify(int v): int { return match<int> v over p -> 0, _ -> 42 end; } pub fnc main(): int { return classify(4294967296); }"
reject "const Pattern p = match |v| -> $pred || v eq 62; pub fnc main(): int { return 42; }" E_SOURCE_LIMIT
reject "const Pattern p = match |v| -> ${pred% || *} || v eq 0; pub fnc main(): int { return 42; }" E_MATCH
pass 'define enum Sign as Negative -> on < 0 Zero -> on 0 Positive -> on > 0 end fnc classify(int x): int { return match<int> x over Sign.Negative -> 42, Sign.Zero -> 0, Sign.Positive -> 1 end; } pub fnc main(): int { return classify(-9223372036854775808); }'
pass 'define enum Sign as Negative -> on < 0 Zero -> on 0 Positive -> on > 0 end fnc classify(int x): int { return match<int> x over Sign.Negative -> 42, Sign.Zero -> 0, Sign.Positive -> 1 end; } pub fnc main(): int { return classify(-1); }'
pass 'define enum Sign as Negative -> on < 0 Zero -> on 0 Positive -> on > 0 end fnc classify(int x): int { return match<int> x over Sign.Negative -> 0, Sign.Zero -> 42, Sign.Positive -> 1 end; } pub fnc main(): int { return classify(0); }'
pass 'define enum Sign as Negative -> on < 0 Zero -> on 0 Positive -> on > 0 end fnc classify(int x): int { return match<int> x over Sign.Negative -> 0, Sign.Zero -> 1, Sign.Positive -> 42 end; } pub fnc main(): int { return classify(1); }'
pass 'define enum Sign as Negative -> on < 0 Zero -> on 0 Positive -> on > 0 end fnc classify(int x): int { return match<int> x over Sign.Negative -> 0, Sign.Zero -> 1, Sign.Positive -> 42 end; } pub fnc main(): int { return classify(9223372036854775807); }'
pass 'define enum Sign as Negative -> on < 0 Zero -> on 0 Positive -> on > 0 end fnc classify(int x): int { return match<int> x over Sign.Positive -> 42, Sign.Negative -> 0, Sign.Zero -> 1 end; } pub fnc main(): int { return classify(1); }'
pass 'define enum P as Left -> on <= 0 Right -> on >= 1 end fnc classify(int x): int { return match<int> x over P.Left -> 42, P.Right -> 0 end; } pub fnc main(): int { return classify(0); }'
pass 'define enum P as Small -> on 1..10 Alias -> P.Small end fnc classify(int x): int { return match<int> x over P.Alias -> 42, _ -> 0 end; } pub fnc main(): int { return classify(10); }'
pass 'define enum P as Small -> on 1..10 end fnc classify(int x): int { return match<int> x over P.Small -> 0, _ -> 42 end; } pub fnc main(): int { return classify(11); }'
pass 'define enum P as All -> on -9223372036854775808..9223372036854775807 end fnc classify(int x): int { return match<int> x over P.All -> 42 end; } pub fnc main(): int { return classify(0); }'
pass 'define enum P as High -> on > 4294967296 end fnc classify(int x): int { return match<int> x over P.High -> 42, _ -> 0 end; } pub fnc main(): int { return classify(4294967297); }'
pass 'define enum Sign as Negative -> on < 0 Zero -> on 0 Positive -> on > 0 end fnc poison(): int { loop { } } fnc classify(int x): int { return match<int> x over Sign.Negative -> poison(), Sign.Zero -> 42, Sign.Positive -> poison() end; } pub fnc main(): int { return classify(0); }' silent
reject 'define enum Sign as Negative -> on < 0 Zero -> on 0 Positive -> on > 0 end fnc classify(int x): int { return match<int> x over Sign.Negative -> (1 / 0), Sign.Zero -> 42, Sign.Positive -> (1 / 0) end; } pub fnc main(): int { return classify(0); }' E_UNSUPPORTED
reject 'define enum Sign as Negative -> on < 0 Zero -> on 0 Positive -> on > 0 end fnc classify(int x): int { return match<int> x over Sign.Negative -> 42, Sign.Positive -> 0 end; } pub fnc main(): int { return classify(5); }' E_MATCH
reject 'define enum Sign as Negative -> on < 0 Zero -> on 0 Positive -> on > 0 end fnc classify(int x): int { return match<int> x over Sign.Negative -> 42, Sign.Zero -> 42, Sign.Positive -> 42, _ -> 0 end; } pub fnc main(): int { return classify(5); }' E_MATCH
reject 'define enum P as A -> on <= 0 B -> on >= 0 end fnc classify(int x): int { return match<int> x over P.A -> 42, P.B -> 0 end; } pub fnc main(): int { return classify(5); }' E_MATCH
reject 'define enum P as A -> on 1..10 B -> on 5 end fnc classify(int x): int { return match<int> x over P.A -> 42, P.B -> 0, _ -> 1 end; } pub fnc main(): int { return classify(5); }' E_MATCH
reject 'define enum P as A -> on 10..1 end fnc classify(int x): int { return match<int> x over P.A -> 42, _ -> 0 end; } pub fnc main(): int { return classify(5); }' E_MATCH
reject 'define enum P as A -> on > 9223372036854775807 end fnc classify(int x): int { return match<int> x over P.A -> 42, _ -> 0 end; } pub fnc main(): int { return classify(5); }' E_MATCH
reject 'define enum P as A -> on < -9223372036854775808 end fnc classify(int x): int { return match<int> x over P.A -> 42, _ -> 0 end; } pub fnc main(): int { return classify(5); }' E_MATCH
reject 'define enum Sign as Negative -> on < 0 Zero -> on 0 Positive -> on > 0 end fnc classify(int x): int { return match<int> x over Sign.Negative -> 42, is int -> 0 end; } pub fnc main(): int { return classify(5); }' E_UNSUPPORTED
reject 'define enum Sign as Negative -> on < 0 Zero -> on 0 Positive -> on > 0 end fnc classify(int x): int { return match<int> x over Sign.Negative when false -> 42, _ -> 0 end; } pub fnc main(): int { return classify(5); }' E_UNSUPPORTED
reject 'define enum Sign as Negative -> on < 0 Zero -> on 0 Positive -> on > 0 end fnc classify(int x): int { return match<int> x over Sign.Negative -> false, Sign.Zero -> 42, Sign.Positive -> 42 end; } pub fnc main(): int { return classify(5); }' E_TYPE
reject 'define enum Sign as Negative -> on < 0 Zero -> on 0 Positive -> on > 0 end fnc classify(bool x): int { return match<int> x over Sign.Negative -> 42, Sign.Zero -> 42, Sign.Positive -> 42 end; } pub fnc main(): int { return classify(true); }' E_TYPE
reject 'define enum Sign as Negative -> on < 0 Zero -> on 0 Positive -> on > 0 end fnc classify(int x): int { return match<int> x over Sign.Negative -> 42, in [1,2] -> 0, _ -> 1 end; } pub fnc main(): int { return classify(5); }' E_UNSUPPORTED
pass 'define enum P as Exactly(int x) -> on x Between(int lo, int hi) -> on lo..hi Below(int limit) -> on < limit Above(int limit) -> on > limit AtMost(int limit) -> on <= limit AtLeast(int limit) -> on >= limit end fnc classify(int x): int { return match<int> x over P.Between(1,10) -> 42, _ -> 0 end; } pub fnc main(): int { return classify(10); }'
pass 'define enum P as Exactly(int x) -> on x Between(int lo, int hi) -> on lo..hi Below(int limit) -> on < limit Above(int limit) -> on > limit AtMost(int limit) -> on <= limit AtLeast(int limit) -> on >= limit end fnc classify(int x): int { return match<int> x over P.Between(1,10) -> 0, _ -> 42 end; } pub fnc main(): int { return classify(11); }'
pass 'define enum P as Exactly(int x) -> on x Between(int lo, int hi) -> on lo..hi Below(int limit) -> on < limit Above(int limit) -> on > limit AtMost(int limit) -> on <= limit AtLeast(int limit) -> on >= limit end fnc classify(int x): int { return match<int> x over P.Below(0) -> 42, P.Exactly(0) -> 0, P.Above(0) -> 1 end; } pub fnc main(): int { return classify(-9223372036854775808); }'
pass 'define enum P as Exactly(int x) -> on x Between(int lo, int hi) -> on lo..hi Below(int limit) -> on < limit Above(int limit) -> on > limit AtMost(int limit) -> on <= limit AtLeast(int limit) -> on >= limit end fnc classify(int x): int { return match<int> x over P.Below(0) -> 0, P.Exactly(0) -> 42, P.Above(0) -> 1 end; } pub fnc main(): int { return classify(0); }'
pass 'define enum P as Exactly(int x) -> on x Between(int lo, int hi) -> on lo..hi Below(int limit) -> on < limit Above(int limit) -> on > limit AtMost(int limit) -> on <= limit AtLeast(int limit) -> on >= limit end fnc classify(int x): int { return match<int> x over P.Below(0) -> 0, P.Exactly(0) -> 1, P.Above(0) -> 42 end; } pub fnc main(): int { return classify(9223372036854775807); }'
pass 'define enum P as Exactly(int x) -> on x Between(int lo, int hi) -> on lo..hi Below(int limit) -> on < limit Above(int limit) -> on > limit AtMost(int limit) -> on <= limit AtLeast(int limit) -> on >= limit end fnc classify(int x): int { return match<int> x over P.AtMost(4294967296) -> 0, P.AtLeast(4294967297) -> 42 end; } pub fnc main(): int { return classify(4294967297); }'
pass 'define enum P as Exactly(int x) -> on x Between(int lo, int hi) -> on lo..hi Below(int limit) -> on < limit Above(int limit) -> on > limit AtMost(int limit) -> on <= limit AtLeast(int limit) -> on >= limit end fnc classify(int x): int { return match<int> x over P.Between(-9223372036854775808,9223372036854775807) -> 42 end; } pub fnc main(): int { return classify(0); }'
pass 'define enum P as Exactly(int x) -> on x Between(int lo, int hi) -> on lo..hi Below(int limit) -> on < limit Above(int limit) -> on > limit AtMost(int limit) -> on <= limit AtLeast(int limit) -> on >= limit end fnc classify(int x): int { return match<int> x over P.Between(5,5) -> 42, _ -> 0 end; } pub fnc main(): int { return classify(5); }'
reject 'define enum P as Exactly(int x) -> on x Between(int lo, int hi) -> on lo..hi Below(int limit) -> on < limit Above(int limit) -> on > limit AtMost(int limit) -> on <= limit AtLeast(int limit) -> on >= limit end fnc classify(int x): int { return match<int> x over P.Between(10,1) -> 42, _ -> 0 end; } pub fnc main(): int { return classify(5); }' E_MATCH
reject 'define enum P as Exactly(int x) -> on x Between(int lo, int hi) -> on lo..hi Below(int limit) -> on < limit Above(int limit) -> on > limit AtMost(int limit) -> on <= limit AtLeast(int limit) -> on >= limit end fnc classify(int x): int { return match<int> x over P.Below(-9223372036854775808) -> 42, _ -> 0 end; } pub fnc main(): int { return classify(5); }' E_MATCH
reject 'define enum P as Exactly(int x) -> on x Between(int lo, int hi) -> on lo..hi Below(int limit) -> on < limit Above(int limit) -> on > limit AtMost(int limit) -> on <= limit AtLeast(int limit) -> on >= limit end fnc classify(int x): int { return match<int> x over P.Above(9223372036854775807) -> 42, _ -> 0 end; } pub fnc main(): int { return classify(5); }' E_MATCH
reject 'define enum P as Exactly(int x) -> on x Between(int lo, int hi) -> on lo..hi Below(int limit) -> on < limit Above(int limit) -> on > limit AtMost(int limit) -> on <= limit AtLeast(int limit) -> on >= limit end fnc classify(int x): int { return match<int> x over P.AtMost(0) -> 42, P.AtLeast(0) -> 0 end; } pub fnc main(): int { return classify(5); }' E_MATCH
reject 'define enum P as Exactly(int x) -> on x Between(int lo, int hi) -> on lo..hi Below(int limit) -> on < limit Above(int limit) -> on > limit AtMost(int limit) -> on <= limit AtLeast(int limit) -> on >= limit end fnc classify(int x): int { return match<int> x over P.Below(0) -> 42, P.Above(0) -> 0 end; } pub fnc main(): int { return classify(5); }' E_MATCH
reject 'define enum P as Exactly(int x) -> on x Between(int lo, int hi) -> on lo..hi Below(int limit) -> on < limit Above(int limit) -> on > limit AtMost(int limit) -> on <= limit AtLeast(int limit) -> on >= limit end fnc classify(int x): int { return match<int> x over P.Between(-9223372036854775808,9223372036854775807) -> 42, _ -> 0 end; } pub fnc main(): int { return classify(5); }' E_MATCH
reject 'define enum P as Exactly(int x) -> on x Between(int lo, int hi) -> on lo..hi Below(int limit) -> on < limit Above(int limit) -> on > limit AtMost(int limit) -> on <= limit AtLeast(int limit) -> on >= limit end fnc classify(int x): int { return match<int> x over P.Between(1) -> 42, _ -> 0 end; } pub fnc main(): int { return classify(5); }' E_
reject 'define enum P as Exactly(int x) -> on x Between(int lo, int hi) -> on lo..hi Below(int limit) -> on < limit Above(int limit) -> on > limit AtMost(int limit) -> on <= limit AtLeast(int limit) -> on >= limit end fnc classify(int x): int { return match<int> x over P.Between(1,2,3) -> 42, _ -> 0 end; } pub fnc main(): int { return classify(5); }' E_
reject 'define enum P as Exactly(int x) -> on x Between(int lo, int hi) -> on lo..hi Below(int limit) -> on < limit Above(int limit) -> on > limit AtMost(int limit) -> on <= limit AtLeast(int limit) -> on >= limit end fnc classify(int x): int { return match<int> x over P.Between(x,5) -> 42, _ -> 0 end; } pub fnc main(): int { return classify(5); }' E_
reject 'define enum P as Exactly(int x) -> on x Between(int lo, int hi) -> on lo..hi Below(int limit) -> on < limit Above(int limit) -> on > limit AtMost(int limit) -> on <= limit AtLeast(int limit) -> on >= limit end fnc classify(int x): int { return match<int> x over P.Between(true,5) -> 42, _ -> 0 end; } pub fnc main(): int { return classify(5); }' E_PATTERN_TYPE
reject 'define enum P as Exactly(int x) -> on x Between(int lo, int hi) -> on lo..hi Below(int limit) -> on < limit Above(int limit) -> on > limit AtMost(int limit) -> on <= limit AtLeast(int limit) -> on >= limit end fnc classify(int x): int { return match<int> x over P.Between(1,9223372036854775808) -> 42, _ -> 0 end; } pub fnc main(): int { return classify(5); }' E_
reject 'define enum P as A(int x,int x) -> on x..x end fnc classify(int x): int { return match<int> x over P.A(5,7) -> 42, _ -> 0 end; } pub fnc main(): int { return classify(5); }' E_PATTERN_NAME
reject 'define enum P as A(int x,int y) -> on y..x end fnc classify(int x): int { return match<int> x over P.A(5,7) -> 42, _ -> 0 end; } pub fnc main(): int { return classify(5); }' E_
reject 'define enum P as A(int x) -> on x B -> P.A end fnc classify(int x): int { return match<int> x over P.A -> 42, _ -> 0 end; } pub fnc main(): int { return classify(5); }' E_
test "$positive" = 82
test "$negative" = 94
echo "INT_MEMBERSHIP_NATIVE_GUEST_PASS positive=$positive negative=$negative"

# Allocation-free scalar AOT profile: check both accepted spellings using the
# actual freestanding compiler + no-alloc effect checker. Inspect native
# relocatable object for unresolved dependencies; execute optimized ELF.
for form in do braced; do
  if [[ "$form" == do ]]; then
    printf '%s\n' 'fnc classify(int v): int { do switch v over case 7, 8: return 42; case -1: return 17; default: return 23; end; } pub fnc main(): int { return classify(8); }' > "$work/strict.atto"
  else
    printf '%s\n' 'fnc classify(int v): int { switch v over { case 7, 8: return 42; case -1: return 17; default: return 23; } } pub fnc main(): int { return classify(8); }' > "$work/strict.atto"
  fi
  "$compiler" "$work/strict.atto" -o "$work/strict.ll" --emit-llvm --freestanding-core --effect-check=no-alloc
  clang -x ir -O0 -c -o "$work/strict.o" "$work/strict.ll"
  test -z "$(nm -u "$work/strict.o")"
  clang -x ir -O2 -o "$work/strict" "$work/strict.ll"
  set +e
  timeout 15s "$work/strict"
  strict_status=$?
  set -e
  test "$strict_status" = 42
  echo "SCALAR_SWITCH_NO_ALLOC_AOT form=$form undefined_symbols=0 return=$strict_status"
done

# Predicate priority is part of the no-alloc AOT profile too.
printf '%s\n' 'fnc classify(int v): int { do switch v over case v >= 5: return 42; case 7, 8: return 0; default: return 0; end; } pub fnc main(): int { return classify(7); }' > "$work/strict-predicate.atto"
"$compiler" "$work/strict-predicate.atto" -o "$work/strict-predicate.ll" --emit-llvm --freestanding-core --effect-check=no-alloc
clang -x ir -O0 -c -o "$work/strict-predicate.o" "$work/strict-predicate.ll"
test -z "$(nm -u "$work/strict-predicate.o")"
clang -x ir -O2 -o "$work/strict-predicate" "$work/strict-predicate.ll"
set +e
timeout 15s "$work/strict-predicate"
strict_status=$?
set -e
test "$strict_status" = 42
echo "SCALAR_SWITCH_PREDICATE_NO_ALLOC_AOT undefined_symbols=0 return=$strict_status"

# Direct indexed Pattern allocation-free native qualification.
printf '%s\n' 'const Pattern[] ps = [on 1,on 4294967297]; fnc classify(int x): int { return match<int> x over ps[0] -> 0, ps[1] -> 42, _ -> 0 end; } pub fnc main(): int { return classify(4294967297); }' > "$work/strict-pattern.atto"
"$compiler" "$work/strict-pattern.atto" -o "$work/strict-pattern.ll" --emit-llvm --freestanding-core --effect-check=no-alloc
clang -x ir -O0 -c -o "$work/strict-pattern.o" "$work/strict-pattern.ll"
test -z "$(nm -u "$work/strict-pattern.o")"
clang -x ir -O2 -o "$work/strict-pattern" "$work/strict-pattern.ll"
set +e
timeout 15s "$work/strict-pattern"
strict_status=$?
set -e
test "$strict_status" = 42
echo "INDEXED_PATTERN_NO_ALLOC_AOT undefined_symbols=0 return=$strict_status"

# Verify the new matcher descriptor itself in the strict allocation-free profile.
printf '%s\n' 'const Pattern p = match |x| -> x eq 5 || x eq 4294967301; fnc classify(int x): int { return match<int> x over p -> 42, _ -> 0 end; } pub fnc main(): int { return classify(4294967301); }' > "$work/strict-matcher.atto"
"$compiler" "$work/strict-matcher.atto" -o "$work/strict-matcher.ll" --emit-llvm --freestanding-core --effect-check=no-alloc
clang -x ir -O0 -c -o "$work/strict-matcher.o" "$work/strict-matcher.ll"
test -z "$(nm -u "$work/strict-matcher.o")"
clang -x ir -O2 -o "$work/strict-matcher" "$work/strict-matcher.ll"
set +e
timeout 15s "$work/strict-matcher"
strict_status=$?
set -e
test "$strict_status" = 42
echo "CLOSED_MATCHER_NO_ALLOC_AOT undefined_symbols=0 return=$strict_status"

# Named pattern exact i64 strict AOT qualification.
printf '%s\n' 'define enum P as Five -> on 5 Alias -> P.Five Exactly(int x) -> on x end fnc classify(int x): int { return match<int> x over P.Exactly(1) -> 0, P.Exactly(4294967297) -> 42, _ -> 0 end; } pub fnc main(): int { return classify(4294967297); }' > "$work/named-pattern.atto"
"$compiler" "$work/named-pattern.atto" -o "$work/named-pattern.ll" --emit-llvm --freestanding-core --effect-check=no-alloc
clang -x ir -O0 -c -o "$work/named-pattern.o" "$work/named-pattern.ll"
test -z "$(nm -u "$work/named-pattern.o")"
clang -x ir -O2 -o "$work/named-pattern" "$work/named-pattern.ll"
set +e
timeout 15s "$work/named-pattern"
status=$?
set -e
test "$status" = 42
echo "NAMED_PATTERN_NO_ALLOC_AOT undefined_symbols=0 return=$status"

# Complete named range partition: strict allocation-free native check.
printf '%s\n' 'define enum Sign as Negative -> on < 0 Zero -> on 0 Positive -> on > 0 end fnc classify(int x): int { return match<int> x over Sign.Negative -> 42, Sign.Zero -> 0, Sign.Positive -> 1 end; } pub fnc main(): int { return classify(-9223372036854775808); }' > "$work/named-range.atto"
"$compiler" "$work/named-range.atto" -o "$work/named-range.ll" --emit-llvm --freestanding-core --effect-check=no-alloc
clang -x ir -O0 -c -o "$work/named-range.o" "$work/named-range.ll"
test -z "$(nm -u "$work/named-range.o")"
clang -x ir -O2 -o "$work/named-range" "$work/named-range.ll"
set +e
timeout 15s "$work/named-range"
status=$?
set -e
test "$status" = 42
echo "NAMED_RANGE_NO_ALLOC_AOT undefined_symbols=0 return=$status"

# Complete named range partition: strict allocation-free native check.
printf '%s\n' 'define enum P as Exactly(int x) -> on x Between(int lo, int hi) -> on lo..hi Below(int limit) -> on < limit Above(int limit) -> on > limit AtMost(int limit) -> on <= limit AtLeast(int limit) -> on >= limit end fnc classify(int x): int { return match<int> x over P.AtMost(4294967296) -> 0, P.AtLeast(4294967297) -> 42 end; } pub fnc main(): int { return classify(4294967297); }' > "$work/parameter-range.atto"
"$compiler" "$work/parameter-range.atto" -o "$work/parameter-range.ll" --emit-llvm --freestanding-core --effect-check=no-alloc
clang -x ir -O0 -c -o "$work/parameter-range.o" "$work/parameter-range.ll"
test -z "$(nm -u "$work/parameter-range.o")"
clang -x ir -O2 -o "$work/parameter-range" "$work/parameter-range.ll"
set +e
timeout 15s "$work/parameter-range"
status=$?
set -e
test "$status" = 42
echo "PARAMETER_RANGE_NO_ALLOC_AOT undefined_symbols=0 return=$status"
