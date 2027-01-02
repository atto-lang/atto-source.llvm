/*
 * Atto deployment operation receipts v1 - native end-to-end test with compiled
 * .atto images (v1 linked, v2 loaded).
 * Usage: test <v2.so> <receipt-vectors.txt>
 * With -DATTO_RECEIPT_GUEST the shared stdlib module, compiled by this
 * backend, is linked too and must agree with the native rules.
 */
#include "oreslang/runtime/AttoActorDeployV1.h"

#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void oreslang_actor_Counter_init(OresActorI64Heap*, uint64_t, uint64_t);
extern int64_t oreslang_actor_Counter_on_message(OresActorI64Heap*, uint64_t, uint64_t, int64_t);
extern const AttoActorCodeAbiV1 atto_actor_Counter_abi_v1;
extern const uint64_t atto_actor_Counter_fields_v1[];
#ifdef ATTO_RECEIPT_GUEST
extern int64_t receipt_admit(int64_t, int64_t, int64_t, int64_t, int64_t, int64_t);
extern int64_t receipt_issue(int64_t);
extern int64_t receipt_slot(int64_t, int64_t);
#endif

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "ATTO_RECEIPTS_FAIL line %d: %s\n", __LINE__, #x); abort(); } } while (0)
#define N 40

static AttoActorImageV1 *v1, *v2;
static AttoActorCohortV1* cohort;
static OresSourceActorId ids[N];
static AttoDeployOperationReceiptV1 got;

static uint64_t epoch(void) { return atto_actor_cohort_epoch_v1(cohort); }
static AttoDeployOperationIdV1 issue(void) {
    AttoDeployOperationIdV1 id;
    CHECK(atto_actor_cohort_operation_issue_v1(cohort, &id) == ATTO_DEPLOY_OK && id.namespace_id && id.sequence);
    return id;
}
static AttoDeployStatusV1 submit(AttoDeployOperationIdV1 id, AttoDeployRequestV1 q) {
    const AttoDeployStatusV1 st = atto_actor_cohort_operation_submit_v1(cohort, id, &q, &got);
    CHECK(got.operation.sequence == 0 || (got.operation.sequence == id.sequence && got.status == st));
    return st;
}
static AttoDeployRequestV1 stage(void) {
    return (AttoDeployRequestV1){.kind = ATTO_DEPLOY_OP_STAGE, .expected_epoch = epoch(),
        .candidate = v2, .candidate_id = atto_actor_image_id_v1(v2)};
}
static AttoDeployRequestV1 traffic(uint32_t bps) {
    return (AttoDeployRequestV1){.kind = ATTO_DEPLOY_OP_SET_TRAFFIC, .expected_epoch = epoch(), .candidate_bps = bps};
}
static AttoDeployRequestV1 plain(AttoDeployOperationKindV1 kind) {
    return (AttoDeployRequestV1){.kind = kind, .expected_epoch = epoch()};
}
static size_t on_candidate(void) {
    size_t n = 0;
    for (size_t i = 0; i < N; ++i) {
        AttoDeployMemberV1 m;
        CHECK(atto_actor_cohort_member_v1(cohort, i, &m) == ATTO_DEPLOY_OK);
        n += m.on_candidate != 0;
    }
    return n;
}
static void open_cohort(const char* path) {
    CHECK(atto_actor_image_static_v1("Counter", &atto_actor_Counter_abi_v1, atto_actor_Counter_fields_v1,
        oreslang_actor_Counter_init, oreslang_actor_Counter_on_message, &v1) == ATTO_DEPLOY_OK);
    CHECK(atto_actor_image_load_v1(path, "Counter", &v2) == ATTO_DEPLOY_OK);
    CHECK(atto_actor_cohort_open_v1(v1, UINT64_C(0xA770), N, &cohort) == ATTO_DEPLOY_OK);
    for (int i = 0; i < N; ++i) {
        ids[i] = oreslang_source_actor_spawn_id(oreslang_actor_Counter_init, oreslang_actor_Counter_on_message, 1);
        CHECK(oreslang_source_actor_wait_ready_blocking_id(ids[i]) == ORES_SOURCE_ACTOR_STARTUP_READY);
        CHECK(atto_actor_cohort_add_v1(cohort, ids[i], (uint64_t)i) == ATTO_DEPLOY_OK);
    }
}
static void close_cohort(void) {
    for (int i = 0; i < N; ++i) oreslang_source_actor_stop_id(ids[i]);
    atto_actor_cohort_close_v1(cohort);
    CHECK(atto_actor_image_retire_v1(v2) == ATTO_DEPLOY_OK);   /* receipts hold no lease */
    CHECK(atto_actor_image_retire_v1(v1) == ATTO_DEPLOY_OK);
}

