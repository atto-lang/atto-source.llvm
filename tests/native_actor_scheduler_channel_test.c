/* Actual native scheduler/wake ABI. No guest-language lowering is asserted. */
#define _POSIX_C_SOURCE 200809L
#include "oreslang/runtime/NativeActorScheduler.h"
#include "oreslang/runtime/NativeOresVM.h"

#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "CHANNEL_WAKE_FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); \
    abort(); \
} } while (0)

enum { ACTORS = 9, COMMANDS = 66, CHANNEL_WAIT_LIMIT = 64 };
enum Operation {
    MARK, READ, WRITE, DIRECT_READ, DIRECT_WRITE, DEFER_CLOSE,
    CRITICAL_HOLD, CRITICAL_WAIT, CRITICAL_PROBE
};
typedef struct {
    enum Operation operation;
    uint32_t channel;
    int64_t value;
    uint64_t timeout_ns;
    int expect_rejection;
    OresNativeWakeTicket ticket;
    atomic_int armed, resumed;
    OresNativeWakeOutcome outcome;
    OresNativeChannelWakeResult result;
    int64_t observed;
    OresNativeChannelWakeResult direct_result;
    int64_t direct_value;
} Command;

typedef struct {
    OresNativeActorScheduler* scheduler;
    OresNativeActorRef actors[ACTORS];
    Command commands[COMMANDS];
    atomic_int allow_close_return;
    atomic_int release_critical, critical_released, allow_wait_return;
    int hold_waiter;
} Fixture;

static void wait_for(atomic_int* flag) {
    const struct timespec pause = {0, 1000000};
    for (int i = 0; i < 5000; ++i) {
        if (atomic_load_explicit(flag, memory_order_acquire)) return;
        nanosleep(&pause, NULL);
    }
    CHECK(0 && "carrier did not make progress");
}

static void on_data(void* raw, size_t actor, uint64_t id) {
    Fixture* f = raw;
    CHECK(actor < ACTORS && id && id <= COMMANDS);
    Command* c = &f->commands[id - 1];
    CHECK(ores_native_actor_scheduler_is_current_actor(f->scheduler, f->actors[actor]));
    if (c->operation == DEFER_CLOSE) {
        CHECK(ores_native_actor_scheduler_close_channel_on_turn_exit(f->scheduler, c->channel));
        CHECK(!ores_native_actor_scheduler_close_channel_on_turn_exit(f->scheduler, c->channel));
        atomic_store_explicit(&c->armed, 1, memory_order_release);
        wait_for(&f->allow_close_return);
        return;
    }
    if (c->operation == CRITICAL_HOLD || c->operation == CRITICAL_PROBE) {
        CHECK(ores_native_actor_scheduler_try_enter_critical(f->scheduler)
            == ORES_NATIVE_CRITICAL_ENTERED);
        CHECK(ores_native_actor_scheduler_try_enter_critical(f->scheduler)
            == ORES_NATIVE_CRITICAL_DENIED);
        if (c->operation == CRITICAL_HOLD) {
            atomic_store_explicit(&c->armed, 1, memory_order_release);
            wait_for(&f->release_critical);
        }
        CHECK(ores_native_actor_scheduler_leave_critical(f->scheduler));
        CHECK(!ores_native_actor_scheduler_leave_critical(f->scheduler));
        atomic_store_explicit(&f->critical_released, 1, memory_order_release);
        atomic_store_explicit(&c->armed, 1, memory_order_release);
        return;
    }
    if (c->operation == CRITICAL_WAIT) {
        CHECK(ores_native_actor_scheduler_try_enter_critical(f->scheduler)
            == ORES_NATIVE_CRITICAL_PENDING);
        CHECK(ores_native_actor_scheduler_reserve_wake(f->scheduler,
            f->actors[actor], f->actors[actor], id, 1, 1, 1, &c->ticket));
        CHECK(ores_native_actor_scheduler_arm_critical(f->scheduler, c->ticket));
        CHECK(ores_native_actor_scheduler_publish_wake(f->scheduler, c->ticket, ORES_NATIVE_WAKE_READY)
            == ORES_NATIVE_WAKE_INVALID);
        CHECK(!ores_native_actor_scheduler_abort_transferred_wake(f->scheduler, c->ticket));
        CHECK(!ores_native_actor_scheduler_arm_wake_timer(f->scheduler, c->ticket, 1));
        atomic_store_explicit(&c->armed, 1, memory_order_release);
        if (f->hold_waiter) wait_for(&f->allow_wait_return);
        return;
    }
    if (c->operation == DIRECT_READ || c->operation == DIRECT_WRITE) {
        c->direct_value = INT64_C(917);
        c->direct_result = ores_native_actor_scheduler_channel_transfer_i64(
            f->scheduler, c->channel, f->actors[actor],
            (OresNativeChannelContinuation){id, 1, 1, 1},
            c->operation == DIRECT_WRITE, c->value, &c->direct_value);
    } else if (c->operation != MARK) {
        CHECK(ores_native_actor_scheduler_reserve_wake(f->scheduler,
            f->actors[actor], f->actors[actor], id, 1, 1, 1, &c->ticket));
        const int admitted = c->operation == READ
            ? ores_native_actor_scheduler_arm_channel_read(
                f->scheduler, c->channel, c->ticket)
            : ores_native_actor_scheduler_arm_channel_write(
                f->scheduler, c->channel, c->ticket, c->value);
        CHECK(admitted == !c->expect_rejection);
        if (!admitted) CHECK(ores_native_actor_scheduler_cancel_wake(f->scheduler, c->ticket));
        CHECK(!atomic_load_explicit(&c->resumed, memory_order_relaxed));
        if (c->timeout_ns) CHECK(ores_native_actor_scheduler_arm_wake_timer(
            f->scheduler, c->ticket, c->timeout_ns));
    }
    atomic_store_explicit(&c->armed, 1, memory_order_release);
}

