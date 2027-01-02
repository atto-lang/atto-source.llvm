#include "oreslang/runtime/NativeRecordRegion.h"
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>
#define require(c) do { if (!(c)) { fprintf(stderr, "record region: line %d: %s\n", __LINE__, #c); abort(); } } while (0)
static void* foreign_root(void* argument) {
    const int64_t foreign = *(int64_t*)argument;
    const int64_t value = 29;
    require(ores_record_region_begin() == 0);
    int64_t own = ores_record_new(1, 1, &value);
    require(own != foreign && ores_record_get(own, 1, 0) == 29);
    require(ores_record_get(foreign, 1, 0) == 0);
    require(ores_record_set(foreign, 1, 0, 99) == 1);
    require(ores_record_region_end() == 1);
    return NULL;
}
/* Independent cross-thread negative: a failed read must not mask a
 * missing write-isolation check. This thread attempts the write FIRST. */
static void* foreign_write_only(void* argument) {
    const int64_t foreign = *(int64_t*)argument;
    const int64_t local_value = 17;
    require(ores_record_region_begin() == 0);
    int64_t own = ores_record_new_mutable(1, 1, &local_value, 1);
    require(own != foreign);
    require(ores_record_set(foreign, 1, 0, 99) == 1);
    require(ores_record_region_end() == 1);
    return NULL;
}
typedef struct {
    OresRecordRegionRootHolder* holder;
    int64_t persistent;
    int64_t scratch;
    _Atomic int phase;
} RootProbe;

static void* migrate_root(void* argument) {
    RootProbe* probe = argument;
    const int64_t value = 17;
    require(ores_record_region_root_attach(probe->holder) == 1);
    require(ores_record_get(probe->persistent, 1, 0) == 42);
    require(ores_record_region_scratch_begin() == 1);
    probe->scratch = ores_record_new_mutable(1, 1, &value, 1);
    require(probe->scratch != 0 && probe->scratch != probe->persistent);
    require(ores_record_get(probe->persistent, 1, 0) == 42);
    require(ores_record_set(probe->scratch, 1, 0, 29) == 0);
    atomic_store_explicit(&probe->phase, 1, memory_order_release);
    while (atomic_load_explicit(&probe->phase, memory_order_acquire) != 2) sched_yield();
    /* A real suspended turn may migrate with a live scratch region. */
    require(ores_record_region_root_detach(probe->holder) == 1);
    return NULL;
}

