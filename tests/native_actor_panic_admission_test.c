#include <unistd.h>
#include <fcntl.h>
#include <stdio.h>
#include "oreslang/runtime/NativeActorScheduler.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <sched.h>
#include <pthread.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"%d %s\n",__LINE__,#x); abort(); } } while (0)

typedef struct {
    OresNativeActorScheduler *s;
    OresNativeActorRef target;
    int tasks, retain;
    OresNativeRetainedDataTicket retained;
    atomic_int cancelled, entered, release, notices, peer, child;
} Fixture;

static void receive(void *ctx, size_t i, uint64_t msg) {
    Fixture *f = ctx;
    if (i == 2) { ++f->peer; return; }
    CHECK(i == 1);
    ++f->child;
    if (msg == 101) {
        /* Even a live callback cannot restore its own health or authorize
         * a restricted send. The scheduler must reject both at the boundary. */
        f->entered = 1;
        while (!f->release) sched_yield();
        CHECK(!ores_native_actor_scheduler_set_data_health(
            f->s, f->target, ORES_NATIVE_HEALTH_HEALTHY));
        uint64_t seq = 99;
        CHECK(ores_native_actor_scheduler_try_send_restricted_receipted(
            f->s, f->target, 7, &seq) == ORES_NATIVE_SEND_INVALID_REF && !seq);
    }
    if (msg == 1) {
        if (f->tasks)
            CHECK(ores_native_actor_scheduler_try_schedule_task(f->s, f->target, 41)
                  == ORES_NATIVE_TASK_ACCEPTED);
        if (f->retain)
            CHECK(ores_native_actor_scheduler_retain_current_data(f->s, &f->retained));
        f->entered = 1;
        while (!f->release) sched_yield();
        if (f->tasks)
            CHECK(ores_native_actor_scheduler_try_schedule_task(f->s, f->target, 42)
                  == ORES_NATIVE_TASK_STOPPED);
    }
}

static void notice(void *ctx, size_t i, OresNativeActorTerminalFailure event) {
    Fixture *f = ctx;
    CHECK(i == 0 && event.child.actor_slot == 1);
    CHECK(ores_native_actor_scheduler_try_send(f->s, event.child, 4)
          == ORES_NATIVE_SEND_UNHEALTHY);
    ++f->notices;
}

static void cancel_task(void *ctx, size_t i, uint64_t task) {
    Fixture *f = ctx;
    CHECK(i == 1 && task == 41);
    ++f->cancelled;
}

static void run(int retired_parent, int tasks) {
    Fixture f = {0};
    f.tasks = tasks;
    OresNativeActorSchedulerOptions opts = {
        .actor_count = 3, .per_actor_capacity = 2, .workers = 3,
        .on_message = receive, .on_control = receive, .on_panic = notice, .ctx = &f,
        .on_task = tasks ? receive : NULL, .on_task_cancel = tasks ? cancel_task : NULL
    };
    f.s = ores_native_actor_scheduler_open_with_options(&opts);
    CHECK(f.s);
    OresNativeActorRef parent = ores_native_actor_scheduler_spawn(f.s, 0);
    OresNativeActorRef child = ores_native_actor_scheduler_spawn(f.s, 1);
    f.target = child;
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
    CHECK(!ores_native_actor_scheduler_set_data_health(
        f.s, child, ORES_NATIVE_HEALTH_HEALTHY));
    uint64_t receipt = 99;
    CHECK(ores_native_actor_scheduler_try_send_restricted_receipted(f.s, child, 3, &receipt)
          == ORES_NATIVE_SEND_UNHEALTHY && !receipt);
    receipt = 99;
    CHECK(ores_native_actor_scheduler_try_send_receipted(f.s, child, 3, &receipt)
          == ORES_NATIVE_SEND_UNHEALTHY && !receipt);
    CHECK(ores_native_actor_scheduler_send(f.s, peer, 5));
    while (!f.peer || (!retired_parent && !f.notices)) sched_yield();
    f.release = 1;
    CHECK(ores_native_actor_scheduler_drain(f.s));
    CHECK(f.notices == !retired_parent && f.child == 1 && f.peer == 1);
    CHECK(!ores_native_actor_scheduler_submit(f.s, 1, 6));
    CHECK(!ores_native_actor_scheduler_send(f.s, child, 6));
    CHECK(ores_native_actor_scheduler_stop(f.s, child));
    CHECK(ores_native_actor_scheduler_wait_done(f.s, child));
    OresNativeActorTerminalState terminal;
    CHECK(ores_native_actor_scheduler_terminal_state(f.s, child, &terminal));
    CHECK(accepted > 1 && terminal.accepted_user_messages == (uint64_t)accepted);
    CHECK(terminal.processed_user_messages == 1);
    CHECK(terminal.abandoned_user_messages == (uint64_t)(accepted - 1));
    CHECK(f.cancelled == tasks);
    if (!retired_parent && !tasks) {
        CHECK(ores_native_actor_scheduler_reclaim_supervised_leaf_v1(f.s, child));
        OresNativeActorRef next = ores_native_actor_scheduler_spawn(f.s, 1);
        CHECK(next.generation != child.generation);
        CHECK(ores_native_actor_scheduler_bind_supervisor(f.s, parent, next));
        CHECK(!ores_native_actor_scheduler_publish_failure(f.s, parent, event));
        CHECK(!ores_native_actor_scheduler_set_data_health(
            f.s, child, ORES_NATIVE_HEALTH_UNHEALTHY));
        CHECK(!ores_native_actor_scheduler_send(f.s, child, 7));
        CHECK(ores_native_actor_scheduler_send(f.s, next, 8));
        CHECK(ores_native_actor_scheduler_drain(f.s));
        CHECK(f.child == 2 && f.notices == 1);
    }
    ores_native_actor_scheduler_retire(f.s);
    CHECK(ores_native_actor_scheduler_try_destroy(f.s));
}

