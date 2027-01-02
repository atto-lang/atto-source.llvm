/* I/O PARK of the native actor scheduler (contracts/v1/CONTROL_LOOP_V1.md):
 * readiness watches bound to wake tickets are delivered by the scheduler's
 * own carriers (keeper blocked in epoll/kqueue with the next timer deadline
 * as timeout; bounded-rate nonblocking polls while busy). Native host test. */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#else
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#endif
#include "oreslang/runtime/NativeActorScheduler.h"
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, \
    "SCHEDULER_IO_FAIL %s:%d %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)
#define MS UINT64_C(1000000)
#define ACTORS 64
#define IDS 1024

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static void sleep_ms(long ms) {
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}
static void pair(int sv[2]) {
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    for (int k = 0; k < 2; ++k) CHECK(fcntl(sv[k], F_SETFL, fcntl(sv[k], F_GETFL) | O_NONBLOCK) == 0);
}

typedef struct {
    OresNativeActorScheduler* s;
    OresNativeActorRef actors[ACTORS];
    _Atomic int wakes[IDS];
    _Atomic int outcome[IDS];
    _Atomic uint32_t io_events[IDS];
    _Atomic int reason[IDS];
    _Atomic uint64_t fired_at[IDS];
    _Atomic int busy_turns;
    _Atomic int gated_turn_entered;
    _Atomic int gated_turn_release;
    _Atomic uint64_t expected_dispatch[2];
    /* Accessed only by serialized DATA callbacks on the same lane. */
    OresNativeWakeTicket deferred_ticket;
} Fixture;

static void nominate_continuation(Fixture* f, size_t actor, uint64_t id) {
    OresNativeWakeTicket t;
    OresNativeExecutionContext context;
    CHECK(ores_native_actor_scheduler_current_execution_context(f->s, &context));
    CHECK(ores_native_actor_scheduler_reserve_wake(f->s, f->actors[actor], f->actors[actor], id + 1, 1, 1, 1, &t));
    CHECK(ores_native_actor_scheduler_transfer_wake(f->s, t));
    CHECK(!ores_native_actor_scheduler_observe_data_suspend(f->s, t));
    CHECK(ores_native_actor_scheduler_observe_turn_suspend(f->s, t));
    CHECK(!ores_native_actor_scheduler_observe_turn_suspend(f->s, t));
    atomic_store(&f->expected_dispatch[id - 53], context.id.execution);
    CHECK(ores_native_actor_scheduler_publish_wake(f->s, t, ORES_NATIVE_WAKE_READY) == ORES_NATIVE_WAKE_PUBLISHED);
}

static void on_task(void* raw, size_t actor, uint64_t payload) {
    CHECK(payload == 123);
    nominate_continuation(raw, actor, 53);
}

static void on_task_cancel(void* raw, size_t actor, uint64_t payload) {
    (void)raw; (void)actor; (void)payload;
    CHECK(0);
}

static void on_data(void* raw, size_t actor, uint64_t payload) {
    Fixture* f = raw;
    (void)actor;
    if (payload == 2) {
        const uint64_t until = now_ns() + 3 * MS;
        while (now_ns() < until) { }
        atomic_fetch_add(&f->busy_turns, 1);
    } else if (payload == 7) {
        atomic_store(&f->gated_turn_entered, 1);
        for (long i = 0; i < 2000 && !atomic_load(&f->gated_turn_release); ++i) sleep_ms(1);
        CHECK(atomic_load(&f->gated_turn_release));
    } else if (payload == 3 || payload == 4) {
        OresNativeWakeTicket t;
        uint64_t id = payload == 3 ? 50 : 51;
        CHECK(ores_native_actor_scheduler_reserve_wake(f->s, f->actors[actor], f->actors[actor], id + 1, 1, 1, 1, &t));
        CHECK(!ores_native_actor_scheduler_observe_data_suspend(f->s, t));
        CHECK(ores_native_actor_scheduler_transfer_wake(f->s, t));
        OresNativeWakeTicket stale = t;
        stale.slot_generation ^= UINT64_C(1);
        CHECK(!ores_native_actor_scheduler_observe_data_suspend(f->s, stale));
        CHECK(ores_native_actor_scheduler_observe_data_suspend(f->s, t));
        CHECK(!ores_native_actor_scheduler_observe_data_suspend(f->s, t));
        if (payload == 3) {
            CHECK(ores_native_actor_scheduler_publish_wake(f->s, t, ORES_NATIVE_WAKE_READY) == ORES_NATIVE_WAKE_PUBLISHED);
        } else {
            f->deferred_ticket = t;
        }
    } else if (payload == 6) {
        CHECK(ores_native_actor_scheduler_try_schedule_task(f->s, f->actors[actor], 123) == ORES_NATIVE_TASK_ACCEPTED);
    } else if (payload == 5) {
        CHECK(!ores_native_actor_scheduler_observe_data_suspend(f->s, f->deferred_ticket));
        CHECK(ores_native_actor_scheduler_publish_wake(f->s, f->deferred_ticket, ORES_NATIVE_WAKE_READY) == ORES_NATIVE_WAKE_PUBLISHED);
    }
}

static void on_wake(void* raw, size_t actor, OresNativeWakeTicket t, OresNativeWakeOutcome outcome) {
    Fixture* f = raw;
    const uint64_t id = t.continuation_slot - 1;
    CHECK(actor < ACTORS && id < IDS);
    CHECK(ores_native_actor_scheduler_is_current_wake(f->s, t));
    atomic_store(&f->io_events[id], ores_native_actor_scheduler_current_wake_io_events(f->s, t));
    atomic_store(&f->reason[id], ores_native_actor_scheduler_current_wake_reason(f->s, t));
    OresNativeWakeTiming timing = {0};
    CHECK(ores_native_actor_scheduler_current_wake_timing(f->s, t, &timing));
    CHECK(timing.claimed_ns >= timing.published_ns);
    OresNativeDataReleaseObservation release = {123, ORES_NATIVE_DATA_RELEASE_PENDING};
    if (id == 50 || id == 51) {
        CHECK(ores_native_actor_scheduler_current_wake_data_release(f->s, t, &release));
        CHECK(release.kind == (id == 50 ? ORES_NATIVE_DATA_RELEASE_ALREADY_PUBLISHED : ORES_NATIVE_DATA_RELEASE_PENDING));
        CHECK(release.released_ns <= timing.claimed_ns);
        if (id == 50) CHECK(timing.published_ns <= release.released_ns);
        else CHECK(release.released_ns <= timing.published_ns);
    } else {
        CHECK(!ores_native_actor_scheduler_current_wake_data_release(f->s, t, &release));
        CHECK(release.released_ns == 123 && release.kind == ORES_NATIVE_DATA_RELEASE_PENDING);
    }
    CHECK(!ores_native_actor_scheduler_current_wake_data_release(f->s, t, NULL));
    OresNativeTurnReleaseObservation turn = {{123, ORES_NATIVE_DATA_RELEASE_PENDING}, 456, ORES_NATIVE_RELEASE_SOURCE_DATA};
    if (id == 50 || id == 51 || id == 53 || id == 54) {
        CHECK(ores_native_actor_scheduler_current_wake_turn_release(f->s, t, &turn));
        CHECK(turn.originating_dispatch != 0);
        if (id == 53 || id == 54) {
            CHECK(turn.originating_dispatch == atomic_load(&f->expected_dispatch[id - 53]));
            CHECK(turn.source == (id == 53 ? ORES_NATIVE_RELEASE_SOURCE_TASK : ORES_NATIVE_RELEASE_SOURCE_WAKE));
            CHECK(turn.timing.kind == ORES_NATIVE_DATA_RELEASE_ALREADY_PUBLISHED);
        } else CHECK(turn.source == ORES_NATIVE_RELEASE_SOURCE_DATA);
    } else {
        CHECK(!ores_native_actor_scheduler_current_wake_turn_release(f->s, t, &turn));
        CHECK(turn.timing.released_ns == 123 && turn.originating_dispatch == 456);
    }
    if (id == 53) {
        CHECK(outcome == ORES_NATIVE_WAKE_READY);
        nominate_continuation(f, actor, 54);
    }
    if (id == 55) {
        CHECK(outcome == ORES_NATIVE_WAKE_CANCELLED);
        OresNativeWakeTicket denied;
        CHECK(ores_native_actor_scheduler_reserve_wake(f->s, f->actors[actor], f->actors[actor], 57, 1, 1, 1, &denied));
        CHECK(ores_native_actor_scheduler_transfer_wake(f->s, denied));
        CHECK(!ores_native_actor_scheduler_observe_turn_suspend(f->s, denied));
        CHECK(ores_native_actor_scheduler_abort_transferred_wake(f->s, denied));
    }
    CHECK(now_ns() >= timing.claimed_ns);
    CHECK(!ores_native_actor_scheduler_current_wake_timing(f->s, t, NULL));
    OresNativeWakeTicket stale = t;
    stale.slot_generation ^= UINT64_C(1);
    OresNativeWakeTiming sentinel = {123, 456};
    CHECK(!ores_native_actor_scheduler_current_wake_timing(f->s, stale, &sentinel));
    CHECK(sentinel.published_ns == 123 && sentinel.claimed_ns == 456);
    atomic_store(&f->outcome[id], (int)outcome);
    atomic_store(&f->fired_at[id], now_ns());
    CHECK(atomic_fetch_add(&f->wakes[id], 1) == 0); /* exactly once */
}