static void root_holder_profile(void) {
    OresRecordRegionRootHolder* holder = NULL;
    const int64_t value = 42;
    require(ores_record_region_root_create(NULL) == 0);
    require(ores_record_region_root_create(&holder) == 1 && holder);
    require(ores_record_region_root_create(&holder) == 0);
    require(ores_record_region_begin() == 0);
    require(ores_record_region_root_attach(holder) == 0);
    require(ores_record_region_end() == 0);
    require(ores_record_region_root_attach(holder) == 1);
    int64_t persistent = ores_record_new_mutable(1, 1, &value, 1);
    require(persistent != 0);
    require(ores_record_region_root_attach(holder) == 0);
    require(ores_record_region_root_drop(holder) == 0);
    require(ores_record_region_root_detach(holder) == 1);
    require(ores_record_region_root_detach(holder) == 0);

    RootProbe probe = {.holder = holder, .persistent = persistent, .scratch = 0};
    atomic_init(&probe.phase, 0);
    pthread_t carrier;
    require(pthread_create(&carrier, NULL, migrate_root, &probe) == 0);
    while (atomic_load_explicit(&probe.phase, memory_order_acquire) != 1) sched_yield();
    require(ores_record_region_root_attach(holder) == 0);
    require(ores_record_region_root_drop(holder) == 0);
    atomic_store_explicit(&probe.phase, 2, memory_order_release);
    require(pthread_join(carrier, NULL) == 0);

    require(ores_record_region_root_attach(holder) == 1);
    require(ores_record_get(probe.scratch, 1, 0) == 29);
    require(ores_record_get(persistent, 1, 0) == 42);
    require(ores_record_region_scratch_begin() == 0);
    require(ores_record_region_scratch_end() == 1);
    require(ores_record_region_scratch_end() == 0);
    /* A freshly allocated same-index scratch record has a new generation.
     * Stale access poisons only scratch, preserving the persistent root. */
    require(ores_record_region_scratch_begin() == 1);
    int64_t replacement = ores_record_new_mutable(1, 1, &value, 1);
    require(replacement != probe.scratch && replacement != persistent);
    require(ores_record_get(probe.scratch, 1, 0) == 0);
    require(ores_record_region_scratch_end() == 0);
    require(ores_record_get(persistent, 1, 0) == 42);
    /* Scratch must never store a transient or any untyped scalar into the
     * persistent region. A rejected write leaves the root unchanged. */
    require(ores_record_region_scratch_begin() == 1);
    require(ores_record_set(persistent, 1, 0, 99) == 1);
    require(ores_record_region_scratch_end() == 0);
    require(ores_record_get(persistent, 1, 0) == 42);
    require(ores_record_set(persistent, 1, 0, 43) == 0);
    /* The exclusive scalar-only CLI profile may mutate approved scalar
     * fields, retaining the independent immutable-field fence. */
    int64_t immutable = ores_record_new(1, 1, &value);
    require(immutable != 0);
    require(ores_record_region_scratch_begin_exclusive() == 1);
    require(ores_record_set_scalar(persistent, 1, 0, 44) == 0);
    require(ores_record_get(persistent, 1, 0) == 44);
    require(ores_record_set_scalar(immutable, 1, 0, 99) == 1);
    require(ores_record_region_scratch_end() == 0);
    require(ores_record_get(immutable, 1, 0) == 42);
    require(ores_record_set(persistent, 1, 0, 43) == 0);
    require(ores_record_region_root_detach(holder) == 1);

    OresRecordRegionRootHolder* other = NULL;
    require(ores_record_region_root_create(&other) == 1);
    require(ores_record_region_root_attach(other) == 1);
    require(ores_record_get(persistent, 1, 0) == 0);
    require(ores_record_region_root_detach(other) == 1);
    require(ores_record_region_root_drop(other) == 1);
    require(ores_record_region_root_attach(holder) == 1);
    require(ores_record_get(persistent, 1, 0) == 43);
    /* A cancelled parked request may leave scratch active; terminal holder
     * retirement still scrubs both regions exactly once. */
    require(ores_record_region_scratch_begin() == 1);
    require(ores_record_new(1, 1, &value) != 0);
    require(ores_record_region_root_detach(holder) == 1);
    require(ores_record_region_root_drop(holder) == 1);
}

static void interleaved_scratch_profile(void) {
    OresRecordRegionRootHolder *holder = NULL, *other = NULL;
    OresDetachedRecordScratch *first = NULL, *second = NULL;
    const int64_t a = 11, b = 22, root = 33;
    require(ores_record_region_root_create(&holder) == 1);
    require(ores_record_region_root_attach(holder) == 1);
    const int64_t persistent = ores_record_new(1, 1, &root);
    require(ores_record_region_scratch_begin() == 1);
    const int64_t first_record = ores_record_new(1, 1, &a);
    require(ores_record_region_scratch_detach(&first) == 1);
    require(ores_record_region_scratch_begin() == 1);
    const int64_t second_record = ores_record_new(1, 1, &b);
    require(first_record != second_record);
    require(ores_record_region_scratch_attach(&first) == 0);
    require(ores_record_region_scratch_detach(&second) == 1);
    require(ores_record_region_root_detach(holder) == 1);
    require(ores_record_region_root_create(&other) == 1);
    require(ores_record_region_root_attach(other) == 1);
    require(ores_record_region_scratch_attach(&first) == 0);
    require(ores_record_region_root_detach(other) == 1);
    require(ores_record_region_root_drop(other) == 1);
    require(ores_record_region_root_attach(holder) == 1);
    require(ores_record_region_scratch_attach(&second) == 1 && !second);
    require(ores_record_get(second_record, 1, 0) == b);
    require(ores_record_get(persistent, 1, 0) == root);
    require(ores_record_region_scratch_end() == 1);
    require(ores_record_region_scratch_attach(&first) == 1 && !first);
    require(ores_record_get(first_record, 1, 0) == a);
    require(ores_record_region_scratch_end() == 1);
    require(ores_record_region_root_detach(holder) == 1);
    require(ores_record_region_root_drop(holder) == 1);
}

typedef struct {
    int id;
    int* order;
    size_t* count;
} ResourceProbe;

static void record_resource_drop(void* context) {
    ResourceProbe* probe = context;
    probe->order[(*probe->count)++] = probe->id;
}

static void wrong_resource_drop(void* context) {
    (void)context;
    abort();
}

typedef struct {
    OresRecordRegionRootHolder* holder;
    int64_t token;
    ResourceProbe* probe;
} ResourceMigration;

