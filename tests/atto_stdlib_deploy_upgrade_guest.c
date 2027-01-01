/*
 * The shared hot-upgrade rules, atto-common-source
 * stdlib/core/deploy_upgrade.atto, compiled by this backend, against what this
 * backend's deployment runtime really does. Only the public runtime API is used.
 *   1. the shared vectors;
 *   2. descriptor validity and the seam;
 *   3. staging and traffic, for every ordered pair of 84 schemas with and
 *      without migration blocks;
 *   4. live actors: the state each one has after the change;
 *   5. live actors whose migration failed: which code they still accept.
 * upgrade_mail is checked against the vectors only. This runtime refuses a
 * candidate with another DATA protocol, so it never has mail the new code
 * cannot read.
 * Usage: guest <upgrade-vectors-v1.txt>
 */
#define _POSIX_C_SOURCE 200809L
#include "oreslang/runtime/AttoActorDeployV1.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef int64_t I;
I upgrade_image_valid(I fields, I slots, I control, I flags);
I upgrade_seam_compatible(I protocol_a, I control_a, I flags_a, I protocol_b, I control_b, I flags_b);
I upgrade_keeps_heap(I schema_a, I fields_a, I slots_a, I schema_b, I fields_b, I slots_b);
I upgrade_old_field(I in_new, I same_type);
I upgrade_new_field(I in_old, I has_constant);
I upgrade_plan(I seam, I keeps_heap, I upgrade_from, I downgrade_to, I derivable);
I upgrade_can_return(I back);
I upgrade_traffic_allowed(I current_bps, I next_bps, I can_return);
I upgrade_after_failure(I kept_schema, I image_schema);
I upgrade_mail(I old_mail, I elapsed, I limit);

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "ATTO_STDLIB_DEPLOY_UPGRADE_FAIL line %d: %s\n", __LINE__, #x); abort(); } } while (0)
#define OK(x) CHECK((x) == ATTO_DEPLOY_OK)
#define ALL ATTO_DEPLOY_BPS_TOTAL

enum { REFUSED, KEEP_HEAP, UPGRADE, DOWNGRADE, DERIVED };
enum { CARRY, INITIALIZE };
enum { PROTOCOL = 3, CONTROL = 5, CONSTANT = 7 };

/* ---------------------------------------------------------------- vectors */

static I call(const char* rule, const I* v) {
#define RULE(name, ...) if (strcmp(rule, name) == 0) return __VA_ARGS__
    RULE("image", upgrade_image_valid(v[0], v[1], v[2], v[3]));
    RULE("seam", upgrade_seam_compatible(v[0], v[1], v[2], v[3], v[4], v[5]));
    RULE("heap", upgrade_keeps_heap(v[0], v[1], v[2], v[3], v[4], v[5]));
    RULE("old", upgrade_old_field(v[0], v[1]));
    RULE("new", upgrade_new_field(v[0], v[1]));
    RULE("plan", upgrade_plan(v[0], v[1], v[2], v[3], v[4]));
    RULE("return", upgrade_can_return(v[0]));
    RULE("traffic", upgrade_traffic_allowed(v[0], v[1], v[2]));
    RULE("failure", upgrade_after_failure(v[0], v[1]));
    RULE("mail", upgrade_mail(v[0], v[1], v[2]));
#undef RULE
    fprintf(stderr, "unknown rule '%s' in the vectors\n", rule);
    abort();
}

