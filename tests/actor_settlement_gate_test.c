#include "SourceActorSettlementV1.h"
#include <assert.h>
#include <stdio.h>
int main(void) {
    unsigned sync = 0, retire = 0, mutants = 0;
    for (unsigned i = 0; i < 32; ++i) {
        int f = !!(i & 1), l = !!(i & 2), s = !!(i & 4), v = !!(i & 8), ok = !!(i & 16);
        int expected = i == 16;
        assert(!!ores_source_sync_commit_allowed(f,l,s,v,ok) == expected);
        mutants += ((!!(!f && !l && !s && !v)) != expected);
        ++sync;
    }
    for (unsigned i = 0; i < 16; ++i) {
        int d = !!(i & 1), r = !!(i & 2), s = !!(i & 4), v = !!(i & 8);
        int expected = i == 1;
        assert(!!ores_source_reclaim_allowed(d,r,s,v) == expected);
        mutants += ((!!(d && !s && !v)) != expected);
        ++retire;
    }
    assert(mutants == 2);
    printf("sync=%u retire=%u mutation_witnesses=%u\n", sync, retire, mutants);
}