static void* migrate_resource(void* context) {
    ResourceMigration* migration = context;
    require(ores_record_region_root_attach(migration->holder) == 1);
    require(ores_record_resource_borrow(migration->token, 12, record_resource_drop) == migration->probe);
    require(ores_record_region_root_detach(migration->holder) == 1);
    return NULL;
}

static void drop_nothing(void* context) { (void)context; }
/* Rounds of a loop: far more records than a region holds at a time. */
static void round_profile(void) {
    int64_t values[] = {1, 2};
    int context = 0;
    require(ores_record_region_mark() == -1 && !ores_record_region_release(0));
    require(ores_record_region_begin() == 0);
    const int64_t older = ores_record_new(1, 2, values), mark = ores_record_region_mark();
    require(!ores_record_region_release(mark));
    for (int64_t i = 0; i < 200000; ++i) {
        values[0] = i;
        const int64_t one = ores_record_new(2, 1, values), two = ores_record_new(3, 2, values);
        require(ores_record_get(one, 2, 0) == i && ores_record_get(two, 3, 1) == 2);
        require(ores_record_region_release(mark) == 1);
    }
    require(ores_record_get(older, 1, 0) == 1 && ores_record_get(older, 1, 1) == 2);
    /* A record with a native resource stays until the region ends. */
    const int64_t owner = ores_record_new(4, 1, values);
    require(ores_record_resource_attach(owner, 4, &context, drop_nothing) == 1);
    require(!ores_record_region_release(mark) && ores_record_get(owner, 4, 0) == 199999);
    require(ores_record_region_end() == 0);
    /* A mark of another region frees nothing. */
    require(ores_record_region_begin() == 0);
    (void)ores_record_new(1, 2, values);
    require(!ores_record_region_release(mark));
    require(ores_record_region_end() == 0);
}
static void record_resource_profile(void) {
    const int64_t data = 42;
    int order[16] = {0};
    size_t count = 0;
    ResourceProbe first = {1, order, &count};
    ResourceProbe second = {2, order, &count};
    ResourceProbe third = {3, order, &count};

    require(ores_record_region_begin() == 0);
    int64_t explicit = ores_record_new(12, 1, &data);
    int64_t deferred = ores_record_new(12, 1, &data);
    require(ores_record_resource_attach(explicit, 12, &first, record_resource_drop) == 1);
    require(ores_record_resource_attach(deferred, 12, &second, record_resource_drop) == 1);
    for (int i = 0; i < 4096; ++i) require(ores_record_new(5, 1, &data));
    require(ores_record_resource_borrow(explicit, 12, record_resource_drop) == &first);
    require(ores_record_resource_drop(explicit, 12, record_resource_drop) == 1);
    require(count == 1 && order[0] == 1);
    require(ores_record_resource_attach(explicit, 12, &third, record_resource_drop) == 0);
    require(ores_record_region_end() == 1);
    require(count == 2 && order[1] == 2);

    // A retired resource cannot be borrowed or dropped twice. Failed
    // attachment allocation preserves caller ownership.
    require(ores_record_region_begin() == 0);
    int64_t token = ores_record_new(12, 1, &data);
    require(ores_record_resource_attach(token, 12, &third, record_resource_drop) == 1);
    require(ores_record_resource_drop(token, 12, record_resource_drop) == 1);
    require(ores_record_resource_drop(token, 12, record_resource_drop) == 0);
    require(ores_record_region_end() == 1 && count == 3);
    require(ores_record_region_begin() == 0);
    token = ores_record_new(12, 1, &data);
    require(ores_record_resource_borrow(deferred, 12, record_resource_drop) == NULL);
    require(ores_record_region_end() == 1 && count == 3);
    require(ores_record_region_begin() == 0);
    token = ores_record_new(12, 1, &data);
    require(ores_record_resource_attach(token, 12, &first, record_resource_drop) == 1);
    require(ores_record_resource_borrow(token, 12, wrong_resource_drop) == NULL);
    require(ores_record_region_end() == 1 && count == 4);
    require(ores_record_region_begin() == 0);
    token = ores_record_new(12, 1, &data);
    ores_record_test_fail_after(0);
    require(ores_record_resource_attach(token, 12, &second, record_resource_drop) == 0);
    ores_record_test_fail_after(-1);
    require(ores_record_region_end() == 1 && count == 4);

    OresRecordRegionRootHolder* holder = NULL;
    require(ores_record_region_root_create(&holder) == 1);
    require(ores_record_region_root_attach(holder) == 1);
    const int64_t persistent = ores_record_new(12, 1, &data);
    require(ores_record_resource_attach(persistent, 12, &first, record_resource_drop) == 1);
    require(ores_record_region_root_detach(holder) == 1);
    ResourceMigration migration = {holder, persistent, &first};
    pthread_t carrier;
    require(pthread_create(&carrier, NULL, migrate_resource, &migration) == 0);
    require(pthread_join(carrier, NULL) == 0);

    require(ores_record_region_root_attach(holder) == 1);
    require(ores_record_region_scratch_begin() == 1);
    int64_t scratch = ores_record_new(12, 1, &data);
    require(ores_record_resource_attach(scratch, 12, &second, record_resource_drop) == 1);
    require(ores_record_resource_borrow(persistent, 12, record_resource_drop) == NULL);
    require(ores_record_region_scratch_end() == 0 && count == 5 && order[4] == 2);
    require(ores_record_resource_borrow(persistent, 12, record_resource_drop) == &first);
    require(ores_record_region_scratch_begin() == 1);
    int64_t replacement = ores_record_new(12, 1, &data);
    require(replacement != scratch);
    require(ores_record_resource_attach(replacement, 12, &third, record_resource_drop) == 1);
    require(ores_record_resource_borrow(scratch, 12, record_resource_drop) == NULL);
    // Cancellation retires the poisoned live scratch before persistent root.
    require(ores_record_region_root_detach(holder) == 1);
    require(ores_record_region_root_drop(holder) == 1);
    require(count == 7 && order[5] == 3 && order[6] == 1);
}

