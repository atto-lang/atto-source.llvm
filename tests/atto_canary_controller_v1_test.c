/*
 * Atto automatic canary controller v1 - native end-to-end test with compiled
 * .atto images (v1 linked, v2/v3/v4 loaded). Each scenario uses fresh actors.
 * Usage: test <v2.so> <v3.so> <v4.so> <canary-vectors.txt> <canary-held-vectors.txt>
 * With -DATTO_CANARY_GUEST the shared stdlib module, compiled by this backend,
 * is linked too and must agree with the native decision.
 */
#include "oreslang/runtime/AttoActorDeployV1.h"

#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

extern void oreslang_actor_Counter_init(OresActorI64Heap*, uint64_t, uint64_t);
extern int64_t oreslang_actor_Counter_on_message(OresActorI64Heap*, uint64_t, uint64_t, int64_t);
extern const AttoActorCodeAbiV1 atto_actor_Counter_abi_v1;
extern const uint64_t atto_actor_Counter_fields_v1[];
#ifdef ATTO_CANARY_GUEST
extern int64_t canary_decide(int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t);
extern int64_t canary_held_decide(int64_t, int64_t, int64_t, int64_t);
extern int64_t canary_admits(int64_t, int64_t, int64_t, int64_t);
extern int64_t canary_step_valid(int64_t, int64_t);
#endif

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "ATTO_CANARY_FAIL line %d: %s\n", __LINE__, #x); abort(); } } while (0)
#define N 40

static AttoActorImageV1 *v1, *img;
static AttoActorCohortV1* cohort;
static OresSourceActorId ids[N];
static AttoCanaryReportV1 rep;