static void vectors(const char* path) {
    static const struct { const char* rule; int inputs; } rules[] = {
        {"image", 4}, {"seam", 6}, {"heap", 6}, {"old", 2}, {"new", 2},
        {"plan", 5}, {"return", 1}, {"traffic", 3}, {"failure", 2}, {"mail", 3}};
    enum { RULES = sizeof rules / sizeof *rules };
    int seen[RULES] = {0}, rows = 0;
    FILE* f = fopen(path, "r");
    CHECK(f);
    char line[256], rule[16];
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#' || line[0] == '\n') continue;
        I v[7];
        const int words = sscanf(line, "%15s %" SCNd64 " %" SCNd64 " %" SCNd64 " %" SCNd64 " %" SCNd64
                                 " %" SCNd64 " %" SCNd64, rule, v, v + 1, v + 2, v + 3, v + 4, v + 5, v + 6);
        int r = 0;
        while (r < RULES && strcmp(rules[r].rule, rule) != 0) ++r;
        CHECK(r < RULES && words == rules[r].inputs + 2);
        if (call(rule, v) != v[rules[r].inputs]) {
            fprintf(stderr, "ATTO_STDLIB_DEPLOY_UPGRADE_FAIL vector: %s", line);
            abort();
        }
        ++seen[r];
        ++rows;
    }
    fclose(f);
    for (int r = 0; r < RULES; ++r) CHECK(seen[r] > 0);
    printf("ATTO_UPGRADE_RULES_VECTORS_PASS rows=%d\n", rows);
}

/* --------------------------------------------------------------- schemas */

typedef struct { uint64_t name, type, constant; } Field;
typedef struct { int count; Field field[2]; } Schema;
static Schema schemas[84];
static int schema_count;

/* One or two fields out of two names, three types, with or without a constant. */
static void make_schemas(void) {
    Field all[12];
    for (uint64_t i = 0; i < 12; ++i) all[i] = (Field){i / 6 + 1, i % 3, i / 3 % 2};
    for (int i = 0; i < 12; ++i) {
        schemas[schema_count++] = (Schema){1, {all[i]}};
        for (int j = 0; j < 12; ++j)
            if (all[i].name != all[j].name) schemas[schema_count++] = (Schema){2, {all[i], all[j]}};
    }
    CHECK(schema_count == 84);
}

/* Like a real ID: uses the sign bit of the int the rules receive. */
static uint64_t schema_id(const Schema* s) {
    return UINT64_C(0xF000000000000000) + (uint64_t)(s - schemas);
}
static int find(const Schema* s, uint64_t name) {
    for (int i = 0; i < s->count; ++i) if (s->field[i].name == name) return i;
    return -1;
}
static I new_field(const Schema* from, const Field* f) {
    return upgrade_new_field(find(from, f->name) >= 0, (I)f->constant);
}
static int derivable(const Schema* from, const Schema* to) {
    for (int i = 0; i < from->count; ++i) {
        const int j = find(to, from->field[i].name);
        if (upgrade_old_field(j >= 0, j >= 0 && to->field[j].type == from->field[i].type) > INITIALIZE) return 0;
    }
    for (int j = 0; j < to->count; ++j) if (new_field(from, &to->field[j]) > INITIALIZE) return 0;
    return 1;
}

/* ---------------------------------------------------------------- images */

/* What a live actor's state is made of: field f starts as 10 * name, and every
 * block writes values that tell which block ran and what it was given. */
static const Schema* starting;
static void init(OresActorI64Heap* heap, uint64_t domain, uint64_t epoch) {
    for (int i = 0; i < starting->count; ++i)
        ores_actor_i64_heap_field_init_mutable(heap, domain, epoch, (uint64_t)i, (I)(10 * starting->field[i].name));
}
static I message_one(OresActorI64Heap* h, uint64_t d, uint64_t e, I v) {
    (void)v;
    return ores_actor_i64_heap_field_read(h, d, e, 0) * 1000;
}
static I message_two(OresActorI64Heap* h, uint64_t d, uint64_t e, I v) {
    return message_one(h, d, e, v) + ores_actor_i64_heap_field_read(h, d, e, 1);
}
static I block_value(int reverse, uint64_t at, const I* in, uint64_t count) {
    return (reverse ? 600 : 300) + 50 * (I)at + in[at % count];
}
static int upgrade_block(void* none, const I* in, uint64_t n, I* out, uint64_t m) {
    (void)none;
    for (uint64_t i = 0; i < m; ++i) out[i] = block_value(0, i, in, n);
    return 0;
}
static int downgrade_block(void* none, const I* in, uint64_t n, I* out, uint64_t m) {
    (void)none;
    for (uint64_t i = 0; i < m; ++i) out[i] = block_value(1, i, in, n);
    return 0;
}
static int failing_block(void* none, const I* in, uint64_t n, I* out, uint64_t m) {
    (void)none; (void)in; (void)n; (void)out; (void)m;
    return 1;
}

