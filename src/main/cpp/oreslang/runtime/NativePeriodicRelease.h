#pragma once
#include <stdint.h>

/* Pure host arithmetic. All values use signed-64-bit nonnegative nanoseconds
 * to match the Java runtime and portable timing oracle. Output is unchanged
 * on rejection. First release index is 1 (epoch + period). */
typedef struct {
    uint64_t index;
    uint64_t release_ns;
    uint64_t skipped;
} OresNativePeriodicRelease;

static inline int ores_native_periodic_next(
        uint64_t epoch, uint64_t period, uint64_t last, uint64_t now,
        OresNativePeriodicRelease* out) {
    const uint64_t limit = (uint64_t)INT64_MAX;
    if (!out || epoch > now || now > limit || period == 0 ||
            period > limit || last >= limit) return 0;
    const uint64_t next = last + 1;
    const uint64_t due = (now - epoch) / period;
    const uint64_t index = due > next ? due : next;
    // Publishing a release requires a representable successor cursor.
    if (index >= limit || index > (limit - epoch) / period) return 0;
    *out = (OresNativePeriodicRelease){index, epoch + index * period, index - next};
    return 1;
}
