#ifndef ATTO_IMAGE_IDENTITY_V1_H
#define ATTO_IMAGE_IDENTITY_V1_H
#include <stdint.h>
#include <stdatomic.h>

/* Process-local monotonically issued identities. Zero is never issued.
 * Exhaustion is permanent; failure leaves the output unchanged. This
 * counter grants identity only, not publication or object lifetime. */
static inline int atto_image_identity_claim_v1(atomic_uint_fast64_t* last, uint64_t* out) {
    uint_fast64_t seen = atomic_load_explicit(last, memory_order_relaxed);
    for (;;) {
        if (seen >= UINT64_MAX) return 0;
        const uint_fast64_t next = seen + 1;
        if (atomic_compare_exchange_weak_explicit(last, &seen, next,
                memory_order_relaxed, memory_order_relaxed)) {
            *out = (uint64_t)next;
            return 1;
        }
    }
}
#endif
