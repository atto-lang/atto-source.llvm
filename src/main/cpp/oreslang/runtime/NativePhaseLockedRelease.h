#pragma once
#include <stdint.h>

/* Host timing arithmetic only; no timer registration or dispatch authority.
 * Same nonnegative signed-64 domain as Java PhaseLockedIntervalSchedule.
 * Index 0 is the initial cursor; the first release is index 1. Failure leaves
 * the caller's result unchanged. No allocation, clock read or signed overflow. */
typedef struct {
    uint64_t index;
    uint64_t delay_ns;
    uint64_t skipped;
} OresNativePhaseLockedRelease;

static inline int ores_native_phase_locked_next(
        uint64_t period, uint64_t last, uint64_t elapsed,
        OresNativePhaseLockedRelease* out) {
    const uint64_t max = INT64_MAX;
    if (!out || !period || period > max || last >= max || elapsed > max)
        return 0;
    const uint64_t next = last + 1;
    const uint64_t due = elapsed / period;
    const uint64_t index = next > due ? next : due;
    if (index >= max || index > max / period) return 0;
    const uint64_t release = index * period;
    *out = (OresNativePhaseLockedRelease){index,
        release > elapsed ? release - elapsed : 0, index - next};
    return 1;
}