static void nap(void) { struct timespec t = {0, 200000}; nanosleep(&t, NULL); }
static OresSourceActorMessageReceipt receipt(int i) {
    OresSourceActorMessageReceipt r;
    CHECK(oreslang_source_actor_message_receipt_id(ids[i], &r));
    return r;
}
static AttoDeployMemberV1 member(int i) {
    AttoDeployMemberV1 m;
    CHECK(atto_actor_cohort_member_v1(cohort, (size_t)i, &m) == ATTO_DEPLOY_OK);
    return m;
}
static AttoDeployStatusV1 send_to(int i) { return atto_actor_cohort_try_send_v1(cohort, (size_t)i, 1, NULL); }
/* One accepted, finished turn; returns the reply. */
static int64_t turn(int i) {
    const uint64_t before = receipt(i).processed_callbacks;
    CHECK(send_to(i) == ATTO_DEPLOY_OK);
    for (int k = 0; k < 50000 && receipt(i).processed_callbacks == before; ++k) nap();
    CHECK(receipt(i).processed_callbacks == before + 1);
    return receipt(i).last_success_result;
}
static int first(int on_candidate, int after) {
    for (int i = after + 1; i < N; ++i) if (member(i).on_candidate == on_candidate) return i;
    CHECK(!"no such member");
    return -1;
}
static int nonnegative(OresSourceActorId a, const OresSourceActorMessageReceipt* r, void* ctx) {
    (void)a; (void)ctx;
    return r->last_success_result >= 0;
}
static void crash(int i) {
    CHECK(oreslang_source_actor_test_fail_frame_admission(ids[i]));
    CHECK(send_to(i) == ATTO_DEPLOY_OK);
    for (int k = 0; k < 50000 && !receipt(i).stop_requested; ++k) nap();
    CHECK(receipt(i).stop_requested && receipt(i).failed_messages == 1);
}
static AttoDeployRestartV1 respawn(int i) {   /* already joined */
    AttoDeployRestartV1 r;
    CHECK(atto_actor_cohort_restart_member_v1(cohort, ids[i], &r) == ATTO_DEPLOY_OK);
    ids[i] = r.replacement;
    CHECK(oreslang_source_actor_wait_ready_blocking_id(ids[i]) == ORES_SOURCE_ACTOR_STARTUP_READY);
    return r;
}
static AttoDeployRestartV1 restart(int i) {
    oreslang_source_actor_join_done_id(ids[i]);
    return respawn(i);
}
/* Every actor has already run one turn on v1 when a scenario starts. */
static void open_cohort(const char* path) {
    CHECK(atto_actor_image_static_v1("Counter", &atto_actor_Counter_abi_v1, atto_actor_Counter_fields_v1,
        oreslang_actor_Counter_init, oreslang_actor_Counter_on_message, &v1) == ATTO_DEPLOY_OK);
    CHECK(atto_actor_image_load_v1(path, "Counter", &img) == ATTO_DEPLOY_OK);
    CHECK(atto_actor_cohort_open_v1(v1, UINT64_C(0xA770), N, &cohort) == ATTO_DEPLOY_OK);
    for (int i = 0; i < N; ++i) {
        ids[i] = oreslang_source_actor_spawn_id(oreslang_actor_Counter_init, oreslang_actor_Counter_on_message, 1);
        CHECK(oreslang_source_actor_wait_ready_blocking_id(ids[i]) == ORES_SOURCE_ACTOR_STARTUP_READY);
        CHECK(atto_actor_cohort_add_v1(cohort, ids[i], (uint64_t)i) == ATTO_DEPLOY_OK);
        CHECK(turn(i) == 1);
    }
    CHECK(atto_actor_cohort_stage_v1(cohort, img) == ATTO_DEPLOY_OK);
}
static void close_cohort(void) {
    for (int i = 0; i < N; ++i) {
        if (receipt(i).stop_requested) oreslang_source_actor_join_done_id(ids[i]);
        else oreslang_source_actor_stop_id(ids[i]);
    }
    atto_actor_cohort_close_v1(cohort);
    CHECK(atto_actor_image_retire_v1(img) == ATTO_DEPLOY_OK);   /* no lease leaked */
    CHECK(atto_actor_image_retire_v1(v1) == ATTO_DEPLOY_OK);
}
static AttoCanaryPolicyV1 policy(uint64_t max_failures) {
    return (AttoCanaryPolicyV1){.steps_bps = {1000, 5000, 10000}, .step_count = 3,
        .min_samples = 3, .max_ticks = 10, .max_failures = max_failures, .healthy = nonnegative};
}
static void start(const AttoCanaryPolicyV1* p, uint64_t now) {
    CHECK(atto_actor_cohort_canary_start_v1(cohort, p, now, atto_actor_cohort_epoch_v1(cohort), &rep) == ATTO_DEPLOY_OK);
    CHECK(rep.phase == ATTO_CANARY_RUNNING && rep.on_candidate > 0 && rep.on_candidate < N);
}
static AttoCanaryPhaseV1 tick(uint64_t now) {
    CHECK(atto_actor_cohort_canary_tick_v1(cohort, now, &rep) == ATTO_DEPLOY_OK);
    return rep.phase;
}
static void none_on_candidate(void) { for (int i = 0; i < N; ++i) CHECK(!member(i).on_candidate); }

static void decision_vectors(const char* path) {
    FILE* f = fopen(path, "r");
    char line[256];
    int n = 0;
    CHECK(f);
    while (fgets(line, sizeof line, f)) {
        long long v[8];
        if (line[0] == '#') continue;
        CHECK(sscanf(line, "%lld %lld %lld %lld %lld %lld %lld %lld", v, v+1, v+2, v+3, v+4, v+5, v+6, v+7) == 8);
        CHECK(atto_canary_decide_v1(v[0], v[1], v[2], v[3], v[4], v[5], v[6]) == (AttoCanaryActionV1)v[7]);
#ifdef ATTO_CANARY_GUEST
        CHECK(canary_decide(v[0], v[1], v[2], v[3], v[4], v[5], v[6]) == v[7]);
#endif
        ++n;
    }
    fclose(f);
    CHECK(n == 4608);
#ifdef ATTO_CANARY_GUEST
    for (int b = 0; b < 16; ++b) {
        const int on = b & 1, fenced = !!(b & 2), stopped = !!(b & 4), failed = !!(b & 8);
        CHECK(canary_admits(on, fenced, stopped, failed) == (!stopped && !(on && (fenced || failed))));
    }
    CHECK(canary_step_valid(0, 1) && canary_step_valid(9999, 10000));
    CHECK(!canary_step_valid(0, 0) && !canary_step_valid(5, 5) && !canary_step_valid(9999, 10001) && !canary_step_valid(-1, 5));
    printf("ATTO_CANARY_GUEST_PASS vectors=%d guest_equals_native=1\n", n);
#endif
    printf("ATTO_CANARY_VECTORS_PASS vectors=%d\n", n);
}

