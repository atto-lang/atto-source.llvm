/*
 * Atto actor hot deploy v1 — native LLVM end-to-end test.
 *
 * Real compiler output only: v1 Counter IR is linked into this host; v2, v3
 * and v4 are independently compiled shared objects loaded at runtime. One OS
 * process throughout. Checks:
 *   - keyed canary: exactly { bucket(key) < bps } members run the candidate;
 *   - stable actor IDs, same PID, state continuity across v1 -> v2 -> v1;
 *   - mail admitted before publication runs on the image current at its turn;
 *   - stale routing epoch rejected; schema change refused at staging;
 *   - a canary DATA frame fault self-seals one child; its root supervisor
 *     receives one PANIC after join, and restart follows keyed routing;
 *   - unhealthy candidate detected, traffic rolled back, acknowledged write kept;
 *   - image retirement is BUSY while any actor still leases it, then unloads;
 *   - portable bucket vectors (shared with other Atto backends).
 * Usage: test <v2.so> <v3.so> <v4.so> <v5.so> <v7.so> <bucket-vectors.txt>
 */
#define _POSIX_C_SOURCE 200809L
#include "oreslang/runtime/AttoActorDeployV1.h"
#include "oreslang/runtime/SourceActorBootstrap.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/types.h>
#include <unistd.h>

extern void oreslang_actor_Counter_init(OresActorI64Heap*, uint64_t, uint64_t);
extern int64_t oreslang_actor_Counter_on_message(OresActorI64Heap*, uint64_t, uint64_t, int64_t);
extern const AttoActorCodeAbiV1 atto_actor_Counter_abi_v1;
extern const uint64_t atto_actor_Counter_fields_v1[];

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "ATTO_HOT_DEPLOY_FAIL line %d: %s\n", __LINE__, #x); abort(); } } while (0)
#define N 48
#define SALT UINT64_C(0xA770DE9107)
static uint64_t affinity_key(int i) { return i == 0 ? UINT64_C(78) : (uint64_t)i * 7919u + 11u; }

static OresSourceActorId ids[N];
static int64_t expected_total[N];

static void pause_ms(void) { struct timespec t = {0, 1000000}; nanosleep(&t, NULL); }

static OresSourceActorMessageReceipt receipt(OresSourceActorId id) {
    OresSourceActorMessageReceipt r;
    CHECK(oreslang_source_actor_message_receipt_id(id, &r));
    return r;
}

static void wait_processed(OresSourceActorId id, uint64_t n) {
    for (int i = 0; i < 10000 && receipt(id).processed_callbacks < n; ++i) pause_ms();
    CHECK(receipt(id).processed_callbacks == n);
}

/* Send `amount` to every actor, wait for the turn, check result against the
 * image each member is expected to run (2x for "doubling" members). */
static uint64_t sent[N];      /* per incarnation */
static int restarted[N];
static void round_trip(AttoActorCohortV1* cohort, int doubling_on_candidate, int stable_doubles,
                       int negate_on_candidate) {
    for (int i = 0; i < N; ++i) ++sent[i];
    for (int i = 0; i < N; ++i) CHECK(oreslang_source_actor_try_send_id(ids[i], 1));
    for (int i = 0; i < N; ++i) {
        AttoDeployMemberV1 m;
        CHECK(atto_actor_cohort_member_v1(cohort, (size_t)i, &m) == ATTO_DEPLOY_OK && m.actor == ids[i]);
        wait_processed(ids[i], sent[i]);
        const int doubles = m.on_candidate ? doubling_on_candidate : stable_doubles;
        expected_total[i] += doubles ? 2 : 1;
        const int64_t want = (m.on_candidate && negate_on_candidate) ? -expected_total[i] : expected_total[i];
        const OresSourceActorMessageReceipt r = receipt(ids[i]);
        if (r.last_success_result != want)
            fprintf(stderr, "member %d cand=%d got=%" PRId64 " want=%" PRId64 "\n",
                    i, m.on_candidate, r.last_success_result, want);
        CHECK(r.last_success_result == want);
        uint64_t published = 0, adopted = 0;
        CHECK(atto_source_actor_code_generation_v1(ids[i], &published, &adopted));
        CHECK(published == m.code_generation && adopted == published);
    }
}

