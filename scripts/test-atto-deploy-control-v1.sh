#!/usr/bin/env bash
# Control endpoint v1: change the code of live compiled actors from another
# process. ASan/UBSan, -O0 and -O2 in parallel.
#
# Env:
#   ATTOLANG_LLVMC   built oreslang-llvmc
#   CLANG            clang matching the compiler's LLVM
#   CC               sanitizing C compiler (default: clang; macOS /usr/bin/clang)
#   ATTO_DEPLOY_CLI  built atto-deploy (atto-deploy.rs). Without it only the raw
#                    protocol is tested, and the last line says so.
#   ATTO_DEPLOY_CRASH  built atto-deploy-crash (also atto-deploy.rs). Without it no
#                    crash between two writes to the store is tested.
#   SSHD             OpenSSH server for the other-machine tests (default:
#                    /usr/sbin/sshd). Runs as this user, on loopback only, with
#                    keys made for this run. SSHD=none skips them.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
llvmc="${ATTOLANG_LLVMC:?set ATTOLANG_LLVMC to the built oreslang-llvmc}"
clang="${CLANG:-clang}"
cli="${ATTO_DEPLOY_CLI:-}"
crash="${ATTO_DEPLOY_CRASH:-}"; [ -n "$cli" ] || crash=
sshd="${SSHD:-/usr/sbin/sshd}"; [ -n "$cli" ] || sshd=none
fx="$root/tests/fixtures/atto-hot-deploy"
rt="$root/src/main/cpp/oreslang/runtime"
work="$(mktemp -d /tmp/atto-ctl.XXXXXX)"   # socket paths are short
# A host works until someone stops it, so none may be left when this ends early.
trap '[ -z "${sshd_pid:-}" ] || kill "$sshd_pid" 2>/dev/null || true; pkill -9 -f "^$work/" 2>/dev/null || true; rm -rf "$work"' EXIT
trap 'exit 130' INT; trap 'exit 143' TERM

case "$(uname -s)" in
  Darwin) cc="${CC:-/usr/bin/clang}"; so_ext=dylib; so_flags=(-shared -undefined dynamic_lookup); host_flags=() ;;
  *) cc="${CC:-clang}"; so_ext=so
     so_flags=(-shared -Wl,-Bsymbolic -Wl,--unresolved-symbols=ignore-all); host_flags=(-rdynamic -ldl) ;;
esac
versions=(counter-v1 counter-v2 counter-v3-unhealthy counter-v4-schema)
for v in "${versions[@]}"; do "$llvmc" --target=host "$fx/$v.atto" >"$work/$v.ll"; done
runtime_c=("$rt/AttoDeployControlV1.c" "$rt/AttoDeployStoreV1.c" "$rt/AttoDeploySignatureV1.c" "$rt/AttoActorDeployV1.c" "$rt/ActorOwnedI64Heap.c" "$rt/NativeActorScheduler.c"
           "$rt/NativeOresVM.c" "$rt/NativeActorFuture.c" "$rt/SourceActorBootstrap.c"
           "$rt/NativeExecutionContextStore.c" "$rt/NativeContinuationStore.c"
           "$rt/NativeAwaitTraceBridge.c" "$rt/NativeLogicalTrace.c" "$rt/NativeActorLogicalFramesV1.c")
sum() { shasum -a 256 "$1" | cut -d' ' -f1; }

if [ "$sshd" != none ]; then
  mkdir -m 700 "$work/ssh"
  for k in server login; do ssh-keygen -q -t ed25519 -N '' -C test -f "$work/ssh/$k"; done
  for _ in 1 2 3 4 5; do
    port=$((20000 + RANDOM % 20000))
    printf '%s\n' "Port $port" 'ListenAddress 127.0.0.1' "HostKey $work/ssh/server" "AuthorizedKeysFile $work/ssh/login.pub" \
      'PidFile none' 'StrictModes no' 'PasswordAuthentication no' 'KbdInteractiveAuthentication no' \
      'AcceptEnv UPLOADS' 'ForceCommand TMPDIR="$UPLOADS" exec sh -c "$SSH_ORIGINAL_COMMAND"' 'MaxStartups 200' >"$work/ssh/server.conf"
    "$sshd" -D -e -f "$work/ssh/server.conf" 2>"$work/ssh/log" & sshd_pid=$!
    for _ in $(seq 100); do grep -q 'Server listening' "$work/ssh/log" && break 2; kill -0 "$sshd_pid" 2>/dev/null || break; sleep 0.1; done
    sshd_pid=
  done
  [ -n "$sshd_pid" ] || { echo "sshd did not start" >&2; cat "$work/ssh/log" >&2; exit 1; }
