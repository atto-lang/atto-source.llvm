/*
 * on_start across hot upgrades, with compiled .atto images (v1 linked, the
 * others loaded). on_start belongs to an incarnation: it runs before its first
 * message, again after a restart, and never because code was replaced.
 * Usage: test <v2.so> <v3-panics.so> <v4-new-field.so> <v5-new-constant.so>
 */
#include "oreslang/runtime/AttoActorDeployV1.h"

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

extern void oreslang_actor_Counter_init(OresActorI64Heap*, uint64_t, uint64_t);
extern int64_t oreslang_actor_Counter_on_message(OresActorI64Heap*, uint64_t, uint64_t, int64_t);
extern const AttoActorCodeAbiV1 atto_actor_Counter_abi_v1;
extern const uint64_t atto_actor_Counter_fields_v1[];

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "ATTO_ON_START_FAIL line %d: %s\n", __LINE__, #x); abort(); } } while (0)

static AttoActorImageV1* v1;
static AttoActorCohortV1* cohort;
static OresSourceActorId ids[2]; /* 0 is upgraded and restarted, 1 is its sibling */

static OresSourceActorMessageReceipt receipt(int i) {
    OresSourceActorMessageReceipt r;
    CHECK(oreslang_source_actor_message_receipt_id(ids[i], &r));
    return r;
}
static int64_t turn(int i, int64_t payload) {
    const uint64_t before = receipt(i).processed_callbacks;
    CHECK(atto_actor_cohort_try_send_v1(cohort, (size_t)i, payload, NULL) == ATTO_DEPLOY_OK);
    for (int k = 0; k < 50000 && receipt(i).processed_callbacks == before; ++k)
        nanosleep(&(struct timespec){0, 200000}, NULL);
    CHECK(receipt(i).processed_callbacks == before + 1 && !receipt(i).failed_messages);
    return receipt(i).last_success_result;
}
static void route(uint32_t bps) {
    CHECK(atto_actor_cohort_set_traffic_v1(cohort, bps, atto_actor_cohort_epoch_v1(cohort), NULL) == ATTO_DEPLOY_OK);
}
static int restart(void) { /* returns the startup outcome of the replacement */
    AttoDeployRestartV1 r;
    CHECK(atto_actor_cohort_restart_member_v1(cohort, ids[0], &r) == ATTO_DEPLOY_OK);
    ids[0] = r.replacement;
    return oreslang_source_actor_wait_ready_blocking_id(ids[0]);
}
static AttoActorImageV1* load(const char* path) {
    AttoActorImageV1* image;
    CHECK(atto_actor_image_load_v1(path, "Counter", &image) == ATTO_DEPLOY_OK);
    return image;
}
static void drop_candidate(AttoActorImageV1* image) {
    CHECK(atto_actor_cohort_abort_v1(cohort, atto_actor_cohort_epoch_v1(cohort), NULL) == ATTO_DEPLOY_OK);
    /* Each actor lets go of the old code at its next turn. */
    (void)turn(0, 0);
    (void)turn(1, 0);
    CHECK(atto_actor_image_retire_v1(image) == ATTO_DEPLOY_OK);
}

