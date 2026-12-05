/*
 * Production native VM test: a checked ID is passed through root CONTROL
 * ready/done continuations as an integer identity, never a host pointer.
 */
#include "oreslang/runtime/SourceActorBootstrap.h"
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static atomic_uint_fast64_t current_id;
static atomic_uint_fast64_t previous_id;
static atomic_int ctor_count;
static atomic_int ready_calls;
static atomic_int done_calls;

static void check(int ok) {
    if (!ok) {
        fputs("SOURCE_ACTOR_CHECKED_ID_AWAIT_INVARIANT_FAILED\n", stderr);
        abort();
    }
}
static void init(OresActorI64Heap* heap, uint64_t domain, uint64_t epoch) {
    check(heap && domain && epoch);
    atomic_fetch_add_explicit(&ctor_count, 1, memory_order_release);
}
static int64_t receive(OresActorI64Heap* heap, uint64_t domain,
                       uint64_t epoch, int64_t payload) {
    check(heap && domain && epoch);
    return payload;
}
static int64_t ready_continuation(OresSourceActorId id) {
    const OresSourceActorId current =
        atomic_load_explicit(&current_id, memory_order_acquire);
    const OresSourceActorId previous =
        atomic_load_explicit(&previous_id, memory_order_acquire);
    check(id == current && id != 0);
    check(oreslang_source_actor_ready_status_id(id)
          == ORES_SOURCE_ACTOR_STARTUP_READY);
    if (previous) {
        check(oreslang_source_actor_ready_status_id(previous) == -1);
        check(!oreslang_source_actor_try_send_id(previous, 9));
    }
    check(oreslang_source_actor_try_send_id(id, 5));
    atomic_fetch_add_explicit(&ready_calls, 1, memory_order_acq_rel);
    return 43;
}
static int64_t done_continuation(OresSourceActorId id) {
    const OresSourceActorId current =
        atomic_load_explicit(&current_id, memory_order_acquire);
    check(id == current && id != 0);
    check(!oreslang_source_actor_try_send_id(id, 7));
    check(!oreslang_source_actor_try_request_stop_id(id));
    atomic_fetch_add_explicit(&done_calls, 1, memory_order_acq_rel);
    return 44;
}

typedef struct { OresSourceActorId id; int outcome; } BlockingObserver;
static void* wait_blocking(void* opaque) {
    BlockingObserver* observer = opaque;
    observer->outcome = oreslang_source_actor_wait_ready_blocking_id(observer->id);
    return NULL;
}
static void* join_blocking(void* opaque) {
    OresSourceActorId id = *(OresSourceActorId*)opaque;
    oreslang_source_actor_join_done_id(id);
    return NULL;
}
static int64_t reject_carrier(OresActorI64Heap* heap, uint64_t domain,
                              uint64_t epoch, int64_t payload) {
    check(heap && domain && epoch);
    OresSourceActorId id = atomic_load_explicit(&current_id, memory_order_acquire);
    check(oreslang_source_actor_wait_ready_blocking_id(id) == -1);
    atomic_fetch_add_explicit(&ready_calls, 1, memory_order_release);
    return payload;
}
static void test_blocking_ready(void) {
    for (int publishing = 0; publishing < 2; ++publishing) {
        oreslang_source_actor_test_hold_initialization(!publishing);
        oreslang_source_actor_test_hold_readiness_publication(publishing);
        OresSourceActorId id = oreslang_source_actor_spawn_id(init, receive, 1);
        if (publishing) {
            while (!oreslang_source_actor_test_readiness_publication_entered()) sched_yield();
        } else {
            while (!oreslang_source_actor_test_initialization_entered()) sched_yield();
        }
        BlockingObserver first = {id, -2}, second = {id, -2};
        pthread_t a, b, joiner;
        check(pthread_create(&a, NULL, wait_blocking, &first) == 0);
        check(pthread_create(&b, NULL, wait_blocking, &second) == 0);
        while (oreslang_source_actor_test_blocking_ready_waiters(id) != 2) sched_yield();
        check(oreslang_source_actor_wait_ready_blocking_id(id) == -1);
        oreslang_source_actor_request_stop_id(id);
        check(pthread_create(&joiner, NULL, join_blocking, &id) == 0);
        while (!oreslang_source_actor_test_join_claimed(id)) sched_yield();
        check(oreslang_source_actor_wait_ready_blocking_id(id) == -1);
        if (publishing) oreslang_source_actor_test_hold_readiness_publication(0);
        else oreslang_source_actor_test_hold_initialization(0);
        check(pthread_join(a, NULL) == 0);
        check(pthread_join(b, NULL) == 0);
        check(pthread_join(joiner, NULL) == 0);
        check(first.outcome == ORES_SOURCE_ACTOR_STARTUP_TERMINATED_BEFORE_READY);
        check(second.outcome == ORES_SOURCE_ACTOR_STARTUP_TERMINATED_BEFORE_READY);
        check(oreslang_source_actor_wait_ready_blocking_id(id) == -1);
    }
    OresSourceActorId id = oreslang_source_actor_spawn_id(init, reject_carrier, 1);
    atomic_store_explicit(&current_id, id, memory_order_release);
    check(oreslang_source_actor_wait_ready_blocking_id(id) == ORES_SOURCE_ACTOR_STARTUP_READY);
    check(oreslang_source_actor_try_send_id(id, 7));
    while (atomic_load_explicit(&ready_calls, memory_order_acquire) != 17) sched_yield();
    oreslang_source_actor_stop_id(id);
    puts("SOURCE_ACTOR_BLOCKING_READY_ID_PASS|cancel_windows=2|cancel_observers=4|limit_denials=2|late_denials=2|carrier_denials=1");
}

int main(void) {
    oreslang_source_actor_test_force_address_reuse(1);
    OresSourceActorId previous = 0;
    for (unsigned i = 0; i < 16; ++i) {
        const OresSourceActorId current = oreslang_source_actor_spawn_id(
            init, receive, 1);
        check(current && current > previous);
        check(oreslang_source_actor_test_address_reuses() == i);
        atomic_store_explicit(&current_id, current, memory_order_release);
        atomic_store_explicit(&previous_id, previous, memory_order_release);
        const int64_t ready = oreslang_source_actor_await_ready_id(
            current, ready_continuation, UINT64_C(0x1000) + i);
        check(ready == 43);
        oreslang_source_actor_request_stop_id(current);
        const int64_t done = oreslang_source_actor_await_done_id(
            current, done_continuation, UINT64_C(0x2000) + i);
        check(done == 44);
        check(oreslang_source_actor_ready_status_id(current) == -1);
        check(!oreslang_source_actor_try_send_id(current, 5));
        check(!oreslang_source_actor_try_request_stop_id(current));
        previous = current;
    }
    check(atomic_load_explicit(&ctor_count, memory_order_acquire) == 16);
    check(atomic_load_explicit(&ready_calls, memory_order_acquire) == 16);
    check(atomic_load_explicit(&done_calls, memory_order_acquire) == 16);
    check(oreslang_source_actor_test_address_reuses() == 15);
    oreslang_source_actor_test_force_address_reuse(0);
    puts("SOURCE_ACTOR_CHECKED_ID_AWAIT_PASS|actors=16|reused_addresses=15|ready_callbacks=16|done_callbacks=16|physical_joins=16");
    test_blocking_ready();
    return 0;
}
