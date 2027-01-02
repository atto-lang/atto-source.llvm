#include "oreslang/runtime/SourceContinuation.h"

#include "oreslang/runtime/NativeActorScheduler.h"
#include "oreslang/runtime/NativeCpuBudget.h"

#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { DATA_CHANNEL = 0, RESULT_CHANNEL, CHANNEL_COUNT };
enum { FAILED_EXIT = 125 };
enum { REPORT_IO_ARMED = 1, REPORT_CHILD_RESUMED = 2, REPORT_ITER_DEMAND = 4 };
enum { ITER_PULL = 1, ITER_CLOSE = 2, IMPLICIT_ITER_CLOSE = ORES_SOURCE_CONT_MAX_STEPS + 2 };
enum { CHANNEL_RECEIPT_BASE = ORES_SOURCE_CONT_MAX_STEPS + 2 };
enum { RECEIPT_UNUSED, RECEIPT_PENDING, RECEIPT_READY, RECEIPT_FAILED, RECEIPT_CONSUMED };
_Static_assert(ORES_SOURCE_CONT_MAX_CHANNEL_FUTURES + 2 <=
    (int)ORES_NATIVE_WAKE_CREDITS_PER_ACTOR, "channel receipt credit budget");

typedef struct {
    OresNativeWakeTicket ticket;
    int64_t value;
    uint32_t state, write;
} ChannelReceipt;

typedef struct {
    OresNativeActorRef ref;
    uint32_t pc;
    uint32_t pending;
    int critical_active;
    uint64_t wait_generation;
    unsigned timer_wakes, io_wakes, cooperations, join_fast, join_wakes;
    unsigned channel_fast, channel_wakes;
    unsigned critical_fast, critical_wakes;
    ChannelReceipt receipts[ORES_SOURCE_CONT_MAX_CHANNEL_FUTURES];
    uint32_t awaiting_receipt;
    unsigned channel_submissions, channel_completions;
    int64_t frame[ORES_SOURCE_CONT_FRAME_SLOTS + 1];
} Activation;

typedef struct {
    OresNativeActorScheduler* scheduler;
    OresSourceContinuationStep step;
    uint32_t services;
    uint32_t reduction_quantum; /* immutable after bootstrap */
    Activation activations[2];
    pthread_mutex_t mutex;
    pthread_cond_t completion;
    atomic_int finished;
    atomic_int deadlock_at;
    int report;
    int caller_driven;
    int sibling_started_during_cooperation;
    int progress_reported;
    unsigned progress;
    int exit_status;
    /* Only the owning consumer mutates these during guest execution. */
    int iterator_started, iterator_done;
    int64_t return_after_close;
} Scope;

static void finish(Scope* scope, int exit_status) {
    if (pthread_mutex_lock(&scope->mutex) != 0) abort();
    if (!scope->finished) {
        scope->exit_status = exit_status;
        atomic_store_explicit(&scope->finished, 1, memory_order_release);
        /* Seal admission before releasing a failed guest's active guard.
         * Scheduler retirement is nonblocking. The host drains ownership. */
        ores_native_actor_scheduler_retire(scope->scheduler);
        if (pthread_cond_signal(&scope->completion) != 0) abort();
    }
    if (pthread_mutex_unlock(&scope->mutex) != 0) abort();
}

static void report_progress(Scope* scope, unsigned progress) {
    if (!scope->report) return;
    if (pthread_mutex_lock(&scope->mutex) != 0) abort();
    scope->progress |= progress;
    if (pthread_cond_signal(&scope->completion) != 0) abort();
    if (pthread_mutex_unlock(&scope->mutex) != 0) abort();
}

static int arm(Scope* scope, Activation* activation, uint32_t next_pc,
               uint32_t operation, int64_t value) {
    if (activation->pending || activation->awaiting_receipt || activation->critical_active ||
            activation->wait_generation == UINT64_MAX ||
            !ores_native_actor_scheduler_is_current_actor(scope->scheduler, activation->ref))
        return ORES_SOURCE_CONT_FAILED;
    const uint64_t generation = activation->wait_generation + 1;
    if (operation == ORES_SOURCE_CONT_COOPERATE) {
        if (ores_native_actor_scheduler_try_schedule_cooperation(scope->scheduler,
                activation->ref, generation) != ORES_NATIVE_TASK_ACCEPTED)
            return ORES_SOURCE_CONT_FAILED;
    } else {
        OresNativeWakeTicket ticket;
        if (!ores_native_actor_scheduler_reserve_wake(scope->scheduler,
                activation->ref, activation->ref, next_pc, generation, 1, 1, &ticket))
            return ORES_SOURCE_CONT_FAILED;
        int armed = 0;
        int transferred = 0;
        switch (operation) {
            case ORES_SOURCE_CONT_CRITICAL:
                armed = ores_native_actor_scheduler_arm_critical(scope->scheduler, ticket);
                break;
            case ORES_SOURCE_CONT_ITER_PULL_READ:
            case ORES_SOURCE_CONT_ITER_CLOSE_READ:
            case ORES_SOURCE_CONT_READ:
                armed = ores_native_actor_scheduler_arm_channel_read(
                    scope->scheduler, DATA_CHANNEL, ticket);
                break;
            case ORES_SOURCE_CONT_ITER_YIELD:
            case ORES_SOURCE_CONT_WRITE:
                armed = ores_native_actor_scheduler_arm_channel_write(
                    scope->scheduler, DATA_CHANNEL, ticket, value);
                break;
            case ORES_SOURCE_CONT_ITER_DEMAND:
                armed = ores_native_actor_scheduler_arm_channel_read(
                    scope->scheduler, RESULT_CHANNEL, ticket);
                break;
            case ORES_SOURCE_CONT_JOIN: {
                const OresNativeJoinArmResult result =
                    ores_native_actor_scheduler_arm_scalar_join_checked(scope->scheduler, ticket);
                if (result == ORES_NATIVE_JOIN_ARM_DEADLOCK)
                    atomic_store_explicit(&scope->deadlock_at, ORES_SOURCE_CONT_JOIN, memory_order_relaxed);
                armed = result == ORES_NATIVE_JOIN_ARMED;
                break;
            }
            case ORES_SOURCE_CONT_ITER_PULL_SEND:
            case ORES_SOURCE_CONT_ITER_CLOSE_SEND:
                armed = ores_native_actor_scheduler_arm_channel_write(
                    scope->scheduler, RESULT_CHANNEL, ticket, value);
                break;
            case ORES_SOURCE_CONT_SLEEP:
            case ORES_SOURCE_CONT_READABLE:
                transferred = ores_native_actor_scheduler_transfer_wake(scope->scheduler, ticket);
                if (transferred && operation == ORES_SOURCE_CONT_SLEEP)
                    armed = ores_native_actor_scheduler_arm_wake_timer(
                        scope->scheduler, ticket, (uint64_t)value);
                if (transferred && operation == ORES_SOURCE_CONT_READABLE) {
                    /* The guest waits for input and reads nothing, so an ordinary
                     * blocking stdin (a shell pipe or terminal) is valid. */
                    armed = ores_native_actor_scheduler_arm_wake_io_observe(
                        scope->scheduler, ticket, 0, ORES_NATIVE_IO_READABLE);
                }
                break;
        }
        if (!armed) {
            if (transferred)
                (void)ores_native_actor_scheduler_abort_transferred_wake(scope->scheduler, ticket);
            else
                (void)ores_native_actor_scheduler_cancel_wake(scope->scheduler, ticket);
            return ORES_SOURCE_CONT_FAILED;
        }
    }
    // A later turn cannot acquire this activation until the current lease unwinds.
    activation->pc = next_pc;
    activation->wait_generation = generation;
    activation->pending = operation;
    if (operation == ORES_SOURCE_CONT_READABLE) report_progress(scope, REPORT_IO_ARMED);
    return ORES_SOURCE_CONT_PARKED;
}