/* How a block's header lists the other image's fields. */
typedef enum { NO_BLOCK, IN_ORDER, REVERSED, OTHER_HEADER } Header;
static int names(Header h) { return h == IN_ORDER || h == REVERSED; }
static int header_at(Header h, const Schema* s, int i) { return h == REVERSED ? s->count - 1 - i : i; }

typedef struct {
    AttoActorImageV1* image;
    uint64_t header[2][4];
    AttoActorMigrationV1 entry[2];
    AttoActorMigrationsV1 table;
} Image;

static void add_block(Image* x, int reverse, Header h, const Schema* other, AttoActorStateMigrateV1 run) {
    if (h == NO_BLOCK) return;
    uint64_t* words = x->header[x->table.count];
    for (int i = 0; i < other->count; ++i) {
        const Field* f = &other->field[header_at(h, other, i)];
        words[2 * i] = f->name;
        words[2 * i + 1] = f->type;
    }
    if (h == OTHER_HEADER) words[0] = 99;
    x->entry[x->table.count++] = (AttoActorMigrationV1){(uint64_t)reverse, (uint64_t)other->count, words, run};
}

static void make_image(Image* x, const Schema* s, int extra_slots, uint64_t protocol, uint64_t control, uint64_t flags) {
    const uint64_t count = (uint64_t)s->count;
    const AttoActorCodeAbiV1 abi = {ATTO_ACTOR_CODE_ABI_MAGIC, ATTO_ACTOR_CODE_ABI_VERSION, count,
        schema_id(s), protocol, flags, control, count + (uint64_t)extra_slots};
    uint64_t table[11] = {count};
    for (int i = 0; i < s->count; ++i)
        memcpy(table + 1 + 5 * i, (uint64_t[]){s->field[i].name, s->field[i].type, 1, s->field[i].constant, CONSTANT},
               5 * sizeof *table);
    OK(atto_actor_image_static_v1("Counter", &abi, table, init, s->count == 1 ? message_one : message_two, &x->image));
    x->table.entries = x->entry;
    if (x->table.count) OK(atto_actor_image_static_migrations_v1(x->image, &x->table));
}
static void retire(Image* x) { OK(atto_actor_image_retire_v1(x->image)); }

/* ----------------------------------------------------- descriptor and seam */

static void descriptors(void) {
    static const I sizes[] = {0, 1, 2, 4095, 4096, 4097};
    int checked = 0;
    for (int f = 0; f < 6; ++f) for (int s = 0; s < 6; ++s)
        for (I control = 0; control < 2; ++control) for (I flags = 0; flags < 4; ++flags) {
            const AttoActorCodeAbiV1 abi = {ATTO_ACTOR_CODE_ABI_MAGIC, ATTO_ACTOR_CODE_ABI_VERSION,
                (uint64_t)sizes[f], 1, 1, (uint64_t)flags, (uint64_t)control, (uint64_t)sizes[s]};
            AttoActorImageV1* image = NULL;
            const AttoDeployStatusV1 st = atto_actor_image_static_v1("Counter", &abi, NULL, init, message_one, &image);
            CHECK(st == (upgrade_image_valid(sizes[f], sizes[s], control, flags) ? ATTO_DEPLOY_OK : ATTO_DEPLOY_INVALID_ARTIFACT));
            if (image) OK(atto_actor_image_retire_v1(image));
            ++checked;
        }
    /* An image that suspends may not even be the running one of a cohort. */
    int seams = 0;
    for (uint64_t x = 0; x < 64; ++x) {
        const uint64_t a[] = {PROTOCOL + (x & 1), CONTROL + (x >> 1 & 1), x >> 2 & 1};
        const uint64_t b[] = {PROTOCOL + (x >> 3 & 1), CONTROL + (x >> 4 & 1), x >> 5 & 1};
        Image stable = {0}, candidate = {0};
        make_image(&stable, &schemas[0], 0, a[0], a[1], a[2]);
        make_image(&candidate, &schemas[0], 0, b[0], b[1], b[2]);
        AttoActorCohortV1* cohort = NULL;
        AttoDeployStatusV1 st = atto_actor_cohort_open_v1(stable.image, 1, 1, &cohort);
        if (st == ATTO_DEPLOY_OK) {
            st = atto_actor_cohort_stage_v1(cohort, candidate.image);
            atto_actor_cohort_close_v1(cohort);
        }
        const I seam = upgrade_seam_compatible((I)a[0], (I)a[1], (I)a[2], (I)b[0], (I)b[1], (I)b[2]);
        CHECK(st == (seam ? ATTO_DEPLOY_OK : ATTO_DEPLOY_INCOMPATIBLE));
        seams += (int)seam;
        retire(&candidate);
        retire(&stable);
    }
    CHECK(seams == 4);
    printf("ATTO_UPGRADE_RULES_DESCRIPTOR_PASS descriptors=%d seams=64\n", checked);
}

