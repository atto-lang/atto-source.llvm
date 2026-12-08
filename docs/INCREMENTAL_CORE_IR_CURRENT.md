# Current-main freestanding IR reuse

Recover a narrow, compatible part of LLVM #917, without replacing current
ownership or scalar lowering implementations. The opt-in Rust-hosted
CoreIrSession retains at most one successful exact source/IR pair (4 MiB
accounted bytes). Misses use the current freestanding compiler path; errors
leave the previous successful pair untouched. Cold requests compile afresh.
No caller-provided IR, persisted artifact, imported dependencies or object
link cache. This is process-local whole-source reuse only, not the older
persistent session, not C++ LLVM parity, and not function-level incremental
semantic analysis. Native Clang guest tests execute cached IR. The rollout
contract remains DESIGN_ONLY for full incremental compilation.