static int iterator_request(Scope* scope, Activation* consumer, uint32_t next_pc, int close) {
    if (consumer->pending || !ores_native_actor_scheduler_is_current_actor(
            scope->scheduler, consumer->ref)) return ORES_SOURCE_CONT_FAILED;
    if (consumer->wait_generation == UINT64_MAX) return ORES_SOURCE_CONT_FAILED;
    const uint32_t read = close ? ORES_SOURCE_CONT_ITER_CLOSE_READ : ORES_SOURCE_CONT_ITER_PULL_READ;
    if (scope->iterator_done) return arm(scope, consumer, next_pc, read, 0);
    if (scope->iterator_started) {
        return arm(scope, consumer, next_pc,
            close ? ORES_SOURCE_CONT_ITER_CLOSE_SEND : ORES_SOURCE_CONT_ITER_PULL_SEND,
            close ? ITER_CLOSE : ITER_PULL);
    }
    if (close) {
        if (!ores_native_actor_scheduler_close_channel(scope->scheduler, DATA_CHANNEL))
            return ORES_SOURCE_CONT_FAILED;
        scope->iterator_done = 1;
        return arm(scope, consumer, next_pc, read, 0);
    }
    if (arm(scope, consumer, next_pc, read, 0) != ORES_SOURCE_CONT_PARKED)
        return ORES_SOURCE_CONT_FAILED;
    if (ores_native_actor_scheduler_try_send(scope->scheduler,
            scope->activations[ORES_SOURCE_CONT_CHILD].ref, 1) != ORES_NATIVE_SEND_ACCEPTED)
        return ORES_SOURCE_CONT_FAILED;
    scope->iterator_started = 1;
    return ORES_SOURCE_CONT_PARKED;
}

static void retire_iterator(Scope* scope, Activation* producer) {
    /* Only the producer's physical lease can retire its activation. The
     * consumer receives EOF once the scheduler releases that lease. */
    memset(producer->frame, 0, sizeof(producer->frame));
    if (!ores_native_actor_scheduler_close_channel_on_turn_exit(scope->scheduler, DATA_CHANNEL)
        || !ores_native_actor_scheduler_stop_sealed(scope->scheduler, producer->ref))
        finish(scope, FAILED_EXIT);
}

int oreslang_source_continuation_arm(void* opaque, uint32_t lane, uint32_t next_pc,
                                    uint32_t operation, int64_t value) {
    Scope* scope = opaque;
    if (!scope || lane > ORES_SOURCE_CONT_CHILD ||
            next_pc == 0 || next_pc > ORES_SOURCE_CONT_MAX_STEPS)
        return ORES_SOURCE_CONT_FAILED;
    Activation* a = &scope->activations[lane];
    if (a->critical_active) return ORES_SOURCE_CONT_FAILED;
    switch (operation) {
        case ORES_SOURCE_CONT_CRITICAL: {
            if (!(scope->services & ORES_SOURCE_CONT_CRITICAL_GATE)
                || a->pending || value != 0
                || !ores_native_actor_scheduler_is_current_actor(scope->scheduler, a->ref))
                return ORES_SOURCE_CONT_FAILED;
            const OresNativeCriticalEntry entry =
                ores_native_actor_scheduler_try_enter_critical(scope->scheduler);
            if (entry == ORES_NATIVE_CRITICAL_ENTERED) {
                a->critical_active = 1;
                ++a->critical_fast;
                return ORES_SOURCE_CONT_ENTERED;
            }
            if (entry != ORES_NATIVE_CRITICAL_PENDING) return ORES_SOURCE_CONT_FAILED;
            break;
        }
        case ORES_SOURCE_CONT_ITER_NEXT:
        case ORES_SOURCE_CONT_ITER_CLOSE:
            if (lane != ORES_SOURCE_CONT_ROOT || !(scope->services & ORES_SOURCE_CONT_ITERATOR))
                return ORES_SOURCE_CONT_FAILED;
            return iterator_request(scope, a, next_pc, operation == ORES_SOURCE_CONT_ITER_CLOSE);
        case ORES_SOURCE_CONT_ITER_YIELD:
            if (lane != ORES_SOURCE_CONT_CHILD || !(scope->services & ORES_SOURCE_CONT_ITERATOR))
                return ORES_SOURCE_CONT_FAILED;
            break;
        case ORES_SOURCE_CONT_READ:
            if (!(scope->services & ORES_SOURCE_CONT_CHANNELS)) return ORES_SOURCE_CONT_FAILED;
            if (!(scope->services & ORES_SOURCE_CONT_CHANNEL_FUTURES) &&
                    lane != ORES_SOURCE_CONT_ROOT) return ORES_SOURCE_CONT_FAILED;
            break;
        case ORES_SOURCE_CONT_READABLE:
            if (lane != ORES_SOURCE_CONT_ROOT || value != 0)
                return ORES_SOURCE_CONT_FAILED;
            break;
        case ORES_SOURCE_CONT_WRITE:
            if (!(scope->services & ORES_SOURCE_CONT_CHANNELS)) return ORES_SOURCE_CONT_FAILED;
            if (!(scope->services & ORES_SOURCE_CONT_CHANNEL_FUTURES) &&
                    lane != ORES_SOURCE_CONT_CHILD) return ORES_SOURCE_CONT_FAILED;
            break;
        case ORES_SOURCE_CONT_SLEEP:
        case ORES_SOURCE_CONT_COOPERATE:
            break;
        default:
            return ORES_SOURCE_CONT_FAILED;
    }
    return arm(scope, a, next_pc, operation, value);
}