static void on_wake(void* raw, size_t actor, OresNativeWakeTicket ticket,
                    OresNativeWakeOutcome outcome) {
    Fixture* f = raw;
    CHECK(actor < ACTORS && ticket.continuation_slot
        && ticket.continuation_slot <= COMMANDS);
    CHECK(ores_native_actor_scheduler_is_current_actor(f->scheduler, f->actors[actor]));
    Command* c = &f->commands[ticket.continuation_slot - 1];
    CHECK(atomic_load_explicit(&c->armed, memory_order_acquire));
    CHECK(!atomic_load_explicit(&c->resumed, memory_order_relaxed));
    if (c->operation == CRITICAL_WAIT) {
        CHECK(ores_native_actor_scheduler_current_wake_reason(f->scheduler, ticket)
            == ORES_NATIVE_REASON_LOCK_WAIT);
        OresNativeWakeTicket stale = ticket;
        ++stale.continuation_generation;
        CHECK(!ores_native_actor_scheduler_claim_critical(f->scheduler, stale));
        const int granted = ores_native_actor_scheduler_claim_critical(f->scheduler, ticket);
        CHECK(granted == (outcome == ORES_NATIVE_WAKE_READY));
        CHECK(!ores_native_actor_scheduler_claim_critical(f->scheduler, ticket));
        if (granted) CHECK(ores_native_actor_scheduler_leave_critical(f->scheduler));
        c->outcome = outcome;
        atomic_store_explicit(&c->resumed, 1, memory_order_release);
        return;
    }
    if (c->operation == DIRECT_READ || c->operation == DIRECT_WRITE) {
        CHECK(c->direct_result == ORES_NATIVE_CHANNEL_PARKED);
        CHECK(ores_native_actor_scheduler_current_wake_reason(f->scheduler, ticket)
            == ORES_NATIVE_REASON_CHANNEL_WAIT);
    }
    OresNativeWakeTicket stale = ticket;
    ++stale.slot_generation;
    CHECK(ores_native_actor_scheduler_current_channel_result(
        f->scheduler, stale, NULL) == ORES_NATIVE_CHANNEL_NONE);
    c->observed = INT64_C(917);
    c->outcome = outcome;
    c->result = ores_native_actor_scheduler_current_channel_result(
        f->scheduler, ticket, &c->observed);
    atomic_store_explicit(&c->resumed, 1, memory_order_release);
}

static void open_fixture_with_workers(Fixture* f, uint32_t capacity, size_t workers) {
    f->scheduler = ores_native_actor_scheduler_open_with_wakes(
        ACTORS, 8, workers, on_data, NULL, NULL, on_wake, f);
    CHECK(f->scheduler);
    CHECK(!ores_native_actor_scheduler_configure_channels(f->scheduler, 2, UINT32_MAX));
    CHECK(ores_native_actor_scheduler_configure_channels(f->scheduler, 2, capacity));
    CHECK(!ores_native_actor_scheduler_configure_channels(f->scheduler, 2, capacity));
    CHECK(ores_native_actor_scheduler_configure_timers(f->scheduler, 8));
    for (size_t i = 0; i < ACTORS; ++i) {
        f->actors[i] = ores_native_actor_scheduler_spawn(f->scheduler, i);
        CHECK(f->actors[i].generation);
    }
    for (size_t i = 0; i < COMMANDS; ++i) {
        atomic_init(&f->commands[i].armed, 0);
        atomic_init(&f->commands[i].resumed, 0);
    }
    atomic_init(&f->allow_close_return, 0);
    atomic_init(&f->release_critical, 0);
    atomic_init(&f->critical_released, 0);
    atomic_init(&f->allow_wait_return, 0);
}

static void open_fixture(Fixture* f, uint32_t capacity) {
    open_fixture_with_workers(f, capacity, 1);
}

