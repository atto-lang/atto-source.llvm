# LLVM native optimization pipeline and validation roadmap

**Status: DRAFT integration roadmap.** This document positions LLVM as Atto's established aggressive native AOT backend. It does not claim that every profile, optimization, or formal proof described below is implemented.

## 1. Backend charter

LLVM is Atto's **trusted high-performance native backend and reference point for optimized machine code**. The Atto frontend and shared optimizer remain responsible for preserving and exploiting source-level facts that might be lost during lowering. LLVM supplies mature target lowering, scalar and loop optimization, vectorization, register allocation, scheduling, object emission, and link-time optimization.

LLVM is not, by itself, a hard-real-time guarantee. The Atto realtime profile must constrain runtime allocation, scheduling, synchronization, linker/toolchain choices, and generated-code assumptions independently.

## 2. Existing work to integrate

This roadmap is additive and should reconcile with:
- [PR #1870: typed inverted schemas and physical-layout access](https://github.com/atto-lang/atto-source.llvm/pull/1870), which already introduces bounded physical layout planning and a focused production-parser-backed LLVM load/store path. Extend its proven source and access scope; do not duplicate another AoS/SoA planner.
- [Alias analysis, vectorization and ownership proof](PERFORMANCE_ALIAS_VECTOR_PROOF.md), which requires semantic proof before emitting alias/TBAA metadata.
- [Experimental host AOT LTO](AOT_LTO_EXPERIMENT.md), which documents a synthetic-toolchain experiment and does not yet establish multi-module Atto guest LTO.
- Existing wrapper flattening, ownership lowering, actor arenas, target ABI, and hard-real-time contracts.

Update relevant existing contracts when implementation changes their status; never turn host-only or synthetic tests into guest-execution claims.

## 3. Proposed compilation pipeline

Atto source → typed HIR → verified MIR/SSA → Atto target-independent passes → LLVM IR with validated attributes/metadata → LLVM canonicalization + scalar + interprocedural + loop + vector passes → target-specific lowering/instruction selection → register allocation/scheduling/object emission → LTO (when supported) → linker → executable.

The pass pipeline must be versioned and inspectable. For each build, record LLVM version, target triple, CPU/features, optimization level, LTO mode, PGO profile identity, linker version, and relevant pass options.

## 4. Atto-side optimization before LLVM lowering

The Atto optimizer must preserve and exploit ownership and borrow lifetimes; proven alias and disjoint-region information; escape and allocation-region facts; actor isolation and state ownership; effect, throw/suspend and control-flow information; ADT exhaustiveness and variant constraints; logical value layout versus ABI-visible physical layout; and checked integer/floating-point semantic constraints.

Lower these facts to LLVM attributes and metadata only when their proof conditions remain valid. Never infer noalias, TBAA, alignment, dereferenceability, invariant-load, or nonnull claims from nominal type names alone.

## 5. LLVM optimization policy

### Scalar and interprocedural
- Canonicalization, instcombine, SCCP, GVN, DCE, CFG simplification.
- Devirtualization and inlining within code-size and compile-time budgets.
- Escape/scalar-replacement decisions made or validated by Atto analysis.
- Function attributes and memory-effect summaries when proven.

### Loops and SIMD
- Loop canonicalization and dependence-aware transformations.
- Loop Vectorizer and SLP Vectorizer.
- Unrolling, fusion/interchange/tiling where LLVM supports them and legality is established.
- Alignment, masked tails and scalar fallback.
- Target-specific vector widths based on CPU features.

Do not enable fast-math or reassociation unless Atto source semantics explicitly authorize it. Preserve NaN, signed-zero, rounding and overflow behavior.

### Native code quality
- Target-aware instruction selection and scheduling.
- Register allocation and spill diagnostics.
- Branch placement and code-size control.
- CPU feature dispatch only with correct baseline fallback and ABI isolation.

### AOT, LTO and PGO
- Keep deterministic AOT as the default for sealed/realtime targets.
- Use ThinLTO/full LTO only where toolchain/linker support and measurements justify it.
- Add real multi-module Atto guest fixtures before claiming guest LTO.
- Bind PGO profiles to source/build identity, target and workload version.
- Reject stale, mismatched or untrusted profiles.
- Retain non-PGO fallback and report profile coverage.

## 6. Physical data representation

Continue from PR #1870 and shared layout contracts. The Atto optimizer should select or validate layouts before LLVM IR emission where possible: AoS, SoA, AoSoA; flattened value arrays and wrapper flattening; hot/cold separation; safe field reordering for non-ABI internal representations; and alignment/cache-line-aware partitioning when evidence supports it.

For every layout transformation, prove field correspondence, element bounds, alignment, overflow-safe offset arithmetic, and ownership/lifetime preservation. Preserve layout exactly for FFI, C ABI, serialization, memory-mapped/device data, and explicitly fixed layouts.

## 7. Hard-real-time and resource constraints

The realtime profile must prohibit runtime JIT, unbounded lazy compilation, and unbounded deoptimization; bound compile-time resource use and generated-code size where required; avoid implicit heap allocation on admitted hot paths; use explicit scheduler/cooperation and synchronization budgets; record native toolchain and target assumptions; and test worst-case paths and failure handling, not only average throughput.

LLVM optimization must not introduce hidden runtime allocation, calls, locks, or unbounded loops into a path declared allocation-free or bounded.

## 8. Formal validation and semantic tests

- Verify LLVM IR after each major lowering boundary.
- Differentially compare optimized/unoptimized IR and executable behavior.
- Translation-validate selected transformations, especially alias, scalar replacement, layout, arithmetic, and vectorization transformations.
- Use SMT for checked arithmetic, bounds, layout-offset and memory-disjointness obligations.
- Use fuzzing and property testing for compiler-generated IR and vector tails.
- Add concurrency model checking for actor-related transformations and runtime interactions.
- Keep proof assumptions explicit; a verifier pass is not a proof of every source-language property.

Required adversarial cases include overlapping slices, stale borrows, pointer casts, FFI escape, misalignment, partial vector tails, zero/one length, overflow boundaries, NaNs, signed zero, and actor suspension/ownership transitions.

## 9. Performance laboratory

Run identical source fixtures against Cranelift and Forge where all backends support the same semantics. Record compilation and link time separately; binary and object size; cycles, retired instructions, IPC; branch mispredictions; L1/L2/LLC and TLB misses; memory bandwidth and allocations; register spill statistics and vectorization remarks; wall time and energy when reliable.

Archive compiler/toolchain versions, exact flags, CPU model and microcode, target features, profile identity, sample counts, medians and dispersion. Use representative application workloads in addition to microbenchmarks. A lower instruction count is not a performance proof.

## 10. Delivery sequence

1. Inventory the existing Atto-to-LLVM pipeline and record pass order/options.
2. Add stable benchmark fixtures, compiler remarks, and code-size/compile-time baselines.
3. Complete exact semantic tests for existing scalar and ownership-aware MIR lowering.
4. Integrate PR #1870's typed physical-layout load/store path with source-to-native execution and shared differential fixtures.
5. Harden alias metadata and SIMD eligibility with proof-backed negative tests.
6. Validate loop transformations and vectorization on x86-64 and AArch64.
7. Promote real multi-module guest LTO from synthetic host experiments.
8. Introduce versioned PGO profiles and exact-profile reproducibility.
9. Add translation validation for high-risk Atto and LLVM transformations.
10. Keep realtime AOT policy separate from throughput-oriented release optimization.

## Acceptance checklist

- [ ] Pipeline and optimization configuration are inspectable and versioned.
- [ ] Existing PR #1870 and alias/vector proof contract are integrated without duplicate planners.
- [ ] Alias and layout metadata is emitted only from explicit proof sources.
- [ ] SIMD tests cover alignment, tails, overlap, and numerical edge cases.
- [ ] Actual multi-module guest execution exists before any guest-LTO claim.
- [ ] PGO provenance and stale-profile rejection are tested.
- [ ] Realtime AOT prohibits unbounded JIT/deoptimization paths.
- [ ] Exact-head CI and differential/formal evidence accompany each implementation stage.
