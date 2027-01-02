#include "oreslang/runtime/NativeIntArrayRegion.h"
#include <stdint.h>
#include <stdlib.h>

/* Assertions remain active under Release/NDEBUG. */
static void check(int expression) { if (!expression) abort(); }

/* CS01: an empty owner admits no element buffer. A logical handle is not
 * storage; the old stdlib Vec<T> allocated an Array<T> *and* a class object
 * for an empty vector, which this test makes impossible to reintroduce for
 * the native substrate.
 */
static void empty_owner_admits_no_buffer(OresNativeIntArrayRegion* region,
                                         OresNativeIntArrayHandle handle) {
    check(oreslang_int_array_length(region, handle) == 0);
    check(oreslang_int_array_capacity(region, handle) == 0);
    check(oreslang_int_array_buffer_admissions(region) == 0);
    check(oreslang_int_array_growth_events(region) == 0);
    check(oreslang_int_array_peak_reserved_elements(region) == 0);
}

static void first_append_admits_one_buffer(OresNativeIntArrayRegion* region,
                                           OresNativeIntArrayHandle handle) {
    oreslang_int_array_add(region, handle, 42);
    check(oreslang_int_array_length(region, handle) == 1);
    check(oreslang_int_array_capacity(region, handle) == 4);
    check(oreslang_int_array_buffer_admissions(region) == 1);
    /* Promotion from nothing to a first buffer is not a growth event. */
    check(oreslang_int_array_growth_events(region) == 0);
    check(oreslang_int_array_peak_reserved_elements(region) == 4);
    check(oreslang_int_array_get(region, handle, 0) == 42);
}

/* CS07: clear() discards live elements and retains capacity. It must not
 * free, shrink, reallocate, or move any admission counter.
 */
static void clear_retains_capacity(OresNativeIntArrayRegion* region,
                                   OresNativeIntArrayHandle handle) {
    oreslang_int_array_add(region, handle, 7);
    oreslang_int_array_add(region, handle, 8);
    oreslang_int_array_add(region, handle, 9);
    check(oreslang_int_array_length(region, handle) == 4);
    check(oreslang_int_array_capacity(region, handle) == 4);
    const uint64_t admissions = oreslang_int_array_buffer_admissions(region);
    const uint64_t growths = oreslang_int_array_growth_events(region);

#ifdef ORESLANG_NATIVE_TEST_ALLOC_FAILURE
    oreslang_int_array_test_reset_scrubbed_backing_bytes();
#endif
    check(oreslang_int_array_try_clear(region, handle) == ORES_NATIVE_ARRAY_OK);
    check(oreslang_int_array_length(region, handle) == 0);
    check(oreslang_int_array_capacity(region, handle) == 4);
    check(oreslang_int_array_buffer_admissions(region) == admissions);
    check(oreslang_int_array_growth_events(region) == growths);
#ifdef ORESLANG_NATIVE_TEST_ALLOC_FAILURE
    /* Clear scrubs the four discarded elements, not the whole capacity. */
    check(oreslang_int_array_test_scrubbed_backing_bytes() ==
          4 * sizeof(int64_t));
#endif

    /* Clearing an already-empty owner is a no-op with the same counters. */
#ifdef ORESLANG_NATIVE_TEST_ALLOC_FAILURE
    oreslang_int_array_test_reset_scrubbed_backing_bytes();
#endif
    check(oreslang_int_array_try_clear(region, handle) == ORES_NATIVE_ARRAY_OK);
    check(oreslang_int_array_capacity(region, handle) == 4);
    check(oreslang_int_array_buffer_admissions(region) == admissions);
#ifdef ORESLANG_NATIVE_TEST_ALLOC_FAILURE
    check(oreslang_int_array_test_scrubbed_backing_bytes() == 0);
#endif

    /* Appending into retained capacity performs no allocation: this is the
     * only form in which an @noalloc reserve-then-push region is provable. */
    oreslang_int_array_add(region, handle, 11);
    oreslang_int_array_add(region, handle, 12);
    oreslang_int_array_add(region, handle, 13);
    oreslang_int_array_add(region, handle, 14);
    check(oreslang_int_array_length(region, handle) == 4);
    check(oreslang_int_array_buffer_admissions(region) == admissions);
    check(oreslang_int_array_growth_events(region) == growths);
    check(oreslang_int_array_get(region, handle, 0) == 11);
    check(oreslang_int_array_get(region, handle, 3) == 14);
}