static void held_vectors(const char* path) {
    FILE* f = fopen(path, "r");
    char line[256];
    int n = 0;
    CHECK(f);
    while (fgets(line, sizeof line, f)) {
        long long v[5];
        if (line[0] == '#') continue;
        CHECK(sscanf(line, "%lld %lld %lld %lld %lld", v, v+1, v+2, v+3, v+4) == 5);
        CHECK(atto_canary_held_decide_v1((AttoCanaryActionV1)v[0], (int)v[1], v[2], v[3]) == (AttoCanaryActionV1)v[4]);
#ifdef ATTO_CANARY_GUEST
        CHECK(canary_held_decide(v[0], v[1], v[2], v[3]) == v[4]);
#endif
        ++n;
    }
    fclose(f);
    CHECK(n == 48);
    printf("ATTO_CANARY_HELD_VECTORS_PASS vectors=%d\n", n);
}

static AttoDeployStatusV1 release(uint64_t epoch) { return atto_actor_cohort_canary_continue_v1(cohort, epoch, &rep); }
/* Enough good messages for one step; a step has 10 ticks. */
static void pass_step(uint64_t now) {
    const int c = first(1, -1);
    for (int i = 0; i < 3; ++i) turn(c);
    CHECK(tick(now) == ATTO_CANARY_RUNNING && rep.waiting && rep.samples >= 3);
}
/* One of several canaries that a controller moves together. */
static void held_canary(const char* v2, const char* v3) {
    AttoCanaryPolicyV1 p = policy(0);
    p.held = 1;
    open_cohort(v2);
    CHECK(release(atto_actor_cohort_epoch_v1(cohort)) == ATTO_DEPLOY_NO_CANDIDATE);
    start(&p, 0);
    uint64_t epoch = rep.routing_epoch;
    CHECK(tick(1) == ATTO_CANARY_RUNNING && !rep.waiting);
    CHECK(release(epoch) == ATTO_DEPLOY_BUSY);                 /* nothing to release yet */
    pass_step(2);
    CHECK(tick(9) == ATTO_CANARY_RUNNING && rep.step == 0 && rep.waiting && rep.routing_epoch == epoch);
    CHECK(release(epoch + 1) == ATTO_DEPLOY_STALE_EPOCH);
    CHECK(release(epoch) == ATTO_DEPLOY_OK && release(epoch) == ATTO_DEPLOY_OK);
    CHECK(tick(10) == ATTO_CANARY_RUNNING && rep.step == 1 && !rep.waiting); /* released first: the deadline has lost */
    CHECK(release(epoch) == ATTO_DEPLOY_STALE_EPOCH);          /* a late copy does not move the next step */
    pass_step(11);
    CHECK(release(rep.routing_epoch) == ATTO_DEPLOY_OK);
    CHECK(tick(12) == ATTO_CANARY_RUNNING && rep.step == 2);
    pass_step(13);
    CHECK(tick(21) == ATTO_CANARY_RUNNING && rep.waiting);     /* at 100%, and still not promoted */
    epoch = rep.routing_epoch;
    CHECK(release(epoch) == ATTO_DEPLOY_OK && tick(22) == ATTO_CANARY_PROMOTED && !rep.waiting);
    CHECK(release(epoch) == ATTO_DEPLOY_NO_CANDIDATE);
    none_on_candidate();
    close_cohort();

    open_cohort(v2);                                           /* the controller is gone */
    start(&p, 0);
    epoch = rep.routing_epoch;
    pass_step(1);
    CHECK(tick(9) == ATTO_CANARY_RUNNING && tick(10) == ATTO_CANARY_ROLLED_BACK && !rep.waiting && rep.failures == 0);
    CHECK(release(epoch) == ATTO_DEPLOY_NO_CANDIDATE);         /* the deadline came first */
    none_on_candidate();
    for (int i = 0; i < N; ++i) turn(i);
    close_cohort();

    open_cohort(v3);                                           /* a failure after the release */
    p.healthy = NULL;
    start(&p, 0);
    pass_step(1);
    CHECK(release(rep.routing_epoch) == ATTO_DEPLOY_OK);
    crash(first(1, -1));
    CHECK(tick(2) == ATTO_CANARY_ROLLED_BACK && rep.failures == 1);
    none_on_candidate();
    close_cohort();
    printf("ATTO_CANARY_HELD_PASS waits=1 release_beats_deadline=1 no_controller_rolls_back=1 failure_beats_release=1\n");
}

