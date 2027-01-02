/*
 * `upgrade from` and `downgrade to` blocks, end to end (atto-cbc21 HU02, HU07,
 * HU08, HU15). Real compiler output: v1 is linked in, the others are shared
 * objects loaded at run time. A model written by hand here predicts every
 * actor's state, and each reply is compared with it.
 * Usage: test <v2.so> <v3-one-way.so> <v4-may-fail.so> <v5-on-start.so>
 */
#define _POSIX_C_SOURCE 200809L
#include "oreslang/runtime/AttoActorDeployV1.h"
#include "oreslang/runtime/SourceActorBootstrap.h"

#include <dlfcn.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

extern void oreslang_actor_Counter_init(OresActorI64Heap*, uint64_t, uint64_t);
extern int64_t oreslang_actor_Counter_on_message(OresActorI64Heap*, uint64_t, uint64_t, int64_t);
extern const AttoActorCodeAbiV1 atto_actor_Counter_abi_v1;
extern const uint64_t atto_actor_Counter_fields_v1[];

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "ATTO_MIGRATION_FAIL line %d: %s\n", __LINE__, #x); abort(); } } while (0)
#define OK(x) CHECK((x) == ATTO_DEPLOY_OK)
#define N 40
#define SALT UINT64_C(0xA770)
#define ALL ATTO_DEPLOY_BPS_TOTAL

/* total/sum, count, and the third field of each version. */
typedef struct { int version; int64_t total, count, third; } Model;
static OresSourceActorId ids[N];
static uint64_t sent[N];
static Model model[N];
static AttoActorCohortV1* cohort;
static uint64_t epoch;

static OresSourceActorMessageReceipt receipt(int i) {
    OresSourceActorMessageReceipt r;
    CHECK(oreslang_source_actor_message_receipt_id(ids[i], &r));
    return r;
}

static void send_one(int i, int64_t amount) {
    CHECK(oreslang_source_actor_try_send_id(ids[i], amount));
    ++sent[i];
    for (int t = 0; t < 10000 && receipt(i).processed_callbacks < sent[i]; ++t)
        nanosleep(&(struct timespec){0, 200000}, NULL);
    CHECK(receipt(i).processed_callbacks == sent[i] && receipt(i).failed_messages == 0);
    model[i].total += amount;
    model[i].count += 1;
    const int64_t want = model[i].total * 1000 + model[i].count * 10 + model[i].third;
    if (receipt(i).last_success_result != want)
        fprintf(stderr, "actor %d v%d got=%" PRId64 " want=%" PRId64 "\n", i, model[i].version,
                receipt(i).last_success_result, want);
    CHECK(receipt(i).last_success_result == want);
}

static void send_all(int64_t amount) { for (int i = 0; i < N; ++i) send_one(i, amount); }

static void to_v2(Model* m) { *m = (Model){2, m->total, m->count, m->count ? m->total / m->count : 0}; }
static void v2_to_v1(Model* m) { *m = (Model){1, m->total, m->count, 5}; }

static AttoDeployStatusV1 traffic(uint32_t bps) {
    AttoDeployRoutingReceiptV1 r;
    const AttoDeployStatusV1 st = atto_actor_cohort_set_traffic_v1(cohort, bps, epoch, &r);
    epoch = r.routing_epoch;
    return st;
}
static void promote(void) { OK(atto_actor_cohort_promote_v1(cohort, epoch, &epoch)); }
static void drop_candidate(void) { OK(atto_actor_cohort_abort_v1(cohort, epoch, &epoch)); }
static int on_candidate(int i) {
    AttoDeployMemberV1 m;
    OK(atto_actor_cohort_member_v1(cohort, (size_t)i, &m));
    return m.on_candidate;
}

static AttoActorImageV1* load(const char* path) {
    AttoActorImageV1* image = NULL;
    OK(atto_actor_image_load_v1(path, "Counter", &image));
    return image;
}

/* N fresh v1 actors with different totals; actor 3 holds the 13 that v3 and v4
 * cannot migrate. */