static int commit(void *ctx) {
    ++*(int *)ctx;
    return 1;
}

static void wake(void *ctx, size_t i, OresNativeWakeTicket ticket,
                 OresNativeWakeOutcome outcome) {
    Fixture *f = ctx;
    CHECK(i == 2 && ticket.target.actor_slot == 1);
    CHECK(outcome == ORES_NATIVE_WAKE_CANCELLED);
    ++f->peer;
}

static int cleanup(void *ctx, size_t i, OresNativeRetainedDataTicket ticket) {
    Fixture *f = ctx;
    CHECK(i == 1 && f->release && ticket.execution_id == f->retained.execution_id);
    CHECK(ores_native_actor_scheduler_is_current_retained_data(f->s, ticket));
    ++f->cancelled;
    return 1;
}

static void run_wakes(int retain) {
    Fixture f = {0};
    int pipefd[2], commits = 0;
    CHECK(pipe(pipefd) == 0);
    for (int i = 0; i < 2; ++i) {
        int flags = fcntl(pipefd[i], F_GETFL);
        CHECK(flags >= 0 && fcntl(pipefd[i], F_SETFL, flags | O_NONBLOCK) == 0);
    }
    f.s = ores_native_actor_scheduler_open_with_wakes(3, 2, 3, receive, receive, notice, wake, &f);
    CHECK(f.s);
    f.retain = retain;
    if (retain) CHECK(ores_native_actor_scheduler_configure_retained_cleanup(f.s, cleanup));
    CHECK(ores_native_actor_scheduler_configure_timers(f.s, 4));
    CHECK(ores_native_actor_scheduler_configure_io(f.s, 4));
    OresNativeActorRef parent = ores_native_actor_scheduler_spawn(f.s, 0);
    OresNativeActorRef child = ores_native_actor_scheduler_spawn(f.s, 1);
    OresNativeActorRef peer = ores_native_actor_scheduler_spawn(f.s, 2);
    CHECK(ores_native_actor_scheduler_bind_supervisor(f.s, parent, child));
    CHECK(ores_native_actor_scheduler_send(f.s, child, 1));
    while (!f.entered) sched_yield();
    OresNativeWakeTicket queued, late, io, reserved, remote, denied;
#define RESERVE(a,b,k,t) ores_native_actor_scheduler_reserve_wake(f.s,a,b,k,1,1,1,&t)
    CHECK(RESERVE(child,child,1,queued));
    CHECK(RESERVE(child,peer,2,late));
    CHECK(RESERVE(child,child,3,io));
    CHECK(RESERVE(peer,child,4,reserved));
    CHECK(RESERVE(peer,child,5,remote));
    CHECK(ores_native_actor_scheduler_transfer_wake(f.s, queued));
    CHECK(ores_native_actor_scheduler_transfer_wake(f.s, late));
    CHECK(ores_native_actor_scheduler_transfer_wake(f.s, io));
    CHECK(ores_native_actor_scheduler_transfer_wake(f.s, remote));
    CHECK(ores_native_actor_scheduler_publish_wake(f.s, queued, ORES_NATIVE_WAKE_READY)
          == ORES_NATIVE_WAKE_PUBLISHED);
    CHECK(ores_native_actor_scheduler_arm_wake_io_timeout(f.s, io, pipefd[0],
          ORES_NATIVE_IO_READABLE, UINT64_C(60000000000)));
    CHECK(ores_native_actor_scheduler_pending_io_watches(f.s) == 1);
    CHECK(ores_native_actor_scheduler_pending_timers(f.s) == 1);
    CHECK(ores_native_actor_scheduler_retain_resource(f.s, child));
    OresNativeActorTerminalFailure event = {.child=child, .kind=ORES_NATIVE_CONTROL_PANIC};
    CHECK(ores_native_actor_scheduler_publish_failure(f.s, parent, event));
    CHECK(!ores_native_actor_scheduler_pending_io_watches(f.s));
    CHECK(!ores_native_actor_scheduler_pending_timers(f.s));
    CHECK(!RESERVE(child,peer,6,denied));
    CHECK(!RESERVE(peer,child,7,denied));
#undef RESERVE
    CHECK(!ores_native_actor_scheduler_transfer_wake(f.s, reserved));
    CHECK(ores_native_actor_scheduler_cancel_wake(f.s, reserved));
    CHECK(ores_native_actor_scheduler_publish_wake(f.s, late, ORES_NATIVE_WAKE_READY)
          == ORES_NATIVE_WAKE_PRODUCER_RETIRED);
    CHECK(ores_native_actor_scheduler_publish_wake(f.s, late, ORES_NATIVE_WAKE_READY)
          == ORES_NATIVE_WAKE_INVALID);
    CHECK(ores_native_actor_scheduler_publish_wake(f.s, remote, ORES_NATIVE_WAKE_READY)
          == ORES_NATIVE_WAKE_TARGET_RETIRED);
    CHECK(!ores_native_actor_scheduler_commit_if_both_live_v1(f.s, child, peer, commit, &commits));
    CHECK(!ores_native_actor_scheduler_commit_if_both_live_v1(f.s, peer, child, commit, &commits));
    CHECK(ores_native_actor_scheduler_commit_if_both_live_v1(f.s, peer, parent, commit, &commits));
    CHECK(commits == 1);
    CHECK(!ores_native_actor_scheduler_retain_resource(f.s, child));
    CHECK(ores_native_actor_scheduler_release_resource(f.s, child));
    f.release = 1;
    CHECK(ores_native_actor_scheduler_drain(f.s));
    CHECK(f.peer == 1 && f.notices == 1 && f.cancelled == retain);
    CHECK(!ores_native_actor_scheduler_retained_data_count(f.s, child));
    CHECK(ores_native_actor_scheduler_stop(f.s, child));
    CHECK(ores_native_actor_scheduler_wait_done(f.s, child));
    ores_native_actor_scheduler_retire(f.s);
    CHECK(ores_native_actor_scheduler_try_destroy(f.s));
    close(pipefd[0]);
    close(pipefd[1]);
}

