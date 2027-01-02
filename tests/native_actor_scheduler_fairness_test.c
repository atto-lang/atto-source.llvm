/* One actor wakes itself at once, again and again. On the only carrier, a new
 * task of the same actor and the message of another one still get their turns.
 * Native host test, not a compiled .atto guest test. */
#define _POSIX_C_SOURCE 200809L
#include "oreslang/runtime/NativeActorScheduler.h"
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, \
    "SCHEDULER_FAIRNESS_FAIL %s:%d %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)
enum { ROUNDS = 1000, MOST_WAITING = 64 };

typedef struct {
    OresNativeActorScheduler* s;
    OresNativeActorRef busy, other;
    uint64_t generation;
    unsigned wakes, asked, tasks, messages, longest, task_since, message_since;
    _Atomic int done;
} Fixture;

static void wake_again(Fixture* f) {
    OresNativeWakeTicket ticket;
    ++f->generation;
    CHECK(ores_native_actor_scheduler_reserve_wake(
        f->s, f->busy, f->busy, 1, f->generation, 1, f->generation, &ticket));
    CHECK(ores_native_actor_scheduler_transfer_wake(f->s, ticket));
    CHECK(ores_native_actor_scheduler_publish_wake(f->s, ticket, ORES_NATIVE_WAKE_READY)
        == ORES_NATIVE_WAKE_PUBLISHED);
}
static void longer(Fixture* f, unsigned since) {
    if (f->wakes - since > f->longest) f->longest = f->wakes - since;
}
static void ask(Fixture* f) {
    ++f->asked;
    f->task_since = f->message_since = f->wakes;
    CHECK(ores_native_actor_scheduler_try_schedule_task(f->s, f->busy, 7) == ORES_NATIVE_TASK_ACCEPTED);
    CHECK(ores_native_actor_scheduler_try_send(f->s, f->other, 8) == ORES_NATIVE_SEND_ACCEPTED);
}
static void on_message(void* raw, size_t actor, uint64_t payload) {
    Fixture* f = raw;
    if (actor == f->busy.actor_slot) {
        ask(f);
        wake_again(f);
        return;
    }
    CHECK(payload == 8);
    longer(f, f->message_since);
    ++f->messages;
}
static void on_task(void* raw, size_t actor, uint64_t payload) {
    Fixture* f = raw;
    CHECK(actor == f->busy.actor_slot && payload == 7);
    longer(f, f->task_since);
    ++f->tasks;
}
static void on_wake(void* raw, size_t actor, OresNativeWakeTicket ticket, OresNativeWakeOutcome outcome) {
    Fixture* f = raw;
    (void)ticket;
    CHECK(actor == f->busy.actor_slot && outcome == ORES_NATIVE_WAKE_READY);
    ++f->wakes;
    if (f->tasks != f->asked || f->messages != f->asked)
        CHECK(f->wakes - f->task_since <= MOST_WAITING);
    else {
        if (f->tasks == ROUNDS) {
            atomic_store(&f->done, 1);
            return;
        }
        ask(f);
    }
    wake_again(f);
}
int main(void) {
    Fixture f = {0};
    OresNativeActorSchedulerOptions options = {0};
    options.actor_count = 2;
    options.per_actor_capacity = 4;
    options.workers = 1;
    options.on_message = on_message;
    options.on_wake = on_wake;
    options.on_task = on_task;
    options.on_task_cancel = on_task;
    options.ctx = &f;
    f.s = ores_native_actor_scheduler_open_with_options(&options);
    CHECK(f.s);
    f.busy = ores_native_actor_scheduler_spawn(f.s, 0);
    f.other = ores_native_actor_scheduler_spawn(f.s, 1);
    CHECK(f.busy.scheduler_domain && f.other.scheduler_domain);
    CHECK(ores_native_actor_scheduler_try_send(f.s, f.busy, 1) == ORES_NATIVE_SEND_ACCEPTED);
    const struct timespec moment = { 0, 1000000 };
    while (!atomic_load(&f.done)) nanosleep(&moment, NULL);
    ores_native_actor_scheduler_retire(f.s);
    CHECK(ores_native_actor_scheduler_drain(f.s));
    CHECK(f.tasks == ROUNDS && f.messages == ROUNDS);
    CHECK(ores_native_actor_scheduler_try_destroy(f.s));
    printf("SCHEDULER_FAIRNESS_PASS rounds=%d longest_wait=%u\n", ROUNDS, f.longest);
    return 0;
}
