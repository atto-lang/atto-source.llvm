# Owner-backed inverted physical storage ABI v1

Status: design contract only. This document does not claim that the current LLVM emitter accesses a production owner allocation.

## 1. Current implementation boundary

The current inverted typed HIR `LinearPlan` is an admission/operation recorder. It stores a `Layout`, capacity, logical length, borrow counters and an operation vector. It does **not** own bytes for the physical AoS/SoA/AoSoA/SoAoS plan.

The LLVM access emitter currently creates a synthetic local buffer with LLVM `alloca`. A move-only/consumed access permit proves that a matching operation was admitted against a still-live `LinearPlan`, but it does not prove that the LLVM pointer refers to storage owned by that plan.

Therefore the current feature is a physical-layout and synthetic native scalar-access prototype, not owner-backed flattened storage. Do not use its receipt as permission to access an arbitrary pointer.

## 2. Required production abstraction

Introduce a non-copyable `InvertedPhysicalOwnerV1` that owns all of:

- the nominal typed schema and canonical physical layout plan;
- one backing allocation sized exactly to the admitted physical byte extent;
- the logical length and capacity;
- borrow/loan state and the ordered operation ledger;
- a stable owner identity and monotonically increasing storage generation;
- the allocation lifetime, including any pin/lease held across native calls.

The owner must expose no public raw mutable pointer. A backend receives storage only through a scoped access lease minted after the owner validates the operation.

The owner should be constructed with an explicit physical layout kind and parameters. The logical HIR plan and the byte allocator must not independently invent capacity, rows, field order or offsets.

## 3. Access lease / permit

An access lease must bind all of the following:

- owner identity (not merely nominal type name);
- allocation identity and storage generation;
- schema fingerprint and physical-layout fingerprint;
- field index and scalar type/width;
- logical row and logical length at admission;
- read/write mode;
- admitted operation index;
- byte extent and alignment requirements;
- lifetime pin/lease keeping the allocation alive during code generation or execution.

The lease is move-only and single-use. Validation is non-consuming; successful emission consumes the lease. A moved-from, already-consumed, expired, closed-owner, stale-generation, wrong-layout or wrong-field lease must reject.

A generation change invalidates all outstanding leases. Close/free must wait for or reject active leases; it must never free storage while an emitted native access can still use it.

## 4. LLVM access ABI

The native helper must receive the actual owner storage pointer and extent as explicit parameters, e.g.:

```llvm
define i64 @atto_value_load_store_v1(
    ptr %owner.storage,
    i64 %owner.byte_extent,
    i64 %owner.generation,
    i64 %row,
    i32 %field,
    i64 %payload
)
```

The generated helper must not allocate a replacement buffer with `alloca`. It must validate, before forming an inbounds GEP:

1. non-null storage pointer;
2. expected owner generation;
3. row less than the admitted logical length;
4. field index and scalar width match the verified schema;
5. checked offset arithmetic without overflow;
6. `offset <= byte_extent` and `width <= byte_extent - offset`;
7. required alignment;
8. lease still valid for the exact owner and operation.

The C++ caller must pass the backing allocation owned by `InvertedPhysicalOwnerV1`, not a second test allocation. The native test harness should link the emitted LLVM function into a C++ executable that creates the owner, obtains one lease, invokes the function with the owner's buffer, reads the same owner bytes back, and confirms the value is visible through the owner API.

## 5. Required negative tests

- null pointer;
- byte extent smaller than layout;
- offset arithmetic overflow;
- row at logical length and capacity;
- invalid field index and width mismatch;
- wrong owner identity with same nominal schema;
- wrong layout fingerprint with same field list;
- stale generation after push/erase/close;
- moved-from permit;
- repeated permit consumption;
- use after owner close;
- use after owner destruction (must be prevented by lifetime pinning, not merely tested as undefined behavior);
- mutable/shared borrow conflicts;
- concurrent close versus active native lease.

Every failed admission must reject before publishing LLVM IR or forming an inbounds GEP.

## 6. Formal obligations

The implementation should supply executable checks and machine-checked obligations for:

- `address(owner, row, field) = base(owner) + canonical_offset(layout, row, field)`;
- no arithmetic overflow in address derivation;
- access range is contained in the owner's allocation;
- a lease can be consumed at most once;
- lease owner/generation/schema/layout identity matches the storage used;
- owner destruction cannot occur while an access lease is active;
- boxed and flattened observable values are equivalent for the supported profile.

SMT should model bounded integers and explicit wraparound/overflow conditions. Do not use identical definitions for both sides of an equivalence assertion. The independent model must encode the specification separately from the implementation-derived expression.

## 7. Backend parity contract

This ABI describes the logical owner and access authority. Physical lowering remains backend-specific:

- LLVM: pointer + extent + generation + verified offset.
- Rust: owned allocation and lifetime-bound slice/lease.
- Java: Valhalla value arrays/fields where supported; JVM controls actual flattening.
- .NET: value types and explicit spans/refs under CLR lifetime rules.
- Cranelift: checked base/offset and target ABI.
- Wasm: linear-memory base/extent with explicit bounds guards.
- JS: ArrayBuffer/TypedArray views with detached/resized-buffer checks.

All backends must consume the same logical conformance fixtures and produce equivalent observable values. A matching layout descriptor alone is not proof of identical native representation.

## 8. Promotion criteria

Do not promote this feature beyond experimental until all of the following exist:

1. production owner owns the physical allocation;
2. backend lease is tied to that owner and allocation lifetime;
3. emitted LLVM receives the owner's actual storage pointer;
4. native test demonstrates write-through/read-back via the owner object;
5. all negative tests above execute;
6. ASan/UBSan and O0/O2 compiler matrix pass on the exact source head;
7. independent review confirms owner-lifetime and aliasing semantics;
8. at least Rust and LLVM share and pass the same logical layout fixtures.

Until then, keep the implementation explicitly labelled host/layout prototype.
