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
    root_holder_profile();
    ores_record_test_exhaust_generation();
    OresRecordRegionRootHolder* exhausted = NULL;
    require(ores_record_region_root_create(&exhausted) == 0 && !exhausted);
    require(ores_record_region_begin() == 1);
    require(ores_record_region_begin() == 1);
    puts("PASS record generation, writable masks, stable mutation, schema, quota, thread confinement, detachable root/scratch and failure cleanup");
    return 0;
}