typedef struct {
    OresNativeActorScheduler *scheduler;
    OresNativeActorRef parent, child, peer;
    int reclaimed;
    atomic_int parent_controls;
} NormalStopFixture;

static void unexpected_data(void *ctx, size_t slot, uint64_t payload) {
    (void)ctx; (void)slot; (void)payload;
    CHECK(0);
}

static void unexpected_panic(void *ctx, size_t slot, OresNativeActorTerminalFailure failure) {
    (void)ctx; (void)slot; (void)failure;
    CHECK(0);
}

static void unexpected_wake(void *ctx, size_t slot, OresNativeWakeTicket ticket,
                            OresNativeWakeOutcome outcome) {
    (void)ctx; (void)slot; (void)ticket; (void)outcome;
    CHECK(0);
}

static int unexpected_cleanup(void *ctx, size_t slot, OresNativeRetainedDataTicket ticket) {
    (void)ctx; (void)slot; (void)ticket;
    CHECK(0);
    return 0;
}

static void reclaim_control(void *ctx, size_t slot, uint64_t should_reclaim) {
    NormalStopFixture *f = ctx;
    if (slot == 2) {
        CHECK(!ores_native_actor_scheduler_reclaim_stopped_leaf_v1(f->scheduler, f->parent, f->child));
        CHECK(!ores_native_actor_scheduler_reclaim_stopped_leaf_v1(f->scheduler, f->peer, f->child));
        return;
    }
    CHECK(slot == 0);
    f->reclaimed = ores_native_actor_scheduler_reclaim_stopped_leaf_v1(f->scheduler, f->parent, f->child);
    CHECK(f->reclaimed == (int)should_reclaim);
    ++f->parent_controls;
}

