# Borrow tail forwarding v1 (LLVM candidate)

A single incoming borrowed pointer may be forwarded in the same SSA value to a synchronous same-signature direct call. The backend adds a target-dependent LLVM tail hint only if the function has one block, forwards its sole incoming pointer unchanged, has no stack slots or live field-address computations, no cleanup after the call, and returns the call result. Existing admission remains authoritative.

This does not introduce noalias, readonly, nocapture, a new public ABI, or unchecked heap offset access. Owned-heap scalar snapshots remain unchanged. Calls with a new stack owner, hidden region parameters, multiple arguments, effectful preparation, actor context, or incompatible signatures are outside this slice. The hint does not prove physical register reuse.

Run `bash tests/native_borrow_tail_forward.sh COMPILER CLANG` to check actual emitted IR and native exit 42 at O0 and O2. No backend execution is claimed until the gate runs. Future gates should inspect non-inlined machine instructions and extend coverage to methods, classes, structs, closure environments, and other targets.

## Canonical class formal spelling and implicit forwarding

`fnc process(borrow! Data data) -> int { return calculate(data); }` forwards an existing caller-held class loan. The attached bang aliases the existing formal mode. The ownership pass normalizes an existing incoming class borrow to the same explicit loan node before ordinary validation and lowering; no new mode or runtime representation. The initial slice does not enable the broader implicit-owner profile, implicit exclusive loans, scalar forwarding sugar, local views, or hidden array-region arguments. A caller that owns its object still uses `process(borrow! data)` in this backend profile. Legacy formals remain supported. The native gate compares implicit and explicit function IR and executes both at O0/O2, with reject-before-IR controls.

## Physical register forwarding gate (x86-64 Linux)

Run `bash tests/native_borrow_forward_machine.sh COMPILER LLC CLANG`. The gate builds real compiler-emitted IR directly with llc -O=2, without mid-end inlining, and links a real executable. Each of three forwarding symbols must consist of exactly one direct jump to its intended callee, with no moves, loads, stores, spills or calls; both source guests must exit 42. This is machine-code evidence for these three source symbols and this toolchain/target only, not a general guarantee, Java speedup, or other-architecture qualification. The gate intentionally fails rather than silently accepting inlining or alternative codegen.

## Ordered multi-borrow forwarding

The bounded native hint now accepts 1–6 borrowed arguments only when every actual SSA pointer is exactly its corresponding incoming argument, the ABI agrees, and the frame-free guard still holds. No reordering, duplication, scalar argument or hidden region admission is added. The six-argument limit is a conservative initial bound, not a portable hardware guarantee. The x86-64 machine gate adds two- and six-pointer forwarding symbols and requires ordinary calls with permuted or duplicated arguments to remain outside the explicit hint. Distinct object values and repeated shared loans exercise argument identity. Real qualification pending.

## Receiver and transitive chain gate

The receiver fixture exercises two implicit-self method forwards and four ordinary forwarding functions, with a real native guest result of 42 required. Every forwarding symbol must remain exactly one direct jump to its intended target. This verifies the existing optimization on a chain without claiming that the compiler collapses the entire chain into one jump. Dotted method symbols are matched literally. Exact-head verification pending.