static void begin(AttoActorImageV1* v1) {
    OK(atto_actor_cohort_open_v1(v1, SALT, N, &cohort));
    epoch = atto_actor_cohort_epoch_v1(cohort);
    for (int i = 0; i < N; ++i) {
        ids[i] = oreslang_source_actor_spawn_id(oreslang_actor_Counter_init,
            oreslang_actor_Counter_on_message, atto_actor_Counter_abi_v1.slot_capacity);
        CHECK(oreslang_source_actor_wait_ready_blocking_id(ids[i]) == ORES_SOURCE_ACTOR_STARTUP_READY);
        OK(atto_actor_cohort_add_v1(cohort, ids[i], (uint64_t)i * 7919u + 11u));
        sent[i] = 0;
        model[i] = (Model){1, 0, 0, 7};
        send_one(i, i == 3 ? 6 : 100 - 7 * i);      /* negative totals too */
        send_one(i, i == 3 ? 7 : -3 * i);
    }
}
static void end(void) {
    for (int i = 0; i < N; ++i) oreslang_source_actor_stop_id(ids[i]);
    atto_actor_cohort_close_v1(cohort);
}

/* The compiled blocks alone, against C arithmetic, at the edges of int64. */
static int64_t edge(uint64_t* state) {
    static const int64_t edges[] = {0, 1, -1, 13, INT64_MAX, INT64_MIN, INT64_MIN + 12, INT64_MIN + 13, 2, -7};
    *state = *state * UINT64_C(6364136223846793005) + 1442695040888963407u;
    const uint64_t r = *state >> 24;
    return r % 4 ? edges[(r >> 8) % 10] : (int64_t)(r >> 10) - (INT64_C(1) << 29);
}
static void compiled_blocks(const char* v2_path, const char* v3_path) {
    void* v2 = dlopen(v2_path, RTLD_NOW | RTLD_LOCAL);
    void* v3 = dlopen(v3_path, RTLD_NOW | RTLD_LOCAL);
    CHECK(v2 && v3);
    const AttoActorMigrationsV1* m2 = (const AttoActorMigrationsV1*)dlsym(v2, "atto_actor_Counter_migrations_v1");
    const AttoActorMigrationsV1* m3 = (const AttoActorMigrationsV1*)dlsym(v3, "atto_actor_Counter_migrations_v1");
    CHECK(m2 && m2->count == 2 && !m2->entries[0].reverse && m2->entries[1].reverse && m3 && m3->count == 1);
    uint64_t rng = 20261231;
    int refused2 = 0, refused3 = 0;
    for (int n = 0; n < 200000; ++n) {
        const int64_t scratch = edge(&rng), count = edge(&rng), total = edge(&rng);
        int64_t out[3];
        const int bad2 = count == -1 && total == INT64_MIN;
        const int64_t in2[3] = {scratch, count, total};              /* v2's header order */
        CHECK(m2->entries[0].run(NULL, in2, 3, out, 3) == bad2);
        refused2 += bad2;
        if (!bad2) CHECK(out[0] == (count ? total / count : 0) && out[1] == total && out[2] == count);
        const int64_t back[3] = {scratch, total, count};             /* average, sum, count */
        CHECK(m2->entries[1].run(NULL, back, 3, out, 3) == 0);
        CHECK(out[0] == count && out[1] == 5 && out[2] == total);
        const int bad3 = total == 13 || total < INT64_MIN + 13;
        const int64_t in3[3] = {total, count, scratch};
        CHECK(m3->entries[0].run(NULL, in3, 3, out, 3) == bad3);
        refused3 += bad3;
        if (!bad3) CHECK(out[0] == total && out[1] == count && out[2] == 1);
        CHECK(m3->entries[0].run(NULL, in3, 2, out, 3) == 1);        /* wrong shape */
    }
    CHECK(refused2 && refused3);
    dlclose(v2);
    dlclose(v3);
    printf("ATTO_MIGRATION_BLOCKS_PASS inputs=200000 refused_division=%d refused_overflow_or_zero=%d\n",
           refused2, refused3);
}