int oreslang_source_continuation_join(void* opaque, uint32_t lane, uint32_t next_pc, int64_t* value) {
    Scope* scope = opaque;
    if (!scope || lane != ORES_SOURCE_CONT_ROOT || !(scope->services & ORES_SOURCE_CONT_SCALAR_JOIN)
            || next_pc == 0 || next_pc > ORES_SOURCE_CONT_MAX_STEPS)
        return ORES_SOURCE_CONT_FAILED;
    Activation* a = &scope->activations[lane];
    if (a->pending || a->awaiting_receipt || a->critical_active)
        return ORES_SOURCE_CONT_FAILED;
    const OresNativeScalarJoinEntry entry =
        ores_native_actor_scheduler_try_scalar_join(scope->scheduler, value);
    if (entry == ORES_NATIVE_SCALAR_JOIN_READY) {
        ++a->join_fast;
        return ORES_SOURCE_CONT_ENTERED;
    }
    if (entry != ORES_NATIVE_SCALAR_JOIN_PENDING) return ORES_SOURCE_CONT_FAILED;
    return arm(scope, a, next_pc, ORES_SOURCE_CONT_JOIN, 0);
}

int oreslang_source_continuation_channel(void* opaque, uint32_t lane, uint32_t next_pc,
        uint32_t operation, int64_t input, int64_t* output) {
    Scope* scope = opaque;
    if (!scope || !(scope->services & ORES_SOURCE_CONT_CHANNELS) ||
            (scope->services & ORES_SOURCE_CONT_ITERATOR) || lane > ORES_SOURCE_CONT_CHILD ||
            next_pc == 0 || next_pc > ORES_SOURCE_CONT_MAX_STEPS ||
            (operation != ORES_SOURCE_CONT_READ && operation != ORES_SOURCE_CONT_WRITE))
        return ORES_SOURCE_CONT_FAILED;
    const int write = operation == ORES_SOURCE_CONT_WRITE;
    if (!(scope->services & ORES_SOURCE_CONT_CHANNEL_FUTURES) &&
            lane != (write ? ORES_SOURCE_CONT_CHILD : ORES_SOURCE_CONT_ROOT))
        return ORES_SOURCE_CONT_FAILED;
    Activation* a = &scope->activations[lane];
    if (a->pending || a->awaiting_receipt || a->critical_active || a->wait_generation == UINT64_MAX)
        return ORES_SOURCE_CONT_FAILED;
    const uint64_t generation = a->wait_generation + 1;
    const OresNativeChannelWakeResult result = ores_native_actor_scheduler_channel_transfer_i64(
        scope->scheduler, DATA_CHANNEL, a->ref,
        (OresNativeChannelContinuation){next_pc, generation, 1, 1}, write, input, output);
    if (result == (write ? ORES_NATIVE_CHANNEL_WRITTEN : ORES_NATIVE_CHANNEL_READ)) {
        ++a->channel_fast;
        return ORES_SOURCE_CONT_ENTERED;
    }
    if (result == ORES_NATIVE_CHANNEL_DEADLOCK)
        atomic_store_explicit(&scope->deadlock_at, operation, memory_order_relaxed);
    /* This checked source profile unwraps both read-result layers. EOF
     * and closed writes therefore take its existing terminal failure path. */
    if (result != ORES_NATIVE_CHANNEL_PARKED) return ORES_SOURCE_CONT_FAILED;
    a->pc = next_pc;
    a->wait_generation = generation;
    a->pending = operation;
    return ORES_SOURCE_CONT_PARKED;
}

static Activation* channel_future_owner(Scope* scope, uint32_t lane, uint32_t id) {
    if (!scope || !(scope->services & ORES_SOURCE_CONT_CHANNEL_FUTURES) ||
            lane > ORES_SOURCE_CONT_CHILD || id == 0 ||
            id > ORES_SOURCE_CONT_MAX_CHANNEL_FUTURES) return NULL;
    Activation* a = &scope->activations[lane];
    if (a->pending || a->awaiting_receipt || a->critical_active ||
            !ores_native_actor_scheduler_is_current_actor(scope->scheduler, a->ref))
        return NULL;
    return a;
}