static void healthy_promotes(const char* v2) {
    open_cohort(v2);
    AttoCanaryPolicyV1 bad = policy(0);
    const uint64_t e = atto_actor_cohort_epoch_v1(cohort);
    bad.steps_bps[1] = 1000;
    CHECK(atto_actor_cohort_canary_start_v1(cohort, &bad, 0, e, NULL) == ATTO_DEPLOY_INVALID_ARGUMENT);
    bad = policy(0); bad.step_count = 2;                       /* does not end at 100% */
    CHECK(atto_actor_cohort_canary_start_v1(cohort, &bad, 0, e, NULL) == ATTO_DEPLOY_INVALID_ARGUMENT);
    AttoCanaryPolicyV1 p = policy(0);
    CHECK(atto_actor_cohort_canary_start_v1(cohort, &p, 0, e + 1, NULL) == ATTO_DEPLOY_STALE_EPOCH);
    CHECK(atto_actor_cohort_canary_tick_v1(cohort, 0, NULL) == ATTO_DEPLOY_NO_CANDIDATE);
    p.steps_bps[0] = 1; p.steps_bps[1] = 1000; p.steps_bps[2] = 5000; p.steps_bps[3] = 10000; p.step_count = 4;
    CHECK(atto_actor_cohort_canary_start_v1(cohort, &p, 100, e, &rep) == ATTO_DEPLOY_OK);
    CHECK(rep.on_candidate == 0);                              /* 0.01% routes nobody here ... */
    CHECK(tick(100) == ATTO_CANARY_RUNNING && rep.step == 1 && rep.candidate_bps == 1000); /* ... skipped */
    CHECK(atto_actor_cohort_set_traffic_v1(cohort, 10000, rep.routing_epoch, NULL) == ATTO_DEPLOY_BUSY);
    CHECK(atto_actor_cohort_promote_v1(cohort, rep.routing_epoch, NULL) == ATTO_DEPLOY_BUSY);
    CHECK(atto_actor_cohort_abort_v1(cohort, rep.routing_epoch, NULL) == ATTO_DEPLOY_BUSY);
    CHECK(atto_actor_cohort_canary_tick_v1(cohort, 99, NULL) == ATTO_DEPLOY_INVALID_ARGUMENT);
    turn(first(0, -1)); turn(first(0, -1)); turn(first(0, -1));
    CHECK(tick(101) == ATTO_CANARY_RUNNING && rep.step == 1 && rep.samples == 0); /* old image's turns never count */
    for (uint32_t step = 1; step < 4; ++step) {
        const int c = first(1, -1);
        turn(c); turn(c);
        CHECK(tick(101 + step) == ATTO_CANARY_RUNNING && rep.step == step && rep.samples == 2);
        turn(c);
        CHECK(tick(101 + step) == (step == 3 ? ATTO_CANARY_PROMOTED : ATTO_CANARY_RUNNING));
    }
    none_on_candidate();
    for (int i = 0; i < N; ++i) { const int64_t was = receipt(i).last_success_result; CHECK(turn(i) == was + 2); }
    CHECK(tick(999) == ATTO_CANARY_PROMOTED && rep.failures == 0);
    close_cohort();
    printf("ATTO_CANARY_PROMOTE_PASS steps=4 empty_step_skipped=1 old_image_turns_ignored=1 manual_routing_busy=1\n");
}

