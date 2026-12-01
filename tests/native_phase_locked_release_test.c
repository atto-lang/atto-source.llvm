#include "NativePhaseLockedRelease.h"
#include <stdio.h>
#include <stdlib.h>

static void check(int ok) { if (!ok) abort(); }

static void rejected(uint64_t period, uint64_t last, uint64_t elapsed) {
    OresNativePhaseLockedRelease r = {7, 8, 9};
    check(!ores_native_phase_locked_next(period, last, elapsed, &r));
    check(r.index == 7 && r.delay_ns == 8 && r.skipped == 9);
}

int main(void) {
    unsigned cases = 0;
    for (uint64_t p = 1; p <= 16; ++p) {
        for (uint64_t last = 0; last <= 24; ++last) {
            for (uint64_t elapsed = 0; elapsed <= 256; ++elapsed) {
                /* Independent bounded enumeration, not the quotient formula. */
                uint64_t index = last + 1, release = index * p;
                while (release + p <= elapsed) { ++index; release += p; }
                OresNativePhaseLockedRelease r = {0};
                check(ores_native_phase_locked_next(p, last, elapsed, &r));
                check(r.index == index && r.skipped == index - last - 1);
                check(r.delay_ns == (release > elapsed ? release - elapsed : 0));
                ++cases;
            }
        }
    }
    const uint64_t m = INT64_MAX;
    rejected(0, 0, 0);
    rejected(m + 1, 0, 0);
    rejected(1, m, 0);
    rejected(1, 0, m + 1);
    rejected(1, 0, m);
    rejected(1, m - 1, m - 1);
    rejected(m, 1, 0);
    check(!ores_native_phase_locked_next(1, 0, 0, NULL));
    OresNativePhaseLockedRelease r = {0};
    check(ores_native_phase_locked_next(1, 0, m - 1, &r));
    check(r.index == m - 1 && r.delay_ns == 0 && r.skipped == m - 2);
    check(ores_native_phase_locked_next(m, 0, 0, &r));
    check(r.index == 1 && r.delay_ns == m && r.skipped == 0);
    printf("PHASE_LOCKED_RELEASE_PASS enumerated=%u boundaries=10\n", cases);
    return 0;
}
