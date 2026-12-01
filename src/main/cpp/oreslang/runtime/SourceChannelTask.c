#include "oreslang/runtime/SourceChannelTask.h"

#include "oreslang/runtime/NativeActorScheduler.h"
#include "oreslang/runtime/NativeCpuBudget.h"

#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { DATA_CHANNEL = 0, RESULT_CHANNEL, CHANNEL_COUNT };
enum { FAILED_EXIT = 125 };

typedef struct {
    OresNativeActorRef ref;
    uint32_t pc;
    OresNativeChannelWakeResult expected;
    int64_t frame[ORES_CHANNEL_TASK_FRAME_SLOTS];
} Activation;

typedef struct {
    OresNativeActorScheduler* scheduler;
    OresChannelTaskStep step;
    Activation activations[2];
    pthread_mutex_t mutex;
    pthread_cond_t completion;
    int finished;
    int exit_status;
} Scope;

static void finish(Scope* scope, int exit_status) {
    if (pthread_mutex_lock(&scope->mutex) != 0) abort();
    if (!scope->finished) {
        scope->exit_status = exit_status;
        scope->finished = 1;
        if (pthread_cond_signal(&scope->completion) != 0) abort();
    }
    if (pthread_mutex_unlock(&scope->mutex) != 0) abort();
}

static int arm(Scope* scope, Activation* activation, uint32_t next_pc,
               uint32_t channel, OresNativeChannelWakeResult expected, int64_t value) {
    OresNativeWakeTicket ticket;
    if (activation->expected != ORES_NATIVE_CHANNEL_NONE ||
            !ores_native_actor_scheduler_reserve_wake(scope->scheduler,
                activation->ref, activation->ref, 1, next_pc, 1, 1, &ticket))
        return ORES_CHANNEL_TASK_FAILED;

    const int armed = expected == ORES_NATIVE_CHANNEL_READ
        ? ores_native_actor_scheduler_arm_channel_read(scope->scheduler, channel, ticket)
        : ores_native_actor_scheduler_arm_channel_write(scope->scheduler, channel, ticket, value);
    if (!armed) {
        (void)ores_native_actor_scheduler_cancel_wake(scope->scheduler, ticket);
        return ORES_CHANNEL_TASK_FAILED;
    }
    // The scheduler never dispatches another turn of this activation
    // before the current callback has returned, even on a different carrier.
    activation->pc = next_pc;
    activation->expected = expected;
    return ORES_CHANNEL_TASK_PARKED;
}

int oreslang_channel_task_arm(void* opaque, uint32_t lane, uint32_t next_pc,
                             uint32_t operation, int64_t value) {
    Scope* scope = opaque;
    if (!scope || lane > ORES_CHANNEL_TASK_CHILD ||
            next_pc == 0 || next_pc > ORES_CHANNEL_TASK_FRAME_SLOTS)
        return ORES_CHANNEL_TASK_FAILED;
    Activation* a = &scope->activations[lane];
    if (next_pc != a->pc + 1) return ORES_CHANNEL_TASK_FAILED;
    switch (operation) {
        case ORES_CHANNEL_TASK_READ:
            if (lane != ORES_CHANNEL_TASK_ROOT) return ORES_CHANNEL_TASK_FAILED;
            return arm(scope, a, next_pc, DATA_CHANNEL, ORES_NATIVE_CHANNEL_READ, 0);
        case ORES_CHANNEL_TASK_WRITE:
            if (lane != ORES_CHANNEL_TASK_CHILD) return ORES_CHANNEL_TASK_FAILED;
            return arm(scope, a, next_pc, DATA_CHANNEL, ORES_NATIVE_CHANNEL_WRITTEN, value);
        case ORES_CHANNEL_TASK_JOIN:
            if (lane != ORES_CHANNEL_TASK_ROOT) return ORES_CHANNEL_TASK_FAILED;
            return arm(scope, a, next_pc, RESULT_CHANNEL, ORES_NATIVE_CHANNEL_READ, 0);
        default:
            return ORES_CHANNEL_TASK_FAILED;
    }
}

static void step(Scope* scope, uint32_t lane, int64_t input) {
    Activation* a = &scope->activations[lane];
    int64_t result = 0;
    switch (scope->step(scope, lane, a->pc, a->frame, input, &result)) {
        case ORES_CHANNEL_TASK_PARKED:
            if (a->expected != ORES_NATIVE_CHANNEL_NONE) return;
            break;
        case ORES_CHANNEL_TASK_DONE:
            if (a->expected != ORES_NATIVE_CHANNEL_NONE) break;
            if (lane == ORES_CHANNEL_TASK_ROOT) {
                finish(scope, (int)(uint32_t)result);
                return;
            }
            if (arm(scope, a, ORES_CHANNEL_TASK_FRAME_SLOTS + 1, RESULT_CHANNEL,
                    ORES_NATIVE_CHANNEL_WRITTEN, result) == ORES_CHANNEL_TASK_PARKED)
                return;
            break;
        default:
            break;
    }
    finish(scope, FAILED_EXIT);
}

