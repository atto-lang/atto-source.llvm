#include "oreslang/runtime/AttoImageIdentityV1.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"line %d: %s\n",__LINE__,#x); exit(1); } } while (0)
enum { WORKERS = 8, ATTEMPTS = 4096 };
typedef struct { atomic_uint_fast64_t* last; uint64_t ids[ATTEMPTS]; size_t count; } worker;
static void* issue(void* raw) {
    worker* w = raw;
    for (size_t i = 0; i < ATTEMPTS; ++i) {
        uint64_t id = 0;
        if (atto_image_identity_claim_v1(w->last, &id)) {
            CHECK(id != 0);
            w->ids[w->count++] = id;
        } else CHECK(id == 0);
    }
    return NULL;
}
static int compare(const void* a, const void* b) {
    const uint64_t x = *(const uint64_t*)a, y = *(const uint64_t*)b;
    return (x > y) - (x < y);
}
static void exercise(uint64_t start, size_t expected) {
    atomic_uint_fast64_t last;
    atomic_init(&last, start);
    worker* w = calloc(WORKERS, sizeof *w); CHECK(w);
    uint64_t* ids = calloc(WORKERS * ATTEMPTS, sizeof *ids); CHECK(ids);
    pthread_t threads[WORKERS];
    for (size_t i = 0; i < WORKERS; ++i) {
        w[i].last = &last;
        CHECK(!pthread_create(&threads[i], NULL, issue, &w[i]));
    }
    size_t count = 0;
    for (size_t i = 0; i < WORKERS; ++i) {
        CHECK(!pthread_join(threads[i], NULL));
        for (size_t j = 0; j < w[i].count; ++j) ids[count++] = w[i].ids[j];
    }
    CHECK(count == expected);
    qsort(ids, count, sizeof *ids, compare);
    for (size_t i = 0; i < count; ++i) CHECK(ids[i] == start + i + 1);
    CHECK(atomic_load_explicit(&last, memory_order_relaxed) == start + count);
    if (start + count == UINT64_MAX) {
        uint64_t sentinel = 42;
        CHECK(!atto_image_identity_claim_v1(&last, &sentinel) && sentinel == 42);
    }
    free(ids); free(w);
}
int main(void) {
    exercise(0, WORKERS * ATTEMPTS);
    exercise(UINT64_MAX - 127, 127);
    exercise(UINT64_MAX, 0);
    puts("ATTO_IMAGE_IDENTITY: 32768 ordinary, 127 final identities, exhaustion PASS");
    return 0;
}