/* CS02/CS05: reserve() is the only allocation, geometric growth is a single
 * replacing admission, and append order is preserved across the move.
 */
static void growth_is_one_replacing_admission(OresNativeIntArrayRegion* region,
                                              OresNativeIntArrayHandle handle) {
    check(oreslang_int_array_try_reserve(region, handle, 8) ==
          ORES_NATIVE_ARRAY_OK);
    check(oreslang_int_array_capacity(region, handle) == 8);
    check(oreslang_int_array_buffer_admissions(region) == 1);
    check(oreslang_int_array_growth_events(region) == 0);
    for (int64_t i = 0; i < 8; ++i)
        oreslang_int_array_add(region, handle, i);
    check(oreslang_int_array_buffer_admissions(region) == 1);
    check(oreslang_int_array_growth_events(region) == 0);
    check(oreslang_int_array_length(region, handle) == 8);

    oreslang_int_array_add(region, handle, 99); /* capacity 8 -> 16 */
    check(oreslang_int_array_capacity(region, handle) == 16);
    check(oreslang_int_array_buffer_admissions(region) == 2);
    check(oreslang_int_array_growth_events(region) == 1);
    check(oreslang_int_array_peak_reserved_elements(region) == 16);
    for (int64_t i = 0; i < 8; ++i)
        check(oreslang_int_array_get(region, handle, (uint64_t)i) == i);
    check(oreslang_int_array_get(region, handle, 8) == 99);
}

/* A second region, so absolute counters start from zero. Region counters are
 * diagnostics, not per-owner state: admitting a buffer for one owner must not
 * make an untouched owner look admitted.
 */
static void counters_are_region_wide_not_per_owner(void) {
    OresNativeIntArrayRegion* region = NULL;
    check(oreslang_int_array_try_region_open(&region) == ORES_NATIVE_ARRAY_OK);

    OresNativeIntArrayHandle empty = 0;
    check(oreslang_int_array_try_new(region, &empty) == ORES_NATIVE_ARRAY_OK);
    check(oreslang_int_array_capacity(region, empty) == 0);
    check(oreslang_int_array_buffer_admissions(region) == 0);

    oreslang_int_array_add(region, empty, 5);
    check(oreslang_int_array_buffer_admissions(region) == 1);
    check(oreslang_int_array_capacity(region, empty) == 4);

    /* Drop never rewinds cumulative evidence. */
    oreslang_int_array_drop(region, empty);
    check(oreslang_int_array_buffer_admissions(region) == 1);
    check(oreslang_int_array_growth_events(region) == 0);
    oreslang_int_array_region_close(region);
}

int main(void) {
    OresNativeIntArrayRegion* region = NULL;
    check(oreslang_int_array_try_region_open(&region) == ORES_NATIVE_ARRAY_OK);
    check(region != NULL);

    OresNativeIntArrayHandle handle = 0;
    check(oreslang_int_array_try_new(region, &handle) == ORES_NATIVE_ARRAY_OK);
    empty_owner_admits_no_buffer(region, handle);

    first_append_admits_one_buffer(region, handle);
    clear_retains_capacity(region, handle);
    oreslang_int_array_drop(region, handle);
    oreslang_int_array_region_close(region);

    /* Growth assertions are absolute, so they get their own region. */
    OresNativeIntArrayRegion* growth_region = NULL;
    check(oreslang_int_array_try_region_open(&growth_region) ==
          ORES_NATIVE_ARRAY_OK);
    OresNativeIntArrayHandle second = 0;
    check(oreslang_int_array_try_new(growth_region, &second) ==
          ORES_NATIVE_ARRAY_OK);
    growth_is_one_replacing_admission(growth_region, second);
    oreslang_int_array_drop(growth_region, second);
    oreslang_int_array_region_close(growth_region);

    counters_are_region_wide_not_per_owner();
    return 0;
}
