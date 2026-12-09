#ifndef ORES_NATIVE_SUSPENSION_RELEASE_AUTHORITY_H
#define ORES_NATIVE_SUSPENSION_RELEASE_AUTHORITY_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

/* Candidate C11 observation primitive. Caller owns domain and quiescence.
 * Not an execution lease, dispatch permission, or reclamation authority. */
enum { ORES_SRA_READY = 1, ORES_SRA_CANCELLED = 2, ORES_SRA_FAILED = 3 };
enum { ORES_SRA_REJECTED = 0, ORES_SRA_PARKED = 1, ORES_SRA_HANDOFF = 2 };
enum { ORES_SRA_BEFORE_RELEASE = 1, ORES_SRA_AFTER_PARK = 2 };
#define ORES_SRA_MAX_EPOCH (UINT64_C(0x7fffffffffffffff) >> 4)
#define ORES_SRA_WINNER UINT64_C(3)
#define ORES_SRA_RELEASED UINT64_C(4)
#define ORES_SRA_RETIRED UINT64_C(8)

typedef _Atomic(uint64_t) OresSuspensionReleaseWord;

/* All operations use C11 sequential consistency. Zero is pristine. */
static inline uint64_t ores_sra_begin(OresSuspensionReleaseWord *word) {
    uint64_t old = atomic_load(word);
    if (old != 0 && !(old & ORES_SRA_RETIRED)) return 0;
    uint64_t epoch = old >> 4;
    if (epoch >= ORES_SRA_MAX_EPOCH) return 0;
    uint64_t next = epoch + 1;
    return atomic_compare_exchange_strong(word, &old, next << 4) ? next : 0;
}

static inline bool ores_sra_active(uint64_t state, uint64_t epoch) {
    return epoch > 0 && epoch <= ORES_SRA_MAX_EPOCH && (state >> 4) == epoch
        && !(state & ORES_SRA_RETIRED);
}

static inline int ores_sra_release(OresSuspensionReleaseWord *word, uint64_t epoch) {
    uint64_t old = atomic_load(word);
    for (;;) {
        if (!ores_sra_active(old, epoch) || (old & ORES_SRA_RELEASED)) return ORES_SRA_REJECTED;
        if (atomic_compare_exchange_strong(word, &old, old | ORES_SRA_RELEASED))
            return (old & ORES_SRA_WINNER) ? ORES_SRA_HANDOFF : ORES_SRA_PARKED;
    }
}

static inline int ores_sra_publish(OresSuspensionReleaseWord *word, uint64_t epoch, int outcome) {
    if (outcome < ORES_SRA_READY || outcome > ORES_SRA_FAILED) return ORES_SRA_REJECTED;
    uint64_t old = atomic_load(word);
    for (;;) {
        if (!ores_sra_active(old, epoch) || (old & ORES_SRA_WINNER)) return ORES_SRA_REJECTED;
        if (atomic_compare_exchange_strong(word, &old, old | (uint64_t)outcome))
            return (old & ORES_SRA_RELEASED) ? ORES_SRA_AFTER_PARK : ORES_SRA_BEFORE_RELEASE;
    }
}

/* Invoke only after independent physical-quiescence authorization. */
static inline bool ores_sra_retire_quiescent(OresSuspensionReleaseWord *word, uint64_t epoch) {
    uint64_t old = atomic_load(word);
    return ores_sra_active(old, epoch) && (old & ORES_SRA_RELEASED) && (old & ORES_SRA_WINNER)
        && atomic_compare_exchange_strong(word, &old, old | ORES_SRA_RETIRED);
}
#endif
