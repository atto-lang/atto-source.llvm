# Core four libraries (v1): range, cell, num and alloc/contracts

core/num and alloc/contracts come from atto-common-source and are pinned in
vendor/atto-stdlib/lock.json. core/range and core/cell are still this compiler's own files.

contracts is in alloc because its messages are Strings, which core modules may not use.

## API and semantics

- core/range: half-open and inclusive contains/empty/overlaps, inclusive clamp
  returning None for an empty range, and overflow-guarded forward/backward stepping.
  The file is a pinned copy of atto-common-source `stdlib/core/range.atto`.
- core/cell: admission-only borrow-state transitions. 0=idle, -1=exclusive,
  1..MAX=shared count; saturation rejects additional shared borrows.
  Not a generic Cell<T> or RefCell<T>; not authorization to access memory.
- alloc/contracts: requires, ensures and invariant are always-on runtime checks
  which fail by `throw! new Error(message)`. They may not disappear in JIT, release or AOT.
- core/num: checked int64 add/sub/mul/div/rem/neg/abs; saturating
  add/sub/mul/neg/abs; wrapping add/sub/mul/neg. Signed overflow and division
  failure must not depend on host-language overflow behavior.

The intended imports are:
    import module range from "core/range";
    import module cell from "core/cell";
    import module contracts from "alloc/contracts";
    import module num from "core/num";

A file on disk is not proof that the compiler's import resolver supports it.
The current native compiler may need registry or package-discovery updates.

## Verification commands

Source/model checks (NON-CERTIFYING):
    node --test tests/core-four-v1-source.test.mjs

Native compiled guest (requires actual built compiler and native toolchain):
    export ATTO_CORE_FOUR_LANE=llvm-native
    export ATTO_CORE_FOUR_COMPILE_ARGV_JSON='["bash","scripts/compile-aot.sh","{source}","{artifact}"]'
    export ATTO_CORE_FOUR_RUN_ARGV_JSON='["{artifact}"]'
    node scripts/run-core-four-guest.mjs

LLVM sample requires build/oreslang-llvmc, build/oreslang-no-gc-ir-audit and
Clang. For other backends supply their real compile/run argv, not a script
that evaluates the fixture in another language.

The checked-in smoke guest must compile and exit 42.
The negative fixture must compile and execute, then fail with the exact
core-four-v1: precondition failed witness. A different error is not a pass.
Even successful local execution is NON-CERTIFYING until independently tied
to the current source tree, actual runner steps and compiler build.

## Ownership work still required

The core/cell integer transitions alone DO NOT establish safety. Before
advertising Cell<T> or RefCell<T>, the frontend/runtime must implement:
- owner-bound generation-scoped access grants, with actor and domain identity;
- borrow! shared reads and exclusive mutable borrows, checked atomically;
- no alias after take!, no escaped mutable borrows and no cross-actor mutation;
- no live mutable borrow across await or cancellation without pinned safety;
- deterministic cleanup on throw, raise, panic and cancelled callbacks;
- compile-negative tests for escaped borrows, conflicting mutable borrows,
  use-after-take, stale owner generation and foreign-actor access.

Do not conflate runtime policy function tests with real compiler borrow tests.
An unauthorized cross-org private source export is prohibited. Any Actions job
with zero actual steps is NOT_EXECUTED, not a test failure or success.

## 2026-11-22 conservative Cell policy and compiler borrow gate

`core/cell.atto` now includes `is_valid_state`, `may_owner_read`,
`may_owner_write`, `may_move_owner`, and
`may_suspend_unpinned`. The pure counter predicates cannot issue
borrow tokens; a signed counter of -1 represents an exclusive loan and
0 an unborrowed owner. Direct owner writes/moves and unpinned suspension
are denied while any loan is live. Actual actor generation, ownership
provenance, loan escape and lifetime rights MUST come from the compiler.

The core-four fixture checks the new predicates as an actual Atto guest
*when compiler CI executes*. Compiler-negative fixtures
`borrow-use-after-take.atto` and `borrow-escape.atto` require
rejection with zero published artifacts. The LLVM registry's embedded `GeneratedCoreCellAtto.inc` must remain byte-for-byte equal to `core/cell.atto`; the exact-head O0/O2 native workflow now demands two compiler-negative, zero-IR witnesses.

All candidate additions remain **NOT_EXECUTED** until real compiler,
native/JVM guest, and material exact-head CI steps are observed.