static OresNativeWakeTicket ticket(Fixture* f, size_t a, uint64_t id) {
    OresNativeWakeTicket t;
    CHECK(ores_native_actor_scheduler_reserve_wake(f->s, f->actors[a], f->actors[a], id + 1, 1, 1, 1, &t));
    CHECK(ores_native_actor_scheduler_transfer_wake(f->s, t));
    return t;
}
static void await_wake(Fixture* f, uint64_t id, long limit_ms) {
    for (long i = 0; i < limit_ms && !atomic_load(&f->wakes[id]); ++i) sleep_ms(1);
    CHECK(atomic_load(&f->wakes[id]) == 1);
}

static Fixture* open_fixture_with_modes(size_t workers, uint32_t timers, int io_enabled) {
    Fixture* f = calloc(1, sizeof(*f));
    CHECK(f);
    OresNativeActorSchedulerOptions options = {
        .actor_count = ACTORS, .per_actor_capacity = 16, .workers = workers,
        .on_message = on_data, .on_wake = on_wake, .ctx = f,
        .lock_protocol = ORES_NATIVE_SCHEDULER_LOCK_PRIORITY_INHERIT,
        .on_task = on_task, .on_task_cancel = on_task_cancel
    };
    f->s = ores_native_actor_scheduler_open_with_options(&options);
    CHECK(f->s);
    CHECK(!ores_native_actor_scheduler_arm_wake_io(f->s, (OresNativeWakeTicket){0}, 0, ORES_NATIVE_IO_READABLE));
    if (io_enabled) {
        CHECK(ores_native_actor_scheduler_configure_io(f->s, 1024));
        CHECK(!ores_native_actor_scheduler_configure_io(f->s, 1024)); /* once */
    }
    if (timers) CHECK(ores_native_actor_scheduler_configure_timers(f->s, timers));
    for (size_t a = 0; a < ACTORS; ++a) {
        f->actors[a] = ores_native_actor_scheduler_spawn(f->s, a);
        CHECK(f->actors[a].scheduler_domain);
    }
    return f;
}
static Fixture* open_fixture_with_capacity(size_t workers, uint32_t timers) {
    return open_fixture_with_modes(workers, timers, 1);
}
static Fixture* open_fixture(size_t workers, int timers) {
    return open_fixture_with_capacity(workers, timers ? 1024 : 0);
}
static void close_fixture(Fixture* f) {
    ores_native_actor_scheduler_retire(f->s);
    CHECK(ores_native_actor_scheduler_drain(f->s));
    CHECK(ores_native_actor_scheduler_try_destroy(f->s));
    free(f);
}

static void test_blocking_fd_does_not_consume_wake(void) {
    Fixture* f = open_fixture(1, 1);
    int sv[2]; pair(sv);
    const int flags = fcntl(sv[0], F_GETFL);
    CHECK(flags >= 0 && (flags & O_NONBLOCK));
    CHECK(fcntl(sv[0], F_SETFL, flags & ~O_NONBLOCK) == 0);
    OresNativeWakeTicket t = ticket(f, 0, 0);
    CHECK(!ores_native_actor_scheduler_arm_wake_io(f->s, t, sv[0], ORES_NATIVE_IO_READABLE));
    CHECK(!ores_native_actor_scheduler_arm_wake_io_timeout(
        f->s, t, sv[0], ORES_NATIVE_IO_READABLE, 2000 * MS));
    CHECK(!ores_native_actor_scheduler_pending_io_watches(f->s));
    CHECK(!ores_native_actor_scheduler_pending_timers(f->s));
    CHECK(fcntl(sv[0], F_GETFL) == (flags & ~O_NONBLOCK));
    CHECK(fcntl(sv[0], F_SETFL, flags) == 0);
    CHECK(ores_native_actor_scheduler_arm_wake_io_timeout(
        f->s, t, sv[0], ORES_NATIVE_IO_READABLE, 2000 * MS));
    CHECK(write(sv[1], "x", 1) == 1);
    await_wake(f, 0, 2000);
    CHECK(atomic_load(&f->outcome[0]) == ORES_NATIVE_WAKE_READY);
    CHECK(atomic_load(&f->io_events[0]) & ORES_NATIVE_IO_READABLE);
    CHECK(!ores_native_actor_scheduler_pending_io_watches(f->s));
    CHECK(!ores_native_actor_scheduler_pending_timers(f->s));
    close_fixture(f);
    close(sv[0]); close(sv[1]);
}

/* A pure observer takes ordinary blocking input and leaves its flags alone. */
static void test_observer_accepts_blocking_fd(void) {
    Fixture* f = open_fixture(1, 1);
    int sv[2]; pair(sv);
    const int flags = fcntl(sv[0], F_GETFL);
    CHECK(flags >= 0 && fcntl(sv[0], F_SETFL, flags & ~O_NONBLOCK) == 0);
    OresNativeWakeTicket t = ticket(f, 0, 0);
    CHECK(!ores_native_actor_scheduler_arm_wake_io(f->s, t, sv[0], ORES_NATIVE_IO_READABLE));
    CHECK(ores_native_actor_scheduler_arm_wake_io_observe(f->s, t, sv[0], ORES_NATIVE_IO_READABLE));
    CHECK(ores_native_actor_scheduler_pending_io_watches(f->s) == 1);
    CHECK(write(sv[1], "x", 1) == 1);
    await_wake(f, 0, 2000);
    CHECK(atomic_load(&f->outcome[0]) == ORES_NATIVE_WAKE_READY);
    CHECK(atomic_load(&f->io_events[0]) & ORES_NATIVE_IO_READABLE);
    CHECK(fcntl(sv[0], F_GETFL) == (flags & ~O_NONBLOCK));
    CHECK(!ores_native_actor_scheduler_pending_io_watches(f->s));
    close_fixture(f);
    close(sv[0]); close(sv[1]);
}

