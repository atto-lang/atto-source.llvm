# Core Assert cross-backend conformance v1

This directory defines **portable scalar fixtures**, not a replacement for the
AttoLang language semantics or a claim that LLVM can execute `std/assert`.

- `main.tsp` is the TypeSpec shape of fixtures and outcomes.
- `cases.schema.json` is the independently maintained JSON Schema 2020-12.
- `cases.json` lists scalar predicate, mismatch, untrapped failure and
  `trap -> None` golden scenarios.
- `tools/conformance` (command `assertions`) checks schema validity, malformed-input mutations, canonical
  scalar/arity constraints and a deterministic scalar-only oracle.

The `same` examples intentionally use **primitive ints only**. Heap-object
identity, structural equality, cyclic data and `Any` layout require separate
backend execution fixtures and must not be inferred from JSON serialization.
The oracle never captures actual Java/GraalVM or LLVM runtime evidence.

**Backend status:** Java runs `std/assert`. The LLVM compiler does not link the
module: importing it is refused before any IR is written
(`native_assert_source_unlinked_fails_closed`), because the module needs `Any`
arguments and `rt fail`.

Native parity is established only when both compilers execute the *same* source
cases and produce matching typed outcomes and failure channels, rather than
when their bundled source files are merely byte-identical.