static void run_normal_stop_reclaim(void) {
    NormalStopFixture f = {0};
    f.scheduler = ores_native_actor_scheduler_open_with_wakes(3, 2, 1,
        unexpected_data, reclaim_control, unexpected_panic, unexpected_wake, &f);
    CHECK(f.scheduler);
    CHECK(ores_native_actor_scheduler_configure_retained_cleanup(f.scheduler, unexpected_cleanup));
    f.parent = ores_native_actor_scheduler_spawn(f.scheduler, 0);
    f.child = ores_native_actor_scheduler_spawn(f.scheduler, 1);
    f.peer = ores_native_actor_scheduler_spawn(f.scheduler, 2);
    CHECK(ores_native_actor_scheduler_bind_supervisor(f.scheduler, f.parent, f.child));
    CHECK(!ores_native_actor_scheduler_reclaim_stopped_leaf_v1(f.scheduler, f.parent, f.child));
    CHECK(ores_native_actor_scheduler_publish_control(f.scheduler, f.parent, 0));
    CHECK(ores_native_actor_scheduler_drain(f.scheduler));
    CHECK(ores_native_actor_scheduler_retain_resource(f.scheduler, f.child));
    CHECK(ores_native_actor_scheduler_stop(f.scheduler, f.child));
    CHECK(ores_native_actor_scheduler_publish_control(f.scheduler, f.parent, 0));
    while (f.parent_controls < 2) sched_yield();
    CHECK(ores_native_actor_scheduler_release_resource(f.scheduler, f.child));
    CHECK(ores_native_actor_scheduler_wait_done(f.scheduler, f.child));
    CHECK(!ores_native_actor_scheduler_reclaim_stopped_leaf_v1(f.scheduler, f.parent, f.child));
    CHECK(ores_native_actor_scheduler_publish_control(f.scheduler, f.peer, 0));
    CHECK(ores_native_actor_scheduler_drain(f.scheduler));
    CHECK(ores_native_actor_scheduler_publish_control(f.scheduler, f.parent, 1));
    CHECK(ores_native_actor_scheduler_drain(f.scheduler));
    CHECK(f.reclaimed);
    OresNativeActorRef next = ores_native_actor_scheduler_spawn(f.scheduler, 1);
    CHECK(next.scheduler_domain && next.generation != f.child.generation);
    CHECK(!ores_native_actor_scheduler_send(f.scheduler, f.child, 7));
    CHECK(ores_native_actor_scheduler_publish_control(f.scheduler, f.parent, 0));
    CHECK(ores_native_actor_scheduler_drain(f.scheduler));
    ores_native_actor_scheduler_retire(f.scheduler);
    CHECK(ores_native_actor_scheduler_try_destroy(f.scheduler));
}

/* A host that keeps its own record of ended actors gets their slots back from
 * any other turn or thread, but only once nothing of the actor is left. */
typedef struct {
    OresNativeActorScheduler *scheduler;
    OresNativeActorRef child;
    atomic_int hold, ended;
} EndedFixture;

static void ended_data(void *ctx, size_t slot, uint64_t payload) {
    EndedFixture *f = ctx;
    CHECK(slot == 1 && payload == 1);
    CHECK(ores_native_actor_scheduler_stop_sealed(f->scheduler, f->child));
    CHECK(!ores_native_actor_scheduler_reclaim_ended_leaf_v1(f->scheduler, f->child));
    atomic_store(&f->ended, 1);
    while (atomic_load(&f->hold)) sched_yield();
}