static int vectors(const char* path) {
    FILE* f = fopen(path, "r");
    CHECK(f);
    char line[256];
    int rows = 0;
    while (fgets(line, sizeof line, f)) {
        int64_t a, b, c, d, e, g, want;
        if (line[0] == '#') continue;
        if (sscanf(line, "admit %" SCNd64 " %" SCNd64 " %" SCNd64 " %" SCNd64 " %" SCNd64 " %" SCNd64 " %" SCNd64,
                   &a, &b, &c, &d, &e, &g, &want) == 7) {
            CHECK((int64_t)atto_receipt_admit_v1((int)a, b, c, d, (int)e, (int)g) == want);
#ifdef ATTO_RECEIPT_GUEST
            CHECK(receipt_admit(a, b, c, d, e, g) == want);
#endif
        } else if (sscanf(line, "issue %" SCNd64 " %" SCNd64, &a, &want) == 2) {
            CHECK(atto_receipt_issue_v1(a) == want);
#ifdef ATTO_RECEIPT_GUEST
            CHECK(receipt_issue(a) == want);
#endif
        } else {
            CHECK(sscanf(line, "slot %" SCNd64 " %" SCNd64 " %" SCNd64, &a, &b, &want) == 3);
            CHECK(atto_receipt_slot_v1(a, b) == want);
#ifdef ATTO_RECEIPT_GUEST
            CHECK(receipt_slot(a, b) == want);
#endif
        }
        ++rows;
    }
    fclose(f);
    return rows;
}

/* The reply to "10% traffic" is lost and an operator rolls back meanwhile. The
 * late retry must report the old success without routing anyone again. */
static void lost_reply(void) {
    AttoDeployRequestV1 keyed = stage(); /* the host of a cohort gives the keys */
    keyed.key_argument = 1;
    CHECK(submit(issue(), keyed) == ATTO_DEPLOY_INVALID_ARGUMENT && got.operation.sequence);
    CHECK(submit(issue(), stage()) == ATTO_DEPLOY_OK && got.kind == ATTO_DEPLOY_OP_STAGE);
    const AttoDeployOperationIdV1 id = issue();
    const AttoDeployRequestV1 ten = traffic(1000);
    CHECK(atto_actor_cohort_operation_status_v1(cohort, id, &got) == ATTO_DEPLOY_OUTCOME_UNKNOWN);
    CHECK(submit(id, ten) == ATTO_DEPLOY_OK && !got.replayed);
    const AttoDeployRoutingReceiptV1 first = got.routing;
    CHECK(first.on_candidate > 0 && first.moved_to_candidate == first.on_candidate && first.on_candidate == on_candidate());
    CHECK(submit(issue(), traffic(0)) == ATTO_DEPLOY_OK && on_candidate() == 0);
    const uint64_t before = epoch();
    CHECK(submit(id, ten) == ATTO_DEPLOY_OK && got.replayed);
    CHECK(got.routing.routing_epoch == first.routing_epoch && got.routing.on_candidate == first.on_candidate
        && got.routing.moved_to_candidate == first.moved_to_candidate && got.routing.candidate_bps == 1000);
    CHECK(epoch() == before && on_candidate() == 0);
    CHECK(atto_actor_cohort_operation_status_v1(cohort, id, &got) == ATTO_DEPLOY_OK && got.status == ATTO_DEPLOY_OK);
    /* Same ID, any other request: refused, nothing moves, receipt intact. */
    AttoDeployRequestV1 other = ten;
    other.candidate_bps = 10000;
    CHECK(submit(id, other) == ATTO_DEPLOY_OPERATION_CONFLICT && got.operation.sequence == 0);
    other = ten;
    other.expected_epoch = before;
    CHECK(submit(id, other) == ATTO_DEPLOY_OPERATION_CONFLICT);
    CHECK(submit(id, plain(ATTO_DEPLOY_OP_ABORT)) == ATTO_DEPLOY_OPERATION_CONFLICT);
    CHECK(epoch() == before && on_candidate() == 0);
    other = ten;
    other.now = 99;                     /* not used by SET_TRAFFIC */
    CHECK(submit(id, other) == ATTO_DEPLOY_OK && got.replayed);
}