static void test_readiness_wakes_parked_keeper(void) {
    Fixture* f = open_fixture(2, 0);
    int sv[2]; pair(sv);
    OresNativeWakeTicket t = ticket(f, 0, 0);
    CHECK(ores_native_actor_scheduler_arm_wake_io(f->s, t, sv[0], ORES_NATIVE_IO_READABLE));
    CHECK(ores_native_actor_scheduler_pending_io_watches(f->s) == 1);
    sleep_ms(30); /* a carrier is now parked in the poller with no timeout */
    CHECK(atomic_load(&f->wakes[0]) == 0);
    const uint64_t wrote = now_ns();
    CHECK(write(sv[1], "x", 1) == 1);
    await_wake(f, 0, 2000);
    CHECK(atomic_load(&f->outcome[0]) == ORES_NATIVE_WAKE_READY);
    CHECK(atomic_load(&f->io_events[0]) & ORES_NATIVE_IO_READABLE);
    CHECK(atomic_load(&f->reason[0]) == ORES_NATIVE_REASON_IO_WAIT);
    CHECK(ores_native_actor_scheduler_current_wake_reason(f->s, t) == ORES_NATIVE_REASON_NONE);
    OresNativeWakeTiming outside = {123, 456};
    CHECK(!ores_native_actor_scheduler_current_wake_timing(f->s, t, &outside));
    CHECK(outside.published_ns == 123 && outside.claimed_ns == 456);
    CHECK(atomic_load(&f->fired_at[0]) - wrote < 200 * MS);
    CHECK(ores_native_actor_scheduler_pending_io_watches(f->s) == 0);
    char c; CHECK(read(sv[0], &c, 1) == 1 && c == 'x');
    /* Keep the first watch pending until the duplicate admission check.
     * A writable socket can fire before the second arm on another carrier. */
    OresNativeWakeTicket a = ticket(f, 1, 1), b = ticket(f, 2, 2);
    CHECK(ores_native_actor_scheduler_arm_wake_io(f->s, a, sv[1], ORES_NATIVE_IO_READABLE));
    CHECK(ores_native_actor_scheduler_pending_io_watches(f->s) == 1);
    CHECK(!ores_native_actor_scheduler_arm_wake_io(f->s, b, sv[1], ORES_NATIVE_IO_READABLE));
    CHECK(ores_native_actor_scheduler_cancel_wake(f->s, b) == 0); /* transferred, not reserved */
    CHECK(ores_native_actor_scheduler_abort_transferred_wake(f->s, b));
    CHECK(atomic_load(&f->wakes[1]) == 0 && atomic_load(&f->wakes[2]) == 0);
    CHECK(write(sv[0], "d", 1) == 1);
    await_wake(f, 1, 2000);
    CHECK(atomic_load(&f->io_events[1]) & ORES_NATIVE_IO_READABLE);
    CHECK(read(sv[1], &c, 1) == 1 && c == 'd');
    /* Independently test immediate writable readiness after deregistration. */
    OresNativeWakeTicket writable = ticket(f, 1, 21);
    CHECK(ores_native_actor_scheduler_arm_wake_io(f->s, writable, sv[1], ORES_NATIVE_IO_WRITABLE));
    await_wake(f, 21, 2000);
    CHECK(atomic_load(&f->io_events[21]) & ORES_NATIVE_IO_WRITABLE);
    CHECK(ores_native_actor_scheduler_drain(f->s));
    CHECK(ores_native_actor_scheduler_pending_io_watches(f->s) == 0);
    CHECK(ores_native_actor_scheduler_outstanding_wake_loans(f->s, f->actors[1]) == 0);
    CHECK(ores_native_actor_scheduler_outstanding_wake_loans(f->s, f->actors[2]) == 0);
    CHECK(atomic_load(&f->wakes[2]) == 0);
    close(sv[0]); close(sv[1]);
    close_fixture(f);
}

static void test_read_with_deadline(void) {
    Fixture* f = open_fixture_with_capacity(2, 1);
    int sv[2]; pair(sv);
    /* Data wins: the deadline is disarmed. */
    OresNativeWakeTicket t = ticket(f, 3, 3);
    CHECK(!ores_native_actor_scheduler_arm_wake_io_timeout(
        f->s, t, sv[0], ORES_NATIVE_IO_READABLE, UINT64_MAX));
    CHECK(ores_native_actor_scheduler_pending_timers(f->s) == 0);
    CHECK(ores_native_actor_scheduler_pending_io_watches(f->s) == 0);
    /* Already-readable descriptors can publish as soon as admission unlocks. */
    CHECK(write(sv[1], "y", 1) == 1);
    OresNativeWakeTicket holder = ticket(f, 2, 2);
    CHECK(ores_native_actor_scheduler_arm_wake_timer(f->s, holder, 3600ull * 1000 * MS));
    CHECK(!ores_native_actor_scheduler_arm_wake_io_timeout(
        f->s, t, sv[0], ORES_NATIVE_IO_READABLE, 3600ull * 1000 * MS));
    CHECK(ores_native_actor_scheduler_pending_io_watches(f->s) == 0);
    CHECK(ores_native_actor_scheduler_pending_timers(f->s) == 1);
    CHECK(ores_native_actor_scheduler_abort_transferred_wake(f->s, holder));
    CHECK(ores_native_actor_scheduler_arm_wake_io_timeout(
        f->s, t, sv[0], ORES_NATIVE_IO_READABLE, 3600ull * 1000 * MS));
    await_wake(f, 3, 2000);
    CHECK(atomic_load(&f->io_events[3]) & ORES_NATIVE_IO_READABLE);
    CHECK(atomic_load(&f->reason[3]) == ORES_NATIVE_REASON_IO_WAIT);
    CHECK(ores_native_actor_scheduler_pending_timers(f->s) == 0);
    char c; CHECK(read(sv[0], &c, 1) == 1);
    /* Deadline wins: the watch is deregistered, I/O mask is 0. */
    OresNativeWakeTicket d = ticket(f, 4, 4);
    const uint64_t armed = now_ns();
    CHECK(ores_native_actor_scheduler_arm_wake_io_timeout(
        f->s, d, sv[0], ORES_NATIVE_IO_READABLE, 30 * MS));
    await_wake(f, 4, 2000);
    CHECK(atomic_load(&f->io_events[4]) == 0);
    CHECK(atomic_load(&f->reason[4]) == ORES_NATIVE_REASON_IO_WAIT);
    CHECK(atomic_load(&f->fired_at[4]) - armed >= 30 * MS);
    CHECK(ores_native_actor_scheduler_pending_io_watches(f->s) == 0);
    /* The descriptor is really deregistered: it can be armed again. */
    OresNativeWakeTicket again = ticket(f, 5, 5);
    CHECK(ores_native_actor_scheduler_arm_wake_io(f->s, again, sv[0], ORES_NATIVE_IO_READABLE));
    CHECK(write(sv[1], "z", 1) == 1);
    await_wake(f, 5, 2000);
    OresNativeWakeTicket timer = ticket(f, 5, 40);
    CHECK(ores_native_actor_scheduler_arm_wake_timer(f->s, timer, 5 * MS));
    await_wake(f, 40, 2000);
    CHECK(atomic_load(&f->reason[40]) == ORES_NATIVE_REASON_TIMER_WAIT);
    OresNativeWakeTicket unknown = ticket(f, 5, 41);
    CHECK(ores_native_actor_scheduler_publish_wake(f->s, unknown, ORES_NATIVE_WAKE_READY) == ORES_NATIVE_WAKE_PUBLISHED);
    await_wake(f, 41, 2000);
    CHECK(atomic_load(&f->reason[41]) == ORES_NATIVE_REASON_UNKNOWN_WAIT);
    close(sv[0]); close(sv[1]);
    close_fixture(f);
}

static void test_cancel_arbitration(void) {
    Fixture* f = open_fixture(2, 0);
    int sv[2]; pair(sv);
    OresNativeWakeTicket t = ticket(f, 6, 6);
    CHECK(ores_native_actor_scheduler_arm_wake_io(f->s, t, sv[0], ORES_NATIVE_IO_READABLE));
    CHECK(ores_native_actor_scheduler_cancel_wake_io(f->s, t));
    CHECK(!ores_native_actor_scheduler_cancel_wake_io(f->s, t));
    await_wake(f, 6, 2000);
    CHECK(atomic_load(&f->outcome[6]) == ORES_NATIVE_WAKE_CANCELLED);
    CHECK(atomic_load(&f->reason[6]) == ORES_NATIVE_REASON_IO_WAIT);
    CHECK(write(sv[1], "q", 1) == 1); /* late readiness after cancel: no 2nd wake */
    sleep_ms(30);
    CHECK(atomic_load(&f->wakes[6]) == 1);
    OresNativeWakeTicket r = ticket(f, 7, 7);
    CHECK(ores_native_actor_scheduler_arm_wake_io(f->s, r, sv[0], ORES_NATIVE_IO_READABLE));
    await_wake(f, 7, 2000); /* already readable */
    CHECK(!ores_native_actor_scheduler_cancel_wake_io(f->s, r));
    CHECK(atomic_load(&f->outcome[7]) == ORES_NATIVE_WAKE_READY);
    close(sv[0]); close(sv[1]);
    close_fixture(f);
}

/* Two external publishers contend for the same transferred wake credit.
 * No fd becomes readable: only explicit publication or cancellation wins.
 * The scheduler lock is the linearization authority, not thread timing. */