/* The host requests restart after the old incarnation physically retires. */
static AttoDeployRestartV1 restart_retired_member(AttoActorCohortV1* cohort, int i) {
    AttoDeployRestartV1 r;
    CHECK(!oreslang_source_actor_try_send_id(ids[i], 1));
    CHECK(atto_actor_cohort_restart_member_v1(cohort, ids[i], &r) == ATTO_DEPLOY_OK);
    CHECK(r.failed == ids[i] && r.replacement > ids[i]);
    CHECK(oreslang_source_actor_wait_ready_blocking_id(r.replacement) == ORES_SOURCE_ACTOR_STARTUP_READY);
    CHECK(atto_actor_cohort_restart_member_v1(cohort, ids[i], &r) == ATTO_DEPLOY_BAD_MEMBER); /* rebound */
    ids[i] = r.replacement;
    sent[i] = 0;
    expected_total[i] = 0;          /* restart = new incarnation, fresh heap */
    restarted[i] = 1;
    return r;
}

static AttoDeployRestartV1 supervisor_restart(AttoActorCohortV1* cohort, int i) {
    AttoDeployRestartV1 ignored;
    CHECK(atto_actor_cohort_restart_member_v1(cohort, ids[i], &ignored) == ATTO_DEPLOY_BUSY);
    oreslang_source_actor_stop_id(ids[i]);
    return restart_retired_member(cohort, i);
}

/* Preimage of an atto-cbc21 v1 old-heap digest, for independent recomputation
 * by the gate script (one line per digest, keyed by hu=). */
static void print_digest_preimage(const char* hu, const char* digest_hex, uint64_t fp,
                                  const int64_t* fields, uint64_t count) {
    printf("ATTO_HEAP_DIGEST_PREIMAGE hu=%s digest=%s hex=", hu, digest_hex);
    for (const char* p = "atto-cbc21-heap-digest:v1"; *p; ++p) printf("%02x", (unsigned char)*p);
    printf("00");
    for (int b = 0; b < 8; ++b) printf("%02x", (unsigned)((fp >> (8 * b)) & 0xff));
    for (int b = 0; b < 4; ++b) printf("%02x", (unsigned)((count >> (8 * b)) & 0xff));
    for (uint64_t f = 0; f < count; ++f)
        for (int b = 0; b < 8; ++b) printf("%02x", (unsigned)(((uint64_t)fields[f] >> (8 * b)) & 0xff));
    printf("\n");
}

/* A migrate function that always declines (HU07). */
static int declining_migrate(void* ctx, const int64_t* old_fields, uint64_t old_count,
                             int64_t* new_fields, uint64_t new_count) {
    (void)ctx; (void)old_fields; (void)old_count; (void)new_fields; (void)new_count;
    return 1;
}

static int nonnegative(OresSourceActorId actor, const OresSourceActorMessageReceipt* r, void* ctx) {
    (void)actor; (void)ctx;
    return r->last_success_result >= 0;
}

static size_t expect_assignment(AttoActorCohortV1* c, uint32_t bps) {
    size_t on = 0;
    for (int i = 0; i < N; ++i) {
        AttoDeployMemberV1 m;
        CHECK(atto_actor_cohort_member_v1(c, (size_t)i, &m) == ATTO_DEPLOY_OK);
        CHECK(m.bucket == atto_deploy_bucket_v1(SALT, affinity_key(i)));
        CHECK(m.on_candidate == (m.bucket < bps));
        on += (size_t)m.on_candidate;
    }
    return on;
}

static void check_bucket_vectors(const char* path) {
    FILE* f = fopen(path, "r");
    CHECK(f);
    char line[256];
    int vectors = 0;
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#' || line[0] == '\n') continue;
        unsigned long long salt, key; unsigned bucket;
        CHECK(sscanf(line, "%llx %llx %u", &salt, &key, &bucket) == 3);
        CHECK(atto_deploy_bucket_v1(salt, key) == bucket);
        ++vectors;
    }
    fclose(f);
    CHECK(vectors >= 16);
    /* 1% of 100000 sequential keys must land on the candidate (+-10%). */
    unsigned hit = 0;
    for (uint64_t k = 0; k < 100000; ++k) hit += atto_deploy_bucket_v1(SALT, k) < 100;
    CHECK(hit >= 900 && hit <= 1100);
    printf("ATTO_DEPLOY_BUCKET_VECTORS_PASS vectors=%d one_percent_of_100000=%u\n", vectors, hit);
}

