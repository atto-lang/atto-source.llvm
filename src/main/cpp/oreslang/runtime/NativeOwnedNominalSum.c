#include "oreslang/runtime/NativeOwnedNominalSum.h"
#include "oreslang/runtime/NativeRecordRegion.h"
#include <stdlib.h>
#include <string.h>

enum { MAX_PAYLOAD_FIELDS = 16 };
typedef struct {
    OresNativeIntArrayRegion* region;
    int64_t payload_schema;
    uint64_t child_count;
    uint64_t child_indices[MAX_PAYLOAD_FIELDS];
    OresNativeIntArrayHandle children[MAX_PAYLOAD_FIELDS];
} OwnedPayload;

static int valid_layout(uint64_t sum_fields, int64_t success_tag,
        uint64_t payload_fields, uint64_t child_count, const uint64_t* indices) {
    if (!((sum_fields == 2 && success_tag == 1) ||
          (sum_fields == 3 && success_tag == 0)) ||
            payload_fields > MAX_PAYLOAD_FIELDS || child_count > payload_fields ||
            (child_count && !indices)) return 0;
    for (uint64_t i = 0; i < child_count; ++i) {
        if (indices[i] >= payload_fields || (i && indices[i] <= indices[i - 1])) return 0;
    }
    return 1;
}

static void drop_forest(OwnedPayload* payload) {
    if (payload->region) {
        for (uint64_t i = payload->child_count; i != 0; --i) {
            if (payload->children[i - 1])
                oreslang_int_array_drop(payload->region, payload->children[i - 1]);
        }
        oreslang_int_array_region_close(payload->region);
    }
}

static void drop_owned_payload(void* context) {
    OwnedPayload* payload = context;
    drop_forest(payload);
    memset(payload, 0, sizeof *payload);
    free(payload);
}

static int64_t checked_tag(int64_t handle, int64_t schema, uint64_t fields) {
    if (ores_record_check_shape(handle, schema, (int64_t)fields)) return -1;
    int64_t tag = ores_record_get(handle, schema, 0);
    return tag == 0 || tag == 1 ? tag : -1;
}

int64_t ores_owned_sum_pack(int64_t sum_schema, uint64_t sum_fields,
        int64_t success_tag, int64_t payload_schema, uint64_t payload_fields,
        const int64_t* values, OresNativeIntArrayRegion* dedicated_region,
        uint64_t child_count, const uint64_t* indices) {
    if (!valid_layout(sum_fields, success_tag, payload_fields, child_count, indices) ||
            (payload_fields && !values) || sum_schema <= 0 || payload_schema <= 0 ||
            sum_schema == payload_schema || ((child_count != 0) != (dedicated_region != NULL)))
        abort(); // compiler-private malformed owner layout
    OwnedPayload current = { .region = dedicated_region, .payload_schema = payload_schema,
        .child_count = child_count };
    for (uint64_t i = 0; i < child_count; ++i) {
        current.child_indices[i] = indices[i];
        current.children[i] = (OresNativeIntArrayHandle)values[indices[i]];
        if (!current.children[i]) abort();
        for (uint64_t j = 0; j < i; ++j)
            if (current.children[i] == current.children[j]) abort();
    }
    OwnedPayload* owner = malloc(sizeof *owner);
    if (!owner) { drop_forest(&current); return 0; }
    *owner = current;
    const int64_t payload = ores_record_new(payload_schema, (int64_t)payload_fields, values);
    const int64_t fields[3] = { success_tag, payload, 0 };
    const int64_t sum = payload ? ores_record_new(sum_schema, (int64_t)sum_fields, fields) : 0;
    if (!sum || !ores_record_resource_attach(sum, sum_schema, owner, drop_owned_payload)) {
        drop_owned_payload(owner);
        return 0;
    }
    return sum;
}

int32_t ores_owned_sum_take(int64_t handle, int64_t sum_schema,
        uint64_t sum_fields, int64_t success_tag, int64_t payload_schema,
        uint64_t payload_fields, OresNativeIntArrayRegion* destination_region,
        int64_t* output, uint64_t child_count, const uint64_t* indices) {
    if (!valid_layout(sum_fields, success_tag, payload_fields, child_count, indices) ||
            (payload_fields && !output) || ((child_count != 0) != (destination_region != NULL)))
        return ORES_OWNED_SUM_INVALID;
    if (checked_tag(handle, sum_schema, sum_fields) != success_tag)
        return ORES_OWNED_SUM_INVALID;
    OwnedPayload* owner = ores_record_resource_borrow(handle, sum_schema, drop_owned_payload);
    if (!owner || owner->payload_schema != payload_schema || owner->child_count != child_count ||
            (child_count && owner->region == destination_region))
        return ORES_OWNED_SUM_INVALID;
    const int64_t payload = ores_record_get(handle, sum_schema, 1);
    if (ores_record_check_shape(payload, payload_schema, (int64_t)payload_fields))
        return ORES_OWNED_SUM_INVALID;
    int64_t values[MAX_PAYLOAD_FIELDS];
    for (uint64_t i = 0; i < payload_fields; ++i)
        values[i] = ores_record_get(payload, payload_schema, (int64_t)i);
    OresNativeIntArrayHandle staged[MAX_PAYLOAD_FIELDS] = {0};
    OresNativeIntArrayHandle* destinations[MAX_PAYLOAD_FIELDS];
    OresNativeIntArrayHandle* sources[MAX_PAYLOAD_FIELDS];
    for (uint64_t i = 0; i < child_count; ++i) {
        if (owner->child_indices[i] != indices[i] ||
                (OresNativeIntArrayHandle)values[indices[i]] != owner->children[i] ||
                !owner->children[i])
            return ORES_OWNED_SUM_INVALID;
        destinations[i] = &staged[i];
        sources[i] = &owner->children[i];
    }
    if (child_count) {
        OresNativeIntArrayStatus status = oreslang_int_array_try_transfer_many(owner->region,
            destination_region, child_count, destinations, sources);
        if (status != ORES_NATIVE_ARRAY_OK) return (int32_t)status;
        for (uint64_t i = 0; i < child_count; ++i)
            values[indices[i]] = (int64_t)staged[i];
    }
    if (!ores_record_resource_drop(handle, sum_schema, drop_owned_payload)) abort();
    if (payload_fields) memcpy(output, values, (size_t)payload_fields * sizeof *output);
    return ORES_NATIVE_ARRAY_OK;
}

int32_t ores_owned_sum_drop(int64_t handle, int64_t sum_schema,
        uint64_t sum_fields, int64_t success_tag) {
    if (!valid_layout(sum_fields, success_tag, 0, 0, NULL)) return 0;
    const int64_t tag = checked_tag(handle, sum_schema, sum_fields);
    if (tag < 0) return 0;
    if (tag != success_tag) return 1;
    return ores_record_resource_drop(handle, sum_schema, drop_owned_payload);
}
