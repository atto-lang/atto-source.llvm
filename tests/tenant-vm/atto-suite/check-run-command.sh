#!/usr/bin/env bash
# Runs every case of cases.tsv through a backend's run command, which compiles the actor and runs it in a tenant VM.
# usage: check-run-command.sh COMMAND [OPTIONS] [-- OPTIONS FOR atto-lower-guest]
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
run=() build=()
while [ $# -gt 0 ] && [ "$1" != -- ]; do run+=("$1"); shift; done
build=("$@")
count=0 failures=0
fail() { echo "  FAIL $1: $2"; failures=$((failures + 1)); }
while IFS=$'\t' read -r name guest kind deadline messages answers end <&3; do
    case $name in ''|'#'*) continue ;; esac
    count=$((count + 1))
    # shellcheck disable=SC2086 # the messages are separate arguments
    got=$("${run[@]}" --kind "$kind" --deadline-ms "$deadline" "$here/../lowered/atto/$guest.atto" $messages ${build[@]+"${build[@]}"})
    status=$?
    want=$(printf '%s\n' $answers "end: $end")
    expected=0
    for answer in $answers "$end"; do case $answer in None|-[0-9]*|[0-9]*) ;; *) expected=1 ;; esac; done
    if [ "$got" != "$want" ]; then fail "$name" "printed $(echo $got), want $(echo $want)"
    elif [ $status != $expected ]; then fail "$name" "exit status $status, want $expected"
    else echo "  $name ok"; fi
done 3< "${ATTO_SUITE_CASES:-$here/cases.tsv}"

refused() { # exit status, what, arguments
    local want=$1 what=$2; shift 2
    got=$("${run[@]}" "$@" 2> /dev/null); status=$?
    if [ $status = "$want" ] && [ -z "$got" ]; then echo "  $what ok"; else fail "$what" "exit status $status, printed $got"; fi
}
counter="$here/../lowered/atto/counter.atto"
refused 2 no-file
refused 2 bad-message "$counter" five ${build[@]+"${build[@]}"}
refused 3 missing-source "$here/no-such-file.atto" 1 ${build[@]+"${build[@]}"}
refused 3 no-such-actor --kind 99 "$counter" 1 ${build[@]+"${build[@]}"}
if [ $failures != 0 ] || [ $count = 0 ]; then echo "RUN_COMMAND_FAIL: $failures of $count cases"; exit 1; fi
echo "RUN_COMMAND_PASS: $count cases"