/* Requests keep opening after 2^31 and 2^32 generations. A handle from exactly
 * 2^32 generations ago must not match, so the checks compare every bit. */
static void wide_generation_profile(void) {
    const uint64_t starts[] = {INT32_MAX - UINT64_C(2), UINT32_MAX - UINT64_C(2)};
    const int64_t values[] = {13, 29};
    OresRecordRegionRootHolder* holder = NULL;
    require(ores_record_region_root_create(&holder) == 1);
    require(ores_record_region_root_attach(holder) == 1);
    const int64_t persistent = ores_record_new(1, 2, values);
    for (unsigned i = 0; i < 2; ++i) {
        ores_record_test_set_generation(starts[i]);
        int64_t previous = 0;
        for (unsigned request = 0; request < 6; ++request) {
            require(ores_record_region_scratch_begin_exclusive() == 1);
            const int64_t record = ores_record_new(1, 2, values);
            require(record > previous && ores_record_get(record, 1, 1) == 29);
            require(ores_record_get(persistent, 1, 0) == 13);
            previous = record;
            int64_t retained = 0;
            require(ores_record_region_retain_flat(record, 1, 2, 0, NULL, &retained) == 1);
            require(retained > 0 && ores_record_get(retained, 1, 1) == 29);
            require(ores_record_region_retire_flat(retained, 1) == 1);
            require(ores_record_region_scratch_end() == 1);
        }
    }
    /* Scratch handle: same slot, generation differs only above bit 31. */
    ores_record_test_set_generation(5);
    require(ores_record_region_scratch_begin_exclusive() == 1);
    const int64_t stale = ores_record_new(1, 2, values);
    require(ores_record_region_scratch_end() == 1);
    ores_record_test_set_generation(5 + (UINT64_C(1) << 32));
    require(ores_record_region_scratch_begin_exclusive() == 1);
    require(ores_record_new(1, 2, values) != stale);
    require(ores_record_check(stale, 1) == 1);
    require(ores_record_region_scratch_end() == 0);
    /* Retained handle: the freed slot is reused, the old handle stays dead. */
    int64_t old_retained = 0, new_retained = 0;
    ores_record_test_set_generation(20);
    require(ores_record_region_scratch_begin_exclusive() == 1);
    int64_t record = ores_record_new(1, 2, values);
    require(ores_record_region_retain_flat(record, 1, 2, 0, NULL, &old_retained) == 1);
    require(ores_record_region_retire_flat(old_retained, 1) == 1);
    ores_record_test_set_generation(21 + (UINT64_C(1) << 32));
    require(ores_record_region_retain_flat(record, 1, 2, 0, NULL, &new_retained) == 1);
    require((old_retained & 0x1ffff) == (new_retained & 0x1ffff) && old_retained != new_retained);
    require(ores_record_check(new_retained, 1) == 0);
    require(ores_record_schema(new_retained) == 1);
    require(ores_record_check(old_retained, 1) == 1);
    require(ores_record_region_scratch_end() == 0);
    require(ores_record_region_root_detach(holder) == 1);
    require(ores_record_region_root_drop(holder) == 1);
    /* The last generation is refused, never wrapped to a used one. */
    ores_record_test_set_generation((UINT64_C(1) << 46) - 2);
    require(ores_record_region_begin() == 0);
    require(ores_record_new(1, 2, values) > 0);
    require(ores_record_region_end() == 0);
    require(ores_record_region_begin() == 1);
    ores_record_test_set_generation(1);
}