fi
# ssh_to DIR : an ssh for one test. Every host is this machine, except "gone".
# Uploads go to DIR/uploads.
ssh_to() {
  mkdir "$1/uploads"; echo "far $(cut -d' ' -f1,2 "$work/ssh/server.pub")" >"$1/known"
  printf '%s\n' 'Host gone' 'Port 1' 'Host *' 'HostName 127.0.0.1' "Port $port" 'HostKeyAlias far' "UserKnownHostsFile $1/known" \
    'GlobalKnownHostsFile none' 'StrictHostKeyChecking yes' "IdentityFile $work/ssh/login" 'IdentitiesOnly yes' 'IdentityAgent none' \
    "SetEnv UPLOADS=$1/uploads" >"$1/ssh.conf"
  printf '#!/bin/sh\nexec ssh -F "%s" "$@"\n' "$1/ssh.conf" >"$1/ssh"; chmod 700 "$1/ssh"; export ATTO_DEPLOY_SSH="$1/ssh"
}

# Helpers for a test that owns one process with a store. Runs inside gate().
one_process() {
  name="$1"; dir="$dir/$name"; store="$dir/store"; mkdir -m 700 "$dir" "$store"
  export ATTO_DEPLOY_SOCKET="$dir/ctl.sock"
  c=(--cohort counter); host=0
  trap '[ "$host" = 0 ] || kill -9 "$host" 2>/dev/null || true; chmod 700 "$store" 2>/dev/null || true' EXIT
  fail() { echo "ATTO_DEPLOY_FAIL $name opt=$opt line ${BASH_LINENO[*]} $*" >&2; cat "$dir/cli" "$dir/err" >&2; ls -l "$store" >&2; exit 1; }
  start() { # BASE : a new process
    rm -f "$dir/in" "$dir/out"; mkfifo "$dir/in" "$dir/out"
    ${record[@]+"${record[@]}"} "$dir/../host" serve "$ATTO_DEPLOY_SOCKET" "$store" "$1" <"$dir/in" >"$dir/out" 2>"$dir/err" & host=$!
    exec 3>"$dir/in" 4<"$dir/out"
    read -r -t 120 line <&4 || fail "no start"
  }
  die() { kill -9 "$host"; wait "$host" 2>/dev/null || true; host=0; exec 3>&- 4<&-; }
  dies() { # EXIT ARGS... : this start must end by itself
    local code=0 expect="$1"; shift
    "$dir/../host" serve "$dir/other.sock" "$store" "$@" </dev/null >/dev/null 2>"$dir/err" || code=$?
    [ "$code" = "$expect" ] || fail "exit $code, want $expect"; }
  want() { local code=0 expect="$1"; shift; "$cli" "$@" >"$dir/cli" 2>>"$dir/err" || code=$?
           [ "$code" = "$expect" ] || fail "exit $code, want $expect: $*"; }
  said() { grep -qx "$(printf '%b' "$1")" "$dir/cli" || fail "missing: $1"; }
  probe() { echo probe >&3; read -r -t 120 line <&4 || fail "host stopped"
            [ "$line" = "$(printf 'probe\tonce=%s\ttwice=%s\twrong=%s' "$@")" ] || fail "got '$line', want $*"; }
  runs() { want 0 inspect; said "stable\t$1"; said "after_restart\t$2"; }
  ramp() { want 0 stage "${c[@]}" --image "$1" --sha256 "$2"; want 0 traffic "${c[@]}" --percent 100; }
  stored() { [ "$(ls -A "$store" | sort)" = "$(printf '%s\n' "$@" | sort)" ] || fail "want in store: $*"; }
  finish() { echo quit >&3; wait "$host" || fail "host exit"; host=0
             grep -qE 'ERROR: AddressSanitizer|runtime error' "$dir/err" && fail sanitizer; echo "$1 opt=$opt"; }
  s2="$(sum "$v2")"; s3="$(sum "$v3")"; s4="$(sum "$v4")"
}

