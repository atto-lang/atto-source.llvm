#ifndef ORES_NATIVE_OWNED_NOMINAL_SUM_H
#define ORES_NATIVE_OWNED_NOMINAL_SUM_H
#include "oreslang/runtime/NativeIntArrayRegion.h"
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Compiler-private typed Option/Result owner bridge. Sum and payload use
 * distinct record schemas and a checked success tag. On a valid pack,
 * dedicated_region and its complete independent child forest transfer to
 * the sum, even if record construction or attachment then fails. A zero
 * handle reports pack failure; every supplied native resource is retired. */
int64_t ores_owned_sum_pack(int64_t sum_schema, uint64_t sum_fields,
    int64_t success_tag, int64_t payload_schema, uint64_t payload_fields,
    const int64_t* payload, OresNativeIntArrayRegion* dedicated_region,
    uint64_t child_count, const uint64_t* child_field_indices);

/* Successful unwrap moves the complete child forest to destination_region
 * and observes the original payload fields exactly once. Failure leaves the
 * destination/output and the sum's resource unchanged. Status 1/2 carries
 * native array LIMIT/NO_MEMORY; 3 is absent/invalid/consumed. The compact
 * record itself remains until its invocation region retires, but its
 * affine resource authority is permanently consumed. */
enum { ORES_OWNED_SUM_INVALID = 3 };
int32_t ores_owned_sum_take(int64_t handle, int64_t sum_schema,
    uint64_t sum_fields, int64_t success_tag, int64_t payload_schema,
    uint64_t payload_fields, OresNativeIntArrayRegion* destination_region,
    int64_t* payload_out, uint64_t child_count,
    const uint64_t* child_field_indices);

/* Drop an unconsumed success payload. Absent/Err contains no resource.
 * Zero means invalid/consumed authority; successful retirement returns 1. */
int32_t ores_owned_sum_drop(int64_t handle, int64_t sum_schema,
    uint64_t sum_fields, int64_t success_tag);

#ifdef __cplusplus
}
#endif
#endif
