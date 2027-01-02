/* Hot upgrade, memory side (v1): in-place adoption, failure-atomic state
 * migration, and fencing of every token minted by the old heap.
 * Prints the backend-neutral golden vector compared against
 * tests/fixtures/actor_heap_upgrade_golden_v1.txt. Link with
 * -Wl,--wrap=calloc,--wrap=free (allocation failure injection and a check
 * that every freed block was scrubbed). */
#include "oreslang/runtime/ActorOwnedI64Heap.h"
#include <assert.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

enum { TRACKED = 32 };
static unsigned fail_next, scrubbed_frees;
static struct { void* ptr; size_t size; } live[TRACKED];
void* __real_calloc(size_t, size_t);
void __real_free(void*);
void* __wrap_calloc(size_t n, size_t s) {
    if (fail_next && --fail_next == 0) return NULL;
    void* p = __real_calloc(n, s);
    assert(p);
    unsigned i = 0;
    while (i < TRACKED && live[i].ptr) ++i;
    assert(i < TRACKED);
    live[i].ptr = p;
    live[i].size = n * s;
    return p;
}
void __wrap_free(void* p) {
    if (!p) return;
    unsigned i = 0;
    while (i < TRACKED && live[i].ptr != p) ++i;
    if (i < TRACKED) {
        const volatile unsigned char* bytes = p;
        for (size_t j = 0; j < live[i].size; ++j) assert(bytes[j] == 0);
        live[i].ptr = NULL;
        ++scrubbed_frees;
    }
    __real_free(p);
}
static unsigned outstanding(void) {
    unsigned n = 0;
    for (unsigned i = 0; i < TRACKED; ++i) n += live[i].ptr != NULL;
    return n;
}

typedef struct { OresActorI64Heap* heap; unsigned calls; int decline; } Ctx;

/* v1 {count, total, limit} -> v2 {count, total, limit*2, version=99} */
static int to_v2(void* raw, const int64_t* old_fields, uint64_t old_count,
                 int64_t* new_fields, uint64_t new_count) {
    Ctx* ctx = raw;
    ++ctx->calls;
    OresActorTurn turn;
    /* The old heap is fenced while the transform runs. */
    assert(!ores_actor_i64_heap_try_enter(ctx->heap, 7, 1, &turn));
    if (ctx->decline) return 1;
    assert(old_count == 3 && new_count == 4);
    new_fields[0] = old_fields[0];
    new_fields[1] = old_fields[1];
    new_fields[2] = old_fields[2] * 2;
    new_fields[3] = 99;
    return 0;
}

static void line(const char* name, int status) { printf("%s %d\n", name, status); }

/* Runs fn in a child; requires SIGABRT (a fenced token must not validate). */
static int aborts(void (*fn)(void*), void* arg) {
    fflush(stdout);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        fn(arg);
        _exit(0);
    }
    int st = 0;
    assert(waitpid(pid, &st, 0) == pid);
    return WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT;
}
typedef struct { OresActorI64Heap* heap; OresActorSlot slot; uint64_t inc; } Probe;
static void stale_slot_read(void* raw) {
    Probe* p = raw;
    OresActorTurn t = ores_actor_i64_heap_enter(p->heap, 7, 2);
    (void)ores_actor_i64_heap_read(p->heap, t, p->slot);
}
static void stale_incarnation_enter(void* raw) {
    Probe* p = raw;
    (void)ores_actor_i64_heap_enter(p->heap, 7, p->inc);
}
/* Same-incarnation upgrade: the incarnation still admits, but a slot minted
 * by the old heap's domain must not. */