# The process ramps, promotes and rolls back by itself. Runs inside gate().
canary() (
  one_process canary
  stage() { want 0 stage "${c[@]}" --image "$1" --sha256 "$2"; }
  ramp=(canary "${c[@]}" --steps 10,50,100 --samples 50 --step-timeout 60)
  stuck=(canary "${c[@]}" --steps 10,100 --samples 1000000000 --step-timeout)
  start build-a
  want 1 "${ramp[@]}"; said 'result\tNO_CANDIDATE'

  # A good version is promoted, and that survives a restart too.
  stage "$v2" "$s2"; want 0 "${ramp[@]}"; said 'canary\tpromoted'; said 'canary_step\t3/3'; said 'canary_failures\t0'
  said "stable\t$s2"; said 'candidate\tnone'; said "after_restart\t$s2"; probe 0 48 0
  id="$(awk '$1=="operation"{id=$2} END{print id}' "$dir/err")"; die; start build-a; runs "$s2" "$s2"; probe 0 48 0
  want 0 receipt "${c[@]}" --operation "$id"; said 'kind\tcanary-start'; said 'before_restart\t1'; said "stable\t$s2"

  # A version that gives wrong answers never gets past the first step.
  stage "$v3" "$s3"; want 1 "${ramp[@]}"; said 'status\tCANARY_ROLLED_BACK'; said 'canary_step\t1/3'
  said 'on_candidate\t0'; said 'candidate\tnone'; runs "$s2" "$s2"; probe 0 48 0

  # Too few messages in time is a failure as well.
  stage "$v2" "$s2"; want 1 "${stuck[@]}" 1; said 'status\tCANARY_ROLLED_BACK'; said 'canary_failures\t0'

  # A running canary refuses other changes and yields to rollback. Its start survives lost replies.
  stage "$v2" "$s2"; echo 'drop 2' >&3; read -r -t 120 line <&4
  want 0 "${stuck[@]}" 600 --wait 0; said 'replayed\t1'; said 'candidate_bps\t1000'
  want 1 traffic "${c[@]}" --percent 50; said 'result\tBUSY'; want 1 promote "${c[@]}"; said 'result\tBUSY'
  want 0 rollback "${c[@]}"; said 'kind\tcanary-cancel'
  want 0 inspect; said 'canary\trolled-back'; said 'candidate\tnone'; probe 0 48 0

  # Nobody needs to watch: one look after a silence, because each request also moves the canary on.
  stage "$v3" "$s3"; want 0 "${ramp[@]}" --wait 0
  sleep 4; want 0 inspect; said 'canary\trolled-back'

  # A new state layout cannot be tried on some of the actors, only on all.
  stage "$v4" "$s4"; want 1 "${ramp[@]}"; said 'result\tROLLBACK_UNAVAILABLE'
  want 0 canary "${c[@]}" --steps 100 --samples 200 --step-timeout 60; said "stable\t$s4"; said "after_restart\t$s4"
  finish ATTO_DEPLOY_CANARY_PASS
)

# From an .atto file to running code with one command. Runs inside gate().
from_source() (
  one_process from_source; keep="$dir/keep"; mkdir "$keep"; export CLANG="$clang" ATTOLANG_LLVMC="$llvmc"
  value() { awk -F'\t' -v k="$1" '$1==k{print $2}' "$dir/cli"; }
  start build-a
  want 0 build --source "$fx/counter-v2.atto" --out "$keep"; built="$(value sha256)"; [ "$(sum "$(value image)")" = "$built" ] || fail digest
  mkdir "$dir/again"; want 0 build --source "$fx/counter-v2.atto" --out "$dir/again"; said "sha256\t$built"   # the same every time
  want 0 build --source "$fx/counter-v1.atto" --out "$keep"; v1_layout="$(value manifest)"

  want 0 stage "${c[@]}" --source "$fx/counter-v2.atto" --upgrade-from "$v1_layout"
  want 0 inspect; said "candidate\t$built"; probe 48 0 0
  want 0 traffic "${c[@]}" --percent 100; want 0 promote "${c[@]}"; probe 0 48 0

  # Build, stage and canary in one command, for a bad version and a good one.
  auto=(canary "${c[@]}" --steps 10,100 --samples 50 --step-timeout 60 --source)
  want 1 "${auto[@]}" "$fx/counter-v3-unhealthy.atto"; said 'status\tCANARY_ROLLED_BACK'; runs "$built" "$built"
  want 0 "${auto[@]}" "$fx/counter-v1.atto"; said 'canary\tpromoted'; probe 48 0 0
  now="$(value stable)"; die; start build-a; runs "$now" "$now"; probe 48 0 0

  # What does not compile, or cannot take over the actors, never reaches the process.
  want 2 stage "${c[@]}" --source "$fx/counter-v5-renamed.atto" --upgrade-from "$v1_layout"
  echo 'define actor Counter as {' >"$dir/broken.atto"; want 2 "${auto[@]}" "$dir/broken.atto"
  want 0 inspect; said 'candidate\tnone'; said 'images\t1'
  finish ATTO_DEPLOY_SOURCE_PASS
)

