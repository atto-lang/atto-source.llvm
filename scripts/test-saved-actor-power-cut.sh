#!/usr/bin/env bash
# Cuts the power of a virtual disk while a host of saved actors writes to it, then
# checks that every message it had accepted is still there and runs once.
#
# A killed process keeps what the kernel has buffered. Here the disk starts to fail
# every request at a random moment, and the file system is unmounted before the
# disk comes back, so what was only buffered is lost. A disk that lies about
# flushing its own cache is not simulated.
#
# Needs root on Linux. tests/saved_actor_host_v1.mjs --power-cuts CUTS runs this.
# usage: test-saved-actor-power-cut.sh CUTS HOST [OTHER_HOST_COMMAND]...
# HOST is the test's host program. `crash FILE` of each command tells and runs
# messages in turn with the others, and `check FILE` of HOST reads what they left.
set -euo pipefail
cuts=$1 host=$2
shift
hosts=("$@")
name=atto-power-$$ work=$(mktemp -d) pid=
mount=$work/mount
mkdir "$mount"
truncate -s 256M "$work/disk.img"
loop=$(losetup --find --show "$work/disk.img")
sectors=$(blockdev --getsz "$loop")

disk() { # disk on|off: later requests succeed, or all fail. Nothing is flushed.
  local table="0 $sectors linear $loop 0"
  [ "$1" = on ] || table="0 $sectors error"
  dmsetup suspend --noflush --nolockfs "$name"
  dmsetup load "$name" --table "$table"
  dmsetup resume "$name"
}
stop_host() {
  [ -z "$pid" ] && return
  kill -9 "$pid" 2>/dev/null || true
  wait "$pid" 2>/dev/null || true
  pid=
}
cleanup() {
  stop_host
  umount "$mount" 2>/dev/null || true
  dmsetup remove --retry "$name" 2>/dev/null || true
  losetup -d "$loop" 2>/dev/null || true
  rm -rf "$work"
}
trap cleanup EXIT
fail() { echo "FAIL cut $cut (${hosts[turn]}): $*"; tail -5 "$work/errors"; exit 1; }

dmsetup create "$name" --table "0 $sectors linear $loop 0"
mkfs.ext4 -q "/dev/mapper/$name"
mount "/dev/mapper/$name" "$mount"

total=0
for ((cut = 1; cut <= cuts; cut++)); do
  turn=$((cut % ${#hosts[@]}))
  # Some cuts use a new file, so creating it is tested too, by each host.
  if (((cut - 1) % (${#hosts[@]} + 1) == 0)); then
    file=$mount/saved-$cut.db ran_before=0
    : > "$work/said"
  fi
  read -ra command <<< "${hosts[turn]}"
  : > "$work/says"
  "${command[@]}" crash "$file" > "$work/says" 2> "$work/errors" &
  pid=$!
  for ((i = 0; i < 300; i++)); do
    [ -s "$work/says" ] && break
    kill -0 "$pid" 2>/dev/null || fail "the host did not start"
    sleep 0.1
  done
  sleep "0.$(printf %03d $((RANDOM % 700)))"
  kill -0 "$pid" 2>/dev/null || fail "the host ended before the cut"
  disk off
  sleep 0.1 # it may accept nothing any more
  stop_host
  umount "$mount"
  disk on
  mount "/dev/mapper/$name" "$mount"
  cat "$work/says" >> "$work/said"
  "$host" check "$file" > "$work/ran" 2> "$work/errors" || fail "the file cannot be continued"
  # `?KEY N` was tried and `KEY N` accepted. `check` gives the number of messages that ran.
  ran=$(awk '
    FNR == NR { if (sub(/^\?/, "")) { if ($2 >= tried[$1]) tried[$1] = $2 + 1 } else if ($2 >= accepted[$1]) accepted[$1] = $2 + 1; next }
    $2 < accepted[$1] + 0 || $2 > tried[$1] + 0 { printf "%s: %d accepted, %d tried, %d ran. ", $1, accepted[$1], tried[$1], $2; bad = 1 }
    { all += $2 }
    END { if (!bad) print all; exit bad }' "$work/said" "$work/ran") || fail "$ran"
  total=$((total + ran - ran_before)) ran_before=$ran
done
[ "$total" -gt 0 ]
echo "PASS saved actors: $cuts power cuts, $total messages, nothing lost or repeated"