int oreslang_source_continuation_begin_channel_future(void* opaque, uint32_t lane,
        uint32_t id, uint32_t write, int64_t value) {
    Scope* scope = opaque;
    Activation* a = channel_future_owner(scope, lane, id);
    if (!a || write > 1) return 0;
    ChannelReceipt* receipt = &a->receipts[id - 1];
    if (receipt->state != RECEIPT_UNUSED) return 0;
    OresNativeWakeTicket ticket;
    if (!ores_native_actor_scheduler_reserve_wake(scope->scheduler, a->ref, a->ref,
            CHANNEL_RECEIPT_BASE + id, id, 1, 1, &ticket)) return 0;
    const int armed = write
        ? ores_native_actor_scheduler_arm_channel_write(scope->scheduler, DATA_CHANNEL, ticket, value)
        : ores_native_actor_scheduler_arm_channel_read(scope->scheduler, DATA_CHANNEL, ticket);
    if (!armed) {
        (void)ores_native_actor_scheduler_cancel_wake(scope->scheduler, ticket);
        return 0;
    }
    /* A self-WAKE cannot acquire this lane before this dispatch exits. */
    *receipt = (ChannelReceipt){.ticket = ticket, .state = RECEIPT_PENDING, .write = write};
    ++a->channel_submissions;
    return 1;
}

int oreslang_source_continuation_await_channel_future(void* opaque, uint32_t lane,
        uint32_t id, uint32_t next_pc, int64_t* value) {
    Activation* a = channel_future_owner(opaque, lane, id);
    if (!a || !value || next_pc == 0 || next_pc > ORES_SOURCE_CONT_MAX_STEPS)
        return ORES_SOURCE_CONT_FAILED;
    ChannelReceipt* receipt = &a->receipts[id - 1];
    if (receipt->state == RECEIPT_READY) {
        *value = receipt->value;
        receipt->state = RECEIPT_CONSUMED;
        return ORES_SOURCE_CONT_ENTERED;
    }
    if (receipt->state != RECEIPT_PENDING) return ORES_SOURCE_CONT_FAILED;
    a->awaiting_receipt = id;
    a->pc = next_pc;
    return ORES_SOURCE_CONT_PARKED;
}

int oreslang_source_continuation_leave_critical(void* opaque, uint32_t lane) {
    Scope* scope = opaque;
    if (!scope || lane > ORES_SOURCE_CONT_CHILD || !scope->activations[lane].critical_active
        || !ores_native_actor_scheduler_is_current_actor(
            scope->scheduler, scope->activations[lane].ref)
        || !ores_native_actor_scheduler_leave_critical(scope->scheduler)) return 0;
    scope->activations[lane].critical_active = 0;
    return 1;
}

static void step(Scope* scope, uint32_t lane, int64_t input, int64_t input_done) {
    if (atomic_load_explicit(&scope->finished, memory_order_acquire)) return;
    Activation* a = &scope->activations[lane];
    int64_t result = 0;
    a->frame[ORES_SOURCE_CONT_INPUT_DONE_SLOT] = input_done;
    const int status = scope->step(scope, lane, a->pc, a->frame, input, &result);
    if (a->critical_active) {
        /* Checked arithmetic can return failure from inside the generated
         * body. The guest stack has already unwound before this release. */
        finish(scope, FAILED_EXIT);
        if (!oreslang_source_continuation_leave_critical(scope, lane)) abort();
        return;
    }
    switch (status) {
        case ORES_SOURCE_CONT_PARKED:
            if (a->pending || a->awaiting_receipt) return;
            break;
        case ORES_SOURCE_CONT_DONE:
            if (a->pending || a->awaiting_receipt) break;
            if (a->channel_submissions != a->channel_completions) break;
            for (size_t i = 0; i < ORES_SOURCE_CONT_MAX_CHANNEL_FUTURES; ++i)
                if (a->receipts[i].state != RECEIPT_UNUSED &&
                        a->receipts[i].state != RECEIPT_CONSUMED) {
                    finish(scope, FAILED_EXIT);
                    return;
                }
            if (lane == ORES_SOURCE_CONT_ROOT) {
                if ((scope->services & ORES_SOURCE_CONT_SCALAR_JOIN)
                    && !(scope->services & ORES_SOURCE_CONT_CHANNELS)
                    && a->join_fast + a->join_wakes != 1)
                    break;
                if ((scope->services & ORES_SOURCE_CONT_ITERATOR) && !scope->iterator_done) {
                    scope->return_after_close = result;
                    if (iterator_request(scope, a, IMPLICIT_ITER_CLOSE, 1) == ORES_SOURCE_CONT_PARKED)
                        return;
                    break;
                }
                finish(scope, (int)(uint32_t)result);
                return;
            }
            if (scope->services & ORES_SOURCE_CONT_ITERATOR) {
                retire_iterator(scope, a);
                return;
            }
            if ((scope->services & ORES_SOURCE_CONT_SCALAR_JOIN) &&
                    ores_native_actor_scheduler_complete_scalar_child(scope->scheduler, result))
                return;
            break;
        default:
            break;
    }
    finish(scope, FAILED_EXIT);
}

static void start(void* opaque, size_t lane, uint64_t payload) {
    Scope* scope = opaque;
    if (lane > ORES_SOURCE_CONT_CHILD || payload != 1) {
        finish(scope, FAILED_EXIT);
        return;
    }
    if (lane == ORES_SOURCE_CONT_ROOT && (scope->services & ORES_SOURCE_CONT_SCALAR_JOIN) &&
            ores_native_actor_scheduler_try_send(scope->scheduler,
                scope->activations[ORES_SOURCE_CONT_CHILD].ref, 1) != ORES_NATIVE_SEND_ACCEPTED) {
        finish(scope, FAILED_EXIT);
        return;
    }
    /* On the caller-driven loop both activations have the same physical
     * owner. This observation needs no cross-carrier read of the frame. */
    if (scope->report && scope->caller_driven && lane == ORES_SOURCE_CONT_CHILD &&
            scope->activations[ORES_SOURCE_CONT_ROOT].pending == ORES_SOURCE_CONT_COOPERATE)
        scope->sibling_started_during_cooperation = 1;
    step(scope, (uint32_t)lane, 0, 0);
}

