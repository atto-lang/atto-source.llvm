#pragma once
/* Internal C11 caller identity, scoped to the scheduler translation unit.
 * Lifetime identity, not an OS thread handle. No fork/reload migration.
 * The same translation unit must bind and compare. Foreign comparisons
 * never allocate an identity. UINT64_MAX is an exhausted sentinel. */
#include <stdint.h>
#include <stdatomic.h>
static _Atomic(uint64_t) ores_caller_identity_next = 1;
static _Thread_local uint64_t ores_caller_identity_local;
static inline uint64_t ores_native_caller_identity_bind(void) {
    if (ores_caller_identity_local) return ores_caller_identity_local;
    uint64_t n = atomic_load_explicit(&ores_caller_identity_next, memory_order_relaxed);
    while (n != 0 && n != UINT64_MAX) {
        if (atomic_compare_exchange_weak_explicit(&ores_caller_identity_next, &n, n + 1,
                memory_order_relaxed, memory_order_relaxed)) {
            ores_caller_identity_local = n;
            return n;
        }
    }
    return 0;
}
static inline int ores_native_caller_identity_matches(uint64_t owner) {
    return owner != 0 && owner == ores_caller_identity_local;
}
