#!/bin/sh
set -eu
root=$(CDPATH='' cd "$(dirname "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
adapter=$1
positive() {
    timeout 90 "$adapter" "$1" >"$tmp/out" 2>"$tmp/events" || { cat "$tmp/events" >&2; exit 1; }
    printf '%s' "$2" | cmp - "$tmp/out"
    { echo 'ready Serial'; for i in $(seq "$3"); do echo sent; echo output; done; echo done; } | cmp - "$tmp/events"
}
negative() {
    sed "$1" "$root/counter.atto" >"$tmp/bad.atto"
    rc=0
    timeout 90 "$adapter" "$tmp/bad.atto" >"$tmp/out" 2>"$tmp/events" || rc=$?
    test "$rc" = 1
    test ! -s "$tmp/out"
    test -s "$tmp/events"
    if grep -Eq '^(ready |sent$|output$|done$)' "$tmp/events"; then exit 1; fi
    if test "$#" = 2; then grep -F "$2" "$tmp/events" >/dev/null; fi
}
positive "$root/counter.atto" 742 2
sed 's/count: 3/count: 9/;s/send(4)/send(0)/;s/send(35)/send(2)/' "$root/counter.atto" >"$tmp/change.atto"
positive "$tmp/change.atto" 911 2
sed '/  stop! worker;/i\  worker.send(8); val third = (await worker.outputs.next()).value.unwrap(); stdio.stdout.write(third.value);' "$root/counter.atto" >"$tmp/three.atto"
positive "$tmp/three.atto" 74250 3
negative 's/ under workers//' E_SUPERVISOR_REQUIRED
negative 's/send(35)/send(9223372036854775801)/' E_OVERFLOW
negative 's/define serial/define/'
negative 's/second.value/first.value/'
negative 's/s.count =/other.count =/'
negative '/  stop! worker;/d'
negative '/worker.send(35)/i\  stop! worker;'
echo 'Serial counter passed 3 executions and 7 rejections'