static void resume_iterator(Scope* scope, uint32_t lane, uint32_t operation,
        OresNativeChannelWakeResult channel, int64_t input) {
    Activation* a = &scope->activations[lane];
    if (lane == ORES_SOURCE_CONT_ROOT && channel == ORES_NATIVE_CHANNEL_EOF
        && scope->iterator_started
        && !ores_native_actor_scheduler_poll_done(
            scope->scheduler, scope->activations[ORES_SOURCE_CONT_CHILD].ref)) {
        finish(scope, FAILED_EXIT);
        return;
    }
    switch (operation) {
        case ORES_SOURCE_CONT_ITER_PULL_READ:
            if (channel != ORES_NATIVE_CHANNEL_READ && channel != ORES_NATIVE_CHANNEL_EOF) break;
            scope->iterator_done = channel == ORES_NATIVE_CHANNEL_EOF;
            step(scope, lane, input, scope->iterator_done);
            return;
        case ORES_SOURCE_CONT_ITER_CLOSE_READ:
            if (channel != ORES_NATIVE_CHANNEL_EOF) break;
            scope->iterator_done = 1;
            if (a->pc == IMPLICIT_ITER_CLOSE)
                finish(scope, (int)(uint32_t)scope->return_after_close);
            else
                step(scope, lane, 0, 0);
            return;
        case ORES_SOURCE_CONT_ITER_PULL_SEND:
        case ORES_SOURCE_CONT_ITER_CLOSE_SEND:
            if (channel == ORES_NATIVE_CHANNEL_WRITTEN
                && arm(scope, a, a->pc, operation == ORES_SOURCE_CONT_ITER_CLOSE_SEND
                    ? ORES_SOURCE_CONT_ITER_CLOSE_READ : ORES_SOURCE_CONT_ITER_PULL_READ, 0)
                    == ORES_SOURCE_CONT_PARKED) return;
            break;
        case ORES_SOURCE_CONT_ITER_YIELD:
            if (channel == ORES_NATIVE_CHANNEL_WRITTEN
                && arm(scope, a, a->pc, ORES_SOURCE_CONT_ITER_DEMAND, 0)
                    == ORES_SOURCE_CONT_PARKED) {
                report_progress(scope, REPORT_ITER_DEMAND);
                return;
            }
            break;
        case ORES_SOURCE_CONT_ITER_DEMAND:
            if (channel != ORES_NATIVE_CHANNEL_READ) break;
            if (input == ITER_PULL) {
                step(scope, lane, 0, 0);
                return;
            }
            if (input == ITER_CLOSE) {
                retire_iterator(scope, a);
                return;
            }
            break;
        default:
            break;
    }
    finish(scope, FAILED_EXIT);
}

static void resume_channel_future(Scope* scope, uint32_t lane, OresNativeWakeTicket ticket,
        OresNativeWakeOutcome outcome, uint32_t id) {
    Activation* a = &scope->activations[lane];
    ChannelReceipt* receipt = &a->receipts[id - 1];
    if (receipt->state != RECEIPT_PENDING || ticket.continuation_generation != id ||
            ticket.slot != receipt->ticket.slot ||
            ticket.slot_generation != receipt->ticket.slot_generation ||
            !ores_native_actor_scheduler_is_current_wake(scope->scheduler, ticket)) {
        finish(scope, FAILED_EXIT);
        return;
    }
    int64_t value = 0;
    const OresNativeChannelWakeResult result = ores_native_actor_scheduler_current_channel_result(
        scope->scheduler, ticket, &value);
    const int ready = outcome == ORES_NATIVE_WAKE_READY &&
        ores_native_actor_scheduler_is_current_ready_wake(scope->scheduler, ticket) &&
        result == (receipt->write ? ORES_NATIVE_CHANNEL_WRITTEN : ORES_NATIVE_CHANNEL_READ);
    receipt->state = ready ? RECEIPT_READY : RECEIPT_FAILED;
    receipt->value = value;
    ++a->channel_completions;
    /* A completion may arrive while this frame is running a different
     * logical wait. Only the exact observed receipt may reenter it. */
    if (a->awaiting_receipt != id) return;
    a->awaiting_receipt = 0;
    if (!ready) {
        finish(scope, FAILED_EXIT);
        return;
    }
    receipt->state = RECEIPT_CONSUMED;
    step(scope, lane, value, 0);
}