static int64_t one_field(int64_t value) { return ores_record_new(1, 1, &value); }
/* What a compiled loop does: free each round, except what its slots hold. */
static void loop_round_profile(void) {
    const int64_t wide[] = {7, 8, 9};
    require(ores_record_round_begin() == 0);
    require(ores_record_region_begin() == 0);
    const int64_t empty_mark = ores_record_round_begin();
    require(empty_mark > 0 && ores_record_round_end(empty_mark, NULL, 0) == 0);
    const int64_t older = one_field(42);
    int64_t mark = ores_record_round_begin();
    int64_t kept[] = {older, 0, 0, 0};
    for (int64_t i = 0; i < 200000; ++i) {
        const int64_t passing = one_field(i);
        const int64_t made = i % 2 ? ores_record_new(2, 3, wide) : one_field(i);
        if (i % 3 == 0) kept[1] = made;           /* moves down */
        if (i % 7 == 0) kept[2] = kept[1];        /* the same record twice */
        if (i % 5 == 0) { int64_t t = kept[1]; kept[1] = kept[3]; kept[3] = t; }
        const int64_t schema = kept[1] ? ores_record_schema(kept[1]) : 0;
        const int64_t first = kept[1] ? ores_record_get(kept[1], schema, 0) : 0;
        const int64_t twin = kept[2] ? ores_record_schema(kept[2]) : 0;
        const int64_t twin_first = kept[2] ? ores_record_get(kept[2], twin, 0) : 0;
        require(ores_record_get(passing, 1, 0) == i);
        require(ores_record_round_end(mark, kept, 4) == 1);
        require(kept[0] == older && ores_record_get(older, 1, 0) == 42);
        require(!kept[1] || (ores_record_schema(kept[1]) == schema && ores_record_get(kept[1], schema, 0) == first));
        require(!kept[2] || (ores_record_schema(kept[2]) == twin && ores_record_get(kept[2], twin, 0) == twin_first));
    }
    /* Lost the last copy of every handle: back to the record from before. */
    require(ores_record_round_end(mark, NULL, 0) == 1);
    const int64_t gone = one_field(1);
    require(ores_record_round_end(mark, NULL, 0) == 1);
    require(ores_record_round_end(mark, NULL, 0) == 0);
    require(ores_record_get(gone, 1, 0) == 0);
    require(ores_record_region_end() == 1);

    /* Two kept records change places in the slots, not in the region. */
    require(ores_record_region_begin() == 0);
    mark = ores_record_round_begin();
    const int64_t low = one_field(1);
    require(one_field(2) != 0);
    const int64_t high = ores_record_new(2, 3, wide);
    int64_t pair[] = {high, low, high};
    require(ores_record_round_end(mark, pair, 3) == 1);
    require(pair[1] == low && pair[0] == pair[2] && pair[0] != high);
    require(ores_record_get(pair[1], 1, 0) == 1 && ores_record_get(pair[0], 2, 2) == 9);
    /* A stale mark and a mark of another region free nothing. */
    require(ores_record_round_end(0, pair, 3) == 0 && ores_record_round_end(-1, pair, 3) == 0);
    require(ores_record_region_end() == 0);
    require(ores_record_region_begin() == 0);
    const int64_t fresh = one_field(3);
    require(ores_record_round_end(mark, NULL, 0) == 0 && ores_record_get(fresh, 1, 0) == 3);
    require(ores_record_region_end() == 0);
}
static int round_drops;
static void round_drop(void* context) { require(context == &round_drops); ++round_drops; }
static void loop_round_resources(void) {
    require(ores_record_region_begin() == 0);
    const int64_t before = one_field(1);
    require(ores_record_resource_attach(before, 1, &round_drops, round_drop) == 1);
    const int64_t mark = ores_record_round_begin();
    for (int i = 0; i < 70000; ++i) {
        int64_t owner = one_field(i);
        require(ores_record_resource_attach(owner, 1, &round_drops, round_drop) == 1);
        require(ores_record_round_end(mark, NULL, 0) == 0); /* still owns it */
        require(ores_record_get(owner, 1, 0) == i);
        require(ores_record_resource_drop(owner, 1, round_drop) == 1);
        require(ores_record_round_end(mark, &owner, 1) == 0); /* and is in use */
        require(ores_record_round_end(mark, NULL, 0) == 1);
    }
    require(round_drops == 70000);
    /* The slot is free again, so the next record may own something too. */
    const int64_t next = one_field(9);
    require(ores_record_resource_attach(next, 1, &round_drops, round_drop) == 1);
    require(ores_record_region_end() == 0);
    require(round_drops == 70002);
}
static int guest_signal(int records, int64_t allocations) {
    fflush(NULL);
    const pid_t child = fork();
    require(child >= 0);
    if (!child) {
        require(freopen("/dev/null", "w", stderr) != NULL);
        ores_record_test_fail_after(allocations);
        if (ores_record_region_begin_guest()) _exit(3);
        for (int i = 0; i < records; ++i) if (!one_field(i)) _exit(4);
        _exit(ores_record_region_end() ? 5 : 0);
    }
    int status = 0;
    require(waitpid(child, &status, 0) == child);
    return WIFSIGNALED(status) ? WTERMSIG(status) : -WEXITSTATUS(status);
}
/* A compiled main must not run on with handles that read as zero. */
static void guest_stops(void) {
    require(guest_signal(65536, -1) == 0);
    require(guest_signal(65537, -1) == SIGABRT);
    require(guest_signal(1, 0) == SIGABRT);
}