typedef struct {
    Fixture* f;
    OresNativeWakeTicket t;
    _Atomic int start;
    int cancelled;
    OresNativeWakePublishStatus published;
} PublishRace;
static void* race_publish(void* raw) {
    PublishRace* r = raw;
    while (!atomic_load(&r->start)) sleep_ms(1);
    r->published = ores_native_actor_scheduler_publish_wake(r->f->s, r->t, ORES_NATIVE_WAKE_READY);
    return NULL;
}
static void* race_cancel(void* raw) {
    PublishRace* r = raw;
    while (!atomic_load(&r->start)) sleep_ms(1);
    r->cancelled = ores_native_actor_scheduler_cancel_wake_io(r->f->s, r->t);
    return NULL;
}
static void test_publish_cancel_race(void) {
    Fixture* f = open_fixture(2, 0);
    int sv[2]; pair(sv);
    for (uint64_t id = 30; id < 38; ++id) {
        PublishRace r = { .f = f, .t = ticket(f, 0, id) };
        atomic_init(&r.start, 0);
        CHECK(ores_native_actor_scheduler_arm_wake_io(f->s, r.t, sv[0], ORES_NATIVE_IO_READABLE));
        pthread_t publisher, canceller;
        CHECK(pthread_create(&publisher, NULL, race_publish, &r) == 0);
        CHECK(pthread_create(&canceller, NULL, race_cancel, &r) == 0);
        atomic_store(&r.start, 1);
        CHECK(pthread_join(publisher, NULL) == 0);
        CHECK(pthread_join(canceller, NULL) == 0);
        if (r.cancelled) {
            CHECK(r.published == ORES_NATIVE_WAKE_INVALID);
        } else {
            CHECK(r.published == ORES_NATIVE_WAKE_PUBLISHED);
        }
        await_wake(f, id, 2000);
        CHECK(atomic_load(&f->outcome[id]) == (r.cancelled ?
            ORES_NATIVE_WAKE_CANCELLED : ORES_NATIVE_WAKE_READY));
        CHECK(ores_native_actor_scheduler_drain(f->s));
        CHECK(atomic_load(&f->wakes[id]) == 1);
        CHECK(ores_native_actor_scheduler_pending_io_watches(f->s) == 0);
        CHECK(ores_native_actor_scheduler_outstanding_wake_loans(f->s, f->actors[0]) == 0);
    }
    close(sv[0]); close(sv[1]);
    close_fixture(f);
}

static void test_stop_releases_watch(void) {
    Fixture* f = open_fixture(1, 0);
    int sv[2]; pair(sv);
    OresNativeWakeTicket t = ticket(f, 8, 8);
    CHECK(ores_native_actor_scheduler_arm_wake_io(f->s, t, sv[0], ORES_NATIVE_IO_READABLE));
    CHECK(ores_native_actor_scheduler_stop_sealed(f->s, f->actors[8]));
    CHECK(ores_native_actor_scheduler_wait_done(f->s, f->actors[8]));
    CHECK(ores_native_actor_scheduler_pending_io_watches(f->s) == 0);
    CHECK(ores_native_actor_scheduler_outstanding_wake_loans(f->s, f->actors[8]) == 0);
    CHECK(write(sv[1], "s", 1) == 1);
    sleep_ms(20);
    CHECK(atomic_load(&f->wakes[8]) == 0); /* no guest callback after STOP */
    /* Deregistered at STOP, so another actor may watch the same fd. */
    OresNativeWakeTicket n = ticket(f, 9, 9);
    CHECK(ores_native_actor_scheduler_arm_wake_io(f->s, n, sv[0], ORES_NATIVE_IO_READABLE));
    await_wake(f, 9, 2000);
    close(sv[0]); close(sv[1]);
    close_fixture(f);
}

/* A delivered wait may stay known to the kernel. Later waits on the descriptor,
 * and on a new socket with the same number, must still see only their own events. */
static void test_same_descriptor_waits_again(void) {
    Fixture* f = open_fixture(2, 0);
    int sv[2]; pair(sv);
    char c;
    uint64_t id = 100;
    for (int round = 0; round < 60; ++round, ++id) {
        const size_t actor = (size_t)(round % 3);
        OresNativeWakeTicket t = ticket(f, actor, id);
        if (round % 4 == 3) { /* off again before anything happens */
            CHECK(ores_native_actor_scheduler_arm_wake_io(f->s, t, sv[0], ORES_NATIVE_IO_READABLE));
            CHECK(ores_native_actor_scheduler_cancel_wake_io(f->s, t));
            await_wake(f, id, 2000);
            CHECK(atomic_load(&f->outcome[id]) == ORES_NATIVE_WAKE_CANCELLED);
            continue;
        }
        const int both = round % 4 == 2;
        CHECK(ores_native_actor_scheduler_arm_wake_io(f->s, t, sv[0],
            ORES_NATIVE_IO_READABLE | (both ? ORES_NATIVE_IO_WRITABLE : 0)));
        if (!both) {
            if (round % 8 == 0) { sleep_ms(5); CHECK(atomic_load(&f->wakes[id]) == 0); }
            CHECK(write(sv[1], "r", 1) == 1);
        }
        await_wake(f, id, 2000);
        CHECK(atomic_load(&f->outcome[id]) == ORES_NATIVE_WAKE_READY);
        CHECK(atomic_load(&f->io_events[id]) & (both ? ORES_NATIVE_IO_WRITABLE : ORES_NATIVE_IO_READABLE));
        if (!both) CHECK(read(sv[0], &c, 1) == 1 && c == 'r');
    }
    /* Nobody waits, so data and a hangup must not wake anyone. */
    CHECK(write(sv[1], "q", 1) == 1);
    close(sv[1]);
    sleep_ms(10);
    CHECK(ores_native_actor_scheduler_pending_io_watches(f->s) == 0);
    const int number = sv[0];
    close(sv[0]);
    pair(sv);
    if (sv[0] != number) { CHECK(sv[1] != number && dup2(sv[0], number) == number); close(sv[0]); sv[0] = number; }
    OresNativeWakeTicket t = ticket(f, 0, id);
    CHECK(ores_native_actor_scheduler_arm_wake_io(f->s, t, sv[0], ORES_NATIVE_IO_READABLE));
    sleep_ms(10);
    CHECK(atomic_load(&f->wakes[id]) == 0);
    CHECK(write(sv[1], "n", 1) == 1);
    await_wake(f, id, 2000);
    CHECK(atomic_load(&f->io_events[id]) == ORES_NATIVE_IO_READABLE);
    close(sv[0]); close(sv[1]);
    close_fixture(f);
}

static void test_busy_carrier_delivers_readiness(void) {
    Fixture* f = open_fixture(1, 0);
    int sv[2]; pair(sv);
    OresNativeWakeTicket t = ticket(f, 10, 10);
    CHECK(ores_native_actor_scheduler_arm_wake_io(f->s, t, sv[0], ORES_NATIVE_IO_READABLE));
    for (int i = 0; i < 16; ++i) CHECK(ores_native_actor_scheduler_send(f->s, f->actors[11], 2));
    for (int i = 0; i < 16; ++i) CHECK(ores_native_actor_scheduler_send(f->s, f->actors[12], 2));
    sleep_ms(10);
    const uint64_t wrote = now_ns();
    CHECK(write(sv[1], "b", 1) == 1);
    await_wake(f, 10, 2000);
    CHECK(atomic_load(&f->fired_at[10]) - wrote < 30 * MS); /* within ~one DATA turn */
    CHECK(atomic_load(&f->busy_turns) < 32);                /* while load remained */
    CHECK(ores_native_actor_scheduler_drain(f->s));
    close(sv[0]); close(sv[1]);
    close_fixture(f);
}

/* A busy carrier's nonblocking poll must not swallow the signal that tells the
 * parked keeper about an earlier deadline. Nothing else runs after each round,
 * so a lost signal leaves its timer asleep until the check below gives up. */
static void test_busy_poll_keeps_keeper_signal(void) {
    Fixture* f = open_fixture(4, 1);
    int sv[2]; pair(sv);
    OresNativeWakeTicket watch = ticket(f, 10, 10);
    CHECK(ores_native_actor_scheduler_arm_wake_io(f->s, watch, sv[0], ORES_NATIVE_IO_READABLE));
    for (uint64_t id = 100; id < 1000; ++id) {
        OresNativeWakeTicket t = ticket(f, 20, id);
        for (size_t a = 30; a < 34; ++a) CHECK(ores_native_actor_scheduler_send(f->s, f->actors[a], 0));
        CHECK(ores_native_actor_scheduler_arm_wake_timer(f->s, t, 2 * MS));
        await_wake(f, id, 2000);
    }
    CHECK(write(sv[1], "k", 1) == 1);
    await_wake(f, 10, 2000);
    CHECK(ores_native_actor_scheduler_drain(f->s));
    close(sv[0]); close(sv[1]);
    close_fixture(f);
}