static void start(void* opaque, size_t lane, uint64_t payload) {
    Scope* scope = opaque;
    if (lane > ORES_CHANNEL_TASK_CHILD || payload != 1) {
        finish(scope, FAILED_EXIT);
        return;
    }
    if (lane == ORES_CHANNEL_TASK_ROOT &&
            ores_native_actor_scheduler_try_send(scope->scheduler,
                scope->activations[ORES_CHANNEL_TASK_CHILD].ref, 1) != ORES_NATIVE_SEND_ACCEPTED) {
        finish(scope, FAILED_EXIT);
        return;
    }
    step(scope, (uint32_t)lane, 0);
}

static void resume(void* opaque, size_t lane, OresNativeWakeTicket ticket,
                   OresNativeWakeOutcome outcome) {
    Scope* scope = opaque;
    if (lane > ORES_CHANNEL_TASK_CHILD) {
        finish(scope, FAILED_EXIT);
        return;
    }
    Activation* a = &scope->activations[lane];
    int64_t input = 0;
    if (outcome != ORES_NATIVE_WAKE_READY ||
            ticket.continuation_generation != a->pc ||
            a->expected == ORES_NATIVE_CHANNEL_NONE ||
            ores_native_actor_scheduler_current_channel_result(scope->scheduler,
                ticket, &input) != a->expected) {
        finish(scope, FAILED_EXIT);
        return;
    }
    a->expected = ORES_NATIVE_CHANNEL_NONE;
    // The child result was committed by the scheduler; no guest action
    // remains after acknowledgement of that final publication.
    if (a->pc != ORES_CHANNEL_TASK_FRAME_SLOTS + 1)
        step(scope, (uint32_t)lane, input);
}

int oreslang_channel_task_run(int argc, char** argv, uint32_t capacity,
                             OresChannelTaskStep compiled_step) {
    size_t workers = ores_native_cpu_effective();
    if (workers > 10) workers = 10;
    OresNativeQueuePolicy policy = ORES_NATIVE_QUEUE_AUTO;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--carriers=1") == 0) {
            workers = 1;
        } else if (strcmp(argv[i], "--scheduler=round-robin") == 0) {
            policy = ORES_NATIVE_QUEUE_ROUND_ROBIN;
        } else {
            fputs("expected --carriers=1 or --scheduler=round-robin\n", stderr);
            return 64;
        }
    }
    if (!compiled_step || capacity > ORES_CHANNEL_TASK_MAX_CAPACITY ||
            ores_native_actor_scheduler_is_any_current_carrier())
        return FAILED_EXIT;
    Scope scope = { .step = compiled_step, .exit_status = FAILED_EXIT };
    if (pthread_mutex_init(&scope.mutex, NULL) != 0) return FAILED_EXIT;
    if (pthread_cond_init(&scope.completion, NULL) != 0) {
        pthread_mutex_destroy(&scope.mutex);
        return FAILED_EXIT;
    }
    const OresNativeActorSchedulerOptions options = {
        .actor_count = 2, .per_actor_capacity = 1, .workers = workers,
        .on_message = start, .on_wake = resume, .ctx = &scope,
        .lock_protocol = ORES_NATIVE_SCHEDULER_LOCK_THROUGHPUT
    };
    scope.scheduler = ores_native_actor_scheduler_open_with_options(&options);
    if (scope.scheduler) {
        if (ores_native_actor_scheduler_configure_queue_policy(scope.scheduler, policy) &&
                ores_native_actor_scheduler_configure_channels(scope.scheduler, CHANNEL_COUNT, capacity)) {
            for (size_t lane = 0; lane < 2; ++lane)
                scope.activations[lane].ref = ores_native_actor_scheduler_spawn(scope.scheduler, lane);

            if (scope.activations[0].ref.scheduler_domain &&
                    scope.activations[1].ref.scheduler_domain &&
                    ores_native_actor_scheduler_try_send(scope.scheduler,
                        scope.activations[0].ref, 1) == ORES_NATIVE_SEND_ACCEPTED) {
                // Only the host entrypoint waits. Guest waits return to the
                // scheduler even when there is only one serviceable carrier.
                if (pthread_mutex_lock(&scope.mutex) != 0) abort();
                while (!scope.finished)
                    if (pthread_cond_wait(&scope.completion, &scope.mutex) != 0) abort();
                if (pthread_mutex_unlock(&scope.mutex) != 0) abort();
            }
        }
        ores_native_actor_scheduler_retire(scope.scheduler);
        if (!ores_native_actor_scheduler_drain(scope.scheduler) ||
                !ores_native_actor_scheduler_try_destroy(scope.scheduler))
            abort();
    }
    pthread_cond_destroy(&scope.completion);
    pthread_mutex_destroy(&scope.mutex);
    return scope.exit_status;
}