# Promoted versions across real process deaths. Runs inside gate().
restarts() (
  one_process restarts

  # Only a promoted version comes back, from the store's own copy.
  start build-a; runs host host
  cp "$v2" "$dir/v2"; ramp "$dir/v2" "$s2"; echo damaged >"$dir/v2"
  want 0 inspect; said 'after_restart\thost'; probe 0 48 0
  die; start build-a; runs host host; probe 48 0 0; stored
  ramp "$v2" "$s2"; want 0 promote "${c[@]}"; said "stable\t$s2"; said "after_restart\t$s2"
  die; start build-a; runs "$s2" "$s2"; probe 0 48 0
  dies 14 build-a                                            # the store is in use

  # A promote whose every reply was lost, in a process that then died: its ID still tells what happened.
  asked() { "$dir/../host" ask "$ATTO_DEPLOY_SOCKET" "$(printf '%b' "$1")" >"$dir/cli" 2>>"$dir/err" || fail "no answer to $1"; }
  value() { awk -F'\t' -v k="$1" '$1==k{print $2}' "$dir/cli"; }
  last_id() { awk '$1=="operation"{id=$2} END{print id}' "$dir/err"; }
  ramp "$v3" "$s3"; want 0 inspect; at="$(value epoch)"; stale="$(last_id)"; echo 'drop 4' >&3; read -r -t 120 line <&4
  want 3 promote "${c[@]}"; id="$(last_id)"; raw="${id/:/\\t}"; [ "$id" != "$stale" ] || fail 'no ID'
  for _ in 1 2; do   # the next start keeps it too
    die; start build-a; runs "$s3" "$s3"
    want 0 receipt "${c[@]}" --operation "$id"; said 'ran\t1'; said 'replayed\t1'; said 'kind\tpromote'; said "operation\t$id"
    said 'result\tOK'; said 'before_restart\t1'; said "stable\t$s3"; said "after_restart\t$s3"
  done
  asked "promote\tcounter\t$raw\t$at"; said 'replayed\t1'; said 'result\tOK'                 # sent again: nothing runs
  for other in "promote\tcounter\t$raw\t$((at + 1))" "abort\tcounter\t$raw\t$at" "traffic\tcounter\t$raw\t$at\t0"; do
    asked "$other"; grep -q "OPERATION_CONFLICT" "$dir/cli" || fail "another request under that ID: $other"; said 'ran\t0'
  done
  want 1 receipt "${c[@]}" --operation "$stale"; said 'status\tOUTCOME_UNKNOWN'                # traffic is gone with its process
  ramp "$v2" "$s2"; want 0 promote "${c[@]}"; now="$(last_id)"; die; start build-a; runs "$s2" "$s2"
  want 1 receipt "${c[@]}" --operation "$id"; said 'status\tOUTCOME_UNKNOWN'                   # only the latest promotion
  want 0 receipt "${c[@]}" --operation "$now"; said "stable\t$s2"

  # Going back after a promote is recorded too, and old copies are removed.
  ramp "$v3" "$s3"; want 0 promote "${c[@]}"; probe 0 0 48
  want 0 inspect; said 'images\t2'                          # the image the actors started from stays loaded
  ramp "$v2" "$s2"; want 0 promote "${c[@]}"; stored "$s2.image" counter.record
  die; start build-a; runs "$s2" "$s2"; probe 0 48 0

  # The store cannot be written: a stage is refused, a promote says what a restart would run.
  chmod 500 "$store"
  want 1 stage "${c[@]}" --image "$v3" --sha256 "$s3"; said 'status\tRESOURCE_LIMIT'; said 'ran\t0'
  chmod 700 "$store"; ramp "$v3" "$s3"; chmod 500 "$store"
  want 0 promote "${c[@]}"; said "stable\t$s3"; said "after_restart\t$s2"
  chmod 700 "$store"; runs "$s3" "$s3"                       # written at the next request
  die

  # A version that crashes on start is given up after three attempts.
  dies 9 build-a crash; dies 9 build-a crash; start build-a; runs "$s3" "$s3"   # a good start resets the count
  die; for _ in 1 2 3; do dies 9 build-a crash; done
  start build-a; runs host host; said 'unconfirmed_starts\t3'; probe 48 0 0
  die; start build-a; runs host host                         # and stays given up

  # A version with another state layout starts with its own layout.
  ramp "$v4" "$s4"; want 0 promote "${c[@]}"; die; start build-a; runs "$s4" "$s4"; probe 48 0 0; die

  # Damage is reported, never run.
  cp "$store/$s4.image" "$dir/good"; printf x >>"$store/$s4.image"; dies 11 build-a; cp "$dir/good" "$store/$s4.image"
  cp "$store/counter.record" "$dir/good"; printf x >>"$store/counter.record"; dies 11 build-a
  head -c 40 "$dir/good" >"$store/counter.record"; dies 11 build-a
  sed 's/	promote	/	demote	/' "$dir/good" >"$store/counter.record"; dies 11 build-a; cp "$dir/good" "$store/counter.record"
  start build-a; runs "$s4" "$s4"; die

  # An ordinary release replaces the deploy, for good.
  start build-b; runs host host; probe 48 0 0; stored
  die; start build-a; runs host host
  finish ATTO_DEPLOY_RESTART_PASS
)

# Every moment at which the process or the power can fail while the store is
# written. After each of them a new process must run the version that the last
# reply promised. Runs inside gate().
crashes() (
  one_process crashes; shown=0
  life() { cp -Rp "$store" "$dir/before$1"; record=("$crash" record --store "$store" --trace "$dir/trace$1" --); start "$2"; want 0 inspect; }
  over() { # LIFE BASE [OPTION] : end this life and check all of its moments
    [ "$host" = 0 ] || die
    [ -d "$dir/after$1" ] || cp -Rp "$store" "$dir/after$1"
    "$crash" check --before "$dir/before$1" --trace "$dir/trace$1" --after "$dir/after$1" --cohort counter ${3+"$3"} \
      -- "$dir/../host" serve '{socket}' '{store}' "$2" >"$dir/cli" 2>"$dir/err"; }
  good() { over "$@" || fail "life $1"; shown=$((shown + $(awk -F'\t' '$1=="states"{print $2}' "$dir/cli"))); }
  promote() { ramp "$1" "$2"; want 0 promote "${c[@]}"; said "after_restart\t$2"; }

  life 1 build-a; promote "$v2" "$s2"; promote "$v3" "$s3"; promote "$v2" "$s2"
  ramp "$v3" "$s3"; want 0 rollback "${c[@]}"; want 0 abort "${c[@]}"; want 0 inspect; good 1 build-a
  # The check can fail: it sees when the first image had not been flushed.
  if over 1 build-a --ignore-flush=1; then fail 'the check misses a flush'; fi; grep -q '^LOST' "$dir/err" || fail 'another failure'
  # On a stored version, with what a crash left behind.
  echo cut >"$store/+record"; echo cut >"$store/+image"; chmod 600 "$store"/+*
  life 2 build-a; said "stable\t$s2"; promote "$v3" "$s3"; good 2 build-a
  life 3 build-b; said 'stable\thost'; promote "$v2" "$s2"; good 3 build-b
  echo "ATTO_DEPLOY_CRASH_PASS opt=$opt states=$shown"
)