/* Once one carrier has parked in the reactor, a returning guest carrier
 * must not enter a competing nonblocking poll. No extra work publication is
 * needed to release the gated DATA callback, so the keeper remains parked
 * until the socket becomes readable. */
static void test_parked_keeper_owns_poll_lease(void) {
    Fixture* f = open_fixture(2, 0);
    CHECK(ores_native_actor_scheduler_enable_carrier_observation(f->s));
    CHECK(ores_native_actor_scheduler_prestart_carriers(f->s));
    CHECK(ores_native_actor_scheduler_send(f->s, f->actors[0], 7));
    for (long i = 0; i < 2000 && !atomic_load(&f->gated_turn_entered); ++i) sleep_ms(1);
    CHECK(atomic_load(&f->gated_turn_entered));

    int sv[2]; pair(sv);
    OresNativeWakeTicket t = ticket(f, 1, 0);
    CHECK(ores_native_actor_scheduler_arm_wake_io(f->s, t, sv[0], ORES_NATIVE_IO_READABLE));
    OresNativeCarrierObservation before[2] = {0}, after[2] = {0};
    size_t peak_running = 0;
    for (long i = 0; i < 2000; ++i) {
        CHECK(ores_native_actor_scheduler_observe_carriers(f->s, before, 2, &peak_running));
        if (before[0].io_parks + before[1].io_parks) break;
        sleep_ms(1);
    }
    CHECK(before[0].io_parks + before[1].io_parks == 1);
    /* Elapse the busy polling rate limit while the keeper has no ready fd. */
    sleep_ms(5);
    atomic_store(&f->gated_turn_release, 1);
    for (long i = 0; i < 2000 && !ores_native_actor_scheduler_completed(f->s); ++i) sleep_ms(1);
    CHECK(ores_native_actor_scheduler_completed(f->s) == 1);
    CHECK(ores_native_actor_scheduler_observe_carriers(f->s, after, 2, &peak_running));
    CHECK(ores_native_actor_scheduler_pending_io_watches(f->s) == 1);
    CHECK(after[0].io_parks + after[1].io_parks == 1);
    CHECK(after[0].io_polls == before[0].io_polls);
    CHECK(after[1].io_polls == before[1].io_polls);
    CHECK(atomic_load(&f->wakes[0]) == 0);

    CHECK(write(sv[1], "l", 1) == 1);
    await_wake(f, 0, 2000);
    CHECK(atomic_load(&f->outcome[0]) == ORES_NATIVE_WAKE_READY);
    CHECK(atomic_load(&f->io_events[0]) & ORES_NATIVE_IO_READABLE);
    CHECK(ores_native_actor_scheduler_pending_io_watches(f->s) == 0);
    CHECK(ores_native_actor_scheduler_drain(f->s));
    char c; CHECK(read(sv[0], &c, 1) == 1 && c == 'l');
    close(sv[0]); close(sv[1]);
    close_fixture(f);
}

/* Enabling I/O on an already-started timer scheduler must release the
 * condition-variable keeper to acquire the newly created kernel poller. */
static void test_late_io_configuration_moves_keeper(void) {
    Fixture* f = open_fixture_with_modes(1, 4, 0);
    CHECK(ores_native_actor_scheduler_enable_carrier_observation(f->s));
    CHECK(ores_native_actor_scheduler_prestart_carriers(f->s));
    OresNativeWakeTicket timer = ticket(f, 0, 0);
    CHECK(ores_native_actor_scheduler_arm_wake_timer(f->s, timer, 3600ull * 1000 * MS));
    OresNativeCarrierObservation observed = {0};
    size_t peak_running = 0;
    for (long i = 0; i < 2000; ++i) {
        CHECK(ores_native_actor_scheduler_observe_carriers(f->s, &observed, 1, &peak_running));
        if (observed.timer_polls) break;
        sleep_ms(1);
    }
    CHECK(observed.timer_polls > 0);
    CHECK(observed.io_parks == 0);
    CHECK(!atomic_load(&f->wakes[0]));

    CHECK(ores_native_actor_scheduler_configure_io(f->s, 4));
    int sv[2]; pair(sv);
    OresNativeWakeTicket io = ticket(f, 1, 1);
    CHECK(ores_native_actor_scheduler_arm_wake_io(f->s, io, sv[0], ORES_NATIVE_IO_READABLE));
    CHECK(write(sv[1], "t", 1) == 1);
    await_wake(f, 1, 2000);
    CHECK(atomic_load(&f->outcome[1]) == ORES_NATIVE_WAKE_READY);
    CHECK(atomic_load(&f->io_events[1]) & ORES_NATIVE_IO_READABLE);
    CHECK(!atomic_load(&f->wakes[0]));
    CHECK(ores_native_actor_scheduler_pending_timers(f->s) == 1);
    CHECK(ores_native_actor_scheduler_abort_transferred_wake(f->s, timer));
    CHECK(ores_native_actor_scheduler_pending_timers(f->s) == 0);
    CHECK(ores_native_actor_scheduler_pending_io_watches(f->s) == 0);
    CHECK(ores_native_actor_scheduler_drain(f->s));
    close(sv[0]); close(sv[1]);
    close_fixture(f);
}

static void test_many_watches(void) {
    enum { N = 256 };
    Fixture* f = open_fixture(4, 0);
    static int sv[N][2];
    for (int i = 0; i < N; ++i) {
        pair(sv[i]);
        OresNativeWakeTicket t = ticket(f, (size_t)(i % ACTORS), 100 + (uint64_t)i);
        CHECK(ores_native_actor_scheduler_arm_wake_io(f->s, t, sv[i][0], ORES_NATIVE_IO_READABLE));
    }
    CHECK(ores_native_actor_scheduler_pending_io_watches(f->s) == N);
    for (int i = N - 1; i >= 0; --i) CHECK(write(sv[i][1], "m", 1) == 1);
    for (int i = 0; i < N; ++i) await_wake(f, 100 + (uint64_t)i, 3000);
    for (int i = 0; i < N; ++i) {
        CHECK(atomic_load(&f->outcome[100 + i]) == ORES_NATIVE_WAKE_READY);
        CHECK(atomic_load(&f->io_events[100 + i]) & ORES_NATIVE_IO_READABLE);
        close(sv[i][0]); close(sv[i][1]);
    }
    CHECK(ores_native_actor_scheduler_pending_io_watches(f->s) == 0);
    close_fixture(f);
}

static void test_retire_with_armed_watches(void) {
    Fixture* f = open_fixture(2, 1024);
    int sv[8][2];
    for (int i = 0; i < 8; ++i) {
        pair(sv[i]);
        OresNativeWakeTicket t = ticket(f, (size_t)i, 200 + (uint64_t)i);
        CHECK(ores_native_actor_scheduler_arm_wake_io(f->s, t, sv[i][0], ORES_NATIVE_IO_READABLE));
        CHECK(ores_native_actor_scheduler_arm_wake_timer(f->s, t, 3600ull * 1000 * MS));
    }
    ores_native_actor_scheduler_retire(f->s);
    CHECK(ores_native_actor_scheduler_pending_io_watches(f->s) == 0);
    CHECK(ores_native_actor_scheduler_pending_timers(f->s) == 0);
    CHECK(ores_native_actor_scheduler_drain(f->s));
    CHECK(ores_native_actor_scheduler_try_destroy(f->s));
    for (int i = 0; i < 8; ++i) { close(sv[i][0]); close(sv[i][1]); }
    free(f);
}

/* A completed wait's ticket must not affect another wait that reuses the
 * same logical continuation slot and native wake credit. */
