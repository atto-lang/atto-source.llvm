/* TIMERS phase of the native actor scheduler (contracts/v1/TIMER_ENGINE_V1.md):
 * wake tickets armed with monotonic deadlines are published READY by the
 * scheduler's own carriers. No timer thread, no guest code on the timer path.
 * Native host test, not a compiled .atto guest test. */
#define _POSIX_C_SOURCE 200809L
#include "oreslang/runtime/NativeActorScheduler.h"
#include "oreslang/runtime/NativeTimerWheel.h"
#include <stdatomic.h>
#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, \
    "SCHEDULER_TIMER_FAIL %s:%d %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)
#define MS UINT64_C(1000000)
#define ACTORS 64
#define CREDITS ORES_NATIVE_WAKE_CREDITS_PER_ACTOR
/* Timers are keyed by a unique id carried in the ticket's continuation_slot:
 * a credit slot is legitimately reused once its wake completes. */
#define IDS (ACTORS * CREDITS + 8)

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static void sleep_ms(long ms) {
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

enum { TIMER_CAP = 4096 };
static int borrowed_mode;
typedef struct {
    OresTimerWheel wheel;
    uint64_t deadlines[TIMER_CAP], payloads[TIMER_CAP];
    int32_t next[TIMER_CAP], prev[TIMER_CAP], where[TIMER_CAP];
    uint32_t generations[TIMER_CAP];
    OresNativeActorScheduler* s;
    OresNativeActorRef actors[ACTORS];
    /* per timer id */
    _Atomic uint64_t fired_at[IDS];
    _Atomic int outcome[IDS];
    _Atomic int wakes[IDS];
    _Atomic size_t woke_actor[IDS];
    uint64_t armed_at[IDS];
    uint64_t delay[IDS];
    /* The burst uses distinct IDs. Only the arming thread writes arm_return,
     * and diagnostics consume all samples after drain. */
    int trace_burst;
    uint64_t arm_return[IDS];
    _Atomic uint64_t published[IDS], claimed[IDS], callback_entry[IDS];
    /* DATA-turn sleep (actor 0) */
    OresNativeWakeTicket sleep_ticket;
    _Atomic int sleep_armed;
    uint64_t sleep_armed_at;
    _Atomic int busy_turns;
    long busy_spin_ms;
    _Atomic int periodic_receipt[IDS];
    _Atomic uint64_t periodic_index[IDS], periodic_skipped[IDS];
    _Atomic int busy_started;
} Fixture;

static void on_data(void* raw, size_t actor, uint64_t payload) {
    Fixture* f = raw;
    if (payload == 1) {
        /* A guest `sleep(40ms)`: reserve a self-resume, hand it to the
         * scheduler, attach the deadline, return the carrier. */
        const uint64_t id = IDS - 1;
        f->armed_at[id] = now_ns();
        f->delay[id] = 40 * MS;
        CHECK(ores_native_actor_scheduler_reserve_wake(
            f->s, f->actors[actor], f->actors[actor], id + 1, 1, 1, 1, &f->sleep_ticket));
        CHECK(ores_native_actor_scheduler_transfer_wake(f->s, f->sleep_ticket));
        f->sleep_armed_at = f->armed_at[id];
        CHECK(ores_native_actor_scheduler_arm_wake_timer(f->s, f->sleep_ticket, 40 * MS));
        atomic_store(&f->sleep_armed, 1);
    } else if (payload == 2) {
        atomic_store(&f->busy_started, 1);
        const uint64_t until = now_ns() + (uint64_t)f->busy_spin_ms * MS;
        while (now_ns() < until) { }
        atomic_fetch_add(&f->busy_turns, 1);
    }
}

static void on_wake(void* raw, size_t actor, OresNativeWakeTicket t, OresNativeWakeOutcome outcome) {
    Fixture* f = raw;
    const uint64_t entry = f->trace_burst ? now_ns() : 0;
    const uint64_t id = t.continuation_slot - 1;
    CHECK(actor < ACTORS && id < IDS);
    CHECK(ores_native_actor_scheduler_is_current_wake(f->s, t));
    uint64_t index = 77, skipped = 88;
    int periodic = ores_native_actor_scheduler_current_periodic_release(f->s, t, &index, &skipped);
    if (periodic) {
        uint64_t again = 0, again_skipped = 0;
        CHECK(outcome == ORES_NATIVE_WAKE_READY);
        CHECK(ores_native_actor_scheduler_current_periodic_release(f->s, t, &again, &again_skipped));
        CHECK(index == again && skipped == again_skipped);
    } else CHECK(index == 77 && skipped == 88);
    atomic_store(&f->periodic_index[id], index);
    atomic_store(&f->periodic_skipped[id], skipped);
    atomic_store(&f->periodic_receipt[id], periodic);
    atomic_store(&f->fired_at[id], now_ns());
    /* Query only after the original latency sample. The timing accessor
     * takes the scheduler lock and must not inflate this ticket's sample. */
    if (f->trace_burst) {
        OresNativeWakeTiming timing;
        CHECK(ores_native_actor_scheduler_current_wake_timing(f->s, t, &timing));
        atomic_store(&f->published[id], timing.published_ns);
        atomic_store(&f->claimed[id], timing.claimed_ns);
        atomic_store(&f->callback_entry[id], entry);
    }
    atomic_store(&f->outcome[id], (int)outcome);
    atomic_store(&f->woke_actor[id], actor);
    CHECK(atomic_fetch_add(&f->wakes[id], 1) == 0); /* exactly once */
}

static OresNativeWakeTicket arm(Fixture* f, size_t a, uint64_t id, uint64_t delay) {
    OresNativeWakeTicket t;
    CHECK(id < IDS);
    CHECK(ores_native_actor_scheduler_reserve_wake(f->s, f->actors[a], f->actors[a], id + 1, 1, 1, 1, &t));
    CHECK(ores_native_actor_scheduler_transfer_wake(f->s, t));
    f->armed_at[id] = now_ns();
    f->delay[id] = delay;
    CHECK(!ores_native_actor_scheduler_arm_wake_timer(f->s, t, UINT64_MAX));
    CHECK(ores_native_actor_scheduler_arm_wake_timer(f->s, t, delay));
    if (f->trace_burst) f->arm_return[id] = now_ns();
    return t;
}

static void await_wake(Fixture* f, uint64_t id, long limit_ms) {
    for (long i = 0; i < limit_ms && !atomic_load(&f->wakes[id]); ++i) sleep_ms(1);
    CHECK(atomic_load(&f->wakes[id]) == 1);
}

static uint64_t latency(Fixture* f, uint64_t id) {
    const uint64_t at = atomic_load(&f->fired_at[id]);
    CHECK(at >= f->armed_at[id] + f->delay[id]); /* never early */
    return at - f->armed_at[id] - f->delay[id];
}

static Fixture* open_fixture_with_credits(size_t workers, size_t credits) {
    Fixture* f = calloc(1, sizeof(*f));
    CHECK(f);
    f->s = ores_native_actor_scheduler_open_with_wakes(
        ACTORS, 16, workers, on_data, NULL, NULL, on_wake, f);
    CHECK(f->s);
    CHECK(!ores_native_actor_scheduler_configure_wake_credits(f->s, CREDITS - 1));
    CHECK(!ores_native_actor_scheduler_configure_wake_credits(f->s, 513));
    CHECK(ores_native_actor_scheduler_configure_wake_credits(f->s, credits));
    CHECK(!ores_native_actor_scheduler_arm_wake_timer(f->s, (OresNativeWakeTicket){0}, MS));
    OresTimerWheelStorage storage = {TIMER_CAP, f->deadlines, f->payloads,
        f->next, f->prev, f->where, f->generations};
    OresTimerWheelStorage invalid = storage;
    invalid.capacity = 0;
    CHECK(!ores_native_actor_scheduler_configure_timers_with_storage(f->s, &f->wheel, &invalid));
    CHECK(f->wheel.capacity == 0);
    if (borrowed_mode) {
        CHECK(ores_native_actor_scheduler_configure_timers_with_storage(f->s, &f->wheel, &storage));
    } else {
        CHECK(ores_native_actor_scheduler_configure_timers(f->s, TIMER_CAP));
    }
    CHECK(!ores_native_actor_scheduler_configure_timers(f->s, TIMER_CAP));
    CHECK(!ores_native_actor_scheduler_configure_timers_with_storage(f->s, &f->wheel, &storage));
    for (size_t a = 0; a < ACTORS; ++a) {
        f->actors[a] = ores_native_actor_scheduler_spawn(f->s, a);
        CHECK(f->actors[a].scheduler_domain);
    }
    CHECK(!ores_native_actor_scheduler_configure_wake_credits(f->s, credits + 1));
    return f;
}

static Fixture* open_fixture(size_t workers) {
    return open_fixture_with_credits(workers, CREDITS);
}

static void close_fixture(Fixture* f) {
    ores_native_actor_scheduler_retire(f->s);
    CHECK(ores_native_actor_scheduler_drain(f->s));
    CHECK(ores_native_actor_scheduler_try_destroy(f->s));
    CHECK(f->wheel.capacity == 0 && f->wheel.deadline == NULL);
    free(f);
}

static void test_extra_bootstrap_wake_credit(void) {
    Fixture* f = open_fixture_with_credits(2, CREDITS + 1);
    OresNativeWakeTicket parked[CREDITS];
    for (uint64_t i = 0; i < CREDITS; ++i)
        parked[i] = arm(f, 3, i, 3600ull * 1000 * MS);
    OresNativeWakeTicket extra = arm(f, 3, CREDITS, 10 * MS);
    CHECK(extra.slot == CREDITS);
    await_wake(f, CREDITS, 2000);
    CHECK(atomic_load(&f->outcome[CREDITS]) == ORES_NATIVE_WAKE_READY);
    CHECK(atomic_load(&f->woke_actor[CREDITS]) == 3);
    for (uint64_t i = 0; i < CREDITS; ++i) {
        CHECK(ores_native_actor_scheduler_cancel_wake_timer(f->s, parked[i]));
        await_wake(f, i, 2000);
        CHECK(atomic_load(&f->outcome[i]) == ORES_NATIVE_WAKE_CANCELLED);
    }
    CHECK(ores_native_actor_scheduler_drain(f->s));
    CHECK(!ores_native_actor_scheduler_cancel_wake_timer(f->s, extra));
    CHECK(ores_native_actor_scheduler_pending_timers(f->s) == 0);
    CHECK(ores_native_actor_scheduler_outstanding_wake_loans(f->s, f->actors[3]) == 0);
    close_fixture(f);
}

static void test_sleep_from_data_turn(void) {
    Fixture* f = open_fixture(2);
    CHECK(ores_native_actor_scheduler_send(f->s, f->actors[0], 1));
    for (int i = 0; i < 2000 && !atomic_load(&f->sleep_armed); ++i) sleep_ms(1);
    CHECK(atomic_load(&f->sleep_armed));
    await_wake(f, IDS - 1, 2000);
    CHECK(atomic_load(&f->outcome[IDS - 1]) == ORES_NATIVE_WAKE_READY);
    CHECK(atomic_load(&f->woke_actor[IDS - 1]) == 0);
    CHECK(latency(f, IDS - 1) < 500 * MS);
    CHECK(ores_native_actor_scheduler_timers_fired(f->s) == 1);
    CHECK(ores_native_actor_scheduler_pending_timers(f->s) == 0);
    close_fixture(f);
}

static void test_earlier_arm_wakes_keeper_and_cancel_race(void) {
    Fixture* f = open_fixture(2);
    OresNativeWakeTicket hour = arm(f, 1, 1, 3600ull * 1000 * MS);
    sleep_ms(20); /* an idle carrier is now the keeper, parked for an hour */
    (void)arm(f, 2, 2, 25 * MS);
    await_wake(f, 2, 2000);
    CHECK(latency(f, 2) < 500 * MS);
    /* Cancel beats expiry: exactly one CANCELLED outcome. */
    CHECK(ores_native_actor_scheduler_cancel_wake_timer(f->s, hour));
    CHECK(!ores_native_actor_scheduler_cancel_wake_timer(f->s, hour));
    await_wake(f, 1, 2000);
    CHECK(atomic_load(&f->outcome[1]) == ORES_NATIVE_WAKE_CANCELLED);
    /* Expiry beats cancel: a late cancel loses and changes nothing. */
    OresNativeWakeTicket quick = arm(f, 3, 3, 1 * MS);
    await_wake(f, 3, 2000);
    CHECK(!ores_native_actor_scheduler_cancel_wake_timer(f->s, quick));
    CHECK(atomic_load(&f->outcome[3]) == ORES_NATIVE_WAKE_READY);
    CHECK(ores_native_actor_scheduler_pending_timers(f->s) == 0);
    close_fixture(f);
}

/* The keeper parks on a condition variable without I/O and in the readiness
 * poller with it. Hosted servers always enable I/O, so cover both parks. */
static void test_idle_hierarchical_timer_does_not_spin(int io) {
    Fixture* f = open_fixture(2);
    if (io) CHECK(ores_native_actor_scheduler_configure_io(f->s, 1));
    CHECK(ores_native_actor_scheduler_enable_carrier_observation(f->s));
    CHECK(ores_native_actor_scheduler_prestart_carriers(f->s));
    /* A level-one timer far from the next 64ms boundary. A keeper must
     * park until the cached poll horizon, not spin at an earlier bucket. */
    uint64_t epoch = 0;
    CHECK(ores_native_actor_scheduler_timer_clock(f->s, &epoch));
    const uint64_t elapsed = now_ns() - epoch;
    const uint64_t target = ((elapsed / MS / 64 + 8) * 64 + 60) * MS;
    (void)arm(f, 1, 1, target - elapsed);
    await_wake(f, 1, 3000);
    CHECK(atomic_load(&f->outcome[1]) == ORES_NATIVE_WAKE_READY);
    CHECK(latency(f, 1) < 500 * MS);
    CHECK(ores_native_actor_scheduler_drain(f->s));
    OresNativeCarrierObservation carriers[2];
    size_t peak_running = 0;
    CHECK(ores_native_actor_scheduler_observe_carriers(f->s, carriers, 2, &peak_running));
    uint64_t polls = carriers[0].timer_polls + carriers[1].timer_polls;
    CHECK(polls > 0 && polls < 1000 && peak_running == 1);
    CHECK(carriers[0].thread_identity && carriers[1].thread_identity
            && carriers[0].thread_identity != carriers[1].thread_identity);
    /* The I/O keeper must actually have been the one parked. */
    CHECK(io ? carriers[0].io_parks + carriers[1].io_parks > 0
            : carriers[0].io_parks + carriers[1].io_parks == 0);
    CHECK(ores_native_actor_scheduler_pending_timers(f->s) == 0);
    close_fixture(f);
    printf("NATIVE_IDLE_HIERARCHICAL_TIMER_PASS keeper=%s polls=%" PRIu64 "\n",
            io ? "io" : "condition", polls);
}

static void test_stop_releases_timer_loan(void) {
    Fixture* f = open_fixture(1);
    OresNativeWakeTicket t = arm(f, 4, 4, 3600ull * 1000 * MS);
    CHECK(ores_native_actor_scheduler_outstanding_wake_loans(f->s, f->actors[4]) == 1);
    const uint64_t t0 = now_ns();
    CHECK(ores_native_actor_scheduler_stop_sealed(f->s, f->actors[4]));
    CHECK(ores_native_actor_scheduler_wait_done(f->s, f->actors[4]));
    CHECK(now_ns() - t0 < 1000 * MS); /* the hour-long deadline did not hold STOP */
    CHECK(ores_native_actor_scheduler_outstanding_wake_loans(f->s, f->actors[4]) == 0);
    CHECK(ores_native_actor_scheduler_pending_timers(f->s) == 0);
    CHECK(!ores_native_actor_scheduler_cancel_wake_timer(f->s, t));
    sleep_ms(20);
    CHECK(atomic_load(&f->wakes[4]) == 0); /* no guest callback */
    close_fixture(f);
}

static void test_busy_carrier_still_fires(void) {
    /* One carrier, kept busy by back-to-back 3 ms DATA turns: the TIMERS
     * phase runs between turns, so expiry is not starved by load. */
    Fixture* f = open_fixture(1);
    f->busy_spin_ms = 3;
    (void)arm(f, 5, 5, 20 * MS);
    for (int i = 0; i < 16; ++i) CHECK(ores_native_actor_scheduler_send(f->s, f->actors[6], 2));
    for (int i = 0; i < 16; ++i) CHECK(ores_native_actor_scheduler_send(f->s, f->actors[7], 2));
    await_wake(f, 5, 2000);
    CHECK(latency(f, 5) < 50 * MS);   /* within ~one DATA turn */
    CHECK(atomic_load(&f->busy_turns) < 32);  /* fired while load remained */
    CHECK(ores_native_actor_scheduler_drain(f->s));
    close_fixture(f);
}

static void test_many_timers(void) {
    Fixture* f = open_fixture(4);
    f->trace_burst = 1;
    uint64_t x = 0x7133;
    for (size_t a = 0; a < ACTORS; ++a)
        for (int k = 0; k < CREDITS; ++k) {
            x = x * 6364136223846793005ull + 1442695040888963407ull;
            (void)arm(f, a, a * CREDITS + (uint64_t)k, (x >> 33) % (60 * MS));
        }
    CHECK(ores_native_actor_scheduler_pending_timers(f->s) <= ACTORS * CREDITS);
    for (int i = 0; i < 3000 && ores_native_actor_scheduler_timers_fired(f->s) < ACTORS * CREDITS; ++i)
        sleep_ms(1);
    CHECK(ores_native_actor_scheduler_timers_fired(f->s) == ACTORS * CREDITS);
    CHECK(ores_native_actor_scheduler_drain(f->s));
    uint64_t worst = 0, worst_id = 0;
    for (size_t a = 0; a < ACTORS; ++a)
        for (int k = 0; k < CREDITS; ++k) {
            const uint64_t id = a * CREDITS + (uint64_t)k;
            CHECK(atomic_load(&f->wakes[id]) == 1);
            CHECK(atomic_load(&f->outcome[id]) == ORES_NATIVE_WAKE_READY);
            CHECK(atomic_load(&f->woke_actor[id]) == a);
            uint64_t l = latency(f, id);
            const uint64_t published = atomic_load(&f->published[id]);
            const uint64_t claimed = atomic_load(&f->claimed[id]);
            const uint64_t entry = atomic_load(&f->callback_entry[id]);
            CHECK(f->armed_at[id] + f->delay[id] <= published);
            CHECK(published <= claimed && claimed <= entry);
            CHECK(entry <= atomic_load(&f->fired_at[id]));
            if (l > worst) { worst = l; worst_id = id; }
        }
    printf("SCHEDULER_TIMERS_512 worst_late_ms=%.2f\n", (double)worst / 1e6);
    /* Baseline starts before the invalid-delay probe and actual arm.
     * Pre-publication includes both costs. Arm return can follow dispatch,
     * so report its window separately instead of subtracting it. */
    const uint64_t start = f->armed_at[worst_id];
    const uint64_t due = start + f->delay[worst_id];
    const uint64_t pub = atomic_load(&f->published[worst_id]);
    const uint64_t claim = atomic_load(&f->claimed[worst_id]);
    const uint64_t entry = atomic_load(&f->callback_entry[worst_id]);
    const uint64_t sample = atomic_load(&f->fired_at[worst_id]);
    fprintf(stderr, "TIMER_BURST_WORST mode=%s id=%" PRIu64 " actor=%zu"
            " late_ns=%" PRIu64 " estimated_due_to_publish_ns=%" PRIu64
            " publish_to_claim_ns=%" PRIu64 " claim_to_entry_ns=%" PRIu64
            " entry_to_sample_ns=%" PRIu64 " arm_window_ns=%" PRIu64 "\n",
            borrowed_mode ? "borrowed" : "owned", worst_id,
            atomic_load(&f->woke_actor[worst_id]), worst, pub - due,
            claim - pub, entry - claim, sample - entry, f->arm_return[worst_id] - start);
    fflush(stderr);
    CHECK(worst < 500 * MS);
    close_fixture(f);
}

static void test_retire_with_pending_timers(void) {
    Fixture* f = open_fixture(2);
    for (size_t a = 0; a < 8; ++a) (void)arm(f, a, a, 3600ull * 1000 * MS);
    CHECK(ores_native_actor_scheduler_pending_timers(f->s) == 8);
    ores_native_actor_scheduler_retire(f->s);
    CHECK(ores_native_actor_scheduler_pending_timers(f->s) == 0);
    CHECK(ores_native_actor_scheduler_drain(f->s));
    CHECK(ores_native_actor_scheduler_try_destroy(f->s));
    CHECK(f->wheel.capacity == 0 && f->wheel.deadline == NULL);
    free(f);
}

static void test_periodic_wake(void) {
    Fixture* f = open_fixture(1);
    const uint64_t before = now_ns();
    uint64_t epoch = 0, index = 0, skipped = 0;
    CHECK(ores_native_actor_scheduler_timer_clock(f->s, &epoch));
    OresNativeWakeTicket t;
    CHECK(ores_native_actor_scheduler_reserve_wake(
        f->s, f->actors[0], f->actors[0], 1, 1, 1, 1, &t));
    CHECK(ores_native_actor_scheduler_transfer_wake(f->s, t));
    CHECK(!ores_native_actor_scheduler_arm_periodic_wake(
        f->s, t, epoch, 0, 0, &index, &skipped));
    CHECK(index == 0 && skipped == 0);
    CHECK(ores_native_actor_scheduler_arm_periodic_wake(
        f->s, t, epoch, 20 * MS, 0, &index, &skipped));
    CHECK(index >= 1 && skipped == index - 1);
    await_wake(f, 0, 3000);
    CHECK(atomic_load(&f->outcome[0]) == ORES_NATIVE_WAKE_READY);
    CHECK(atomic_load(&f->fired_at[0]) >= before + index * 20 * MS);
    CHECK(ores_native_actor_scheduler_drain(f->s));

    CHECK(ores_native_actor_scheduler_reserve_wake(
        f->s, f->actors[0], f->actors[0], 2, 1, 1, 1, &t));
    CHECK(ores_native_actor_scheduler_transfer_wake(f->s, t));
    CHECK(ores_native_actor_scheduler_arm_periodic_wake(
        f->s, t, epoch, 3600 * 1000 * MS, 0, &index, &skipped));
    CHECK(index == 1 && skipped == 0);
    CHECK(!ores_native_actor_scheduler_arm_periodic_wake(
        f->s, t, epoch, 20 * MS, 0, &index, &skipped));
    CHECK(index == 1 && skipped == 0);
    CHECK(ores_native_actor_scheduler_cancel_wake_timer(f->s, t));
    await_wake(f, 1, 3000);
    CHECK(atomic_load(&f->outcome[1]) == ORES_NATIVE_WAKE_CANCELLED);
    CHECK(ores_native_actor_scheduler_drain(f->s));
    close_fixture(f);
}

static void test_periodic_stale_ticket_and_late_arm(void) {
    Fixture* f = open_fixture(1);
    uint64_t epoch = 0, before = 0, after = 0;
    CHECK(ores_native_actor_scheduler_timer_clock(f->s, &epoch));
    /* Advance real monotonic clock past several periods. */
    sleep_ms(45);
    OresNativeWakeTicket first;
    CHECK(ores_native_actor_scheduler_reserve_wake(
        f->s, f->actors[0], f->actors[0], 1, 1, 1, 1, &first));
    CHECK(ores_native_actor_scheduler_transfer_wake(f->s, first));
    CHECK(ores_native_actor_scheduler_timer_clock(f->s, &before));
    uint64_t index = 0, skipped = 0;
    CHECK(ores_native_actor_scheduler_arm_periodic_wake(
        f->s, first, epoch, 10 * MS, 0, &index, &skipped));
    CHECK(ores_native_actor_scheduler_timer_clock(f->s, &after));
    CHECK(index >= (before - epoch) / (10 * MS));
    CHECK(index <= (after - epoch) / (10 * MS));
    CHECK(index >= 4 && skipped == index - 1);
    await_wake(f, 0, 3000);
    CHECK(atomic_load(&f->outcome[0]) == ORES_NATIVE_WAKE_READY);
    CHECK(ores_native_actor_scheduler_drain(f->s));
    OresNativeWakeTicket next;
    CHECK(ores_native_actor_scheduler_reserve_wake(
        f->s, f->actors[0], f->actors[0], 2, 1, 1, 1, &next));
    CHECK(ores_native_actor_scheduler_transfer_wake(f->s, next));
    uint64_t ni = 77, ns = 88;
    CHECK(!ores_native_actor_scheduler_arm_periodic_wake(
        f->s, first, epoch, 10 * MS, index, &ni, &ns));
    CHECK(ni == 77 && ns == 88);
    CHECK(ores_native_actor_scheduler_arm_periodic_wake(
        f->s, next, epoch, 3600 * 1000 * MS, 0, &ni, &ns));
    CHECK(ni == 1 && ns == 0);
    CHECK(!ores_native_actor_scheduler_cancel_wake_timer(f->s, first));
    CHECK(ores_native_actor_scheduler_pending_timers(f->s) == 1);
    CHECK(ores_native_actor_scheduler_cancel_wake_timer(f->s, next));
    CHECK(!ores_native_actor_scheduler_cancel_wake_timer(f->s, next));
    await_wake(f, 1, 3000);
    CHECK(atomic_load(&f->outcome[1]) == ORES_NATIVE_WAKE_CANCELLED);
    CHECK(ores_native_actor_scheduler_drain(f->s));
    CHECK(ores_native_actor_scheduler_pending_timers(f->s) == 0);
    close_fixture(f);
    puts("NATIVE_PERIODIC_STALE_TICKET_PASS");
}

static void test_periodic_claim_receipt(void) {
    Fixture* f = open_fixture(1);
    uint64_t epoch = 0;
    CHECK(ores_native_actor_scheduler_timer_clock(f->s, &epoch));
    f->busy_spin_ms = 100;
    CHECK(ores_native_actor_scheduler_send(f->s, f->actors[0], 2));
    for (int j = 0; j < 3000 && !atomic_load(&f->busy_started); ++j) sleep_ms(1);
    CHECK(atomic_load(&f->busy_started));
    OresNativeWakeTicket ticket;
    CHECK(ores_native_actor_scheduler_reserve_wake(
        f->s, f->actors[0], f->actors[0], 1, 1, 1, 1, &ticket));
    CHECK(ores_native_actor_scheduler_transfer_wake(f->s, ticket));
    uint64_t planned = 0, skipped = 0;
    CHECK(ores_native_actor_scheduler_arm_periodic_wake(f->s, ticket, epoch, 10 * MS, 0, &planned, &skipped));
    uint64_t denied_i = 77, denied_s = 88;
    CHECK(!ores_native_actor_scheduler_current_periodic_release(f->s, ticket, &denied_i, &denied_s));
    CHECK(denied_i == 77 && denied_s == 88);
    await_wake(f, 0, 3000);
    CHECK(atomic_load(&f->periodic_receipt[0]) == 1);
    CHECK(atomic_load(&f->periodic_index[0]) >= planned);
    CHECK(atomic_load(&f->periodic_index[0]) >= 10);
    CHECK(atomic_load(&f->periodic_skipped[0]) == atomic_load(&f->periodic_index[0]) - 1);
    CHECK(ores_native_actor_scheduler_drain(f->s));
    CHECK(!ores_native_actor_scheduler_current_periodic_release(f->s, ticket, &denied_i, &denied_s));
    CHECK(ores_native_actor_scheduler_reserve_wake(f->s, f->actors[0], f->actors[0], 2, 1, 1, 1, &ticket));
    CHECK(ores_native_actor_scheduler_transfer_wake(f->s, ticket));
    CHECK(ores_native_actor_scheduler_arm_periodic_wake(f->s, ticket, epoch, 3600 * 1000 * MS, 0, &planned, &skipped));
    CHECK(ores_native_actor_scheduler_publish_wake(f->s, ticket, ORES_NATIVE_WAKE_READY) == ORES_NATIVE_WAKE_PUBLISHED);
    await_wake(f, 1, 3000);
    CHECK(!atomic_load(&f->periodic_receipt[1]));
    CHECK(ores_native_actor_scheduler_drain(f->s));
    close_fixture(f);
    puts("NATIVE_PERIODIC_CLAIM_RECEIPT_PASS");
}

int main(void) {
    for (borrowed_mode = 0; borrowed_mode < 2; ++borrowed_mode) {
        test_extra_bootstrap_wake_credit();
        test_periodic_wake();
        test_periodic_stale_ticket_and_late_arm();
        test_periodic_claim_receipt();
        test_sleep_from_data_turn();
        test_earlier_arm_wakes_keeper_and_cancel_race();
        test_idle_hierarchical_timer_does_not_spin(0);
#if defined(__linux__) || defined(__APPLE__) || defined(__FreeBSD__)
        test_idle_hierarchical_timer_does_not_spin(1);
#endif
        test_stop_releases_timer_loan();
        test_busy_carrier_still_fires();
        test_many_timers();
        test_retire_with_pending_timers();
        printf("NATIVE_SCHEDULER_TIMER_STORAGE_PASS mode=%s\n", borrowed_mode ? "borrowed" : "owned");
    }
    puts("NATIVE_SCHEDULER_TIMERS_PASS");
    return 0;
}
