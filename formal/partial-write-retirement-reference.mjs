// Bounded reference for scatter/gather partial-write retirement.
// This is an abstract byte-accounting model, not an OS or runtime refinement proof.
import assert from "node:assert/strict";

function consumePrefix(segments, written) {
  if (!Array.isArray(segments) || segments.length === 0 ||
      segments.some(n => !Number.isSafeInteger(n) || n < 0) ||
      !Number.isSafeInteger(written) || written < 0 ||
      !Number.isSafeInteger(segments.reduce((sum, n) => sum + n, 0)) ||
      written > segments.reduce((sum, n) => sum + n, 0)) {
    throw new RangeError("invalid partial-write input");
  }
  let remaining = written;
  return segments.map(bytes => {
    const sent = Math.min(bytes, remaining);
    remaining -= sent;
    return bytes - sent;
  });
}

// A legal completion consumes only a prefix of the iovec sequence. Zero-length
// entries are allowed because earlier completions may have retired those buffers.
function validTransition(before, written, after) {
  if (!Array.isArray(before) || !Array.isArray(after) || before.length === 0 ||
      before.length !== after.length ||
      before.some((n, i) => !Number.isSafeInteger(n) || n < 0 ||
        !Number.isSafeInteger(after[i]) || after[i] < 0 || after[i] > n)) return false;
  const total = before.reduce((a, b) => a + b, 0);
  if (!Number.isSafeInteger(total) || !Number.isSafeInteger(written) || written < 0 || written > total ||
      after.reduce((a, b) => a + b, 0) !== total - written) return false;
  const firstRetained = after.findIndex(n => n > 0);
  if (firstRetained < 0) return written === total;
  for (let i = firstRetained + 1; i < before.length; i++) {
    if (after[i] !== before[i]) return false;
  }
  return true;
}

let transitions = 0;
let compositions = 0;
for (let a = 1; a <= 4; a++) {
  for (let b = 1; b <= 4; b++) {
    const initial = [a, b];
    for (let written = 0; written <= a + b; written++) {
      const after = consumePrefix(initial, written);
      assert.ok(validTransition(initial, written, after), "reference transition must be valid");
      assert.equal(after.reduce((x, y) => x + y, 0), a + b - written, "byte conservation");
      assert.ok(after.every(n => n >= 0), "no negative retained bytes");
      transitions++;
      for (let further = 0; further <= a + b - written; further++) {
        assert.deepEqual(
          consumePrefix(after, further),
          consumePrefix(initial, written + further),
          "partition independence across successive partial completions"
        );
        compositions++;
      }
    }
  }
}

for (const [segments, written] of [
  [[3, 2], -1], [[3, 2], 6], [[3, 2], 1.5], [[3, 2], Number.NaN], [[], 0],
  [[Number.MAX_SAFE_INTEGER, 2], 0]
]) {
  assert.throws(() => consumePrefix(segments, written), RangeError, "invalid writes must fail closed");
}

// Mutation controls: early release loses bytes; out-of-order release violates
// the prefix contract even when its remaining-byte total happens to match.
const earlyLaterRelease = [2, 0];       // [3,2], reported write=1
const outOfOrderRelease = [3, 1];       // [3,2], reported write=1
assert.equal(validTransition([3, 2], 1, earlyLaterRelease), false, "detect early buffer release");
assert.equal(validTransition([3, 2], 1, outOfOrderRelease), false, "detect out-of-order retirement");

// Rounded aggregate must never make a lost byte appear conserved.
const max = Number.MAX_SAFE_INTEGER;
assert.equal(validTransition([max, 2], 0, [max - 1, 2]), false);
assert.equal(validTransition([max, 2], 1, [max - 1, 2]), false);
assert.ok(validTransition([max - 1, 1], 1, [max - 2, 1]));
assert.equal(validTransition([], 0, []), false);
assert.equal(validTransition(null, 0, []), false);

console.log(JSON.stringify({
  status: "BOUNDED_PREFIX_RETIREMENT_REFERENCE_PASS",
  transitions,
  compositions,
  invalidInputsRejected: 6,
  aggregateAndShapeControls: 5,
  mutantsDetected: 2
}));