/* The limit is inside the stack of the thread that asks, and stays the same. */
static void* stack_limit_of_thread(void* bytes) {
    const uint64_t limit = atto_native_stack_limit_v1();
    const uint64_t here = (uint64_t)(uintptr_t)__builtin_frame_address(0);
    require(atto_native_stack_limit_v1() == limit);
#if defined(__APPLE__) || defined(__linux__)
    require(limit != 0);
#endif
    if (limit == 0) return NULL;
    require(limit < here && here - limit < (uint64_t)*(size_t*)bytes);
    /* At most a quarter of it is kept back. */
    require(here - limit > (uint64_t)*(size_t*)bytes / 2);
    return NULL;
}
static void stack_limit_profile(void) {
    size_t sizes[] = {256 * 1024, 1024 * 1024};
    for (int i = 0; i < 2; ++i) {
        pthread_attr_t attributes;
        pthread_t thread;
        require(pthread_attr_init(&attributes) == 0);
        require(pthread_attr_setstacksize(&attributes, sizes[i]) == 0);
        require(pthread_create(&thread, &attributes, stack_limit_of_thread, &sizes[i]) == 0);
        require(pthread_join(thread, NULL) == 0);
        require(pthread_attr_destroy(&attributes) == 0);
    }
    const uint64_t limit = atto_native_stack_limit_v1();
    require(limit < (uint64_t)(uintptr_t)__builtin_frame_address(0));
}
/* ores_record_read checks and reads in one call. Each refusal says so in its
 * status, and the region stays failed. */
static void one_call_profile(void) {
    const int64_t values[] = {13, 29};
    OresRecordField read;
    require(ores_record_region_begin() == 0);
    const int64_t record = ores_record_new(1, 2, values);
    for (int64_t field = 0; field < 2; ++field) {
        read = ores_record_read(record, 1, -1, field);
        require(read.status == 0 && read.value == values[field]);
        read = ores_record_read(record, 1, 2, field);
        require(read.status == 0 && read.value == values[field]);
    }
    require(ores_record_region_end() == 0);
    /* handle (0 means the live record), schema, number of fields, field */
    const int64_t refused[][4] = {{0, 2, -1, 0}, {0, 0, -1, 0}, {0, 1, 1, 0}, {0, 1, 3, 0}, {0, 1, 17, 0},
        {0, 1, -1, 2}, {0, 1, -1, -1}, {0, 1, 2, 2}, {record, 1, -1, 0}, {record, 1, 2, 0}, {-1, 1, -1, 0}};
    for (size_t i = 0; i < sizeof refused / sizeof *refused; ++i) {
        require(ores_record_region_begin() == 0);
        const int64_t live = ores_record_new(1, 2, values);
        read = ores_record_read(refused[i][0] ? refused[i][0] : live, refused[i][1], refused[i][2], refused[i][3]);
        require(read.status != 0 && read.value == 0);
        require(ores_record_read(live, 1, -1, 0).status != 0);
        require(ores_record_region_end() == 1);
    }
    /* A request reads the objects that outlive it through the full path. */
    OresRecordRegionRootHolder* holder = NULL;
    require(ores_record_region_root_create(&holder) == 1 && ores_record_region_root_attach(holder) == 1);
    const int64_t persistent = ores_record_new(1, 2, values);
    require(ores_record_region_scratch_begin() == 1);
    read = ores_record_read(persistent, 1, 2, 1);
    require(read.status == 0 && read.value == 29);
    require(ores_record_region_scratch_end() == 1);
    require(ores_record_region_root_detach(holder) == 1 && ores_record_region_root_drop(holder) == 1);
}