static void test_stale_wait_ticket_after_credit_reuse(void) {
    Fixture* f = open_fixture(2, 0);
    int sv[2]; pair(sv);
    const uint64_t id = 20;
    OresNativeWakeTicket old = ticket(f, 0, id);
    CHECK(ores_native_actor_scheduler_arm_wake_io(f->s, old, sv[0], ORES_NATIVE_IO_READABLE));
    CHECK(ores_native_actor_scheduler_cancel_wake_io(f->s, old));
    await_wake(f, id, 2000);
    CHECK(atomic_load(&f->outcome[id]) == ORES_NATIVE_WAKE_CANCELLED);
    CHECK(ores_native_actor_scheduler_drain(f->s));
    CHECK(ores_native_actor_scheduler_outstanding_wake_loans(f->s, f->actors[0]) == 0);
    atomic_store(&f->wakes[id], 0);
    OresNativeWakeTicket next;
    CHECK(ores_native_actor_scheduler_reserve_wake(f->s, f->actors[0], f->actors[0],
        old.continuation_slot, old.continuation_generation + 1, 1, 1, &next));
    CHECK(next.slot == old.slot);
    CHECK(next.slot_generation != old.slot_generation);
    CHECK(next.continuation_generation != old.continuation_generation);
    CHECK(ores_native_actor_scheduler_transfer_wake(f->s, next));
    CHECK(ores_native_actor_scheduler_arm_wake_io(f->s, next, sv[0], ORES_NATIVE_IO_READABLE));
    CHECK(!ores_native_actor_scheduler_cancel_wake_io(f->s, old));
    CHECK(ores_native_actor_scheduler_pending_io_watches(f->s) == 1);
    CHECK(atomic_load(&f->wakes[id]) == 0);
    CHECK(write(sv[1], "n", 1) == 1);
    await_wake(f, id, 2000);
    CHECK(atomic_load(&f->outcome[id]) == ORES_NATIVE_WAKE_READY);
    CHECK(atomic_load(&f->io_events[id]) & ORES_NATIVE_IO_READABLE);
    CHECK(ores_native_actor_scheduler_drain(f->s));
    CHECK(ores_native_actor_scheduler_pending_io_watches(f->s) == 0);
    CHECK(ores_native_actor_scheduler_outstanding_wake_loans(f->s, f->actors[0]) == 0);
    close(sv[0]); close(sv[1]);
    close_fixture(f);
}

typedef struct {
    OresNativeActorScheduler* scheduler;
    pthread_t owner;
    unsigned dispatched, after_turn;
} CallerFixture;

static void on_caller_data(void* opaque, size_t actor, uint64_t payload) {
    CallerFixture* f = opaque;
    CHECK(pthread_equal(f->owner, pthread_self()));
    CHECK(actor == 0 && payload == 42 && f->dispatched == 0);
    CHECK(ores_native_actor_scheduler_is_current_carrier(f->scheduler));
    CHECK(!ores_native_actor_scheduler_run_on_caller(f->scheduler, NULL, NULL));
    ++f->dispatched;
    ores_native_actor_scheduler_retire(f->scheduler);
}

static void after_caller_data(void* opaque) {
    CallerFixture* f = opaque;
    CHECK(pthread_equal(f->owner, pthread_self()));
    CHECK(!ores_native_actor_scheduler_is_any_current_carrier());
    CHECK(ores_native_actor_scheduler_completed(f->scheduler) == 1);
    CHECK(!ores_native_actor_scheduler_try_destroy(f->scheduler));
    ++f->after_turn;
}

static void* foreign_caller(void* opaque) {
    CallerFixture* f = opaque;
    CHECK(!ores_native_actor_scheduler_run_on_caller(f->scheduler, NULL, NULL));
    return NULL;
}

static void test_caller_driver_owns_lifecycle(void) {
    CallerFixture f = { .owner = pthread_self() };
    OresNativeActorSchedulerOptions options = {
        .actor_count = 1, .per_actor_capacity = 1, .workers = 2,
        .on_message = on_caller_data, .ctx = &f
    };
    CHECK(!ores_native_actor_scheduler_open_on_caller(&options));

    options.workers = 1;
    f.scheduler = ores_native_actor_scheduler_open_on_caller(&options);
    CHECK(f.scheduler);
    CHECK(!ores_native_actor_scheduler_prestart_carriers(f.scheduler));
    CHECK(!ores_native_actor_scheduler_spawn_ready(f.scheduler, 0).scheduler_domain);
    OresNativeActorRef actor = ores_native_actor_scheduler_spawn(f.scheduler, 0);
    CHECK(actor.scheduler_domain);
    CHECK(ores_native_actor_scheduler_send(f.scheduler, actor, 42));
    CHECK(ores_native_actor_scheduler_started_carriers(f.scheduler) == 0);
    CHECK(!ores_native_actor_scheduler_drain(f.scheduler));
    CHECK(f.dispatched == 0);

    // A foreign host thread may submit work but cannot claim the caller loop.
    pthread_t foreign;
    CHECK(pthread_create(&foreign, NULL, foreign_caller, &f) == 0);
    CHECK(pthread_join(foreign, NULL) == 0);
    CHECK(ores_native_actor_scheduler_run_on_caller(f.scheduler, after_caller_data, &f));
    CHECK(f.dispatched == 1 && f.after_turn == 1);
    CHECK(!ores_native_actor_scheduler_run_on_caller(f.scheduler, NULL, NULL));
    CHECK(ores_native_actor_scheduler_started_carriers(f.scheduler) == 0);
    CHECK(ores_native_actor_scheduler_wait_done(f.scheduler, actor));
    CHECK(ores_native_actor_scheduler_drain(f.scheduler));
    CHECK(ores_native_actor_scheduler_try_destroy(f.scheduler));
}

static void test_data_release_publication_order(void) {
    Fixture* f = open_fixture(2, 0);
    OresNativeWakeTicket external = ticket(f, 0, 52);
    CHECK(!ores_native_actor_scheduler_observe_data_suspend(f->s, external));
    CHECK(ores_native_actor_scheduler_publish_wake(f->s, external, ORES_NATIVE_WAKE_READY) == ORES_NATIVE_WAKE_PUBLISHED);
    await_wake(f, 52, 2000);
    CHECK(ores_native_actor_scheduler_try_send(f->s, f->actors[0], 3) == ORES_NATIVE_SEND_ACCEPTED);
    await_wake(f, 50, 2000);
    CHECK(ores_native_actor_scheduler_try_send(f->s, f->actors[0], 4) == ORES_NATIVE_SEND_ACCEPTED);
    CHECK(ores_native_actor_scheduler_try_send(f->s, f->actors[0], 5) == ORES_NATIVE_SEND_ACCEPTED);
    await_wake(f, 51, 2000);
    CHECK(ores_native_actor_scheduler_try_send(f->s, f->actors[0], 6) == ORES_NATIVE_SEND_ACCEPTED);
    await_wake(f, 53, 2000);
    await_wake(f, 54, 2000);
    OresNativeWakeTicket cancelled = ticket(f, 0, 55);
    CHECK(ores_native_actor_scheduler_publish_wake(f->s, cancelled, ORES_NATIVE_WAKE_CANCELLED) == ORES_NATIVE_WAKE_PUBLISHED);
    await_wake(f, 55, 2000);
    close_fixture(f);
}

typedef struct {
    OresNativeActorScheduler* s;
    OresNativeActorRef actor;
    pthread_t owner;
    int fd;
    unsigned phase;
} IntegratedLoop;

static void integrated_data(void* ctx, size_t actor, uint64_t payload) {
    IntegratedLoop* loop = ctx;
    CHECK(!actor && pthread_equal(loop->owner, pthread_self()));
    CHECK(payload == loop->phase && !(payload & 1));
    if (payload == 4) {
        ores_native_actor_scheduler_retire(loop->s);
        return;
    }
    OresNativeWakeTicket t;
    CHECK(ores_native_actor_scheduler_reserve_wake(loop->s, loop->actor, loop->actor,
        payload + 1, 1, 1, 1, &t));
    CHECK(ores_native_actor_scheduler_transfer_wake(loop->s, t));
    CHECK(ores_native_actor_scheduler_arm_wake_io_timeout(loop->s, t, loop->fd,
        ORES_NATIVE_IO_READABLE, payload ? 5 * MS : 2000 * MS));
    CHECK(ores_native_actor_scheduler_observe_data_suspend(loop->s, t));
    ++loop->phase;
}