# What only another machine can do wrong. Runs inside gate().
other_machine() (
  one_process other_machine; ssh_to "$dir"; export CLANG="$clang" ATTOLANG_LLVMC="$llvmc"
  near="$ATTO_DEPLOY_SOCKET"; far=(--socket "far:$near"); unset ATTO_DEPLOY_SOCKET
  clean() { for _ in $(seq 100); do [ -z "$(ls -A "$dir/uploads")" ] && return; sleep 0.1; done; fail "uploads left: $(ls "$dir/uploads")"; }
  runs() { want 0 inspect "${far[@]}"; said "stable\t$1"; said "after_restart\t$2"; }
  start_at() { ATTO_DEPLOY_SOCKET="$near"; start "$1"; unset ATTO_DEPLOY_SOCKET; }
  start_at build-a; runs host host

  # From source to a canary on the other machine. The copy is gone afterwards.
  want 0 canary "${c[@]}" "${far[@]}" --steps 10,100 --samples 50 --step-timeout 60 --source "$fx/counter-v2.atto"
  said 'canary\tpromoted'; probe 0 48 0; clean
  now="$(awk -F'\t' '$1=="stable"{print $2}' "$dir/cli")"; die; start_at build-a; runs "$now" "$now"

  # Built for another kind of machine: refused before anything is sent.
  mkdir "$dir/bin"; printf '#!/bin/sh\necho Plan9 mips\n' >"$dir/bin/uname"; chmod 700 "$dir/bin/uname"
  PATH="$dir/bin:$PATH" want 2 stage "${c[@]}" "${far[@]}" --source "$fx/counter-v1.atto"; grep -q 'this machine is Plan9' "$dir/err" || fail reason

  # The connection dies while a canary is watched: the command logs in again and sees the end.
  watched() { # start a canary that cannot finish, of a good version, and wait until it is being watched
    want 0 stage "${c[@]}" "${far[@]}" --image "$v2" --sha256 "$s2"; clean; : >"$dir/watch-err"
    "$cli" canary "${c[@]}" "${far[@]}" --steps 10,100 --samples 1000000000 --step-timeout 600 >"$dir/watch" 2>"$dir/watch-err" & watcher=$!
    for _ in $(seq 600); do grep -q '^step 1' "$dir/watch-err" && break; kill -0 "$watcher" || break; sleep 0.1; done
    child="$(pgrep -P "$(pgrep -P "$watcher")")" || fail "no ssh: $(cat "$dir/watch-err")"   # the command starts a shell that starts ssh
  }
  watched; kill -9 "$child"
  want 0 rollback "${c[@]}" --socket "$near"; said 'kind\tcanary-cancel'
  code=0; wait "$watcher" || code=$?
  [ "$code" = 1 ] && grep -qx "canary$(printf '\t')rolled-back" "$dir/watch" || fail "lost the canary, exit $code: $(cat "$dir/watch-err")"

  # The command itself is killed: its ssh ends and nothing stays behind.
  watched; kill -9 "$watcher"; wait "$watcher" 2>/dev/null || true
  for _ in $(seq 100); do kill -0 "$child" 2>/dev/null || break; sleep 0.1; done
  kill -0 "$child" 2>/dev/null && fail "ssh outlived the command"
  clean; sleep 1
  for left in "${TMPDIR:-/tmp}/atto-$watcher-"* "/tmp/atto-$watcher-"*; do [ ! -e "$left" ] || fail "$left was left behind"; done

  # No room for uploads: a stage is refused, going back still works.
  chmod 500 "$dir/uploads"
  want 0 rollback "${c[@]}" "${far[@]}"; want 2 stage "${c[@]}" "${far[@]}" --image "$v3" --sha256 "$s3"
  chmod 700 "$dir/uploads"; want 0 inspect "${far[@]}"; said 'candidate\tnone'

  # No such machine, no such process, no such login, and one that does not hold up a rollback.
  want 2 inspect --socket "gone:$near"; want 2 inspect --socket "far:$dir/none.sock"
  want 0 stage "${c[@]}" "${far[@]}" --image "$v3" --sha256 "$s3"; want 0 traffic "${c[@]}" "${far[@]}" --percent 50
  want 4 rollback "${c[@]}" --socket "gone:$near" "${far[@]}"; want 0 inspect --socket "$near"; said 'candidate_bps\t0'

  # Found by the name of its service, which here is the name of its directory.
  export ATTO_DEPLOY_DIR="${dir%/*}"; named=(--service "$name" --host far)
  want 0 inspect "${named[@]}" --expect 1; said "process\tfar:$near"
  want 0 traffic "${c[@]}" "${named[@]}" --percent 50; want 2 traffic "${c[@]}" "${named[@]}" --host gone --percent 0
  want 4 rollback "${c[@]}" "${named[@]}" --host gone; want 0 inspect --socket "$near"; said 'candidate_bps\t0'
  want 2 inspect --service none --host far; unset ATTO_DEPLOY_DIR
  : >"$dir/known"; want 2 inspect "${far[@]}"
  clean; finish ATTO_DEPLOY_OTHER_MACHINE_PASS
)

