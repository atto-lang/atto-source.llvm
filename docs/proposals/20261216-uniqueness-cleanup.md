# Uniqueness and cleanup

Tracks #2461. Proposed implementation contract, NOT_EXECUTED.

Reuse requires exclusive ownership, compatible capacity/layout, no live loan or pending device access. Preserve finalizer order; prove noalloc across callees and indirect calls. Lower cleanup on normal/error/cancel edges, disarm on successful consumption, never reclaim before completion. Compare baseline and optimized behavior.

Coordinate https://github.com/atto-lang/atto-spec/pull/883, https://github.com/atto-lang/atto-spec/pull/885 and https://github.com/atto-lang/atto-spec/pull/886 plus earlier #866–869 in atto-spec. Audit existing implementation before changing it. Require executable positive/negative tests and exact-head receipts. No implementation claim.