static void bad_reply_rolls_back(const char* v3) {
    open_cohort(v3);
    const AttoCanaryPolicyV1 p = policy(0);
    start(&p, 0);
    const int a = first(1, -1), b = first(1, a), s = first(0, -1);
    CHECK(turn(a) == -2);                                      /* v3 keeps the write, replies badly */
    CHECK(send_to(a) == ATTO_DEPLOY_NO_ELIGIBLE_ROUTE);        /* before any tick */
    CHECK(send_to(b) == ATTO_DEPLOY_NO_ELIGIBLE_ROUTE);        /* whole candidate fenced */
    CHECK(turn(s) == 2);                                       /* stable keeps serving */
    CHECK(tick(1) == ATTO_CANARY_ROLLED_BACK && rep.failures == 1 && rep.candidate_bps == 0);
    none_on_candidate();
    CHECK(turn(a) == 3);                                       /* v1 again, v3's write kept */
    CHECK(turn(b) == 2);
    CHECK(tick(2) == ATTO_CANARY_ROLLED_BACK);
    /* The same cohort can take another candidate: the fence does not linger. */
    CHECK(atto_actor_cohort_stage_v1(cohort, img) == ATTO_DEPLOY_OK);
    start(&p, 5);
    CHECK(send_to(b) == ATTO_DEPLOY_OK);
    CHECK(atto_actor_cohort_canary_cancel_v1(cohort, &rep) == ATTO_DEPLOY_OK && rep.phase == ATTO_CANARY_ROLLED_BACK);
    for (int i = 0; i < N; ++i) turn(i);
    close_cohort();
    printf("ATTO_CANARY_BAD_REPLY_PASS fenced_before_tick=1 writes_kept=1 cancel=1\n");
}

static void crash_rolls_back(const char* v2) {
    open_cohort(v2);
    const AttoCanaryPolicyV1 p = policy(0);
    start(&p, 0);
    const size_t canaries = rep.on_candidate;
    const int a = first(1, -1), b = first(1, a);
    CHECK(turn(b) == 3);
    crash(a);
    CHECK(send_to(a) == ATTO_DEPLOY_NO_ELIGIBLE_ROUTE && send_to(b) == ATTO_DEPLOY_NO_ELIGIBLE_ROUTE);
    CHECK(tick(1) == ATTO_CANARY_ROLLED_BACK && rep.failures == 1); /* not blocked by the crashed member */
    none_on_candidate();
    CHECK(turn(b) == 4);                                       /* back on v1: +1, not +2 */
    CHECK(send_to(a) == ATTO_DEPLOY_NO_ELIGIBLE_ROUTE);
    const AttoDeployRestartV1 r = restart(a);
    CHECK(!r.on_candidate && r.image_id == atto_actor_image_id_v1(v1));
    CHECK(turn(a) == 1 && turn(a) == 2);
    for (int i = 0; i < N; ++i) turn(i);
    close_cohort();
    printf("ATTO_CANARY_CRASH_PASS canaries=%zu rolled_back=all restart_on_stable=1\n", canaries);
}