/* ------------------------------------------------------------ live actors */

static uint64_t sent;
static OresSourceActorId spawn(const Schema* s) {
    starting = s;
    const OresSourceActorId id =
        oreslang_source_actor_spawn_id(init, s->count == 1 ? message_one : message_two, (uint64_t)s->count);
    CHECK(oreslang_source_actor_wait_ready_blocking_id(id) == ORES_SOURCE_ACTOR_STARTUP_READY);
    sent = 0;
    return id;
}
static I ask(OresSourceActorId id) {
    OresSourceActorMessageReceipt r;
    CHECK(oreslang_source_actor_try_send_id(id, 0));
    ++sent;
    for (int t = 0; t < 200000; ++t) {
        CHECK(oreslang_source_actor_message_receipt_id(id, &r));
        if (r.processed_callbacks == sent) break;
        nanosleep(&(struct timespec){0, 50000}, NULL);
    }
    CHECK(r.processed_callbacks == sent && r.failed_messages == 0);
    return r.last_success_result;
}
static I reply(int count, const I* state) { return state[0] * 1000 + (count == 2 ? state[1] : 0); }

/* The state the rules promise, from the plan and the per-field answers. */
static I promised(const Schema* from, const Schema* to, I plan, Header up, Header down) {
    I old[2], in[2], state[2] = {0};
    for (int i = 0; i < from->count; ++i) old[i] = (I)(10 * from->field[i].name);
    switch (plan) {
        case KEEP_HEAP: return reply(from->count, old);
        case UPGRADE:
            for (int i = 0; i < from->count; ++i) in[i] = old[header_at(up, from, i)];
            for (int j = 0; j < to->count; ++j) state[j] = block_value(0, (uint64_t)j, in, (uint64_t)from->count);
            break;
        case DOWNGRADE:
            for (int j = 0; j < to->count; ++j)
                state[header_at(down, to, j)] = block_value(1, (uint64_t)j, old, (uint64_t)from->count);
            break;
        default:
            for (int j = 0; j < to->count; ++j)
                state[j] = new_field(from, &to->field[j]) == CARRY ? old[find(from, to->field[j].name)] : CONSTANT;
    }
    return reply(to->count, state);
}

/* ----------------------------------------------------- staging and traffic */

/* Blocks: `up` and `back` are the candidate's `upgrade from` and `downgrade to`
 * the running schema; `down` and `up_again` are the running image's
 * `downgrade to` and `upgrade from` the candidate's schema. */
typedef struct { Header up, back, down, up_again; int extra_slots; } Change;
static const Change changes[] = {
    {0}, {.extra_slots = 1},
    {.up = IN_ORDER}, {.up = REVERSED}, {.up = OTHER_HEADER},
    {.down = IN_ORDER}, {.down = REVERSED}, {.down = OTHER_HEADER},
    {.up = IN_ORDER, .down = IN_ORDER}, {.up = OTHER_HEADER, .down = REVERSED},
    {.back = IN_ORDER}, {.back = OTHER_HEADER}, {.up_again = REVERSED},
    {.up = REVERSED, .back = IN_ORDER}, {.up = IN_ORDER, .up_again = IN_ORDER},
    {.up = IN_ORDER, .back = IN_ORDER, .extra_slots = 1}};
enum { CHANGES = sizeof changes / sizeof *changes };

