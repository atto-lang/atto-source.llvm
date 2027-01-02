#!/usr/bin/env bash
# The record region holds 65,536 Option, Result and class values. Loops free
# what each round made, so a loop may create more. A program that really holds
# more must stop with a message, not run on with values that read as zero.
set -euo pipefail
export LC_ALL=C
if [[ $# -ne 2 ]]; then
  echo "usage: $0 <oreslang-llvmc> <clang>" >&2
  exit 2
fi
compiler="$1"
clang="$2"
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
tmp="$(mktemp -d "${TMPDIR:-/tmp}/atto-record-rounds.XXXXXX")"
trap 'rm -rf "$tmp"' EXIT
ulimit -c 0

units=(NativeStringRegion NativeRecordRegion NativeIntArrayRegion NativeOwnedNominalSum)
sanitize=(-fsanitize=address,undefined -fno-sanitize-recover=all)
for unit in "${units[@]}"; do
  source="$root/src/main/cpp/oreslang/runtime/$unit.c"
  "$clang" -O2 -std=c11 -I "$root/src/main/cpp" -c "$source" -o "$tmp/$unit.o" &
  "$clang" -O1 "${sanitize[@]}" -std=c11 -I "$root/src/main/cpp" -c "$source" -o "$tmp/$unit.asan.o" &
done
wait

fail() { echo "$1" >&2; exit 1; }
build() { # <name>, with the program on standard input
  local dir="$tmp/$1" objects=("${units[@]/#/$tmp/}")
  mkdir "$dir"
  cat >"$dir/main.atto"
  "$compiler" --target=host "$dir/main.atto" >"$dir/main.ll" || fail "$1: does not compile"
  "$clang" -O0 -w -x ir "$dir/main.ll" -x none "${objects[@]/%/.o}" -pthread -o "$dir/O0"
  "$clang" -O2 -w -x ir "$dir/main.ll" -x none "${objects[@]/%/.o}" -pthread -o "$dir/O2"
  "$clang" -O1 "${sanitize[@]}" -w -x ir "$dir/main.ll" -x none "${objects[@]/%/.asan.o}" -pthread -o "$dir/asan"
}
passes() { # <name> <expected output>
  local name="$1" mode status
  build "$name"
  for mode in O0 O2 asan; do
    status=0
    "$tmp/$name/$mode" >"$tmp/$name/out" 2>"$tmp/$name/err" || status=$?
    [[ $status -eq 0 && ! -s "$tmp/$name/err" && "$(cat "$tmp/$name/out")" == "$2" ]] ||
      fail "$name $mode: exit $status, '$(head -c 300 "$tmp/$name/out")' instead of '$2', $(head -c 300 "$tmp/$name/err")"
  done
}
stops() { # <name> <last line printed>
  local name="$1" mode status
  build "$name"
  for mode in O0 O2; do
    status=0
    { "$tmp/$name/$mode" >"$tmp/$name/out" 2>"$tmp/$name/err"; } 2>/dev/null || status=$?
    [[ $status -eq 134 && "$(tail -n 1 "$tmp/$name/out")" == "$2" ]] ||
      fail "$name $mode: exit $status, last line '$(tail -n 1 "$tmp/$name/out")' instead of '$2'"
    [[ "$(cat "$tmp/$name/err")" == "atto: stopped: more than 65536 Option, Result or class values in memory" ]] ||
      fail "$name $mode: wrong message: $(head -c 300 "$tmp/$name/err")"
  done
}

pids=()
for count in 65535 65536 100000; do
  passes "option-$count" "$((count - 1))" <<EOF & pids+=($!)
fnc noisy(int n): int { return n; }
pub fnc main(): int {
    let Option<int> last = None;
    for (let int i = 0; i < $count; set i <- i + 1) { set last <- Some(noisy(i)); }
    stdio.println(last.unwrap());
    return 0;
}
EOF
done
# Two slots swap, share and replace records, also in a nested and a called loop.
passes moves "2686412 199972 2 33" <<'EOF' & pids+=($!)
fnc pick(Option<int> a, Option<int> b, bool left): Option<int> { if left do return a; fi return b; }
fnc inner(int n): Option<int> {
    let Option<int> best = None;
    for (let int i = 0; i < 5; set i <- i + 1) { if i == Integer.rem(n, 5) do set best <- Some(n * 10 + i); fi }
    return best;
}
pub fnc main(): int {
    let Option<int> a = Some(1);
    let Option<int> b = Some(2);
    let Option<int> c = None;
    let int sum = 0;
    for (let int i = 0; i < 20000; set i <- i + 1) {
        let Option<int> t = a;
        set a <- b;
        set b <- t;
        set c <- pick(a, b, Integer.rem(i, 3) == 0);
        if Integer.rem(i, 4) == 1 do set a <- inner(i); fi
        if Integer.rem(i, 9) == 2 do set b <- pick(inner(i), c, Integer.rem(i, 2) == 0); fi
        let Option<int> d = a;
        for (let int k = 0; k < 4; set k <- k + 1) {
            if k == 2 do set d <- b; fi
            if k == 3 do set c <- inner(k); fi
            set sum <- sum + d.unwrap();
        }
        set sum <- sum + a.unwrap() * 3 + b.unwrap() * 5 + c.unwrap() * 7;
        if sum > 1000000000 do set sum <- Integer.rem(sum, 1000003); fi
    }
    stdio.println(sum, " ", a.unwrap(), " ", b.unwrap(), " ", c.unwrap());
    return 0;
}
EOF
# Results, text, loans, continue and break.
passes results "8333456669 99998 40 true" <<'EOF' & pids+=($!)
fnc find(int n): Option<int> { if Integer.rem(n, 3) == 0 do return None; fi return Some(n); }
fnc show(Option<int> o): int { return o.unwrap_or(1); }
fnc peek(borrow Option<int> o): int { return o.unwrap_or(1); }
pub fnc main(): int {
    let int sum = 0;
    let Option<int> keep = None;
    let Option<int> first = Some(-7);
    let Result<String,int> res = Err(1);
    for (let int i = 0; i < 100000; set i <- i + 1) {
        let Option<int> r = find(i);
        if r.is_some() do set keep <- r; fi
        if i == 40 do set first <- r; fi
        set sum <- sum + show(r) + peek(borrow! keep);
        if Integer.rem(i, 5) == 0 do continue; fi
        set res <- Integer.rem(i, 7) == 3 ? Ok("x") : Err(i);
        let int j = 0;
        while j < 3 do
            set j <- j + 1;
            set sum <- sum + find(j).unwrap_or(0);
            if j == 2 do break; fi
        done
    }
    stdio.println(sum, " ", keep.unwrap_or(-5), " ", first.unwrap(), " ", res.is_err());
    return 0;
}
EOF
# A class value used to read as zero after the limit.
passes class-values "10000000000" <<'EOF' & pids+=($!)
define class Pair as pub val int a; pub val Option<int> b; end
fnc touch(): void { return; }
fnc make(int n): Pair { touch(); return new Pair(n, Some(n + 1)); }
pub fnc main(): int {
    let int sum = 0;
    for (let int i = 0; i < 100000; set i <- i + 1) { val Pair p = make(i); set sum <- sum + p.a + p.b.unwrap(); }
    stdio.println(sum);
    return 0;
}
EOF
passes owned-payloads "2450035000" <<'EOF' & pids+=($!)
define class Parcel as pub val int a; end
fnc made(int n): int { val Option<Parcel> q = Some(new Parcel(n)); if q.is_none() do return 0; fi return 1; }
fnc taken(int n): int { val Option<Parcel> q = Some(new Parcel(n)); val Parcel u = q.unwrap(); return u.a; }
pub fnc main(): int {
    let int sum = 0;
    for (let int i = 0; i < 70000; set i <- i + 1) { set sum <- sum + made(i) + taken(i); }
    stdio.println(sum);
    return 0;
}
EOF
# One value inside another. Each round drops both records.
passes nested-dropped "4999950000 33334" <<'EOF' & pids+=($!)
fnc look(int n): Result<Option<int>, String> {
    if Integer.rem(n, 3) == 0 do return Ok(None); fi
    return Ok(Some(n));
}
pub fnc main(): int {
    let int sum = 0;
    let int none = 0;
    for (let int i = 0; i < 100000; set i <- i + 1) {
        val Option<int> found = look(i).unwrap();
        if found.is_none() do set none <- none + 1; set sum <- sum + i; else set sum <- sum + found.unwrap(); fi
    }
    stdio.println(sum, " ", none);
    return 0;
}
EOF
# A value taken out of another one outlives its round, so its record must stay.
passes nested-kept "19 199990000 19999" <<'EOF' & pids+=($!)
fnc look(int n): Result<Option<int>, String> { return Ok(Some(n)); }
pub fnc main(): int {
    let Option<int> first = None;
    let Option<int> last = None;
    let int sum = 0;
    for (let int i = 0; i < 20000; set i <- i + 1) {
        val Result<Option<int>, String> r = look(i);
        if i == 19 do set first <- r.unwrap(); fi
        set last <- r.unwrap();
        set sum <- sum + last.unwrap();
    }
    stdio.println(first.unwrap(), " ", sum, " ", last.unwrap());
    return 0;
}
EOF
# An outer value that outlives its round still holds the inner record, so the
# loop keeps everything: right values below the limit, the message above it.
passes nested-outer-kept "19 19999 true" <<'EOF' & pids+=($!)
fnc look(int n): Result<Option<int>, String> { return Ok(Some(n)); }
pub fnc main(): int {
    let Result<Option<int>, String> first = Err("none");
    let Result<Option<int>, String> last = Ok(None);
    val bool empty = last.unwrap().is_none();
    for (let int i = 0; i < 20000; set i <- i + 1) {
        if i == 19 do set first <- look(i); fi
        set last <- look(i);
    }
    stdio.println(first.unwrap().unwrap(), " ", last.unwrap().unwrap(), " ", empty);
    return 0;
}
EOF
stops nested-outer-limit 32766 <<'EOF' & pids+=($!)
fnc look(int n): Result<Option<int>, String> { return Ok(Some(n)); }
pub fnc main(): int {
    let Result<Option<int>, String> last = Ok(None);
    for (let int i = 0; i < 70000; set i <- i + 1) { set last <- look(i); stdio.println(i); }
    stdio.println(last.unwrap().unwrap());
    return 0;
}
EOF
# The array keeps every record, so nothing may be freed here.
passes array-elements "2450000" <<'EOF' & pids+=($!)
define class Item as pub val int a; end
fnc touch(): void { return; }
fnc even(int n): Option<int> { if Integer.rem(n, 2) == 0 do return Some(n); fi return None; }
pub fnc main(): int {
    touch();
    let int sum = 0;
    val Array<Item> xs = new Array<Item>();
    for (let int i = 0; i < 100; set i <- i + 1) { xs.add(new Item(i)); }
    for (let int k = 0; k < 1000; set k <- k + 1) {
        for (let int i = 0; i < 100; set i <- i + 1) { val Item x = xs.get(i); set sum <- sum + even(x.a).unwrap_or(0); }
    }
    stdio.println(sum);
    return 0;
}
EOF
stops held-in-array 65535 <<'EOF' & pids+=($!)
define class Item as pub val int a; end
fnc touch(): void { return; }
pub fnc main(): int {
    touch();
    val Array<Item> xs = new Array<Item>();
    for (let int i = 0; i < 70000; set i <- i + 1) { xs.add(new Item(i)); stdio.println(i); }
    return 0;
}
EOF
# On Linux, a public function named stderr would replace the variable that the
# runtime prints this message with, and the program would crash instead.
stops own-function-named-stderr 65535 <<'EOF' & pids+=($!)
define class Item as pub val int a; end
fnc stderr(int n): int { return n; }
pub fnc main(): int {
    val Array<Item> xs = new Array<Item>();
    for (let int i = 0; i < 70000; set i <- i + 1) { xs.add(new Item(stderr(i))); stdio.println(i); }
    return 0;
}
EOF
failed=0
for pid in "${pids[@]}"; do wait "$pid" || failed=1; done
[[ $failed -eq 0 ]] || fail "record rounds: a program failed"
echo "record rounds: 65535, 65536 and 100000 options, kept values, results, classes, owned payloads, nested values and arrays passed at O0/O2 and under ASan/UBSan; a full region stops with a message"