static void close_fixture(Fixture* f) {
    ores_native_actor_scheduler_retire(f->scheduler);
    CHECK(ores_native_actor_scheduler_drain(f->scheduler));
    CHECK(ores_native_actor_scheduler_try_destroy(f->scheduler));
}

static Command* submit(Fixture* f, size_t actor, uint64_t id,
                       enum Operation op, uint32_t channel, int64_t value, uint64_t timeout) {
    Command* c = &f->commands[id - 1];
    c->operation = op;
    c->channel = channel;
    c->value = value;
    c->timeout_ns = timeout;
    CHECK(ores_native_actor_scheduler_send(f->scheduler, f->actors[actor], id));
    wait_for(&c->armed);
    return c;
}

static void expect(Command* c, OresNativeChannelWakeResult result,
                   OresNativeWakeOutcome outcome, int64_t value) {
    wait_for(&c->resumed);
    CHECK(c->outcome == outcome);
    CHECK(c->result == result);
    CHECK(c->observed == (result == ORES_NATIVE_CHANNEL_READ ? value : 917));
}

static void test_close_retires_before_eof(void) {
    Fixture f = {0};
    open_fixture_with_workers(&f, 0, 2);
    CHECK(!ores_native_actor_scheduler_close_channel_on_turn_exit(f.scheduler, 0));
    submit(&f, 0, 1, DEFER_CLOSE, 0, 0, 0);
    CHECK(!ores_native_actor_scheduler_close_channel(f.scheduler, 0));
    Command* reader = submit(&f, 1, 2, READ, 0, 0, 0);
    /* WAKE outranks this next DATA on the same lane. Its admission proves
     * the previous read parked while the producer still held its lease. */
    submit(&f, 1, 3, MARK, 0, 0, 0);
    CHECK(!atomic_load_explicit(&reader->resumed, memory_order_acquire));
    atomic_store_explicit(&f.allow_close_return, 1, memory_order_release);
    expect(reader, ORES_NATIVE_CHANNEL_EOF, ORES_NATIVE_WAKE_READY, 0);
    close_fixture(&f);
}

enum CriticalRace { STOP_HOLDER, STOP_QUEUED, STOP_DORMANT, RETIRE_PENDING };

static void test_critical_stop(enum CriticalRace race) {
    Fixture f = {0};
    open_fixture_with_workers(&f, 0, 2);
    CHECK(ores_native_actor_scheduler_configure_critical(f.scheduler));
    CHECK(!ores_native_actor_scheduler_configure_critical(f.scheduler));
    CHECK(ores_native_actor_scheduler_try_enter_critical(f.scheduler) == ORES_NATIVE_CRITICAL_DENIED);
    f.hold_waiter = race == STOP_DORMANT;
    submit(&f, 0, 1, CRITICAL_HOLD, 0, 0, 0);
    Command* waiter = submit(&f, 1, 2, CRITICAL_WAIT, 0, 0, 0);

    if (race == STOP_DORMANT) {
        /* The grant is published while the waiter remains in its original
         * DATA turn, so its READY continuation cannot acquire its lease yet. */
        atomic_store_explicit(&f.release_critical, 1, memory_order_release);
        wait_for(&f.critical_released);
        CHECK(ores_native_actor_scheduler_stop_sealed(f.scheduler, f.actors[1]));
        CHECK(!atomic_load_explicit(&waiter->resumed, memory_order_acquire));
        atomic_store_explicit(&f.allow_wait_return, 1, memory_order_release);
        wait_for(&waiter->resumed);
        CHECK(waiter->outcome == ORES_NATIVE_WAKE_CANCELLED);
    } else {
        submit(&f, 2, 3, MARK, 0, 0, 0);
        if (race == RETIRE_PENDING) {
            ores_native_actor_scheduler_retire(f.scheduler);
            CHECK(!ores_native_actor_scheduler_poll_done(f.scheduler, f.actors[0]));
            atomic_store_explicit(&f.release_critical, 1, memory_order_release);
            CHECK(ores_native_actor_scheduler_wait_done(f.scheduler, f.actors[1]));
            CHECK(!atomic_load_explicit(&waiter->resumed, memory_order_acquire));
            close_fixture(&f);
            return;
        }
        const size_t stopped = race == STOP_HOLDER ? 0 : 1;
        CHECK(ores_native_actor_scheduler_stop_sealed(f.scheduler, f.actors[stopped]));
        CHECK(!atomic_load_explicit(&waiter->resumed, memory_order_acquire));
        if (race == STOP_HOLDER)
            CHECK(!ores_native_actor_scheduler_poll_done(f.scheduler, f.actors[0]));
        atomic_store_explicit(&f.release_critical, 1, memory_order_release);
        wait_for(&f.critical_released);
        if (race == STOP_HOLDER) {
            wait_for(&waiter->resumed);
            CHECK(waiter->outcome == ORES_NATIVE_WAKE_READY);
        } else {
            CHECK(ores_native_actor_scheduler_wait_done(f.scheduler, f.actors[1]));
            CHECK(!atomic_load_explicit(&waiter->resumed, memory_order_acquire));
        }
    }
    submit(&f, 2, 4, CRITICAL_PROBE, 0, 0, 0);
    close_fixture(&f);
}