int main(int argc, char** argv) {
    CHECK(argc == 5);
    CHECK(atto_actor_image_static_v1("Counter", &atto_actor_Counter_abi_v1, atto_actor_Counter_fields_v1,
        oreslang_actor_Counter_init, oreslang_actor_Counter_on_message, &v1) == ATTO_DEPLOY_OK);
    CHECK(atto_actor_cohort_open_v1(v1, 1, 2, &cohort) == ATTO_DEPLOY_OK);
    for (int i = 0; i < 2; ++i) {
        ids[i] = oreslang_source_actor_spawn_id(oreslang_actor_Counter_init, oreslang_actor_Counter_on_message,
                                                (uint32_t)atto_actor_Counter_abi_v1.slot_capacity);
        CHECK(atto_actor_cohort_add_v1(cohort, ids[i], (uint64_t)i) == ATTO_DEPLOY_OK);
    }
    /* Sent without waiting for READY: held back until on_start has run. */
    CHECK(turn(0, 1) == 101 && turn(1, 1) == 101);
    puts("ATTO_ON_START_FIRST_PASS before_first_message=1");

    AttoActorImageV1* v2 = load(argv[1]);
    CHECK(atto_actor_cohort_stage_v1(cohort, v2) == ATTO_DEPLOY_OK);
    route(10000);
    CHECK(turn(0, 1) == 103 && turn(1, 1) == 103); /* v2 code on v1's 101, not 200 */
    route(0);
    CHECK(turn(0, 1) == 104);                      /* and not 100 again on the way back */
    route(10000);
    oreslang_source_actor_stop_id(ids[0]);
    CHECK(restart() == ORES_SOURCE_ACTOR_STARTUP_READY);
    CHECK(turn(0, 1) == 202 && turn(1, 1) == 105); /* a new incarnation runs v2's on_start */
    route(0);
    oreslang_source_actor_stop_id(ids[0]);
    CHECK(restart() == ORES_SOURCE_ACTOR_STARTUP_READY);
    CHECK(turn(0, 1) == 101);                      /* rolled back: v1's on_start */
    drop_candidate(v2);
    puts("ATTO_ON_START_UPGRADE_PASS rerun_on_upgrade=0 rerun_on_rollback=0 rerun_on_restart=1");

    AttoActorImageV1* v3 = load(argv[2]);
    CHECK(atto_actor_cohort_stage_v1(cohort, v3) == ATTO_DEPLOY_OK);
    route(10000);
    CHECK(turn(0, 1) == 102);                      /* its handler is fine on live state */
    oreslang_source_actor_stop_id(ids[0]);
    CHECK(restart() == ORES_SOURCE_ACTOR_STARTUP_TERMINATED_BEFORE_READY);
    CHECK(atto_actor_cohort_try_send_v1(cohort, 0, 1, NULL) == ATTO_DEPLOY_NO_ELIGIBLE_ROUTE);
    const OresSourceActorMessageReceipt failed = receipt(0);
    CHECK(failed.failure_code == ORES_SOURCE_ACTOR_FAILURE_PANIC && failed.processed_callbacks == 0);
    const int64_t sibling = turn(1, 1);
    oreslang_source_actor_join_done_id(ids[0]);
    route(0);
    CHECK(restart() == ORES_SOURCE_ACTOR_STARTUP_READY); /* rollback brings the member back */
    CHECK(turn(0, 1) == 101 && turn(1, 1) == sibling + 1);
    drop_candidate(v3);
    puts("ATTO_ON_START_PANIC_PASS messages_run=0 sibling_served=1 recovered_by_rollback=1");

    AttoActorImageV1 *v4 = load(argv[3]), *v5 = load(argv[4]);
    CHECK(atto_actor_cohort_stage_v1(cohort, v4) == ATTO_DEPLOY_INCOMPATIBLE);
    CHECK(atto_actor_image_retire_v1(v4) == ATTO_DEPLOY_OK);
    CHECK(atto_actor_cohort_stage_v1(cohort, v5) == ATTO_DEPLOY_OK);
    const int64_t kept = turn(0, 0);
    route(10000);
    CHECK(turn(0, 1) == kept + 1 + 5);
    puts("ATTO_ON_START_NEW_FIELD_PASS assigned_by_on_start=refused declared_constant=migrated");

    for (int i = 0; i < 2; ++i) oreslang_source_actor_stop_id(ids[i]);
    atto_actor_cohort_close_v1(cohort);
    CHECK(atto_actor_image_retire_v1(v5) == ATTO_DEPLOY_OK && atto_actor_image_retire_v1(v1) == ATTO_DEPLOY_OK);
    puts("ATTO_ACTOR_ON_START_V1_PASS scenarios=4");
    return 0;
}