static void check_key_vectors(const char* path) {
    FILE* f = fopen(path, "r");
    CHECK(f);
    char line[1024], kind[8], value[512];
    int vectors = 0;
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#' || line[0] == '\n') continue;
        unsigned long long key; unsigned bucket;
        CHECK(sscanf(line, "%7s %511s %llx %u", kind, value, &key, &bucket) == 4);
        uint64_t got;
        if (strcmp(kind, "int") == 0) got = (uint64_t)strtoll(value, NULL, 10);
        else {
            char text[256];
            size_t bytes = strcmp(value, "-") == 0 ? 0 : strlen(value) / 2;
            for (size_t i = 0; i < bytes; ++i) {
                unsigned byte;
                CHECK(sscanf(value + 2 * i, "%2x", &byte) == 1);
                text[i] = (char)byte;
            }
            got = atto_deploy_text_key_v1(bytes ? text : NULL, bytes);
        }
        CHECK(got == key);
        CHECK(atto_deploy_bucket_v1(UINT64_C(0xa770de9107), got) == bucket);
        ++vectors;
    }
    fclose(f);
    CHECK(vectors >= 24);
    printf("ATTO_DEPLOY_KEY_VECTORS_PASS vectors=%d\n", vectors);
}

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    CHECK(argc == 8);
    check_bucket_vectors(argv[6]);
    check_key_vectors(argv[7]);
    const pid_t pid = getpid();

    AttoActorImageV1 *v1 = NULL, *v2 = NULL, *v3 = NULL, *v4 = NULL, *v5 = NULL, *v7 = NULL;
    CHECK(atto_actor_image_static_v1("Counter", &atto_actor_Counter_abi_v1, atto_actor_Counter_fields_v1,
        oreslang_actor_Counter_init, oreslang_actor_Counter_on_message, &v1) == ATTO_DEPLOY_OK);
    CHECK(atto_actor_image_load_v1(argv[1], "Counter", &v2) == ATTO_DEPLOY_OK);
    CHECK(atto_actor_image_load_v1(argv[2], "Counter", &v3) == ATTO_DEPLOY_OK);
    CHECK(atto_actor_image_load_v1(argv[3], "Counter", &v4) == ATTO_DEPLOY_OK);
    CHECK(atto_actor_image_load_v1(argv[4], "Counter", &v5) == ATTO_DEPLOY_OK);
    CHECK(atto_actor_image_load_v1(argv[5], "Counter", &v7) == ATTO_DEPLOY_OK);
    CHECK(atto_actor_image_abi_v1(v4)->state_schema_id != atto_actor_Counter_abi_v1.state_schema_id);
    CHECK(atto_actor_image_handler_v1(v2) != oreslang_actor_Counter_on_message);
    AttoActorImageV1* bogus = NULL;
    CHECK(atto_actor_image_load_v1("/nonexistent/atto.so", "Counter", &bogus) == ATTO_DEPLOY_INVALID_ARTIFACT);
    AttoActorImageV1* missing = NULL;
    CHECK(atto_actor_image_load_v1(argv[1], "NoSuchActor", &missing) == ATTO_DEPLOY_INVALID_ARTIFACT);

    AttoActorCohortV1* cohort = NULL;
    CHECK(atto_actor_cohort_open_v1(v1, SALT, N, &cohort) == ATTO_DEPLOY_OK);
    for (int i = 0; i < N; ++i) {
        ids[i] = oreslang_source_actor_spawn_id(oreslang_actor_Counter_init, oreslang_actor_Counter_on_message, 1);
        CHECK(ids[i] && oreslang_source_actor_wait_ready_blocking_id(ids[i]) == ORES_SOURCE_ACTOR_STARTUP_READY);
        CHECK(atto_actor_cohort_add_v1(cohort, ids[i], affinity_key(i)) == ATTO_DEPLOY_OK);
    }
    OresSourceActorId original[N];
    memcpy(original, ids, sizeof ids);

    round_trip(cohort, 0, 0, 0);                     /* everyone on v1: total = 1 */

    /* Non-derivable schema changes are refused before any routing change:
     * a renamed field (never inferred) and a new field with a non-constant
     * initializer. */
    CHECK(atto_actor_cohort_stage_v1(cohort, v5) == ATTO_DEPLOY_INCOMPATIBLE);
    CHECK(atto_actor_cohort_stage_v1(cohort, v7) == ATTO_DEPLOY_INCOMPATIBLE);
    CHECK(atto_actor_cohort_epoch_v1(cohort) == 1);
    CHECK(atto_actor_image_retire_v1(v5) == ATTO_DEPLOY_OK);
    CHECK(atto_actor_image_retire_v1(v7) == ATTO_DEPLOY_OK);
    printf("ATTO_DEPLOY_SCHEMA_GATE_PASS refused=renamed,nonconstant routing_epoch=%" PRIu64 "\n",
           atto_actor_cohort_epoch_v1(cohort));

    /* Canary 10% (1000 bps) of keys to v2. */
    CHECK(atto_actor_cohort_stage_v1(cohort, v2) == ATTO_DEPLOY_OK);
    AttoDeployRoutingReceiptV1 rr;
    uint64_t epoch = atto_actor_cohort_epoch_v1(cohort);
    /* The 1% policy must execute actual candidate handlers, not merely count buckets. */
    CHECK(atto_actor_cohort_set_traffic_v1(cohort, 100, epoch, &rr) == ATTO_DEPLOY_OK);
    CHECK(rr.routing_epoch == epoch + 1);
    const size_t one_percent = expect_assignment(cohort, 100);
    CHECK(one_percent > 0 && one_percent < N && rr.on_candidate == one_percent);
    epoch = rr.routing_epoch;
    round_trip(cohort, 1, 0, 0);
    printf("ATTO_DEPLOY_ONE_PERCENT_GUEST_PASS members=%d candidate=%zu bps=100\n", N, one_percent);
    CHECK(atto_actor_cohort_set_traffic_v1(cohort, 1000, epoch, &rr) == ATTO_DEPLOY_OK);
    CHECK(rr.routing_epoch == epoch + 1);
    const size_t canary = expect_assignment(cohort, 1000);
    CHECK(canary > 0 && canary < N && rr.on_candidate == canary && rr.moved_to_candidate == canary - one_percent);
    CHECK(atto_actor_cohort_set_traffic_v1(cohort, 2000, epoch, &rr) == ATTO_DEPLOY_STALE_EPOCH);
    epoch = rr.routing_epoch;
    round_trip(cohort, 1, 0, 0);
    AttoDeployHealthReportV1 health;
    CHECK(atto_actor_cohort_health_v1(cohort, nonnegative, NULL, &health) == ATTO_DEPLOY_OK);
    CHECK(health.candidate_members == canary && health.candidate_unhealthy == 0 && health.stable_unhealthy == 0);
    printf("ATTO_DEPLOY_CANARY_PASS pid=%d members=%d candidate=%zu bps=1000 epoch=%" PRIu64 "\n",
           (int)pid, N, canary, epoch);

    /* Supervisor seam during the canary: a restarted candidate member must
     * come back on v2 (leased), a restarted stable member on v1. */
    int cand_i = -1, stable_i = -1;
    for (int i = 0; i < N; ++i) {
        AttoDeployMemberV1 m;
        CHECK(atto_actor_cohort_member_v1(cohort, (size_t)i, &m) == ATTO_DEPLOY_OK);
        if (m.on_candidate && cand_i < 0) cand_i = i;
        if (!m.on_candidate && stable_i < 0) stable_i = i;
    }
    CHECK(cand_i >= 0 && stable_i >= 0);
    const uint64_t v2_leases_before = atto_actor_image_leases_v1(v2);
    /* Inject failure at the runtime frame boundary of the canary's next
     * DATA turn. The candidate has already run its compiled handler. */
    const OresSourceActorId failing = ids[cand_i], sibling = ids[stable_i];
    const OresSourceActorMessageReceipt before = receipt(failing);
    CHECK(oreslang_source_actor_test_panic_notices() == 0);
    CHECK(oreslang_source_actor_test_fail_frame_admission(failing));
    CHECK(oreslang_source_actor_try_send_id(failing, 1));
    for (int i = 0; i < 10000 && !receipt(failing).stop_requested; ++i) pause_ms();
    const OresSourceActorMessageReceipt failed = receipt(failing);
    CHECK(failed.stop_requested && failed.processed_callbacks == before.processed_callbacks + 1);
    CHECK(failed.failed_messages == 1 && failed.failure_code == ORES_SOURCE_ACTOR_FAILURE_FRAME);
    CHECK(failed.successful_messages == before.successful_messages);
    CHECK(failed.last_success_result == before.last_success_result);
    CHECK(atto_actor_cohort_health_v1(cohort, nonnegative, NULL, &health) == ATTO_DEPLOY_OK);
    CHECK(health.candidate_unhealthy == 1 && health.stable_unhealthy == 0);

    AttoDeployRestartV1 early;
    CHECK(atto_actor_cohort_restart_member_v1(cohort, failing, &early) == ATTO_DEPLOY_BUSY);
    CHECK(atto_actor_image_leases_v1(v2) == v2_leases_before);
    CHECK(oreslang_source_actor_try_send_id(sibling, 1));
    wait_processed(sibling, ++sent[stable_i]);
    CHECK(receipt(sibling).last_success_result == ++expected_total[stable_i]);
    CHECK(oreslang_source_actor_test_panic_notices() == 0);
    oreslang_source_actor_join_done_id(failing);
    for (int i = 0; i < 10000 && !oreslang_source_actor_test_panic_notices(); ++i) pause_ms();
    CHECK(oreslang_source_actor_test_panic_notices() == 1);
    CHECK(oreslang_source_actor_test_last_panic_code() == ORES_SOURCE_ACTOR_FAILURE_FRAME);
    CHECK(atto_actor_image_leases_v1(v2) == v2_leases_before - 1);
    CHECK(!oreslang_source_actor_test_fail_frame_admission(failing));

    const AttoDeployRestartV1 rc = restart_retired_member(cohort, cand_i);
    const AttoDeployRestartV1 rs = supervisor_restart(cohort, stable_i);
    CHECK(rc.on_candidate && rc.image_id == atto_actor_image_id_v1(v2));
    CHECK(!rs.on_candidate && rs.image_id == atto_actor_image_id_v1(v1));
    CHECK(atto_actor_image_leases_v1(v2) == v2_leases_before); /* old lease released, new one held */
    round_trip(cohort, 1, 0, 0);    /* restarted candidate doubles from 0, restarted stable adds 1 */
    CHECK(receipt(ids[cand_i]).last_success_result == 2 && receipt(ids[stable_i]).last_success_result == 1);
    CHECK(oreslang_source_actor_test_panic_notices() == 1);
    printf("ATTO_DEPLOY_CANARY_PANIC_PASS notices=1 sibling_served=1 stale_restart_rejected=1\n");
    printf("ATTO_DEPLOY_SUPERVISOR_RESTART_PASS candidate_member=%d->v2 stable_member=%d->v1 epoch=%" PRIu64 "\n",
           cand_i, stable_i, epoch);

    /* Full rollout, promote v2 to stable. v1 is static; retire just drops the struct. */
    CHECK(atto_actor_cohort_set_traffic_v1(cohort, ATTO_DEPLOY_BPS_TOTAL, epoch, &rr) == ATTO_DEPLOY_OK);
    epoch = rr.routing_epoch;
    CHECK(rr.on_candidate == N && rr.moved_to_candidate == N - canary);
    round_trip(cohort, 1, 0, 0);
    CHECK(atto_actor_cohort_promote_v1(cohort, epoch, &epoch) == ATTO_DEPLOY_OK);
    CHECK(atto_actor_image_retire_v1(v1) == ATTO_DEPLOY_OK);
    round_trip(cohort, 0, 1, 0);                     /* stable is v2 now */
    printf("ATTO_DEPLOY_PROMOTE_PASS stable=v2 v2_leases=%" PRIu64 "\n", atto_actor_image_leases_v1(v2));
    CHECK(atto_actor_image_leases_v1(v2) == N);
    CHECK(atto_actor_image_retire_v1(v2) == ATTO_DEPLOY_BUSY);

    /* Unhealthy candidate: canary 25%, detect, automatic traffic rollback. */
    CHECK(atto_actor_cohort_stage_v1(cohort, v3) == ATTO_DEPLOY_OK);
    CHECK(atto_actor_cohort_set_traffic_v1(cohort, 2500, epoch, &rr) == ATTO_DEPLOY_OK);
    epoch = rr.routing_epoch;
    const size_t bad = expect_assignment(cohort, 2500);
    CHECK(bad > 0 && bad < N);
    /* v3 increments by 1 and reports -total. */
    for (int i = 0; i < N; ++i) ++sent[i];
    for (int i = 0; i < N; ++i) CHECK(oreslang_source_actor_try_send_id(ids[i], 1));
    for (int i = 0; i < N; ++i) {
        AttoDeployMemberV1 m;
        CHECK(atto_actor_cohort_member_v1(cohort, (size_t)i, &m) == ATTO_DEPLOY_OK);
        wait_processed(ids[i], sent[i]);
        expected_total[i] += m.on_candidate ? 1 : 2;
        CHECK(receipt(ids[i]).last_success_result == (m.on_candidate ? -expected_total[i] : expected_total[i]));
    }
    CHECK(atto_actor_cohort_health_v1(cohort, nonnegative, NULL, &health) == ATTO_DEPLOY_OK);
    CHECK(health.candidate_members == bad && health.candidate_unhealthy == bad && health.stable_unhealthy == 0);
    CHECK(atto_actor_cohort_set_traffic_v1(cohort, 0, epoch, &rr) == ATTO_DEPLOY_OK);
    epoch = rr.routing_epoch;
    CHECK(rr.on_candidate == 0 && rr.moved_to_stable == bad);
    /* Routes are pending until each actor's next turn: v3 is still leased. */
    CHECK(atto_actor_image_leases_v1(v3) == bad);
    CHECK(atto_actor_cohort_abort_v1(cohort, epoch, &epoch) == ATTO_DEPLOY_OK);
    CHECK(atto_actor_image_retire_v1(v3) == ATTO_DEPLOY_BUSY);
    round_trip(cohort, 0, 1, 0);                     /* back on v2, v3's writes kept */
    CHECK(atto_actor_image_leases_v1(v3) == 0);
    CHECK(atto_actor_image_retire_v1(v3) == ATTO_DEPLOY_OK);
    printf("ATTO_DEPLOY_ROLLBACK_PASS unhealthy=%zu rolled_back=%zu acknowledged_writes_kept=1 v3_unloaded=1\n",
           bad, bad);

    /* Supervisor seam after rollback: a member that ran the bad candidate,
     * restarted now, reconnects to the rolled-back stable image (v2). */
    int was_bad = -1;
    for (int i = 0; i < N && was_bad < 0; ++i) {
        AttoDeployMemberV1 m;
        CHECK(atto_actor_cohort_member_v1(cohort, (size_t)i, &m) == ATTO_DEPLOY_OK);
        if (m.bucket < 2500 && !restarted[i]) was_bad = i;
    }
    CHECK(was_bad >= 0);
    const AttoDeployRestartV1 rb = supervisor_restart(cohort, was_bad);
    CHECK(!rb.on_candidate && rb.image_id == atto_actor_image_id_v1(v2));
    round_trip(cohort, 0, 1, 0);
    CHECK(receipt(ids[was_bad]).last_success_result == 2);

    /* Schema migration v2 -> v4 (derived: carry `total`, new `seen` = 0).
     * No reverse migrator, so no partial canary and no way back. */
    CHECK(atto_actor_cohort_stage_v1(cohort, v4) == ATTO_DEPLOY_OK);
    /* Per-actor reservation exactly equal to what each migration stages. */
    const uint64_t staged = atto_source_actor_migration_staged_bytes_v1(ids[0],
        atto_actor_image_abi_v1(v4)->slot_capacity, atto_actor_image_abi_v1(v4)->field_count);
    CHECK(staged > 0);
    CHECK(atto_actor_cohort_set_migration_budget_v1(cohort, 0) == ATTO_DEPLOY_INVALID_ARGUMENT);
    CHECK(atto_actor_cohort_set_migration_budget_v1(cohort, staged) == ATTO_DEPLOY_OK);
    CHECK(atto_actor_cohort_set_traffic_v1(cohort, 100, epoch, &rr) == ATTO_DEPLOY_ROLLBACK_UNAVAILABLE);
    CHECK(atto_actor_cohort_epoch_v1(cohort) == epoch);
    CHECK(atto_actor_cohort_set_traffic_v1(cohort, ATTO_DEPLOY_BPS_TOTAL, epoch, &rr) == ATTO_DEPLOY_OK);
    epoch = rr.routing_epoch;
    CHECK(rr.on_candidate == N && rr.moved_to_candidate == N);
    for (int i = 0; i < N; ++i) ++sent[i];
    for (int i = 0; i < N; ++i) CHECK(oreslang_source_actor_try_send_id(ids[i], 1));
    for (int i = 0; i < N; ++i) {
        wait_processed(ids[i], sent[i]);
        expected_total[i] += 1;                      /* v4 adds the amount once */
        const int64_t got = receipt(ids[i]).last_success_result;
        if (got != expected_total[i] * 1000 + 1)
            fprintf(stderr, "migrated member %d got=%" PRId64 " want=%" PRId64 "\n",
                    i, got, expected_total[i] * 1000 + 1);
        CHECK(got == expected_total[i] * 1000 + 1);  /* total carried, seen 0 -> 1 */
        CHECK(atto_source_actor_route_failure_v1(ids[i]) == 0);
    }
    CHECK(atto_actor_cohort_set_traffic_v1(cohort, 0, epoch, &rr) == ATTO_DEPLOY_ROLLBACK_UNAVAILABLE);
    CHECK(atto_actor_cohort_health_v1(cohort, nonnegative, NULL, &health) == ATTO_DEPLOY_OK);
    CHECK(health.candidate_members == N && health.candidate_unhealthy == 0);
    CHECK(atto_actor_cohort_promote_v1(cohort, epoch, &epoch) == ATTO_DEPLOY_OK);
    CHECK(atto_actor_image_leases_v1(v2) == 0);      /* every member left v2 */
    CHECK(atto_actor_image_retire_v1(v2) == ATTO_DEPLOY_OK);
    /* A restart after the migration reconnects to the new schema image. */
    const AttoDeployRestartV1 rm = supervisor_restart(cohort, 0);
    CHECK(!rm.on_candidate && rm.image_id == atto_actor_image_id_v1(v4));
    ++sent[0];
    CHECK(oreslang_source_actor_try_send_id(ids[0], 5));
    wait_processed(ids[0], sent[0]);
    CHECK(receipt(ids[0]).last_success_result == 5 * 1000 + 1);
    printf("ATTO_DEPLOY_SCHEMA_MIGRATION_PASS members=%d carried=total initialized=seen "
           "canary_refused=1 rollback_refused=1 restart_on_new_schema=1\n", N);

    /* HU07: a migration that fails at adoption aborts before publication.
     * The member keeps its old heap (state intact) and its old route, and
     * the failure is observable. Done last because it bypasses the cohort. */
    {
        const int k = 1;
        uint64_t published = 0, adopted = 0, next = 0;
        CHECK(atto_source_actor_code_generation_v1(ids[k], &published, &adopted));
        static const unsigned char mut2[2] = {1, 1};
        CHECK(atto_source_actor_publish_migration_v1(ids[k], atto_actor_image_handler_v1(v4),
            atto_actor_image_abi_v1(v4)->slot_capacity, 2, 2, mut2, declining_migrate, NULL,
            NULL, published, &next) == ATTO_ACTOR_CODE_OK);
        /* No publication may supersede the unadopted migration. */
        uint64_t ignored = 0;
        CHECK(atto_source_actor_publish_code_v1(ids[k], atto_actor_image_handler_v1(v4),
            atto_actor_image_abi_v1(v4)->slot_capacity, NULL, next, &ignored)
              == ATTO_ACTOR_CODE_MIGRATION_PENDING);
        const int64_t before = receipt(ids[k]).last_success_result;
        ++sent[k];
        CHECK(oreslang_source_actor_try_send_id(ids[k], 1));
        wait_processed(ids[k], sent[k]);
        CHECK(atto_source_actor_route_failure_v1(ids[k]) == ATTO_ACTOR_HEAP_UPGRADE_DECLINED);
        CHECK(atto_source_actor_code_generation_v1(ids[k], &published, &adopted));
        CHECK(adopted < next);                       /* failed route never adopted */
        /* Old heap: total carried +1, seen +1, under the old (v4) handler. */
        CHECK(receipt(ids[k]).last_success_result == before + 1000 + 1);
        /* Old-heap digests (atto-cbc21 v1): before the migrator ran and after
         * the refusal; a pass requires them equal. */
        int64_t before_f[8], after_f[8];
        uint64_t count = 0;
        int after_valid = 0;
        CHECK(atto_source_actor_migration_evidence_v1(ids[k], before_f, after_f, 8, &count, &after_valid));
        CHECK(count == 2 && after_valid);
        const uint64_t fp = atto_actor_image_abi_v1(v4)->state_schema_id;
        uint8_t d_before[32], d_after[32];
        atto_deploy_heap_digest_v1(fp, before_f, (uint32_t)count, d_before);
        atto_deploy_heap_digest_v1(fp, after_f, (uint32_t)count, d_after);
        CHECK(memcmp(d_before, d_after, 32) == 0);
        char hb[65], ha[65];
        for (int b = 0; b < 32; ++b) { sprintf(hb + 2 * b, "%02x", d_before[b]); sprintf(ha + 2 * b, "%02x", d_after[b]); }
        print_digest_preimage("HU07", hb, fp, before_f, count);
        printf("ATTO_DEPLOY_MIGRATION_FAILURE_PASS hu=HU07 status=%d old_heap_kept=1 "
               "old_route_kept=1 supersede_refused=1 old_heap_digest_before=%s old_heap_digest_after=%s\n",
               ATTO_ACTOR_HEAP_UPGRADE_DECLINED, hb, ha);
    }

    /* HU14: a staged heap over the per-actor budget is refused before the
     * migrator runs or the old heap is touched; old heap and route stay. */
    {
        const int k = 2;
        uint64_t published = 0, adopted = 0, next = 0;
        CHECK(atto_source_actor_code_generation_v1(ids[k], &published, &adopted));
        static const unsigned char mut2[2] = {1, 1};
        const uint64_t slots = atto_actor_image_abi_v1(v4)->slot_capacity;
        const uint64_t need = atto_source_actor_migration_staged_bytes_v1(ids[k], slots, 2);
        CHECK(need > 1);
        CHECK(atto_source_actor_publish_migration_budgeted_v1(ids[k], atto_actor_image_handler_v1(v4),
            slots, 2, slots, 2, mut2, declining_migrate, NULL, need - 1,
            NULL, published, &next) == ATTO_ACTOR_CODE_OK);
        const int64_t before = receipt(ids[k]).last_success_result;
        ++sent[k];
        CHECK(oreslang_source_actor_try_send_id(ids[k], 1));
        wait_processed(ids[k], sent[k]);
        CHECK(atto_source_actor_route_failure_v1(ids[k]) == ATTO_ACTOR_HEAP_UPGRADE_NO_MEMORY);
        CHECK(atto_source_actor_code_generation_v1(ids[k], &published, &adopted) && adopted < next);
        CHECK(receipt(ids[k]).last_success_result == before + 1000 + 1);
        int64_t b[8], a[8];
        uint64_t count = 0;
        int after_valid = 0;
        CHECK(atto_source_actor_migration_evidence_v1(ids[k], b, a, 8, &count, &after_valid));
        CHECK(count == 2 && after_valid);
        const uint64_t fp = atto_actor_image_abi_v1(v4)->state_schema_id;
        uint8_t db[32], da[32];
        atto_deploy_heap_digest_v1(fp, b, 2, db);
        atto_deploy_heap_digest_v1(fp, a, 2, da);
        CHECK(memcmp(db, da, 32) == 0);
        char hb[65], ha[65];
        for (int x = 0; x < 32; ++x) { sprintf(hb + 2 * x, "%02x", db[x]); sprintf(ha + 2 * x, "%02x", da[x]); }
        print_digest_preimage("HU14", hb, fp, b, 2);
        printf("ATTO_DEPLOY_MIGRATION_BUDGET_PASS hu=HU14 status=%d budget=%" PRIu64 " staged=%" PRIu64
               " migrator_called=0 old_heap_kept=1 old_heap_digest_before=%s old_heap_digest_after=%s\n",
               ATTO_ACTOR_HEAP_UPGRADE_NO_MEMORY, need - 1, need, hb, ha);
    }

    for (int i = 0; i < N; ++i) CHECK(restarted[i] ? ids[i] != original[i] : ids[i] == original[i]);
    CHECK(getpid() == pid);

    for (int i = 0; i < N; ++i) oreslang_source_actor_stop_id(ids[i]);
    CHECK(atto_actor_image_leases_v1(v4) == 0);
    atto_actor_cohort_close_v1(cohort);
    CHECK(atto_actor_image_retire_v1(v4) == ATTO_DEPLOY_OK);
    printf("ATTO_ACTOR_HOT_DEPLOY_V1_PASS pid=%d actors=%d same_ids=1 images=v1,v2,v3,v4 "
           "refused=v5,v7 final_epoch=%" PRIu64 "\n", (int)pid, N, epoch);
    return 0;
}
