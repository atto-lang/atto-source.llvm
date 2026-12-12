# Native scalar heap allocation evidence

The real LLVM C scalar heap is linked into a native executable with allocator
wrapping and positive controls. Run both untraced and preallocated tracing
modes: one or two initial calloc calls respectively, no hot allocation/free
through the linked allocator references, and corresponding final frees after
quiescence. Each mode exercises 16,384 two-turn cycles and the full 64 shared
loan capacity. Trace overflow must remain inconclusive, not allocate or grow.
This ABI has no exclusive mutable loan implementation; no claim is made for it.
The measurement excludes shared-library internal allocations and guest compiler
allocation lowering. The SMT model proves aggregate loan count conservation and
quiescent destruction under authenticated linearized events; actual token
identity, pointer lifetime and concurrent reclamation are external obligations.
