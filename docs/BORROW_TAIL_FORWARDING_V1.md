# Borrow tail forwarding v1 (LLVM candidate)

A single incoming borrowed pointer may be forwarded in the same SSA value to a synchronous same-signature direct call. The backend adds a target-dependent LLVM tail hint only if the function has one block, forwards its sole incoming pointer unchanged, has no stack slots or live field-address computations, no cleanup after the call, and returns the call result. Existing admission remains authoritative.

This does not introduce noalias, readonly, nocapture, a new public ABI, or unchecked heap offset access. Owned-heap scalar snapshots remain unchanged. Calls with a new stack owner, hidden region parameters, multiple arguments, effectful preparation, actor context, or incompatible signatures are outside this slice. The hint does not prove physical register reuse.

Run `python3 tests/native_borrow_tail_forward.py --compiler PATH --clang PATH` to check actual emitted IR and native exit 42 at O0 and O2. No backend execution is claimed until the gate runs. Future gates should inspect non-inlined machine instructions and extend coverage to methods, classes, structs, closure environments, and other targets.
