# Native LLVM distributed Theater integration slice

DRAFT / NOT_EXECUTED. Follow [Theater #853](https://github.com/atto-lang/atto-spec/pull/853), [shared policy #443](https://github.com/atto-lang/atto-common-source/pull/443), existing native actor/NIO integration [#484](https://github.com/atto-lang/atto-source.llvm/pull/484) and runtime ownership contracts. Native shared-memory Proxy<T> is not a remote Proxy actor; preserve their distinct authorities. Audit existing remote actor and transport work before editing runtime code.

## Implementation boundary

Compose existing typed remote Proxy transport, authenticated service discovery, canonical codec and scheduler-managed socket readiness; if a required seam is missing, fail closed and record it. Revalidate actor generation at final admission, use checked message/byte/operation quotas, terminal settlement and deferred physical reclamation. Continuations reenter the owning scheduler lane; no borrowed guest pointer crosses process, and isolated recipients own independently reconstructed values. Route policy remains a hint, not a capability. Keep ordinary DATA separate from runtime CONTROL; no new wire protocol, independent scheduler or mandatory JIT/GC.

First prove two separate native processes, then two active ingress instances with one worker service. Use existing native AOT compiler pipeline and explicit profile capabilities. Start on a supported POSIX networking profile, leaving platform-specific adapters and hard-real-time qualification separate rather than assuming ordinary network deadlines are hard-real-time guarantees.

## Required qualification

Compile actual .atto positive and negative fixtures, test native-native then Java-native in both directions, and compare codec/schema, reply/receipt outcomes and route generations. Exercise bounded admission under pressure, cancellation with settlement, stale incarnation denial, drain and restart; verify independent process lifecycle and all credits reclaimed. Run applicable GCC/Clang and ASan/UBSan tests, optimized builds and native guest artifacts with timeouts; record exact head/tree and stepful test logs. Host selector and sanitizer tests alone do not certify guest or mixed-backend execution. Preserve existing tests and require semantic overlap reconciliation before ready.