static void test_rendezvous_and_park(void) {
    Fixture f = {0};
    open_fixture(&f, 0);
    Command* reader = submit(&f, 0, 1, READ, 0, 0, UINT64_C(30000000000));
    /* The only carrier can execute an unrelated actor while this read waits. */
    (void)submit(&f, 2, 2, MARK, 0, 0, 0);
    CHECK(!atomic_load_explicit(&reader->resumed, memory_order_acquire));
    CHECK(ores_native_actor_scheduler_current_channel_result(
        f.scheduler, reader->ticket, NULL) == ORES_NATIVE_CHANNEL_NONE);
    Command* writer = submit(&f, 1, 3, WRITE, 0, INT64_MIN, 0);
    expect(reader, ORES_NATIVE_CHANNEL_READ, ORES_NATIVE_WAKE_READY, INT64_MIN);
    expect(writer, ORES_NATIVE_CHANNEL_WRITTEN, ORES_NATIVE_WAKE_READY, 0);
    CHECK(ores_native_actor_scheduler_pending_timers(f.scheduler) == 0);

    Command* blocked_writer = submit(&f, 1, 4, WRITE, 1, -55, 0);
    (void)submit(&f, 2, 5, MARK, 0, 0, 0);
    CHECK(!atomic_load_explicit(&blocked_writer->resumed, memory_order_acquire));
    Command* second_reader = submit(&f, 0, 6, READ, 1, 0, 0);
    expect(second_reader, ORES_NATIVE_CHANNEL_READ, ORES_NATIVE_WAKE_READY, -55);
    expect(blocked_writer, ORES_NATIVE_CHANNEL_WRITTEN, ORES_NATIVE_WAKE_READY, 0);
    CHECK(!ores_native_actor_scheduler_cancel_channel_wait(f.scheduler, reader->ticket));
    close_fixture(&f);
}

static void test_buffer_fifo_close(void) {
    Fixture f = {0};
    open_fixture(&f, 1);
    Command* first = submit(&f, 0, 1, WRITE, 0, 11, 0);
    expect(first, ORES_NATIVE_CHANNEL_WRITTEN, ORES_NATIVE_WAKE_READY, 0);
    Command* second = submit(&f, 1, 2, WRITE, 0, 22, 0);
    Command* third = submit(&f, 0, 3, WRITE, 0, 33, 0);
    CHECK(!atomic_load_explicit(&second->resumed, memory_order_acquire));
    expect(submit(&f, 2, 4, READ, 0, 0, 0),
           ORES_NATIVE_CHANNEL_READ, ORES_NATIVE_WAKE_READY, 11);
    expect(second, ORES_NATIVE_CHANNEL_WRITTEN, ORES_NATIVE_WAKE_READY, 0);
    CHECK(!atomic_load_explicit(&third->resumed, memory_order_acquire));
    CHECK(ores_native_actor_scheduler_close_channel(f.scheduler, 0));
    CHECK(!ores_native_actor_scheduler_close_channel(f.scheduler, 0));
    expect(third, ORES_NATIVE_CHANNEL_CLOSED, ORES_NATIVE_WAKE_FAILED, 0);
    expect(submit(&f, 2, 5, READ, 0, 0, 0),
           ORES_NATIVE_CHANNEL_READ, ORES_NATIVE_WAKE_READY, 22);
    expect(submit(&f, 2, 6, READ, 0, 0, 0),
           ORES_NATIVE_CHANNEL_EOF, ORES_NATIVE_WAKE_READY, 0);
    close_fixture(&f);
}

static Command* direct(Fixture* f, size_t actor, uint64_t id, enum Operation op,
        int64_t input, OresNativeChannelWakeResult result, int64_t output) {
    Command* c = submit(f, actor, id, op, 0, input, 0);
    CHECK(c->direct_result == result);
    CHECK(c->direct_value == (result == ORES_NATIVE_CHANNEL_READ ? output : 917));
    return c;
}

