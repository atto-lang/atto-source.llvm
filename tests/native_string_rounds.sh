#!/usr/bin/env bash
# The string region holds 65,536 strings. Loops free the ones that each round
# made, so a loop may create more, also while the output still waits to be
# written. A program that really holds more must stop with a message.
set -euo pipefail
export LC_ALL=C
if [[ $# -ne 2 ]]; then
  echo "usage: $0 <oreslang-llvmc> <clang>" >&2
  exit 2
fi
compiler="$1"
clang="$2"
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
tmp="$(mktemp -d "${TMPDIR:-/tmp}/atto-string-rounds.XXXXXX")"
trap 'rm -rf "$tmp"' EXIT
ulimit -c 0

units=(NativeStringRegion NativeRecordRegion NativeIntArrayRegion NativeOwnedNominalSum NativeStringSplit)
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
passes() { # <name> <expected output, or its cksum after "cksum ">
  local name="$1" mode status shown
  build "$name"
  for mode in O0 O2 asan; do
    status=0
    "$tmp/$name/$mode" >"$tmp/$name/out" 2>"$tmp/$name/err" || status=$?
    if [[ "$2" == cksum\ * ]]; then shown="cksum $(cksum <"$tmp/$name/out")"; else shown="$(cat "$tmp/$name/out")"; fi
    [[ $status -eq 0 && ! -s "$tmp/$name/err" && "$shown" == "$2" ]] ||
      fail "$name $mode: exit $status, '${shown:0:300}' instead of '$2', $(head -c 300 "$tmp/$name/err")"
  done
}
stops() { # <name> <last line printed> <reason>
  local name="$1" mode status
  build "$name"
  for mode in O0 O2; do
    status=0
    { "$tmp/$name/$mode" >"$tmp/$name/out" 2>"$tmp/$name/err"; } 2>/dev/null || status=$?
    [[ $status -eq 134 && "$(tail -n 1 "$tmp/$name/out")" == "$2" ]] ||
      fail "$name $mode: exit $status, last line '$(tail -n 1 "$tmp/$name/out")' instead of '$2'"
    [[ "$(cat "$tmp/$name/err")" == "atto: stopped: $3" ]] ||
      fail "$name $mode: wrong message: $(head -c 300 "$tmp/$name/err")"
  done
}

pids=()
numbered="cksum $(seq 0 99999 | sed 's/^/row /' | cksum)"
passes printed "$numbered" <<'EOF' & pids+=($!)
fnc label(int i): string { return "row " + i.to_string(); }
pub fnc main(): int {
    for (let int i = 0; i < 100000; set i <- i + 1) { stdio.println(label(i)); }
    return 0;
}
EOF
# No output at all: then a literal also takes a place each time.
passes quiet "" <<'EOF' & pids+=($!)
pub fnc main(): int {
    let int n = 0;
    for (let int i = 0; i < 100000; set i <- i + 1) {
        val string s = "a-b".replace_literal("-", i.to_string());
        set n <- n + s.length;
    }
    if (n == 688890) { return 0; }
    return 1;
}
EOF
# Text above the size that the output queue copies: 5,120 digits and a number.
digits="$(printf '0123456789%.0s' $(seq 512))"
passes large "cksum $(for i in $(seq 0 2999); do echo "$digits$i"; done | cksum)" <<'EOF' & pids+=($!)
pub fnc main(): int {
    let string big = "0123456789";
    for (let int k = 0; k < 9; set k <- k + 1) { set big <- big + big; }
    for (let int i = 0; i < 3000; set i <- i + 1) { stdio.println(big + i.to_string()); }
    return 0;
}
EOF
# Two variables swap and share their text, also in a nested and a called loop.
passes moves "first
n99990
o299:389
o299" <<'EOF' & pids+=($!)
fnc inner(string outer): string {
    let string best = outer + "/";
    for (let int j = 0; j < 400; set j <- j + 1) {
        if (j == 7) { continue; }
        if (j == 390) { break; }
        set best <- outer + ":" + j.to_string();
    }
    return best;
}
pub fnc main(): int {
    let string a = "first";
    let string b = "second";
    for (let int i = 0; i < 100000; set i <- i + 1) {
        val string t = a;
        set a <- b + "";
        set b <- t + "";
        if (i == 99990) { set a <- "n" + i.to_string(); }
    }
    stdio.println(a);
    stdio.println(b);
    let string outer = "";
    let string last = "";
    for (let int i = 0; i < 300; set i <- i + 1) {
        set outer <- "o" + i.to_string();
        set last <- inner(outer);
    }
    stdio.println(last);
    stdio.println(outer);
    return 0;
}
EOF
# A literal that is first used in a late round keeps its shared place.
passes literals "other late literal90000
late literal
late literal
other " <<'EOF' & pids+=($!)
pub fnc main(): int {
    let string kept = "none";
    for (let int i = 0; i < 100000; set i <- i + 1) {
        val string n = i.to_string();
        if (i == 70000) { set kept <- "late literal"; }
        if (i == 90000) { stdio.println("other " + kept + n); }
        if (i == 90001) { stdio.println(kept); }
    }
    stdio.println(kept);
    stdio.println("other ");
    return 0;
}
EOF
# Text inside an Option or a class value goes with it, or is taken out of it.
passes records "588890
v99999" <<'EOF' & pids+=($!)
define class Item as pub val string name; pub val int n; end
fnc find(int i): Option<string> { if (i < 0) { return None; } return Some("v" + i.to_string()); }
pub fnc main(): int {
    let int total = 0;
    let string last = "";
    for (let int i = 0; i < 100000; set i <- i + 1) {
        val Item item = new Item("x" + i.to_string(), i);
        set total <- total + item.name.length;
        set last <- find(i).unwrap();
    }
    stdio.println(total);
    stdio.println(last);
    return 0;
}
EOF
# Text in a value inside another value: dropped, taken out, or kept with it.
passes nested-text "588890
v99999
none99997" <<'EOF' & pids+=($!)
fnc find(int i): Result<Option<string>, string> {
    if (i < 0) { return Err("e" + i.to_string()); }
    if (Integer.rem(i, 3) == 1) { return Ok(None); }
    return Ok(Some("v" + i.to_string()));
}
pub fnc main(): int {
    let int total = 0;
    let string last = "";
    let string none = "";
    for (let int i = 0; i < 100000; set i <- i + 1) {
        val Option<string> found = find(i).unwrap();
        val string junk = "j" + i.to_string();
        set total <- total + junk.length;
        if (found.is_none()) { set none <- "none" + i.to_string(); } else { set last <- found.unwrap(); }
    }
    stdio.println(total);
    stdio.println(last);
    stdio.println(none);
    return 0;
}
EOF
passes nested-text-kept "v19 v2999 v20 v2998 junk2999" <<'EOF' & pids+=($!)
fnc find(int i): Result<Option<string>, string> { return Ok(Some("v" + i.to_string())); }
pub fnc main(): int {
    let Option<string> first = None;
    let Option<string> last = None;
    let Result<Option<string>, string> outer = Ok(None);
    let Result<Option<string>, string> late = Ok(None);
    let string junk = "";
    for (let int i = 0; i < 3000; set i <- i + 1) {
        val Result<Option<string>, string> r = find(i);
        if (i == 19) { set first <- r.unwrap(); }
        set last <- r.unwrap();
        set junk <- "junk" + i.to_string();
    }
    for (let int i = 0; i < 2999; set i <- i + 1) {
        if (i == 20) { set outer <- find(i); }
        set late <- find(i);
        val string more = "more" + i.to_string();
    }
    stdio.println(first.unwrap(), " ", last.unwrap(), " ", outer.unwrap().unwrap(), " ", late.unwrap().unwrap(), " ", junk);
    return 0;
}
EOF
# An object and an array that are older than the loop keep what it puts there.
passes older "b999
afterb999
f999
m999
e999
a0
a999!
p5,p6" <<'EOF' & pids+=($!)
define class Held as
    pub let string name;
    pub mtd set(mut self, int i): void { self.name = "m" + i.to_string(); }
end
fnc rename(borrow mut Held held, string start, int i): void { held.name = start + i.to_string(); }
pub fnc main(): int {
    let mut Held field = new Held("start");
    let mut Held lent = new Held("start");
    let mut Held method = new Held("start");
    val Array<Held> all = new Array<Held>();
    all.add(new Held("start"));
    val Array<string> xs = new Array<string>();
    let Option<string> kept = None;
    for (let int i = 0; i < 1000; set i <- i + 1) { field.name = "b" + i.to_string(); val string junk = "junk" + i.to_string(); }
    for (let int i = 0; i < 1000; set i <- i + 1) { rename(borrow! mut lent, "f", i); val string junk = "junk" + i.to_string(); }
    for (let int i = 0; i < 1000; set i <- i + 1) { method.set(i); val string junk = "junk" + i.to_string(); }
    for (let int i = 0; i < 1000; set i <- i + 1) { rename(borrow! mut all[0], "e", i); val string junk = "junk" + i.to_string(); }
    for (let int i = 0; i < 1000; set i <- i + 1) { xs.add("a" + i.to_string()); val string junk = "junk" + i.to_string(); }
    for (let int i = 0; i < 1000; set i <- i + 1) {
        if (i == 5) { set kept <- Some("p" + i.to_string() + ",p6"); }
        val string junk = "junk" + i.to_string();
    }
    val string after = "after" + field.name;
    stdio.println(field.name);
    stdio.println(after);
    stdio.println(lent.name);
    stdio.println(method.name);
    stdio.println(all.get(0).name);
    stdio.println(xs.get(0));
    stdio.println(xs.get(999) + "!");
    stdio.println(kept.unwrap());
    return 0;
}
EOF
stops held-in-array "9000" "more than 65536 strings in memory" <<'EOF' & pids+=($!)
pub fnc main(): int {
    val Array<string> xs = new Array<string>();
    for (let int i = 0; i < 70000; set i <- i + 1) {
        xs.add(i.to_string());
        if (i == 9000) { stdio.println(i); }
    }
    return 0;
}
EOF
stops too-large "33554432" "more than 64 MiB of text in memory" <<'EOF' & pids+=($!)
pub fnc main(): int {
    let string big = "0123456789abcdef";
    for (let int k = 0; k < 30; set k <- k + 1) {
        set big <- big + big;
        stdio.println(big.length);
    }
    return 0;
}
EOF
failed=0
for pid in "${pids[@]}"; do wait "$pid" || failed=1; done
[[ $failed -eq 0 ]] || fail "string rounds: a program failed"
echo "string rounds: loops free their text, and full programs stop with a message"
