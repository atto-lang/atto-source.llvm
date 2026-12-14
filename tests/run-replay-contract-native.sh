#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
tmp="$(mktemp -d)"
trap 'rm -rf -- "$tmp"' EXIT
cat > "$tmp/expected" <<'RECEIPTS'
REPLAY-PASS|capacity
REPLAY-PASS|generation
REPLAY-PASS|initial-produced
REPLAY-PASS|initial-sent
REPLAY-PASS|initial-acked
REPLAY-PASS|initial-floor
REPLAY-PASS|initial-unacked
REPLAY-PASS|checkpoint-generation
REPLAY-PASS|checkpoint-capacity
REPLAY-PASS|checkpoint-initial-floor
REPLAY-PASS|checkpoint-initial-ack
REPLAY-PASS|stale-append
REPLAY-PASS|stale-append-atomic
REPLAY-PASS|empty-append
REPLAY-PASS|first-end
REPLAY-PASS|first-unacked
REPLAY-PASS|ack-before-send
REPLAY-PASS|stale-send
REPLAY-PASS|future-send
REPLAY-PASS|mark-sent
REPLAY-PASS|regressive-send
REPLAY-PASS|duplicate-send
REPLAY-PASS|stale-ack
REPLAY-PASS|future-ack
REPLAY-PASS|backpressure
REPLAY-PASS|backpressure-atomic
REPLAY-PASS|partial-ack
REPLAY-PASS|duplicate-ack
REPLAY-PASS|partial-ack-watermark
REPLAY-PASS|regressive-ack
REPLAY-PASS|read-truncates
REPLAY-PASS|original-0
REPLAY-PASS|original-1
REPLAY-PASS|original-2
REPLAY-PASS|stale-read
REPLAY-PASS|future-read
REPLAY-PASS|negative-read
REPLAY-PASS|oversized-read
REPLAY-PASS|invalid-maximum
REPLAY-PASS|wrap-append
REPLAY-PASS|wrap-floor
REPLAY-PASS|expired-floor
REPLAY-PASS|wrapped-size
REPLAY-PASS|wrapped-0
REPLAY-PASS|wrapped-1
REPLAY-PASS|wrapped-2
REPLAY-PASS|wrapped-3
REPLAY-PASS|empty-tail-not-eof
REPLAY-PASS|mark-sent-after-wrap
REPLAY-PASS|ack-all
REPLAY-PASS|invalid-tail-byte
REPLAY-PASS|invalid-tail-byte-atomic
REPLAY-PASS|fully-acked
REPLAY-PASS|checkpoint-retained
REPLAY-PASS|checkpoint-produced
REPLAY-PASS|checkpoint-sent
REPLAY-PASS|checkpoint-acked
REPLAY-PASS|checkpoint-immutable
REPLAY-PASS|second-wrap
REPLAY-PASS|second-floor
REPLAY-PASS|second-size
REPLAY-PASS|second-0
REPLAY-PASS|second-1
REPLAY-PASS|second-2
REPLAY-PASS|second-3
REPLAY-PASS|invalid-high-byte
REPLAY-PASS|invalid-low-byte
REPLAY-PASS|invalid-byte-atomic
REPLAY-PASS|window-full
REPLAY-PASS|no-implicit-ack
REPLAY-PASS|overcapacity-append
REPLAY-PASS|overcapacity-atomic
REPLAY-PASS|overcapacity-invalid
REPLAY-PASS|single-byte
REPLAY-PASS|single-backpressure
REPLAY-PASS|single-mark
REPLAY-PASS|single-ack
REPLAY-PASS|single-wrap
REPLAY-PASS|single-expired
REPLAY-PASS|single-value
REPLAY-CONTRACT-DONE
RECEIPTS
status=0
for opt in 0 2; do
  binary="$tmp/guest-O$opt"
  if ! ORESLANG_LLVM_AOT_OPT_LEVEL="$opt" ORESLANG_LLVM_AOT_PROFILE=off ORESLANG_AOT_LTO=off ORESLANG_AOT_OBJECT_PIPELINE=direct bash scripts/compile-aot.sh contracts/replay_stream_v1/native-replay-stream-contract.atto "$binary" >"$tmp/build.log" 2>&1; then
    cat "$tmp/build.log" >&2
    if [[ -e "$binary" || -L "$binary" ]]; then
      echo "FAILED_BUILD_PUBLISHED_ARTIFACT O$opt" >&2
      exit 1
    fi
    echo "REPLAY_NATIVE_NOT_QUALIFIED O$opt" >&2
    status=1
    continue
  fi
  test -x "$binary"
  file "$binary"
  readelf -h "$binary"
  sha256sum "$binary"
  timeout 30s "$binary" >"$tmp/out" 2>"$tmp/err" || { cat "$tmp/out" "$tmp/err" >&2; exit 1; }
  if grep -Fq 'REPLAY-' "$tmp/err"; then cat "$tmp/err" >&2; exit 1; fi
  awk '/REPLAY-/ { if ($0 ~ /^REPLAY-PASS\|[A-Za-z0-9-]+$/ || $0 == "REPLAY-CONTRACT-DONE") print; else bad=1 } END {if(bad)exit 1}' "$tmp/out" >"$tmp/observed"
  diff -u "$tmp/expected" "$tmp/observed"
  echo "LLVM_REPLAY_NATIVE_PASS O$opt receipts=80"
done
exit "$status"