int main(int argc, char** argv) {
    CHECK(argc == 5);
    compiled_blocks(argv[1], argv[2]);
    AttoActorImageV1* v1 = NULL;
    OK(atto_actor_image_static_v1("Counter", &atto_actor_Counter_abi_v1, atto_actor_Counter_fields_v1,
        oreslang_actor_Counter_init, oreslang_actor_Counter_on_message, &v1));

    /* A schema-changing canary may be partial, and goes back (HU08, HU15). */
    begin(v1);
    AttoActorImageV1* v2 = load(argv[1]);
    OK(atto_actor_cohort_stage_v1(cohort, v2));
    OK(traffic(3000));
    size_t moved = 0;
    for (int i = 0; i < N; ++i) if (on_candidate(i)) { to_v2(&model[i]); ++moved; }
    CHECK(moved > 0 && moved < N);
    CHECK(traffic(0) == ATTO_DEPLOY_BUSY);          /* nobody has migrated yet: retry later */
    send_all(1);
    CHECK(atto_actor_image_leases_v1(v2) == moved);
    OK(traffic(0));
    drop_candidate();
    CHECK(atto_actor_image_retire_v1(v2) == ATTO_DEPLOY_BUSY);
    for (int i = 0; i < N; ++i) if (model[i].version == 2) v2_to_v1(&model[i]);
    send_all(2);                                     /* writes made on v2 are kept */
    CHECK(atto_actor_image_leases_v1(v2) == 0);
    printf("ATTO_MIGRATION_CANARY_ROLLBACK_PASS hu=HU08,HU15 moved=%zu of=%d\n", moved, N);

    /* Full rollout, promotion, then a fresh downgrade to v1 (HU08). */
    OK(atto_actor_cohort_stage_v1(cohort, v2));
    OK(traffic(ALL));
    for (int i = 0; i < N; ++i) to_v2(&model[i]);
    send_all(-4);
    promote();
    /* The same version again, not yet adopted when the downgrade is published:
     * the block then lives in an image no actor runs, and must stay loaded. */
    AttoActorImageV1* v2b = load(argv[1]);
    OK(atto_actor_cohort_stage_v1(cohort, v2b));
    OK(traffic(ALL));
    promote();
    OK(atto_actor_cohort_stage_v1(cohort, v1));
    OK(traffic(ALL));
    promote();
    CHECK(atto_actor_image_retire_v1(v2b) == ATTO_DEPLOY_BUSY);
    CHECK(atto_actor_image_retire_v1(v2) == ATTO_DEPLOY_BUSY);
    for (int i = 0; i < N; ++i) v2_to_v1(&model[i]);
    send_all(3);
    OK(atto_actor_image_retire_v1(v2b));
    OK(atto_actor_image_retire_v1(v2));
    end();
    printf("ATTO_MIGRATION_FRESH_DOWNGRADE_PASS hu=HU08 block_image_kept_until_used=1 unloaded=1\n");

    /* No way back, and one actor whose migration fails (HU07). */
    begin(v1);
    AttoActorImageV1* v3 = load(argv[2]);
    AttoActorImageV1* v3b = load(argv[2]);
    OK(atto_actor_cohort_stage_v1(cohort, v3));
    CHECK(traffic(3000) == ATTO_DEPLOY_ROLLBACK_UNAVAILABLE);
    OK(traffic(ALL));
    for (int i = 0; i < N; ++i) if (i != 3) model[i] = (Model){3, model[i].total, model[i].count, 1};
    send_all(5);                                     /* actor 3 answers as v1, state intact */
    CHECK(atto_source_actor_route_failure_v1(ids[3]) == ATTO_ACTOR_HEAP_UPGRADE_DECLINED);
    CHECK(traffic(0) == ATTO_DEPLOY_ROLLBACK_UNAVAILABLE);
    /* v3 code expects the new meaning of the same three slots. */
    uint64_t published = 0, adopted = 0, next = 0;
    CHECK(atto_source_actor_code_generation_v1(ids[3], &published, &adopted) && adopted < published);
    CHECK(atto_source_actor_publish_code_v1(ids[3], atto_actor_image_handler_v1(v3),
        atto_actor_image_abi_v1(v3)->slot_capacity, NULL, published, &next) == ATTO_ACTOR_CODE_MIGRATION_FAILED);
    promote();
    OK(atto_actor_cohort_stage_v1(cohort, v3b));
    CHECK(traffic(ALL) == ATTO_DEPLOY_INCOMPATIBLE);
    send_all(1);                                     /* still right on every actor */
    end();
    OK(atto_actor_image_retire_v1(v3));
    OK(atto_actor_image_retire_v1(v3b));
    printf("ATTO_MIGRATION_FAILURE_PASS hu=HU07 one_way=1 failed_actor_kept_v1=1 new_layout_code_refused=1\n");

    /* The same failure, but the version can go back: by hand... */
    begin(v1);
    AttoActorImageV1* v4 = load(argv[3]);
    OK(atto_actor_cohort_stage_v1(cohort, v4));
    OK(traffic(ALL));
    for (int i = 0; i < N; ++i) if (i != 3) model[i] = (Model){4, model[i].total, model[i].count, 1};
    for (int i = 0; i < N; ++i) send_one(i, i == 3 ? 0 : 5);
    CHECK(atto_source_actor_route_failure_v1(ids[3]) == ATTO_ACTOR_HEAP_UPGRADE_DECLINED);
    OK(traffic(0));
    drop_candidate();
    for (int i = 0; i < N; ++i) if (i != 3) model[i] = (Model){1, model[i].total, model[i].count, 9};
    for (int i = 0; i < N; ++i) send_one(i, i == 3 ? 0 : 1);
    for (int i = 0; i < N; ++i) CHECK(atto_source_actor_route_failure_v1(ids[i]) == 0);
    CHECK(model[3].third == 7 && atto_actor_image_leases_v1(v4) == 0);
    /* ...and by the canary controller, which used to halt on a schema change. */
    OK(atto_actor_cohort_stage_v1(cohort, v4));
    const AttoCanaryPolicyV1 policy = {.steps_bps = {ALL}, .step_count = 1, .min_samples = N,
                                       .max_ticks = 100, .max_failures = 0};
    AttoCanaryReportV1 report;
    OK(atto_actor_cohort_canary_start_v1(cohort, &policy, 1, epoch, &report));
    for (int i = 0; i < N; ++i) if (i != 3) model[i] = (Model){4, model[i].total, model[i].count, 1};
    for (int i = 0; i < N; ++i) send_one(i, i == 3 ? 0 : 2);
    OK(atto_actor_cohort_canary_tick_v1(cohort, 2, &report));
    CHECK(report.phase == ATTO_CANARY_ROLLED_BACK && report.failures == 1);
    for (int i = 0; i < N; ++i) if (i != 3) model[i] = (Model){1, model[i].total, model[i].count, 9};
    send_all(4);
    end();
    OK(atto_actor_image_retire_v1(v4));
    printf("ATTO_MIGRATION_FAILED_CANARY_ROLLBACK_PASS hu=HU07,HU15 by_hand=1 by_controller=1\n");

    /* on_start does not run on an upgrade, so the block supplies its field. A
     * second block takes a v2 actor straight to v5. */
    AttoActorImageV1* v5 = load(argv[4]);
    for (int through_v2 = 0; through_v2 < 2; ++through_v2) {
        begin(v1);
        v2 = load(argv[1]);
        if (through_v2) {
            OK(atto_actor_cohort_stage_v1(cohort, v2));
            OK(traffic(ALL));
            for (int i = 0; i < N; ++i) to_v2(&model[i]);
            send_all(8);
            promote();
        }
        OK(atto_actor_cohort_stage_v1(cohort, v5));
        OK(traffic(ALL));
        for (int i = 0; i < N; ++i)
            model[i] = (Model){5, model[i].total, model[i].count, through_v2 ? -model[i].third : model[i].third};
        send_all(9);
        promote();
        end();
        OK(atto_actor_image_retire_v1(v2));
    }
    OK(atto_actor_image_retire_v1(v5));
    OK(atto_actor_image_retire_v1(v1));
    printf("ATTO_MIGRATION_ON_START_AND_SKIP_PASS blocks_in_one_version=2\n");
    puts("ATTO_ACTOR_MIGRATION_V1_PASS");
    return 0;
}