static void refusal_is_final(void) {
    const AttoDeployOperationIdV1 id = issue();
    AttoDeployRequestV1 q = traffic(5000);
    q.expected_epoch += 1;
    CHECK(submit(id, q) == ATTO_DEPLOY_STALE_EPOCH && !got.replayed);
    CHECK(submit(issue(), traffic(0)) == ATTO_DEPLOY_OK);   /* the epoch now matches q */
    CHECK(epoch() == q.expected_epoch);
    CHECK(submit(id, q) == ATTO_DEPLOY_STALE_EPOCH && got.replayed && on_candidate() == 0);
    CHECK(submit(issue(), q) == ATTO_DEPLOY_OK && on_candidate() > 0);
    CHECK(submit(issue(), traffic(10001)) == ATTO_DEPLOY_INVALID_ARGUMENT && got.operation.sequence);
    /* A cohort cannot compare versions. Saying so is an answer like any other. */
    const AttoDeployOperationIdV1 compared = issue();
    AttoDeployRequestV1 compare = plain(ATTO_DEPLOY_OP_COMPARE);
    compare.compare_receives = 10;
    compare.compare_every = 1;
    CHECK(submit(compared, compare) == ATTO_DEPLOY_INVALID_ARGUMENT && got.operation.sequence && !got.replayed);
    CHECK(submit(compared, compare) == ATTO_DEPLOY_INVALID_ARGUMENT && got.replayed);
    compare.compare_receives = 11;
    CHECK(submit(compared, compare) == ATTO_DEPLOY_OPERATION_CONFLICT);

    /* Nor does it keep a state from before an upgrade. */
    const AttoDeployOperationIdV1 restored = issue();
    AttoDeployRequestV1 restore = plain(ATTO_DEPLOY_OP_RESTORE);
    restore.lose_changes = 10;
    CHECK(submit(restored, restore) == ATTO_DEPLOY_INVALID_ARGUMENT && got.operation.sequence && !got.replayed);
    CHECK(submit(restored, restore) == ATTO_DEPLOY_INVALID_ARGUMENT && got.replayed);
    restore.lose_changes = 11;
    CHECK(submit(restored, restore) == ATTO_DEPLOY_OPERATION_CONFLICT);
    CHECK(submit(issue(), traffic(0)) == ATTO_DEPLOY_OK);
}

static void bad_ids(void) {
    const uint64_t before = epoch();
    AttoDeployOperationIdV1 id = issue(), bad = id;
    bad.sequence = 0;
    CHECK(submit(bad, traffic(1000)) == ATTO_DEPLOY_INVALID_ARGUMENT && got.operation.sequence == 0);
    bad.sequence = id.sequence + 1;
    CHECK(submit(bad, traffic(1000)) == ATTO_DEPLOY_INVALID_ARGUMENT);
    bad.sequence = UINT64_MAX;
    CHECK(submit(bad, traffic(1000)) == ATTO_DEPLOY_INVALID_ARGUMENT);
    bad = id;
    bad.namespace_id ^= 1;
    CHECK(submit(bad, traffic(1000)) == ATTO_DEPLOY_OUTCOME_UNKNOWN);
    CHECK(atto_actor_cohort_operation_status_v1(cohort, bad, &got) == ATTO_DEPLOY_OUTCOME_UNKNOWN);
    CHECK(submit(id, (AttoDeployRequestV1){.kind = (AttoDeployOperationKindV1)10}) == ATTO_DEPLOY_INVALID_ARGUMENT);
    /* None of those used the ID up. A later ID running first does. */
    CHECK(submit(issue(), traffic(0)) == ATTO_DEPLOY_OK);
    CHECK(submit(id, traffic(1000)) == ATTO_DEPLOY_RECEIPT_EXPIRED);
    CHECK(epoch() == before + 1 && on_candidate() == 0);
    /* Another cohort never accepts this cohort's IDs. */
    AttoActorCohortV1* second;
    const AttoDeployRequestV1 q = traffic(0);
    CHECK(atto_actor_cohort_open_v1(v1, 1, 1, &second) == ATTO_DEPLOY_OK);
    CHECK(atto_actor_cohort_operation_submit_v1(second, id, &q, NULL) == ATTO_DEPLOY_OUTCOME_UNKNOWN);
    atto_actor_cohort_close_v1(second);
}

static void eviction(void) {
    const AttoDeployOperationIdV1 id = issue();
    const AttoDeployRequestV1 q = traffic(1000);
    CHECK(submit(id, q) == ATTO_DEPLOY_OK && on_candidate() > 0);
    for (unsigned i = 1; i < ATTO_DEPLOY_RECEIPT_CAPACITY; ++i) CHECK(submit(issue(), traffic(0)) == ATTO_DEPLOY_OK);
    CHECK(submit(id, q) == ATTO_DEPLOY_OK && got.replayed);         /* still kept */
    CHECK(submit(issue(), traffic(0)) == ATTO_DEPLOY_OK);           /* takes its slot */
    CHECK(submit(id, q) == ATTO_DEPLOY_RECEIPT_EXPIRED && on_candidate() == 0);
    CHECK(atto_actor_cohort_operation_status_v1(cohort, id, &got) == ATTO_DEPLOY_RECEIPT_EXPIRED);
}