static void test_channel_transfer_current_turn(void) {
    Fixture buffered = {0};
    open_fixture_with_workers(&buffered, 1, 2);
    CHECK(ores_native_actor_scheduler_channel_transfer_i64(buffered.scheduler, 0,
        buffered.actors[0], (OresNativeChannelContinuation){1, 1, 1, 1}, 1, -1, NULL)
        == ORES_NATIVE_CHANNEL_NONE);
    direct(&buffered, 0, 1, DIRECT_WRITE, 40, ORES_NATIVE_CHANNEL_WRITTEN, 0);
    Command* older = direct(&buffered, 1, 2, DIRECT_WRITE, INT64_MIN, ORES_NATIVE_CHANNEL_PARKED, 0);
    Command* newer = direct(&buffered, 0, 3, DIRECT_WRITE, 42, ORES_NATIVE_CHANNEL_PARKED, 0);
    CHECK(ores_native_actor_scheduler_wakes_completed(buffered.scheduler) == 0);
    direct(&buffered, 2, 4, DIRECT_READ, 0, ORES_NATIVE_CHANNEL_READ, 40);
    expect(older, ORES_NATIVE_CHANNEL_WRITTEN, ORES_NATIVE_WAKE_READY, 0);
    CHECK(!atomic_load_explicit(&newer->resumed, memory_order_acquire));
    direct(&buffered, 2, 5, DIRECT_READ, 0, ORES_NATIVE_CHANNEL_READ, INT64_MIN);
    expect(newer, ORES_NATIVE_CHANNEL_WRITTEN, ORES_NATIVE_WAKE_READY, 0);
    CHECK(ores_native_actor_scheduler_close_channel(buffered.scheduler, 0));
    direct(&buffered, 2, 6, DIRECT_READ, 0, ORES_NATIVE_CHANNEL_READ, 42);
    direct(&buffered, 2, 7, DIRECT_READ, 0, ORES_NATIVE_CHANNEL_EOF, 0);
    direct(&buffered, 2, 8, DIRECT_WRITE, -1, ORES_NATIVE_CHANNEL_CLOSED, 0);
    ores_native_actor_scheduler_retire(buffered.scheduler);
    CHECK(ores_native_actor_scheduler_drain(buffered.scheduler));
    CHECK(ores_native_actor_scheduler_wakes_completed(buffered.scheduler) == 2);
    CHECK(ores_native_actor_scheduler_try_destroy(buffered.scheduler));

    Fixture rendezvous = {0};
    open_fixture_with_workers(&rendezvous, 0, 2);
    Command* reader = direct(&rendezvous, 0, 1, DIRECT_READ, 0, ORES_NATIVE_CHANNEL_PARKED, 0);
    direct(&rendezvous, 1, 2, DIRECT_WRITE, 42, ORES_NATIVE_CHANNEL_WRITTEN, 0);
    expect(reader, ORES_NATIVE_CHANNEL_READ, ORES_NATIVE_WAKE_READY, 42);
    Command* writer = direct(&rendezvous, 2, 3, DIRECT_WRITE, INT64_MAX, ORES_NATIVE_CHANNEL_PARKED, 0);
    direct(&rendezvous, 1, 4, DIRECT_READ, 0, ORES_NATIVE_CHANNEL_READ, INT64_MAX);
    expect(writer, ORES_NATIVE_CHANNEL_WRITTEN, ORES_NATIVE_WAKE_READY, 0);
    ores_native_actor_scheduler_retire(rendezvous.scheduler);
    CHECK(ores_native_actor_scheduler_drain(rendezvous.scheduler));
    CHECK(ores_native_actor_scheduler_wakes_completed(rendezvous.scheduler) == 2);
    CHECK(ores_native_actor_scheduler_try_destroy(rendezvous.scheduler));
}

static void test_cancel_timeout_stop(void) {
    Fixture f = {0};
    open_fixture(&f, 0);
    Command* cancelled = submit(&f, 0, 1, READ, 0, 0, 0);
    Command* stopped = submit(&f, 1, 2, READ, 0, 0, 0);
    CHECK(ores_native_actor_scheduler_cancel_channel_wait(f.scheduler, cancelled->ticket));
    CHECK(!ores_native_actor_scheduler_cancel_channel_wait(f.scheduler, cancelled->ticket));
    expect(cancelled, ORES_NATIVE_CHANNEL_NONE, ORES_NATIVE_WAKE_CANCELLED, 0);

    CHECK(ores_native_actor_scheduler_stop_sealed(f.scheduler, f.actors[1]));
    CHECK(ores_native_actor_scheduler_outstanding_wake_loans(f.scheduler, f.actors[1]) == 0);
    CHECK(!ores_native_actor_scheduler_cancel_channel_wait(f.scheduler, stopped->ticket));

    Command* timeout = submit(&f, 0, 3, READ, 0, 0, UINT64_C(10000000));
    expect(timeout, ORES_NATIVE_CHANNEL_NONE, ORES_NATIVE_WAKE_READY, 0);
    Command* writer = submit(&f, 2, 4, WRITE, 0, 42, 0);
    CHECK(!atomic_load_explicit(&writer->resumed, memory_order_acquire));
    expect(submit(&f, 0, 5, READ, 0, 0, 0),
           ORES_NATIVE_CHANNEL_READ, ORES_NATIVE_WAKE_READY, 42);
    expect(writer, ORES_NATIVE_CHANNEL_WRITTEN, ORES_NATIVE_WAKE_READY, 0);
    CHECK(!atomic_load_explicit(&stopped->resumed, memory_order_acquire));

    Command* pending = submit(&f, 0, 6, READ, 1, 0, 0);
    CHECK(ores_native_actor_scheduler_close_channel(f.scheduler, 1));
    expect(pending, ORES_NATIVE_CHANNEL_EOF, ORES_NATIVE_WAKE_READY, 0);
    close_fixture(&f);
}

