#include <stdio.h>
#include "oreslang/runtime/NativeActorScheduler.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <sched.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"%d %s\n",__LINE__,#x); abort(); } } while (0)

typedef struct {
    OresNativeActorScheduler *s;
    atomic_int entered, release, notices, peer, child;
} Fixture;

static void receive(void *ctx, size_t i, uint64_t msg) {
    Fixture *f = ctx;
    if (i == 2) { ++f->peer; return; }
    CHECK(i == 1);
    ++f->child;
    if (msg == 1) {
        f->entered = 1;
        while (!f->release) sched_yield();
    }
}

static void notice(void *ctx, size_t i, OresNativeActorTerminalFailure event) {
    Fixture *f = ctx;
    CHECK(i == 0 && event.child.actor_slot == 1);
    CHECK(ores_native_actor_scheduler_try_send(f->s, event.child, 4)
          == ORES_NATIVE_SEND_UNHEALTHY);
    ++f->notices;
}

static void run(int retired_parent) {
    Fixture f = {0};
    f.s = ores_native_actor_scheduler_open_typed_control(3, 2, 3, receive, receive, notice, &f);
    CHECK(f.s);
    OresNativeActorRef parent = ores_native_actor_scheduler_spawn(f.s, 0);
    OresNativeActorRef child = ores_native_actor_scheduler_spawn(f.s, 1);
    OresNativeActorRef peer = ores_native_actor_scheduler_spawn(f.s, 2);
    CHECK(ores_native_actor_scheduler_bind_supervisor(f.s, parent, child));
    OresNativeActorTerminalFailure event = {.child=child, .kind=ORES_NATIVE_CONTROL_PANIC};
    CHECK(!ores_native_actor_scheduler_publish_failure(f.s, peer, event));
    ++event.child.generation;
    CHECK(!ores_native_actor_scheduler_publish_failure(f.s, parent, event));
    event.child = child;
    CHECK(ores_native_actor_scheduler_send(f.s, child, 1));
    while (!f.entered) sched_yield();
    int accepted = 1;
    while (ores_native_actor_scheduler_try_send(f.s, child, 2) == ORES_NATIVE_SEND_ACCEPTED)
        CHECK(++accepted <= 3);
    CHECK(ores_native_actor_scheduler_try_send(f.s, child, 3) == ORES_NATIVE_SEND_MAILBOX_FULL);
    if (retired_parent) CHECK(ores_native_actor_scheduler_stop(f.s, parent));
    CHECK(ores_native_actor_scheduler_publish_failure(f.s, parent, event) == !retired_parent);
    CHECK(!ores_native_actor_scheduler_publish_failure(f.s, parent, event));
    uint64_t receipt = 99;
    CHECK(ores_native_actor_scheduler_try_send_receipted(f.s, child, 3, &receipt)
          == ORES_NATIVE_SEND_UNHEALTHY && !receipt);
    CHECK(ores_native_actor_scheduler_send(f.s, peer, 5));
    while (!f.peer || (!retired_parent && !f.notices)) sched_yield();
    f.release = 1;
    CHECK(ores_native_actor_scheduler_drain(f.s));
    CHECK(f.notices == !retired_parent && f.child == accepted && f.peer == 1);
    CHECK(!ores_native_actor_scheduler_submit(f.s, 1, 6));
    CHECK(!ores_native_actor_scheduler_send(f.s, child, 6));
    CHECK(ores_native_actor_scheduler_stop(f.s, child));
    CHECK(ores_native_actor_scheduler_wait_done(f.s, child));
    if (!retired_parent) {
        CHECK(ores_native_actor_scheduler_reclaim_supervised_leaf_v1(f.s, child));
        OresNativeActorRef next = ores_native_actor_scheduler_spawn(f.s, 1);
        CHECK(next.generation != child.generation);
        CHECK(ores_native_actor_scheduler_bind_supervisor(f.s, parent, next));
        CHECK(!ores_native_actor_scheduler_publish_failure(f.s, parent, event));
        CHECK(!ores_native_actor_scheduler_send(f.s, child, 7));
        CHECK(ores_native_actor_scheduler_send(f.s, next, 8));
        CHECK(ores_native_actor_scheduler_drain(f.s));
        CHECK(f.child == accepted + 1 && f.notices == 1);
    }
    ores_native_actor_scheduler_retire(f.s);
    CHECK(ores_native_actor_scheduler_try_destroy(f.s));
}

int main(void) { run(0); run(1); }
