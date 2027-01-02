#define _POSIX_C_SOURCE 200809L
#include "oreslang/runtime/NativeActorScheduler.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, \
    "REENTRANT_DATA_FAIL %s:%d: %s\n",__FILE__,__LINE__,#x); abort(); } } while (0)

typedef struct {
    OresNativeActorScheduler* scheduler;
    OresNativeActorRef actor;
    OresNativeRetainedDataTicket retained[4];
    OresNativeWakeTicket wakes[4];
    atomic_uint started, resumed, cleaned, executing;
    int cancel;
} Fixture;

static void wait_mask(atomic_uint* mask, unsigned expected) {
    for (int i = 0; i < 5000; ++i) {
        if (atomic_load_explicit(mask, memory_order_acquire) == expected) return;
        const struct timespec delay = {0, 1000000};
        nanosleep(&delay, NULL);
    }
    fprintf(stderr, "timed out: mask=%u expected=%u\n", atomic_load(mask), expected);
    abort();
}
static void enter(Fixture* f, size_t slot) {
    CHECK(slot == 0);
    CHECK(ores_native_actor_scheduler_is_current_actor(f->scheduler, f->actor));
    CHECK(atomic_exchange(&f->executing, 1) == 0);
}
static void leave(Fixture* f) { CHECK(atomic_exchange(&f->executing, 0) == 1); }

