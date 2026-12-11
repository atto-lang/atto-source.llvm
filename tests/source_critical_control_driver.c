/* Test-only link adapter. The two compiled guest activations are unchanged. */
#define _POSIX_C_SOURCE 200809L
#include "oreslang/runtime/NativeActorScheduler.h"
#include "oreslang/runtime/SourceContinuation.h"

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <time.h>

static OresNativeActorScheduler* scheduler;
static OresNativeActorRef observer;
static void (*guest_message)(void*, size_t, uint64_t);
static atomic_int holder_entered, waiter_parked, observer_ran;
static pthread_t holder_thread;

OresNativeActorScheduler* atto_test_real_scheduler_open(const OresNativeActorSchedulerOptions*);
int atto_test_real_continuation_arm(void*, uint32_t, uint32_t, uint32_t, int64_t);

static void message(void* scope, size_t lane, uint64_t payload) {
    if (lane != 2) {
        guest_message(scope, lane, payload);
        return;
    }
    assert(payload == 1);
    assert(atomic_load(&holder_entered) && atomic_load(&waiter_parked));
    assert(!atomic_load(&observer_ran));
    assert(!pthread_equal(holder_thread, pthread_self()));
    fputs("observer-ran-while-guard-held\n", stderr);
    fflush(stderr);
    atomic_store(&observer_ran, 1);
}

OresNativeActorScheduler* ores_native_actor_scheduler_open_with_options(
        const OresNativeActorSchedulerOptions* options) {
    assert(options && options->actor_count == 2);
    OresNativeActorSchedulerOptions controlled = *options;
    controlled.actor_count = 3;
    controlled.workers = 2;
    guest_message = controlled.on_message;
    controlled.on_message = message;
    scheduler = atto_test_real_scheduler_open(&controlled);
    assert(scheduler);
    observer = ores_native_actor_scheduler_spawn(scheduler, 2);
    assert(observer.generation);
    return scheduler;
}

int oreslang_source_continuation_arm(void* scope, uint32_t lane, uint32_t pc,
                                   uint32_t operation, int64_t value) {
    const int status = atto_test_real_continuation_arm(scope, lane, pc, operation, value);
    if (operation != ORES_SOURCE_CONT_CRITICAL) return status;
    if (lane == ORES_SOURCE_CONT_CHILD) {
        assert(status == ORES_SOURCE_CONT_ENTERED);
        holder_thread = pthread_self();
        assert(!atomic_exchange(&holder_entered, 1));
        fputs("holder-entered\n", stderr);
        fflush(stderr);
        const struct timespec pause = {0, 1000000};
        /* The other carrier has to return the waiting guest to its loop
         * before it can run the observer DATA turn and release this barrier. */
        for (int i = 0; i < 5000 && !atomic_load(&observer_ran); ++i)
            nanosleep(&pause, NULL);
        assert(atomic_load(&observer_ran));
    } else {
        assert(status == ORES_SOURCE_CONT_PARKED);
        assert(atomic_load(&holder_entered));
        assert(!atomic_exchange(&waiter_parked, 1));
        assert(ores_native_actor_scheduler_send(scheduler, observer, 1));
    }
    return status;
}
