#!/usr/bin/env bash
set -euo pipefail

compiler="${1:?compiler}"
clang="${2:?clang}"
auditor="${3:?IR auditor}"
aot="${4:?AOT driver}"
work="$(mktemp -d)"
trap 'rm -rf -- "$work"' EXIT
export ORESLANG_LLVMC="$compiler" CLANG="$clang" ORES_NO_GC_IR_AUDIT="$auditor"

cat > "$work/channel.atto" <<'ATTO'
pub suspends fnc main(): int {
    val Channel<int> pipe = Channel.new<int>(0);
    val TaskFuture<int> producer = task<int> {
        writech pipe, 40;
        pipe << 1;
        pipe << 0;
        return 2;
    };
    pipe >> val first;
    val int left = first.unwrap().unwrap();
    val second = readch pipe;
    val int right = second.unwrap().unwrap();
    val third << pipe;
    val int zero = third.unwrap().unwrap();
    val int count = await producer;
    return left + 2 * right + 17 * zero + count - 2;
}
ATTO

"$compiler" --check "$work/channel.atto"
"$compiler" --target=host "$work/channel.atto" > "$work/channel.ll"
grep -Fq 'switch i32' "$work/channel.ll"
grep -Fq 'call i32 @oreslang_source_continuation_channel(' "$work/channel.ll"
grep -Fq 'call i32 @oreslang_source_continuation_run(' "$work/channel.ll"

expect_exit() {
    local expected="$1" status=0
    shift
    "$@" || status=$?
    if [[ "$status" != "$expected" ]]; then
        echo "expected exit $expected, observed $status from $*" >&2
        return 1
    fi
}
expect_transfers() {
    local capacity="$1" fast wakes
    shift
    if ! expect_exit 42 "$work/guest" --report-waits "$@" 2>"$work/waits"; then
        cat "$work/waits" >&2
        return 1
    fi
    local report
    report="$(cat "$work/waits")"
    if [[ "$report" =~ channel_fast=([0-9]+)\ channel_wakes=([0-9]+) ]]; then
        fast="${BASH_REMATCH[1]}" wakes="${BASH_REMATCH[2]}"
        if (( fast + wakes == 6 )) &&
            (( capacity != 0 || fast == 3 )) &&
            (( capacity != 64 || fast >= 3 )); then
            return 0
        fi
    fi
    echo "unexpected transfer counts at capacity $capacity with $*: $report" >&2
    return 1
}
for capacity in 0 1 64; do
    sed "s/new<int>(0)/new<int>($capacity)/" "$work/channel.atto" > "$work/selected.atto"
    for opt in 0 2; do
        ORESLANG_LLVM_AOT_OPT_LEVEL="$opt" bash "$aot" "$work/selected.atto" "$work/guest"
        expect_transfers "$capacity"
        expect_transfers "$capacity" --scheduler=round-robin
        expect_transfers "$capacity" --carriers=1
        expect_transfers "$capacity" --carriers=1 --scheduler=round-robin
        expect_transfers "$capacity" --single-threaded
        grep -Fxq 'caller_carrier=1 spawned_carriers=0' "$work/waits"
        expect_transfers "$capacity" --carriers=2 --scheduler-mode=3
        grep -Eq '^scheduler_mode=work-stealing carrier_limit=2 spawned_carriers=[12] stolen_turns=[0-9]+$' "$work/waits"
        expect_transfers "$capacity" --single-threaded --scheduler-mode=work-stealing
        grep -Fxq 'scheduler_mode=work-stealing carrier_limit=1 spawned_carriers=0 stolen_turns=0' "$work/waits"
    done
done
expect_exit 64 "$work/guest" --scheduler=unknown
expect_exit 64 "$work/guest" --scheduler-mode=11
expect_exit 64 "$work/guest" --scheduler-mode=3 --scheduler=round-robin
expect_exit 64 "$work/guest" --single-threaded --carriers=2
expect_exit 64 "$work/guest" --carriers=11
expect_exit 64 "$work/guest" --carriers=2 --carriers=1
expect_transfers 64 --carriers=10 --scheduler-mode=3
grep -Eq '^scheduler_mode=work-stealing carrier_limit=10 spawned_carriers=([1-9]|10) stolen_turns=[0-9]+$' "$work/waits"

reject() {
    sed "$1" "$work/channel.atto" > "$work/rejected.atto"
    if "$compiler" --target=host "$work/rejected.atto" > "$work/rejected.ll"; then
        echo "unsupported source was accepted after edit $1" >&2
        return 1
    fi
    test ! -s "$work/rejected.ll"
}
reject 's/suspends //'
reject 's/new<int>(0)/new<int>(65)/'
reject 's/readch pipe/readch unknown/'
reject 's/await producer/await pipe/'
reject 's/first.unwrap().unwrap()/first/'
reject 's/>>/> >/'
reject 's/writech pipe, 40/writech pipe, borrow! left/'
reject 's/writech pipe, 40/writech pipe, 40 "+" 2/'
reject '/pipe << 0;/d'
reject 's/return left/await producer; return left/'

for profile in sealed-scalar-v1 sealed-class-fields-v1; do
    if "$compiler" "--aot-profile=$profile" "$work/channel.atto" > "$work/rejected.ll"; then
        echo "unsupported profile $profile accepted native channel continuations" >&2
        exit 1
    fi
    test ! -s "$work/rejected.ll"
done
if "$compiler" --target=wasm32 "$work/channel.atto" > "$work/rejected.ll"; then
    echo "wasm32 accepted hosted channel continuations" >&2
    exit 1
fi
test ! -s "$work/rejected.ll"
