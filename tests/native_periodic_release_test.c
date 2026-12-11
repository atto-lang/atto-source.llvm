#include "oreslang/runtime/NativePeriodicRelease.h"
#include <assert.h>
#include <inttypes.h>
#include <stdio.h>

int main(void) {
    uint64_t cases = 0;
    OresNativePeriodicRelease result;
    for (uint64_t epoch = 0; epoch < 8; ++epoch)
        for (uint64_t period = 1; period <= 32; ++period)
            for (uint64_t last = 0; last <= 16; ++last)
                for (uint64_t elapsed = 0; elapsed <= 128; ++elapsed) {
                    uint64_t expected = last + 1;
                    while ((expected + 1) * period <= elapsed) ++expected;
                    assert(ores_native_periodic_next(epoch, period, last,
                        epoch + elapsed, &result));
                    assert(result.index == expected);
                    assert(result.release_ns == epoch + expected * period);
                    assert(result.skipped == expected - last - 1);
                    ++cases;
                }
    const uint64_t limit = (uint64_t)INT64_MAX;
    result = (OresNativePeriodicRelease){11, 22, 33};
    assert(!ores_native_periodic_next(0, 0, 0, 0, &result));
    assert(!ores_native_periodic_next(1, 1, 0, 0, &result));
    assert(!ores_native_periodic_next(0, 1, limit, 0, &result));
    assert(!ores_native_periodic_next(0, limit, 1, 0, &result));
    assert(!ores_native_periodic_next(limit, 1, 0, limit, &result));
    assert(!ores_native_periodic_next(0, 1, 0, limit + 1, &result));
    assert(!ores_native_periodic_next(0, 1, 0, 0, NULL));
    assert(!ores_native_periodic_next(0, 1, 0, limit, &result));
    assert(!ores_native_periodic_next(0, 1, limit - 1, 0, &result));
    assert(result.index == 11 && result.release_ns == 22 && result.skipped == 33);
    assert(ores_native_periodic_next(0, 1, 0, limit - 1, &result));
    assert(result.index == limit - 1 && result.release_ns == limit - 1 && result.skipped == limit - 2);
    printf("NATIVE_PERIODIC_RELEASE_PASS cases=%" PRIu64 " boundary=11\n", cases);
    return 0;
}