static void integrated_wake(void* ctx, size_t actor, OresNativeWakeTicket t,
        OresNativeWakeOutcome result) {
    IntegratedLoop* loop = ctx;
    CHECK(!actor && pthread_equal(loop->owner, pthread_self()));
    CHECK(t.continuation_slot == loop->phase && result == ORES_NATIVE_WAKE_READY);
    CHECK(ores_native_actor_scheduler_is_current_ready_wake(loop->s, t));
    CHECK(ores_native_actor_scheduler_current_wake_reason(loop->s, t) == ORES_NATIVE_REASON_IO_WAIT);
    const uint32_t events = ores_native_actor_scheduler_current_wake_io_events(loop->s, t);
    if (loop->phase == 1) {
        char byte;
        CHECK(events & ORES_NATIVE_IO_READABLE);
        CHECK(read(loop->fd, &byte, 1) == 1 && byte == 'a');
    } else {
        CHECK(loop->phase == 3 && events == 0);
    }
    CHECK(!ores_native_actor_scheduler_pending_io_watches(loop->s));
    CHECK(!ores_native_actor_scheduler_pending_timers(loop->s));
    ++loop->phase;
    CHECK(ores_native_actor_scheduler_try_send(loop->s, loop->actor, loop->phase)
        == ORES_NATIVE_SEND_ACCEPTED);
}

static void test_integrated_caller_loop(void) {
    int sv[2]; pair(sv);
    IntegratedLoop loop = { .owner = pthread_self(), .fd = sv[0] };
    OresNativeActorSchedulerOptions options = {
        .actor_count = 1, .per_actor_capacity = 2, .workers = 1,
        .on_message = integrated_data, .on_wake = integrated_wake, .ctx = &loop
    };
    loop.s = ores_native_actor_scheduler_open_on_caller(&options);
    CHECK(loop.s && ores_native_actor_scheduler_configure_io(loop.s, 1));
    CHECK(ores_native_actor_scheduler_configure_timers(loop.s, 1));
    loop.actor = ores_native_actor_scheduler_spawn(loop.s, 0);
    CHECK(write(sv[1], "a", 1) == 1);
    CHECK(ores_native_actor_scheduler_send(loop.s, loop.actor, 0));
    CHECK(ores_native_actor_scheduler_run_on_caller(loop.s, NULL, NULL));
    CHECK(loop.phase == 4 && !ores_native_actor_scheduler_started_carriers(loop.s));
    CHECK(ores_native_actor_scheduler_drain(loop.s));
    CHECK(ores_native_actor_scheduler_try_destroy(loop.s));
    close(sv[0]); close(sv[1]);
}

static void test_atomic_io_admission(void) {
    Fixture* f = open_fixture(2, 0);
    int sv[2]; pair(sv);
    OresNativeWakeTicket t = ticket(f, 0, 60);
    CHECK(!ores_native_actor_scheduler_arm_wake_io_timeout(f->s, t, sv[0], ORES_NATIVE_IO_READABLE, MS));
    CHECK(ores_native_actor_scheduler_abort_transferred_wake(f->s, t));
    close_fixture(f);
    f = open_fixture_with_capacity(2, 1);
    t = ticket(f, 0, 60);
    CHECK(!ores_native_actor_scheduler_arm_wake_io_timeout(f->s, t, sv[0], ORES_NATIVE_IO_READABLE, UINT64_MAX));
    OresNativeWakeTicket held = ticket(f, 1, 61);
    CHECK(ores_native_actor_scheduler_arm_wake_timer(f->s, held, 60000 * MS));
    CHECK(write(sv[1], "x", 1) == 1);
    /* Force rollback after kernel registration on an already readable fd. */
    CHECK(!ores_native_actor_scheduler_arm_wake_io_timeout(f->s, t, sv[0], ORES_NATIVE_IO_READABLE, MS));
    CHECK(!ores_native_actor_scheduler_pending_io_watches(f->s));
    CHECK(ores_native_actor_scheduler_pending_timers(f->s) == 1);
    CHECK(ores_native_actor_scheduler_cancel_wake_timer(f->s, held));
    await_wake(f, 61, 2000);
    CHECK(!atomic_load(&f->wakes[60]));
    CHECK(ores_native_actor_scheduler_arm_wake_io_timeout(f->s, t, sv[0], ORES_NATIVE_IO_READABLE, 2000 * MS));
    await_wake(f, 60, 2000);
    CHECK(atomic_load(&f->io_events[60]) & ORES_NATIVE_IO_READABLE);
    CHECK(!ores_native_actor_scheduler_pending_timers(f->s));
    CHECK(!ores_native_actor_scheduler_pending_io_watches(f->s));
    close_fixture(f);
    close(sv[0]); close(sv[1]);
}

/* An actor that waits in its own turn registers the socket after the critical
 * section. A deadline can win before that, and the next wait for the same socket
 * must still get its event. A socket the kernel refuses leaves the ticket free. */
enum { RACERS = 8, RACE_ROUNDS = 2000 };
typedef struct {
    OresNativeActorScheduler* s;
    OresNativeActorRef actor[RACERS];
    int fd[RACERS][2];
    int refused;
    unsigned round[RACERS];
    _Atomic int finished, deadlines;
} Race;

static OresNativeWakeTicket race_ticket(Race* r, size_t actor, uint64_t slot) {
    OresNativeWakeTicket t;
    CHECK(ores_native_actor_scheduler_reserve_wake(r->s, r->actor[actor], r->actor[actor], slot, 1, 1, 1, &t));
    CHECK(ores_native_actor_scheduler_transfer_wake(r->s, t));
    return t;
}
static void race_short_wait(Race* r, size_t actor) {
    OresNativeWakeTicket t = race_ticket(r, actor, 1);
    CHECK(!ores_native_actor_scheduler_arm_wake_io_owned(r->s, t, r->refused, ORES_NATIVE_IO_READABLE, 60000 * MS));
    CHECK(ores_native_actor_scheduler_arm_wake_io_owned(r->s, t, r->fd[actor][0], ORES_NATIVE_IO_READABLE,
        1 + r->round[actor] * 7 % 3000));
}
static void race_data(void* raw, size_t actor, uint64_t payload) {
    (void)payload;
    race_short_wait(raw, actor);
}
static void race_wake(void* raw, size_t actor, OresNativeWakeTicket t, OresNativeWakeOutcome outcome) {
    Race* r = raw;
    CHECK(outcome == ORES_NATIVE_WAKE_READY);
    const uint32_t events = ores_native_actor_scheduler_current_wake_io_events(r->s, t);
    char byte = 'r';
    if (t.continuation_slot == 1) {
        CHECK(!events); /* nobody has written yet */
        atomic_fetch_add(&r->deadlines, 1);
        /* Before and after the new wait: both orders are possible. */
        if (r->round[actor] & 1) CHECK(write(r->fd[actor][1], &byte, 1) == 1);
        CHECK(ores_native_actor_scheduler_arm_wake_io_owned(r->s, race_ticket(r, actor, 2), r->fd[actor][0],
            ORES_NATIVE_IO_READABLE, 10000 * MS));
        if (!(r->round[actor] & 1)) CHECK(write(r->fd[actor][1], &byte, 1) == 1);
        return;
    }
    CHECK(events & ORES_NATIVE_IO_READABLE); /* not the 10 s deadline */
    CHECK(read(r->fd[actor][0], &byte, 1) == 1);
    if (++r->round[actor] < RACE_ROUNDS) race_short_wait(r, actor);
    else atomic_fetch_add(&r->finished, 1);
}
static void test_deadline_before_registration(void) {
    Race r = {0};
    OresNativeActorSchedulerOptions options = {
        .actor_count = RACERS, .per_actor_capacity = 4, .workers = 4,
        .on_message = race_data, .on_wake = race_wake, .ctx = &r
    };
    r.s = ores_native_actor_scheduler_open_with_options(&options);
    CHECK(r.s && ores_native_actor_scheduler_configure_io(r.s, 2 * RACERS));
    CHECK(ores_native_actor_scheduler_configure_timers(r.s, 2 * RACERS));
    r.refused = 1 << 20; /* never open */
    for (size_t i = 0; i < RACERS; ++i) {
        r.actor[i] = ores_native_actor_scheduler_spawn(r.s, i);
        CHECK(r.actor[i].scheduler_domain);
    }
    for (size_t i = 0; i < RACERS; ++i) pair(r.fd[i]);
    for (size_t i = 0; i < RACERS; ++i) CHECK(ores_native_actor_scheduler_send(r.s, r.actor[i], 1));
    for (long i = 0; i < 50000 && atomic_load(&r.finished) < RACERS; ++i) sleep_ms(1);
    CHECK(atomic_load(&r.finished) == RACERS);
    CHECK(atomic_load(&r.deadlines) == RACERS * RACE_ROUNDS);
    CHECK(!ores_native_actor_scheduler_pending_io_watches(r.s));
    CHECK(!ores_native_actor_scheduler_pending_timers(r.s));
    ores_native_actor_scheduler_retire(r.s);
    CHECK(ores_native_actor_scheduler_drain(r.s));
    CHECK(ores_native_actor_scheduler_try_destroy(r.s));
    for (size_t i = 0; i < RACERS; ++i) { close(r.fd[i][0]); close(r.fd[i][1]); }
}

