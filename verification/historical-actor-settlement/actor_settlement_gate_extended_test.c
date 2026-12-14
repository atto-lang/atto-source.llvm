/* Exhaustive representative C truth-value classes; not runtime refinement. */
#include "SourceActorSettlementV1.h"
#include <assert.h>
#include <limits.h>
#include <stdio.h>

static unsigned evaluate(unsigned count, unsigned admitted, unsigned *witnesses) {
    const int values[] = {INT_MIN, -1, 0, 1, INT_MAX};
    unsigned limit = 1;
    for (unsigned i = 0; i < count; ++i) limit *= 5;
    for (unsigned n = 0; n < limit; ++n) {
        unsigned digits = n, truth = 0;
        int a[5] = {0};
        for (unsigned i = 0; i < count; ++i) {
            a[i] = values[digits % 5];
            digits /= 5;
            truth |= (unsigned)(a[i] != 0) << i;
        }
        int actual = count == 5 ? ores_source_sync_commit_allowed(a[0],a[1],a[2],a[3],a[4])
                                : ores_source_reclaim_allowed(a[0],a[1],a[2],a[3]);
        int expected = truth == admitted;
        assert(!!actual == expected);
        /* A model omitting each individual condition must differ somewhere. */
        for (unsigned i = 0; i < count; ++i) {
            unsigned mask = ((1u << count) - 1) ^ (1u << i);
            if (((truth & mask) == (admitted & mask)) != expected) ++witnesses[i];
        }
    }
    for (unsigned i = 0; i < count; ++i) assert(witnesses[i] > 0);
    return limit;
}

int main(void) {
    unsigned commit_witnesses[5] = {0}, reclaim_witnesses[4] = {0};
    unsigned commit = evaluate(5, 16, commit_witnesses);
    unsigned reclaim = evaluate(4, 1, reclaim_witnesses);
    unsigned witnesses = 0;
    for (unsigned i = 0; i < 5; ++i) witnesses += commit_witnesses[i];
    for (unsigned i = 0; i < 4; ++i) witnesses += reclaim_witnesses[i];
    printf("SETTLEMENT_EXTENDED_PASS commit=%u reclaim=%u omission_controls=9 witnesses=%u\n", commit, reclaim, witnesses);
}
