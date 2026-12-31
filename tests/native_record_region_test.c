#include "oreslang/runtime/NativeRecordRegion.h"
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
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

int main(void) {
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
    record_resource_profile();
    ores_record_test_exhaust_generation();
    OresRecordRegionRootHolder* exhausted = NULL;
    require(ores_record_region_root_create(&exhausted) == 0 && !exhausted);
    require(ores_record_region_begin() == 1);
    require(ores_record_region_begin() == 1);
    puts("PASS record generation, writable masks, stable mutation, schema, quota, thread confinement, detachable root/scratch, affine resource retirement and failure cleanup");
    return 0;
}
