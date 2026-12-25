#include "oreslang/runtime/AllocatorProviderV1.h"
#include "oreslang/runtime/NativeIntArrayRegion.h"

#include <stdint.h>
#include <stdlib.h>

/* Freestanding parity for the collection-storage growth contract. The
 * hosted substrate already proves empty == no buffer and clear() retains
 * capacity; this proves the provider-backed runtime makes the same choices
 * without libc. Assertions stay active under NDEBUG.
 */
static void check(int expression) { if (!expression) abort(); }

int main(void) {
    union {
        uint64_t align;
        uint8_t bytes[4096];
    } storage = {0};
    OresAllocatorProviderV1 provider = ORES_ALLOCATOR_PROVIDER_V1_ZERO_INIT;

    check(ores_allocator_provider_v1_init(
        &provider, storage.bytes, sizeof(storage.bytes)) ==
        ORES_ALLOCATOR_PROVIDER_V1_OK);
    check(ores_allocator_provider_v1_bind(&provider) ==
        ORES_ALLOCATOR_PROVIDER_V1_OK);

    OresNativeIntArrayRegion* region = 0;
    check(oreslang_int_array_try_region_open(&region) ==
          ORES_NATIVE_ARRAY_OK);
    check(region != 0);

    OresNativeIntArrayHandle owner = 0;
    check(oreslang_int_array_try_new(region, &owner) ==
          ORES_NATIVE_ARRAY_OK);

    /* CS01: an empty provider-backed owner admits no element storage. */
    check(oreslang_int_array_length(region, owner) == 0);
    check(oreslang_int_array_capacity(region, owner) == 0);
    check(oreslang_int_array_buffer_admissions(region) == 0);
    check(oreslang_int_array_growth_events(region) == 0);

    /* CS02: reserve is the single admission; appends inside it are free. */
    check(oreslang_int_array_try_reserve(region, owner, 8) ==
          ORES_NATIVE_ARRAY_OK);
    const uint64_t after_reserve = ores_allocator_provider_v1_used(&provider);
    check(oreslang_int_array_buffer_admissions(region) == 1);
    check(oreslang_int_array_capacity(region, owner) == 8);
    for (int64_t i = 0; i < 8; ++i)
        oreslang_int_array_add(region, owner, i);
    check(oreslang_int_array_buffer_admissions(region) == 1);
    check(oreslang_int_array_growth_events(region) == 0);
    check(ores_allocator_provider_v1_used(&provider) == after_reserve);

    /* CS07: clear() retains capacity and admits nothing. */
    check(oreslang_int_array_try_clear(region, owner) ==
          ORES_NATIVE_ARRAY_OK);
    check(oreslang_int_array_length(region, owner) == 0);
    check(oreslang_int_array_capacity(region, owner) == 8);
    check(oreslang_int_array_buffer_admissions(region) == 1);
    check(oreslang_int_array_growth_events(region) == 0);
    check(ores_allocator_provider_v1_used(&provider) == after_reserve);

    /* Appending after clear() reuses the retained buffer: no provider
     * movement at all, which is the strongest executable statement of the
     * reserve-then-push @noalloc shape on this runtime. */
    for (int64_t i = 0; i < 8; ++i)
        oreslang_int_array_add(region, owner, i + 100);
    check(oreslang_int_array_buffer_admissions(region) == 1);
    check(oreslang_int_array_growth_events(region) == 0);
    check(ores_allocator_provider_v1_used(&provider) == after_reserve);
    check(oreslang_int_array_get(region, owner, 0) == 100);
    check(oreslang_int_array_get(region, owner, 7) == 107);

    /* CS05: growth is one replacing admission, not a realloc chain. */
    oreslang_int_array_add(region, owner, 200);
    check(oreslang_int_array_capacity(region, owner) == 16);
    check(oreslang_int_array_buffer_admissions(region) == 2);
    check(oreslang_int_array_growth_events(region) == 1);
    check(oreslang_int_array_peak_reserved_elements(region) == 16);
    check(oreslang_int_array_get(region, owner, 8) == 200);

    oreslang_int_array_drop(region, owner);
    oreslang_int_array_region_close(region);
    check(ores_allocator_provider_v1_unbind(&provider) ==
          ORES_ALLOCATOR_PROVIDER_V1_OK);
    check(ores_allocator_provider_v1_reset(&provider) ==
          ORES_ALLOCATOR_PROVIDER_V1_OK);
    check(ores_allocator_provider_v1_used(&provider) == 0);
    return 0;
}
