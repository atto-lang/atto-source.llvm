/* TIMERS phase of the native actor scheduler (contracts/v1/TIMER_ENGINE_V1.md):
 * wake tickets armed with monotonic deadlines are published READY by the
 * scheduler's own carriers. No timer thread, no guest code on the timer path.
 * Native host test, not a compiled .atto guest test. */
#define _POSIX_C_SOURCE 200809L
#include "oreslang/runtime/NativeActorScheduler.h"
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, \
    "SCHEDULER_TIMER_FAIL %s:%d %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)
#define MS UINT64_C(1000000)
#define ACTORS 64
#define CREDITS ORES_NATIVE_WAKE_CREDITS_PER_ACTOR

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static void sleep_ms(long ms) {
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

typedef struct {
    OresNativeActorScheduler* s;
    OresNativeActorRef actors[ACTORS];
    /* per (actor, credit slot) */
    _Atomic uint64_t fired_at[ACTORS][CREDITS];
    _Atomic int outcome[ACTORS][CREDITS];
    _Atomic int wakes[ACTORS][CREDITS];
    uint64_t armed_at[ACTORS][CREDITS];
    uint64_t delay[ACTORS][CREDITS];
    /* DATA-turn sleep (actor 0) */
    OresNativeWakeTicket sleep_ticket;
    _Atomic int sleep_armed;
    uint64_t sleep_armed_at;
    _Atomic int busy_turns;
    long busy_spin_ms;
} Fixture;

static void on_data(void* raw, size_t actor, uint64_t payload) {
    Fixture* f = raw;
    if (payload == 1) {
        /* A guest `sleep(40ms)`: reserve a self-resume, hand it to the
         * scheduler, attach the deadline, return the carrier. */
        CHECK(ores_native_actor_scheduler_reserve_wake(
            f->s, f->actors[actor], f->actors[actor], 1, 1, 1, 1, &f->sleep_ticket));
        CHECK(ores_native_actor_scheduler_transfer_wake(f->s, f->sleep_ticket));
        f->sleep_armed_at = now_ns();
        f->armed_at[actor][f->sleep_ticket.slot] = f->sleep_armed_at;
        f->delay[actor][f->sleep_ticket.slot] = 40 * MS;
        CHECK(ores_native_actor_scheduler_arm_wake_timer(f->s, f->sleep_ticket, 40 * MS));
        atomic_store(&f->sleep_armed, 1);
    } else if (payload == 2) {
        const uint64_t until = now_ns() + (uint64_t)f->busy_spin_ms * MS;
        while (now_ns() < until) { }
        atomic_fetch_add(&f->busy_turns, 1);
    }
}

static void on_wake(void* raw, size_t actor, OresNativeWakeTicket t, OresNativeWakeOutcome outcome) {
    Fixture* f = raw;
    CHECK(actor < ACTORS && t.slot < CREDITS);
    CHECK(ores_native_actor_scheduler_is_current_wake(f->s, t));
    atomic_store(&f->fired_at[actor][t.slot], now_ns());
    atomic_store(&f->outcome[actor][t.slot], (int)outcome);
    CHECK(atomic_fetch_add(&f->wakes[actor][t.slot], 1) == 0); /* exactly once */
}

static OresNativeWakeTicket arm(Fixture* f, size_t a, uint64_t delay) {
    OresNativeWakeTicket t;
    CHECK(ores_native_actor_scheduler_reserve_wake(f->s, f->actors[a], f->actors[a], 1, 1, 1, 1, &t));
    CHECK(ores_native_actor_scheduler_transfer_wake(f->s, t));
    f->armed_at[a][t.slot] = now_ns();
    f->delay[a][t.slot] = delay;
    CHECK(ores_native_actor_scheduler_arm_wake_timer(f->s, t, delay));
    return t;
}

static void await_wake(Fixture* f, size_t a, uint64_t slot, long limit_ms) {
    for (long i = 0; i < limit_ms && !atomic_load(&f->wakes[a][slot]); ++i) sleep_ms(1);
    CHECK(atomic_load(&f->wakes[a][slot]) == 1);
}

static uint64_t latency(Fixture* f, size_t a, uint64_t slot) {
    const uint64_t at = atomic_load(&f->fired_at[a][slot]);
    CHECK(at >= f->armed_at[a][slot] + f->delay[a][slot]); /* never early */
    return at - f->armed_at[a][slot] - f->delay[a][slot];
}

static Fixture* open_fixture(size_t workers) {
    Fixture* f = calloc(1, sizeof(*f));
    CHECK(f);
    f->s = ores_native_actor_scheduler_open_with_wakes(
        ACTORS, 16, workers, on_data, NULL, NULL, on_wake, f);
    CHECK(f->s);
    CHECK(!ores_native_actor_scheduler_arm_wake_timer(f->s, (OresNativeWakeTicket){0}, MS));
    CHECK(ores_native_actor_scheduler_configure_timers(f->s, 4096));
    CHECK(!ores_native_actor_scheduler_configure_timers(f->s, 4096)); /* once */
    for (size_t a = 0; a < ACTORS; ++a) {
        f->actors[a] = ores_native_actor_scheduler_spawn(f->s, a);
        CHECK(f->actors[a].scheduler_domain);
    }
    return f;
}

static void close_fixture(Fixture* f) {
    ores_native_actor_scheduler_retire(f->s);
    CHECK(ores_native_actor_scheduler_drain(f->s));
    CHECK(ores_native_actor_scheduler_try_destroy(f->s));
    free(f);
}

static void test_sleep_from_data_turn(void) {
    Fixture* f = open_fixture(2);
    CHECK(ores_native_actor_scheduler_send(f->s, f->actors[0], 1));
    for (int i = 0; i < 2000 && !atomic_load(&f->sleep_armed); ++i) sleep_ms(1);
    CHECK(atomic_load(&f->sleep_armed));
    await_wake(f, 0, f->sleep_ticket.slot, 2000);
    CHECK(atomic_load(&f->outcome[0][f->sleep_ticket.slot]) == ORES_NATIVE_WAKE_READY);
    CHECK(latency(f, 0, f->sleep_ticket.slot) < 500 * MS);
    CHECK(ores_native_actor_scheduler_timers_fired(f->s) == 1);
    CHECK(ores_native_actor_scheduler_pending_timers(f->s) == 0);
    close_fixture(f);
}

static void test_earlier_arm_wakes_keeper_and_cancel_race(void) {
    Fixture* f = open_fixture(2);
    OresNativeWakeTicket hour = arm(f, 1, 3600ull * 1000 * MS);
    sleep_ms(20); /* an idle carrier is now the keeper, parked for an hour */
    OresNativeWakeTicket soon = arm(f, 2, 25 * MS);
    await_wake(f, 2, soon.slot, 2000);
    CHECK(latency(f, 2, soon.slot) < 500 * MS);
    /* Cancel beats expiry: exactly one CANCELLED outcome. */
    CHECK(ores_native_actor_scheduler_cancel_wake_timer(f->s, hour));
    CHECK(!ores_native_actor_scheduler_cancel_wake_timer(f->s, hour));
    await_wake(f, 1, hour.slot, 2000);
    CHECK(atomic_load(&f->outcome[1][hour.slot]) == ORES_NATIVE_WAKE_CANCELLED);
    /* Expiry beats cancel: a late cancel loses and changes nothing. */
    OresNativeWakeTicket quick = arm(f, 3, 1 * MS);
    await_wake(f, 3, quick.slot, 2000);
    CHECK(!ores_native_actor_scheduler_cancel_wake_timer(f->s, quick));
    CHECK(atomic_load(&f->outcome[3][quick.slot]) == ORES_NATIVE_WAKE_READY);
    CHECK(ores_native_actor_scheduler_pending_timers(f->s) == 0);
    close_fixture(f);
}

static void test_stop_releases_timer_loan(void) {
    Fixture* f = open_fixture(1);
    OresNativeWakeTicket t = arm(f, 4, 3600ull * 1000 * MS);
    CHECK(ores_native_actor_scheduler_outstanding_wake_loans(f->s, f->actors[4]) == 1);
    const uint64_t t0 = now_ns();
    CHECK(ores_native_actor_scheduler_stop_sealed(f->s, f->actors[4]));
    CHECK(ores_native_actor_scheduler_wait_done(f->s, f->actors[4]));
    CHECK(now_ns() - t0 < 1000 * MS); /* the hour-long deadline did not hold STOP */
    CHECK(ores_native_actor_scheduler_outstanding_wake_loans(f->s, f->actors[4]) == 0);
    CHECK(ores_native_actor_scheduler_pending_timers(f->s) == 0);
    CHECK(!ores_native_actor_scheduler_cancel_wake_timer(f->s, t));
    sleep_ms(20);
    CHECK(atomic_load(&f->wakes[4][t.slot]) == 0); /* no guest callback */
    close_fixture(f);
}

static void test_busy_carrier_still_fires(void) {
    /* One carrier, kept busy by back-to-back 3 ms DATA turns: the TIMERS
     * phase runs between turns, so expiry is not starved by load. */
    Fixture* f = open_fixture(1);
    f->busy_spin_ms = 3;
    OresNativeWakeTicket t = arm(f, 5, 20 * MS);
    for (int i = 0; i < 16; ++i) CHECK(ores_native_actor_scheduler_send(f->s, f->actors[6], 2));
    for (int i = 0; i < 16; ++i) CHECK(ores_native_actor_scheduler_send(f->s, f->actors[7], 2));
    await_wake(f, 5, t.slot, 2000);
    CHECK(latency(f, 5, t.slot) < 50 * MS);   /* within ~one DATA turn */
    CHECK(atomic_load(&f->busy_turns) < 32);  /* fired while load remained */
    CHECK(ores_native_actor_scheduler_drain(f->s));
    close_fixture(f);
}

static void test_many_timers(void) {
    Fixture* f = open_fixture(4);
    uint64_t x = 0x7133;
    for (size_t a = 0; a < ACTORS; ++a)
        for (int k = 0; k < CREDITS; ++k) {
            x = x * 6364136223846793005ull + 1442695040888963407ull;
            (void)arm(f, a, (x >> 33) % (60 * MS));
        }
    CHECK(ores_native_actor_scheduler_pending_timers(f->s) <= ACTORS * CREDITS);
    for (int i = 0; i < 3000 && ores_native_actor_scheduler_timers_fired(f->s) < ACTORS * CREDITS; ++i)
        sleep_ms(1);
    CHECK(ores_native_actor_scheduler_timers_fired(f->s) == ACTORS * CREDITS);
    CHECK(ores_native_actor_scheduler_drain(f->s));
    uint64_t worst = 0;
    for (size_t a = 0; a < ACTORS; ++a)
        for (int k = 0; k < CREDITS; ++k) {
            CHECK(atomic_load(&f->wakes[a][k]) == 1);
            CHECK(atomic_load(&f->outcome[a][k]) == ORES_NATIVE_WAKE_READY);
            uint64_t l = latency(f, a, (uint64_t)k);
            if (l > worst) worst = l;
        }
    printf("SCHEDULER_TIMERS_512 worst_late_ms=%.2f\n", (double)worst / 1e6);
    CHECK(worst < 500 * MS);
    close_fixture(f);
}

static void test_retire_with_pending_timers(void) {
    Fixture* f = open_fixture(2);
    for (size_t a = 0; a < 8; ++a) (void)arm(f, a, 3600ull * 1000 * MS);
    CHECK(ores_native_actor_scheduler_pending_timers(f->s) == 8);
    ores_native_actor_scheduler_retire(f->s);
    CHECK(ores_native_actor_scheduler_pending_timers(f->s) == 0);
    CHECK(ores_native_actor_scheduler_drain(f->s));
    CHECK(ores_native_actor_scheduler_try_destroy(f->s));
    free(f);
}

int main(void) {
    test_sleep_from_data_turn();
    test_earlier_arm_wakes_keeper_and_cancel_race();
    test_stop_releases_timer_loan();
    test_busy_carrier_still_fires();
    test_many_timers();
    test_retire_with_pending_timers();
    puts("NATIVE_SCHEDULER_TIMERS_PASS");
    return 0;
}
