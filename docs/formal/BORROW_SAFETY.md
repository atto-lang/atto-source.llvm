# Borrow safety verification gate (2026-10-13)

This document names exactly what is and is **not** verified by this repository's
`verification/borrow_protocol_model.py`. It is intentionally backend-neutral;
both the GraalVM Java checker and the LLVM compiler carry the same bounded model.

## Proof obligations

For every addressable owner root, at every source evaluation boundary:

1. An exclusive (`borrow mut`) loan cannot overlap a shared loan or another
   exclusive loan. Multiple shared loans may coexist.
2. An owner cannot be moved/dropped/reinitialized through an alias with a live
   loan; after a move it is not readable until a valid owned replacement exists.
3. No caller-owned ordinary loan survives a suspension or continuation handoff.
4. A called function's temporary argument loans remain active during evaluation
   of *all* later call arguments and are released at the synchronous call exit.
5. Borrowed values cannot be smuggled into owned containers, constructors,
   generators, channels, actor messages or escaping captures without an
   explicit, checked lifetime contract.
6. LLVM lowering must implement precisely the admitted ownership effects;
   unsupported reference, projection, lifetime and suspension constructs fail
   *before* emitting LLVM IR.

## Executed abstract model

The `borrow_protocol_model.py` transition system has two distinct owner roots
(one mutable, one immutable), a shared-loan count bounded by 2, an exclusive-loan
flag, an owner live/moved bit, and a suspension flag. It explores **every
reachable state until a fixed point**, not sampled test paths, and checks:

- moved roots have zero active loans;
- shared/exclusive loans never coexist;
- suspension never exposes live loans.

Three mutation controls deliberately violate each rule. The checker *must*
discover a concrete shortest counterexample for every mutation. This is a
finite-state model check with a bounded loan count and root count; it is **not**
a proof of unbounded checker soundness or an equivalence proof for Java/C++.

## SMT inductive step proof (symbolic count, independent of finite bound)

`verification/borrow_inductive.smt2` uses Z3 linear-integer arithmetic
and Boolean state to check **eight guarded transition preservation
obligations** for an abstract single owner root: acquire/release shared
and exclusive loans, move, reinitialize, suspend, and resume. Each
obligation searches for a counterexample where the pre-state is safe,
the operation's stated guard holds, and the post-state is unsafe.
An `unsat` result certifies that no such counterexample exists **for
the modeled arithmetic and Boolean state**, without imposing a maximum
shared-loan count. Three deliberately unguarded mutations must produce
`sat` counterexamples. CI checks the exact ordered verdict list, not
just the tool's exit status.

This is a **conditional inductive proof of the abstract transfer
system**, not a proof that either compiler correctly computes owner
roots, enforces all guards, handles aliasing, or refines this system.
It excludes CFG joins, partial moves, reborrow parent freezing,
nested projections, exceptional paths, inter-actor lifetimes and native
region generations. Multi-root composition assumes sound disjointness
and canonical alias roots; this is not established by the SMT checks.
The existing bounded two-root model exercises a different slice of
the safety contract and is retained alongside this proof.

## Refinement and implementation tests

- **GraalVM:** `BorrowFormalBoundaryRegressionTest` exercises actual parsed
  AST ownership checking of direct and delegated `yield`, constructor escape,
  and a valid owned-scalar yield. Run with the full Maven/JUnit suite, GraalVM
  Native Image, actor continuation and re-entry tests.
- **LLVM:** CTest `native_compile_time_borrow_escape_admission` runs the real
  `oreslang-llvmc` front end, checking that overlap errors yield **no IR** and
  two legal shared/sequential loan cases emit LLVM IR. Run the full native
  test suite plus ASan/UBSan where supported.

These tests are *finite samples* of the refinement obligation. They do not yet
establish the necessary simulation relation between all AST/CFG transfer rules
and abstract model steps. No unbounded machine-checked theorem for the entire
Oreslang borrow checker is claimed.

## Native loan accounting audit (2026-10-14)

The native C++ checker now checks that every release corresponds to an
actually active shared or exclusive loan. Releasing a shared loan from a
zero count used to decrement an unsigned counter, risking silent underflow.
Double-release of exclusive loans previously silently reset false state.
Both now fail closed with an internal ownership logic error.

`tests/native_loan_release_invariant_test.cpp` directly tests the internal
loan release helper with two shared acquisitions, an exclusive acquisition,
and deliberate invalid releases. It is registered as a CTest test. The
private funded CI source mirror compiled this exact checker implementation
and executed the invariant case plus the six native admission cases:
https://github.com/canonical-cloud/canonical-docs/actions/runs/38624951416

This internal helper assertion is a defense-in-depth runtime check, not a
proof that all source borrow aliases and LLVM lowering steps are correct.

## 2026-10-14 per-loan ticket identity hardening

The compiler no longer relies solely on a shared-loan count and exclusive
Boolean to validate releases. Each acquired native checker loan is given a
monotonic nonzero ticket; the checker tracks live shared tickets and exactly one
optional exclusive ticket per owner, rejects replay/forged/wrong-mode releases
without changing other live loans, and fails closed before ticket exhaustion or
shared-count overflow. Tickets are compiler-only bookkeeping, not guest ABI.

The direct invariant regression constructs actual loan acquisition expressions
and tests two concurrent shared loans, individual release, repeated first-loan
release while the second remains active, wrong-mode/forged tickets, exclusive
release, retired ticket reuse, and identity exhaustion. The funded, private,
exact-blob CI run is:
https://github.com/canonical-cloud/canonical-docs/actions/runs/38637846053
Both the native checker-invariant/admission suite and original LLVM source-to-IR,
four negative/two positive admissibility tests, and ASan/UBSan native execution
passed.

The separate Z3 abstract proof still models counts/flags, **not** ticket
identity, alias-root resolution, exceptional CFG joins, or compiler-to-IR
refinement. Ticket replay tests are an implementation regression gate, not a
machine-checked ticket uniqueness theorem.

## Follow-up formal program

Prove (using a proof assistant or a checked transition-system/refinement proof)
that each compiler transfer and every CFG join conservatively simulates this
root-loan automaton. Then extend the model to projections/alias provenance,
interprocedural calls, exceptions and `defer`, futures/generators, actor
cancellation and carrier handoff, and LLVM region generations. Until a safety
rule is proven and source-to-IR validated, keep that feature fail-closed.