/* Queue all work before driving one carrier. No timing sleeps or helper
 * threads can accidentally empty a full mailbox or answer a silent peer. */
enum { SILENT = 40, HEALTHY = 2048, FAILURES = 32, BOX = 4,
       PARENT = SILENT + HEALTHY, FIRST_CHILD = PARENT + 1, TOTAL = FIRST_CHILD + FAILURES };
typedef struct {
    OresNativeActorScheduler* s;
    int fd[SILENT][2];
    unsigned char seen[TOTAL];
    int notices, neighbors, replies, released;
    uint64_t start, progress;
} Pressure;

static void pressure_data(void* raw, size_t actor, uint64_t message) {
    Pressure* p = raw;
    CHECK(actor >= SILENT && actor <= PARENT && !p->released);
    if (actor == PARENT) {
        CHECK(message == p->seen[actor]++);
    } else {
        CHECK(message == actor && !p->seen[actor]++);
        ++p->neighbors;
    }
}

static void pressure_notice(void* raw, size_t actor, OresNativeActorTerminalFailure failure) {
    Pressure* p = raw;
    size_t child = failure.child.actor_slot;
    CHECK(actor == PARENT && failure.kind == ORES_NATIVE_CONTROL_PANIC && !p->released);
    CHECK(child >= FIRST_CHILD && child < TOTAL && !p->seen[child]++);
    CHECK(ores_native_actor_scheduler_try_send(p->s, failure.child, 0) == ORES_NATIVE_SEND_UNHEALTHY);
    ++p->notices;
}

static void pressure_wake(void* raw, size_t actor, OresNativeWakeTicket t, OresNativeWakeOutcome outcome) {
    Pressure* p = raw;
    CHECK(p->released && actor < SILENT && !p->seen[actor]++);
    CHECK(t.continuation_slot == actor + 1 && outcome == ORES_NATIVE_WAKE_READY);
    CHECK(ores_native_actor_scheduler_current_wake_io_events(p->s, t) & ORES_NATIVE_IO_READABLE);
    unsigned char byte;
    CHECK(read(p->fd[actor][0], &byte, 1) == 1 && byte == actor);
    ++p->replies;
}

static void pressure_after_turn(void* raw) {
    Pressure* p = raw;
    if (!p->released && p->notices == FAILURES && p->neighbors == HEALTHY && p->seen[PARENT] == BOX) {
        CHECK(ores_native_actor_scheduler_pending_io_watches(p->s) == SILENT);
        p->progress = now_ns() - p->start;
        p->released = 1;
        for (int i = SILENT - 1; i >= 0; --i) {
            unsigned char byte = (unsigned char)i;
            CHECK(write(p->fd[i][1], &byte, 1) == 1);
        }
    }
    if (p->replies == SILENT) ores_native_actor_scheduler_retire(p->s);
}

static void test_control_and_data_with_silent_peers(void) {
    Pressure p = {0};
    OresNativeActorSchedulerOptions options = {
        .actor_count = TOTAL, .per_actor_capacity = BOX, .workers = 1,
        .on_message = pressure_data, .on_wake = pressure_wake, .on_panic = pressure_notice, .ctx = &p
    };
    p.s = ores_native_actor_scheduler_open_on_caller(&options);
    CHECK(p.s && ores_native_actor_scheduler_configure_io(p.s, SILENT));
    OresNativeActorRef parent = ores_native_actor_scheduler_spawn(p.s, PARENT);
    OresNativeActorRef children[FAILURES];
    for (int i = 0; i < SILENT; ++i) {
        pair(p.fd[i]);
        OresNativeActorRef ref = ores_native_actor_scheduler_spawn(p.s, (size_t)i);
        OresNativeWakeTicket t;
        CHECK(ores_native_actor_scheduler_reserve_wake(p.s, ref, ref, (uint64_t)i + 1, 1, 1, 1, &t));
        CHECK(ores_native_actor_scheduler_transfer_wake(p.s, t));
        CHECK(ores_native_actor_scheduler_arm_wake_io(p.s, t, p.fd[i][0], ORES_NATIVE_IO_READABLE));
    }
    for (int j = 0; j < BOX; ++j) CHECK(ores_native_actor_scheduler_send(p.s, parent, (uint64_t)j));
    CHECK(ores_native_actor_scheduler_try_send(p.s, parent, BOX) == ORES_NATIVE_SEND_MAILBOX_FULL);
    for (size_t i = SILENT; i < PARENT; ++i) {
        CHECK(ores_native_actor_scheduler_send(p.s, ores_native_actor_scheduler_spawn(p.s, i), i));
    }
    p.start = now_ns();
    for (size_t i = 0; i < FAILURES; ++i) {
        children[i] = ores_native_actor_scheduler_spawn(p.s, FIRST_CHILD + i);
        CHECK(ores_native_actor_scheduler_bind_supervisor(p.s, parent, children[i]));
        for (int j = 0; j < BOX; ++j) CHECK(ores_native_actor_scheduler_send(p.s, children[i], (uint64_t)j));
        CHECK(ores_native_actor_scheduler_try_send(p.s, children[i], BOX) == ORES_NATIVE_SEND_MAILBOX_FULL);
        OresNativeActorTerminalFailure event = { .child = children[i], .kind = ORES_NATIVE_CONTROL_PANIC };
        CHECK(ores_native_actor_scheduler_publish_failure(p.s, parent, event));
        CHECK(!ores_native_actor_scheduler_publish_failure(p.s, parent, event));
    }
    CHECK(ores_native_actor_scheduler_run_on_caller(p.s, pressure_after_turn, &p));
    CHECK(ores_native_actor_scheduler_drain(p.s));
    CHECK(p.released && p.replies == SILENT && !ores_native_actor_scheduler_pending_io_watches(p.s));
    for (int i = 0; i < FAILURES; ++i) {
        OresNativeActorTerminalState end;
        CHECK(ores_native_actor_scheduler_terminal_state(p.s, children[i], &end));
        CHECK(end.accepted_user_messages == BOX && end.abandoned_user_messages == BOX);
        CHECK(end.processed_user_messages == 0);
    }
    CHECK(ores_native_actor_scheduler_try_destroy(p.s));
    for (int i = 0; i < SILENT; ++i) { close(p.fd[i][0]); close(p.fd[i][1]); }
    printf("IO_PRESSURE native_host readers=%d neighbors=%d notices=%d progress_ns=%llu\n",
           SILENT, HEALTHY, FAILURES, (unsigned long long)p.progress);
}

int main(void) {
    test_control_and_data_with_silent_peers();
    test_blocking_fd_does_not_consume_wake();
    test_observer_accepts_blocking_fd();
    test_integrated_caller_loop();
    test_atomic_io_admission();
    test_deadline_before_registration();
    test_data_release_publication_order();
    test_caller_driver_owns_lifecycle();
    test_stale_wait_ticket_after_credit_reuse();
    test_readiness_wakes_parked_keeper();
    test_read_with_deadline();
    test_cancel_arbitration();
    test_publish_cancel_race();
    test_stop_releases_watch();
    test_same_descriptor_waits_again();
    test_late_io_configuration_moves_keeper();
    test_parked_keeper_owns_poll_lease();
    test_busy_carrier_delivers_readiness();
    test_busy_poll_keeps_keeper_signal();
    test_many_watches();
    test_retire_with_armed_watches();
    puts("NATIVE_SCHEDULER_IO_PARK_PASS");
    return 0;
}