int main(void) {
    stack_limit_profile();
    one_call_profile();
    const int64_t values[] = {13, 29};
    require(ores_record_region_begin() == 0);
    int64_t mutable = ores_record_new_mutable(1, 2, values, 1);
    require(mutable != 0);
    for (int i = 0; i < 4096; ++i) require(ores_record_new(2, 2, values) != 0);
    require(ores_record_set(mutable, 1, 0, 42) == 0);
    require(ores_record_get(mutable, 1, 0) == 42);
    require(ores_record_get(mutable, 1, 1) == 29);
    const int64_t retained_alias = mutable;
    require(ores_record_set(retained_alias, 1, 0, 41) == 0);
    require(ores_record_get(mutable, 1, 0) == 41);
    require(ores_record_set(mutable, 1, 0, 42) == 0);
    pthread_t write_thread;
    require(pthread_create(&write_thread, NULL, foreign_write_only, &mutable) == 0);
    require(pthread_join(write_thread, NULL) == 0);
    require(ores_record_get(mutable, 1, 0) == 42);
    pthread_t mutable_thread;
    require(pthread_create(&mutable_thread, NULL, foreign_root, &mutable) == 0);
    require(pthread_join(mutable_thread, NULL) == 0);
    require(ores_record_get(mutable, 1, 0) == 42);
    require(ores_record_region_end() == 0);
    require(ores_record_region_begin() == 0);
    require(ores_record_set(mutable, 1, 0, 0) == 1);
    require(ores_record_region_end() == 1);
    for (int invalid = 0; invalid < 5; ++invalid) {
        require(ores_record_region_begin() == 0);
        mutable = ores_record_new_mutable(1, 2, values, 1);
        require(ores_record_set(mutable, invalid == 0 ? 2 : 1,
            invalid == 1 ? -1 : invalid == 2 ? 2 : invalid == 3 ? 64 : 1, 99) == 1);
        require(ores_record_region_end() == 1);
    }
    require(ores_record_region_begin() == 0);
    mutable = ores_record_new(1, 2, values);
    require(ores_record_set(mutable, 1, 0, 0) == 1);
    require(ores_record_region_end() == 1);
    require(ores_record_region_begin() == 0);
    require(ores_record_new_mutable(1, 2, values, UINT64_C(1) << 40) == 0);
    require(ores_record_region_end() == 1);
    /* The 16th scalar bit is legal; bit 16 is not. No uninitialized
     * write-bit or modulo shift may authorize another field. */
    const int64_t wide_values[16] = {0};
    require(ores_record_region_begin() == 0);
    int64_t wide = ores_record_new_mutable(9, 16, wide_values, UINT64_C(1) << 15);
    require(wide != 0);
    require(ores_record_set(wide, 9, 15, 123) == 0);
    require(ores_record_get(wide, 9, 15) == 123);
    require(ores_record_region_end() == 0);
    require(ores_record_region_begin() == 0);
    require(ores_record_new_mutable(9, 16, wide_values, UINT64_C(1) << 16) == 0);
    require(ores_record_region_end() == 1);
    require(ores_record_region_begin() == 0);
    int64_t empty_mutable = ores_record_new_mutable(7, 0, NULL, 0);
    require(empty_mutable != 0 && ores_record_check_shape(empty_mutable, 7, 0) == 0);
    require(ores_record_region_end() == 0);
    require(ores_record_region_begin() == 0);
    require(ores_record_new_mutable(7, 0, NULL, 1) == 0);
    require(ores_record_region_end() == 1);
    require(ores_record_region_begin() == 0);
    int64_t first = ores_record_new(1, 2, values);
    require(first != 0);
    for (int i = 0; i < 4096; ++i) require(ores_record_new(2, 2, values) != 0);
    require(ores_record_get(first, 1, 0) == 13);
    require(ores_record_get(first, 1, 1) == 29);
    pthread_t thread;
    require(pthread_create(&thread, NULL, foreign_root, &first) == 0);
    require(pthread_join(thread, NULL) == 0);
    require(ores_record_get(first, 1, 1) == 29);
    require(ores_record_region_end() == 0);
    require(ores_record_region_end() == 1);

    require(ores_record_region_begin() == 0);
    require(ores_record_new(1, 2, values) != first);
    require(ores_record_get(first, 1, 0) == 0);
    require(ores_record_region_end() == 1);
    require(ores_record_region_begin() == 0);
    first = ores_record_new(1, 2, values);
    require(ores_record_get(first, 2, 0) == 0);
    require(ores_record_region_end() == 1);
    require(ores_record_region_begin() == 0);
    first = ores_record_new(1, 2, values);
    require(ores_record_get(first, 1, 2) == 0);
    require(ores_record_region_end() == 1);
    require(ores_record_region_begin() == 0);
    require(ores_record_new(1, 1, NULL) == 0);
    require(ores_record_region_end() == 1);
    require(ores_record_region_begin() == 0);
    int64_t empty = ores_record_new(1, 0, NULL);
    require(empty != 0 && ores_record_check(empty, 1) == 0);
    require(ores_record_region_end() == 0);
    require(ores_record_region_begin() == 0);
    require(ores_record_region_begin() == 1);
    require(ores_record_region_end() == 1);

    for (int64_t expected = -1; expected <= 17; ++expected) {
        require(ores_record_region_begin() == 0);
        first = ores_record_new(1, 2, values);
        require(ores_record_check_shape(first, 1, expected) == (expected == 2 ? 0 : 1));
        require(ores_record_region_end() == (expected == 2 ? 0 : 1));
    }
    require(ores_record_region_begin() == 0);
    first = ores_record_new(1, 2, values);
    require(ores_record_check_shape(first, 2, 2) == 1);
    require(ores_record_region_end() == 1);
    require(ores_record_region_begin() == 0);
    require(ores_record_check_shape(first, 1, 2) == 1);
    require(ores_record_region_end() == 1);

    /* Reading a schema leaves the region usable; a bad handle does not. */
    require(ores_record_region_begin() == 0);
    first = ores_record_new(1, 2, values);
    const int64_t other_class = ores_record_new(7, 0, NULL);
    require(ores_record_schema(first) == 1 && ores_record_schema(other_class) == 7);
    require(ores_record_schema(first) == 1 && ores_record_check(first, 1) == 0);
    require(ores_record_region_end() == 0);
    require(ores_record_region_begin() == 0);
    require(ores_record_schema(first) == 0);
    require(ores_record_region_end() == 1);
    const int64_t bad_handles[] = {0, -1, INT64_MAX};
    for (int i = 0; i < 3; ++i) {
        require(ores_record_region_begin() == 0);
        require(ores_record_schema(bad_handles[i]) == 0);
        require(ores_record_region_end() == 1);
    }

    ores_record_test_fail_after(1);
    require(ores_record_region_begin() == 0);
    for (int i = 0; i < 32; ++i) require(ores_record_new(1, 2, values) != 0);
    require(ores_record_new(1, 2, values) == 0);
    require(ores_record_region_end() == 1);
    ores_record_test_fail_after(-1);
    require(ores_record_region_begin() == 0);
    for (int i = 0; i < 65536; ++i) require(ores_record_new(1, 2, values) != 0);
    require(ores_record_new(1, 2, values) == 0);
    require(ores_record_region_end() == 1);
    wide_generation_profile();
    root_holder_profile();
    interleaved_scratch_profile();
    round_profile();
    record_resource_profile();
    loop_round_profile();
    loop_round_resources();
    guest_stops();
    ores_record_test_exhaust_generation();
    OresRecordRegionRootHolder* exhausted = NULL;
    require(ores_record_region_root_create(&exhausted) == 0 && !exhausted);
    require(ores_record_region_begin() == 1);
    require(ores_record_region_begin() == 1);
    puts("PASS record generation, writable masks, stable mutation, schema, quota, thread confinement, detachable root/scratch, affine resource retirement, loop rounds and failure cleanup");
    return 0;
}