static void run_ended_reclaim(int with_tasks) {
    EndedFixture f = {0};
    atomic_store(&f.hold, 1);
    OresNativeActorSchedulerOptions options = {
        .actor_count = 2, .per_actor_capacity = 2, .workers = 1,
        .on_message = ended_data, .on_panic = unexpected_panic, .on_wake = unexpected_wake, .ctx = &f
    };
    if (with_tasks) options.on_task = options.on_task_cancel = unexpected_data;
    f.scheduler = ores_native_actor_scheduler_open_with_options(&options);
    CHECK(f.scheduler);
    CHECK(ores_native_actor_scheduler_configure_retained_cleanup(f.scheduler, unexpected_cleanup));
    const OresNativeActorRef root = ores_native_actor_scheduler_spawn(f.scheduler, 0);
    f.child = ores_native_actor_scheduler_spawn(f.scheduler, 1);
    CHECK(ores_native_actor_scheduler_bind_supervisor(f.scheduler, root, f.child));
    /* Living, then ended with its last turn still running, then over. */
    CHECK(!ores_native_actor_scheduler_reclaim_ended_leaf_v1(f.scheduler, f.child));
    CHECK(ores_native_actor_scheduler_send(f.scheduler, f.child, 1));
    while (!atomic_load(&f.ended)) sched_yield();
    CHECK(ores_native_actor_scheduler_reclaim_ended_leaf_v1(f.scheduler, f.child) == (with_tasks ? -1 : 0));
    atomic_store(&f.hold, 0);
    CHECK(ores_native_actor_scheduler_drain(f.scheduler));
    CHECK(ores_native_actor_scheduler_reclaim_ended_leaf_v1(f.scheduler, f.child) == with_tasks);
    if (with_tasks) {
        CHECK(!ores_native_actor_scheduler_reclaim_ended_leaf_v1(f.scheduler, f.child));
        const OresNativeActorRef next = ores_native_actor_scheduler_spawn(f.scheduler, 1);
        CHECK(next.scheduler_domain && next.generation != f.child.generation);
        CHECK(!ores_native_actor_scheduler_send(f.scheduler, f.child, 1));
        CHECK(!ores_native_actor_scheduler_reclaim_ended_leaf_v1(f.scheduler, next));
    }
    ores_native_actor_scheduler_retire(f.scheduler);
    CHECK(ores_native_actor_scheduler_try_destroy(f.scheduler));
}

static void run_health(void) {
    Fixture f = {0};
    f.s = ores_native_actor_scheduler_open(3, 2, 3, receive, &f);
    CHECK(f.s);
    OresNativeActorRef actor = ores_native_actor_scheduler_spawn(f.s, 1);
    OresNativeActorRef peer = ores_native_actor_scheduler_spawn(f.s, 2);
    f.target = actor;
    CHECK(actor.generation && peer.generation);
    uint64_t seq = 9;
    CHECK(ores_native_actor_scheduler_try_send_receipted(f.s, actor, 101, &seq)
          == ORES_NATIVE_SEND_ACCEPTED && seq == 1);
    while (!f.entered) sched_yield();
    CHECK(ores_native_actor_scheduler_set_data_health(f.s, actor, ORES_NATIVE_HEALTH_UNKNOWN));
    CHECK(!ores_native_actor_scheduler_set_data_health(f.s, actor, (OresNativeActorHealth)91));
    CHECK(!ores_native_actor_scheduler_send(f.s, actor, 2));
    CHECK(!ores_native_actor_scheduler_submit(f.s, 1, 2));
    CHECK(ores_native_actor_scheduler_try_send_restricted_receipted(f.s, actor, 2, &seq)
          == ORES_NATIVE_SEND_UNHEALTHY && !seq);
    CHECK(ores_native_actor_scheduler_set_data_health(f.s, actor, ORES_NATIVE_HEALTH_DEGRADED));
    CHECK(ores_native_actor_scheduler_try_send(f.s, actor, 3) == ORES_NATIVE_SEND_UNHEALTHY);
    CHECK(!ores_native_actor_scheduler_submit(f.s, 1, 3));
    CHECK(ores_native_actor_scheduler_try_send_restricted_receipted(f.s, actor, 4, NULL)
          == ORES_NATIVE_SEND_INVALID_REF);
    uint64_t count = 1;
    while (ores_native_actor_scheduler_try_send_restricted_receipted(f.s, actor, 4, &seq)
           == ORES_NATIVE_SEND_ACCEPTED) {
        ++count;
        CHECK(seq == count && count <= 3);
    }
    CHECK(count > 1 && !seq);
    CHECK(ores_native_actor_scheduler_try_send_restricted_receipted(f.s, actor, 4, &seq)
          == ORES_NATIVE_SEND_MAILBOX_FULL && !seq);
    CHECK(ores_native_actor_scheduler_set_data_health(f.s, actor, ORES_NATIVE_HEALTH_UNHEALTHY));
    seq = 100;
    CHECK(ores_native_actor_scheduler_try_send_receipted(f.s, actor, 5, &seq)
          == ORES_NATIVE_SEND_UNHEALTHY && !seq);
    CHECK(ores_native_actor_scheduler_try_send_restricted_receipted(f.s, actor, 5, &seq)
          == ORES_NATIVE_SEND_UNHEALTHY && !seq);
    CHECK(!ores_native_actor_scheduler_submit(f.s, 1, 5));
    CHECK(ores_native_actor_scheduler_send(f.s, peer, 6));
    while (!f.peer) sched_yield();
    f.release = 1;
    CHECK(ores_native_actor_scheduler_drain(f.s));
    CHECK((uint64_t)f.child == count && f.peer == 1);
    CHECK(ores_native_actor_scheduler_try_send(f.s, actor, 7) == ORES_NATIVE_SEND_UNHEALTHY);
    CHECK(ores_native_actor_scheduler_set_data_health(f.s, actor, ORES_NATIVE_HEALTH_HEALTHY));
    CHECK(ores_native_actor_scheduler_try_send_receipted(f.s, actor, 8, &seq)
          == ORES_NATIVE_SEND_ACCEPTED && seq == count + 1);
    CHECK(ores_native_actor_scheduler_drain(f.s));
    CHECK(ores_native_actor_scheduler_stop(f.s, actor));
    CHECK(!ores_native_actor_scheduler_set_data_health(f.s, actor, ORES_NATIVE_HEALTH_HEALTHY));
    CHECK(ores_native_actor_scheduler_try_send_restricted_receipted(f.s, actor, 9, &seq)
          == ORES_NATIVE_SEND_TERMINATED && !seq);
    CHECK(ores_native_actor_scheduler_wait_done(f.s, actor));
    OresNativeActorTerminalState state;
    CHECK(ores_native_actor_scheduler_terminal_state(f.s, actor, &state));
    CHECK(state.accepted_user_messages == count + 1 && !state.abandoned_user_messages);
    CHECK(state.processed_user_messages == state.accepted_user_messages);
    ores_native_actor_scheduler_retire(f.s);
    CHECK(ores_native_actor_scheduler_try_destroy(f.s));
}

