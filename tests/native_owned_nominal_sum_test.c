#include "oreslang/runtime/NativeOwnedNominalSum.h"
#include "oreslang/runtime/NativeRecordRegion.h"
#include <stdio.h>
#include <stdlib.h>

#define require(c) do { if (!(c)) { fprintf(stderr, "owned sum line %d: %s\n", __LINE__, #c); abort(); } } while (0)

static int64_t create_option(void) {
    OresNativeIntArrayRegion* payload_region = oreslang_int_array_region_open();
    OresNativeIntArrayHandle first = oreslang_int_array_new(payload_region);
    OresNativeIntArrayHandle second = oreslang_int_array_new(payload_region);
    OresNativeIntArrayHandle nested = oreslang_int_array_new(payload_region);
    oreslang_int_array_add(payload_region, nested, 29);
    OresNativeIntArrayHandle* inner[] = { &nested };
    require(oreslang_int_array_try_add_owned(payload_region, second, (int64_t)nested, 1, inner) == ORES_NATIVE_ARRAY_OK);
    require(!nested);
    oreslang_int_array_add(payload_region, first, 13);
    const int64_t fields[] = { 17, (int64_t)first, (int64_t)second };
    const uint64_t children[] = {1, 2};
    return ores_owned_sum_pack(21, 2, 1, 22, 3, fields, payload_region, 2, children);
}

int main(void) {
    require(ores_record_region_begin() == 0);
    int64_t option = create_option();
    require(option && ores_record_get(option, 21, 0) == 1);
    OresNativeIntArrayRegion* dest = oreslang_int_array_region_open();
    OresNativeIntArrayHandle filler[64];
    for (unsigned i = 0; i < 64; ++i) filler[i] = oreslang_int_array_new(dest);
    const uint64_t indices[] = {1, 2};
    int64_t output[] = {55, 66, 77};
    require(ores_owned_sum_take(option, 21, 2, 1, 22, 3, dest, output, 2, indices) == ORES_NATIVE_ARRAY_LIMIT);
    require(output[0] == 55 && output[1] == 66 && output[2] == 77);
    for (unsigned i = 61; i < 64; ++i) oreslang_int_array_drop(dest, filler[i]);
    require(ores_owned_sum_take(option, 21, 2, 1, 22, 3, dest, output, 2, indices) == ORES_NATIVE_ARRAY_OK);
    require(output[0] == 17);
    require(oreslang_int_array_get(dest, (OresNativeIntArrayHandle)output[1], 0) == 13);
    OresNativeIntArrayHandle nested = (OresNativeIntArrayHandle)oreslang_int_array_get(dest, (OresNativeIntArrayHandle)output[2], 0);
    require(oreslang_int_array_get(dest, nested, 0) == 29);
    oreslang_int_array_drop(dest, (OresNativeIntArrayHandle)output[2]);
    oreslang_int_array_drop(dest, (OresNativeIntArrayHandle)output[1]);
    for (unsigned i = 0; i < 61; ++i) oreslang_int_array_drop(dest, filler[i]);
    oreslang_int_array_region_close(dest);
    require(ores_owned_sum_drop(option, 21, 2, 1) == 0);
    require(ores_record_region_end() == 1);

    require(ores_record_region_begin() == 0);
    option = create_option();
    require(option && ores_owned_sum_drop(option, 21, 2, 1) == 1);
    int64_t none_fields[] = {0, 0};
    int64_t absent = ores_record_new(21, 2, none_fields);
    require(ores_owned_sum_drop(absent, 21, 2, 1) == 1);
    require(ores_record_region_end() == 0);

    require(ores_record_region_begin() == 0);
    int64_t scalar_fields[] = {42};
    int64_t fixed = ores_owned_sum_pack(23, 3, 0, 24, 1, scalar_fields, NULL, 0, NULL);
    int64_t scalar_out = 0;
    require(fixed && ores_owned_sum_take(fixed, 23, 3, 0, 24, 1, NULL, &scalar_out, 0, NULL) == 0);
    require(scalar_out == 42 && ores_record_region_end() == 0);

    OresRecordRegionRootHolder* root = NULL;
    require(ores_record_region_root_create(&root) == 1);
    require(ores_record_region_root_attach(root) == 1);
    require(create_option() != 0);
    require(ores_record_region_scratch_begin() == 1);
    const int64_t scratch = create_option();
    require(scratch && ores_record_region_root_detach(root) == 1);
    // No explicit drop: parked-request cancellation retires scratch and
    // persistent record ownership attachments and their nested array forests.
    require(ores_record_region_root_drop(root) == 1);
    puts("PASS nominal sum forest adoption, atomic take denial, exact retirement and root cancellation");
    return 0;
}