static long traffic_checks;
static void traffic(AttoActorCohortV1* cohort, I can_return) {
    /* From 0, each of the 16 steps between these four shares once if all are
     * allowed. Without a way back: every step from 0 and from ALL. */
    static const uint32_t steps[] = {0, 1, 0, 9999, 0, ALL, 1, 1, 9999, 1, ALL, 9999, 9999, ALL, ALL, 0};
    uint64_t epoch = 1;
    uint32_t now = 0;
    for (int k = 0; k < 16; ++k) {
        const uint32_t next = steps[k];
        const int allowed = upgrade_traffic_allowed(now, next, can_return) != 0;
        const AttoDeployStatusV1 st = atto_actor_cohort_set_traffic_v1(cohort, next, epoch, NULL);
        CHECK(st == (allowed ? ATTO_DEPLOY_OK : ATTO_DEPLOY_ROLLBACK_UNAVAILABLE));
        if (allowed) { now = next; ++epoch; }
        ++traffic_checks;
    }
}

static long plans[5], live[5];
static void decide(int p, int q, const Change* change, int run_live) {
    const Schema *from = &schemas[p], *to = &schemas[q];
    Image stable = {0}, candidate = {0};
    add_block(&stable, 1, change->down, to, downgrade_block);
    add_block(&stable, 0, change->up_again, to, upgrade_block);
    add_block(&candidate, 0, change->up, from, upgrade_block);
    add_block(&candidate, 1, change->back, from, downgrade_block);
    make_image(&stable, from, 0, PROTOCOL, CONTROL, 0);
    make_image(&candidate, to, change->extra_slots, PROTOCOL, CONTROL, 0);

    const I a = (I)schema_id(from), b = (I)schema_id(to), slots = to->count + change->extra_slots;
    const I seam = upgrade_seam_compatible(PROTOCOL, CONTROL, 0, PROTOCOL, CONTROL, 0);
    const I plan = upgrade_plan(seam, upgrade_keeps_heap(a, from->count, from->count, b, to->count, slots),
                                names(change->up), names(change->down), derivable(from, to));
    const I back = upgrade_plan(seam, upgrade_keeps_heap(b, to->count, slots, a, from->count, from->count),
                                names(change->up_again), names(change->back), derivable(to, from));
    CHECK(plan >= REFUSED && plan <= DERIVED);
    ++plans[plan];

    AttoActorCohortV1* cohort = NULL;
    OK(atto_actor_cohort_open_v1(stable.image, 1, 1, &cohort));
    OresSourceActorId id = 0;
    run_live = run_live && plan != REFUSED;
    if (run_live) {
        id = spawn(from);
        OK(atto_actor_cohort_add_v1(cohort, id, 11));
        CHECK(ask(id) == promised(from, from, KEEP_HEAP, NO_BLOCK, NO_BLOCK));
    }
    const AttoDeployStatusV1 st = atto_actor_cohort_stage_v1(cohort, candidate.image);
    if (st != (plan ? ATTO_DEPLOY_OK : ATTO_DEPLOY_INCOMPATIBLE)) {
        fprintf(stderr, "schemas %d -> %d, change %d: rules say %d, runtime %d\n",
                p, q, (int)(change - changes), (int)plan, (int)st);
        abort();
    }
    if (run_live) {
        OK(atto_actor_cohort_set_traffic_v1(cohort, ALL, 1, NULL));
        const I got = ask(id), want = promised(from, to, plan, change->up, change->down);
        if (got != want || atto_source_actor_route_failure_v1(id)) {
            fprintf(stderr, "schemas %d -> %d, change %d, plan %d: state %" PRId64 ", rules promise %" PRId64 "\n",
                    p, q, (int)(change - changes), (int)plan, got, want);
            abort();
        }
        oreslang_source_actor_stop_id(id);
        ++live[plan];
    } else if (plan != REFUSED) {
        traffic(cohort, upgrade_can_return(back));
    }
    atto_actor_cohort_close_v1(cohort);
    retire(&candidate);
    retire(&stable);
}