static void resume(void* opaque, size_t lane, OresNativeWakeTicket ticket,
                   OresNativeWakeOutcome outcome) {
    Scope* scope = opaque;
    if (lane > ORES_SOURCE_CONT_CHILD) {
        finish(scope, FAILED_EXIT);
        return;
    }
    if ((scope->services & ORES_SOURCE_CONT_CHANNEL_FUTURES) &&
            ticket.continuation_slot > CHANNEL_RECEIPT_BASE &&
            ticket.continuation_slot <= CHANNEL_RECEIPT_BASE + ORES_SOURCE_CONT_MAX_CHANNEL_FUTURES) {
        resume_channel_future(scope, (uint32_t)lane, ticket, outcome,
            (uint32_t)(ticket.continuation_slot - CHANNEL_RECEIPT_BASE));
        return;
    }
    Activation* a = &scope->activations[lane];
    int64_t input = 0;
    if (outcome != ORES_NATIVE_WAKE_READY ||
            ticket.continuation_slot != a->pc ||
            ticket.continuation_generation != a->wait_generation || !a->pending ||
            !ores_native_actor_scheduler_is_current_ready_wake(scope->scheduler, ticket)) {
        finish(scope, FAILED_EXIT);
        return;
    }

    const uint32_t operation = a->pending;
    a->pending = 0;
    if (operation == ORES_SOURCE_CONT_CRITICAL) {
        if (ores_native_actor_scheduler_current_wake_reason(scope->scheduler, ticket)
                != ORES_NATIVE_REASON_LOCK_WAIT
            || !ores_native_actor_scheduler_claim_critical(scope->scheduler, ticket)) {
            finish(scope, FAILED_EXIT);
            return;
        }
        a->critical_active = 1;
        ++a->critical_wakes;
        step(scope, (uint32_t)lane, 0, 0);
        return;
    }
    if (operation >= ORES_SOURCE_CONT_ITER_YIELD && operation <= ORES_SOURCE_CONT_ITER_DEMAND) {
        const OresNativeChannelWakeResult channel = ores_native_actor_scheduler_current_channel_result(
            scope->scheduler, ticket, &input);
        resume_iterator(scope, (uint32_t)lane, operation, channel, input);
        return;
    }
    int matched = 0;
    switch (operation) {
        case ORES_SOURCE_CONT_READ:
            matched = ores_native_actor_scheduler_current_channel_result(
                scope->scheduler, ticket, &input) == ORES_NATIVE_CHANNEL_READ;
            if (matched) ++a->channel_wakes;
            break;
        case ORES_SOURCE_CONT_WRITE:
            matched = ores_native_actor_scheduler_current_channel_result(
                scope->scheduler, ticket, &input) == ORES_NATIVE_CHANNEL_WRITTEN;
            if (matched) ++a->channel_wakes;
            break;
        case ORES_SOURCE_CONT_JOIN:
            matched = ores_native_actor_scheduler_current_scalar_join(
                scope->scheduler, ticket, &input);
            if (matched) ++a->join_wakes;
            break;
        case ORES_SOURCE_CONT_SLEEP:
            matched = ores_native_actor_scheduler_current_wake_reason(
                scope->scheduler, ticket) == ORES_NATIVE_REASON_TIMER_WAIT;
            if (matched) ++a->timer_wakes;
            break;
        case ORES_SOURCE_CONT_READABLE: {
            const uint32_t events = ores_native_actor_scheduler_current_wake_io_events(
                scope->scheduler, ticket);
            matched = (events & (ORES_NATIVE_IO_READABLE | ORES_NATIVE_IO_HANGUP))
                && !(events & ORES_NATIVE_IO_ERROR)
                && ores_native_actor_scheduler_current_wake_reason(scope->scheduler, ticket)
                    == ORES_NATIVE_REASON_IO_WAIT;
            if (matched) ++a->io_wakes;
            break;
        }
    }
    if (!matched) {
        finish(scope, FAILED_EXIT);
        return;
    }
    step(scope, (uint32_t)lane, input, 0);
}

static void resume_cooperation(void* opaque, size_t lane, uint64_t generation) {
    Scope* scope = opaque;
    if (lane > ORES_SOURCE_CONT_CHILD ||
            scope->activations[lane].pending != ORES_SOURCE_CONT_COOPERATE ||
            scope->activations[lane].wait_generation != generation ||
            !ores_native_actor_scheduler_is_current_actor(
                scope->scheduler, scope->activations[lane].ref)) {
        finish(scope, FAILED_EXIT);
        return;
    }
    scope->activations[lane].pending = 0;
    ++scope->activations[lane].cooperations;
    if (lane == ORES_SOURCE_CONT_CHILD)
        report_progress(scope, REPORT_CHILD_RESUMED);
    step(scope, (uint32_t)lane, 0, 0);
}

static void cancel_cooperation(void* opaque, size_t lane, uint64_t pc) {
    (void)lane;
    (void)pc;
    finish(opaque, FAILED_EXIT);
}

static int claim_progress_report(Scope* scope) {
    const unsigned expected = REPORT_IO_ARMED | (scope->services & ORES_SOURCE_CONT_ITERATOR
        ? REPORT_ITER_DEMAND : REPORT_CHILD_RESUMED);
    if (scope->progress_reported || (scope->progress & expected) != expected)
        return 0;
    scope->progress_reported = 1;
    return 1;
}

static void emit_progress_report(const Scope* scope) {
    fputs(scope->services & ORES_SOURCE_CONT_ITERATOR
        ? "io_armed iterator_waiting_for_pull\n" : "io_armed child_resumed\n", stderr);
    fflush(stderr);
}

static void caller_after_turn(void* opaque) {
    Scope* scope = opaque;
    if (!scope->finished && claim_progress_report(scope))
        emit_progress_report(scope);
}

static void wait_for_threaded_guest(Scope* scope) {
    if (pthread_mutex_lock(&scope->mutex) != 0) abort();
    while (!scope->finished) {
        if (claim_progress_report(scope)) {
            if (pthread_mutex_unlock(&scope->mutex) != 0) abort();
            emit_progress_report(scope);
            if (pthread_mutex_lock(&scope->mutex) != 0) abort();
        } else if (pthread_cond_wait(&scope->completion, &scope->mutex) != 0) {
            abort();
        }
    }
    if (pthread_mutex_unlock(&scope->mutex) != 0) abort();
}

uint32_t oreslang_source_continuation_quantum(const void* raw) {
    const Scope* scope = raw;
    return scope->reduction_quantum;
}

/* Canonical decimal; reject signs, whitespace, empty, leading zero and
 * overflow before multiplication. No guest code or allocation here. */
static int parse_quantum(const char* text, uint32_t* out) {
    uint32_t n = 0;
    if (*text < '1' || *text > '9') return 0;
    for (; *text; ++text) {
        if (*text < '0' || *text > '9') return 0;
        const uint32_t digit = (uint32_t)(*text - '0');
        if (n > (ORES_SOURCE_CONT_QUANTUM_MAX - digit) / 10u) return 0;
        n = n * 10u + digit;
    }
    if (n < ORES_SOURCE_CONT_QUANTUM_MIN) return 0;
    *out = n;
    return 1;
}

/* Versioned, deliberately narrow capability contract. A caller must bind
 * this response to the exact trusted executable it will launch. This is not
 * a signature, permission grant, or general native backend capability. */
static int describe_scheduler(uint32_t services) {
    const int reductions = (services & ORES_SOURCE_CONT_REDUCTIONS) != 0;
    const int written = printf("{\"schema\":\"atto.scheduler.capabilities.v1\","
           "\"profile\":\"llvm-scalar-continuation\","
           "\"modes\":[0,2,3],\"threads\":{\"min\":1,\"max\":10},"
           "\"quantum\":{\"supported\":%s,\"min\":%u,\"max\":%u,\"default\":%u},"
           "\"clock_modes\":[],\"caller_driven\":true}\n",
           reductions ? "true" : "false",
           (unsigned)ORES_SOURCE_CONT_QUANTUM_MIN,
           (unsigned)ORES_SOURCE_CONT_QUANTUM_MAX,
           (unsigned)ORES_SOURCE_CONT_QUANTUM_DEFAULT);
    return written >= 0 && fflush(stdout) == 0 ? 0 : FAILED_EXIT;
}

