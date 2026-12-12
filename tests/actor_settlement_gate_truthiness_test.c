/* Exhaustive bounded refinement of the Boolean contract over noncanonical C flags. */
#include "SourceActorSettlementV1.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>

static const int values[] = {INT_MIN, -2, -1, 0, 1, 2, INT_MAX};
enum { N = sizeof(values) / sizeof(values[0]) };

static unsigned mask(const int *flags, unsigned count) {
    unsigned result = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (flags[i] != 0) result |= 1u << i;
    }
    return result;
}

int main(void) {
    unsigned sync = 0, reclaim = 0, sync_allowed = 0, reclaim_allowed = 0;
    unsigned missing_vm = 0, missing_retained = 0;
    for (unsigned a = 0; a < N; ++a)
    for (unsigned b = 0; b < N; ++b)
    for (unsigned c = 0; c < N; ++c)
    for (unsigned d = 0; d < N; ++d)
    for (unsigned e = 0; e < N; ++e) {
        const int flags[] = {values[a], values[b], values[c], values[d], values[e]};
        const unsigned bits = mask(flags, 5);
        const int expected = bits == 16u;
        const int actual = ores_source_sync_commit_allowed(flags[0], flags[1], flags[2], flags[3], flags[4]);
        if (actual != expected) return EXIT_FAILURE;
        ++sync;
        sync_allowed += (unsigned)expected;
        missing_vm += ((bits & 15u) == 0u) != expected;
    }
    for (unsigned a = 0; a < N; ++a)
    for (unsigned b = 0; b < N; ++b)
    for (unsigned c = 0; c < N; ++c)
    for (unsigned d = 0; d < N; ++d) {
        const int flags[] = {values[a], values[b], values[c], values[d]};
        const unsigned bits = mask(flags, 4);
        const int expected = bits == 1u;
        const int actual = ores_source_reclaim_allowed(flags[0], flags[1], flags[2], flags[3]);
        if (actual != expected) return EXIT_FAILURE;
        ++reclaim;
        reclaim_allowed += (unsigned)expected;
        missing_retained += ((bits & 13u) == 1u) != expected;
    }
    if (sync != 16807 || reclaim != 2401 || sync_allowed != 6 || reclaim_allowed != 6 || missing_vm != 1 || missing_retained != 36) return EXIT_FAILURE;
    printf("sync=%u reclaim=%u sync_allowed=%u reclaim_allowed=%u missing_vm=%u missing_retained=%u\n",
           sync, reclaim, sync_allowed, reclaim_allowed, missing_vm, missing_retained);
    return EXIT_SUCCESS;
}
