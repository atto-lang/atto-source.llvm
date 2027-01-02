#!/bin/sh
# Pass a trusted adapter executable accepting one absolute .atto source path.
set -eu
export ATTO_WORKERS_MAX_CHILDREN=2
test "$#" -eq 1
root=$(CDPATH='' cd "$(dirname "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
positive() {
    timeout 90 "$1" "$2" > "$tmp/out" 2> "$tmp/events" || { cat "$tmp/events" >&2; exit 1; }
    printf '%s' "$3" | cmp - "$tmp/out"
    if [ "${5:-1}" = 2 ]; then
        printf 'ready %s\nready %s\nsent\nsent\noutput\ndone\ndone\n' "$4" "$4" | cmp - "$tmp/events"
    else
        printf 'ready %s\nsent\noutput\ndone\n' "$4" | cmp - "$tmp/events"
    fi
}
negative() {
    rc=0
    timeout 90 "$1" "$2" > "$tmp/out" 2> "$tmp/error" || rc=$?
    test "$rc" -eq 1
    test ! -s "$tmp/out"
    grep -F "$3" "$tmp/error" >/dev/null
    if grep -Eq '^(ready |sent$|output$|done$)' "$tmp/error"; then exit 1; fi
}
positive "$1" "$root/ordinary.atto" 42 Concurrent
positive "$1" "$root/serial.atto" 42 Serial
sed 's/41/70/;s/+ 1/+ 13/' "$root/ordinary.atto" > "$tmp/changed.atto"
positive "$1" "$tmp/changed.atto" 83 Concurrent
sed 's/ under workers//' "$root/ordinary.atto" > "$tmp/orphan.atto"
negative "$1" "$tmp/orphan.atto" E_SUPERVISOR_REQUIRED
sed 's/41/9223372036854775807/' "$root/serial.atto" > "$tmp/overflow.atto"
negative "$1" "$tmp/overflow.atto" E_OVERFLOW
positive "$1" "$root/siblings.atto" 42 Concurrent 2
sed 's/define actor/define serial actor/;s/+ 7/+ 9/' "$root/siblings.atto" > "$tmp/chain.atto"
positive "$1" "$tmp/chain.atto" 46 Serial 2
sed 's/ with { supervisor = workers; }//' "$root/siblings.atto" > "$tmp/missing.atto"
negative "$1" "$tmp/missing.atto" E_SUPERVISOR_REQUIRED
sed 's/second.send(intermediate.value)/second.send(result.value)/' "$root/siblings.atto" > "$tmp/forward.atto"
negative "$1" "$tmp/forward.atto" E_REPLY_BINDING
sed 's/28/9223372036854775800/' "$root/siblings.atto" > "$tmp/late.atto"
negative "$1" "$tmp/late.atto" E_OVERFLOW
echo 'Supervised lifecycle profile passed (5 execution cases and 5 expected rejections)'

ATTO_WORKERS_MAX_CHILDREN=1
positive "$1" "$root/ordinary.atto" 42 Concurrent
positive "$1" "$root/serial.atto" 42 Serial
negative "$1" "$root/siblings.atto" E_SPAWN_QUOTA
negative "$1" "$tmp/chain.atto" E_SPAWN_QUOTA
for ATTO_WORKERS_MAX_CHILDREN in '' 0 9 01 '1 ' +1 bad; do
    negative "$1" "$root/ordinary.atto" E_SPAWN_POLICY
done
echo 'PASS supervised worker budget'