# One command, three processes: fleet NAME PREFIX. With a prefix they are reached
# through ssh. Runs inside gate().
fleet() (
  dir="$dir/$1"; at="$2"; mkdir -m 700 "$dir"; unset ATTO_DEPLOY_SOCKET
  [ -z "$at" ] || ssh_to "$dir"
  hosts=(); all=(); c=(--cohort counter)
  trap 'for h in "${hosts[@]}"; do kill -9 "$h" 2>/dev/null || true; done' EXIT
  fail() { echo "ATTO_DEPLOY_FLEET_FAIL opt=$opt line ${BASH_LINENO[*]} $*" >&2; cat "$dir/cli" "$dir/cli-err" "$dir"/err* >&2; exit 1; }
  for i in 0 1 2; do
    mkfifo "$dir/in$i" "$dir/out$i"
    "$dir/../host" serve "$dir/$i.sock" <"$dir/in$i" >"$dir/out$i" 2>"$dir/err$i" & hosts+=($!)
    eval "exec $((5 + i))<>\"$dir/in$i\""
    read -r -t 120 line <"$dir/out$i" || fail "no start"
    all+=(--socket "$at$dir/$i.sock")
  done
  want() { local code=0 expect="$1"; shift; "$cli" "$@" >"$dir/cli" 2>"$dir/cli-err" || code=$?
           [ "$code" = "$expect" ] || fail "exit $code, want $expect: $*"; }
  outcomes() { local got; got="$(awk -F'\t' '$1=="outcome"{print $2}' "$dir/cli" | paste -sd, -)"; [ "$got" = "$1" ] || fail "outcomes '$got', want '$1'"; }
  # each KEY V0 V1 V2 : what every process says now. "-" skips one.
  each() { local key="$1" i got; shift
    for i in 0 1 2; do [ "${*:$((i + 1)):1}" = - ] && continue
      "$cli" inspect --socket "$at$dir/$i.sock" >"$dir/cli" 2>"$dir/cli-err" || fail "inspect $i"
      got="$(awk -F'\t' -v k="$key" '$1==k{print $2}' "$dir/cli")"
      [ "$got" = "${*:$((i + 1)):1}" ] || fail "process $i: $key is $got, want ${*:$((i + 1)):1}"; done; }
  s2="$(sum "$v2")"; s3="$(sum "$v3")"; stage2=(stage "${c[@]}" --image "$v2" --sha256 "$s2")

  # One process already has it; the command brings the others along.
  want 0 "${stage2[@]}" --socket "$at$dir/1.sock"
  want 0 "${stage2[@]}" "${all[@]}"; outcomes done,already,done; each candidate "$s2" "$s2" "$s2"
  want 2 traffic "${c[@]}" --percent 10 --epoch 1 "${all[@]}"; want 2 promote "${c[@]}" "${all[@]}"
  want 0 traffic "${c[@]}" --percent 10 "${all[@]}"; outcomes done,done,done; each candidate_bps 1000 1000 1000

  # The second process loses all four replies to its change: stop there, say so, finish later.
  echo 'drop 4' >&6; read -r -t 120 line <"$dir/out1"
  want 3 traffic "${c[@]}" --percent 50 "${all[@]}"; outcomes 'done,unknown,not tried'; each candidate_bps 5000 5000 1000
  # Only the replies were lost, so that change had run.
  want 0 traffic "${c[@]}" --percent 50 "${all[@]}"; outcomes already,already,done; each candidate_bps 5000 5000 5000

  # A process that hangs stops a rollout before it starts, but not a rollback.
  # Not repeated through ssh: a login may take longer than a timeout worth waiting for.
  if [ -z "$at" ]; then
  kill -STOP "${hosts[1]}"
  want 2 traffic "${c[@]}" --percent 100 --timeout 1 "${all[@]}"; each candidate_bps 5000 - 5000
  want 4 rollback "${c[@]}" --timeout 1 "${all[@]}"; outcomes 'done,not changed,done'; each candidate_bps 0 - 0
  kill -CONT "${hosts[1]}"; each candidate_bps - 5000 -
  want 0 rollback "${c[@]}" "${all[@]}"; outcomes already,done,already
  else want 0 rollback "${c[@]}" "${all[@]}"; outcomes done,done,done; fi

  # Promoted in one process only: the same command finishes the others.
  want 0 traffic "${c[@]}" --percent 100 "${all[@]}"
  want 0 promote "${c[@]}" --socket "$at$dir/0.sock"
  want 0 promote "${c[@]}" "${all[@]}"; outcomes already,done,done; each stable "$s2" "$s2" "$s2"

  # One canary for all of them: what one process finds bad goes back everywhere.
  want 0 stage "${c[@]}" --image "$v3" --sha256 "$s3" "${all[@]}"
  want 1 canary "${c[@]}" --steps 10,100 --samples 50 --step-timeout 60 "${all[@]}"; outcomes rolled-back,rolled-back,rolled-back
  each stable "$s2" "$s2" "$s2"; each candidate none none none; each candidate_bps 0 0 0

  # A dead process blocks a change to all, and a process on another version is refused.
  kill -9 "${hosts[2]}"
  want 2 stage "${c[@]}" --image "$v3" --sha256 "$s3" "${all[@]}"; each candidate none none -
  want 2 inspect "${all[@]}"; grep -qx "outcome$(printf '\t')unreachable" "$dir/cli" || fail "dead process not shown"
  want 0 stage "${c[@]}" --image "$v3" --sha256 "$s3" --socket "$at$dir/0.sock"
  want 0 traffic "${c[@]}" --percent 100 --socket "$at$dir/0.sock"; want 0 promote "${c[@]}" --socket "$at$dir/0.sock"
  want 2 stage "${c[@]}" --image "$v2" --sha256 "$s2" --socket "$at$dir/0.sock" --socket "$at$dir/1.sock"
  grep -q 'different current versions' "$dir/cli-err" || fail "wrong reason"
  for i in 0 1; do kill -0 "${hosts[$i]}" || fail "process $i died"; done
  echo "ATTO_DEPLOY_FLEET_PASS opt=$opt processes=3 through=$([ -n "$at" ] && echo ssh || echo local)"
)

