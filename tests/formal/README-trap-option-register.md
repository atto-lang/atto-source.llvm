# Direct Option trap: closed scalar register-kernel qualification

This standalone LLVM IR kernel is a candidate lowering component for the v2 contract
(atto-spec#467), not an Atto frontend entrypoint. It takes defined i32 tag and i64
payload bits after the caller has verified ownership, completion and cleanup.
It returns a two-word aggregate, with internal tags 0=Ok, 1=absence obligation,
2=invalid input (not a guest Result). No numeric guest Error ABI is assigned.
An absent payload is never carried into the output. The caller must separately
prove materialization of nominal absence, live ownership, and effect behavior.

Run in this directory with Clang 17+, C++20, Node 22 and Z3:

```sh
clang -O2 -Wno-override-module -c trap-option-register.ll -o /tmp/trap-register.o
clang++ -std=c++20 -O2 -Wall -Wextra -Werror trap-option-register-test.cpp /tmp/trap-register.o -o /tmp/trap-register
/tmp/trap-register
node verify-trap-option-register.mjs trap-option-register.ll > /tmp/trap-register.smt2
z3 /tmp/trap-register.smt2
clang -O2 -Wno-override-module -S trap-option-register.ll -o /tmp/trap-register-x86.s
clang -O2 -Wno-override-module --target=aarch64-linux-gnu -S trap-option-register.ll -o /tmp/trap-register-arm.s
```

The translator accepts only a bounded closed straight-line grammar, translates
the actual SSA instruction dataflow and rejects unsupported instructions,
undefined or mistyped operands and duplicate names. Four counterexample
queries must all be UNSAT for the original kernel. It does not model LLVM
poison, undef, ABI linkage, external memory or optimizer correctness.

Actual local Clang 17.0.0 runs: O0, O2, ASan/UBSan each 917544 cases, zero
failures. Optimized x86-64 and AArch64 assembly inspected: register-only leaf,
no allocator calls, stack spills or memory operands in the body. AArch64
assembly generation only, not target execution. Z3 4.13.3.0 four UNSAT;
swapped-tag, inactive-payload and invalid-accepted mutants each SAT on at
least one obligation. Four malformed-IR controls rejected by translator.
No production frontend, Atto guest, native runtime/heap, or full backend
qualification is claimed. Do not substitute the internal tag for a shared
Error ID or replace existing numeric Error validation.

The three independently executed file blobs are:
- trap-option-register.ll: 8e0570402ebb8a81003b15ba030d35bc9384be05
- trap-option-register-test.cpp: fdab7c3ff81e96810569a58235c0c1cffd84576e
- verify-trap-option-register.mjs: 3303c4c358b510b571f8c6b1430929aec88667ac
