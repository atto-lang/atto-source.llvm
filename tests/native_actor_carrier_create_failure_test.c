#define _POSIX_C_SOURCE 200809L
#include "oreslang/runtime/NativeActorScheduler.h"
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>

/* The first actor keeps its sole carrier occupied. Fault-injected failure
 * to start a second carrier must reject independent work without enqueueing
 * it, and a later successful retry must execute before the first unblocks. */
typedef struct {
    atomic_int entered;
    atomic_int release;
    atomic_int other_executed;
} State;
static void require(int ok) { if (!ok) abort(); }
static void deliver(void* opaque, size_t actor, uint64_t message) {
    State* s = (State*)opaque;
    if (actor == 0) {
        require(message == 100);
        atomic_store(&s->entered, 1);
        while (!atomic_load(&s->release)) sched_yield();
    } else {
        require(actor == 1 && message == 200);
        atomic_fetch_add(&s->other_executed, 1);
    }
}
static void unexpected_panic(
        void* opaque, size_t actor, OresNativeActorTerminalFailure failure) {
    (void)opaque;
    (void)actor;
    (void)failure;
    abort();
}
static void until(atomic_int* flag) {
    for (int spins = 0; spins < 2000000 && !atomic_load(flag); ++spins)
        sched_yield();
    require(atomic_load(flag) != 0);
}
int main(void) {
    State state = {0};

    /* Prestart itself fails closed: no work is admitted, and a later retry can
     * complete the startup phase before any actor message exists. */
    OresNativeActorScheduler* prestart =
        ores_native_actor_scheduler_open(2, 2, 2, deliver, &state);
    require(prestart != NULL);
    ores_native_actor_scheduler_test_fail_next_create();
    require(!ores_native_actor_scheduler_prestart_carriers(prestart));
    require(ores_native_actor_scheduler_started_carriers(prestart) == 0);
    require(!ores_native_actor_scheduler_all_carriers_started(prestart));
    require(ores_native_actor_scheduler_accepted(prestart) == 0);
    require(ores_native_actor_scheduler_prestart_carriers(prestart));
    require(ores_native_actor_scheduler_all_carriers_started(prestart));
    require(ores_native_actor_scheduler_started_carriers(prestart) == 2);
    ores_native_actor_scheduler_retire(prestart);
    require(ores_native_actor_scheduler_drain(prestart));
    require(ores_native_actor_scheduler_try_destroy(prestart));

    /* A throughput prestart is not an RT bootstrap. Even with no admitted
     * messages, an already-created carrier set cannot be relabeled as the
     * cold one-way realtime profile after the fact. */
    /* A successful throughput prestart is not an RT bootstrap. Even with
     * no admitted messages, an already-created carrier set cannot be relabeled
     * as the cold one-way realtime profile. */
    OresNativeActorScheduler* promoted =
        ores_native_actor_scheduler_open(1, 1, 1, deliver, &state);
    require(promoted != NULL);
    require(ores_native_actor_scheduler_prestart_carriers(promoted));
    require(ores_native_actor_scheduler_started_carriers(promoted) == 1);
    require(!ores_native_actor_scheduler_prestart_realtime(promoted));
    require(ores_native_actor_scheduler_started_carriers(promoted) == 1);
    ores_native_actor_scheduler_retire(promoted);
    require(ores_native_actor_scheduler_drain(promoted));
    require(ores_native_actor_scheduler_try_destroy(promoted));

    /* A partial ordinary prestart must also stay ordinary. Before this guard,
     * a later RT prestart could retry the missing pthread and silently convert
     * transient resource timing into successful realtime admission. */
    /* A partial ordinary prestart also remains throughput-only. RT admission
     * must reject it without consuming throughput's legitimate retry semantics. */
    OresNativeActorScheduler* partial_ordinary =
        ores_native_actor_scheduler_open(1, 1, 2, deliver, &state);
    require(partial_ordinary != NULL);
    ores_native_actor_scheduler_test_fail_create_after(1);
    require(!ores_native_actor_scheduler_prestart_carriers(partial_ordinary));
    require(ores_native_actor_scheduler_started_carriers(partial_ordinary) == 1);
    require(!ores_native_actor_scheduler_prestart_realtime(partial_ordinary));
    require(ores_native_actor_scheduler_started_carriers(partial_ordinary) == 1);
    require(ores_native_actor_scheduler_prestart_carriers(partial_ordinary));
    require(ores_native_actor_scheduler_started_carriers(partial_ordinary) == 2);
    ores_native_actor_scheduler_retire(partial_ordinary);
    require(ores_native_actor_scheduler_drain(partial_ordinary));
    require(ores_native_actor_scheduler_try_destroy(partial_ordinary));

    /* RT prestart is a one-way bootstrap transition. A failed pthread
     * allocation permanently poisons this scheduler instance; silently
     * succeeding on a later retry would make deadline admission depend on
     * transient host resource timing despite the documented teardown rule. */
    OresNativeActorScheduler* poisoned =
        ores_native_actor_scheduler_open(1, 1, 2, deliver, &state);
    require(poisoned != NULL);
    ores_native_actor_scheduler_test_fail_next_create();
    require(!ores_native_actor_scheduler_prestart_realtime(poisoned));
    require(ores_native_actor_scheduler_started_carriers(poisoned) == 0);
    require(!ores_native_actor_scheduler_prestart_realtime(poisoned));
    require(ores_native_actor_scheduler_started_carriers(poisoned) == 0);

    /* Poison applies to every later admission path, not only another RT
     * prestart call. Before this regression, a normal send could retry
     * pthread_create(), silently recover, and make the failed RT bootstrap
     * resource-timing dependent. */
    OresNativeActorRef poisoned_actor =
        ores_native_actor_scheduler_spawn(poisoned, 0);
    require(poisoned_actor.generation != 0);
    require(ores_native_actor_scheduler_try_send(
        poisoned, poisoned_actor, 99) == ORES_NATIVE_SEND_RESOURCE_EXHAUSTED);
    require(ores_native_actor_scheduler_accepted(poisoned) == 0);
    require(ores_native_actor_scheduler_started_carriers(poisoned) == 0);

    ores_native_actor_scheduler_retire(poisoned);
    require(ores_native_actor_scheduler_drain(poisoned));
    require(ores_native_actor_scheduler_try_destroy(poisoned));

    /* Partial RT bootstrap is the harder case: one carrier exists before the
     * second pthread create fails. That already-started carrier must remain
     * idle until teardown, while every later admission surface stays closed. */
    OresNativeActorScheduler* partial =
        ores_native_actor_scheduler_open_typed_control(
            2, 1, 2, deliver, deliver, unexpected_panic, &state);
    require(partial != NULL);
    ores_native_actor_scheduler_test_fail_create_after(1);
    require(!ores_native_actor_scheduler_prestart_realtime(partial));
    require(ores_native_actor_scheduler_started_carriers(partial) == 1);

    OresNativeActorRef partial_parent =
        ores_native_actor_scheduler_spawn(partial, 0);
    OresNativeActorRef partial_child =
        ores_native_actor_scheduler_spawn(partial, 1);
    require(partial_parent.generation != 0 && partial_child.generation != 0);

    require(ores_native_actor_scheduler_try_send(
        partial, partial_parent, 77) == ORES_NATIVE_SEND_RESOURCE_EXHAUSTED);
    require(!ores_native_actor_scheduler_submit(partial, 0, 77));
    require(!ores_native_actor_scheduler_publish_control(
        partial, partial_parent, 88));
    OresNativeActorTerminalFailure partial_failure = {
        ORES_NATIVE_CONTROL_PANIC, partial_child, 123, 456
    };
    require(!ores_native_actor_scheduler_publish_failure(
        partial, partial_parent, partial_failure));
    require(ores_native_actor_scheduler_accepted(partial) == 0);
    require(ores_native_actor_scheduler_control_completed(partial) == 0);
    require(ores_native_actor_scheduler_rejected(partial) == 4);
    require(ores_native_actor_scheduler_started_carriers(partial) == 1);

    ores_native_actor_scheduler_retire(partial);
    require(ores_native_actor_scheduler_drain(partial));
    require(ores_native_actor_scheduler_poll_done(partial, partial_parent));
    require(ores_native_actor_scheduler_poll_done(partial, partial_child));
    OresNativeActorTerminalState partial_terminal = {0};
    require(ores_native_actor_scheduler_terminal_state(
        partial, partial_parent, &partial_terminal));
    require(partial_terminal.accepted_user_messages == 0);
    require(partial_terminal.processed_user_messages == 0);
    require(ores_native_actor_scheduler_try_destroy(partial));

    OresNativeActorScheduler* s =
        ores_native_actor_scheduler_open(2, 2, 2, deliver, &state);
    require(s != NULL);
    OresNativeActorRef first = ores_native_actor_scheduler_spawn(s, 0);
    OresNativeActorRef second = ores_native_actor_scheduler_spawn(s, 1);
    require(first.scheduler_domain && second.scheduler_domain);
    require(ores_native_actor_scheduler_started_carriers(s) == 0);

    /* The first required carrier fails: no ghost queued task, no carrier. */
    ores_native_actor_scheduler_test_fail_next_create();
    require(ores_native_actor_scheduler_try_send(s, first, 100)
        == ORES_NATIVE_SEND_RESOURCE_EXHAUSTED);
    require(ores_native_actor_scheduler_started_carriers(s) == 0);
    require(ores_native_actor_scheduler_accepted(s) == 0);
    require(ores_native_actor_scheduler_rejected(s) == 1);

    /* Legacy index send must also count a failed creation exactly once. */
    ores_native_actor_scheduler_test_fail_next_create();
    require(!ores_native_actor_scheduler_submit(s, 0, 100));
    require(ores_native_actor_scheduler_rejected(s) == 2);
    require(ores_native_actor_scheduler_accepted(s) == 0);

    require(ores_native_actor_scheduler_try_send(s, first, 100)
        == ORES_NATIVE_SEND_ACCEPTED);
    until(&state.entered);
    require(ores_native_actor_scheduler_started_carriers(s) == 1);

    /* A live but occupied first carrier is not available for actor 1. */
    ores_native_actor_scheduler_test_fail_next_create();
    require(ores_native_actor_scheduler_try_send(s, second, 200)
        == ORES_NATIVE_SEND_RESOURCE_EXHAUSTED);
    require(ores_native_actor_scheduler_accepted(s) == 1);
    require(ores_native_actor_scheduler_rejected(s) == 3);
    require(ores_native_actor_scheduler_started_carriers(s) == 1);
    require(atomic_load(&state.other_executed) == 0);

    require(ores_native_actor_scheduler_try_send(s, second, 200)
        == ORES_NATIVE_SEND_ACCEPTED);
    until(&state.other_executed);
    require(!atomic_load(&state.release));
    require(atomic_load(&state.other_executed) == 1);
    require(ores_native_actor_scheduler_started_carriers(s) == 2);
    require(ores_native_actor_scheduler_accepted(s) == 2);

    require(ores_native_actor_scheduler_stop(s, first));
    require(ores_native_actor_scheduler_stop(s, second));
    ores_native_actor_scheduler_retire(s);
    atomic_store(&state.release, 1);
    require(ores_native_actor_scheduler_drain(s));
    require(ores_native_actor_scheduler_completed(s) == 2);
    require(ores_native_actor_scheduler_rejected(s) == 3);
    require(ores_native_actor_scheduler_try_destroy(s));
    return 0;
}