static void tolerance_and_restart(const char* v2) {
    open_cohort(v2);
    const AttoCanaryPolicyV1 p = policy(1);
    start(&p, 0);
    const int a = first(1, -1), b = first(1, a);
    crash(a);
    CHECK(tick(1) == ATTO_CANARY_RUNNING && rep.failures == 1);
    CHECK(send_to(b) == ATTO_DEPLOY_OK);                       /* one failure is tolerated */
    CHECK(restart(a).on_candidate);
    CHECK(tick(2) == ATTO_CANARY_RUNNING && rep.failures == 1); /* restart is not a second failure */
    CHECK(turn(a) == 2);
    /* A candidate that vanishes with no recorded crash is a failure too. */
    oreslang_source_actor_request_stop_id(ids[b]);
    (void)restart(b);
    CHECK(tick(3) == ATTO_CANARY_ROLLED_BACK && rep.failures == 2);
    for (int i = 0; i < N; ++i) turn(i);
    close_cohort();
    printf("ATTO_CANARY_TOLERANCE_PASS tolerated=1 restart_not_double_counted=1 unexplained_loss_counted=1\n");
}

/* An actor that crashed on v1 before the rollout says nothing about v2: not
 * its crash, and not the turns it completed on v1. */
static void dead_before_rollout(const char* v2, int joined) {
    open_cohort(v2);
    const AttoCanaryPolicyV1 p = policy(0);
    int a = -1;                                                /* lowest bucket: in the first step */
    for (int i = 0; i < N; ++i) if (a < 0 || member(i).bucket < member(a).bucket) a = i;
    for (int k = 0; k < 5; ++k) turn(a);
    crash(a);
    if (joined) oreslang_source_actor_join_done_id(ids[a]);
    start(&p, 0);
    CHECK(member(a).on_candidate);
    CHECK(tick(1) == ATTO_CANARY_RUNNING && rep.step == 0 && rep.failures == 0 && rep.samples == 0);
    const int b = first(1, -1) == a ? first(1, a) : first(1, -1);
    CHECK(turn(b) == 3);
    CHECK(tick(2) == ATTO_CANARY_RUNNING && rep.samples == 1 && rep.failures == 0);
    CHECK((joined ? respawn(a) : restart(a)).on_candidate && turn(a) == 2); /* fresh, on v2 */
    CHECK(tick(3) == ATTO_CANARY_RUNNING && rep.step == 0 && rep.samples == 2 && rep.failures == 0);
    crash(a);                                                  /* now it is v2's crash */
    CHECK(tick(4) == ATTO_CANARY_ROLLED_BACK && rep.failures == 1);
    (void)restart(a);
    for (int i = 0; i < N; ++i) turn(i);
    close_cohort();
    printf("ATTO_CANARY_DEAD_BEFORE_ROLLOUT_PASS joined=%d blamed=0 old_turns_counted=0\n", joined);
}

static void silence_rolls_back(const char* v2) {
    open_cohort(v2);
    const AttoCanaryPolicyV1 p = policy(0);
    start(&p, 50);
    CHECK(tick(59) == ATTO_CANARY_RUNNING && rep.samples == 0);
    CHECK(tick(60) == ATTO_CANARY_ROLLED_BACK && rep.failures == 0);
    for (int i = 0; i < N; ++i) CHECK(turn(i) == 2);
    close_cohort();
    printf("ATTO_CANARY_SILENCE_PASS deadline=10\n");
}

static void schema_change(const char* v4, int healthy) {
    open_cohort(v4);
    AttoCanaryPolicyV1 p = policy(0);
    const uint64_t e = atto_actor_cohort_epoch_v1(cohort);
    CHECK(atto_actor_cohort_canary_start_v1(cohort, &p, 0, e, NULL) == ATTO_DEPLOY_ROLLBACK_UNAVAILABLE);
    p.steps_bps[0] = 10000; p.step_count = 1;
    CHECK(atto_actor_cohort_canary_start_v1(cohort, &p, 0, e, &rep) == ATTO_DEPLOY_OK && rep.on_candidate == N);
    for (int i = 0; i < N - 1; ++i) CHECK(turn(i) == 2001);
    CHECK(tick(1) == ATTO_CANARY_RUNNING);                     /* one actor has not migrated */
    if (healthy) {
        CHECK(turn(N - 1) == 2001);
        CHECK(tick(2) == ATTO_CANARY_PROMOTED);
        for (int i = 0; i < N; ++i) CHECK(turn(i) == 3002);
    } else {
        crash(3);
        CHECK(atto_actor_cohort_canary_tick_v1(cohort, 2, &rep) == ATTO_DEPLOY_ROLLBACK_UNAVAILABLE);
        CHECK(rep.phase == ATTO_CANARY_HALTED && rep.fenced && rep.on_candidate == N);
        for (int i = 0; i < N; ++i) CHECK(send_to(i) == ATTO_DEPLOY_NO_ELIGIBLE_ROUTE);
        /* The operator accepts the new schema: forward is the only way out. */
        CHECK(atto_actor_cohort_promote_v1(cohort, rep.routing_epoch, NULL) == ATTO_DEPLOY_OK);
        CHECK(restart(3).image_id == atto_actor_image_id_v1(img));
        CHECK(turn(3) == 1001 && turn(4) == 3002);
    }
    close_cohort();
    printf("ATTO_CANARY_SCHEMA_PASS healthy=%d %s\n", healthy, healthy ? "waited_for_all=1" : "halted=1 operator_promote=1");
}