static void data(void* raw, size_t slot, uint64_t payload) {
    Fixture* f = raw;
    enter(f, slot);
    CHECK(payload >= 1 && payload <= 4);
    size_t i = (size_t)payload - 1;
    CHECK(!(atomic_load(&f->started) & (1u << i)));
    if (!f->cancel) {
        CHECK(ores_native_actor_scheduler_reserve_wake(f->scheduler,
            f->actor, f->actor, payload, 1, 1, payload, &f->wakes[i]));
        CHECK(ores_native_actor_scheduler_transfer_wake(f->scheduler, f->wakes[i]));
    }
    CHECK(ores_native_actor_scheduler_retain_current_data(f->scheduler, &f->retained[i]));
    CHECK(!ores_native_actor_scheduler_retain_current_data(f->scheduler, &(OresNativeRetainedDataTicket){0}));
    atomic_fetch_or_explicit(&f->started, 1u << i, memory_order_release);
    leave(f);
}
static void wake(void* raw, size_t slot, OresNativeWakeTicket ticket, OresNativeWakeOutcome outcome) {
    Fixture* f = raw;
    enter(f, slot);
    CHECK(outcome == ORES_NATIVE_WAKE_READY);
    CHECK(ores_native_actor_scheduler_is_current_wake(f->scheduler, ticket));
    CHECK(ticket.continuation_slot >= 1 && ticket.continuation_slot <= 4);
    size_t i = (size_t)ticket.continuation_slot - 1;
    CHECK(ticket.slot_generation == f->wakes[i].slot_generation);
    OresNativeRetainedDataTicket forged = f->retained[i];
    ++forged.slot_generation;
    CHECK(!ores_native_actor_scheduler_complete_retained_data(f->scheduler, forged));
    CHECK(ores_native_actor_scheduler_complete_retained_data(f->scheduler, f->retained[i]));
    CHECK(!ores_native_actor_scheduler_complete_retained_data(f->scheduler, f->retained[i]));
    atomic_fetch_or_explicit(&f->resumed, 1u << i, memory_order_release);
    leave(f);
}
static int cleanup(void* raw, size_t slot, OresNativeRetainedDataTicket ticket) {
    Fixture* f = raw;
    enter(f, slot);
    CHECK(f->cancel);
    size_t i = 0;
    while (i < 4 && f->retained[i].execution_id != ticket.execution_id) ++i;
    CHECK(i < 4 && f->retained[i].slot_generation == ticket.slot_generation
        && f->retained[i].slot == ticket.slot);
    CHECK(!(atomic_fetch_or_explicit(&f->cleaned, 1u << i, memory_order_release) & (1u << i)));
    leave(f);
    return 1;
}
static void start(Fixture* f, size_t limit) {
    f->scheduler = ores_native_actor_scheduler_open_with_wakes(1, 8, 4, data, NULL, NULL, wake, f);
    CHECK(f->scheduler);
    CHECK(ores_native_actor_scheduler_configure_retained_cleanup(f->scheduler, cleanup));
    CHECK(!ores_native_actor_scheduler_spawn_with_receive_limit(f->scheduler, 0, 0).scheduler_domain);
    CHECK(!ores_native_actor_scheduler_spawn_with_receive_limit(f->scheduler, 0, 9).scheduler_domain);
    f->actor = ores_native_actor_scheduler_spawn_with_receive_limit(f->scheduler, 0, limit);
    CHECK(f->actor.scheduler_domain);
}
static void publish(Fixture* f, size_t i) {
    CHECK(ores_native_actor_scheduler_publish_wake(f->scheduler, f->wakes[i], ORES_NATIVE_WAKE_READY)
        == ORES_NATIVE_WAKE_PUBLISHED);
}
static void finish(Fixture* f, unsigned processed, unsigned abandoned) {
    CHECK(ores_native_actor_scheduler_wait_done(f->scheduler, f->actor));
    OresNativeActorTerminalState state = {0};
    CHECK(ores_native_actor_scheduler_terminal_state(f->scheduler, f->actor, &state));
    CHECK(state.accepted_user_messages == processed + abandoned);
    CHECK(state.processed_user_messages == processed);
    CHECK(state.abandoned_user_messages == abandoned);
    CHECK(!ores_native_actor_scheduler_retained_data_count(f->scheduler, f->actor));
    ores_native_actor_scheduler_retire(f->scheduler);
    CHECK(ores_native_actor_scheduler_drain(f->scheduler));
    CHECK(ores_native_actor_scheduler_try_destroy(f->scheduler));
}
static void concurrent(void) {
    Fixture f = {0};
    start(&f, 3);
    for (uint64_t i = 1; i <= 4; ++i)
        CHECK(ores_native_actor_scheduler_send(f.scheduler, f.actor, i));
    wait_mask(&f.started, 7);
    CHECK(ores_native_actor_scheduler_retained_data_count(f.scheduler, f.actor) == 3);
    publish(&f, 1); /* out-of-order WAKE frees exactly one logical permit */
    wait_mask(&f.resumed, 2);
    wait_mask(&f.started, 15);
    CHECK(ores_native_actor_scheduler_retained_data_count(f.scheduler, f.actor) == 3);
    publish(&f, 3);
    publish(&f, 0);
    publish(&f, 2);
    wait_mask(&f.resumed, 15);
    CHECK(ores_native_actor_scheduler_drain(f.scheduler));
    CHECK(ores_native_actor_scheduler_accepted(f.scheduler) == 8);
    CHECK(ores_native_actor_scheduler_completed(f.scheduler) == 8);
    CHECK(ores_native_actor_scheduler_stop_sealed(f.scheduler, f.actor));
    finish(&f, 4, 0);
}
static void stop_all(void) {
    Fixture f = {0};
    f.cancel = 1;
    start(&f, 3);
    for (uint64_t i = 1; i <= 3; ++i)
        CHECK(ores_native_actor_scheduler_send(f.scheduler, f.actor, i));
    wait_mask(&f.started, 7);
    CHECK(ores_native_actor_scheduler_retained_data_count(f.scheduler, f.actor) == 3);
    CHECK(ores_native_actor_scheduler_stop_sealed(f.scheduler, f.actor));
    wait_mask(&f.cleaned, 7);
    finish(&f, 0, 3);
}
int main(void) {
    concurrent();
    stop_all();
    puts("PASS logical concurrent receive permits, out-of-order WAKE, exclusive carrier and STOP cleanup");
}