gate() (
  opt="$1"; dir="$work/O$opt"; mkdir -m 700 "$dir" "$dir/run" "$dir/self"
  export ASAN_OPTIONS=halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1
  for v in "${versions[@]}"; do
    "$clang" -O"$opt" -fPIC -Wno-override-module -c -x ir "$work/$v.ll" -o "$dir/$v.o"
    [ "$v" = counter-v1 ] || "$cc" "${so_flags[@]}" "$dir/$v.o" -o "$dir/$v.$so_ext"
  done
  "$cc" -O"$opt" -g -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined \
    -std=c11 -pthread -DATTO_DEPLOY_CONTROL_TESTING -I "$root/src/main/cpp" "$dir/counter-v1.o" \
    "$root/tests/atto_deploy_control_v1_test.c" "${runtime_c[@]}" ${host_flags[@]+"${host_flags[@]}"} -o "$dir/host"
  v2="$dir/counter-v2.$so_ext"; v3="$dir/counter-v3-unhealthy.$so_ext"; v4="$dir/counter-v4-schema.$so_ext"
  "$dir/host" self "$dir/self" "$v2" "$(sum "$v2")" "$v3" "$(sum "$v3")" & self=$!
  [ -n "$cli" ] || { wait "$self"; exit; }
  restarts & restarts=$!
  fleet fleet "" & fleet=$!
  far=; [ "$sshd" = none ] || { { fleet far_fleet far: & a=$!; other_machine & b=$!; wait "$a" && wait "$b"; } & far=$!; }
  canary & canary=$!
  crashes=; [ -z "$crash" ] || { crashes & crashes=$!; }
  from_source & from_source=$!

  mkfifo "$dir/in" "$dir/out"
  export ATTO_DEPLOY_SOCKET="$dir/run/ctl.sock"
  "$dir/host" serve "$ATTO_DEPLOY_SOCKET" <"$dir/in" >"$dir/out" 2>"$dir/err" & host=$!
  trap 'kill "$host" "$self" "$restarts" "$fleet" "$canary" "$from_source" $crashes $far 2>/dev/null || true' EXIT
  exec 3>"$dir/in" 4<"$dir/out"
  hear() { read -r -t 120 line <&4 || { echo "host stopped" >&2; tail -20 "$dir/err" >&2; exit 1; }; }
  fail() { echo "ATTO_DEPLOY_CLI_FAIL opt=$opt $*" >&2; cat "$dir/cli" "$dir/cli-err" "$dir/err" >&2; exit 1; }
  # want EXIT ARGS... : run the CLI and compare its exit status.
  want() { local code=0 expect="$1"; shift; "$cli" "$@" >"$dir/cli" 2>"$dir/cli-err" || code=$?
           [ "$code" = "$expect" ] || fail "exit $code, want $expect: $*"; }
  said() { grep -qx "$(printf '%b' "$1")" "$dir/cli" || fail "missing: $1"; }
  # probe ONCE TWICE WRONG : what the actors' code did in one full round.
  probe() { echo probe >&3; hear; [ "$line" = "$(printf 'probe\tonce=%s\ttwice=%s\twrong=%s' "$@")" ] || fail "got '$line', want $*"; }
  c=(--cohort counter)

  hear; pid="${line#*pid=}"; [ "$pid" = "$host" ]
  want 0 inspect; said "pid\t$pid"; said 'members\t48'; probe 48 0 0
  want 2 traffic "${c[@]}" --percent 0.001
  want 2 inspect --socket "$dir/run/none.sock"
  want 1 promote "${c[@]}"; said 'result\tNO_CANDIDATE'
  want 1 stage "${c[@]}" --image "$v2" --sha256 "$(sum "$v3")"; said 'status\tINVALID_ARTIFACT'; said 'ran\t0'
  want 1 stage "${c[@]}" --image "$v2" --sha256 "$(sum "$v2")" --epoch 999; said 'status\tSTALE_EPOCH'

  # Deploy v2: staged, then 10% of the actors, with two replies lost on the way.
  want 0 stage "${c[@]}" --image "$v2" --sha256 "$(sum "$v2")"; probe 48 0 0
  echo 'drop 2' >&3; hear
  want 0 traffic "${c[@]}" --percent 10; said 'replayed\t1'
  on="$(awk -F'\t' '$1=="on_candidate"{print $2}' "$dir/cli")"; moved="$on"
  [ "$on" -gt 0 ] && [ "$on" -lt 24 ]; said "moved_to_candidate\t$moved"
  probe $((48 - on)) "$on" 0
  # Every reply lost: the CLI must not guess. The printed ID settles it.
  echo 'drop 4' >&3; hear
  want 3 rollback "${c[@]}"
  id="$(awk '$1=="operation"{print $2}' "$dir/cli-err")"
  want 0 receipt "${c[@]}" --operation "$id"; said 'kind\ttraffic'; said 'candidate_bps\t0'; probe 48 0 0
  want 1 receipt "${c[@]}" --operation 1:1; said 'status\tOUTCOME_UNKNOWN'
  want 0 traffic "${c[@]}" --percent 100; probe 0 48 0
  want 0 promote "${c[@]}"; probe 0 48 0
  want 0 inspect; said "stable\t$(sum "$v2")"; said 'candidate\tnone'; said 'images\t1'

  # A layout change is all or nothing.
  want 0 stage "${c[@]}" --image "$v4" --sha256 "$(sum "$v4")"
  want 1 traffic "${c[@]}" --percent 1; said 'result\tROLLBACK_UNAVAILABLE'; said 'on_candidate\t0'; probe 0 48 0
  want 0 abort "${c[@]}"

  # A version that gives wrong answers reaches 10% of the actors and is rolled back.
  want 0 stage "${c[@]}" --image "$v3" --sha256 "$(sum "$v3")"
  want 0 traffic "${c[@]}" --percent 10; on="$(awk -F'\t' '$1=="on_candidate"{print $2}' "$dir/cli")"; [ "$on" -gt 0 ]
  probe 0 $((48 - on)) "$on"
  want 0 rollback "${c[@]}"; said "moved_to_stable\t$on"; probe 0 48 0
  want 0 abort "${c[@]}"
  want 0 inspect; said "pid\t$pid"; said 'images\t1'; said 'candidate\tnone'
  echo quit >&3; hear; rounds="${line#*rounds=}"
  exec 3>&-
  wait "$host" || fail "host exit"
  wait "$self" || fail "raw protocol test"
  wait "$restarts" || fail "restart test"
  wait "$fleet" || fail "several-process test"
  wait "$canary" || fail "canary test"
  [ -z "$crashes" ] || wait "$crashes" || fail "crash test"
  wait "$from_source" || fail "source test"
  [ -z "$far" ] || wait "$far" || fail "other-machine test"
  trap - EXIT
  grep -qE 'ERROR: AddressSanitizer|runtime error' "$dir/err" && fail sanitizer
  [ ! -e "$ATTO_DEPLOY_SOCKET" ] || fail "socket left behind"
  echo "ATTO_DEPLOY_CLI_PASS opt=$opt pid=$pid canary_actors=$moved messages=$((rounds * 48))"
)
pids=(); for o in 0 2; do gate "$o" & pids+=($!); done
status=0; for p in "${pids[@]}"; do wait "$p" || status=1; done
[ "$status" = 0 ]
echo "ATTO_DEPLOY_CONTROL_V1_GATE_PASS opt=0,2 sanitizers=asan,ubsan cli=$([ -n "$cli" ] && echo executed || echo not_requested) crash=$([ -n "$crash" ] && echo executed || echo not_requested) ssh=$([ "$sshd" != none ] && echo executed || echo not_requested)"
