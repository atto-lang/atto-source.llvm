> **AI agent instructions (organization-wide):** Before working on code, issues, or pull requests, read and follow the [organization `AGENTS.md`](https://github.com/atto-lang/.github/blob/main/AGENTS.md), including its **merge-first stealth-development policy**. Honor any repository-local `AGENTS.md`, explicit holds, and GitHub-enforced rules.

# atto-source.llvm

## Guest execution requirements

[Atto execution policy](https://github.com/atto-lang/atto-spec/pull/951) requires **full guest AOT** even during development and debugging. OresVM dispatches compiled entries. No Atto interpreter, first-use compilation or fallback is permitted. Reject unsupported paths before emitting executable code.

JIT may only optimize existing compiled paths or instrument authorized side effects such as logs and traces. Sealed images forbid both forms of JIT. Test the same artifact with JIT disabled first. Compare results, errors, application effects and cleanup after enabling and removing optional probes. Qualify guest and process zero-GC separately.

**Dependency linkage and call dispatch are independent.** Static linkage includes a dependency in the image. Dynamic linkage binds an authenticated, ABI-compatible precompiled module before its initializers run. Either can use a fixed call target or select among admitted compiled targets at runtime. For example, a shared library can export one fixed function, and a static executable can use a vtable. Mixed linkage chooses per dependency. Sealed builds require static guest linkage but still permit closed dynamic dispatch. Neither choice authorizes runtime compilation or live rebinding. Only actors may upgrade under the separate generation protocol. See [package linkage](https://github.com/atto-lang/atto-spec/blob/main/language/package-linkage-profiles-v1.md).

Link a runnable native image with every reachable actor, resume and drop entry. Exercise cold paths with LLVM tools unavailable. A relocatable object alone is insufficient.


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

## iPhone and Android

**Planned, not working yet.** This is the compiler chosen for both iPhone and Android. Atto code and actors will compile ahead of time to a native library, and a thin Swift or Kotlin app will draw the screens and call into it. Today the Android target accepts only simple integer functions, and there is no iOS target.

The first step is one small actor program on an iPhone simulator and an Android emulator. See the [full plan](https://github.com/atto-lang/atto-platform.mobile/blob/main/docs/IPHONE_ANDROID_PLAN.md).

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

## LLVM ORC JIT (opt-in compiled execution)

`oreslang-llvmc --jit path/to/program.ores` executes the existing
compiler-generated, verified **host** IR through LLVM ORC LLJIT and returns
the generated native `main()` status. Default `oreslang-llvmc` still emits IR,
and `scripts/compile-aot.sh` still produces a separate AOT executable.
This is **not** Truffle-style self-profiling/tiered compilation, a safe
untrusted-actor isolate, async lowering or Java/GraalVM behavioral parity.
Unsupported dependencies and non-host modes fail closed.

See [trusted ORC JIT execution contract](docs/ORC_JIT_HOST_SOURCE.md)
and the `native_orc_jit_compiled_source` CTest execution gate.

## Repository ownership and contribution routing

**Belongs here:** LLVM frontend/lowering, native code generation, ownership and borrow checks, tenant/actor heap and stack ABI, native toolchains and sanitizer-backed execution.

**Belongs elsewhere:** JVM, .NET and Wasm backend-specific lowering belongs in their respective atto-source.* repos; target declarations live in atto-target-profiles.

**Security and portability boundary:** Bound allocations/indices and 32-bit actor heap offsets, fence tenant generations and overflow, contain actor stack traps to the owning actor, and prove real native guest execution.

AttoLang is the canonical project identity. Use `.atto` source, `atto-*` package and repository names, and the active AttoLang CLI contract for current documentation. Do not duplicate normative semantics from [atto-spec](https://github.com/atto-lang/atto-spec).

**Evidence gate:** record exact compiler/runtime head and tree, target/toolchain, nonzero executed steps, positive and negative guest results, and explicit passed/failed/unsupported/not-executed states. Host-only CI and `steps=[]` do not establish guest support. README scope is not a feature-completeness claim.

## Compiler ownership correction (migration underway)

**Authoritative Rust language frontend and Rust-to-Wasm code generation:** [`atto-source.rs`](https://github.com/atto-lang/atto-source.rs). **WebAssembly execution and Workers:** [`atto-runtime.wasm`](https://github.com/atto-lang/atto-runtime.wasm). **Native C++/LLVM backend:** this repository.

The `frontend/` directory below started as a copy of a 2026-11-14 Rust compiler snapshot. It is not a second supported source-to-Wasm compiler. It is retained only while the original Rust LLVM AOT bootstrap is transferred to the canonical Rust repository in [draft #468](https://github.com/atto-lang/atto-source.rs/pull/468). The Rust LLVM AOT emitter, target linker and actor runtime have been copied there with their original Git blob SHAs; compilation against the newer canonical frontend is **NOT_EXECUTED**. The copy is no longer frozen: it receives language changes, and CI does not compare it with the original snapshot.

The subsequent cleanup must remove `frontend/` and obsolete Rust LLVM bootstrap entrypoints here **only after** source-local compiler and native guest tests pass and all workflow/script consumers are reconciled. The independent C++/LLVM compiler and its native security checks are retained. No private-source export or new CI permission is authorized.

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

## Experimental Cortex-M3 native AOT (scalar subset)

`oreslang-llvmc --target=thumbv7m-none-eabi` now admits a deliberately narrow
freestanding `int` function subset, emits ARM-targeted LLVM IR and rejects
actors, owners, suspension, non-scalar locals, guest `main` and unsupported
runtime features. Clang 18 cross-compiles the IR into 32-bit ARM ELF objects.
This **does not** constitute general embedded actor/runtime support.

**Verified firmware smoke:** the exact compiler source change
`ba8552bc9ca8cc4e9edc3b7f665ed2a1ed9a5b39`, combined with
`oreslang-platform.embedded@5705a25b0dc5ee9ddb1a7c15ebe747142d51975c`,
produced Zephyr 4.3.0 firmware that ran on QEMU Cortex-M3 and logged
`ORESLANG_CORTEXM_AOT_PASS value=42`.
[GitHub Actions evidence](https://github.com/canonical-cloud/canonical-docs/actions/runs/38646752678).
See [target constraints](docs/CORTEXM_SCALAR_IR.md).


## Experimental Cortex-M3 source actor bootstrap

The compiler's `--target=thumbv7m-none-eabi` target now includes a
separately bounded scalar-actor slice, in addition to pure `int` functions.
It admits source declarations and a restricted `main` with `spawn`, literal
`send`, and `stop`, exposing `oreslang_cortexm_bootstrap` and
compiler-generated actor init/handler ABI functions. The embedded platform
provides the static adapter; this is **not** full actor lowering, inter-actor
handler sends, suspension, or standard OresVM on Cortex-M.
See [admission limits](docs/CORTEXM_SCALAR_IR.md).

See [value-boundary audit and admission tests](docs/VALUE_BOUNDARIES.md) for
aggregate, call, string, conditional and async feature limits.

## Exact-tree host concurrency analyzer test gate

The race analyzer is host-only and **does not yet instrument LLVM guest loads
and stores**. Its logical participant IDs must identify distinct concurrent
task/message lifetimes, not a shared actor reference, and recursive lock
ownership publishes a happens-before edge only on the final unlock. Invalid
control-character event identities are rejected. Native `fork/finish/join`
supports fresh logical task lifetimes, rejects unfinished/repeated joins and
preserves sibling concurrency. It still depends on complete, trustworthy
compiler/runtime lifecycle instrumentation and does **not** prove guest
race-freedom. An authorized private runner can validate the exact source tree
using:

```sh
EXPECTED_SOURCE_TREE_SHA=<40-character-source-tree-sha> bash scripts/ci-verify-concurrency-p0.sh
```

The test compiles the analyzer with ASan/UBSan and strict warnings, runs the
adversarial C++ host tests and emits an evidence receipt only on success.
A mirror must contain the exact private source Git tree, with its SHA verified
before tests; this script neither performs cross-organization checkout nor
bypasses access controls. Host tests alone cannot certify a complete guest
memory race checker.

To run the entire repository test suite alongside the targeted exact-tree gate,
set `RUN_FULL_SUITE=1` when invoking `scripts/ci-verify-concurrency-p0.sh`.
This requires a working authorized runner; scripts and setup alone do not
constitute executed test evidence.


## Tree shaking

The native compiler now has an opt-in `--tree-shake` direct-call reachability
slice. It runs after parsing/semantic admission and before LLVM IR emission.

Current roots are `main` and `pub` functions. The pass follows direct
same-module calls transitively and removes unreachable private functions, which
also prevents function-local runtime requirements from being discovered by
later codegen when their owning function is removed.

This is deliberately narrower than the cross-backend target: classes, actor
types, dynamic dispatch, reflection/FFI, hot-load roots, stdlib/module pruning,
and the versioned reachability report still need follow-up support. Rootless
strict tree shaking fails closed rather than silently producing an empty
artifact.

The executed CTest gate compiles both shaken and unshaken IR through Clang and
requires identical process behavior while asserting the dead private symbol is
absent from the shaken IR.

## AttoLang `.atto` source admission (integer subset)

The LLVM CLI accepts canonical `.atto` source paths as well as legacy `.ores`
paths; the file extension does not change the current parser or semantics.
A native executable regression fixture lives at
`tests/fixtures/numerics-atto-main.atto` and is registered as
`numerics_atto_integer_guest` when Clang is available. It exercises the
existing integer-only subset (forward function call and signed i64 addition)
and must return exit code 42.

This is source-extension admission only. LLVM currently does **not** lower
floating-point values, floating division, contiguous numerical arrays, or
tensor kernels. The numerical-library fixtures using `float`, `List<float>`,
dot products, reductions and matrix multiplication remain unsupported here
and must fail closed rather than silently map to i64. See the existing
`native_float_division_unavailable` contract. Java/LLVM numerical parity is
not claimed by this fixture.


## Experimental no-codegen effect analysis (LLVM)

`oreslang-llvmc --analyze FILE.atto` (legacy `.ores` accepted) performs
the real native parser, module-loader and type/ownership admission path,
but **does not emit LLVM IR, build artifacts or execute guest code**.
It reports deterministic `ORES-ANALYZE-V0` records for native callable
name/arity identities and conservatively collected known effect bits.
A closed, nonrecursive directly resolved native subset returns exit 0
with `status=known`; unsupported, imported, generic, dynamic, actor,
recursive or otherwise unproven effects return `status=inconclusive`
and exit 2. Invalid source fails with exit 1. An inconclusive report
is not a compiler safety certificate.

This is **native subset parity work**, not full AttoLang `throws/raises/panics`
grammar or all-backend semantic parity. The report is based on the same
`RealtimeAnalysis` AST effect collector used by hard-real-time admission,
which is intentionally a conservative scanner rather than a complete
typed transitive-exception checker. Never infer effect-freedom from
`known_effects=none` outside that restricted native subset.
It does not supersede the independent `atto test --effects` advisory
scanner. Do not merge as full compiler-analysis parity without exact-head
build/CTest and Java/GraalVM differential diagnostics.

Run executable no-codegen integration evidence with
`ctest --test-dir build -R native_effect_analysis_no_codegen_cli --output-on-failure`.
See [LLVM test parity and evidence matrix](docs/ATTO_TEST_LLVM_PARITY.md) and the [runnable native fuzz example](examples/atto-native-fuzz-project/README.md)
for exact commands and explicit unverified boundaries.

<!-- shared-stdlib:begin -->
## Shared core, alloc and std source

Portable library code for this compiler is maintained once in
[atto-lang/atto-common-source/stdlib](https://github.com/atto-lang/atto-common-source/tree/main/stdlib)
and shared by every `atto-source.*` compiler. The target is that 50–80% of this
repository's `core`, `alloc` and `std` code comes from there
([plan](https://github.com/atto-lang/atto-common-source/blob/main/docs/STDLIB_SHARING_PLAN_V1.md)).

* **Write new portable library code in atto-common-source, not here.** That covers
  algorithms, data structures, policies, codecs and checked arithmetic written in Atto.
  This repository keeps only compiler-specific code: compiler primitive bindings,
  runtime adapters, backend-only exports (an `extension`) and workarounds for a
  language feature this compiler lacks (a `variant_reason` naming the feature).
* **Files listed in [`vendor/atto-stdlib/lock.json`](vendor/atto-stdlib/lock.json) are
  pinned copies.** Fix them in atto-common-source, then update the pin. CI rejects
  local edits to them.
* Before adding a library file, check whether atto-common-source already has it.
  Never copy a library file from another compiler. Move it to atto-common-source instead.

```sh
T=../atto-common-source/tools/atto-stdlib/Cargo.toml
cargo run -q --manifest-path "$T" -- --compiler . sync --upstream ../atto-common-source --revision <common-commit>
cargo run -q --manifest-path "$T" -- --compiler . check --upstream ../atto-common-source
cargo run -q --manifest-path "$T" -- --compiler . ratio --list 20   # shared fraction and largest local files
```

Programs compiled by `atto-llvm` can import every file in the lock by its name in
atto-common-source, for example `import module deque from "atto.alloc/deque";`.
For extensions, variants and the lock format, see
[shared core, alloc and std source](https://github.com/atto-lang/atto-common-source/blob/main/docs/SHARED_STDLIB.md).
<!-- shared-stdlib:end -->
CPU/GPU execution expressions, nested placement and `nb`/stream parity: see [proposed v1 contract](docs/CPU_GPU_NB_GRAPH_V1.md). This is **not** a claim that the backend executes GPU or streamed source blocks.

## Compiler threads

`--pthreads=N` sets how many threads the compiler itself may use, from 1 to 256. The default is 4. It can stand anywhere before a `--`. The output is the same for every N, and a bad count stops with `E_PTHREADS` and exit status 2. It does not change how many threads the compiled program uses.

Two steps use the threads. Functions of a nominal program are checked and written as LLVM IR side by side. For an executable that needs a C or C++ runtime source, that source and the program are compiled by separate `clang` processes side by side, then linked. LLVM optimizes one program on one thread, because splitting it would change the machine code. With `--pthreads=1` every step follows the one before.
