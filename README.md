> **AI agent instructions (organization-wide):** Before working on code, issues, or pull requests, read and follow the [organization `AGENTS.md`](https://github.com/atto-lang/.github/blob/main/AGENTS.md), including its **merge-first stealth-development policy**. Honor any repository-local `AGENTS.md`, explicit holds, and GitHub-enforced rules.

# atto-source.llvm

LLVM-based AttoLang compiler and native runtime for high-performance and real-time systems.

## Native backend design role

**Precision native engine — LLVM.** Motto: “Control every cycle.” LLVM is the precision-first backend: prioritize optimized native AOT, predictable costs and fine-grained developer control, including optional strict real-time profiles.

Expose explicit allocator/arena selection, memory and allocation budgets, layout/alignment, vectorization, CPU/NUMA placement, fixed-capacity mailboxes and scheduling controls in core/alloc/std-lib where supported. Keep portable defaults usable; stricter profiles should reject unsupported or unprovable constraints rather than silently relaxing them. Hard real-time is a target, not a blanket guarantee.

Forge is the opinionated adaptive production backend; Cranelift is the rapid-compilation/lightweight execution backend. See [Forge](https://github.com/atto-lang/atto-source.forge), [Cranelift](https://github.com/atto-lang/atto-source.cranelift), and [LLVM](https://github.com/atto-lang/atto-source.llvm).

### Shared contracts and profile boundaries

- One language: [atto-spec](https://github.com/atto-lang/atto-spec) defines observable semantics; portable core, alloc and std-lib APIs remain shared through [atto-common-source](https://github.com/atto-lang/atto-common-source). Backend selection must not silently change ownership, actor isolation, message ordering, error behavior or permission enforcement.
- Runtime policy and backend are separate axes. Defaults may vary, but explicit constraints must be honored or rejected with a diagnostic; unsupported capabilities must be reported, not emulated silently. Profile names and capabilities belong in [atto-target-profiles](https://github.com/atto-lang/atto-target-profiles).
- Automatic resource decisions must remain within explicit budgets and preserve cancellation, backpressure, lifecycle and exactly-once cleanup. Zero guest tracing-GC and process zero-GC are different claims. Sealed full guest AOT forbids runtime source compilation and silent interpreter/JIT fallback; see the [controlled dynamism policy](https://github.com/atto-lang/.github/blob/main/docs/AOT_ZERO_GC_DYNAMISM_POLICY.md).
- **Verification priorities:** Prioritize bounded resource and lifetime proofs, checked arithmetic lowering, mailbox linearizability and timing analysis under named hardware/OS/toolchain assumptions. Measure throughput, tail latency, allocation and memory bounds; distinguish measured latency from proven worst-case execution time.
- Require exact-head positive and negative guest receipts, named toolchains and targets, nonzero executed steps, and separately identified host/model tests. A bounded model check is not an unbounded implementation proof.

**Roadmap, not current feature support:** these priorities describe the intended architecture, not implemented APIs, measured performance rankings, or certified parity. The existing implementation and evidence sections below remain authoritative about present scope.

## Naming and specification migration

This is the canonical [AttoLang backend repository](https://github.com/atto-lang/atto-source.llvm). Use `.atto` for portable AttoLang source and update local remotes to `https://github.com/atto-lang/atto-source.llvm.git`; do not use historical repository links or naming in new examples.

AttoLang (formerly Oreslang / ores-lang) uses `atto` as the canonical developer CLI and `attoc` as the compiler CLI where implemented. These are cross-backend naming targets, not a claim that this backend already installs both commands. Preserve verified historical executable, fixture and ABI identifiers until compatible replacements are independently tested. Record exact source head, actual executable names, supported help/version behavior, valid and invalid `.atto` inputs, and alias equivalence before certifying CLI parity.

- **Normative grammar and semantics:** [atto-spec](https://github.com/atto-lang/atto-spec). Check the current versioned contracts for ownership operations (`borrow!`, `take!`, `share!`, `copy!`, `copy!!`), implicit argument borrowing, `lt!` binders, `eq`/`neq` value equality, `susp` effects and file/module `define const`. These are *specification targets*, not claims of executable support in this backend.
- **Positive and negative guest execution evidence:** [atto-platform-conformance](https://github.com/atto-lang/atto-platform-conformance) and [atto-compilers-parity-testing](https://github.com/atto-lang/atto-compilers-parity-testing). Report `passed`, `failed`, `unsupported` or `not executed`, and pin exact compiler, source tree, target and toolchain.
- **Portable shared sources and target constraints:** [atto-common-source](https://github.com/atto-lang/atto-common-source) and [atto-target-profiles](https://github.com/atto-lang/atto-target-profiles). Keep backend-specific gaps explicit, and do not infer guest parity from host tests or zero-step CI runs.

## Scope

This repository is the AttoLang ecosystem home for:

- LLVM lowering, ownership-aware runtime semantics, native actor isolation, and target-specific code generation.
- Compatibility with the [canonical language specification](https://github.com/atto-lang/atto-spec) where applicable.
- Evidence-based tests, benchmark results, and cross-backend conformance reporting.

## Architecture and compatibility

AttoLang is designed around actors, explicit ownership, and portable concurrency semantics. Backend-specific optimizations must not silently change the shared language contract. Runtime capabilities, target restrictions, and unsupported features should be documented explicitly.

## Building and testing

Consult the checked-in source tree and CI workflows for verified commands and supported targets. Add target-specific build instructions and exact-head execution results as they become available; do not treat a passing host-unit test as proof of guest-language conformance.

## Project status

This README describes the repository's intended responsibilities. Feature support and release readiness must be established from implementation, tests, and CI evidence rather than this description alone.

## Related repositories

- [AttoLang organization](https://github.com/atto-lang)
- [Language specification](https://github.com/atto-lang/atto-spec)
- [Platform conformance](https://github.com/atto-lang/atto-platform-conformance)
- [Commercial infrastructure](https://github.com/atto-co)

## Repository ownership and contribution routing

**Belongs here:** LLVM frontend/lowering, native code generation, ownership and borrow checks, tenant/actor heap and stack ABI, native toolchains and sanitizer-backed execution.

**Belongs elsewhere:** JVM, .NET and Wasm backend-specific lowering belongs in their respective atto-source.* repos; target declarations live in atto-target-profiles.

**Security and portability boundary:** Bound allocations/indices and 32-bit actor heap offsets, fence tenant generations and overflow, contain actor stack traps to the owning actor, and prove real native guest execution.

AttoLang is the canonical project identity. Use `.atto` source, `atto-*` package and repository names, and the active AttoLang CLI contract for current documentation. Do not duplicate normative semantics from [atto-spec](https://github.com/atto-lang/atto-spec).

**Evidence gate:** record exact compiler/runtime head and tree, target/toolchain, nonzero executed steps, positive and negative guest results, and explicit passed/failed/unsupported/not-executed states. Host-only CI and `steps=[]` do not establish guest support. README scope is not a feature-completeness claim.

## Experimental Rust-hosted native AOT and actor slice

The separate `Cargo.toml`, `frontend/`, `src/main.rs`, `src/target_native.rs`, and `runtime/` path stages an **experimental bounded native compiler and actor runtime** alongside the existing checked C++ LLVM compiler slice. It is not a replacement for the canonical language specification or a claim that both compiler pipelines have identical feature coverage.

For the supported host profile, build the Rust-hosted compiler with `cargo build --offline --release --bin atto-llvm`. The source-owned smoke and actor regression scripts are `ci/test_native_aot.sh` and `ci/test_native_actors.sh`. See [native-AOT limits](docs/native-aot.md), [actor runtime scope](docs/native-actors.md) and [receiver method / sealed-state scope](docs/native-mtd-critical.md).

The independent [exact-head private CI evidence](https://github.com/athlet-o/athleto-e2e/actions/runs/43669427959) covers the original isolated Rust-hosted compiler snapshot: compiled native actor scalar cases, negative compiler admissions, sanitizer checks, and protocol scalar fixtures. **That run does not certify the subsequently combined mainline tree.** In particular this slice does not implement complete actor supervision, full ownership across suspension, general FFI, QUIC/TLS/QPACK networking or five-backend parity. The HTTP/3 ABI contract is a proposed interface, not a working network engine.

## AttoLang test-CLI and native LLVM parity

The LLVM backend now carries a bounded Rust source-mutation regression
for canonical `.atto` compilation and native execution, an equivalent legacy
`.ores` guest, and independent negative parser/oracle checks. This is **source
fuzzing of compiled scalar programs**. Separately, the new real `.atto` `fuzz_byte` function can be called from a bounded native C stdin adapter and used as a `[fuzz].command` target for the merged Rust `atto test --fuzz` runner. This adapter is not general AttoLang stdin I/O.
Separate ASan+UBSan and TSan host-native actor lanes require positive and
negative detector controls. Live `atto test --race` is still inconclusive
until an authenticated, complete compiler/runtime race recorder is integrated.

See [LLVM test parity and evidence matrix](docs/ATTO_TEST_LLVM_PARITY.md) and the [runnable native fuzz example](examples/atto-native-fuzz-project/README.md)
for exact commands and explicit unverified boundaries.