static void same_inc_stale_slot_read(void* raw) {
    Probe* p = raw;
    OresActorTurn t = ores_actor_i64_heap_enter(p->heap, 7, p->inc);
    (void)ores_actor_i64_heap_read(p->heap, t, p->slot);
}
/* {a, b} -> {a, b, a + b}: a schema change that keeps the incarnation. */
static int add_sum(void* raw, const int64_t* old_fields, uint64_t old_count,
                   int64_t* new_fields, uint64_t new_count) {
    (void)raw;
    assert(old_count == 2 && new_count == 3);
    new_fields[0] = old_fields[0];
    new_fields[1] = old_fields[1];
    new_fields[2] = old_fields[0] + old_fields[1];
    return 0;
}
static void stale_turn_field_read(void* raw) {
    Probe* p = raw;
    OresActorTurn t = ores_actor_i64_heap_enter(p->heap, 7, 2);
    (void)t;
    (void)ores_actor_i64_heap_field_read(p->heap, p->slot.domain, 1, 0);
}

int main(void) {
    static const unsigned char v2_mutable[4] = {1, 0, 1, 1};
    OresActorI64Heap* heap = ores_actor_i64_heap_open(7, 1, 8);
    Ctx ctx = {heap, 0, 0};
    OresActorI64Heap* out = (OresActorI64Heap*) 1;

    line("adopt.before_first_turn", atto_actor_heap_adopt_v1(heap, 7, 1, 3));
    OresActorTurn t = ores_actor_i64_heap_enter(heap, 7, 1);
    ores_actor_i64_heap_field_init_mutable(heap, t.domain, t.epoch, 0, 10);
    ores_actor_i64_heap_field_init(heap, t.domain, t.epoch, 1, 20);
    ores_actor_i64_heap_field_init_mutable(heap, t.domain, t.epoch, 2, 30);
    line("adopt.in_turn", atto_actor_heap_adopt_v1(heap, 7, 1, 3));
    line("migrate.in_turn", atto_actor_heap_migrate_v1(heap, 7, 1, 2, 8, 4, v2_mutable, to_v2, &ctx, &out));
    assert(out == NULL);
    ores_actor_i64_heap_leave(heap, t);

    line("adopt.same_shape", atto_actor_heap_adopt_v1(heap, 7, 1, 3));
    line("adopt.field_count_mismatch", atto_actor_heap_adopt_v1(heap, 7, 1, 2));
    line("adopt.wrong_incarnation", atto_actor_heap_adopt_v1(heap, 7, 9, 3));
    line("migrate.wrong_actor", atto_actor_heap_migrate_v1(heap, 8, 1, 2, 8, 4, v2_mutable, to_v2, &ctx, &out));
    line("migrate.fields_exceed_capacity", atto_actor_heap_migrate_v1(heap, 7, 1, 2, 3, 4, v2_mutable, to_v2, &ctx, &out));

    /* A suspended read loan pins the heap: neither call may proceed. */
    t = ores_actor_i64_heap_enter(heap, 7, 1);
    OresActorSlot field1 = {t.domain, 1, 1};
    OresActorLoan loan = ores_actor_i64_heap_borrow(heap, t, field1);
    ores_actor_i64_heap_leave(heap, t);
    line("adopt.loan_outstanding", atto_actor_heap_adopt_v1(heap, 7, 1, 3));
    line("migrate.loan_outstanding", atto_actor_heap_migrate_v1(heap, 7, 1, 2, 8, 4, v2_mutable, to_v2, &ctx, &out));
    ores_actor_i64_heap_release(heap, loan);

    /* An outstanding I/O completion pins it the same way. Migration frees the
     * old heap, so admitting it here would pull storage from under that owner. */
    t = ores_actor_i64_heap_enter(heap, 7, 1);
    OresActorExternalLease lease = ores_actor_i64_heap_external_acquire(heap, t);
    ores_actor_i64_heap_leave(heap, t);
    assert(atto_actor_heap_adopt_v1(heap, 7, 1, 3) == ATTO_ACTOR_HEAP_UPGRADE_BUSY);
    assert(atto_actor_heap_migrate_v1(heap, 7, 1, 2, 8, 4, v2_mutable, to_v2, &ctx, &out)
           == ATTO_ACTOR_HEAP_UPGRADE_BUSY);
    assert(out == NULL);
    ores_actor_i64_heap_external_release(heap, &lease);
    assert(atto_actor_heap_adopt_v1(heap, 7, 1, 3) == ATTO_ACTOR_HEAP_UPGRADE_OK);

    /* A live temporary cannot be translated: migrate fails closed, adopt
     * keeps the same heap so its reference stays valid. */
    t = ores_actor_i64_heap_enter(heap, 7, 1);
    OresActorSlot temp = ores_actor_i64_heap_new(heap, t, 5);
    ores_actor_i64_heap_leave(heap, t);
    line("adopt.live_temporary", atto_actor_heap_adopt_v1(heap, 7, 1, 3));
    line("migrate.live_temporary", atto_actor_heap_migrate_v1(heap, 7, 1, 2, 8, 4, v2_mutable, to_v2, &ctx, &out));
    t = ores_actor_i64_heap_enter(heap, 7, 1);
    ores_actor_i64_heap_drop(heap, t, temp);
    ores_actor_i64_heap_leave(heap, t);
    assert(ctx.calls == 0);

    /* Declined transform: old heap intact and admissible. */
    ctx.decline = 1;
    line("migrate.declined", atto_actor_heap_migrate_v1(heap, 7, 1, 2, 8, 4, v2_mutable, to_v2, &ctx, &out));
    assert(out == NULL && ctx.calls == 1);
    ctx.decline = 0;
    /* Each of the three up-front allocations may fail; nothing changes. */
    for (unsigned k = 1; k <= 3; ++k) {
        fail_next = k;
        char name[40];
        snprintf(name, sizeof name, "migrate.no_memory.%u", k);
        line(name, atto_actor_heap_migrate_v1(heap, 7, 1, 2, 8, 4, v2_mutable, to_v2, &ctx, &out));
        assert(out == NULL && fail_next == 0);
    }
    assert(ctx.calls == 1);
    /* Declared staging budget (CBC21 HU14): one byte short is refused before
     * anything is allocated or the transform runs; the exact size is admitted
     * below by migrate.ok's budgeted twin. */
    const uint64_t staged = atto_actor_heap_migrate_staged_bytes_v1(heap, 8, 4);
    assert(staged != 0 && atto_actor_heap_migrate_staged_bytes_v1(heap, 8, 9) == 0);
    line("migrate.over_budget", atto_actor_heap_migrate_budgeted_v1(heap, 7, 1, 2, 8, 4, v2_mutable, to_v2, &ctx, staged - 1, &out));
    assert(out == NULL && ctx.calls == 1);
    t = ores_actor_i64_heap_enter(heap, 7, 1);
    printf("v1.fields %lld %lld %lld\n",
           (long long) ores_actor_i64_heap_field_read(heap, t.domain, t.epoch, 0),
           (long long) ores_actor_i64_heap_field_read(heap, t.domain, t.epoch, 1),
           (long long) ores_actor_i64_heap_field_read(heap, t.domain, t.epoch, 2));
    ores_actor_i64_heap_leave(heap, t);
    const uint64_t old_domain = t.domain;

    /* Schema change: v1 (3 fields) -> v2 (4 fields), new incarnation. */
    const unsigned before = outstanding();
    line("migrate.ok", atto_actor_heap_migrate_budgeted_v1(heap, 7, 1, 2, 8, 4, v2_mutable, to_v2, &ctx, staged, &out));
    assert(out && out != heap && ctx.calls == 2);
    assert(outstanding() == before); /* old heap + both buffers freed, new one live */
    OresActorI64Heap* v2 = out;
    t = ores_actor_i64_heap_enter(v2, 7, 2);
    assert(t.domain != old_domain);
    ores_actor_i64_heap_field_write(v2, t.domain, t.epoch, 3, 100);
    printf("v2.fields %lld %lld %lld %lld\n",
           (long long) ores_actor_i64_heap_field_read(v2, t.domain, t.epoch, 0),
           (long long) ores_actor_i64_heap_field_read(v2, t.domain, t.epoch, 1),
           (long long) ores_actor_i64_heap_field_read(v2, t.domain, t.epoch, 2),
           (long long) ores_actor_i64_heap_field_read(v2, t.domain, t.epoch, 3));
    ores_actor_i64_heap_leave(v2, t);
    line("adopt.v2_same_shape", atto_actor_heap_adopt_v1(v2, 7, 2, 4));

    /* Fences: tokens and incarnations from the old heap never validate. */
    Probe slot_probe = {v2, {old_domain, 0, 1}, 0};
    Probe inc_probe = {v2, {0, 0, 0}, 1};
    Probe turn_probe = {v2, {old_domain, 0, 0}, 0};
    printf("fence.old_slot_aborts %d\n", aborts(stale_slot_read, &slot_probe));
    printf("fence.old_incarnation_aborts %d\n", aborts(stale_incarnation_enter, &inc_probe));
    printf("fence.old_turn_aborts %d\n", aborts(stale_turn_field_read, &turn_probe));

    /* Migration before the first turn: empty heap, transform not called,
     * the new code initializes its own fields. */
    OresActorI64Heap* fresh = ores_actor_i64_heap_open(7, 1, 4);
    ctx.heap = fresh;
    line("migrate.before_first_turn", atto_actor_heap_migrate_v1(fresh, 7, 1, 2, 4, 4, v2_mutable, to_v2, &ctx, &out));
    assert(ctx.calls == 2);
    t = ores_actor_i64_heap_enter(out, 7, 2);
    ores_actor_i64_heap_field_init(out, t.domain, t.epoch, 0, 1);
    ores_actor_i64_heap_leave(out, t);
    OresActorI64Heap* fresh_v2 = out;

    /* #662 §1: a code/schema upgrade keeps the incarnation (only restart
     * changes it). new_incarnation == incarnation is allowed; the fresh
     * domain alone fences every token minted by the old heap. */
    static const unsigned char sum_mutable[3] = {1, 1, 0};
    OresActorI64Heap* same = ores_actor_i64_heap_open(7, 5, 4);
    t = ores_actor_i64_heap_enter(same, 7, 5);
    ores_actor_i64_heap_field_init_mutable(same, t.domain, t.epoch, 0, 3);
    ores_actor_i64_heap_field_init_mutable(same, t.domain, t.epoch, 1, 4);
    ores_actor_i64_heap_leave(same, t);
    const uint64_t same_old_domain = t.domain;
    line("migrate.same_incarnation", atto_actor_heap_migrate_v1(same, 7, 5, 5, 4, 3, sum_mutable, add_sum, NULL, &out));
    OresActorI64Heap* same_v2 = out;
    t = ores_actor_i64_heap_enter(same_v2, 7, 5);
    assert(t.domain != same_old_domain);
    printf("same_incarnation.fields %lld %lld %lld\n",
           (long long) ores_actor_i64_heap_field_read(same_v2, t.domain, t.epoch, 0),
           (long long) ores_actor_i64_heap_field_read(same_v2, t.domain, t.epoch, 1),
           (long long) ores_actor_i64_heap_field_read(same_v2, t.domain, t.epoch, 2));
    ores_actor_i64_heap_leave(same_v2, t);
    Probe same_probe = {same_v2, {same_old_domain, 0, 1}, 5};
    printf("fence.same_incarnation_old_slot_aborts %d\n", aborts(same_inc_stale_slot_read, &same_probe));
    ores_actor_i64_heap_retire(same_v2);
    assert(ores_actor_i64_heap_try_destroy(same_v2));

    ores_actor_i64_heap_retire(v2);
    line("adopt.retired", atto_actor_heap_adopt_v1(v2, 7, 2, 4));
    line("migrate.retired", atto_actor_heap_migrate_v1(v2, 7, 2, 3, 8, 4, v2_mutable, to_v2, &ctx, &out));
    assert(ores_actor_i64_heap_try_destroy(v2));
    ores_actor_i64_heap_retire(fresh_v2);
    assert(ores_actor_i64_heap_try_destroy(fresh_v2));
    assert(outstanding() == 0);
    printf("ATTO_ACTOR_HEAP_UPGRADE_V1_PASS scrubbed_frees=%u\n", scrubbed_frees);
    return 0;
}