typedef struct { AttoDeployOperationIdV1 id; AttoDeployRequestV1 q; int ran; } Race;
#define RACERS 8
static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static void* racer(void* p) {
    Race* r = (Race*)p;
    AttoDeployOperationReceiptV1 out;
    pthread_mutex_lock(&gate);
    pthread_mutex_unlock(&gate);
    CHECK(atto_actor_cohort_operation_submit_v1(cohort, r->id, &r->q, &out) == ATTO_DEPLOY_OK);
    r->ran = !out.replayed;
    return NULL;
}
static void same_id_race(void) {
    for (int round = 0; round < 50; ++round) {
        const uint64_t before = epoch();
        const AttoDeployOperationIdV1 id = issue();
        const AttoDeployRequestV1 q = traffic(round % 2 ? 0 : 5000);
        pthread_t t[RACERS];
        Race r[RACERS];
        int ran = 0;
        pthread_mutex_lock(&gate);
        for (int i = 0; i < RACERS; ++i) {
            r[i] = (Race){.id = id, .q = q};
            CHECK(pthread_create(&t[i], NULL, racer, &r[i]) == 0);
        }
        pthread_mutex_unlock(&gate);
        for (int i = 0; i < RACERS; ++i) { pthread_join(t[i], NULL); ran += r[i].ran; }
        CHECK(ran == 1 && epoch() == before + 1);
    }
    CHECK(on_candidate() == 0);
}

static void controller_and_promote(void) {
    AttoCanaryReportV1 rep;
    AttoDeployRequestV1 start = plain(ATTO_DEPLOY_OP_CANARY_START);
    start.policy = (AttoCanaryPolicyV1){.steps_bps = {1000, 10000}, .step_count = 2, .min_samples = 1, .max_ticks = 5};
    start.now = 1;
    const AttoDeployOperationIdV1 id = issue();
    CHECK(submit(id, start) == ATTO_DEPLOY_OK && got.routing.candidate_bps == 1000 && got.routing.on_candidate > 0);
    CHECK(submit(issue(), traffic(0)) == ATTO_DEPLOY_BUSY && submit(issue(), stage()) == ATTO_DEPLOY_BUSY);
    CHECK(submit(issue(), plain(ATTO_DEPLOY_OP_CANARY_CANCEL)) == ATTO_DEPLOY_OK && on_candidate() == 0);
    start.policy.steps_bps[7] = 3;      /* beyond step_count: not part of the request */
    CHECK(submit(id, start) == ATTO_DEPLOY_OK && got.replayed);
    CHECK(atto_actor_cohort_canary_cancel_v1(cohort, &rep) == ATTO_DEPLOY_NO_CANDIDATE); /* not restarted */
    start.policy.min_samples = 2;
    CHECK(submit(id, start) == ATTO_DEPLOY_OPERATION_CONFLICT);
    start.policy.step_count = 99;
    CHECK(submit(issue(), start) == ATTO_DEPLOY_INVALID_ARGUMENT);
    /* Cancel dropped the candidate. Stage it again and promote exactly once. */
    AttoDeployRequestV1 wrong = stage();
    wrong.candidate_id += 1;
    CHECK(submit(issue(), wrong) == ATTO_DEPLOY_INVALID_ARGUMENT);
    CHECK(submit(issue(), stage()) == ATTO_DEPLOY_OK);
    CHECK(submit(issue(), traffic(10000)) == ATTO_DEPLOY_OK && got.routing.on_candidate == N);
    const AttoDeployOperationIdV1 done = issue();
    const AttoDeployRequestV1 promote = plain(ATTO_DEPLOY_OP_PROMOTE);
    CHECK(submit(done, promote) == ATTO_DEPLOY_OK && got.routing.on_candidate == 0 && got.routing.candidate_bps == 0);
    CHECK(submit(done, promote) == ATTO_DEPLOY_OK && got.replayed);
    CHECK(submit(issue(), plain(ATTO_DEPLOY_OP_ABORT)) == ATTO_DEPLOY_NO_CANDIDATE);
}

int main(int argc, char** argv) {
    CHECK(argc == 3);
    const int rows = vectors(argv[2]);
    open_cohort(argv[1]);
    lost_reply();
    refusal_is_final();
    bad_ids();
    eviction();
    same_id_race();
    controller_and_promote();
    close_cohort();
#ifdef ATTO_RECEIPT_GUEST
    const char* guest = "executed";
#else
    const char* guest = "not_requested";
#endif
    printf("ATTO_DEPLOY_RECEIPTS_V1_PASS vectors=%d scenarios=6 race_rounds=50 stdlib_guest=%s\n", rows, guest);
    return 0;
}