static void test_channel_quota_refunds_credit(void) {
    Fixture f = {0};
    open_fixture(&f, 0);
    for (uint64_t i = 0; i < CHANNEL_WAIT_LIMIT; ++i) {
        (void)submit(&f, i / ORES_NATIVE_WAKE_CREDITS_PER_ACTOR, i + 1, READ, 0, 0, 0);
    }
    f.commands[CHANNEL_WAIT_LIMIT].expect_rejection = 1;
    const size_t extra_actor = CHANNEL_WAIT_LIMIT / ORES_NATIVE_WAKE_CREDITS_PER_ACTOR;
    (void)submit(&f, extra_actor, CHANNEL_WAIT_LIMIT + 1, READ, 0, 0, 0);
    CHECK(ores_native_actor_scheduler_outstanding_wake_loans(f.scheduler, f.actors[extra_actor]) == 0);
    CHECK(ores_native_actor_scheduler_cancel_channel_wait(f.scheduler, f.commands[0].ticket));
    expect(&f.commands[0], ORES_NATIVE_CHANNEL_NONE, ORES_NATIVE_WAKE_CANCELLED, 0);
    Command* replacement = submit(&f, extra_actor, CHANNEL_WAIT_LIMIT + 2, READ, 0, 0, 0);
    CHECK(ores_native_actor_scheduler_close_channel(f.scheduler, 0));
    for (size_t i = 1; i < CHANNEL_WAIT_LIMIT; ++i)
        expect(&f.commands[i], ORES_NATIVE_CHANNEL_EOF, ORES_NATIVE_WAKE_READY, 0);
    expect(replacement, ORES_NATIVE_CHANNEL_EOF, ORES_NATIVE_WAKE_READY, 0);
    close_fixture(&f);
}

typedef struct {
    OresNativeVM* vm;
    enum OresNativeVMDomain domain;
    OresNativeActorRef actor;
    atomic_int resumed;
} VmChannel;

static void on_vm_data(void* raw, size_t slot, uint64_t id) {
    VmChannel* f = raw;
    CHECK(slot == 0 && id);
    OresNativeWakeTicket ticket;
    CHECK(ores_native_vm_actor_reserve_wake(f->vm, f->domain, f->actor, f->actor,
        id, 1, 1, 1, &ticket));
    CHECK(!ores_native_vm_actor_arm_channel_write(
        f->vm, ORES_NATIVE_VM_MAIN, 0, ticket, 70));
    CHECK(ores_native_vm_actor_arm_channel_write(f->vm, f->domain, 0, ticket, 70));
    CHECK(!atomic_load_explicit(&f->resumed, memory_order_relaxed));
}

static void on_vm_wake(void* raw, size_t slot, OresNativeWakeTicket ticket,
                       OresNativeWakeOutcome outcome) {
    VmChannel* f = raw;
    CHECK(slot == 0 && outcome == ORES_NATIVE_WAKE_READY);
    CHECK(ores_native_vm_actor_current_channel_result(f->vm, ORES_NATIVE_VM_MAIN,
        ticket, NULL) == ORES_NATIVE_CHANNEL_NONE);
    CHECK(ores_native_vm_actor_current_channel_result(f->vm, f->domain,
        ticket, NULL) == ORES_NATIVE_CHANNEL_WRITTEN);
    atomic_store_explicit(&f->resumed, 1, memory_order_release);
}

static void test_vm_domain_fence(void) {
    VmChannel f = { .domain = ORES_NATIVE_VM_TRUSTED_PRIVATE };
    atomic_init(&f.resumed, 0);
    OresNativeVMConfig cfg = {0};
    OresNativeVMWakeConfig wakes = {0};
    for (int i = 0; i < ORES_NATIVE_VM_DOMAIN_COUNT; ++i) {
        cfg.domains[i] = (OresNativeVMDomainConfig) {
            .actor_slots = 1, .mailbox_capacity = 4, .carrier_workers = 1,
            .on_message = on_vm_data, .context = &f
        };
        wakes.domains[i] = on_vm_wake;
    }
    f.vm = ores_native_vm_open_with_wakes(&cfg, &wakes);
    CHECK(f.vm);
    CHECK(ores_native_vm_configure_channels(f.vm, ORES_NATIVE_VM_MAIN, 1, 0));
    CHECK(ores_native_vm_configure_channels(f.vm, f.domain, 1, 1));
    f.actor = ores_native_vm_spawn(f.vm, f.domain, 0);
    CHECK(f.actor.generation);
    CHECK(ores_native_vm_try_send(f.vm, f.domain, f.actor, 1) == ORES_NATIVE_SEND_ACCEPTED);
    wait_for(&f.resumed);
    CHECK(ores_native_vm_started_carriers(f.vm, ORES_NATIVE_VM_MAIN) == 0);
    CHECK(ores_native_vm_close_channel(f.vm, f.domain, 0));
    CHECK(ores_native_vm_close(f.vm));
}