int oreslang_source_continuation_run(int argc, char** argv, uint32_t capacity,
                                     uint32_t services, OresSourceContinuationStep compiled_step) {
    if (!compiled_step || capacity > ORES_SOURCE_CONT_MAX_CAPACITY ||
            ores_native_actor_scheduler_is_any_current_carrier())
        return FAILED_EXIT;
    if (argc == 2 && strcmp(argv[1], "--describe-scheduler") == 0)
        return describe_scheduler(services);
    size_t workers = ores_native_cpu_effective();
    if (workers > 10) workers = 10;
    OresNativeQueuePolicy policy = ORES_NATIVE_QUEUE_AUTO;
    int report = 0;
    int caller_driven = 0;
    int explicit_limit = 0;
    int explicit_policy = 0;
    int explicit_quantum = 0;
    int report_scheduler = 0;
    uint32_t reduction_quantum = ORES_SOURCE_CONT_QUANTUM_DEFAULT;
    for (int i = 1; i < argc; ++i) {
        const char* arg = argv[i];
        if (strncmp(arg, "--carriers=", 11) == 0
                || strncmp(arg, "--scheduler-threads=", 20) == 0) {
            if (explicit_limit++) goto invalid_options;
            const char* value = strchr(arg, '=') + 1;
            if (strcmp(value, "10") == 0) workers = 10;
            else if (value[0] >= '1' && value[0] <= '9' && !value[1])
                workers = (size_t)(value[0] - '0');
            else goto invalid_options;
        } else if (strcmp(argv[i], "--single-threaded") == 0) {
            caller_driven = 1;
        } else if (strncmp(arg, "--scheduler-mode=", 17) == 0
                || strncmp(arg, "--scheduler=", 12) == 0) {
            if (explicit_policy++) goto invalid_options;
            const char* value = strchr(arg, '=') + 1;
            if (strcmp(value, "auto") == 0 || strcmp(value, "0") == 0)
                policy = ORES_NATIVE_QUEUE_AUTO;
            else if (strcmp(value, "round-robin") == 0 || strcmp(value, "2") == 0)
                policy = ORES_NATIVE_QUEUE_ROUND_ROBIN;
            else if (strcmp(value, "work-stealing") == 0 || strcmp(value, "3") == 0)
                policy = ORES_NATIVE_QUEUE_WORK_STEALING;
            else goto invalid_options;
        } else if (strncmp(arg, "--scheduler-quantum=", 20) == 0) {
            if (explicit_quantum++ || !parse_quantum(arg + 20, &reduction_quantum))
                goto invalid_options;
        } else if (strcmp(arg, "--report-scheduler") == 0) {
            if (report_scheduler++) goto invalid_options;
        } else if (strcmp(argv[i], "--report-waits") == 0) {
            report = 1;
        } else {
            goto invalid_options;
        }
    }
    if (caller_driven) {
        if (explicit_limit && workers != 1) goto invalid_options;
        workers = 1;
    }
    if (explicit_quantum && !(services & ORES_SOURCE_CONT_REDUCTIONS))
        goto invalid_options;
    /* Saved guest state lives in a scope-owned allocation from bootstrap
     * through physical retirement. Wait and resume reuse these frames. */
    Scope* scope = calloc(1, sizeof(*scope));
    if (!scope) return FAILED_EXIT;
    atomic_init(&scope->finished, 0);
    atomic_init(&scope->deadlock_at, 0);
    scope->step = compiled_step;
    scope->services = services;
    scope->reduction_quantum = reduction_quantum;
    scope->report = report;
    scope->caller_driven = caller_driven;
    scope->exit_status = FAILED_EXIT;
    if (pthread_mutex_init(&scope->mutex, NULL) != 0) {
        free(scope);
        return FAILED_EXIT;
    }
    if (pthread_cond_init(&scope->completion, NULL) != 0) {
        pthread_mutex_destroy(&scope->mutex);
        free(scope);
        return FAILED_EXIT;
    }
    const size_t activation_count = services & (ORES_SOURCE_CONT_SCALAR_JOIN |
        ORES_SOURCE_CONT_ITERATOR) ? 2 : 1;
    const OresNativeActorSchedulerOptions options = {
        .actor_count = activation_count, .per_actor_capacity = 1, .workers = workers,
        .on_message = start, .on_wake = resume, .ctx = scope,
        .on_task = services & ORES_SOURCE_CONT_TASKS ? resume_cooperation : NULL,
        .on_task_cancel = services & ORES_SOURCE_CONT_TASKS ? cancel_cooperation : NULL,
        .lock_protocol = ORES_NATIVE_SCHEDULER_LOCK_THROUGHPUT
    };
    scope->scheduler = caller_driven
        ? ores_native_actor_scheduler_open_on_caller(&options)
        : ores_native_actor_scheduler_open_with_options(&options);
    int ran_on_caller = 0;
    size_t spawned_carriers = 0;
    uint64_t stolen_turns = 0;
    if (scope->scheduler) {
        if (ores_native_actor_scheduler_configure_queue_policy(scope->scheduler, policy) &&
                (!(services & ORES_SOURCE_CONT_CHANNELS) ||
                    ores_native_actor_scheduler_configure_channels(scope->scheduler,
                        (services & ORES_SOURCE_CONT_ITERATOR) ? CHANNEL_COUNT : 1, capacity)) &&
                (!(services & ORES_SOURCE_CONT_TIMERS) ||
                    ores_native_actor_scheduler_configure_timers(scope->scheduler, (uint32_t)activation_count)) &&
                (!(services & ORES_SOURCE_CONT_IO) ||
                    ores_native_actor_scheduler_configure_io(scope->scheduler, 1)) &&
                (!(services & ORES_SOURCE_CONT_CRITICAL_GATE) ||
                    ores_native_actor_scheduler_configure_critical(scope->scheduler))) {
            /* Report admitted configuration before publishing guest work.
             * A worker ceiling is not a claim that every carrier started. */
            int report_ok = 1;
            if (report_scheduler) {
                OresNativeQueuePolicy effective;
                if (!ores_native_actor_scheduler_queue_policy(scope->scheduler, &effective)
                        || effective != policy) abort();
                report_ok = fprintf(stderr, "{\"schema\":\"atto.scheduler.effective.v1\","
                    "\"mode\":%u,\"thread_limit\":%zu,\"quantum\":%u,"
                    "\"quantum_active\":%s,\"caller_driven\":%s}\n",
                    (unsigned)effective, workers, reduction_quantum,
                    (services & ORES_SOURCE_CONT_REDUCTIONS) ? "true" : "false",
                    caller_driven ? "true" : "false") >= 0 && fflush(stderr) == 0;
            }
            if (report_ok) {
                for (size_t lane = 0; lane < activation_count; ++lane)
                    scope->activations[lane].ref = ores_native_actor_scheduler_spawn(scope->scheduler, lane);
            }

            if (scope->activations[0].ref.scheduler_domain &&
                    (activation_count == 1 || scope->activations[1].ref.scheduler_domain) &&
                    (!(services & ORES_SOURCE_CONT_SCALAR_JOIN) ||
                        ((services & ORES_SOURCE_CONT_CHANNELS) &&
                            ores_native_actor_scheduler_bind_closed_scalar_join(scope->scheduler,
                                scope->activations[0].ref, scope->activations[1].ref, DATA_CHANNEL)) ||
                        ores_native_actor_scheduler_bind_scalar_join(scope->scheduler,
                            scope->activations[0].ref, scope->activations[1].ref)) &&
                    ores_native_actor_scheduler_try_send(scope->scheduler,
                        scope->activations[0].ref, 1) == ORES_NATIVE_SEND_ACCEPTED) {
                if (caller_driven) {
                    ran_on_caller = ores_native_actor_scheduler_run_on_caller(
                        scope->scheduler, report ? caller_after_turn : NULL, scope);
                } else {
                    wait_for_threaded_guest(scope);
                }
            }
        }
        ores_native_actor_scheduler_retire(scope->scheduler);
        spawned_carriers = ores_native_actor_scheduler_started_carriers(scope->scheduler);
        if (!ores_native_actor_scheduler_drain(scope->scheduler)) abort();
        if (policy == ORES_NATIVE_QUEUE_WORK_STEALING)
            stolen_turns = ores_native_actor_scheduler_stolen_turns(scope->scheduler);
        if (!ores_native_actor_scheduler_try_destroy(scope->scheduler)) abort();
    }
    const int deadlock_at = atomic_load_explicit(&scope->deadlock_at, memory_order_relaxed);
    if (deadlock_at)
        fprintf(stderr, "DeadlockDetectedError: %s\n", deadlock_at == ORES_SOURCE_CONT_JOIN
            ? "root -join-> child -channel-> root"
            : "child -channel-> root -join-> child");
    if (report) {
        fprintf(stderr, "timer_wakes=%u io_wakes=%u cooperations=%u\n",
            scope->activations[0].timer_wakes + scope->activations[1].timer_wakes,
            scope->activations[0].io_wakes + scope->activations[1].io_wakes,
            scope->activations[0].cooperations + scope->activations[1].cooperations);
        if (scope->sibling_started_during_cooperation)
            fputs("sibling_started_during_cooperation=1\n", stderr);
        if (services & ORES_SOURCE_CONT_CRITICAL_GATE)
            fprintf(stderr, "critical_fast=%u critical_wakes=%u\n",
                scope->activations[0].critical_fast + scope->activations[1].critical_fast,
                scope->activations[0].critical_wakes + scope->activations[1].critical_wakes);
        if (services & ORES_SOURCE_CONT_CHANNEL_FUTURES)
            fprintf(stderr, "channel_submissions=%u channel_completions=%u\n",
                scope->activations[0].channel_submissions + scope->activations[1].channel_submissions,
                scope->activations[0].channel_completions + scope->activations[1].channel_completions);
        if ((services & ORES_SOURCE_CONT_CHANNELS) && !(services & ORES_SOURCE_CONT_ITERATOR))
            fprintf(stderr, "channel_fast=%u channel_wakes=%u\n",
                scope->activations[0].channel_fast + scope->activations[1].channel_fast,
                scope->activations[0].channel_wakes + scope->activations[1].channel_wakes);
        if ((services & ORES_SOURCE_CONT_SCALAR_JOIN) && !(services & ORES_SOURCE_CONT_CHANNELS))
            fprintf(stderr, "join_fast=%u join_wakes=%u\n",
                scope->activations[0].join_fast, scope->activations[0].join_wakes);
        if (caller_driven)
            fprintf(stderr, "caller_carrier=%d spawned_carriers=%zu\n",
                ran_on_caller, spawned_carriers);
        if (policy == ORES_NATIVE_QUEUE_WORK_STEALING)
            fprintf(stderr, "scheduler_mode=work-stealing carrier_limit=%zu spawned_carriers=%zu"
                " stolen_turns=%" PRIu64 "\n", workers, spawned_carriers, stolen_turns);
    }
    pthread_cond_destroy(&scope->completion);
    pthread_mutex_destroy(&scope->mutex);
    const int status = scope->exit_status;
    free(scope);
    return status;

invalid_options:
    fputs("expected --single-threaded, --carriers=1..10 or --scheduler-threads=1..10, "
          "--scheduler-quantum=128..65536, "
          "--scheduler-mode=auto|round-robin|work-stealing, --report-waits, "
          "--report-scheduler or standalone --describe-scheduler\n", stderr);
    return 64;
}
