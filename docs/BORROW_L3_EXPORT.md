# LLVM borrow-report export (L3)

`atto-llvm-borrow-report` writes `atto-borrow-backend-report-v1` JSONL. The
master borrow checker, `atto-lang/atto-borrow-checker.rs`, re-verifies it:

```sh
cmake --build build --target atto-llvm-borrow-report
build/atto-llvm-borrow-report --emit-borrow-report a.atto b.atto --out report.jsonl \
    --compiler-git-sha "$(git rev-parse HEAD)"
atto-borrow-conform cross-check report.jsonl            # in atto-borrow-checker.rs
```

The tool only runs on the host. It parses each file and runs the production
`resolve_and_validate_program` (which includes `validate_i64_ownership`). It
emits no LLVM IR. The `--compiler-git-sha` value must be a 40-digit hex SHA,
or the master checker rejects the report.

## Records

Each top-level function that the ownership checker reaches gets one record.

- `local` is the LLVM checker's verdict. The checker stops at its first
  error:
  - Functions it finished are `accept`.
  - The function it was checking is `reject`. That function's name comes from
    a thread-local observer (`set_ownership_check_order_observer`), which
    never changes a verdict.
  - Later functions were never checked and get no record.
- Rejections outside the function loop become `<module>` records:
  - Parse errors and type errors before ownership are `rejected before
    ownership analysis`.
  - Errors from a pass after ownership are `rejected after ownership
    analysis`.
- `mir` is the canonical `atto-borrow-mir-v1` lowering. It is produced for
  rejected functions too, so the master can say whether the rejection is an
  ownership error. A function outside the profile gets `mirUnavailable` with
  a reason, never a partial MIR.

LLVM diagnostics are plain text, so `code_of` maps each one to a code:

1. An explicit `E_NAME:` prefix is used as the code.
2. Profile limits (`... lowering`, `unsupported`, `not admitted`) map to
   `E_LLVM_PROFILE_LIMIT`. This code is non-ownership on purpose, so a missing
   lowering never counts as agreement or as stricter.
3. Otherwise the code is an ownership family: `E_MOVED`, `E_BORROW` (any
   "conflict"), `E_MUTABILITY` or `E_DROPPED`.

## Profile `llvm-structured-v1`

The profile admits:

- **Callables:** functions and methods. A method's receiver is a borrowed
  formal.
- **Parameters:** scalars by value (a Copy owner), and borrowed scalar or class
  formals. A borrowed formal is a loan on a synthetic Copy owner that stands
  for the caller's storage. `rebind C c` and `mut C c` can also receive a class
  owner through `take!`.
- **Values:** `int`, `bool` and `String` are Copy. So are `Option` and
  `Result`, whose payloads are always scalars in this compiler. The Java
  checker classifies these types the same way.
- **Locals:** scalar initializers, `new` class owners (non-Copy) and
  class-to-class moves (`Move`, which introduces its target owner), in the
  function body or in a nested scope.
- **Named loans:** `val v = borrow! c` and `val w = borrow! mut c` are a
  `Borrow`, with an `EndBorrow` after the last statement that can still use the
  name. On a branch that no longer uses it, the loan ends at the start of that
  branch. A loan used in a loop lasts for the whole loop if it was made outside.
- **Statements:**
  - direct calls, including `|>` stages, and stdio writes, which read every
    operand;
  - scalar assignment (`Write`);
  - field writes (`Write` on an owner, `WriteThrough` on a mutable loan, also when
    a call gets that loan for writing);
  - `if` / `else` as a structured CFG (test, two arms, join), which also
    covers `match` on `Option` and `Result`;
  - `loop`, `while` and index `for`, with `break` and `continue`;
  - `return` anywhere. A returned class owner is moved out (`Move`).
- **Calls:** a class argument to a borrowed formal is a call-scoped loan
  (`Borrow` before the call, `EndBorrow` after it). A borrow local passed on is
  a read through its loan. A class argument given with `take!` is a `Move` into
  an owner that is dropped after the call.
- **Returns:** a guarded early return is a test block with a returning arm.

Owners of the function body are released by the canonical exit drops. A nested
scope emits `Drop` for its own Copy locals on every edge that leaves it: the
fall-through, `break` and `continue`. Without that, a loop body would introduce
a live owner again on the next iteration (`E_OWNER_DEF_REUSED`). A class owner
of the scope gets `DropIfOwned` instead, because it may have been moved on some
path to that edge.

A loop is `entry -> head -> body -> [step ->] head`. `continue` goes to the step
(or the head), and `break` goes to the exit. A loop that nothing can leave is
not exported.

Outside the profile, and so not exported:

- generic, actor, async and throwing callables, and declared effects;
- `for ... of` over arrays;
- heap, array, record-view and box bindings;
- a loan that a call gets for writing while another argument uses it;
- a loan of a named write loan.

## Evidence (2026-12-31)

Master checker: atto-borrow-checker.rs d7520e1, hybrid engine.

**Ownership fixtures** (`tests/fixtures/borrow-report-l3`): 27 programs, 13
accepted and 14 rejected. They cover moves, shared and exclusive loans, named
loans, parameters that receive an owner, loops, branches and owners declared in
nested scopes. The LLVM checker and the master agree on all 27 verdicts and on
the error family.

**Whole corpus**: the `.atto` files in this repository plus the
`atto-platform-conformance` borrow fixtures.

| Result | #2674 on this main | Now |
| --- | --- | --- |
| AGREE | 1177 | 1416 |
| ADAPTER_DEFECT, BACKEND_PERMISSIVE, CODE_MISMATCH | 0 | 0 |
| BACKEND_STRICTER | 1 | 2 |
| OUT_OF_SCOPE | 0 | 1 |
| NOT_EXPORTED | 344 | 128 |

**Do not read the AGREE count as ownership coverage.** Of 1419 exported
functions, 1290 only use scalars. 126 have a loan, 32 have a class owner, none
has a move, and only 2 of the agreements are rejections. 152 of the 166
conformance borrow fixtures are refused by this frontend before ownership
analysis. The whole corpus shows that the exporter lowers real code without
defects. The ownership fixtures are what test the rules.

- **BACKEND_STRICTER:** `tests/fixtures/audit-immutable-owner.atto` and
  `tests/mtd-receiver-v1/negative-immutable-owner-call.atto`. Both take a
  mutable loan of an immutable `let` owner. MIR v1 has no binding-mutability
  bit, so the master cannot see this rule.
- **OUT_OF_SCOPE:** `philox_word_at` has more locals than the master's owner
  budget.

The first version of this exporter (#2674) did not read the operand of a stdio
write, so a use after move inside a write was invisible to the master checker.
Thirteen exported functions gained the missing reads, and all still agree.
`reject-write-after-move.atto` pins the fix.