enum { JOIN_ROOT, JOIN_CHILD, JOIN_OBSERVER, JOIN_LANES };
typedef struct {
    OresNativeActorScheduler* scheduler;
    OresNativeActorRef actors[JOIN_LANES];
    atomic_int joined, armed, returned, release_child, observer_ran;
    int fast_join, terminal_before_arm;
    OresNativeWakeOutcome outcome;
} ScalarJoinFixture;

static void on_join_data(void* raw, size_t lane, uint64_t payload) {
    ScalarJoinFixture* f = raw;
    CHECK(payload == 1);
    if (lane == JOIN_OBSERVER) {
        atomic_store(&f->observer_ran, 1);
    } else if (lane == JOIN_CHILD) {
        CHECK(ores_native_actor_scheduler_complete_scalar_child(f->scheduler, INT64_MIN));
        CHECK(!ores_native_actor_scheduler_complete_scalar_child(f->scheduler, 2));
        atomic_store(&f->returned, 1);
        wait_for(&f->release_child);
    } else {
        CHECK(lane == JOIN_ROOT);
        CHECK(!ores_native_actor_scheduler_complete_scalar_child(f->scheduler, 2));
        int64_t value = 7;
        if (f->fast_join) {
            CHECK(ores_native_actor_scheduler_try_scalar_join(f->scheduler, &value)
                == ORES_NATIVE_SCALAR_JOIN_READY && value == INT64_MIN);
            CHECK(ores_native_actor_scheduler_try_scalar_join(f->scheduler, &value)
                == ORES_NATIVE_SCALAR_JOIN_DENIED);
            f->outcome = ORES_NATIVE_WAKE_READY;
            atomic_store(&f->armed, 1);
            atomic_store(&f->joined, 1);
            return;
        }
        if (!f->terminal_before_arm) {
            CHECK(ores_native_actor_scheduler_try_scalar_join(f->scheduler, &value)
                == ORES_NATIVE_SCALAR_JOIN_PENDING && value == 7);
        }
        OresNativeWakeTicket ticket, duplicate;
        const OresNativeActorRef ref = f->actors[lane];
        CHECK(ores_native_actor_scheduler_reserve_wake(f->scheduler, ref, ref, 1, 1, 1, 1, &ticket));
        CHECK(ores_native_actor_scheduler_arm_scalar_join(f->scheduler, ticket));
        CHECK(ores_native_actor_scheduler_publish_wake(f->scheduler, ticket, ORES_NATIVE_WAKE_READY)
            == ORES_NATIVE_WAKE_INVALID);
        CHECK(!ores_native_actor_scheduler_abort_transferred_wake(f->scheduler, ticket));
        CHECK(!ores_native_actor_scheduler_arm_wake_timer(f->scheduler, ticket, 1));
        CHECK(ores_native_actor_scheduler_reserve_wake(f->scheduler, ref, ref, 2, 1, 1, 1, &duplicate));
        CHECK(!ores_native_actor_scheduler_arm_scalar_join(f->scheduler, duplicate));
        CHECK(ores_native_actor_scheduler_cancel_wake(f->scheduler, duplicate));
        atomic_store(&f->armed, 1);
    }
}

static void on_join_wake(void* raw, size_t lane, OresNativeWakeTicket ticket,
                        OresNativeWakeOutcome outcome) {
    ScalarJoinFixture* f = raw;
    CHECK(lane == JOIN_ROOT && atomic_load(&f->armed) && !atomic_load(&f->joined));
    CHECK(ores_native_actor_scheduler_poll_done(f->scheduler, f->actors[JOIN_CHILD]));
    CHECK(ores_native_actor_scheduler_current_wake_reason(f->scheduler, ticket)
        == ORES_NATIVE_REASON_TASK_JOIN);
    int64_t value = 7;
    OresNativeWakeTicket stale = ticket;
    ++stale.slot_generation;
    CHECK(!ores_native_actor_scheduler_current_scalar_join(f->scheduler, stale, &value));
    CHECK(value == 7);
    CHECK(ores_native_actor_scheduler_current_scalar_join(f->scheduler, ticket, &value)
        == (outcome == ORES_NATIVE_WAKE_READY));
    CHECK(value == (outcome == ORES_NATIVE_WAKE_READY ? INT64_MIN : 7));
    CHECK(!ores_native_actor_scheduler_current_scalar_join(f->scheduler, ticket, &value));
    f->outcome = outcome;
    atomic_store(&f->joined, 1);
}

