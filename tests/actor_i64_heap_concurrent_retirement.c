/* Real scalar-heap host refinement. The supervisor retains a sentinel loan
 * and joins all callers before the final destroy. Never race a raw pointer
 * against physical free; that is outside this ABI's ownership contract. */
#define _POSIX_C_SOURCE 200809L
#include "oreslang/runtime/ActorOwnedI64Heap.h"
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>

struct release_job {
    OresActorI64Heap *heap;
    OresActorLoan loan;
    pthread_barrier_t *start;
};

static void rendezvous(pthread_barrier_t *barrier) {
    int r = pthread_barrier_wait(barrier);
    assert(r == 0 || r == PTHREAD_BARRIER_SERIAL_THREAD);
}

static void *release_worker(void *arg) {
    struct release_job *job = arg;
    rendezvous(job->start);
    ores_actor_i64_heap_release(job->heap, job->loan);
    return NULL;
}

int main(void) {
    const unsigned rounds = 128;
    unsigned releases = 0, denied = 0, destroyed = 0;
    for (unsigned i = 0; i < rounds; ++i) {
        OresActorI64Heap *heap = ores_actor_i64_heap_open(12, i + 1, 4);
        assert(heap);
        OresActorTurn turn = ores_actor_i64_heap_enter(heap, 12, i + 1);
        OresActorSlot slot = ores_actor_i64_heap_new(heap, turn, 42);
        OresActorLoan sentinel = ores_actor_i64_heap_borrow(heap, turn, slot);
        pthread_barrier_t start;
        assert(pthread_barrier_init(&start, NULL, 4) == 0);
        struct release_job jobs[3];
        pthread_t workers[3];
        for (unsigned j = 0; j < 3; ++j) {
            jobs[j] = (struct release_job){heap, ores_actor_i64_heap_borrow(heap, turn, slot), &start};
            assert(pthread_create(&workers[j], NULL, release_worker, &jobs[j]) == 0);
        }
        ores_actor_i64_heap_leave(heap, turn);
        /* Alternate release racing with retirement and release after an
         * already committed retirement. Sentinel prevents any final free. */
        if (i % 2 == 0) ores_actor_i64_heap_retire(heap);
        rendezvous(&start);
        if (i % 2 != 0) ores_actor_i64_heap_retire(heap);
        assert(!ores_actor_i64_heap_try_destroy(heap));
        ++denied;
        for (unsigned j = 0; j < 3; ++j) {
            assert(pthread_join(workers[j], NULL) == 0);
            ++releases;
        }
        assert(pthread_barrier_destroy(&start) == 0);
        assert(!ores_actor_i64_heap_try_destroy(heap));
        ++denied;
        /* All external callers fenced; no thread retains a live loan or
         * may enter the raw heap API after this final supervisor release. */
        ores_actor_i64_heap_release(heap, sentinel);
        ++releases;
        assert(ores_actor_i64_heap_try_destroy(heap));
        ++destroyed;
    }
    assert(releases == 512 && denied == 256 && destroyed == 128);
    printf("LLVM_CONCURRENT_RETIREMENT rounds=%u releases=%u denied=%u destroyed=%u\n",
           rounds, releases, denied, destroyed);
    return 0;
}