/* Senders race the controller across a rollback. Both images add 1 per
 * message, so each actor's total must equal its accepted messages. */
static atomic_int done;
static atomic_uint_fast64_t accepted[N], refused;
static void* sender(void* arg) {
    unsigned x = (unsigned)(uintptr_t)arg * 2654435761u + 1;
    while (!atomic_load(&done)) {
        x = x * 1103515245u + 12345u;
        const int i = (int)((x >> 16) % N);
        const AttoDeployStatusV1 st = send_to(i);
        if (st == ATTO_DEPLOY_OK) atomic_fetch_add(&accepted[i], 1);
        else if (st == ATTO_DEPLOY_NO_ELIGIBLE_ROUTE) atomic_fetch_add(&refused, 1);
        else CHECK(st == ATTO_DEPLOY_BUSY);
    }
    return NULL;
}
static void concurrent_rollback(const char* v3) {
    open_cohort(v3);
    AttoCanaryPolicyV1 p = policy(0);
    p.max_ticks = 1000000;
    pthread_t t[4];
    for (int i = 0; i < 4; ++i) CHECK(!pthread_create(&t[i], NULL, sender, (void*)(uintptr_t)(i + 1)));
    for (int k = 0; k < 20; ++k) nap();
    start(&p, 0);
    uint64_t now = 0;
    while (tick(++now) == ATTO_CANARY_RUNNING) nap();
    CHECK(rep.phase == ATTO_CANARY_ROLLED_BACK && rep.failures >= 1 && rep.step == 0);
    for (int k = 0; k < 20; ++k) nap();
    atomic_store(&done, 1);
    for (int i = 0; i < 4; ++i) pthread_join(t[i], NULL);
    uint64_t total = 0;
    for (int i = 0; i < N; ++i) {
        const uint64_t n = atomic_load(&accepted[i]) + 1;      /* + the opening turn */
        for (int k = 0; k < 50000 && receipt(i).processed_callbacks < n; ++k) nap();
        CHECK(turn(i) == (int64_t)n + 1);
        total += n;
    }
    close_cohort();
    printf("ATTO_CANARY_CONCURRENT_PASS senders=4 accepted=%" PRIu64 " refused=%" PRIu64 " lost_writes=0\n",
           total, (uint64_t)atomic_load(&refused));
}

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    CHECK(argc == 6);
    decision_vectors(argv[4]);
    held_vectors(argv[5]);
    held_canary(argv[1], argv[2]);
    healthy_promotes(argv[1]);
    bad_reply_rolls_back(argv[2]);
    crash_rolls_back(argv[1]);
    tolerance_and_restart(argv[1]);
    dead_before_rollout(argv[1], 0);
    dead_before_rollout(argv[1], 1);
    silence_rolls_back(argv[1]);
    schema_change(argv[3], 1);
    schema_change(argv[3], 0);
    concurrent_rollback(argv[2]);
    puts("ATTO_CANARY_CONTROLLER_V1_PASS scenarios=11");
    return 0;
}