static void test_scalar_join(void) {
    enum { WAIT_FOR_LOAN, CHILD_FIRST_FAST, CHILD_FIRST_ARM, STOP_PARENT, STOP_CHILD };
    for (int scenario = WAIT_FOR_LOAN; scenario <= STOP_CHILD; ++scenario) {
        ScalarJoinFixture f = {0};
        f.fast_join = scenario == CHILD_FIRST_FAST;
        f.terminal_before_arm = scenario == CHILD_FIRST_ARM;
        f.scheduler = ores_native_actor_scheduler_open_with_wakes(
            JOIN_LANES, 1, 1, on_join_data, NULL, NULL, on_join_wake, &f);
        CHECK(f.scheduler);
        CHECK(ores_native_actor_scheduler_configure_timers(f.scheduler, 1));
        for (size_t i = 0; i < JOIN_LANES; ++i) f.actors[i] = ores_native_actor_scheduler_spawn(f.scheduler, i);
        const OresNativeActorRef parent = f.actors[JOIN_ROOT], child = f.actors[JOIN_CHILD];
        CHECK(ores_native_actor_scheduler_bind_scalar_join(f.scheduler, parent, child));
        CHECK(!ores_native_actor_scheduler_bind_scalar_join(f.scheduler, parent, child));

        if (f.fast_join || f.terminal_before_arm) {
            atomic_store(&f.release_child, 1);
            CHECK(ores_native_actor_scheduler_send(f.scheduler, child, 1));
            wait_for(&f.returned);
            CHECK(ores_native_actor_scheduler_wait_done(f.scheduler, child));
        }
        if (scenario == WAIT_FOR_LOAN) CHECK(ores_native_actor_scheduler_retain_resource(f.scheduler, child));
        CHECK(ores_native_actor_scheduler_send(f.scheduler, parent, 1));
        wait_for(&f.armed);
        if (scenario == WAIT_FOR_LOAN) {
            CHECK(ores_native_actor_scheduler_send(f.scheduler, child, 1));
            wait_for(&f.returned);
            CHECK(!atomic_load(&f.joined));
            atomic_store(&f.release_child, 1);
            CHECK(ores_native_actor_scheduler_send(f.scheduler, f.actors[JOIN_OBSERVER], 1));
            wait_for(&f.observer_ran);
            CHECK(!atomic_load(&f.joined));
            CHECK(ores_native_actor_scheduler_release_resource(f.scheduler, child));
        } else if (scenario == STOP_PARENT) {
            CHECK(ores_native_actor_scheduler_stop_sealed(f.scheduler, parent));
            CHECK(ores_native_actor_scheduler_wait_done(f.scheduler, parent));
            CHECK(ores_native_actor_scheduler_outstanding_wake_loans(f.scheduler, parent) == 0);
            atomic_store(&f.release_child, 1);
            CHECK(ores_native_actor_scheduler_send(f.scheduler, child, 1));
            wait_for(&f.returned);
            CHECK(ores_native_actor_scheduler_wait_done(f.scheduler, child));
        } else if (scenario == STOP_CHILD) {
            CHECK(ores_native_actor_scheduler_stop_sealed(f.scheduler, child));
        }
        if (scenario != STOP_PARENT) {
            wait_for(&f.joined);
            CHECK(f.outcome == (scenario == STOP_CHILD ? ORES_NATIVE_WAKE_FAILED : ORES_NATIVE_WAKE_READY));
        }
        ores_native_actor_scheduler_retire(f.scheduler);
        CHECK(ores_native_actor_scheduler_drain(f.scheduler));
        CHECK(ores_native_actor_scheduler_wakes_completed(f.scheduler)
            == (uint64_t)(!f.fast_join && scenario != STOP_PARENT));
        if (scenario == STOP_PARENT) CHECK(!atomic_load(&f.joined));
        CHECK(ores_native_actor_scheduler_try_destroy(f.scheduler));
    }
}

int main(void) {
    test_scalar_join();
    test_critical_stop(STOP_HOLDER);
    test_critical_stop(STOP_QUEUED);
    test_critical_stop(STOP_DORMANT);
    test_critical_stop(RETIRE_PENDING);
    test_close_retires_before_eof();
    test_rendezvous_and_park();
    test_buffer_fifo_close();
    test_channel_transfer_current_turn();
    test_cancel_timeout_stop();
    test_channel_quota_refunds_credit();
    test_vm_domain_fence();
    puts("NATIVE_SCHEDULER_CHANNEL_WAKE_PASS");
    return 0;
}
