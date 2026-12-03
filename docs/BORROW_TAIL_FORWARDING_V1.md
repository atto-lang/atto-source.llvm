# Borrow tail forwarding v1 (LLVM candidate)

A single incoming borrowed pointer may be forwarded in the same SSA value to a synchronous same-signature direct call. The backend adds a target-dependent LLVM tail hint only if the function has one block, forwards its sole incoming pointer unchanged, has no stack slots or live field-address computations, no cleanup after the call, and returns the call result. Existing admission remains authoritative.

This does not introduce noalias, readonly, nocapture, a new public ABI, or unchecked heap offset access. Owned-heap scalar snapshots remain unchanged. Calls with a new stack owner, hidden region parameters, multiple arguments, effectful preparation, actor context, or incompatible signatures are outside this slice. The hint does not prove physical register reuse.

Run `bash tests/native_borrow_tail_forward.sh COMPILER CLANG` to check actual emitted IR and native exit 42 at O0 and O2. No backend execution is claimed until the gate runs. Future gates should inspect non-inlined machine instructions and extend coverage to methods, classes, structs, closure environments, and other targets.

## Canonical class formal spelling and implicit forwarding

`fnc process(borrow! Data data) -> int { return calculate(data); }` forwards an existing caller-held class loan. The attached bang aliases the existing formal mode. The ownership pass normalizes an existing incoming class borrow to the same explicit loan node before ordinary validation and lowering; no new mode or runtime representation. The initial slice does not enable the broader implicit-owner profile, implicit exclusive loans, scalar forwarding sugar, local views, or hidden array-region arguments. A caller that owns its object still uses `process(borrow! data)` in this backend profile. Legacy formals remain supported. The native gate compares implicit and explicit function IR and executes both at O0/O2, with reject-before-IR controls.