enum { ROUNDS = 256 };
typedef struct {
    Fixture *fixture;
    atomic_int start, closed;
} Race;

static void *close_gate(void *ctx) {
    Race *race = ctx;
    Fixture *f = race->fixture;
    for (int i = 1; i <= ROUNDS; ++i) {
        while (race->start < i) sched_yield();
        CHECK(ores_native_actor_scheduler_set_data_health(
            f->s, f->target, ORES_NATIVE_HEALTH_UNHEALTHY));
        race->closed = i;
    }
    return NULL;
}

static void race_send_and_closure(void) {
    Fixture f = {0};
    f.s = ores_native_actor_scheduler_open(2, 2, 2, receive, &f);
    CHECK(f.s);
    f.target = ores_native_actor_scheduler_spawn(f.s, 1);
    Race race = {.fixture = &f};
    pthread_t closer;
    CHECK(!pthread_create(&closer, NULL, close_gate, &race));
    uint64_t count = 0;
    for (int i = 1; i <= ROUNDS; ++i) {
        CHECK(ores_native_actor_scheduler_set_data_health(
            f.s, f.target, ORES_NATIVE_HEALTH_HEALTHY));
        race.start = i;
        if (i % 2) sched_yield();
        uint64_t seq = 99;
        OresNativeSendStatus result = ores_native_actor_scheduler_try_send_receipted(
            f.s, f.target, 42, &seq);
        if (result == ORES_NATIVE_SEND_ACCEPTED) {
            ++count;
            CHECK(seq == count);
        } else {
            CHECK(result == ORES_NATIVE_SEND_UNHEALTHY && !seq);
        }
        while (race.closed < i) sched_yield();
        CHECK(ores_native_actor_scheduler_try_send_receipted(f.s, f.target, 42, &seq)
              == ORES_NATIVE_SEND_UNHEALTHY && !seq);
        CHECK(ores_native_actor_scheduler_drain(f.s));
        CHECK((uint64_t)f.child == count);
    }
    CHECK(!pthread_join(closer, NULL));
    ores_native_actor_scheduler_retire(f.s);
    CHECK(ores_native_actor_scheduler_try_destroy(f.s));
}

int main(void) {
    race_send_and_closure();
    run_health();
    run(0, 0); run(1, 0); run(0, 1); run(1, 1); run_wakes(0); run_wakes(1);
    run_normal_stop_reclaim();
    run_ended_reclaim(0); run_ended_reclaim(1);
}