static void staging(void) {
    for (int p = 0; p < schema_count; ++p) for (int q = 0; q < schema_count; ++q)
        for (int c = 0; c < CHANGES; ++c) decide(p, q, &changes[c], 0);
    for (int k = REFUSED; k <= DERIVED; ++k) CHECK(plans[k] > 0);
    printf("ATTO_UPGRADE_RULES_STAGING_PASS refused=%ld keep_heap=%ld upgrade=%ld downgrade=%ld derived=%ld traffic=%ld\n",
           plans[REFUSED], plans[KEEP_HEAP], plans[UPGRADE], plans[DOWNGRADE], plans[DERIVED], traffic_checks);
}

static void live_state(void) {
    for (int p = 0; p < schema_count; ++p) for (int q = 0; q < schema_count; ++q)
        for (int c = 0; c < CHANGES; ++c)
            if (p == q || (p * 31 + q * 7 + c) % 53 == 0) decide(p, q, &changes[c], 1);
    for (int k = KEEP_HEAP; k <= DERIVED; ++k) CHECK(live[k] > 0);
    printf("ATTO_UPGRADE_RULES_LIVE_PASS keep_heap=%ld upgrade=%ld downgrade=%ld derived=%ld\n",
           live[KEEP_HEAP], live[UPGRADE], live[DOWNGRADE], live[DERIVED]);
}

/* ------------------------------------------------------- failed migrations */

/* The block from `from` to `to` fails, `to` is promoted anyway, and then `next`
 * is deployed. The actor still runs `from`. */
static int after_failure(const Schema* from, const Schema* to, const Schema* next) {
    Image first = {0}, second = {0}, third = {0};
    add_block(&second, 0, IN_ORDER, from, failing_block);
    add_block(&third, 0, IN_ORDER, to, upgrade_block);
    make_image(&first, from, 0, PROTOCOL, CONTROL, 0);
    make_image(&second, to, 0, PROTOCOL, CONTROL, 0);
    make_image(&third, next, 0, PROTOCOL, CONTROL, 0);
    AttoActorCohortV1* cohort = NULL;
    OK(atto_actor_cohort_open_v1(first.image, 1, 1, &cohort));
    const OresSourceActorId id = spawn(from);
    OK(atto_actor_cohort_add_v1(cohort, id, 11));
    const I untouched = ask(id);
    OK(atto_actor_cohort_stage_v1(cohort, second.image));
    OK(atto_actor_cohort_set_traffic_v1(cohort, ALL, 1, NULL));
    CHECK(ask(id) == untouched);
    CHECK(atto_source_actor_route_failure_v1(id) == ATTO_ACTOR_HEAP_UPGRADE_DECLINED);
    OK(atto_actor_cohort_promote_v1(cohort, 2, NULL));
    OK(atto_actor_cohort_stage_v1(cohort, third.image));
    const int accepts = upgrade_after_failure((I)schema_id(from), (I)schema_id(next)) != 0;
    CHECK(atto_actor_cohort_set_traffic_v1(cohort, ALL, 3, NULL) == (accepts ? ATTO_DEPLOY_OK : ATTO_DEPLOY_INCOMPATIBLE));
    CHECK(ask(id) == untouched);
    CHECK((atto_source_actor_route_failure_v1(id) == 0) == accepts);
    oreslang_source_actor_stop_id(id);
    atto_actor_cohort_close_v1(cohort);
    retire(&third);
    retire(&second);
    retire(&first);
    return accepts;
}

static void failures(void) {
    int accepted = 0, refused = 0;
    for (int p = 0; p < schema_count; p += 7) {
        const int q = (p + 29) % schema_count;
        for (int n = 0; n < schema_count; ++n) {
            if (n != p && n != q && (n + p) % 5) continue;
            ++*(after_failure(&schemas[p], &schemas[q], &schemas[n]) ? &accepted : &refused);
        }
    }
    CHECK(accepted == 12 && refused > accepted);
    printf("ATTO_UPGRADE_RULES_FAILURE_PASS accepted=%d refused=%d\n", accepted, refused);
}

int main(int argc, char** argv) {
    CHECK(argc == 2);
    make_schemas();
    vectors(argv[1]);
    descriptors();
    staging();
    live_state();
    failures();
    printf("ATTO_STDLIB_DEPLOY_UPGRADE_GUEST_PASS\n");
    return 0;
}
